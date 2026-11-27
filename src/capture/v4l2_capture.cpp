#include "embeddedipc/capture/v4l2_capture.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace EMBEDDEDIPC::CAPTURE {
namespace {

using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::microseconds;
using Milliseconds = std::chrono::milliseconds;

constexpr auto sc_capture_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
constexpr auto sc_memory_type = V4L2_MEMORY_MMAP;
constexpr std::uint32_t sc_plane_count = 1;
constexpr short sc_poll_error = POLLERR | POLLHUP | POLLNVAL;

[[noreturn]] void ThrowSystemError(const char* operation, int error = errno) {
  throw std::system_error(error, std::generic_category(), operation);
}

int RetryIoctl(int fd, unsigned long request, void* argument) noexcept {
  int result;
  do {
    result = ioctl(fd, request, argument);
  } while (result == -1 && errno == EINTR);
  return result;
}

void CheckedIoctl(int fd, unsigned long request, void* argument,
                  const char* operation) {
  if (RetryIoctl(fd, request, argument) == -1) {
    ThrowSystemError(operation);
  }
}

void SetBuffer(v4l2_buffer& buffer, v4l2_plane& plane) noexcept {
  buffer.type = sc_capture_type;
  buffer.memory = sc_memory_type;
  buffer.length = sc_plane_count;
  buffer.m.planes = &plane;
}

int QueueBuffer(int fd, std::uint32_t index) noexcept {
  v4l2_buffer buffer{};
  v4l2_plane plane{};
  SetBuffer(buffer, plane);
  buffer.index = index;
  return RetryIoctl(fd, VIDIOC_QBUF, &buffer);
}

class DeviceFd {
 public:
  explicit DeviceFd(const char* path)
      : m_fd(open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC)) {
    if (m_fd == -1) {
      const int error = errno;
      throw std::system_error(error, std::generic_category(),
                              std::string("open ") + path);
    }
  }

  ~DeviceFd() noexcept { close(m_fd); }
  DeviceFd(const DeviceFd&) = delete;
  DeviceFd& operator=(const DeviceFd&) = delete;
  int Get() const noexcept { return m_fd; }

 private:
  int m_fd;
};

struct Unmap {
  std::size_t length;

  void operator()(void* address) const noexcept { munmap(address, length); }
};

using Mapping = std::unique_ptr<void, Unmap>;

// Once dequeued, a valid buffer goes back on every exit from its scope.
class BufferLease {
 public:
  BufferLease(int fd, std::uint32_t index) noexcept : m_fd(fd), m_index(index) {}
  ~BufferLease() noexcept {
    if (m_active) {
      QueueBuffer(m_fd, m_index);
    }
  }
  BufferLease(const BufferLease&) = delete;
  BufferLease& operator=(const BufferLease&) = delete;

  void Return() {
    m_active = false;
    if (QueueBuffer(m_fd, m_index) == -1) {
      ThrowSystemError("VIDIOC_QBUF");
    }
  }

 private:
  int m_fd;
  std::uint32_t m_index;
  bool m_active = true;
};

std::string Fourcc(std::uint32_t value) {
  std::string name;
  for (int shift = 0; shift < 32; shift += 8) {
    const auto character = static_cast<char>((value >> shift) & 0xff);
    name += character >= ' ' && character <= '~' ? character : '?';
  }
  return name;
}

template <std::size_t Size>
std::string DeviceString(const __u8 (&value)[Size]) {
  const auto* chars = reinterpret_cast<const char*>(value);
  const std::string_view bounded(chars, Size);
  return std::string(bounded.substr(0, bounded.find('\0')));
}

bool StopIsReady(const pollfd& descriptor) {
  if ((descriptor.revents & POLLIN) != 0) {
    return true;
  }
  if ((descriptor.revents & sc_poll_error) != 0) {
    throw std::runtime_error("capture stop descriptor failed");
  }
  return false;
}

bool StopRequested(int stop_fd) {
  if (stop_fd < 0) {
    return false;
  }
  pollfd descriptor{stop_fd, POLLIN, 0};
  int result;
  do {
    result = poll(&descriptor, 1, 0);
  } while (result == -1 && errno == EINTR);
  if (result == -1) {
    ThrowSystemError("poll capture stop");
  }
  return StopIsReady(descriptor);
}

}  // namespace

class V4l2Capture::Session {
 public:
  explicit Session(const CaptureConfig& config)
      : m_config(config), m_device(config.device.c_str()) {
    ReadFormat();
    MapBuffers();
    auto type = sc_capture_type;
    CheckedIoctl(m_device.Get(), VIDIOC_STREAMON, &type, "VIDIOC_STREAMON");
    m_streaming = true;
    m_started_at = Clock::now();
  }

