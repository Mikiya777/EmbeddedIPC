#ifndef EMBEDDEDIPC_CAPTURE_V4L2_CAPTURE_H_
#define EMBEDDEDIPC_CAPTURE_V4L2_CAPTURE_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "embeddedipc/video/nv12.h"

namespace EMBEDDEDIPC::CAPTURE {

struct CaptureConfig {
  std::string device = "/dev/video0";
  std::uint32_t width = 1632;
  std::uint32_t height = 1224;
  std::uint32_t requested_buffers = 4;
  std::chrono::milliseconds wait_interval{500};
  std::chrono::milliseconds no_frame_timeout{2000};
};

struct CaptureFormat {
  std::string driver;
  std::string node_name;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t stride = 0;
  std::uint32_t image_size = 0;
  std::uint32_t colorspace = 0;
  std::uint32_t transfer_function = 0;
  std::uint32_t ycbcr_encoding = 0;
  std::uint32_t quantization = 0;
};

// A read-only NV12 frame. The plane pointers are valid only in the consumer.
struct FrameView {
  const std::uint8_t* y = nullptr;
  const std::uint8_t* uv = nullptr;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t stride = 0;
  std::uint32_t buffer_index = 0;
  std::uint32_t sequence = 0;
  std::size_t data_offset = 0;
  std::size_t payload_size = 0;
  std::uint32_t driver_flags = 0;
  std::chrono::microseconds driver_timestamp{};
  std::chrono::steady_clock::time_point dequeued_at{};
  std::chrono::microseconds pts{};
  bool pts_from_driver = false;

  VIDEO::PlaneView YPlane() const noexcept {
    return {y, static_cast<std::size_t>(stride) * height, stride};
  }
  VIDEO::PlaneView UvPlane() const noexcept {
    const auto luma = YPlane().byte_count;
    return {uv, payload_size >= luma ? payload_size - luma : 0, stride};
  }
};

enum class CaptureResult { kFrame, kDropped, kWaitTimeout, kStopped };

struct CaptureStats {
  std::uint64_t dequeued_frames = 0;
  std::uint64_t valid_frames = 0;
  std::uint64_t delivered_frames = 0;
  std::uint64_t sequence_gaps = 0;
  std::uint64_t sequence_discontinuities = 0;
  std::uint64_t invalid_frames = 0;
  std::uint64_t backpressure_drops = 0;
  std::uint64_t wait_timeouts = 0;
  std::uint64_t returned_buffers = 0;
  std::chrono::nanoseconds total_hold_time{};
  std::chrono::nanoseconds max_hold_time{};
  std::optional<std::uint32_t> last_sequence;
  std::optional<std::chrono::steady_clock::time_point> first_valid_at;
  std::optional<std::chrono::steady_clock::time_point> last_valid_at;
};

// All operations, including the consumer, run on the owning capture thread.
class V4l2Capture {
 public:
  // May copy to a caller-owned slot or decline the frame by returning false.
  // A caller publishes the copy only after NextFrame returns kFrame.
  using FrameConsumer = std::function<bool(const FrameView&)>;

  explicit V4l2Capture(const CaptureConfig& config);
  ~V4l2Capture() noexcept;

  V4l2Capture(const V4l2Capture&) = delete;
  V4l2Capture& operator=(const V4l2Capture&) = delete;

  const CaptureFormat& Format() const noexcept;
  std::size_t BufferCount() const noexcept;
  const CaptureStats& Stats() const noexcept;

  // The optional stop descriptor stays owned by the caller. Readability means
  // stop. The consumer must return promptly and must not reenter Capture.
  // Driver failures throw. Once stopped or failed, destroy this session.
  CaptureResult NextFrame(const FrameConsumer& consumer, int stop_fd = -1);
  void Stop();

 private:
  class Session;
  std::unique_ptr<Session> m_session;
};

}  // namespace EMBEDDEDIPC::CAPTURE

#endif  // EMBEDDEDIPC_CAPTURE_V4L2_CAPTURE_H_
