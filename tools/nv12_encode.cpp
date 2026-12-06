#include <sys/resource.h>
#include <sys/stat.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "embeddedipc/encoder/mpp_video_encoder.h"
#include "video_codec_option.h"

namespace {

namespace ENCODER = EMBEDDEDIPC::ENCODER;
using Clock = std::chrono::steady_clock;

void Usage(std::ostream& output) {
  output << "Usage: ipc_encode INPUT.nv12 OUTPUT WIDTH HEIGHT "
            "[FPS [TARGET_BPS [GOP [cbr|vbr [limited|full]]]]] "
            "[--codec h264|h265] [--metrics PREFIX] [--input-loops N]\n"
            "Input must be tightly packed NV12. Defaults: 30 fps, 4000000 "
            "bps, GOP 60, cbr, limited, H.264. Output must not exist.\n"
            "Metrics: PREFIX.frames.csv and PREFIX.run.json, also exclusive.\n"
            "Input loops: 1 by default, at most 1000. PTS stays continuous.\n";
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

void CloseChecked(File& file) {
  if (std::fclose(file.release()) != 0) {
    throw std::system_error(errno, std::generic_category(), "close output");
  }
}

std::int64_t Microseconds(Clock::duration elapsed) {
  return std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
}

rusage ResourceUsage() {
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    throw std::system_error(errno, std::generic_category(), "getrusage");
  }
  return usage;
}

std::int64_t CpuMicroseconds(const timeval& value) {
  return static_cast<std::int64_t>(value.tv_sec) * 1000000 + value.tv_usec;
}

class MetricsWriter {
 public:
  explicit MetricsWriter(const std::string& prefix)
      : m_frames(OpenFile((prefix + ".frames.csv").c_str(), "wbx")),
        m_run(OpenFile((prefix + ".run.json").c_str(), "wbx")) {
    if (std::fputs("sequence,pts_us,bytes,is_idr,prepare_us,encode_us\n",
                    m_frames.get()) == EOF) {
      throw std::runtime_error("write metrics header failed");
    }
  }

  void Record(const ENCODER::EncodedPacket& packet, std::int64_t prepare_us,
              std::int64_t encode_us) {
    if (std::fprintf(m_frames.get(), "%" PRIu64 ",%" PRId64 ",%zu,%d,%" PRId64
                                    ",%" PRId64 "\n",
                     packet.sequence,
                     static_cast<std::int64_t>(packet.pts.count()),
                     packet.bytes.size(), packet.is_idr ? 1 : 0,
                     prepare_us, encode_us) < 0) {
      throw std::runtime_error("write frame metrics failed");
    }
  }

  void Finish(const ENCODER::EncoderFormat& format, std::uint64_t frames,
              std::uint64_t bytes, std::uint64_t idr_frames,
              std::uint64_t source_frames, int input_loops,
              std::int64_t wall_us, const rusage& before,
              const rusage& after) {
    CloseChecked(m_frames);
    const auto& config = format.config;
    // A complete marker is emitted only after encoder EOS and successful
    // stream and CSV closes. Failed runs retain partial files for diagnosis.
    if (std::fprintf(m_run.get(),
        "{\n  \"schema_version\": 2, \"status\": \"complete\",\n"
        "  \"configured\": {\"width\": %d, \"height\": %d, \"fps\": %d,\n"
        "    \"rate_control\": \"%s\", \"target_bps\": %d, \"gop\": %d,\n"
        "    \"color_range\": \"%s\", \"minimum_bps\": %d, \"maximum_bps\": %d,\n"
        "    \"horizontal_stride\": %d, \"vertical_stride\": %d, \"codec\": \"%s\"},\n"
        "  \"frames\": %" PRIu64 ", \"bytes\": %" PRIu64 ", \"idr_frames\": %" PRIu64 ",\n"
        "  \"source_frames\": %" PRIu64 ", \"input_loops\": %d,\n"
        "  \"wall_us\": %" PRId64 ", \"cpu_user_us\": %" PRId64 ", \"cpu_system_us\": %" PRId64 ",\n"
        "  \"max_rss_kib\": %ld\n}\n",
        config.width, config.height, config.fps,
        config.rate_control == ENCODER::RateControl::kCbr ? "cbr" : "vbr",
        config.target_bps, config.gop,
        config.color_range == ENCODER::ColorRange::kFull ? "full" : "limited",
        format.minimum_bps, format.maximum_bps,
        format.horizontal_stride, format.vertical_stride,
        ENCODER::VideoCodecName(config.codec),
        frames, bytes, idr_frames, source_frames, input_loops, wall_us,
        CpuMicroseconds(after.ru_utime) - CpuMicroseconds(before.ru_utime),
        CpuMicroseconds(after.ru_stime) - CpuMicroseconds(before.ru_stime),
        after.ru_maxrss) < 0) {
      throw std::runtime_error("write run metrics failed");
    }
    CloseChecked(m_run);
  }

