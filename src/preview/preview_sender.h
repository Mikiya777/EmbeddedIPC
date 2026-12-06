#ifndef EMBEDDEDIPC_PREVIEW_PREVIEW_SENDER_H_
#define EMBEDDEDIPC_PREVIEW_PREVIEW_SENDER_H_

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "embeddedipc/preview/network_publisher.h"

namespace EMBEDDEDIPC::PREVIEW::INTERNAL {

using PacketPtr = std::shared_ptr<const ENCODER::EncodedPacket>;

class NetworkError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Valid for the lifetime of one connection, which always ends before the sender
// joins. A stale generation interrupts in-flight I/O without taking its lock.
class Cancellation {
 public:
  bool Requested() const noexcept {
    return m_stop.load() || m_generation.load() != m_expected;
  }

 private:
  friend class PreviewSender;

  Cancellation(const std::atomic<bool>& stop,
               const std::atomic<std::uint64_t>& generation,
               std::uint64_t expected) noexcept
      : m_stop(stop), m_generation(generation), m_expected(expected) {}

  const std::atomic<bool>& m_stop;
  const std::atomic<std::uint64_t>& m_generation;
  const std::uint64_t m_expected;
};

class IPreviewConnection {
 public:
  virtual ~IPreviewConnection() = default;
  virtual void Write(const ENCODER::EncodedPacket& packet) = 0;
};

// Owns the producer queue and sends from IDR after each reset. The factory
// opens a connection and reports recoverable transport failures as
// NetworkError.
class PreviewSender {
 public:
  using OpenConnection =
      std::function<std::unique_ptr<IPreviewConnection>(Cancellation)>;

  PreviewSender(const PreviewConfig& config, OpenConnection open);
  ~PreviewSender();

  void Publish(const PacketPtr& packet);
  void RequestStop();
  void Join();
  const PreviewResult& Result() const noexcept { return m_result; }
  bool Failed() const noexcept { return m_failed.load(); }

 private:
  void ResetLocked();
  void Run() noexcept;
  void Send();

  const std::size_t m_packet_limit;
  const std::size_t m_byte_limit;
  const std::chrono::milliseconds m_retry_delay;
  const OpenConnection m_open;
  std::atomic<bool> m_stop{false};
  std::atomic<bool> m_failed{false};
  std::atomic<std::uint64_t> m_generation{1};
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::deque<PacketPtr> m_pending;
  bool m_wait_for_idr = true;
  std::size_t m_packets = 0;
  std::size_t m_bytes = 0;
  PreviewResult m_result;
  std::thread m_thread;
};

}  // namespace EMBEDDEDIPC::PREVIEW::INTERNAL
#endif  // EMBEDDEDIPC_PREVIEW_PREVIEW_SENDER_H_
