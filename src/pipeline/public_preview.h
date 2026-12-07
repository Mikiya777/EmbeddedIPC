#ifndef EMBEDDEDIPC_PIPELINE_PUBLIC_PREVIEW_H_
#define EMBEDDEDIPC_PIPELINE_PUBLIC_PREVIEW_H_

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "embeddedipc/pipeline/recording_pipeline.h"

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {

// One consumer for the public encoder. Capture submits borrowed views, and
// returns as soon as a copy to the public encoder's pool is made or skipped.
class PublicPreview {
 public:
  PublicPreview(const PublicPreviewConfig& config, ENCODER::EncoderConfig video);
  ~PublicPreview();
  PublicPreview(const PublicPreview&) = delete;
  PublicPreview& operator=(const PublicPreview&) = delete;

  void Submit(const ENCODER::Nv12FrameView& frame) noexcept;
  void RequestStop();
  PublicPreviewResult Finish();

 private:
  class Session;

  void Run();
  void RunSession();
  bool Wanted() const noexcept;
  void Wait(std::chrono::milliseconds duration);
  void Join();

  const PublicPreviewConfig m_config;
  const ENCODER::EncoderConfig m_video;
  std::mutex m_active_mutex;
  Session* m_active = nullptr;  // Only accessible while holding m_active_mutex.
  std::mutex m_stop_mutex;
  std::condition_variable m_stop_changed;
  std::atomic<bool> m_stop{false};
  std::atomic<std::uint64_t> m_input_drops{0};
  PublicPreviewResult m_result;
  std::thread m_thread;
};

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL

#endif  // EMBEDDEDIPC_PIPELINE_PUBLIC_PREVIEW_H_
