#include "ipc_record_config.h"

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

#include "recording_config.h"
#include "video_codec_option.h"

namespace EMBEDDEDIPC::TOOLS {
namespace {
using PIPELINE::OutputMode;
using PIPELINE::RecordingConfig;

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

}  // namespace

RecordingConfig ParseRecordingConfig(int argc, char* argv[], bool network_enabled) {
  RecordingConfig config;
  if (argc < 2) throw std::invalid_argument("recording needs an output path");
  const std::string_view entry = argv[1];
  const bool lan = entry == "--lan";
  if (lan || entry == "--live") {
    if (!network_enabled)
      throw std::invalid_argument("this build does not support network preview");
    config.output_mode = OutputMode::kBoth;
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
        if (value == "record") config.output_mode = OutputMode::kRecord;
        else if (value == "preview") config.output_mode = OutputMode::kPreview;
        else if (value == "both") config.output_mode = OutputMode::kBoth;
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
        config.encoder.codec = ParseVideoCodec(value);
        codec_supplied = true;
      } else {
        throw std::invalid_argument("unknown network mode option");
      }
    }
    if (config.output_mode != OutputMode::kPreview &&
        config.file.path.empty()) {
      throw std::invalid_argument("recording needs --output");
    }
    if (config.output_mode == OutputMode::kPreview &&
        !config.file.path.empty()) {
      throw std::invalid_argument("--output requires recording");
    }
    if (config.output_mode != OutputMode::kRecord) {
      const char* url = std::getenv(lan ? "EMBEDDEDIPC_RTSP_URL" : "EMBEDDEDIPC_RTMP_URL");
      config.preview.url = url ? url : (lan ? "rtsp://127.0.0.1:8554/live" : "");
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
    PIPELINE::INTERNAL::ValidateRecordingConfig(config, network_enabled);
    if (config.output_mode != OutputMode::kRecord) {
      PREVIEW::ValidatePreviewDestination(config.preview);
    }
    return config;
  }
  if (argc >= 3 && std::string_view(argv[argc - 2]) == "--codec") {
    config.encoder.codec = ParseVideoCodec(argv[argc - 1]);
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
  PIPELINE::INTERNAL::ValidateRecordingConfig(config, network_enabled);
  return config;
}
}  // namespace EMBEDDEDIPC::TOOLS
