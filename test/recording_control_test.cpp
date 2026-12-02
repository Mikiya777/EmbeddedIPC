#include "recording_control.h"

#include <poll.h>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace std::chrono_literals;
using namespace EMBEDDEDIPC;
using namespace PIPELINE;
using namespace PIPELINE::INTERNAL;

void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

struct RecordingLog {
  std::vector<std::uint64_t> written;
  bool finished = false;
};

class TestRecording final : public IRecordingOutput {
 public:
  explicit TestRecording(RecordingLog& log) : m_log(log) {}
  void Write(const ENCODER::EncodedPacket& packet) override {
    m_log.written.push_back(packet.sequence);
  }
  void Finish() override { m_log.finished = true; }
  std::uint64_t BytesWritten() const noexcept override {
    return m_log.written.size();
  }

 private:
  RecordingLog& m_log;
};

void WaitForDeviceStop(const RecordingControl& control) {
  pollfd descriptor{control.StopFd(), POLLIN, 0};
  Check(poll(&descriptor, 1, 2000) == 1 && (descriptor.revents & POLLIN),
        "capture did not receive a stop notification");
}

void CaptureFailureDrainsAlreadyAcceptedFrames() {
  RecordingControl control;
  RecordingLog log;
  BoundedQueue<int> raw(4, 4);
  OutputSession outputs(RecordingConfig{}, [&](const std::string& error) {
    control.Report(error);
    raw.Cancel();
  });
  Check(outputs.Start([&] { return std::make_unique<TestRecording>(log); }, {}),
        "could not start recording");
  RunRecordingWorkers(
      control, outputs,
      {
          [&] {
            int frame = 1;
            Check(raw.TryPush(frame, 1), "first frame rejected");
            frame = 2;
            Check(raw.TryPush(frame, 1), "second frame rejected");
            throw std::runtime_error("camera unavailable");
          },
          [&] {
            while (auto frame = raw.Take()) {
              auto sequence = static_cast<std::uint64_t>(frame->value);
              if (!outputs.Publish({{1}, sequence, {}, sequence == 1})) break;
            }
          },
          [&] { raw.Close(); },
          [&] { raw.Cancel(); },
      },
      -1, 30s);
  RecordingResult result;
  outputs.Finish(result);
  Check(control.Error() == "capture: camera unavailable",
        "wrong capture error");
  Check(log.written == std::vector<std::uint64_t>{1, 2} && log.finished &&
            result.written_frames == 2,
        "capture failure lost accepted frames");
}

void EncoderFailureWakesCaptureAndFinalizesRecording() {
  RecordingControl control;
  RecordingLog log;
  BoundedQueue<int> raw(4, 4);
  OutputSession outputs(RecordingConfig{}, [&](const std::string& error) {
    control.Report(error);
    raw.Cancel();
  });
  Check(outputs.Start([&] { return std::make_unique<TestRecording>(log); }, {}),
        "could not start recording");
  bool capture_stopped = false;
  RunRecordingWorkers(
      control, outputs,
      {
          [&] {
            int frame = 1;
            Check(raw.TryPush(frame, 1), "first frame rejected");
            WaitForDeviceStop(control);
            capture_stopped = true;
          },
          [&] {
            Check(raw.Take().has_value(), "encoder did not see its input");
            Check(outputs.Publish({{1}, 1, {}, true}),
                  "file rejected first frame");
            throw std::runtime_error("MPP stopped");
          },
          [&] { raw.Close(); },
          [&] { raw.Cancel(); },
      },
      -1, 30s);
  RecordingResult result;
  outputs.Finish(result);
  Check(capture_stopped && control.Error() == "encoder: MPP stopped",
        "encoder failure did not stop capture");
  Check(log.written == std::vector<std::uint64_t>{1} && log.finished,
        "encoder failure lost the already encoded prefix");
}
}  // namespace

int main() {
  try {
    CaptureFailureDrainsAlreadyAcceptedFrames();
    EncoderFailureWakesCaptureAndFinalizesRecording();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
