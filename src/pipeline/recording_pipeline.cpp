#include "embeddedipc/pipeline/recording_pipeline.h"

#include <linux/videodev2.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include "bounded_queue.h"
#include "recording_control.h"
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
#include "public_preview.h"
#endif

namespace EMBEDDEDIPC::PIPELINE {
namespace {
using Clock = std::chrono::steady_clock;
using InputFrame = ENCODER::MppVideoEncoder::InputFrame;
using RawQueue = INTERNAL::BoundedQueue<InputFrame>;

class FileOutput final : public INTERNAL::IRecordingOutput {
 public:
  explicit FileOutput(const STORAGE::FileConfig& config) : m_writer(config) {}

  void Write(const ENCODER::EncodedPacket& packet) override {
    m_writer.Write(packet.bytes.data(), packet.bytes.size());
  }
  void Finish() override { m_writer.Finish(); }
  std::uint64_t BytesWritten() const noexcept override {
    return m_writer.BytesWritten();
  }

 private:
  STORAGE::ElementaryStreamWriter m_writer;
};

#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
class NetworkOutput final : public INTERNAL::IPreviewOutput {
 public:
  NetworkOutput(const PREVIEW::PreviewConfig& config,
             const ENCODER::MppVideoEncoder& encoder)
      : m_publisher(config, encoder.Format(), encoder.Headers()) {}

  void Publish(const INTERNAL::PacketPtr& packet) override {
    m_publisher.Publish(packet);
  }
  void RequestStop() override { m_publisher.RequestStop(); }
  void Join() override { m_publisher.Join(); }
  bool Failed() const noexcept override { return m_publisher.Failed(); }
  const PREVIEW::PreviewResult& Result() const noexcept override {
    return m_publisher.Result();
  }

 private:
  PREVIEW::NetworkPublisher m_publisher;
};
#endif

class LatencyHistogram {
 public:
  void Add(Clock::duration elapsed) {
    const double ms =
        std::chrono::duration<double, std::milli>(elapsed).count();
    const auto bucket =
        std::min(m_buckets.size() - 1, static_cast<std::size_t>(std::ceil(ms)));
    ++m_buckets[bucket];
    ++m_count;
    m_max_ms = std::max(m_max_ms, ms);
  }
  double Percentile(std::uint64_t percent) const {
    if (m_count == 0) return 0;
    const auto target = (m_count * percent + 99) / 100;
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < m_buckets.size(); ++i) {
      sum += m_buckets[i];
      if (sum >= target) {
        return i == m_buckets.size() - 1 ? m_max_ms : static_cast<double>(i);
      }
    }
    return m_max_ms;
  }
  double Max() const noexcept { return m_max_ms; }

 private:
  std::array<std::uint64_t, 2001> m_buckets{};
  std::uint64_t m_count = 0;
  double m_max_ms = 0;
};

void Validate(const RecordingConfig& config) {
  if (config.duration <= std::chrono::seconds::zero() ||
      config.duration > std::chrono::hours{24} ||
      config.output_packet_limit == 0 || config.output_byte_limit == 0 ||
      config.encoder.width != static_cast<int>(config.capture.width) ||
      config.encoder.height != static_cast<int>(config.capture.height)) {
    throw std::invalid_argument("invalid recording pipeline configuration");
  }
  if (config.encoder.codec == ENCODER::VideoCodec::kH265 &&
      config.output_mode != OutputMode::kRecord &&
      config.preview.protocol == PREVIEW::PreviewProtocol::kRtmp) {
    throw std::invalid_argument(
        "RTMP preview requires H.264. Use RTSP for H.265 preview");
  }
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
  if (config.public_preview) {
    const auto& preview = *config.public_preview;
    if (preview.demand_file.empty() || preview.target_bps <= 0 ||
        preview.destination.protocol != PREVIEW::PreviewProtocol::kRtsp ||
        preview.destination.url.compare(0, 7, "rtsp://") != 0 ||
        preview.destination.url.size() <= 7 ||
        (config.output_mode != OutputMode::kRecord &&
         preview.destination.url == config.preview.url)) {
      throw std::invalid_argument("public preview requires a separate RTSP destination and demand file");
    }
  }
#else
  if (config.output_mode != OutputMode::kRecord || config.public_preview) {
    throw std::invalid_argument("this build does not support network preview");
  }
#endif
}
}  // namespace

