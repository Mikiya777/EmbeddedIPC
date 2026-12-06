#ifndef EMBEDDEDIPC_ENCODER_ENCODED_IMAGE_H_
#define EMBEDDEDIPC_ENCODER_ENCODED_IMAGE_H_

#include <optional>

#include "embeddedipc/encoder/mpp_video_encoder.h"

namespace EMBEDDEDIPC::ENCODER::INTERNAL {

bool HasParameterSets(VideoCodec codec, const std::vector<std::uint8_t>& annex_b);
void AppendBytes(const std::uint8_t* data, std::size_t size, std::size_t limit,
                 std::vector<std::uint8_t>& output);

struct EncodedFragment {
  const std::uint8_t* data;
  std::size_t size;
  std::chrono::microseconds pts;
  bool end_of_stream;
  bool completes_image;
};

// One submitted frame. Fragment memory is borrowed only during Append.
class EncodedImage {
 public:
  EncodedImage(VideoCodec codec, std::uint64_t sequence,
               std::chrono::microseconds pts, std::size_t byte_limit,
               const std::vector<std::uint8_t>& headers);

  std::optional<EncodedPacket> Append(const EncodedFragment& fragment);

 private:
  const VideoCodec m_codec;
  const std::size_t m_byte_limit;
  const std::vector<std::uint8_t>& m_headers;
  EncodedPacket m_packet;
  std::size_t m_fragments = 0;
};

}  // namespace EMBEDDEDIPC::ENCODER::INTERNAL
#endif  // EMBEDDEDIPC_ENCODER_ENCODED_IMAGE_H_
