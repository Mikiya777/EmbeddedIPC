#include "h264_image.h"

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using namespace std::chrono_literals;
using namespace EMBEDDEDIPC::ENCODER::INTERNAL;
using Bytes = std::vector<std::uint8_t>;

void Check(bool condition, const char* message) {
  if (!condition) throw std::logic_error(message);
}

template <typename Fun>
void Reject(Fun attempt) {
  try {
    attempt();
  } catch (const std::runtime_error&) {
    return;
  }
  throw std::logic_error("accepted an invalid H.264 fragment");
}
}  // namespace

int main() {
  try {
    const Bytes headers{0, 0, 1, 0x67, 0xaf, 0, 0, 1, 0x68, 0xbf};
    const Bytes slice{0, 0, 0, 1, 0x65, 0x81};
    const Bytes non_idr{0, 0, 1, 0x41, 0x88};
    Check(HasParameterSets(headers) && !HasParameterSets(slice),
          "wrong parameter-set detection");
    H264Image image(42, 1ms, 100, headers);
    Check(!image.Append({slice.data(), 2, 1ms, false, false}),
          "returned an unfinished image");
    const auto result =
        image.Append({slice.data() + 2, slice.size() - 2, 1ms, false, true});
    Bytes complete = headers;
    complete.insert(complete.end(), slice.begin(), slice.end());
    Check(result && result->is_idr && result->bytes == complete &&
              result->sequence == 42 && result->pts == 1ms,
          "fragmented IDR lost bytes or metadata");
    H264Image with_headers(1, 0ms, 100, headers);
    Check(with_headers
                  .Append({complete.data(), complete.size(), 0ms, false, true})
                  ->bytes == complete,
          "duplicated existing parameter sets");
    H264Image ordinary(2, 2ms, 100, headers);
    const auto delta =
        ordinary.Append({non_idr.data(), non_idr.size(), 2ms, false, true});
    Check(delta && !delta->is_idr && delta->bytes == non_idr,
          "changed a non-IDR image");
    H264Image invalid(3, 1ms, 1, headers);
    Reject([&] { invalid.Append({nullptr, 0, 2ms, false, false}); });
    Reject([&] { invalid.Append({nullptr, 0, 1ms, true, true}); });
    Reject([&] {
      invalid.Append({slice.data(), slice.size(), 1ms, false, true});
    });
    Reject([&] { invalid.Append({nullptr, 0, 1ms, false, true}); });
    Reject([&] {
      for (int i = 0; i < 1024; ++i)
        invalid.Append({nullptr, 0, 1ms, false, false});
    });
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
