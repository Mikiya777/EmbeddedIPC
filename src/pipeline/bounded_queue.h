#ifndef EMBEDDEDIPC_PIPELINE_BOUNDED_QUEUE_H_
#define EMBEDDEDIPC_PIPELINE_BOUNDED_QUEUE_H_

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {

// Capacity includes queued items and the item currently held by the consumer.
// Each successful Take must be paired with Complete, including error paths.
template <typename T>
class BoundedQueue {
 public:
  struct Entry {
    T value;
    std::size_t bytes;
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

  std::optional<Entry> Take() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait(lock, [this] { return m_closed || !m_pending.empty(); });
    if (m_pending.empty()) return std::nullopt;
    Entry entry = std::move(m_pending.front());
    m_pending.pop_front();
    return entry;
  }

  void Complete(std::size_t bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    --m_outstanding;
    m_bytes -= bytes;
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
