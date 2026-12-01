#include "embeddedipc/encoder/mpp_h264_encoder.h"

#include <mpp_buffer.h>
#include <mpp_frame.h>
#include <mpp_packet.h>
#include <rk_mpi.h>
#include <rk_venc_cfg.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace EMBEDDEDIPC::ENCODER {
namespace {

constexpr int sc_alignment = 16;
constexpr int sc_h264_profile_high = 100;
constexpr int sc_h264_level_4 = 40;
constexpr std::size_t sc_max_partition_count = 1024;

void CheckMpp(MPP_RET result, const char* operation) {
  if (result != MPP_OK) {
    throw std::runtime_error(std::string(operation) +
                             " failed: " + std::to_string(result));
  }
}

std::size_t Align(int size) {
  return (static_cast<std::size_t>(size) + sc_alignment - 1) &
         ~std::size_t{sc_alignment - 1};
}

EncoderFormat MakeFormat(const EncoderConfig& config) {
  if (config.width < 2 || config.height < 2 || config.width > 4096 ||
      config.height > 4096 || config.width % 2 != 0 || config.height % 2 != 0 ||
      config.fps < 1 || config.fps > 120 || config.target_bps < 16000 ||
      config.target_bps > 23000000 || config.gop < 1 || config.gop > 1000 ||
      config.input_slots == 0 || config.input_slots > 16) {
    throw std::invalid_argument("invalid H.264 encoder configuration");
  }
  const auto macroblocks = Align(config.width) * Align(config.height) / 256;
  if (macroblocks > 8192 ||
      macroblocks * static_cast<std::size_t>(config.fps) > 245760) {
    throw std::invalid_argument("dimensions and fps exceed H.264 Level 4");
  }
  return {config, static_cast<int>(Align(config.width)),
          static_cast<int>(Align(config.height)),
          config.target_bps *
              (config.rate_control == RateControl::kCbr ? 15 : 1) / 16,
          config.target_bps * 17 / 16};
}

template <typename Deleter>
using MppHandle = std::unique_ptr<void, Deleter>;

struct DestroyContext {
  void operator()(void* ctx) const noexcept { mpp_destroy(ctx); }
};
struct DestroyConfig {
  void operator()(void* cfg) const noexcept { mpp_enc_cfg_deinit(cfg); }
};
struct DestroyGroup {
  void operator()(void* group) const noexcept { mpp_buffer_group_put(group); }
};
struct PutBuffer {
  void operator()(void* buffer) const noexcept { mpp_buffer_put(buffer); }
};
struct DestroyFrame {
  void operator()(void* frame) const noexcept { mpp_frame_deinit(&frame); }
};
struct DestroyPacket {
  void operator()(void* packet) const noexcept { mpp_packet_deinit(&packet); }
};

void ValidatePlane(const PlaneView& plane, std::size_t width,
                   std::size_t rows) {
  if (!plane.data || plane.stride < width || plane.byte_count < width ||
      (rows > 1 && plane.stride > (plane.byte_count - width) / (rows - 1))) {
    throw std::invalid_argument("NV12 input plane is too short");
  }
}

void CopyPlane(const PlaneView& plane, std::size_t width, std::size_t rows,
               std::uint8_t* output, std::size_t stride,
               std::size_t allocated_rows, int padding) {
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

constexpr std::uint32_t sc_idr_type = 1u << 5;
constexpr std::uint32_t sc_parameter_sets = (1u << 7) | (1u << 8);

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

void AppendPacket(MppPacket packet, std::size_t byte_limit,
                  std::vector<std::uint8_t>& output) {
  const auto length = mpp_packet_get_length(packet);
  if (length == 0) {
    return;
  }
  const auto* data =
      static_cast<const std::uint8_t*>(mpp_packet_get_pos(packet));
  if (!data || length > byte_limit - output.size()) {
    throw std::runtime_error("MPP returned an invalid H.264 payload size");
  }
  output.insert(output.end(), data, data + length);
}

void SetFpsDenominator(MppEncCfg cfg, const char* key, const char* legacy_key) {
  if (mpp_enc_cfg_set_s32(cfg, legacy_key, 1) != MPP_OK) {
    CheckMpp(mpp_enc_cfg_set_s32(cfg, key, 1), key);
  }
}

}  // namespace

class MppH264Encoder::InputPool {
 public:
  explicit InputPool(const EncoderFormat& format) : m_format(format) {
    MppBufferGroup raw_group = nullptr;
    // Use the SDK's default non-cacheable DRM allocation. The board SDK
    // predates the public mpp_buffer_sync_begin/end API.
    CheckMpp(mpp_buffer_group_get_internal(&raw_group, MPP_BUFFER_TYPE_DRM),
             "mpp_buffer_group_get_internal");
    m_group.reset(raw_group);
    m_slots.reserve(format.config.input_slots);
    for (std::size_t i = 0; i < format.config.input_slots; ++i) {
      MppBuffer raw_buffer = nullptr;
      CheckMpp(mpp_buffer_get(raw_group, &raw_buffer, FrameBytes()),
               "mpp_buffer_get");
      MppHandle<PutBuffer> buffer(raw_buffer);
      auto* data = static_cast<std::uint8_t*>(mpp_buffer_get_ptr(raw_buffer));
      if (!data) {
        throw std::runtime_error("MPP input buffer is not mapped");
      }
      m_slots.push_back({std::move(buffer), data, false});
    }
  }

