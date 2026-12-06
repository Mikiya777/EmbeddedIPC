#include "preview_sender.h"

#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using EMBEDDEDIPC::ENCODER::EncodedPacket;
using EMBEDDEDIPC::PREVIEW::PreviewConfig;
using namespace EMBEDDEDIPC::PREVIEW::INTERNAL;

void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

struct TransportLog {
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<std::uint64_t> sent;
  bool write_entered = false;
  bool interrupted = false;
  bool failed_connection_closed = false;

  template <typename Predicate>
  bool Wait(Predicate ready) {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, 2s, ready);
  }
};

class ScriptedConnection final : public IPreviewConnection {
 public:
  enum class Behavior { kSend, kBlockUntilCancelled, kFail };

  ScriptedConnection(TransportLog& log, Cancellation cancellation,
                     Behavior behavior)
      : m_log(log), m_cancellation(cancellation), m_behavior(behavior) {}
  ~ScriptedConnection() override {
    if (m_behavior != Behavior::kFail) return;
    {
      std::lock_guard<std::mutex> lock(m_log.mutex);
      m_log.failed_connection_closed = true;
    }
    m_log.changed.notify_all();
  }

  void Write(const EncodedPacket& packet) override {
    if (m_behavior == Behavior::kFail) throw NetworkError("send failed");
    if (m_behavior == Behavior::kBlockUntilCancelled) {
      {
        std::lock_guard<std::mutex> lock(m_log.mutex);
        m_log.write_entered = true;
      }
      m_log.changed.notify_all();
      const auto deadline = std::chrono::steady_clock::now() + 3s;
      while (!m_cancellation.Requested()) {
        if (std::chrono::steady_clock::now() >= deadline) {
          throw std::logic_error("test transport did not see cancellation");
        }
        std::this_thread::sleep_for(1ms);
      }
      {
        std::lock_guard<std::mutex> lock(m_log.mutex);
        m_log.interrupted = true;
      }
      m_log.changed.notify_all();
      throw NetworkError("write interrupted");
    }
    {
      std::lock_guard<std::mutex> lock(m_log.mutex);
      m_log.sent.push_back(packet.sequence);
    }
    m_log.changed.notify_all();
  }

 private:
  TransportLog& m_log;
  const Cancellation m_cancellation;
  const Behavior m_behavior;
};

PacketPtr Packet(std::uint64_t sequence, bool idr) {
  return std::make_shared<EncodedPacket>(
      EncodedPacket{{1, 2, 3}, sequence, std::chrono::microseconds{}, idr});
}

void OverflowCancelsOldConnectionAndResumesAtIdr() {
  using Behavior = ScriptedConnection::Behavior;
  TransportLog log;
  PreviewConfig config;
  config.packet_limit = 2;
  config.byte_limit = 9;
  int opened = 0;
  PreviewSender sender(config, [&](Cancellation cancellation) {
    return std::make_unique<ScriptedConnection>(
        log, cancellation,
        ++opened == 1 ? Behavior::kBlockUntilCancelled : Behavior::kSend);
  });
  sender.Publish(Packet(1, true));
  Check(log.Wait([&] { return log.write_entered; }),
        "first write did not start");
  sender.Publish(Packet(2, false));
  sender.Publish(Packet(3, false));  // One queued and one in flight fill it.
  Check(log.Wait([&] { return log.interrupted; }),
        "stale I/O was not cancelled");
  sender.Publish(Packet(4, false));
  sender.Publish(Packet(5, true));
  Check(log.Wait([&] { return !log.sent.empty(); }), "new IDR was not sent");
  sender.RequestStop();
  sender.Join();
  const auto& result = sender.Result();
  Check(log.sent == std::vector<std::uint64_t>{5}, "replayed an old packet");
  Check(result.overflow_resets == 1 && result.connections == 2 &&
            result.discarded_packets == 4 && result.sent_packets == 1 &&
            result.send_failures == 0 && !sender.Failed(),
        "overflow and restart statistics were incorrect");
}

void StopInterruptsNetworkWrite() {
  TransportLog log;
  PreviewSender sender(PreviewConfig{}, [&](Cancellation cancellation) {
    return std::make_unique<ScriptedConnection>(
        log, cancellation, ScriptedConnection::Behavior::kBlockUntilCancelled);
  });
  sender.Publish(Packet(1, true));
  Check(log.Wait([&] { return log.write_entered; }),
        "first write did not start");
  sender.Publish(Packet(2, false));
  sender.RequestStop();
  sender.Join();
  Check(log.interrupted && sender.Result().discarded_packets == 2 &&
            sender.Result().sent_packets == 0 && !sender.Failed(),
        "stop did not discard pending and in-flight data");
}

void StopInterruptsRetryBackoff() {
  TransportLog log;
  PreviewConfig config;
  config.retry_delay = 10s;
  PreviewSender sender(config, [&](Cancellation cancellation) {
    return std::make_unique<ScriptedConnection>(
        log, cancellation, ScriptedConnection::Behavior::kFail);
  });
  sender.Publish(Packet(1, true));
  Check(log.Wait([&] { return log.failed_connection_closed; }),
        "failed connection was not closed");
  const auto before_stop = std::chrono::steady_clock::now();
  sender.RequestStop();
  sender.Join();
  Check(std::chrono::steady_clock::now() - before_stop < 2s &&
            sender.Result().send_failures == 1 && !sender.Failed(),
        "stop did not interrupt the retry wait");
}
}  // namespace

int main() {
  try {
    OverflowCancelsOldConnectionAndResumesAtIdr();
    StopInterruptsNetworkWrite();
    StopInterruptsRetryBackoff();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