RecordingResult Record(const RecordingConfig& config, int stop_fd) {
  Validate(config);
  RecordingResult result;
  INTERNAL::RecordingControl control;
  RawQueue raw(config.encoder.input_slots,
               std::numeric_limits<std::size_t>::max());
  INTERNAL::OutputSession outputs(config, [&](const std::string& error) {
    control.Report(error);
    raw.Cancel();
  });
  LatencyHistogram latency;
  bool capture_started = false;
  const auto started = Clock::now();

  // These resources outlive both input workers even when startup fails.
  std::unique_ptr<CAPTURE::V4l2Capture> capture;
  std::unique_ptr<ENCODER::MppVideoEncoder> encoder;
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
  std::unique_ptr<INTERNAL::PublicPreview> public_preview;
#endif
  try {
    capture = std::make_unique<CAPTURE::V4l2Capture>(config.capture);
    auto encoder_config = config.encoder;
    const auto quantization = capture->Format().quantization;
    if (quantization == V4L2_QUANTIZATION_FULL_RANGE) {
      encoder_config.color_range = ENCODER::ColorRange::kFull;
    } else if (quantization == V4L2_QUANTIZATION_LIM_RANGE) {
      encoder_config.color_range = ENCODER::ColorRange::kLimited;
    }
    encoder = std::make_unique<ENCODER::MppVideoEncoder>(encoder_config);
    const auto open_recording = [&] {
      return std::make_unique<FileOutput>(config.file);
    };
    INTERNAL::OutputSession::PreviewFactory open_preview;
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
    open_preview = [&] {
      return std::make_unique<NetworkOutput>(config.preview, *encoder);
    };
#endif
    if (!outputs.Start(open_recording, open_preview)) {
      throw std::runtime_error("no output could start");
    }

#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
    if (config.public_preview) {
      try {
        public_preview = std::make_unique<INTERNAL::PublicPreview>(
            *config.public_preview, encoder_config);
      } catch (const std::exception& error) {
        ++result.public_preview.failures;
        result.public_preview.last_error = error.what();
      }
    }
#endif

    const INTERNAL::RecordingWorkers workers{
        [&] {
          capture_started = true;
          std::optional<InputFrame> prepared;
          const CAPTURE::V4l2Capture::FrameConsumer consume =
              [&](const CAPTURE::FrameView& frame) {
                const ENCODER::Nv12FrameView view{
                    frame.YPlane(), frame.UvPlane(), frame.sequence, frame.pts};
                prepared = encoder->TryPrepare(view);
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
                if (prepared && public_preview) public_preview->Submit(view);
#endif
                return prepared.has_value();
              };
          for (;;) {
            prepared.reset();
            const auto status = capture->NextFrame(consume, control.StopFd());
            if (status == CAPTURE::CaptureResult::kStopped) break;
            if (status == CAPTURE::CaptureResult::kFrame) {
              // NextFrame only returns kFrame after successfully requeueing V4L2.
              if (!raw.TryPush(*prepared, 0)) break;
            }
          }
          prepared.reset();
          capture->Stop();
        },
        [&] {
          while (auto entry = raw.Take()) {
            // Once dequeued, only InputPool tracks this slot.
            entry->ReleaseCapacity();
            const auto before = Clock::now();
            auto packet = encoder->Encode(std::move(entry->value));
            latency.Add(Clock::now() - before);
            ++result.encoded_frames;
            if (!outputs.Publish(std::move(packet))) break;
          }
          encoder->Finish();
        },
        [&] { raw.Close(); },
        [&] { raw.Cancel(); },
    };
    INTERNAL::RunRecordingWorkers(control, outputs, workers, stop_fd,
                                  config.duration);
  } catch (const std::exception& error) {
    control.Report(std::string("startup/control: ") + error.what());
  } catch (...) {
    control.Report("startup/control: unknown failure");
  }

#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
  if (public_preview) result.public_preview = public_preview->Finish();
#endif
  if (capture_started) result.capture = capture->Stats();
  outputs.Finish(result);
  result.error = control.Error();
  if (result.error.empty() && config.output_mode == OutputMode::kRecord) {
    result.error = result.storage_error;
  }
  result.input_peak_frames = raw.HighWatermark().items;
  result.encode_p50_ms = latency.Percentile(50);
  result.encode_p95_ms = latency.Percentile(95);
  result.encode_max_ms = latency.Max();
  result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::now() - started);
  return result;
}
}  // namespace EMBEDDEDIPC::PIPELINE
