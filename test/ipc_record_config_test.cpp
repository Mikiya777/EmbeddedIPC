#include "ipc_record_config.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace EMBEDDEDIPC;
using MODE = PIPELINE::OutputMode;
using CODEC = ENCODER::VideoCodec;
using PROTOCOL = PREVIEW::PreviewProtocol;

PIPELINE::RecordingConfig Parse(std::vector<std::string> arguments,
                                bool network_enabled = true) {
  std::vector<char*> values;
  for (auto& argument : arguments) values.push_back(argument.data());
  return TOOLS::ParseRecordingConfig(values.size(), values.data(), network_enabled);
}

void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void Reject(std::vector<std::string> arguments, const char* expected,
            bool network_enabled = true) {
  try {
    Parse(arguments, network_enabled);
  } catch (const std::invalid_argument& error) {
    Check(std::string(error.what()).find(expected) != std::string::npos, error.what());
    return;
  }
  throw std::runtime_error("invalid recording arguments accepted");
}

void VerifyModes() {
  unsetenv("EMBEDDEDIPC_RTSP_URL");
  setenv("EMBEDDEDIPC_RTMP_URL", "rtmp://127.0.0.1/live", 1);
  const auto file = Parse({"ipc_record", "record.h265", "5", "4000000", "30",
                           "vbr", "2048", "--codec", "h265"}, false);
  Check(file.output_mode == MODE::kRecord && file.encoder.codec == CODEC::kH265 &&
        file.encoder.gop == 30 && file.encoder.rate_control == ENCODER::RateControl::kVbr &&
        file.output_byte_limit == 2048 && file.duration == std::chrono::seconds{5},
        "positional recording changed");
  const auto lan = Parse({"ipc_record", "--lan", "--mode", "preview"});
  Check(lan.preview.protocol == PROTOCOL::kRtsp && lan.encoder.codec == CODEC::kH265 &&
        lan.preview.url == "rtsp://127.0.0.1:8554/live", "LAN defaults changed");
  const auto both = Parse({"ipc_record", "--lan", "--output", "record.h264",
                           "--codec", "h264", "--public-rtsp", "rtsp://127.0.0.1/wide",
                           "--public-demand", "demand"});
  Check(both.output_mode == MODE::kBoth && both.encoder.codec == CODEC::kH264 &&
        both.public_preview && both.public_preview->target_bps == 1000000,
        "the optional public stream must be independent of the main codec");
  const auto legacy = Parse({"ipc_record", "--live", "--mode", "preview"});
  Check(legacy.preview.protocol == PROTOCOL::kRtmp && legacy.encoder.codec == CODEC::kH264,
        "legacy RTMP compatibility changed");
  Reject({"ipc_record", "--live", "--mode", "preview", "--codec", "h265"},
         "requires H.264");
  Reject({"ipc_record", "--lan", "--mode", "preview", "--public-demand", "demand"},
         "must be supplied together");
  Reject({"ipc_record", "--lan", "--mode", "preview",
          "--public-rtsp", lan.preview.url, "--public-demand", "demand"},
         "separate RTSP");
  Reject({"ipc_record", "--lan", "--mode", "preview"}, "does not support", false);
}
}

int main() {
  try {
    VerifyModes();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
