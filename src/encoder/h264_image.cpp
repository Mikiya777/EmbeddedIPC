#include "h264_image.h"

#include <stdexcept>
#include <utility>

namespace EMBEDDEDIPC::ENCODER::INTERNAL {
namespace {
constexpr std::uint32_t sc_idr_type = 1u << 5;
constexpr std::uint32_t sc_parameter_sets = (1u << 7) | (1u << 8);
constexpr std::size_t sc_max_partition_count = 1024;

std::uint32_t NalTypesThroughFirstSlice(
    const std::vector<std::uint8_t>& bytes) {
  std::uint32_t types = 0;
  for (std::size_t i = 0; i + 3 < bytes.size(); ++i) {
    if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) {
      const auto type = bytes[i + 3] & 0x1fu;
      types |= 1u << type;
      if (type >= 1 && type <= 5) break;
    }
  }
  return types;
}
}  // namespace

bool HasParameterSets(const std::vector<std::uint8_t>& annex_b) {
  return (NalTypesThroughFirstSlice(annex_b) & sc_parameter_sets) ==
         sc_parameter_sets;
}

void AppendBytes(const std::uint8_t* data, std::size_t size, std::size_t limit,
                 std::vector<std::uint8_t>& output) {
  if (size == 0) return;
  if (!data || output.size() > limit || size > limit - output.size()) {
    throw std::runtime_error("MPP returned an invalid H.264 payload size");
  }
  output.insert(output.end(), data, data + size);
}

H264Image::H264Image(std::uint64_t sequence, std::chrono::microseconds pts,
                     std::size_t byte_limit,
                     const std::vector<std::uint8_t>& headers)
    : m_byte_limit(byte_limit),
      m_headers(headers),
      m_packet{{}, sequence, pts, false} {}

std::optional<EncodedPacket> H264Image::Append(
    const EncodedFragment& fragment) {
  if (fragment.end_of_stream || fragment.pts != m_packet.pts) {
    throw std::runtime_error("MPP packet does not match submitted frame");
  }
  AppendBytes(fragment.data, fragment.size, m_byte_limit, m_packet.bytes);
  if (!fragment.completes_image) {
    if (++m_fragments == sc_max_partition_count) {
      throw std::runtime_error("MPP returned too many H.264 partitions");
    }
    return std::nullopt;
  }
  if (m_packet.bytes.empty()) {
    throw std::runtime_error("MPP returned an empty H.264 access unit");
  }
  const auto types = NalTypesThroughFirstSlice(m_packet.bytes);
  m_packet.is_idr = (types & sc_idr_type) != 0;
  if (m_packet.is_idr && (types & sc_parameter_sets) != sc_parameter_sets) {
    // The board SDK can omit the parameter sets on the first IDR.
    m_packet.bytes.insert(m_packet.bytes.begin(), m_headers.begin(),
                          m_headers.end());
  }
  return std::move(m_packet);
}

}  // namespace EMBEDDEDIPC::ENCODER::INTERNAL
