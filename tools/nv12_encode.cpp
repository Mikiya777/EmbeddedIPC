#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "embeddedipc/encoder/mpp_h264_encoder.h"

namespace {

namespace ENCODER = EMBEDDEDIPC::ENCODER;

void Usage(std::ostream& output) {
  output << "Usage: ipc_encode INPUT.nv12 OUTPUT.h264 WIDTH HEIGHT "
            "[FPS [TARGET_BPS [GOP [cbr|vbr [limited|full]]]]]\n"
            "Input must be tightly packed NV12. Defaults: 30 fps, 4000000 "
            "bps, GOP 60, cbr, limited. Output must not exist.\n";
}

int ParsePositiveInt(std::string_view text, const char* name) {
  int value = 0;
  const auto end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, value);
  if (result.ec != std::errc{} || result.ptr != end || value <= 0) {
    throw std::invalid_argument(std::string(name) +
                                " must be a positive integer");
  }
  return value;
}

ENCODER::EncoderConfig ParseConfig(int argc, char* argv[]) {
  ENCODER::EncoderConfig config;
  config.width = ParsePositiveInt(argv[3], "width");
  config.height = ParsePositiveInt(argv[4], "height");
  if (argc > 5) config.fps = ParsePositiveInt(argv[5], "fps");
  if (argc > 6) config.target_bps = ParsePositiveInt(argv[6], "target_bps");
  if (argc > 7) config.gop = ParsePositiveInt(argv[7], "gop");
  if (argc > 8) {
    const std::string_view rate = argv[8];
    if (rate != "cbr" && rate != "vbr") {
      throw std::invalid_argument("rate control must be cbr or vbr");
    }
    config.rate_control =
        rate == "cbr" ? ENCODER::RateControl::kCbr : ENCODER::RateControl::kVbr;
  }
  if (argc > 9) {
    const std::string_view range = argv[9];
    if (range != "limited" && range != "full") {
      throw std::invalid_argument("color range must be limited or full");
    }
    config.color_range = range == "limited" ? ENCODER::ColorRange::kLimited
                                            : ENCODER::ColorRange::kFull;
  }
  // The standalone runner submits one frame and waits for its result.
  config.input_slots = 1;
  return config;
}

struct CloseFile {
  void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};
using File = std::unique_ptr<std::FILE, CloseFile>;

File OpenFile(const char* path, const char* mode) {
  File file(std::fopen(path, mode));
  if (!file) {
    const int error = errno;
    throw std::system_error(error, std::generic_category(),
                            std::string("open ") + path);
  }
  return file;
}

bool ReadFrame(std::FILE* input, std::vector<std::uint8_t>& bytes) {
  const auto count = std::fread(bytes.data(), 1, bytes.size(), input);
  if (count == bytes.size()) return true;
  if (std::ferror(input)) throw std::runtime_error("read NV12 input failed");
  if (count == 0) return false;
  throw std::runtime_error("input ends with an incomplete NV12 frame");
}

void Run(const char* input_path, const char* output_path,
         const ENCODER::EncoderConfig& config) {
  const auto input = OpenFile(input_path, "rb");
  ENCODER::MppH264Encoder encoder(config);
  const auto& format = encoder.Format();
  const auto width = static_cast<std::size_t>(format.config.width);
  const auto luma_size = width * format.config.height;
  std::vector<std::uint8_t> input_frame(luma_size * 3 / 2);
  if (!ReadFrame(input.get(), input_frame)) {
    throw std::runtime_error("NV12 input has no frames");
  }

  auto output = OpenFile(output_path, "wbx");
  std::cout << "format=NV12 size=" << width << 'x' << format.config.height
            << " strides=" << format.horizontal_stride << 'x'
            << format.vertical_stride << " fps=" << format.config.fps << " rc="
            << (config.rate_control == ENCODER::RateControl::kCbr ? "cbr"
                                                                  : "vbr")
            << " target_bps=" << format.config.target_bps
            << " min_bps=" << format.minimum_bps
            << " max_bps=" << format.maximum_bps << " gop=" << format.config.gop
            << " header_bytes=" << encoder.Headers().size() << '\n';

  std::uint64_t sequence = 0;
  std::uint64_t written_bytes = 0;
  std::uint64_t idr_count = 0;
  do {
    const auto pts = std::chrono::microseconds(
        sequence * 1000000 / static_cast<std::uint64_t>(format.config.fps));
    const ENCODER::Nv12FrameView view{
        {input_frame.data(), luma_size, width},
        {input_frame.data() + luma_size, luma_size / 2, width},
        sequence,
        pts};
    auto prepared = encoder.TryPrepare(view);
    if (!prepared) throw std::logic_error("MPP input slot was not returned");
    const auto packet = encoder.Encode(std::move(*prepared));
    if (sequence == 0 && !packet.is_idr) {
      throw std::runtime_error("first H.264 access unit is not an IDR");
    }
    if (std::fwrite(packet.bytes.data(), 1, packet.bytes.size(),
                    output.get()) != packet.bytes.size()) {
      throw std::runtime_error("write H.264 output failed");
    }
    ++sequence;
    written_bytes += packet.bytes.size();
    idr_count += packet.is_idr;
  } while (ReadFrame(input.get(), input_frame));
  encoder.Finish();
  if (std::fclose(output.release()) != 0) {
    throw std::runtime_error("close H.264 output failed");
  }
  std::cout << "encoded_frames=" << sequence << " idr_frames=" << idr_count
            << " bytes=" << written_bytes << '\n';
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    Usage(std::cout);
    return EXIT_SUCCESS;
  }
  if (argc < 5 || argc > 10) {
    Usage(std::cerr);
    return EXIT_FAILURE;
  }
  try {
    Run(argv[1], argv[2], ParseConfig(argc, argv));
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "encoding failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
