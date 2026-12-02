#include <array>
#include <stdexcept>

#include "embeddedipc/capture/v4l2_capture.h"

int main() {
  using namespace EMBEDDEDIPC;
  const std::array<std::uint8_t, 12> data{1,  2,  91, 91, 3,  4,
                                          92, 92, 5,  6,  93, 93};
  CAPTURE::FrameView frame;
  frame.y = data.data();
  frame.uv = data.data() + 8;
  frame.width = frame.height = 2;
  frame.stride = 4;
  frame.payload_size = data.size();

  const auto y = frame.YPlane();
  const auto uv = frame.UvPlane();
  if (y.byte_count != 8 || uv.byte_count != 4) return 1;
  VIDEO::ValidatePlane(y, 2, 2);
  VIDEO::ValidatePlane(uv, 2, 1);

  std::array<std::uint8_t, 6> tight{};
  VIDEO::CopyPlane(y, 2, 2, tight.data(), 2, 2, 0);
  VIDEO::CopyPlane(uv, 2, 1, tight.data() + 4, 2, 1, 0);
  if (tight != std::array<std::uint8_t, 6>{1, 2, 3, 4, 5, 6}) return 1;

  std::array<std::uint8_t, 12> padded{};
  VIDEO::CopyPlane(y, 2, 2, padded.data(), 4, 3, 16);
  if (padded !=
      std::array<std::uint8_t, 12>{1, 2, 16, 16, 3, 4, 16, 16, 16, 16, 16, 16})
    return 1;

  frame.payload_size = 7;
  try {
    VIDEO::ValidatePlane(frame.UvPlane(), 2, 1);
  } catch (const std::invalid_argument&) {
    return 0;
  }
  return 1;
}
