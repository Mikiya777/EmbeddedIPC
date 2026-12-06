#ifndef EMBEDDEDIPC_ENCODER_VIDEO_CODEC_H_
#define EMBEDDEDIPC_ENCODER_VIDEO_CODEC_H_

namespace EMBEDDEDIPC::ENCODER {

enum class VideoCodec { kH264, kH265 };

constexpr const char* VideoCodecName(VideoCodec codec) noexcept {
  switch (codec) {
    case VideoCodec::kH264:
      return "h264";
    case VideoCodec::kH265:
      return "h265";
  }
  return "unknown";
}

}  // namespace EMBEDDEDIPC::ENCODER
#endif  // EMBEDDEDIPC_ENCODER_VIDEO_CODEC_H_
