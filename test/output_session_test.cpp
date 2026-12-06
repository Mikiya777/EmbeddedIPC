#include "output_session.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace EMBEDDEDIPC;
using namespace PIPELINE;
using namespace PIPELINE::INTERNAL;

void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

RecordingConfig Config(OutputMode mode = OutputMode::kBoth) {
  RecordingConfig config;
  config.output_mode = mode;
  return config;
}

ENCODER::EncodedPacket Packet(std::uint64_t sequence) {
  return {{1, 2, 3}, sequence, {}, sequence == 1};
}

struct RecordingLog {
  std::vector<std::uint64_t> sequences;
  bool finished = false;
};

class RecordingOutput final : public IRecordingOutput {
 public:
  explicit RecordingOutput(RecordingLog& log,
                           std::function<void()> before_write = {})
      : m_log(log), m_before_write(std::move(before_write)) {}

  void Write(const ENCODER::EncodedPacket& packet) override {
    if (m_before_write) m_before_write();
    m_log.sequences.push_back(packet.sequence);
    m_bytes += packet.bytes.size();
  }
  void Finish() override { m_log.finished = true; }
  std::uint64_t BytesWritten() const noexcept override { return m_bytes; }

 private:
  RecordingLog& m_log;
  const std::function<void()> m_before_write;
  std::uint64_t m_bytes = 0;
};

class PreviewOutput final : public IPreviewOutput {
 public:
  explicit PreviewOutput(bool failed = false) : m_failed(failed) {
    if (m_failed) m_result.worker_error = "preview worker failed";
  }

  void Publish(const PacketPtr&) override {
    if (m_stopped || m_failed) return;
    if (m_result.sent_packets == 0) {
      ++m_result.sent_packets;
    } else {
      ++m_pending;
    }
  }
  void RequestStop() override {
    m_result.discarded_packets += m_pending;
    m_pending = 0;
    m_stopped = true;
  }
  void Join() override {}
  bool Failed() const noexcept override { return m_failed; }
  const PREVIEW::PreviewResult& Result() const noexcept override {
    return m_result;
  }

 private:
  const bool m_failed;
  bool m_stopped = false;
  std::uint64_t m_pending = 0;
  PREVIEW::PreviewResult m_result;
};

void StorageStartFailureKeepsPreview() {
  std::atomic<int> failures{0};
  OutputSession outputs(Config(), [&](const std::string&) { ++failures; });
  const auto no_storage = []() -> std::unique_ptr<IRecordingOutput> {
    throw std::runtime_error("cannot open file");
  };
  Check(outputs.Start(no_storage,
                      [] { return std::make_unique<PreviewOutput>(); }),
        "preview did not start after recording setup failed");
  Check(outputs.Publish(Packet(1)),
        "preview did not survive recording failure");
  Check(!outputs.BeginStop(),
        "encoder should not drain raw frames for preview");
  RecordingResult result;
  outputs.Finish(result);
  Check(result.preview.sent_packets == 1 && failures == 0,
        "recording failure stopped preview");
  Check(result.storage_error == "cannot open file" &&
            !result.Succeeded(OutputMode::kBoth),
        "dual-output command must report a recording failure");
}

void PreviewFailureKeepsRecording() {
  RecordingLog log;
  std::atomic<int> failures{0};
  OutputSession outputs(Config(), [&](const std::string&) { ++failures; });
  Check(outputs.Start([&] { return std::make_unique<RecordingOutput>(log); },
                      [] { return std::make_unique<PreviewOutput>(true); }),
        "recording did not start after preview failure");
  Check(outputs.Publish(Packet(1)) && outputs.Publish(Packet(2)),
        "failed preview stopped the recording");
  RecordingResult result;
  outputs.Finish(result);
  Check(log.sequences == std::vector<std::uint64_t>{1, 2} && log.finished &&
            failures == 0,
        "healthy recording did not finish");
  Check(!result.preview.worker_error.empty() &&
            !result.Succeeded(OutputMode::kBoth),
        "dual-output command must report a preview failure");
}

