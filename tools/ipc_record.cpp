#include <pthread.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include "embeddedipc/pipeline/recording_pipeline.h"

namespace {
namespace PIPELINE = EMBEDDEDIPC::PIPELINE;

class StopSignals {
 public:
  StopSignals() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    const int error = pthread_sigmask(SIG_BLOCK, &mask, nullptr);
    if (error != 0)
      throw std::system_error(error, std::generic_category(), "block signals");
    m_fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (m_fd == -1)
      throw std::system_error(errno, std::generic_category(), "signalfd");
  }
  ~StopSignals() noexcept { close(m_fd); }
  StopSignals(const StopSignals&) = delete;
  StopSignals& operator=(const StopSignals&) = delete;
  int Get() const noexcept { return m_fd; }

 private:
  int m_fd = -1;
};

int Positive(std::string_view text) {
  int value = 0;
  const auto parsed =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
      value <= 0) {
    throw std::invalid_argument("numeric arguments must be positive integers");
  }
  return value;
}

void Usage() {
  std::cout
      << "Usage: ipc_record OUTPUT.h264 [SECONDS [BPS [GOP [cbr|vbr "
         "[QUEUE_BYTES]]]]]\n"
         "Defaults: 600 seconds, 4000000 bps, GOP 60, cbr, 8388608 queue "
         "bytes.\n"
         "Captures /dev/video0 at 1632x1224 NV12 onto mounted /media/usb0.\n"
         "Output must not exist. SIGINT/SIGTERM stops and drains the "
         "recording.\n";
}
}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    Usage();
    return EXIT_SUCCESS;
  }
  if (argc < 2 || argc > 7) {
    Usage();
    return EXIT_FAILURE;
  }
  try {
    PIPELINE::RecordingConfig config;
    config.file.path = argv[1];
    if (argc > 2) config.duration = std::chrono::seconds{Positive(argv[2])};
    if (argc > 3) config.encoder.target_bps = Positive(argv[3]);
    if (argc > 4) config.encoder.gop = Positive(argv[4]);
    if (argc > 5) {
      const std::string_view mode = argv[5];
      if (mode != "cbr" && mode != "vbr")
        throw std::invalid_argument("mode must be cbr or vbr");
      config.encoder.rate_control =
          mode == "cbr" ? EMBEDDEDIPC::ENCODER::RateControl::kCbr
                        : EMBEDDEDIPC::ENCODER::RateControl::kVbr;
    }
    if (argc > 6) config.output_byte_limit = Positive(argv[6]);
    const StopSignals stop;
    std::cout << "recording=" << config.file.path
              << " seconds=" << config.duration.count()
              << " target_bps=" << config.encoder.target_bps
              << " input_slots=" << config.encoder.input_slots
              << " output_byte_limit=" << config.output_byte_limit << std::endl;
    const auto result = PIPELINE::Record(config, stop.Get());
    const auto& stats = result.capture;
    std::cout << "dequeued=" << stats.dequeued_frames
              << " valid=" << stats.valid_frames
              << " prepared=" << stats.delivered_frames
              << " returned=" << stats.returned_buffers
              << " sequence_gaps=" << stats.sequence_gaps
              << " invalid=" << stats.invalid_frames
              << " input_drops=" << stats.backpressure_drops
              << " wait_timeouts=" << stats.wait_timeouts
              << " encoded=" << result.encoded_frames
              << " written=" << result.written_frames
              << " bytes=" << result.written_bytes
              << " output_rejections=" << result.output_rejections
              << " input_peak=" << result.input_peak_frames
              << " output_peak=" << result.output_peak_packets
              << " output_peak_bytes=" << result.output_peak_bytes
              << " encode_p50_ms=" << result.encode_p50_ms
              << " encode_p95_ms=" << result.encode_p95_ms
              << " encode_max_ms=" << result.encode_max_ms
              << " elapsed_ms=" << result.elapsed.count() << '\n';
    if (!result.error.empty()) {
      std::cerr << "recording failed: " << result.error << '\n';
      return EXIT_FAILURE;
    }
    std::cout << "recording completed and synchronized\n";
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "recording failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
