#ifndef EMBEDDEDIPC_VIDEO_NV12_H_
#define EMBEDDEDIPC_VIDEO_NV12_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace EMBEDDEDIPC::VIDEO {

struct PlaneView {
  const std::uint8_t* data = nullptr;
  std::size_t byte_count = 0;
  std::size_t stride = 0;
};

// Validate both source planes before writing the NV12 destination.
inline void ValidatePlane(const PlaneView& plane, std::size_t width,
                          std::size_t rows) {
  if (!plane.data || plane.stride < width || plane.byte_count < width ||
      (rows > 1 && plane.stride > (plane.byte_count - width) / (rows - 1))) {
    throw std::invalid_argument("NV12 input plane is too short");
  }
}

inline void CopyPlane(const PlaneView& plane, std::size_t width,
                      std::size_t rows, std::uint8_t* output,
                      std::size_t stride, std::size_t allocated_rows,
                      int padding) {
  if (plane.stride == width && stride == width) {
    std::memcpy(output, plane.data, width * rows);
  } else {
    for (std::size_t row = 0; row < rows; ++row) {
      auto* line = output + row * stride;
      std::memcpy(line, plane.data + row * plane.stride, width);
      std::memset(line + width, padding, stride - width);
    }
  }
  std::memset(output + rows * stride, padding,
              (allocated_rows - rows) * stride);
}

}  // namespace EMBEDDEDIPC::VIDEO
#endif  // EMBEDDEDIPC_VIDEO_NV12_H_
