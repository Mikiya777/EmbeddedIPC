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
#include <string>
#include <string_view>
#include <system_error>

#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
extern "C" {
#include <libavutil/log.h>
}
#endif

#include "embeddedipc/pipeline/recording_pipeline.h"
#include "video_codec_option.h"

namespace {
namespace ENCODER = EMBEDDEDIPC::ENCODER;
namespace PIPELINE = EMBEDDEDIPC::PIPELINE;
namespace PREVIEW = EMBEDDEDIPC::PREVIEW;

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
         "Public preview uses H.264 and EMBEDDEDIPC_RTMP_URL.\n"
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

PIPELINE::RecordingConfig Parse(int argc, char* argv[]) {
  PIPELINE::RecordingConfig config;
#ifdef EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW
  const std::string_view entry = argv[1];
  const bool lan = entry == "--lan";
  if (lan || entry == "--live") {
    config.output_mode = PIPELINE::OutputMode::kBoth;
    if (lan) {
      config.encoder.codec = ENCODER::VideoCodec::kH265;
      config.preview.protocol = PREVIEW::PreviewProtocol::kRtsp;
    }
    std::string public_url;
    std::string demand_file;
    bool codec_supplied = false;
    bool bitrate_supplied = false;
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
      } else if (key == "--bps") {
        if (bitrate_supplied) throw std::invalid_argument("duplicate --bps");
        config.encoder.target_bps = Positive(value);
        bitrate_supplied = true;
      } else if (lan && key == "--public-rtsp") {
        if (!public_url.empty() || value.empty())
          throw std::invalid_argument("supply one public RTSP destination");
        public_url = value;
      } else if (lan && key == "--public-demand") {
        if (!demand_file.empty() || value.empty())
          throw std::invalid_argument("supply one public preview demand file");
        demand_file = value;
      } else if (key == "--codec") {
        if (codec_supplied) throw std::invalid_argument("duplicate --codec");
        config.encoder.codec = EMBEDDEDIPC::TOOLS::ParseVideoCodec(value);
        codec_supplied = true;
      } else {
        throw std::invalid_argument("unknown network mode option");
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
      if (!lan && config.encoder.codec == ENCODER::VideoCodec::kH265) {
        throw std::invalid_argument("H.265 requires --mode record");
      }
      if (lan) {
        const char* url = std::getenv("EMBEDDEDIPC_RTSP_URL");
        config.preview.url = url ? url : "rtsp://127.0.0.1:8554/live";
        if (config.preview.url.compare(0, 7, "rtsp://") != 0 ||
            config.preview.url.size() <= 7) {
          throw std::invalid_argument("set EMBEDDEDIPC_RTSP_URL to an rtsp:// URL");
        }
      } else {
        const char* url = std::getenv("EMBEDDEDIPC_RTMP_URL");
        if (!url || std::string_view(url).substr(0, 7) != "rtmp://" || !url[7]) {
          throw std::invalid_argument("set EMBEDDEDIPC_RTMP_URL to an rtmp:// URL");
        }
        config.preview.url = url;
      }
    }
    if (public_url.empty() != demand_file.empty()) {
      throw std::invalid_argument("--public-rtsp and --public-demand must be supplied together");
    }
    if (!public_url.empty()) {
      auto& preview = config.public_preview.emplace();
      preview.destination.protocol = PREVIEW::PreviewProtocol::kRtsp;
      preview.destination.url = public_url;
      preview.demand_file = demand_file;
    }
    if (config.output_mode != PIPELINE::OutputMode::kRecord || config.public_preview) {
      // FFmpeg can include the authenticated URL in its internal diagnostics.
      // The application reports operation and error code without that URL.
      av_log_set_level(AV_LOG_QUIET);
    }
    return config;
  }
#else
  if (std::string_view(argv[1]) == "--live" || std::string_view(argv[1]) == "--lan") {
    throw std::invalid_argument("this build does not support network preview");
  }
#endif
  if (argc >= 3 && std::string_view(argv[argc - 2]) == "--codec") {
    config.encoder.codec = EMBEDDEDIPC::TOOLS::ParseVideoCodec(argv[argc - 1]);
    argc -= 2;
  }
  if (argc < 2 || std::string_view(argv[1]) == "--codec") {
    throw std::invalid_argument("recording needs an output path");
  }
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
        mode == "cbr" ? ENCODER::RateControl::kCbr : ENCODER::RateControl::kVbr;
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