  ~Session() noexcept { StreamOff(); }

  const CaptureFormat& Format() const noexcept { return m_format; }
  const CaptureStats& Stats() const noexcept { return m_stats; }
  std::size_t BufferCount() const noexcept { return m_buffers.size(); }

  CaptureResult NextFrame(const FrameConsumer& consumer, int stop_fd);
  void Stop() {
    if (StreamOff() == -1) {
      ThrowSystemError("VIDIOC_STREAMOFF");
    }
  }

 private:
  void ReadFormat();
  void MapBuffers();
  int StreamOff() noexcept;

  CaptureResult ReadDequeued(const v4l2_buffer& buffer, const v4l2_plane& plane,
                             const FrameConsumer& consumer, int stop_fd);
  void RecordSequence(std::uint32_t sequence) noexcept;
  void SetPresentationTime(FrameView& frame) noexcept;
  void CheckNoFrameDeadline(Clock::time_point now) const;

  CaptureConfig m_config;
  DeviceFd m_device;
  std::vector<Mapping> m_buffers;
  CaptureFormat m_format;
  std::size_t m_y_size = 0;
  std::size_t m_min_payload = 0;
  bool m_streaming = false;
  Clock::time_point m_started_at{};
  CaptureStats m_stats;
  std::optional<Microseconds> m_driver_origin;
  Microseconds m_last_driver_timestamp{};
  Microseconds m_last_pts{};
};

void V4l2Capture::Session::ReadFormat() {
  const int fd = m_device.Get();
  v4l2_capability caps{};
  CheckedIoctl(fd, VIDIOC_QUERYCAP, &caps, "VIDIOC_QUERYCAP");
  const auto flags = (caps.capabilities & V4L2_CAP_DEVICE_CAPS) != 0
                         ? caps.device_caps
                         : caps.capabilities;
  constexpr auto sc_required = V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_STREAMING;
  if ((flags & sc_required) != sc_required) {
    throw std::runtime_error("device lacks multiplanar streaming capture");
  }

  v4l2_format format{};
  format.type = sc_capture_type;
  CheckedIoctl(fd, VIDIOC_G_FMT, &format, "VIDIOC_G_FMT");
  const auto& pix = format.fmt.pix_mp;
  if (pix.width != m_config.width || pix.height != m_config.height ||
      pix.pixelformat != V4L2_PIX_FMT_NV12 || pix.field != V4L2_FIELD_NONE ||
      pix.num_planes != sc_plane_count) {
    throw std::runtime_error(
        "expected progressive " + std::to_string(m_config.width) + "x" +
        std::to_string(m_config.height) + " NV12 with one memory plane; got " +
        std::to_string(pix.width) + "x" + std::to_string(pix.height) + " " +
        Fourcc(pix.pixelformat) + " field=" + std::to_string(pix.field) +
        " planes=" + std::to_string(pix.num_planes));
  }

  const auto stride = pix.plane_fmt[0].bytesperline;
  const auto image_size = pix.plane_fmt[0].sizeimage;
  const auto luma_size = std::uint64_t{stride} * pix.height;
  if (stride < pix.width || stride % 2 != 0 || luma_size > image_size ||
      luma_size / 2 > image_size - luma_size) {
    throw std::runtime_error("invalid NV12 layout: stride=" +
                             std::to_string(stride) + " sizeimage=" +
                             std::to_string(image_size));
  }
  m_y_size = static_cast<std::size_t>(luma_size);
  m_min_payload = m_y_size + m_y_size / 2;
  m_format = {DeviceString(caps.driver),
              DeviceString(caps.card),
              pix.width,
              pix.height,
              stride,
              image_size,
              pix.colorspace,
              pix.xfer_func,
              pix.ycbcr_enc,
              pix.quantization};
}

