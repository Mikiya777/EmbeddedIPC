#ifndef EMBEDDEDIPC_PREVIEW_RTMP_PUBLISHER_H_
#define EMBEDDEDIPC_PREVIEW_RTMP_PUBLISHER_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "embeddedipc/encoder/mpp_h264_encoder.h"

namespace EMBEDDEDIPC::PREVIEW {

struct RtmpConfig {
  std::string url;
  std::size_t packet_limit = 30;
  std::size_t byte_limit = 4 * 1024 * 1024;
  std::chrono::milliseconds io_timeout{3000};
  std::chrono::milliseconds retry_delay{1000};
};

struct RtmpResult {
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

// Single producer. The worker owns the FLV muxer and RTMP connection.
class RtmpPublisher {
 public:
  RtmpPublisher(const RtmpConfig& config, const ENCODER::EncoderFormat& format,
                const std::vector<std::uint8_t>& headers);
  ~RtmpPublisher();
  RtmpPublisher(const RtmpPublisher&) = delete;
  RtmpPublisher& operator=(const RtmpPublisher&) = delete;

  // Never waits for the network. A full queue abandons the current session.
  void Publish(const std::shared_ptr<const ENCODER::EncodedPacket>& packet);
  // May run concurrently with Publish. Join and Result are owner-thread only.
  void RequestStop();
  void Join();
  bool Failed() const noexcept;
  const RtmpResult& Result() const noexcept;

 private:
  class Worker;
  std::unique_ptr<Worker> m_worker;
};

}  // namespace EMBEDDEDIPC::PREVIEW
#endif  // EMBEDDEDIPC_PREVIEW_RTMP_PUBLISHER_H_
