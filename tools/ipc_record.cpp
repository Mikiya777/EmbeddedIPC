#include <pthread.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>

#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
extern "C" {
#include <libavutil/log.h>
}
#endif

#include "embeddedipc/pipeline/recording_pipeline.h"
#include "ipc_record_config.h"

namespace {
namespace ENCODER = EMBEDDEDIPC::ENCODER;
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

void Usage() {
  std::cout
      << "Usage: ipc_record OUTPUT [SECONDS [BPS [GOP [cbr|vbr "
         "[QUEUE_BYTES]]]]] [--codec h264|h265]\n"
         "Defaults: H.264, 600 seconds, 4000000 bps, GOP 60, cbr, "
         "8388608 queue bytes.\n"
         "Use .h264 or .h265 for the corresponding elementary stream.\n"
         "Captures /dev/video0 at 1632x1224 NV12 onto mounted /media/usb0.\n"
         "Output must not exist. SIGINT/SIGTERM stops and drains the "
         "recording.\n";
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
  std::cout
      << "       ipc_record --live [--mode both|record|preview] "
         "[--output OUTPUT] [--seconds SECONDS] [--bps BPS] [--codec h264|h265]\n"
         "Legacy RTMP preview uses H.264 and EMBEDDEDIPC_RTMP_URL.\n"
         "       ipc_record --lan [--mode both|record|preview] "
         "[--output OUTPUT] [--seconds SECONDS] [--bps BPS] [--codec h264|h265]\n"
         "Network modes default to both and 4000000 bps.\n"
         "--bps sets the encoder bitrate shared by the active outputs.\n"
         "LAN uses H.265 via RTSP/TCP by default.\n"
         "Add --public-rtsp URL --public-demand FILE for a second, on-demand "
         "H.265 stream at 1000000 bps.\n"
         "Set EMBEDDEDIPC_RTSP_URL to override rtsp://127.0.0.1:8554/live.\n";
#endif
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
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
    constexpr bool network_enabled = true;
#else
    constexpr bool network_enabled = false;
#endif
    const auto config = EMBEDDEDIPC::TOOLS::ParseRecordingConfig(
        argc, argv, network_enabled);
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
    if (config.output_mode != PIPELINE::OutputMode::kRecord || config.public_preview) {
      // FFmpeg can include the authenticated URL in internal diagnostics.
      av_log_set_level(AV_LOG_QUIET);
    }
#endif
    const StopSignals stop;
    std::cout << "recording=" << config.file.path
              << " seconds=" << config.duration.count()
              << " target_bps=" << config.encoder.target_bps
              << " input_slots=" << config.encoder.input_slots
              << " output_byte_limit=" << config.output_byte_limit
              << " codec=" << ENCODER::VideoCodecName(config.encoder.codec)
              << std::endl;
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
    if (config.public_preview) {
      const auto& preview = result.public_preview;
      std::cout << "public_starts=" << preview.starts
                << " public_encoded=" << preview.encoded_frames
                << " public_input_drops=" << preview.input_drops
                << " public_sent_packets=" << preview.sent_packets
                << " public_sent_bytes=" << preview.sent_bytes
                << " public_local_connections=" << preview.connections
                << " public_failures=" << preview.failures
                << " public_local_network_failures=" << preview.network_failures << '\n';
      if (!preview.last_error.empty()) {
        std::cerr << "public preview last error: " << preview.last_error << '\n';
      }
    }
    if (!result.error.empty()) std::cerr << "pipeline failed: " << result.error << '\n';
    return result.Succeeded(config.output_mode) ? EXIT_SUCCESS : EXIT_FAILURE;
  } catch (const std::exception& error) {
    std::cerr << "recording failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
