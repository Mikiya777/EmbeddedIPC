#include "embeddedipc/preview/network_publisher.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <string_view>

#include "preview_sender.h"

namespace EMBEDDEDIPC::PREVIEW {
namespace {
using Clock = std::chrono::steady_clock;
using Packet = ENCODER::EncodedPacket;
using PacketPtr = std::shared_ptr<const Packet>;

void Check(int status, const char* operation) {
  if (status >= 0) return;
  char message[AV_ERROR_MAX_STRING_SIZE]{};
  av_strerror(status, message, sizeof(message));
  throw INTERNAL::NetworkError(std::string(operation) + ": " + message);
}

class Dictionary {
 public:
  ~Dictionary() { av_dict_free(&m_dict); }
  void Set(const char* key, const char* value) {
    if (av_dict_set(&m_dict, key, value, 0) < 0) throw std::bad_alloc();
  }
  AVDictionary** Get() { return &m_dict; }

 private:
  AVDictionary* m_dict = nullptr;
};

class Connection final : public INTERNAL::IPreviewConnection {
 public:
  Connection(INTERNAL::Cancellation cancellation,
             std::chrono::milliseconds timeout, PreviewProtocol protocol)
      : m_cancellation(cancellation),
        m_timeout(timeout),
        m_rtsp(protocol == PreviewProtocol::kRtsp) {}
  ~Connection() override {
    m_closing = true;
    if (m_format) {
      // RTSP owns its sockets inside the muxer and tears down the session
      // through the trailer. Give that exchange a short independent deadline.
      m_deadline = Clock::now();
      if (m_rtsp && m_header_written) {
        m_deadline += std::chrono::milliseconds{100};
        av_write_trailer(m_format);
      }
      if (m_format->pb) avio_closep(&m_format->pb);
      avformat_free_context(m_format);
    }
    av_packet_free(&m_packet);
  }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  void Open(const std::string& url, const ENCODER::EncoderConfig& video,
            const std::vector<std::uint8_t>& headers) {
    Check(avformat_alloc_output_context2(
              &m_format, nullptr, m_rtsp ? "rtsp" : "flv", url.c_str()),
          "allocate preview muxer");
    if (!m_format) throw std::bad_alloc();
    m_packet = av_packet_alloc();
    m_stream = avformat_new_stream(m_format, nullptr);
    if (!m_packet || !m_stream) throw std::bad_alloc();
    m_format->interrupt_callback = {Interrupt, this};
    m_stream->time_base = m_rtsp ? AVRational{1, 90000} : AVRational{1, 1000};
    m_stream->avg_frame_rate = {video.fps, 1};
    auto* parameters = m_stream->codecpar;
    parameters->codec_type = AVMEDIA_TYPE_VIDEO;
    parameters->codec_id = video.codec == ENCODER::VideoCodec::kH265
                               ? AV_CODEC_ID_HEVC
                               : AV_CODEC_ID_H264;
    parameters->width = video.width;
    parameters->height = video.height;
    parameters->extradata = static_cast<std::uint8_t*>(
        av_mallocz(headers.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!parameters->extradata) throw std::bad_alloc();
    std::memcpy(parameters->extradata, headers.data(), headers.size());
    parameters->extradata_size = static_cast<int>(headers.size());

    Dictionary mux_options;
    m_deadline = Clock::now() + m_timeout;
    if (m_rtsp) {
      // libavformat runs ANNOUNCE, SETUP and RECORD in write_header.
      mux_options.Set("rtsp_transport", "tcp");
      mux_options.Set("protocol_whitelist", "tcp");
    } else {
      Dictionary io_options;
      io_options.Set("protocol_whitelist", "rtmp,tcp");
      const auto timeout_us = std::to_string(
          std::chrono::duration_cast<std::chrono::microseconds>(m_timeout).count());
      io_options.Set("rw_timeout", timeout_us.c_str());
      Check(avio_open2(&m_format->pb, url.c_str(), AVIO_FLAG_WRITE,
                       &m_format->interrupt_callback, io_options.Get()),
            "open RTMP connection");
      mux_options.Set("flvflags", "no_duration_filesize");
    }
    Check(avformat_write_header(m_format, mux_options.Get()),
          m_rtsp ? "publish RTSP session" : "write FLV header");
    m_header_written = true;
    if (!m_rtsp) Flush();
  }

  void Write(const Packet& packet) override {
    if (m_last_timestamp < 0) m_origin = packet.pts;
    const auto elapsed = packet.pts - m_origin;
    const auto milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    const auto timestamp = m_rtsp
        ? av_rescale_q(elapsed.count(), {1, 1000000}, m_stream->time_base)
        : av_rescale_q(milliseconds, {1, 1000}, m_stream->time_base);
    if (elapsed.count() < 0 || timestamp <= m_last_timestamp ||
        (!m_rtsp && milliseconds > std::numeric_limits<std::int32_t>::max())) {
      throw std::runtime_error("invalid video timestamp for preview session");
    }

    av_packet_unref(m_packet);
    const int size = static_cast<int>(packet.bytes.size());
    if (av_new_packet(m_packet, size) < 0) throw std::bad_alloc();
    std::memcpy(m_packet->data, packet.bytes.data(), packet.bytes.size());
    m_packet->stream_index = m_stream->index;
    // The current MPP stream has no frame reordering.
    m_packet->pts = m_packet->dts = timestamp;
    if (packet.is_idr) m_packet->flags = AV_PKT_FLAG_KEY;
    m_deadline = Clock::now() + m_timeout;
    Check(av_write_frame(m_format, m_packet),
          m_rtsp ? "write RTSP video" : "write RTMP video");
    if (!m_rtsp) Flush();
    m_last_timestamp = timestamp;
  }

 private:
  static int Interrupt(void* opaque) noexcept {
    const auto& self = *static_cast<const Connection*>(opaque);
    return Clock::now() >= self.m_deadline ||
           (!self.m_closing && self.m_cancellation.Requested());
  }

  void Flush() {
    avio_flush(m_format->pb);
    Check(m_format->pb->error, "flush RTMP output");
  }

  const INTERNAL::Cancellation m_cancellation;
  const std::chrono::milliseconds m_timeout;
  const bool m_rtsp;
  bool m_closing = false;
  bool m_header_written = false;
  Clock::time_point m_deadline{};
  AVFormatContext* m_format = nullptr;
  AVStream* m_stream = nullptr;
  AVPacket* m_packet = nullptr;
  std::chrono::microseconds m_origin{};
  std::int64_t m_last_timestamp = -1;
};
INTERNAL::PreviewSender::OpenConnection MakeConnectionFactory(
    const PreviewConfig& config, const ENCODER::EncoderFormat& format,
    const std::vector<std::uint8_t>& headers) {
  const auto& video = format.config;
  if (config.protocol == PreviewProtocol::kRtmp &&
      video.codec != ENCODER::VideoCodec::kH264) {
    throw std::invalid_argument("RTMP preview requires H.264");
  }
  const std::string_view scheme = config.protocol == PreviewProtocol::kRtsp
                                      ? "rtsp://" : "rtmp://";
  if (config.url.compare(0, scheme.size(), scheme) != 0 ||
      config.url.size() <= scheme.size() ||
      config.byte_limit >
          static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
      config.io_timeout.count() < 1 ||
      config.io_timeout > std::chrono::seconds{30} || headers.empty() ||
      headers.size() >
          static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
      video.width <= 0 || video.height <= 0 || video.fps <= 0) {
    throw std::invalid_argument("invalid network publisher configuration");
  }
  return [url = config.url, timeout = config.io_timeout,
          protocol = config.protocol, video,
          headers](INTERNAL::Cancellation cancellation) {
    auto connection =
        std::make_unique<Connection>(cancellation, timeout, protocol);
    connection->Open(url, video, headers);
    return connection;
  };
}
}  // namespace

class NetworkPublisher::Worker final : public INTERNAL::PreviewSender {
 public:
  Worker(const PreviewConfig& config, const ENCODER::EncoderFormat& format,
         const std::vector<std::uint8_t>& headers)
      : PreviewSender(config, MakeConnectionFactory(config, format, headers)) {}
};

NetworkPublisher::NetworkPublisher(const PreviewConfig& config,
                             const ENCODER::EncoderFormat& format,
                             const std::vector<std::uint8_t>& headers)
    : m_worker(std::make_unique<Worker>(config, format, headers)) {}

NetworkPublisher::~NetworkPublisher() = default;

void NetworkPublisher::Publish(const PacketPtr& packet) {
  m_worker->Publish(packet);
}
void NetworkPublisher::RequestStop() { m_worker->RequestStop(); }
void NetworkPublisher::Join() { m_worker->Join(); }
const PreviewResult& NetworkPublisher::Result() const noexcept {
  return m_worker->Result();
}
bool NetworkPublisher::Failed() const noexcept { return m_worker->Failed(); }

}  // namespace EMBEDDEDIPC::PREVIEW
