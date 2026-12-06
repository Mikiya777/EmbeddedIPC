#include "encoded_image.h"

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using namespace std::chrono_literals;
using EMBEDDEDIPC::ENCODER::VideoCodec;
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
  throw std::logic_error("accepted an invalid encoded fragment");
}

void CheckHevc() {
  constexpr auto codec = VideoCodec::kH265;
  const Bytes headers{0, 0, 1, 0x40, 1, 0x81, 0, 0, 1, 0x42, 1, 0x81,
                      0, 0, 1, 0x44, 1, 0x81};
  const Bytes no_vps(headers.begin() + 6, headers.end());
  Check(HasParameterSets(codec, headers) && !HasParameterSets(codec, no_vps),
        "HEVC requires all three parameter sets");

  for (const std::uint8_t header_byte : {0x26, 0x28, 0x2a}) {
    const Bytes slice{0, 0, 0, 1, header_byte, 0x01, 0x81};
    const bool is_idr = header_byte != 0x2a;
    Bytes expected;
    if (is_idr) expected = headers;
    expected.insert(expected.end(), slice.begin(), slice.end());
    EncodedImage image(codec, 17, 3ms, 100, headers);
    Check(!image.Append({slice.data(), 5, 3ms, false, false}),
          "returned a HEVC image before receiving its entire header");
    const auto packet = image.Append({slice.data() + 5, 2, 3ms, false, true});
    Check(packet && packet->is_idr == is_idr && packet->bytes == expected,
          "HEVC IDR or CRA handling differs from stream semantics");
    EncodedImage complete(codec, 18, 4ms, 100, headers);
    Check(complete.Append({expected.data(), expected.size(), 4ms, false, true})
                  ->bytes == expected,
          "duplicated existing HEVC parameter sets");
  }
  const Bytes truncated{0, 0, 1, 0x26};
  EncodedImage malformed(codec, 0, 0ms, 100, headers);
  Reject([&] {
    malformed.Append({truncated.data(), truncated.size(), 0ms, false, true});
  });
  EncodedImage header_only(codec, 0, 0ms, 100, headers);
  Reject([&] {
    header_only.Append({headers.data(), headers.size(), 0ms, false, true});
  });
}
}  // namespace

int main() {
  try {
    const Bytes headers{0, 0, 1, 0x67, 0xaf, 0, 0, 1, 0x68, 0xbf};
    const Bytes slice{0, 0, 0, 1, 0x65, 0x81};
    const Bytes non_idr{0, 0, 1, 0x41, 0x88};
    constexpr auto codec = VideoCodec::kH264;
    Check(HasParameterSets(codec, headers) && !HasParameterSets(codec, slice),
          "wrong parameter-set detection");
    EncodedImage image(codec, 42, 1ms, 100, headers);
    Check(!image.Append({slice.data(), 2, 1ms, false, false}),
          "returned an unfinished image");
    const auto result =
        image.Append({slice.data() + 2, slice.size() - 2, 1ms, false, true});
    Bytes complete = headers;
    complete.insert(complete.end(), slice.begin(), slice.end());
    Check(result && result->is_idr && result->bytes == complete &&
              result->sequence == 42 && result->pts == 1ms,
          "fragmented IDR lost bytes or metadata");
    EncodedImage with_headers(codec, 1, 0ms, 100, headers);
    Check(with_headers
                  .Append({complete.data(), complete.size(), 0ms, false, true})
                  ->bytes == complete,
          "duplicated existing parameter sets");
    EncodedImage ordinary(codec, 2, 2ms, 100, headers);
    const auto delta =
        ordinary.Append({non_idr.data(), non_idr.size(), 2ms, false, true});
    Check(delta && !delta->is_idr && delta->bytes == non_idr,
          "changed a non-IDR image");
    EncodedImage invalid(codec, 3, 1ms, 1, headers);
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
    CheckHevc();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