 private:
  File m_frames;
  File m_run;
};

bool ReadFrame(std::FILE* input, std::vector<std::uint8_t>& bytes) {
  const auto count = std::fread(bytes.data(), 1, bytes.size(), input);
  if (count == bytes.size()) return true;
  if (std::ferror(input)) throw std::runtime_error("read NV12 input failed");
  if (count == 0) return false;
  throw std::runtime_error("input ends with an incomplete NV12 frame");
}

void Run(const char* input_path, const char* output_path,
         const ENCODER::EncoderConfig& config,
         const std::string& metrics_prefix, int input_loops) {
  const auto started = Clock::now();
  const auto resources_before = ResourceUsage();
  const auto input = OpenFile(input_path, "rb");
  ENCODER::MppVideoEncoder encoder(config);
  const auto& format = encoder.Format();
  const auto width = static_cast<std::size_t>(format.config.width);
  const auto luma_size = width * format.config.height;
  std::vector<std::uint8_t> input_frame(luma_size * 3 / 2);
  struct stat status{};
  if (fstat(fileno(input.get()), &status) != 0) {
    throw std::system_error(errno, std::generic_category(), "stat NV12 input");
  }
  if (!S_ISREG(status.st_mode) || status.st_size <= 0 ||
      static_cast<std::uint64_t>(status.st_size) % input_frame.size()) {
    throw std::runtime_error("NV12 input must be a nonempty regular file of complete frames");
  }
  const auto source_frames =
      static_cast<std::uint64_t>(status.st_size) / input_frame.size();
  if (source_frames > 1000000 / static_cast<std::uint64_t>(input_loops)) {
    throw std::invalid_argument("offline run is limited to 1000000 frames");
  }

  std::optional<MetricsWriter> metrics;
  if (!metrics_prefix.empty()) metrics.emplace(metrics_prefix);
  auto output = OpenFile(output_path, "wbx");
  std::cout << "format=NV12 size=" << width << 'x' << format.config.height
            << " strides=" << format.horizontal_stride << 'x'
            << format.vertical_stride << " fps=" << format.config.fps << " rc="
            << (config.rate_control == ENCODER::RateControl::kCbr ? "cbr"
                                                                  : "vbr")
            << " target_bps=" << format.config.target_bps
            << " min_bps=" << format.minimum_bps
            << " max_bps=" << format.maximum_bps << " gop=" << format.config.gop
            << " header_bytes=" << encoder.Headers().size()
            << " codec=" << ENCODER::VideoCodecName(config.codec) << '\n';

  std::uint64_t sequence = 0;
  std::uint64_t written_bytes = 0;
  std::uint64_t idr_count = 0;
  for (int loop = 0; loop < input_loops; ++loop) {
    if (loop && fseeko(input.get(), 0, SEEK_SET) != 0) {
      throw std::system_error(errno, std::generic_category(), "rewind NV12 input");
    }
    for (std::uint64_t source_index = 0; source_index < source_frames;
         ++source_index) {
      if (!ReadFrame(input.get(), input_frame)) {
        throw std::runtime_error("NV12 input changed while encoding");
      }
      const auto pts = std::chrono::microseconds(
          sequence * 1000000 / static_cast<std::uint64_t>(format.config.fps));
      const ENCODER::Nv12FrameView view{
          {input_frame.data(), luma_size, width},
          {input_frame.data() + luma_size, luma_size / 2, width},
          sequence,
          pts};
      const auto prepare_started = Clock::now();
      auto prepared = encoder.TryPrepare(view);
      if (!prepared) throw std::logic_error("MPP input slot was not returned");
      const auto encode_started = Clock::now();
      const auto packet = encoder.Encode(std::move(*prepared));
      const auto encode_finished = Clock::now();
      if (sequence == 0 && !packet.is_idr) {
        throw std::runtime_error("first encoded access unit is not an IDR");
      }
      if (std::fwrite(packet.bytes.data(), 1, packet.bytes.size(),
                      output.get()) != packet.bytes.size()) {
        throw std::runtime_error("write encoded output failed");
      }
      if (metrics) {
        metrics->Record(packet, Microseconds(encode_started - prepare_started),
                        Microseconds(encode_finished - encode_started));
      }
      ++sequence;
      written_bytes += packet.bytes.size();
      idr_count += packet.is_idr;
    }
    if (std::fgetc(input.get()) != EOF || std::ferror(input.get())) {
      throw std::runtime_error("NV12 input changed while encoding");
    }
  }
  encoder.Finish();
  CloseChecked(output);
  if (metrics) {
    metrics->Finish(format, sequence, written_bytes, idr_count, source_frames,
                    input_loops,
                    Microseconds(Clock::now() - started), resources_before,
                    ResourceUsage());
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
  try {
    std::string metrics_prefix;
    int input_loops = 1;
    bool loops_supplied = false;
    std::optional<ENCODER::VideoCodec> codec;
    while (argc >= 3) {
      const std::string_view option = argv[argc - 2];
      if (option == "--metrics") {
        if (!metrics_prefix.empty() || std::string_view(argv[argc - 1]).empty()) {
          throw std::invalid_argument("supply one nonempty metrics prefix");
        }
        metrics_prefix = argv[argc - 1];
      } else if (option == "--input-loops") {
        if (loops_supplied) throw std::invalid_argument("duplicate input-loops");
        input_loops = ParsePositiveInt(argv[argc - 1], "input-loops");
        if (input_loops > 1000) throw std::invalid_argument("input-loops exceeds 1000");
        loops_supplied = true;
      } else if (option == "--codec") {
        if (codec) throw std::invalid_argument("duplicate --codec");
        codec = EMBEDDEDIPC::TOOLS::ParseVideoCodec(argv[argc - 1]);
      } else {
        break;
      }
      argc -= 2;
    }
    if (argc < 5 || argc > 10) {
      Usage(std::cerr);
      return EXIT_FAILURE;
    }
    auto config = ParseConfig(argc, argv);
    config.codec = codec.value_or(ENCODER::VideoCodec::kH264);
    Run(argv[1], argv[2], config, metrics_prefix, input_loops);
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "encoding failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