  std::optional<std::size_t> Acquire() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (std::size_t index = 0; index < m_slots.size(); ++index) {
      if (!m_slots[index].busy) {
        m_slots[index].busy = true;
        return index;
      }
    }
    return std::nullopt;
  }

  void Release(std::size_t index) noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_slots[index].busy = false;
  }

  void Copy(std::size_t index, const Nv12FrameView& frame) const {
    const auto width = static_cast<std::size_t>(m_format.config.width);
    const auto height = static_cast<std::size_t>(m_format.config.height);
    const auto stride = static_cast<std::size_t>(m_format.horizontal_stride);
    ValidatePlane(frame.y, width, height);
    ValidatePlane(frame.uv, width, height / 2);
    auto* y = m_slots[index].data;
    auto* uv = y + LumaBytes();
    const auto padded_height =
        static_cast<std::size_t>(m_format.vertical_stride);
    CopyPlane(frame.y, width, height, y, stride, padded_height,
              m_format.config.color_range == ColorRange::kFull ? 0 : 16);
    CopyPlane(frame.uv, width, height / 2, uv, stride, padded_height / 2, 128);
  }

  MppBuffer Buffer(std::size_t index) const noexcept {
    return m_slots[index].buffer.get();
  }

 private:
  std::size_t LumaBytes() const noexcept {
    return static_cast<std::size_t>(m_format.horizontal_stride) *
           m_format.vertical_stride;
  }

  std::size_t FrameBytes() const noexcept { return LumaBytes() * 3 / 2; }

  struct Slot {
    MppHandle<PutBuffer> buffer;
    std::uint8_t* data;
    bool busy;
  };

  EncoderFormat m_format;
  MppHandle<DestroyGroup> m_group;
  std::vector<Slot> m_slots;
  std::mutex m_mutex;
};

class MppH264Encoder::Session {
 public:
  explicit Session(EncoderFormat format) : m_format(std::move(format)) {
    MppCtx ctx = nullptr;
    CheckMpp(mpp_create(&ctx, &m_api), "mpp_create");
    m_ctx.reset(ctx);
    RK_S64 timeout_ms = 1000;
    Control(MPP_SET_INPUT_TIMEOUT, &timeout_ms, "MPP_SET_INPUT_TIMEOUT");
    Control(MPP_SET_OUTPUT_TIMEOUT, &timeout_ms, "MPP_SET_OUTPUT_TIMEOUT");
    CheckMpp(mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC), "mpp_init AVC");
    Configure();

    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    Control(MPP_ENC_SET_HEADER_MODE, &header_mode, "MPP_ENC_SET_HEADER_MODE");
    ReadHeaders();
  }

  const EncoderFormat& Format() const noexcept { return m_format; }
  const std::vector<std::uint8_t>& Headers() const noexcept {
    return m_headers;
  }

  EncodedPacket Encode(MppBuffer buffer, std::uint64_t sequence,
                       std::chrono::microseconds pts);
  void Finish();

 private:
  void Control(MpiCmd command, void* argument, const char* name) const {
    CheckMpp(m_api->control(m_ctx.get(), command, argument), name);
  }

  void Configure();
  void ReadHeaders();
  void Submit(MppBuffer buffer, std::chrono::microseconds pts, bool eos);
  MppHandle<DestroyPacket> Receive();
  void CheckRunning() const {
    if (!m_ctx || m_finished) {
      throw std::logic_error(
          "MPP encoder session is no longer accepting input");
    }
  }

  EncoderFormat m_format;
  std::vector<std::uint8_t> m_headers;
  MppHandle<DestroyContext> m_ctx;
  MppApi* m_api = nullptr;
  bool m_finished = false;
};

