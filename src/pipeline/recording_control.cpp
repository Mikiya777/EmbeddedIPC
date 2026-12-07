#include "recording_control.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {
namespace {
using Clock = std::chrono::steady_clock;

void WaitForStop(int external_fd, int internal_fd, Clock::time_point deadline) {
  pollfd descriptors[] = {{external_fd, POLLIN, 0}, {internal_fd, POLLIN, 0}};
  for (;;) {
    const auto now = Clock::now();
    if (now >= deadline) return;
    const auto remaining =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
    const auto timeout =
        static_cast<int>(std::min<std::int64_t>(remaining.count(), 1000));
    const int ready = poll(descriptors, 2, timeout);
    if (ready == -1 && errno == EINTR) continue;
    if (ready == -1) {
      throw std::system_error(errno, std::generic_category(), "poll recording");
    }
    for (const auto& descriptor : descriptors) {
      if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        throw std::runtime_error("recording stop descriptor failed");
      }
      if (descriptor.revents & POLLIN) return;
    }
  }
}

bool CallWorker(RecordingControl& control, const char* name,
                const std::function<void()>& job) {
  try {
    job();
    return true;
  } catch (const std::exception& error) {
    control.Report(std::string(name) + ": " + error.what());
  } catch (...) {
    control.Report(std::string(name) + ": unknown failure");
  }
  return false;
}
}  // namespace

RecordingControl::RecordingControl()
    : m_fd(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
  if (m_fd == -1)
    throw std::system_error(errno, std::generic_category(), "eventfd");
}

RecordingControl::~RecordingControl() { close(m_fd); }

void RecordingControl::NotifyStop() noexcept {
  int result;
  do {
    result = eventfd_write(m_fd, 1);
  } while (result == -1 && errno == EINTR);
  // EAGAIN means the counter is already full and therefore readable.
}

void RecordingControl::Report(const std::string& error) {
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_error.empty()) m_error = error;
  }
  NotifyStop();
}

std::string RecordingControl::Error() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_error;
}

void RunRecordingWorkers(RecordingControl& control, OutputSession& outputs,
                         const RecordingWorkers& workers, int stop_fd,
                         std::chrono::seconds duration) {
  std::thread capture;
  std::thread encoder;
  const bool started = CallWorker(control, "startup/control", [&] {
    encoder = std::thread([&] {
      if (!CallWorker(control, "encoder", workers.encode))
        workers.cancel_input();
      outputs.EndInput();
    });
    capture = std::thread([&] {
      CallWorker(control, "capture", workers.capture);
      workers.close_input();
    });
    WaitForStop(stop_fd, control.StopFd(), Clock::now() + duration);
  });

  control.NotifyStop();
  const bool drain = outputs.BeginStop();
  if (workers.stop_public_preview) workers.stop_public_preview();
  if (!started || !drain) workers.cancel_input();
  if (!started) outputs.EndInput();
  if (capture.joinable()) capture.join();
  workers.close_input();
  if (encoder.joinable()) encoder.join();
}

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL
