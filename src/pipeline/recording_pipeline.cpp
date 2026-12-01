#include "embeddedipc/pipeline/recording_pipeline.h"

#include <linux/videodev2.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "bounded_queue.h"

namespace EMBEDDEDIPC::PIPELINE {
namespace {
using Clock = std::chrono::steady_clock;
using InputFrame = ENCODER::MppH264Encoder::InputFrame;
using RawQueue = INTERNAL::BoundedQueue<InputFrame>;
using PacketQueue = INTERNAL::BoundedQueue<ENCODER::EncodedPacket>;

class StopEvent {
 public:
  StopEvent() : m_fd(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (m_fd == -1) {
      throw std::system_error(errno, std::generic_category(), "eventfd");
    }
  }
  ~StopEvent() noexcept { close(m_fd); }
  StopEvent(const StopEvent&) = delete;
  StopEvent& operator=(const StopEvent&) = delete;
  int Get() const noexcept { return m_fd; }

  void Notify() noexcept {
    int result;
    do {
      result = eventfd_write(m_fd, 1);
    } while (result == -1 && errno == EINTR);
    // EAGAIN means the counter is already full and therefore readable.
  }

 private:
  int m_fd;
};

class Failure {
 public:
  explicit Failure(StopEvent& stop) : m_stop(stop) {}
  void Report(const std::string& message) {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (m_message.empty()) m_message = message;
    }
    m_stop.Notify();
  }
  std::string Message() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_message;
  }

 private:
  StopEvent& m_stop;
  mutable std::mutex m_mutex;
  std::string m_message;
};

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

void WaitForStop(int external_fd, const StopEvent& internal,
                 Clock::time_point deadline) {
  pollfd descriptors[] = {{external_fd, POLLIN, 0},
                          {internal.Get(), POLLIN, 0}};
  for (;;) {
    const auto now = Clock::now();
    if (now >= deadline) return;
    const auto remaining =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
    const auto timeout =
        static_cast<int>(std::min<std::int64_t>(remaining.count(), 1000));
    const int ready = poll(descriptors, 2, timeout);
    if (ready == -1 && errno == EINTR) continue;
    if (ready == -1) {
      throw std::system_error(errno, std::generic_category(), "poll recording");
    }
    for (const auto& descriptor : descriptors) {
      if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        throw std::runtime_error("recording stop descriptor failed");
      }
      if (descriptor.revents & POLLIN) return;
    }
  }
}

void Validate(const RecordingConfig& config) {
  if (config.duration <= std::chrono::seconds::zero() ||
      config.duration > std::chrono::hours{24} ||
      config.output_packet_limit == 0 || config.output_byte_limit == 0 ||
      config.encoder.width != static_cast<int>(config.capture.width) ||
      config.encoder.height != static_cast<int>(config.capture.height)) {
    throw std::invalid_argument("invalid recording pipeline configuration");
  }
}
}  // namespace

