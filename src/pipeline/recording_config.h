#ifndef EMBEDDEDIPC_PIPELINE_RECORDING_CONFIG_H_
#define EMBEDDEDIPC_PIPELINE_RECORDING_CONFIG_H_

#include <stdexcept>

#include "embeddedipc/pipeline/recording_pipeline.h"

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {

inline void ValidateRecordingConfig(const RecordingConfig& config, bool network_enabled) {
  if (config.duration <= std::chrono::seconds::zero() ||
      config.duration > std::chrono::hours{24} ||
      config.output_packet_limit == 0 || config.output_byte_limit == 0 ||
      config.encoder.width != static_cast<int>(config.capture.width) ||
      config.encoder.height != static_cast<int>(config.capture.height)) {
    throw std::invalid_argument("invalid recording pipeline configuration");
  }

  const bool main_preview = config.output_mode != OutputMode::kRecord;
  if (!network_enabled && (main_preview || config.public_preview)) {
    throw std::invalid_argument("this build does not support network preview");
  }
  if (main_preview) {
    PREVIEW::ValidatePreviewCodec(config.preview.protocol, config.encoder.codec);
  }
  if (config.public_preview) {
    const auto& preview = *config.public_preview;
    if (preview.demand_file.empty() || preview.target_bps <= 0 ||
        preview.destination.protocol != PREVIEW::PreviewProtocol::kRtsp ||
        (main_preview && preview.destination.url == config.preview.url)) {
      throw std::invalid_argument("public preview requires a separate RTSP destination and demand file");
    }
    PREVIEW::ValidatePreviewDestination(preview.destination);
  }
}

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL
#endif