void V4l2Capture::Session::MapBuffers() {
  const int fd = m_device.Get();
  v4l2_requestbuffers request{};
  request.count = m_config.requested_buffers;
  request.type = sc_capture_type;
  request.memory = sc_memory_type;
  CheckedIoctl(fd, VIDIOC_REQBUFS, &request, "VIDIOC_REQBUFS");
  if (request.count == 0) {
    throw std::runtime_error("VIDIOC_REQBUFS returned no buffers");
  }

  m_buffers.reserve(request.count);
  for (std::uint32_t index = 0; index < request.count; ++index) {
    v4l2_plane plane{};
    v4l2_buffer buffer{};
    SetBuffer(buffer, plane);
    buffer.index = index;
    CheckedIoctl(fd, VIDIOC_QUERYBUF, &buffer, "VIDIOC_QUERYBUF");
    if (buffer.length != sc_plane_count || plane.length < m_format.image_size) {
      throw std::runtime_error("VIDIOC_QUERYBUF returned an invalid mapping");
    }
    void* address = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, plane.m.mem_offset);
    if (address == MAP_FAILED) {
      ThrowSystemError("mmap V4L2 buffer");
    }
    Mapping mapping(address, Unmap{plane.length});
    m_buffers.push_back(std::move(mapping));
  }

  for (std::uint32_t index = 0; index < request.count; ++index) {
    if (QueueBuffer(fd, index) == -1) {
      ThrowSystemError("VIDIOC_QBUF during startup");
    }
  }
}

int V4l2Capture::Session::StreamOff() noexcept {
  if (!m_streaming) {
    return 0;
  }
  auto type = sc_capture_type;
  const int result = RetryIoctl(m_device.Get(), VIDIOC_STREAMOFF, &type);
  if (result == 0) {
    m_streaming = false;
  }
  return result;
}

void V4l2Capture::Session::CheckNoFrameDeadline(Clock::time_point now) const {
  const auto last_valid = m_stats.last_valid_at.value_or(m_started_at);
  if (now - last_valid >= m_config.no_frame_timeout) {
    const auto elapsed = std::chrono::duration_cast<Milliseconds>(now - last_valid);
    throw std::runtime_error(
        "no usable V4L2 frame for " + std::to_string(elapsed.count()) +
        " ms; last sequence=" +
        (m_stats.last_sequence ? std::to_string(*m_stats.last_sequence) : "none") +
        ", invalid frames=" + std::to_string(m_stats.invalid_frames));
  }
}

CaptureResult V4l2Capture::Session::NextFrame(const FrameConsumer& consumer,
                                             int stop_fd) {
  if (!m_streaming) {
    throw std::logic_error("capture session is stopped");
  }
  const auto wait_deadline = Clock::now() + m_config.wait_interval;
  const auto no_frame_deadline =
      m_stats.last_valid_at.value_or(m_started_at) + m_config.no_frame_timeout;
  const auto deadline = std::min(wait_deadline, no_frame_deadline);
  pollfd descriptors[] = {{m_device.Get(), POLLIN, 0}, {stop_fd, POLLIN, 0}};
  for (;;) {
    const auto remaining = std::chrono::ceil<Milliseconds>(deadline - Clock::now());
    const auto wait_ms = std::max(0, static_cast<int>(remaining.count()));
    const int ready = poll(descriptors, 2, wait_ms);
    if (ready == -1) {
      if (errno == EINTR) {
        continue;
      }
      ThrowSystemError("poll V4L2");
    }
    if (StopIsReady(descriptors[1])) {
      return CaptureResult::kStopped;
    }

    const auto now = Clock::now();
    CheckNoFrameDeadline(now);
    if ((descriptors[0].revents & sc_poll_error) != 0) {
      throw std::runtime_error("V4L2 device reported a poll error");
    }
    if (ready == 0 || now >= wait_deadline) {
      ++m_stats.wait_timeouts;
      return CaptureResult::kWaitTimeout;
    }
    if ((descriptors[0].revents & POLLIN) == 0) {
      continue;
    }
    v4l2_plane plane{};
    v4l2_buffer buffer{};
    SetBuffer(buffer, plane);
    if (ioctl(m_device.Get(), VIDIOC_DQBUF, &buffer) == -1) {
      if (errno == EAGAIN || errno == EINTR) {
        continue;
      }
      ThrowSystemError("VIDIOC_DQBUF");
    }
    return ReadDequeued(buffer, plane, consumer, stop_fd);
  }
}

