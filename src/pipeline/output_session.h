#ifndef EMBEDDEDIPC_PIPELINE_OUTPUT_SESSION_H_
#define EMBEDDEDIPC_PIPELINE_OUTPUT_SESSION_H_

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

#include "bounded_queue.h"
#include "embeddedipc/pipeline/recording_pipeline.h"

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {

using PacketPtr = std::shared_ptr<const ENCODER::EncodedPacket>;

class IRecordingOutput {
 public:
  virtual ~IRecordingOutput() = default;
  virtual void Write(const ENCODER::EncodedPacket& packet) = 0;
  virtual void Finish() = 0;
  virtual std::uint64_t BytesWritten() const noexcept = 0;
};

class IPreviewOutput {
 public:
  virtual ~IPreviewOutput() = default;
  virtual void Publish(const PacketPtr& packet) = 0;
  virtual void RequestStop() = 0;
  virtual void Join() = 0;
  virtual bool Failed() const noexcept = 0;
  virtual const PREVIEW::PreviewResult& Result() const noexcept = 0;
};

class OutputSession {
 public:
  using RecordingFactory = std::function<std::unique_ptr<IRecordingOutput>()>;
  using PreviewFactory = std::function<std::unique_ptr<IPreviewOutput>()>;
  // May be called by the encoder or recording worker.
  using FailureHandler = std::function<void(const std::string&)>;

  OutputSession(const RecordingConfig& config, FailureHandler on_failure);
  ~OutputSession();

  // Start once, on the owner thread, before feeding packets.
  bool Start(const RecordingFactory& record, const PreviewFactory& preview);

  // Single producer. Returns false after loss of every output.
  bool Publish(ENCODER::EncodedPacket packet);
  void EndInput();

  // Owner thread. Cancels preview and returns whether to keep encoding
  // already accepted input for recording.
  bool BeginStop();
  // Collect results after the producer has joined.
  void Finish(RecordingResult& result);

 private:
  bool PreviewActive() const noexcept;
  void WriteRecording();
  void FailRecording(const std::string& error);
  void Join();

  const OutputMode m_mode;
  const FailureHandler m_on_failure;
  BoundedQueue<PacketPtr> m_packets;
  std::unique_ptr<IRecordingOutput> m_recording;
  std::unique_ptr<IPreviewOutput> m_preview;
  std::atomic<bool> m_recording_active{false};
  std::thread m_recording_worker;
  bool m_preview_stopping = false;
  bool m_joined = false;

  // Written by the recording worker after startup and collected after Join.
  std::uint64_t m_written_frames = 0;
  std::string m_recording_error;
  // Written by the encoder and collected after it joins.
  std::uint64_t m_output_rejections = 0;
  std::string m_recording_rejection;
  std::string m_preview_start_error;
};

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL
#endif  // EMBEDDEDIPC_PIPELINE_OUTPUT_SESSION_H_
