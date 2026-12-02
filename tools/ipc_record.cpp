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

#ifdef EMBEDDEDIPC_ENABLE_RTMP
extern "C" {
#include <libavutil/log.h>
}
#endif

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
#ifdef EMBEDDEDIPC_ENABLE_RTMP
  std::cout
      << "       ipc_record --live [--mode both|record|preview] "
         "[--output OUTPUT.h264] [--seconds SECONDS]\n"
         "Live mode defaults to both. Supply EMBEDDEDIPC_RTMP_URL in the "
         "environment when preview is enabled.\n";
#endif
}

PIPELINE::RecordingConfig Parse(int argc, char* argv[]) {
  PIPELINE::RecordingConfig config;
#ifdef EMBEDDEDIPC_ENABLE_RTMP
  if (std::string_view(argv[1]) == "--live") {
    config.output_mode = PIPELINE::OutputMode::kBoth;
    for (int i = 2; i < argc; i += 2) {
      if (i + 1 == argc) throw std::invalid_argument("option needs a value");
      const std::string_view key = argv[i], value = argv[i + 1];
      if (key == "--mode") {
        if (value == "record") config.output_mode = PIPELINE::OutputMode::kRecord;
        else if (value == "preview") config.output_mode = PIPELINE::OutputMode::kPreview;
        else if (value == "both") config.output_mode = PIPELINE::OutputMode::kBoth;
        else throw std::invalid_argument("mode must be both, record or preview");
      } else if (key == "--output") {
        config.file.path = value;
      } else if (key == "--seconds") {
        config.duration = std::chrono::seconds{Positive(value)};
      } else {
        throw std::invalid_argument("unknown live option");
      }
    }
    if (config.output_mode != PIPELINE::OutputMode::kPreview &&
        config.file.path.empty()) {
      throw std::invalid_argument("recording needs --output");
    }
    if (config.output_mode == PIPELINE::OutputMode::kPreview &&
        !config.file.path.empty()) {
      throw std::invalid_argument("--output requires recording");
    }
    if (config.output_mode != PIPELINE::OutputMode::kRecord) {
      const char* url = std::getenv("EMBEDDEDIPC_RTMP_URL");
      if (!url || std::string_view(url).substr(0, 7) != "rtmp://" || !url[7]) {
        throw std::invalid_argument("set EMBEDDEDIPC_RTMP_URL to an rtmp:// URL");
      }
      config.preview.url = url;
      // FFmpeg can include the authenticated URL in its internal diagnostics.
      // The application reports operation and error code without that URL.
      av_log_set_level(AV_LOG_QUIET);
    }
    return config;
  }
#else
  if (std::string_view(argv[1]) == "--live") {
    throw std::invalid_argument("this build does not support RTMP preview");
  }
#endif
  if (argc > 7) throw std::invalid_argument("too many recording arguments");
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
  return config;
}
}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    Usage();
    return EXIT_SUCCESS;
  }
  if (argc < 2) {
    Usage();
    return EXIT_FAILURE;
  }
  try {
    const auto config = Parse(argc, argv);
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
    if (config.output_mode != PIPELINE::OutputMode::kPreview) {
      if (result.storage_error.empty() && result.error.empty()) {
        std::cout << "recording completed and synchronized\n";
      } else if (!result.storage_error.empty()) {
        std::cerr << "storage failed: " << result.storage_error << '\n';
      }
    }
    if (config.output_mode != PIPELINE::OutputMode::kRecord) {
      const auto& preview = result.preview;
      std::cout << "preview_connections=" << preview.connections
                << " connect_failures=" << preview.connection_failures
                << " send_failures=" << preview.send_failures
                << " overflow_resets=" << preview.overflow_resets
                << " sent_packets=" << preview.sent_packets
                << " sent_bytes=" << preview.sent_bytes
                << " discarded_packets=" << preview.discarded_packets
                << " peak_packets=" << preview.peak_packets
                << " peak_bytes=" << preview.peak_bytes << '\n';
      if (!preview.last_network_error.empty()) {
        std::cerr << "preview last network error: " << preview.last_network_error << '\n';
      }
      if (!preview.worker_error.empty()) {
        std::cerr << "preview failed: " << preview.worker_error << '\n';
      }
      if (preview.sent_packets == 0) std::cerr << "preview sent no video\n";
    }
    if (!result.error.empty()) std::cerr << "pipeline failed: " << result.error << '\n';
    return result.Succeeded(config.output_mode) ? EXIT_SUCCESS : EXIT_FAILURE;
  } catch (const std::exception& error) {
    std::cerr << "recording failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
