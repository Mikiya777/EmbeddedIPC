#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include "embeddedipc/capture/v4l2_capture.h"

namespace {

namespace CAPTURE = EMBEDDEDIPC::CAPTURE;
constexpr std::uint64_t sc_default_frame_count = 300;
constexpr std::uint64_t sc_frames_to_log = 4;

// This standalone program has a single thread. SIGINT and SIGTERM stay
// blocked until exit and arrive on the descriptor that Capture polls.
class StopSignal {
 public:
  StopSignal() {
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &signals, nullptr) == -1) {
      throw std::system_error(errno, std::generic_category(), "sigprocmask");
    }
    m_fd = signalfd(-1, &signals, SFD_NONBLOCK | SFD_CLOEXEC);
    if (m_fd == -1) {
      throw std::system_error(errno, std::generic_category(), "signalfd");
    }
  }

  ~StopSignal() noexcept { close(m_fd); }
  StopSignal(const StopSignal&) = delete;
  StopSignal& operator=(const StopSignal&) = delete;

  int Get() const noexcept { return m_fd; }

 private:
  int m_fd = -1;
};

void PrintUsage(std::ostream& output) {
  output << "Usage: ipc_test [device [frame-count]]\n"
         << "Defaults: /dev/video0 and " << sc_default_frame_count
         << " frames. Ctrl-C stops an active capture.\n";
}

std::uint64_t ParseFrameCount(std::string_view input) {
  std::uint64_t result = 0;
  const auto conversion =
      std::from_chars(input.data(), input.data() + input.size(), result);
  if (conversion.ec != std::errc{} ||
      conversion.ptr != input.data() + input.size() || result == 0) {
    throw std::invalid_argument("frame-count must be a positive integer");
  }
  return result;
}

void PrintStats(const CAPTURE::CaptureStats& stats) {
  std::cout << "dequeued=" << stats.dequeued_frames
            << " valid=" << stats.valid_frames
            << " delivered=" << stats.delivered_frames
            << " returned=" << stats.returned_buffers
            << " sequence_gaps=" << stats.sequence_gaps
            << " sequence_discontinuities=" << stats.sequence_discontinuities
            << " invalid=" << stats.invalid_frames
            << " backpressure_drops=" << stats.backpressure_drops
            << " wait_timeouts=" << stats.wait_timeouts;
  if (stats.valid_frames > 1 && stats.first_valid_at && stats.last_valid_at) {
    const std::chrono::duration<double> elapsed =
        *stats.last_valid_at - *stats.first_valid_at;
    if (elapsed.count() > 0) {
      std::cout << " observed_fps="
                << static_cast<double>(stats.valid_frames - 1) / elapsed.count();
    }
  }
  if (stats.returned_buffers != 0) {
    using Us = std::chrono::duration<double, std::micro>;
    std::cout << " hold_avg_us="
              << Us(stats.total_hold_time).count() /
                     static_cast<double>(stats.returned_buffers)
              << " hold_max_us=" << Us(stats.max_hold_time).count();
  }
  std::cout << '\n';
}

struct FrameLog {
  std::uint32_t index;
  std::uint32_t sequence;
  std::size_t data_offset;
  std::size_t payload_size;
  std::uint32_t flags;
  std::chrono::microseconds driver_timestamp;
  std::chrono::microseconds pts;
  bool pts_from_driver;
};

void RunCapture(const CAPTURE::CaptureConfig& config, std::uint64_t frame_count) {
  const StopSignal stop;
  CAPTURE::V4l2Capture capture(config);
  const auto& format = capture.Format();
  std::cout << "device=" << config.device << " driver=" << format.driver
            << " node=" << format.node_name
            << " api=multiplanar memory=MMAP planes=1 format=NV12"
            << " size=" << format.width << 'x' << format.height
            << " stride=" << format.stride << " sizeimage=" << format.image_size
            << " quantization=" << format.quantization
            << " requested_buffers=" << config.requested_buffers
            << " mapped_buffers=" << capture.BufferCount() << '\n';

  FrameLog log{};
  const CAPTURE::V4l2Capture::FrameConsumer consume =
      [&log](const CAPTURE::FrameView& frame) {
        log = {frame.buffer_index, frame.sequence, frame.data_offset,
               frame.payload_size, frame.driver_flags, frame.driver_timestamp,
               frame.pts, frame.pts_from_driver};
        return true;
      };

  bool stopped = false;
  try {
    while (capture.Stats().delivered_frames < frame_count) {
      const auto result = capture.NextFrame(consume, stop.Get());
      if (result == CAPTURE::CaptureResult::kStopped) {
        stopped = true;
        break;
      }
      if (result == CAPTURE::CaptureResult::kFrame &&
          capture.Stats().delivered_frames <= sc_frames_to_log) {
        std::cout << "index=" << log.index << " seq=" << log.sequence
                  << " offset=" << log.data_offset
                  << " payload=" << log.payload_size << " flags=0x" << std::hex
                  << log.flags << std::dec
                  << " driver_ts_us=" << log.driver_timestamp.count()
                  << " pts_us=" << log.pts.count()
                  << " pts_clock=" << (log.pts_from_driver ? "driver" : "dequeue")
                  << '\n';
      }
    }
    capture.Stop();
  } catch (...) {
    PrintStats(capture.Stats());
    throw;
  }
  PrintStats(capture.Stats());
  std::cout << "capture ended: " << (stopped ? "stop requested" : "frame limit")
            << '\n';
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    PrintUsage(std::cout);
    return EXIT_SUCCESS;
  }
  if (argc > 3) {
    PrintUsage(std::cerr);
    return EXIT_FAILURE;
  }

  try {
    CAPTURE::CaptureConfig config;
    if (argc >= 2) {
      config.device = argv[1];
    }
    const auto frame_count =
        argc == 3 ? ParseFrameCount(argv[2]) : sc_default_frame_count;
    RunCapture(config, frame_count);
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "capture failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