RecordingResult Record(const RecordingConfig& config, int stop_fd) {
  Validate(config);
  RecordingResult result;
  StopEvent stop;
  Failure failure(stop);
  RawQueue raw(config.encoder.input_slots,
               std::numeric_limits<std::size_t>::max());
  PacketQueue packets(config.output_packet_limit, config.output_byte_limit);
  LatencyHistogram latency;
  std::thread capture_worker;
  std::thread encoder_worker;
  std::thread storage_worker;
  const auto started = Clock::now();

  // These resources outlive all workers even when startup fails partway.
  std::unique_ptr<CAPTURE::V4l2Capture> capture;
  std::unique_ptr<ENCODER::MppH264Encoder> encoder;
  std::unique_ptr<STORAGE::H264FileWriter> writer;
  try {
    capture = std::make_unique<CAPTURE::V4l2Capture>(config.capture);
    auto encoder_config = config.encoder;
    const auto quantization = capture->Format().quantization;
    if (quantization == V4L2_QUANTIZATION_FULL_RANGE) {
      encoder_config.color_range = ENCODER::ColorRange::kFull;
    } else if (quantization == V4L2_QUANTIZATION_LIM_RANGE) {
      encoder_config.color_range = ENCODER::ColorRange::kLimited;
    }
    encoder = std::make_unique<ENCODER::MppH264Encoder>(encoder_config);
    writer = std::make_unique<STORAGE::H264FileWriter>(config.file);

    storage_worker = std::thread([&] {
      try {
        while (auto entry = packets.Take()) {
          try {
            if (result.written_frames == 0 && !entry->value.is_idr) {
              throw std::runtime_error("recording must start on an IDR");
            }
            writer->Write(entry->value.bytes.data(), entry->value.bytes.size());
            ++result.written_frames;
          } catch (...) {
            packets.Complete(entry->bytes);
            throw;
          }
          packets.Complete(entry->bytes);
        }
        writer->Finish();
      } catch (const std::exception& error) {
        failure.Report(std::string("storage: ") + error.what());
        packets.Cancel();
        raw.Cancel();
      } catch (...) {
        failure.Report("storage: unknown failure");
        packets.Cancel();
        raw.Cancel();
      }
      result.written_bytes = writer->BytesWritten();
    });

    encoder_worker = std::thread([&] {
      try {
        while (auto entry = raw.Take()) {
          // InputPool owns the in-flight slot budget. Once dequeued, only the
          // pool tracks this slot, so a newly freed slot cannot hit stale queue
          // accounting before Complete is called.
          raw.Complete(entry->bytes);
          const auto before = Clock::now();
          auto packet = encoder->Encode(std::move(entry->value));
          latency.Add(Clock::now() - before);
          ++result.encoded_frames;
          const auto bytes = packet.bytes.size();
          if (!packets.TryPush(packet, bytes)) {
            ++result.output_rejections;
            failure.Report(
                "storage queue full or closed; first rejected sequence=" +
                std::to_string(packet.sequence));
            raw.Cancel();
            break;
          }
        }
        encoder->Finish();
      } catch (const std::exception& error) {
        failure.Report(std::string("encoder: ") + error.what());
        raw.Cancel();
      } catch (...) {
        failure.Report("encoder: unknown failure");
        raw.Cancel();
      }
      packets.Close();
    });

    capture_worker = std::thread([&] {
      try {
        std::optional<InputFrame> prepared;
        const CAPTURE::V4l2Capture::FrameConsumer consume =
            [&](const CAPTURE::FrameView& frame) {
              const auto y_bytes =
                  static_cast<std::size_t>(frame.stride) * frame.height;
              const ENCODER::Nv12FrameView view{
                  {frame.y, y_bytes, frame.stride},
                  {frame.uv, frame.payload_size - y_bytes, frame.stride},
                  frame.sequence,
                  frame.pts};
              prepared = encoder->TryPrepare(view);
              return prepared.has_value();
            };
        for (;;) {
          prepared.reset();
          const auto status = capture->NextFrame(consume, stop.Get());
          if (status == CAPTURE::CaptureResult::kStopped) break;
          if (status == CAPTURE::CaptureResult::kFrame) {
            // NextFrame returned only after successfully requeueing V4L2.
            if (!raw.TryPush(*prepared, 0)) {
              prepared.reset();
              break;
            }
          }
        }
        prepared.reset();
        capture->Stop();
      } catch (const std::exception& error) {
        failure.Report(std::string("capture: ") + error.what());
      } catch (...) {
        failure.Report("capture: unknown failure");
      }
      result.capture = capture->Stats();
      raw.Close();
    });

    WaitForStop(stop_fd, stop, Clock::now() + config.duration);
  } catch (const std::exception& error) {
    failure.Report(std::string("startup/control: ") + error.what());
    raw.Cancel();
    packets.Close();
  } catch (...) {
    failure.Report("startup/control: unknown failure");
    raw.Cancel();
    packets.Close();
  }

  stop.Notify();
  if (capture_worker.joinable()) capture_worker.join();
  raw.Close();
  if (encoder_worker.joinable()) encoder_worker.join();
  packets.Close();
  if (storage_worker.joinable()) storage_worker.join();

  result.error = failure.Message();
  result.input_peak_frames = raw.HighWatermark().items;
  const auto peaks = packets.HighWatermark();
  result.output_peak_packets = peaks.items;
  result.output_peak_bytes = peaks.bytes;
  result.encode_p50_ms = latency.Percentile(50);
  result.encode_p95_ms = latency.Percentile(95);
  result.encode_max_ms = latency.Max();
  result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::now() - started);
  return result;
}
}  // namespace EMBEDDEDIPC::PIPELINE
