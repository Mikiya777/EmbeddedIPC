#include <linux/videodev2.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "embeddedipc/capture/v4l2_capture.h"

namespace {
namespace CAPTURE = EMBEDDEDIPC::CAPTURE;
constexpr std::uint64_t sc_mib = 1024 * 1024;
constexpr std::uint64_t sc_max_sample_bytes = 512 * sc_mib;

struct CloseFile {
  void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};
using File = std::unique_ptr<std::FILE, CloseFile>;

File Open(const std::string& path) {
  File file(std::fopen(path.c_str(), "wbx"));
  if (!file) throw std::system_error(errno, std::generic_category(), "open " + path);
  return file;
}

void CloseChecked(File& file) {
  if (std::fflush(file.get()) != 0 || fdatasync(fileno(file.get())) != 0) {
    throw std::system_error(errno, std::generic_category(), "flush fixture");
  }
  if (std::fclose(file.release()) != 0) {
    throw std::system_error(errno, std::generic_category(), "close fixture");
  }
}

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

std::uint64_t AvailableBytes() {
  std::ifstream input("/proc/meminfo");
  std::string key;
  std::uint64_t kib = 0;
  std::string unit;
  while (input >> key >> kib >> unit) {
    if (key == "MemAvailable:" && unit == "kB") return kib * 1024;
  }
  throw std::runtime_error("cannot determine MemAvailable");
}

struct FrameMetadata {
  std::uint32_t sequence = 0;
  std::int64_t driver_ts_us = 0;
  std::int64_t pts_us = 0;
  bool pts_from_driver = false;
};

struct ClipMetadata {
  CAPTURE::CaptureFormat format;
  CAPTURE::CaptureStats stats;
};

ClipMetadata Collect(const CAPTURE::CaptureConfig& config,
                     std::vector<std::uint8_t>& bytes,
                     std::vector<FrameMetadata>& metadata, int stop_fd) {
  CAPTURE::V4l2Capture capture(config);
  const auto format = capture.Format();
  if (format.quantization != V4L2_QUANTIZATION_FULL_RANGE &&
      format.quantization != V4L2_QUANTIZATION_LIM_RANGE) {
    throw std::runtime_error("fixture needs an explicit full/limited color range");
  }
  const auto width = static_cast<std::size_t>(format.width);
  const auto height = static_cast<std::size_t>(format.height);
  const auto frame_bytes = width * height * 3 / 2;
  if (frame_bytes != bytes.size() / metadata.size()) {
    throw std::runtime_error("camera format differs from allocated fixture");
  }
  std::size_t index = 0;
  const CAPTURE::V4l2Capture::FrameConsumer consume =
      [&](const CAPTURE::FrameView& frame) {
        auto* output = bytes.data() + index * frame_bytes;
        for (std::size_t row = 0; row < height; ++row) {
          std::memcpy(output + row * width, frame.y + row * frame.stride, width);
        }
        output += width * height;
        for (std::size_t row = 0; row < height / 2; ++row) {
          std::memcpy(output + row * width, frame.uv + row * frame.stride, width);
        }
        metadata[index] = {frame.sequence, frame.driver_timestamp.count(),
                           frame.pts.count(), frame.pts_from_driver};
        return true;
      };
  while (index < metadata.size()) {
    const auto result = capture.NextFrame(consume, stop_fd);
    if (result == CAPTURE::CaptureResult::kStopped) {
      throw std::runtime_error("capture stopped; fixture is incomplete");
    }
    const auto& stats = capture.Stats();
    if (stats.sequence_gaps || stats.sequence_discontinuities ||
        stats.invalid_frames || result == CAPTURE::CaptureResult::kDropped) {
      throw std::runtime_error("capture gap or invalid frame; retry with a new prefix");
    }
    if (result == CAPTURE::CaptureResult::kFrame) {
      if (index && metadata[index].pts_us <= metadata[index - 1].pts_us) {
        throw std::runtime_error("capture PTS is not increasing");
      }
      ++index;  // NextFrame has returned the V4L2 slot successfully.
    }
  }
  capture.Stop();
  const auto stats = capture.Stats();
  if (stats.returned_buffers != metadata.size()) {
    throw std::runtime_error("fixture slot accounting mismatch");
  }
  return {format, stats};  // Destroy Capture before any data file writes.
}

void Run(const std::string& prefix, std::size_t count, const char* device) {
  if (prefix.empty()) throw std::invalid_argument("prefix must not be empty");
  const StopSignal stop;
  CAPTURE::CaptureConfig config;
  config.device = device;
  const auto frame_bytes = static_cast<std::uint64_t>(config.width) *
                           config.height * 3 / 2;
  const auto available = AvailableBytes();
  const auto budget = std::min(sc_max_sample_bytes, available / 2);
  if (count > budget / frame_bytes) {
    throw std::runtime_error("sample exceeds min(512 MiB, MemAvailable/2); use fewer frames");
  }
  auto raw = Open(prefix + ".nv12");
  auto csv = Open(prefix + ".capture.csv");
  auto json = Open(prefix + ".capture.json");
  std::vector<std::uint8_t> bytes(frame_bytes * count);
  std::vector<FrameMetadata> frames(count);
  std::cout << "capture_start frames=" << count << " memory_bytes=" << bytes.size()
            << " available_bytes=" << available << std::endl;
  const auto clip = Collect(config, bytes, frames, stop.Get());
  std::cout << "capture_stopped; saving fixture" << std::endl;
  if (std::fwrite(bytes.data(), 1, bytes.size(), raw.get()) != bytes.size()) {
    throw std::runtime_error("write NV12 fixture failed");
  }
  CloseChecked(raw);
  if (std::fputs("index,sequence,driver_ts_us,pts_us,pts_from_driver\n", csv.get()) == EOF) {
    throw std::runtime_error("write capture header failed");
  }
  for (std::size_t i = 0; i < count; ++i) {
    const auto& frame = frames[i];
    if (std::fprintf(csv.get(), "%zu,%u,%" PRId64 ",%" PRId64 ",%d\n", i,
                     frame.sequence, frame.driver_ts_us, frame.pts_us,
                     frame.pts_from_driver ? 1 : 0) < 0) {
      throw std::runtime_error("write capture metadata failed");
    }
  }
  CloseChecked(csv);
  const auto elapsed_us = frames.back().pts_us - frames.front().pts_us;
  const auto observed_fps = count > 1 && elapsed_us > 0
      ? (count - 1) * 1000000.0 / elapsed_us : 0.0;
  const auto fps_json = count > 1 ? std::to_string(observed_fps) : "null";
  if (std::fprintf(json.get(),
       "{\n  \"schema_version\": 1, \"status\": \"complete\",\n"
       "  \"width\": %u, \"height\": %u, \"source_stride\": %u,\n"
       "  \"frames\": %zu, \"frame_bytes\": %" PRIu64 ", \"bytes\": %zu,\n"
       "  \"color_range\": \"%s\", \"observed_fps\": %s,\n"
       "  \"sequence_gaps\": %" PRIu64 ", \"returned_buffers\": %" PRIu64 "\n}\n",
       clip.format.width, clip.format.height, clip.format.stride, count,
       frame_bytes, bytes.size(),
       clip.format.quantization == V4L2_QUANTIZATION_FULL_RANGE ? "full" : "limited",
       fps_json.c_str(), clip.stats.sequence_gaps, clip.stats.returned_buffers) < 0) {
    throw std::runtime_error("write capture summary failed");
  }
  CloseChecked(json);
  std::cout << "fixture_complete frames=" << count << " bytes=" << bytes.size()
            << " observed_fps=" << observed_fps << '\n';
}

void Usage(std::ostream& output) {
  output << "Usage: ipc_capture_fixture PREFIX [FRAME_COUNT [DEVICE]]\n"
            "Defaults: 120 frames, /dev/video0, 1632x1224 NV12.\n"
            "Creates PREFIX.nv12, PREFIX.capture.csv and PREFIX.capture.json.\n"
            "Outputs must not exist. Captures in RAM, then stops and saves.\n";
}
}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    Usage(std::cout);
    return EXIT_SUCCESS;
  }
  if (argc < 2 || argc > 4) {
    Usage(std::cerr);
    return EXIT_FAILURE;
  }
  try {
    std::size_t count = 120;
    if (argc > 2) {
      const std::string_view text = argv[2];
      const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
      if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !count) {
        throw std::invalid_argument("frame count must be a positive integer");
      }
    }
    Run(argv[1], count, argc > 3 ? argv[3] : "/dev/video0");
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "fixture failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
