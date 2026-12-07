#ifndef EMBEDDEDIPC_PREVIEW_NETWORK_PUBLISHER_H_
#define EMBEDDEDIPC_PREVIEW_NETWORK_PUBLISHER_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <string>
#include <vector>

#include "embeddedipc/encoder/mpp_video_encoder.h"

namespace EMBEDDEDIPC::PREVIEW {

enum class PreviewProtocol { kRtmp, kRtsp };

struct PreviewConfig {
  std::string url;
  std::size_t packet_limit = 30;
  std::size_t byte_limit = 4 * 1024 * 1024;
  std::chrono::milliseconds io_timeout{3000};
  std::chrono::milliseconds retry_delay{1000};
  PreviewProtocol protocol = PreviewProtocol::kRtmp;
};

inline void ValidatePreviewCodec(PreviewProtocol protocol, ENCODER::VideoCodec codec) {
  if (protocol == PreviewProtocol::kRtmp && codec != ENCODER::VideoCodec::kH264) {
    throw std::invalid_argument("RTMP preview requires H.264. Use RTSP for H.265 preview");
  }
}

inline void ValidatePreviewDestination(const PreviewConfig& config) {
  const bool rtsp = config.protocol == PreviewProtocol::kRtsp;
  const std::string_view scheme = rtsp ? "rtsp://" : "rtmp://";
  if (config.url.compare(0, scheme.size(), scheme) != 0 ||
      config.url.size() <= scheme.size()) {
    throw std::invalid_argument(rtsp ? "preview requires an rtsp:// URL"
                                     : "preview requires an rtmp:// URL");
  }
}

struct PreviewResult {
  std::uint64_t connections = 0;
  std::uint64_t connection_failures = 0;
  std::uint64_t send_failures = 0;
  std::uint64_t overflow_resets = 0;
  std::uint64_t sent_packets = 0;
  std::uint64_t sent_bytes = 0;
  std::uint64_t discarded_packets = 0;
  std::size_t peak_packets = 0;
  std::size_t peak_bytes = 0;
  std::string last_network_error;
  std::string worker_error;
};

// Single producer. The worker owns the muxer and network session.
class NetworkPublisher {
 public:
  NetworkPublisher(const PreviewConfig& config, const ENCODER::EncoderFormat& format,
                const std::vector<std::uint8_t>& headers);
  ~NetworkPublisher();
  NetworkPublisher(const NetworkPublisher&) = delete;
  NetworkPublisher& operator=(const NetworkPublisher&) = delete;

  // Never waits for the network. A full queue abandons the current session.
  void Publish(const std::shared_ptr<const ENCODER::EncodedPacket>& packet);
  // May run concurrently with Publish. Join and Result are owner-thread only.
  void RequestStop();
  void Join();
  bool Failed() const noexcept;
  const PreviewResult& Result() const noexcept;

 private:
  class Worker;
  std::unique_ptr<Worker> m_worker;
};

}  // namespace EMBEDDEDIPC::PREVIEW
#endif  // EMBEDDEDIPC_PREVIEW_NETWORK_PUBLISHER_H_