void MppH264Encoder::Session::Configure() {
  MppEncCfg raw_cfg = nullptr;
  CheckMpp(mpp_enc_cfg_init(&raw_cfg), "mpp_enc_cfg_init");
  const MppHandle<DestroyConfig> cfg(raw_cfg);
  Control(MPP_ENC_GET_CFG, raw_cfg, "MPP_ENC_GET_CFG");
  const auto& options = m_format.config;
  const auto Set = [raw_cfg](const char* key, RK_S32 value) {
    CheckMpp(mpp_enc_cfg_set_s32(raw_cfg, key, value), key);
  };

  Set("prep:width", options.width);
  Set("prep:height", options.height);
  Set("prep:hor_stride", m_format.horizontal_stride);
  Set("prep:ver_stride", m_format.vertical_stride);
  Set("prep:format", MPP_FMT_YUV420SP);
  Set("prep:range", options.color_range == ColorRange::kFull
                        ? MPP_FRAME_RANGE_JPEG
                        : MPP_FRAME_RANGE_MPEG);

  Set("rc:mode", options.rate_control == RateControl::kCbr
                     ? MPP_ENC_RC_MODE_CBR
                     : MPP_ENC_RC_MODE_VBR);
  Set("rc:fps_in_flex", 0);
  Set("rc:fps_out_flex", 0);
  Set("rc:fps_in_num", options.fps);
  Set("rc:fps_out_num", options.fps);
  SetFpsDenominator(raw_cfg, "rc:fps_in_denom", "rc:fps_in_denorm");
  SetFpsDenominator(raw_cfg, "rc:fps_out_denom", "rc:fps_out_denorm");
  Set("rc:bps_min", m_format.minimum_bps);
  Set("rc:bps_target", options.target_bps);
  Set("rc:bps_max", m_format.maximum_bps);
  // The board SDK's GET_CFG reports GOP 60 before its reference scheduler
  // has received an initial GOP update. Setting that same value alone can
  // omit the change bit and leave an infinite GOP. Change only this local
  // config snapshot first; SET_CFG below applies the requested GOP once.
  Set("rc:gop", 0);
  Set("rc:gop", options.gop);
  CheckMpp(mpp_enc_cfg_set_u32(raw_cfg, "rc:drop_mode", 0), "rc:drop_mode");
  CheckMpp(mpp_enc_cfg_set_u32(raw_cfg, "split:mode", 0), "split:mode");
  Set("h264:profile", sc_h264_profile_high);
  Set("h264:level", sc_h264_level_4);
  Control(MPP_ENC_SET_CFG, raw_cfg, "MPP_ENC_SET_CFG");

  Control(MPP_ENC_GET_CFG, raw_cfg, "MPP_ENC_GET_CFG after apply");
  const auto Get = [raw_cfg](const char* key, int& value) {
    RK_S32 actual = 0;
    CheckMpp(mpp_enc_cfg_get_s32(raw_cfg, key, &actual), key);
    value = actual;
  };
  Get("rc:bps_min", m_format.minimum_bps);
  Get("rc:bps_target", m_format.config.target_bps);
  Get("rc:bps_max", m_format.maximum_bps);
  Get("rc:gop", m_format.config.gop);
}

void MppH264Encoder::Session::ReadHeaders() {
  std::array<std::uint8_t, 4096> storage{};
  MppPacket raw = nullptr;
  CheckMpp(mpp_packet_init(&raw, storage.data(), storage.size()),
           "mpp_packet_init for SPS/PPS");
  const MppHandle<DestroyPacket> packet(raw);
  mpp_packet_set_length(raw, 0);
  Control(MPP_ENC_GET_HDR_SYNC, raw, "MPP_ENC_GET_HDR_SYNC");
  AppendPacket(raw, storage.size(), m_headers);
  if ((NalTypesThroughFirstSlice(m_headers) & sc_parameter_sets) !=
      sc_parameter_sets) {
    throw std::runtime_error("MPP returned incomplete H.264 SPS/PPS");
  }
}

void MppH264Encoder::Session::Submit(MppBuffer buffer,
                                     std::chrono::microseconds pts, bool eos) {
  MppFrame raw = nullptr;
  CheckMpp(mpp_frame_init(&raw), "mpp_frame_init");
  const MppHandle<DestroyFrame> frame(raw);
  mpp_frame_set_width(raw, m_format.config.width);
  mpp_frame_set_height(raw, m_format.config.height);
  mpp_frame_set_hor_stride(raw, m_format.horizontal_stride);
  mpp_frame_set_ver_stride(raw, m_format.vertical_stride);
  mpp_frame_set_fmt(raw, MPP_FMT_YUV420SP);
  mpp_frame_set_pts(raw, pts.count());
  mpp_frame_set_eos(raw, eos);
  if (buffer) {
    mpp_frame_set_buffer(raw, buffer);
  }
  CheckMpp(m_api->encode_put_frame(m_ctx.get(), raw), "encode_put_frame");
}

