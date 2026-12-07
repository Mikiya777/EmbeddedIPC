#ifndef EMBEDDEDIPC_PIPELINE_RECORDING_PIPELINE_H_
#define EMBEDDEDIPC_PIPELINE_RECORDING_PIPELINE_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "embeddedipc/capture/v4l2_capture.h"
#include "embeddedipc/encoder/mpp_video_encoder.h"
#include "embeddedipc/preview/network_publisher.h"
#include "embeddedipc/storage/elementary_stream_writer.h"

namespace EMBEDDEDIPC::PIPELINE {

enum class OutputMode { kRecord, kPreview, kBoth };

struct PublicPreviewConfig {
  PREVIEW::PreviewConfig destination;
  std::string demand_file;
  int target_bps = 1000000;
};

struct PublicPreviewResult {
  std::uint64_t starts = 0;
  std::uint64_t encoded_frames = 0;
  std::uint64_t input_drops = 0;
  std::uint64_t sent_packets = 0;
  std::uint64_t sent_bytes = 0;
  std::uint64_t connections = 0;
  std::uint64_t failures = 0;
  std::uint64_t network_failures = 0;
  std::string last_error;
};

struct RecordingConfig {
  CAPTURE::CaptureConfig capture;
  ENCODER::EncoderConfig encoder;
  STORAGE::FileConfig file;
  std::chrono::seconds duration{600};
  std::size_t output_packet_limit = 64;
  std::size_t output_byte_limit = 8 * 1024 * 1024;
  OutputMode output_mode = OutputMode::kRecord;
  PREVIEW::PreviewConfig preview;
  std::optional<PublicPreviewConfig> public_preview;
};

struct RecordingResult {
  CAPTURE::CaptureStats capture;
  std::uint64_t encoded_frames = 0;
  std::uint64_t written_frames = 0;
  std::uint64_t written_bytes = 0;
  std::uint64_t output_rejections = 0;
  std::size_t input_peak_frames = 0;
  std::size_t output_peak_packets = 0;
  std::size_t output_peak_bytes = 0;
  double encode_p50_ms = 0;
  double encode_p95_ms = 0;
  double encode_max_ms = 0;
  std::chrono::milliseconds elapsed{};
  std::string error;
  std::string storage_error;
  PREVIEW::PreviewResult preview;
  PublicPreviewResult public_preview;

  bool Succeeded(OutputMode mode) const noexcept {
    return error.empty() && storage_error.empty() &&
           (mode == OutputMode::kRecord ||
            (preview.worker_error.empty() && preview.sent_packets != 0));
  }
};

// Blocking session. Drains a healthy recording and cancels preview on stop.
// error reports a capture/encoder/control failure or loss of all active outputs.
// A readable caller-owned stop fd requests graceful stop. Failures are returned
// in error with partial counters. Invalid configuration throws before startup.
RecordingResult Record(const RecordingConfig& config, int stop_fd = -1);

}  // namespace EMBEDDEDIPC::PIPELINE
#endif  // EMBEDDEDIPC_PIPELINE_RECORDING_PIPELINE_H_
