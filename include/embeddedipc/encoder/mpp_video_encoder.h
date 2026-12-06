#ifndef EMBEDDEDIPC_ENCODER_MPP_VIDEO_ENCODER_H_
#define EMBEDDEDIPC_ENCODER_MPP_VIDEO_ENCODER_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "embeddedipc/encoder/video_codec.h"
#include "embeddedipc/video/nv12.h"

namespace EMBEDDEDIPC::ENCODER {

enum class RateControl { kCbr, kVbr };
enum class ColorRange { kLimited, kFull };

struct EncoderConfig {
  int width = 1632;
  int height = 1224;
  int fps = 30;
  int target_bps = 4000000;
  int gop = 60;
  RateControl rate_control = RateControl::kCbr;
  ColorRange color_range = ColorRange::kLimited;
  std::size_t input_slots = 4;
  VideoCodec codec = VideoCodec::kH264;
};

struct EncoderFormat {
  EncoderConfig config;
  int horizontal_stride = 0;
  int vertical_stride = 0;
  int minimum_bps = 0;
  int maximum_bps = 0;
};

using PlaneView = VIDEO::PlaneView;

struct Nv12FrameView {
  PlaneView y;
  PlaneView uv;
  std::uint64_t sequence = 0;
  std::chrono::microseconds pts{};
};

struct EncodedPacket {
  std::vector<std::uint8_t> bytes;
  std::uint64_t sequence = 0;
  std::chrono::microseconds pts{};
  bool is_idr = false;
};

class MppVideoEncoder {
  class InputPool;
  class Session;

 public:
  // Owns the slot until it is encoded or discarded. Can travel through a queue.
  class InputFrame {
   public:
    ~InputFrame() noexcept;
    InputFrame(InputFrame&& other) noexcept;
    InputFrame& operator=(InputFrame&& other) noexcept;
    InputFrame(const InputFrame&) = delete;
    InputFrame& operator=(const InputFrame&) = delete;

   private:
    friend class MppVideoEncoder;
    InputFrame(std::shared_ptr<InputPool> pool, std::size_t slot,
               const Nv12FrameView& metadata);
    void Release() noexcept;

    std::shared_ptr<InputPool> m_pool;
    std::size_t m_slot = 0;
    std::uint64_t m_sequence = 0;
    std::chrono::microseconds m_pts{};
  };

  explicit MppVideoEncoder(const EncoderConfig& config);
  ~MppVideoEncoder() noexcept;
  MppVideoEncoder(const MppVideoEncoder&) = delete;
  MppVideoEncoder& operator=(const MppVideoEncoder&) = delete;

  const EncoderFormat& Format() const noexcept;
  const std::vector<std::uint8_t>& Headers() const noexcept;

  // Copies during the call. It never waits for MPP to consume a slot.
  // Can be called by the capture thread while the encoder thread encodes.
  std::optional<InputFrame> TryPrepare(const Nv12FrameView& frame) const;

  // Encode and Finish are serialized on the encoder thread. Each Encode
  // returns a complete access unit and releases its input slot on return.
  EncodedPacket Encode(InputFrame frame);
  void Finish();

 private:
  std::shared_ptr<InputPool> m_pool;
  std::unique_ptr<Session> m_session;
};

}  // namespace EMBEDDEDIPC::ENCODER

#endif  // EMBEDDEDIPC_ENCODER_MPP_VIDEO_ENCODER_H_