void StopDiscardsPreviewAndDrainsRecording() {
  RecordingLog log;
  std::atomic<int> failures{0};
  OutputSession outputs(Config(), [&](const std::string&) { ++failures; });
  Check(outputs.Start([&] { return std::make_unique<RecordingOutput>(log); },
                      [] { return std::make_unique<PreviewOutput>(); }),
        "could not start both outputs");
  Check(outputs.Publish(Packet(1)) && outputs.Publish(Packet(2)),
        "could not publish initial packets");
  Check(outputs.BeginStop(), "healthy recording needs the queued raw frames");
  Check(outputs.Publish(Packet(3)), "recording refused the encoder tail");
  outputs.EndInput();

  RecordingResult result;
  outputs.Finish(result);
  Check(log.sequences == std::vector<std::uint64_t>{1, 2, 3} && log.finished,
        "recording did not write and finish its tail");
  Check(
      result.preview.sent_packets == 1 && result.preview.discarded_packets == 1,
      "preview did not drop its backlog or kept accepting after stop");
  Check(result.written_frames == 3 && result.written_bytes == 9 &&
            failures == 0 && result.Succeeded(OutputMode::kBoth),
        "graceful stop did not report both outcomes correctly");
}

void RecordingOverflowDrainsAcceptedPackets() {
  RecordingLog log;
  std::mutex mutex;
  std::condition_variable changed;
  bool release_writer = false;
  auto config = Config();
  config.output_packet_limit = 1;
  std::atomic<int> failures{0};
  OutputSession outputs(config, [&](const std::string&) { ++failures; });
  Check(outputs.Start(
            [&] {
              return std::make_unique<RecordingOutput>(log, [&] {
                std::unique_lock<std::mutex> lock(mutex);
                if (!changed.wait_for(lock, std::chrono::seconds{2},
                                      [&] { return release_writer; })) {
                  throw std::runtime_error("test did not release the writer");
                }
              });
            },
            [] { return std::make_unique<PreviewOutput>(); }),
        "could not start overflow test");
  const bool preview_continues = outputs.Publish(Packet(1)) &&
                                 outputs.Publish(Packet(2)) &&
                                 outputs.Publish(Packet(3));
  {
    std::lock_guard<std::mutex> lock(mutex);
    release_writer = true;
  }
  changed.notify_one();
  RecordingResult result;
  outputs.Finish(result);
  Check(preview_continues && failures == 0, "overflow interrupted preview");
  Check(
      result.preview.sent_packets == 1 && result.preview.discarded_packets == 2,
      "preview did not receive all packets during overflow");
  Check(result.output_rejections == 1 &&
            result.storage_error == "storage queue rejected sequence=2" &&
            log.sequences == std::vector<std::uint64_t>{1} && log.finished,
        "overflow did not preserve the recording prefix");
}

void LossOfOnlyOutputNotifiesPipeline() {
  RecordingLog log;
  std::atomic<bool> disk_failure_reported{false};
  OutputSession outputs(Config(OutputMode::kRecord),
                        [&](const std::string& error) {
                          if (error == "storage: disk full") {
                            disk_failure_reported = true;
                          }
                        });
  Check(outputs.Start(
            [&] {
              return std::make_unique<RecordingOutput>(
                  log, [] { throw std::runtime_error("disk full"); });
            },
            {}),
        "could not start recording");
  outputs.Publish(Packet(1));
  RecordingResult result;
  outputs.Finish(result);
  Check(disk_failure_reported && result.storage_error == "disk full" &&
            !log.finished && result.written_frames == 0,
        "loss of the only output did not notify the pipeline");
}
}  // namespace

int main() {
  try {
    StorageStartFailureKeepsPreview();
    PreviewFailureKeepsRecording();
    StopDiscardsPreviewAndDrainsRecording();
    RecordingOverflowDrainsAcceptedPackets();
    LossOfOnlyOutputNotifiesPipeline();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