CaptureResult V4l2Capture::Session::ReadDequeued(const v4l2_buffer& buffer,
                                                const v4l2_plane& plane,
                                                const FrameConsumer& consumer,
                                                int stop_fd) {
  const auto dequeued_at = Clock::now();
  if (buffer.index >= m_buffers.size()) {
    throw std::runtime_error("VIDIOC_DQBUF returned an invalid buffer index");
  }
  BufferLease lease(m_device.Get(), buffer.index);
  ++m_stats.dequeued_frames;
  RecordSequence(buffer.sequence);

  const auto& mapping = m_buffers[buffer.index];
  const bool valid = (buffer.flags & V4L2_BUF_FLAG_ERROR) == 0 &&
                     buffer.length == sc_plane_count &&
                     plane.data_offset <= plane.bytesused &&
                     plane.bytesused <= mapping.get_deleter().length &&
                     plane.bytesused - plane.data_offset >= m_min_payload;
  bool accepted = false;
  if (valid) {
    const auto* image =
        static_cast<const std::uint8_t*>(mapping.get()) + plane.data_offset;
    FrameView frame{};
    frame.y = image;
    frame.uv = image + m_y_size;
    frame.width = m_format.width;
    frame.height = m_format.height;
    frame.stride = m_format.stride;
    frame.buffer_index = buffer.index;
    frame.sequence = buffer.sequence;
    frame.data_offset = plane.data_offset;
    frame.payload_size = plane.bytesused - plane.data_offset;
    frame.driver_flags = buffer.flags;
    frame.driver_timestamp = std::chrono::seconds(buffer.timestamp.tv_sec) +
                             Microseconds(buffer.timestamp.tv_usec);
    frame.dequeued_at = dequeued_at;
    SetPresentationTime(frame);
    ++m_stats.valid_frames;
    m_stats.last_valid_at = dequeued_at;
    accepted = consumer(frame);
  } else {
    ++m_stats.invalid_frames;
  }

  lease.Return();
  const auto hold = std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now() - dequeued_at);
  ++m_stats.returned_buffers;
  m_stats.total_hold_time += hold;
  m_stats.max_hold_time = std::max(m_stats.max_hold_time, hold);

  if (StopRequested(stop_fd)) {
    return CaptureResult::kStopped;
  }
  if (!valid) {
    CheckNoFrameDeadline(Clock::now());
    return CaptureResult::kDropped;
  }
  if (!accepted) {
    ++m_stats.backpressure_drops;
    return CaptureResult::kDropped;
  }
  ++m_stats.delivered_frames;
  return CaptureResult::kFrame;
}

void V4l2Capture::Session::RecordSequence(std::uint32_t sequence) noexcept {
  if (m_stats.last_sequence) {
    const std::uint32_t distance = sequence - *m_stats.last_sequence;
    if (distance == 0 || distance >= 0x80000000u) {
      ++m_stats.sequence_discontinuities;
    } else {
      m_stats.sequence_gaps += distance - 1;
    }
  }
  m_stats.last_sequence = sequence;
}

void V4l2Capture::Session::SetPresentationTime(FrameView& frame) noexcept {
  const bool driver_monotonic =
      (frame.driver_flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) ==
          V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC &&
      frame.driver_timestamp > Microseconds::zero();
  if (!m_stats.first_valid_at) {
    m_stats.first_valid_at = frame.dequeued_at;
    if (driver_monotonic) {
      m_driver_origin = frame.driver_timestamp;
      m_last_driver_timestamp = frame.driver_timestamp;
      frame.pts_from_driver = true;
    }
    return;
  }

  if (m_driver_origin &&
      (!driver_monotonic || frame.driver_timestamp <= m_last_driver_timestamp)) {
    m_driver_origin.reset();
  }
  frame.pts_from_driver = m_driver_origin.has_value();
  if (m_driver_origin) {
    frame.pts = frame.driver_timestamp - *m_driver_origin;
    m_last_driver_timestamp = frame.driver_timestamp;
  } else {
    frame.pts = std::chrono::duration_cast<Microseconds>(
        frame.dequeued_at - *m_stats.first_valid_at);
  }
  frame.pts = std::max(frame.pts, m_last_pts + Microseconds{1});
  m_last_pts = frame.pts;
}

V4l2Capture::V4l2Capture(const CaptureConfig& config) {
  if (config.device.empty() || config.width == 0 || config.height == 0 ||
      config.width % 2 != 0 || config.height % 2 != 0 ||
      config.requested_buffers == 0 ||
      config.wait_interval <= Milliseconds::zero() ||
      config.no_frame_timeout < config.wait_interval ||
      config.no_frame_timeout.count() > std::numeric_limits<int>::max()) {
    throw std::invalid_argument("invalid V4L2 capture configuration");
  }
  m_session = std::make_unique<Session>(config);
}

V4l2Capture::~V4l2Capture() noexcept = default;

const CaptureFormat& V4l2Capture::Format() const noexcept {
  return m_session->Format();
}

std::size_t V4l2Capture::BufferCount() const noexcept {
  return m_session->BufferCount();
}

const CaptureStats& V4l2Capture::Stats() const noexcept {
  return m_session->Stats();
}

CaptureResult V4l2Capture::NextFrame(const FrameConsumer& consumer,
                                    int stop_fd) {
  return m_session->NextFrame(consumer, stop_fd);
}

void V4l2Capture::Stop() { m_session->Stop(); }

}  // namespace EMBEDDEDIPC::CAPTURE
