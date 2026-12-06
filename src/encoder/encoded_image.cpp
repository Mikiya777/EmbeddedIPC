#include "encoded_image.h"

#include <stdexcept>
#include <utility>

namespace EMBEDDEDIPC::ENCODER::INTERNAL {
namespace {
constexpr std::size_t sc_max_partition_count = 1024;
constexpr std::uint64_t NalMask(unsigned type) { return std::uint64_t{1} << type; }

std::uint64_t ParameterSets(VideoCodec codec) {
  return codec == VideoCodec::kH265 ? NalMask(32) | NalMask(33) | NalMask(34)
                                   : NalMask(7) | NalMask(8);
}

std::uint64_t NalTypesThroughFirstSlice(VideoCodec codec,
                                       const std::vector<std::uint8_t>& bytes) {
  const bool hevc = codec == VideoCodec::kH265;
  std::uint64_t types = 0;
  for (std::size_t i = 0; i + 3 < bytes.size(); ++i) {
    if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) {
      if (hevc && (i + 4 == bytes.size() || (bytes[i + 4] & 0x07u) == 0)) {
        throw std::runtime_error("MPP returned an invalid HEVC NAL header");
      }
      const auto type = hevc ? (bytes[i + 3] >> 1) & 0x3fu
                             : bytes[i + 3] & 0x1fu;
      types |= NalMask(type);
      if (hevc ? type <= 31 : type >= 1 && type <= 5) break;
    }
  }
  return types;
}
}  // namespace

bool HasParameterSets(VideoCodec codec, const std::vector<std::uint8_t>& annex_b) {
  const auto required = ParameterSets(codec);
  return (NalTypesThroughFirstSlice(codec, annex_b) & required) == required;
}

void AppendBytes(const std::uint8_t* data, std::size_t size, std::size_t limit,
                 std::vector<std::uint8_t>& output) {
  if (size == 0) return;
  if (!data || output.size() > limit || size > limit - output.size()) {
    throw std::runtime_error("MPP returned an invalid encoded payload size");
  }
  output.insert(output.end(), data, data + size);
}

EncodedImage::EncodedImage(VideoCodec codec, std::uint64_t sequence,
                           std::chrono::microseconds pts, std::size_t byte_limit,
                           const std::vector<std::uint8_t>& headers)
    : m_codec(codec),
      m_byte_limit(byte_limit),
      m_headers(headers),
      m_packet{{}, sequence, pts, false} {}

std::optional<EncodedPacket> EncodedImage::Append(
    const EncodedFragment& fragment) {
  if (fragment.end_of_stream || fragment.pts != m_packet.pts) {
    throw std::runtime_error("MPP packet does not match submitted frame");
  }
  AppendBytes(fragment.data, fragment.size, m_byte_limit, m_packet.bytes);
  if (!fragment.completes_image) {
    if (++m_fragments == sc_max_partition_count) {
      throw std::runtime_error("MPP returned too many encoded partitions");
    }
    return std::nullopt;
  }
  const auto types = NalTypesThroughFirstSlice(m_codec, m_packet.bytes);
  const bool hevc = m_codec == VideoCodec::kH265;
  const auto slices = hevc ? (NalMask(32) - 1) : (NalMask(6) - NalMask(1));
  if ((types & slices) == 0) {
    throw std::runtime_error("MPP returned an access unit without a coded picture");
  }
  const auto idr_types = hevc ? NalMask(19) | NalMask(20) : NalMask(5);
  m_packet.is_idr = (types & idr_types) != 0;
  const auto required = ParameterSets(m_codec);
  if (m_packet.is_idr && (types & required) != required) {
    // The board SDK can omit the parameter sets on the first IDR.
    m_packet.bytes.insert(m_packet.bytes.begin(), m_headers.begin(),
                          m_headers.end());
  }
  return std::move(m_packet);
}

}  // namespace EMBEDDEDIPC::ENCODER::INTERNAL
