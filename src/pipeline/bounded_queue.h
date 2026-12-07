#ifndef EMBEDDEDIPC_PIPELINE_BOUNDED_QUEUE_H_
#define EMBEDDEDIPC_PIPELINE_BOUNDED_QUEUE_H_

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {

// Capacity includes queued items and the item currently held by the consumer.
// Taking an item reserves its capacity until the returned object releases it.
// A taken item must be destroyed before the queue.
template <typename T>
class BoundedQueue {
  static_assert(std::is_nothrow_move_constructible_v<T>);

 public:
  class InFlight {
   public:
    ~InFlight() { ReleaseCapacity(); }
    InFlight(const InFlight&) = delete;
    InFlight& operator=(const InFlight&) = delete;
    InFlight(InFlight&& other) noexcept
        : value(std::move(other.value)),
          m_owner(std::exchange(other.m_owner, nullptr)),
          m_bytes(other.m_bytes) {}

    void ReleaseCapacity() {
      if (m_owner) {
        m_owner->Complete(m_bytes);
        m_owner = nullptr;
      }
    }

    T value;

   private:
    friend class BoundedQueue<T>;
    InFlight(BoundedQueue* owner, T&& item, std::size_t bytes) noexcept
        : value(std::move(item)), m_owner(owner), m_bytes(bytes) {}

    BoundedQueue* m_owner;
    std::size_t m_bytes;
  };
  struct Peaks {
    std::size_t items = 0;
    std::size_t bytes = 0;
  };

  BoundedQueue(std::size_t item_limit, std::size_t byte_limit)
      : m_item_limit(item_limit), m_byte_limit(byte_limit) {}

  bool TryPush(T& value, std::size_t bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closed || m_outstanding >= m_item_limit ||
        bytes > m_byte_limit - m_bytes)
      return false;
    m_pending.push_back({std::move(value), bytes});
    ++m_outstanding;
    m_bytes += bytes;
    m_peaks.items = std::max(m_peaks.items, m_outstanding);
    m_peaks.bytes = std::max(m_peaks.bytes, m_bytes);
    m_changed.notify_one();
    return true;
  }

  std::optional<InFlight> Take() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait(lock, [this] { return m_closed || !m_pending.empty(); });
    return PopFront();
  }

  std::optional<InFlight> TakeFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait_for(lock, timeout, [this] {
      return m_closed || !m_pending.empty();
    });
    return PopFront();
  }

  void Close() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_closed = true;
    m_changed.notify_all();
  }

  void Cancel() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_closed = true;
    for (const auto& entry : m_pending) m_bytes -= entry.bytes;
    m_outstanding -= m_pending.size();
    m_pending.clear();
    m_changed.notify_all();
  }

  Peaks HighWatermark() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_peaks;
  }

 private:
  struct Entry {
    T value;
    std::size_t bytes;
  };

  std::optional<InFlight> PopFront() {
    if (m_pending.empty()) return std::nullopt;
    auto& pending = m_pending.front();
    InFlight entry(this, std::move(pending.value), pending.bytes);
    m_pending.pop_front();
    return entry;
  }

  void Complete(std::size_t bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    --m_outstanding;
    m_bytes -= bytes;
  }

  const std::size_t m_item_limit;
  const std::size_t m_byte_limit;
  mutable std::mutex m_mutex;
  std::condition_variable m_changed;
  std::deque<Entry> m_pending;
  bool m_closed = false;
  std::size_t m_outstanding = 0;
  std::size_t m_bytes = 0;
  Peaks m_peaks;
};

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL
#endif  // EMBEDDEDIPC_PIPELINE_BOUNDED_QUEUE_H_
