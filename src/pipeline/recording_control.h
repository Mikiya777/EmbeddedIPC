#ifndef EMBEDDEDIPC_PIPELINE_RECORDING_CONTROL_H_
#define EMBEDDEDIPC_PIPELINE_RECORDING_CONTROL_H_

#include <chrono>
#include <functional>
#include <mutex>
#include <string>

#include "output_session.h"

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {

class RecordingControl {
 public:
  RecordingControl();
  ~RecordingControl();
  RecordingControl(const RecordingControl&) = delete;
  RecordingControl& operator=(const RecordingControl&) = delete;

  int StopFd() const noexcept { return m_fd; }
  void NotifyStop() noexcept;
  void Report(const std::string& error);
  std::string Error() const;

 private:
  const int m_fd;
  mutable std::mutex m_mutex;
  std::string m_error;
};

struct RecordingWorkers {
  std::function<void()> capture;
  std::function<void()> encode;
  std::function<void()> close_input;
  std::function<void()> cancel_input;
  std::function<void()> stop_public_preview{};
};

// Starts both jobs and joins them before returning. The owner may collect
// output results after this function, once no more encoded images can arrive.
void RunRecordingWorkers(RecordingControl& control, OutputSession& outputs,
                         const RecordingWorkers& workers, int stop_fd,
                         std::chrono::seconds duration);

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL
#endif  // EMBEDDEDIPC_PIPELINE_RECORDING_CONTROL_H_