MppHandle<DestroyPacket> MppH264Encoder::Session::Receive() {
  MppPacket raw = nullptr;
  const auto result = m_api->encode_get_packet(m_ctx.get(), &raw);
  MppHandle<DestroyPacket> packet(raw);
  CheckMpp(result, "encode_get_packet");
  if (!packet) {
    throw std::runtime_error("MPP did not return an encoded packet");
  }
  return packet;
}

EncodedPacket MppH264Encoder::Session::Encode(MppBuffer buffer,
                                              std::uint64_t sequence,
                                              std::chrono::microseconds pts) {
  CheckRunning();
  const auto byte_limit = static_cast<std::size_t>(m_format.horizontal_stride) *
                          m_format.vertical_stride * 3;
  try {
    Submit(buffer, pts, false);
    EncodedPacket result{{}, sequence, pts, false};
    for (std::size_t i = 0; i < sc_max_partition_count; ++i) {
      const auto packet = Receive();
      if (mpp_packet_get_eos(packet.get()) ||
          mpp_packet_get_pts(packet.get()) != pts.count()) {
        throw std::runtime_error("MPP packet does not match submitted frame");
      }
      AppendPacket(packet.get(), byte_limit, result.bytes);
      if (!mpp_packet_is_partition(packet.get()) ||
          mpp_packet_is_eoi(packet.get())) {
        if (result.bytes.empty()) {
          throw std::runtime_error("MPP returned an empty H.264 access unit");
        }
        const auto nal_types = NalTypesThroughFirstSlice(result.bytes);
        result.is_idr = (nal_types & sc_idr_type) != 0;
        if (result.is_idr &&
            (nal_types & sc_parameter_sets) != sc_parameter_sets) {
          // The board SDK can omit the parameter sets on the first IDR.
          result.bytes.insert(result.bytes.begin(), m_headers.begin(),
                              m_headers.end());
        }
        return result;
      }
    }
    throw std::runtime_error("MPP returned too many H.264 partitions");
  } catch (...) {
    // Tear down the session before the caller's slot can be made writable.
    m_ctx.reset();
    throw;
  }
}

void MppH264Encoder::Session::Finish() {
  CheckRunning();
  try {
    // Encode has already collected all access units in this synchronous mode.
    Submit(nullptr, std::chrono::microseconds{0}, true);
    const auto packet = Receive();
    if (!mpp_packet_get_eos(packet.get()) ||
        mpp_packet_get_length(packet.get()) != 0) {
      throw std::runtime_error("MPP did not return an empty EOS marker");
    }
    m_finished = true;
  } catch (...) {
    m_ctx.reset();
    throw;
  }
}

MppH264Encoder::InputFrame::InputFrame(std::shared_ptr<InputPool> pool,
                                       std::size_t slot,
                                       const Nv12FrameView& metadata)
    : m_pool(std::move(pool)),
      m_slot(slot),
      m_sequence(metadata.sequence),
      m_pts(metadata.pts) {}

MppH264Encoder::InputFrame::~InputFrame() noexcept { Release(); }

MppH264Encoder::InputFrame::InputFrame(InputFrame&& other) noexcept = default;

MppH264Encoder::InputFrame& MppH264Encoder::InputFrame::operator=(
    InputFrame&& other) noexcept {
  if (this != &other) {
    Release();
    m_pool = std::move(other.m_pool);
    m_slot = other.m_slot;
    m_sequence = other.m_sequence;
    m_pts = other.m_pts;
  }
  return *this;
}

void MppH264Encoder::InputFrame::Release() noexcept {
  if (m_pool) {
    m_pool->Release(m_slot);
    m_pool.reset();
  }
}

MppH264Encoder::MppH264Encoder(const EncoderConfig& config) {
  m_session = std::make_unique<Session>(MakeFormat(config));
  m_pool = std::make_shared<InputPool>(m_session->Format());
}

MppH264Encoder::~MppH264Encoder() noexcept = default;

const EncoderFormat& MppH264Encoder::Format() const noexcept {
  return m_session->Format();
}

const std::vector<std::uint8_t>& MppH264Encoder::Headers() const noexcept {
  return m_session->Headers();
}

std::optional<MppH264Encoder::InputFrame> MppH264Encoder::TryPrepare(
    const Nv12FrameView& frame) const {
  const auto slot = m_pool->Acquire();
  if (!slot) {
    return std::nullopt;
  }
  InputFrame prepared(m_pool, *slot, frame);
  m_pool->Copy(*slot, frame);
  return prepared;
}

EncodedPacket MppH264Encoder::Encode(InputFrame frame) {
  if (frame.m_pool != m_pool) {
    throw std::invalid_argument("input frame does not belong to this encoder");
  }
  return m_session->Encode(m_pool->Buffer(frame.m_slot), frame.m_sequence,
                           frame.m_pts);
}

void MppH264Encoder::Finish() { m_session->Finish(); }

}  // namespace EMBEDDEDIPC::ENCODER
