#ifndef EMBEDDEDIPC_TOOLS_VIDEO_CODEC_OPTION_H_
#define EMBEDDEDIPC_TOOLS_VIDEO_CODEC_OPTION_H_

#include <stdexcept>
#include <string_view>

#include "embeddedipc/encoder/video_codec.h"

namespace EMBEDDEDIPC::TOOLS {

inline ENCODER::VideoCodec ParseVideoCodec(std::string_view value) {
  if (value == "h264") return ENCODER::VideoCodec::kH264;
  if (value == "h265") return ENCODER::VideoCodec::kH265;
  throw std::invalid_argument("--codec must be h264 or h265");
}

}  // namespace EMBEDDEDIPC::TOOLS
#endif  // EMBEDDEDIPC_TOOLS_VIDEO_CODEC_OPTION_H_
