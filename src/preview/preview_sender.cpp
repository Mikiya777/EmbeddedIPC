#include "preview_sender.h"

#include <algorithm>
#include <utility>

namespace EMBEDDEDIPC::PREVIEW::INTERNAL {

PreviewSender::PreviewSender(const PreviewConfig& config, OpenConnection open)
    : m_packet_limit(config.packet_limit),
      m_byte_limit(config.byte_limit),
      m_retry_delay(config.retry_delay),
      m_open(std::move(open)) {
  if (m_packet_limit == 0 || m_byte_limit == 0 || !m_open ||
      m_retry_delay.count() < 1 || m_retry_delay > std::chrono::seconds{30}) {
    throw std::invalid_argument("invalid preview sender configuration");
  }
  m_thread = std::thread(&PreviewSender::Run, this);
}

PreviewSender::~PreviewSender() {
  RequestStop();
  Join();
}

void PreviewSender::Publish(const PacketPtr& packet) {
  std::unique_lock<std::mutex> lock(m_mutex);
  if (m_stop.load()) return;
  if (m_wait_for_idr && !packet->is_idr) {
    ++m_result.discarded_packets;
    return;
  }
  const auto bytes = packet->bytes.size();
  if (m_packets >= m_packet_limit || bytes > m_byte_limit - m_bytes) {
    ++m_result.overflow_resets;
    ++m_result.discarded_packets;
    ResetLocked();
  } else {
    m_pending.push_back(packet);
    m_wait_for_idr = false;
    ++m_packets;
    m_bytes += bytes;
    m_result.peak_packets = std::max(m_result.peak_packets, m_packets);
    m_result.peak_bytes = std::max(m_result.peak_bytes, m_bytes);
  }
  lock.unlock();
  m_changed.notify_one();
}

void PreviewSender::RequestStop() {
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stop.exchange(true)) return;
    ResetLocked();
  }
  m_changed.notify_all();
}

void PreviewSender::Join() {
  if (m_thread.joinable()) m_thread.join();
}

void PreviewSender::ResetLocked() {
  ++m_generation;
  m_wait_for_idr = true;
  for (const auto& packet : m_pending) m_bytes -= packet->bytes.size();
  m_result.discarded_packets += m_pending.size();
  m_packets -= m_pending.size();
  m_pending.clear();
}

void PreviewSender::Run() noexcept {
  try {
    Send();
  } catch (const std::exception& error) {
    m_result.worker_error = error.what();
    m_failed.store(true);
    RequestStop();
  } catch (...) {
    m_result.worker_error = "unknown preview worker failure";
    m_failed.store(true);
    RequestStop();
  }
}

void PreviewSender::Send() {
  std::unique_ptr<IPreviewConnection> connection;
  std::uint64_t connection_generation = 0;
  for (;;) {
    PacketPtr packet;
    std::uint64_t generation;
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_changed.wait(lock, [&] {
        return m_stop.load() || !m_pending.empty() ||
               (connection && m_generation.load() != connection_generation);
      });
      if (m_stop.load()) return;
      generation = m_generation.load();
      if (connection && generation != connection_generation) {
        lock.unlock();
        connection.reset();
        continue;
      }
      packet = std::move(m_pending.front());
      m_pending.pop_front();
    }

    bool sent = false;
    bool retry = false;
    try {
      if (!connection) {
        if (!packet->is_idr)
          throw std::logic_error("preview session must start on IDR");
        connection = m_open(Cancellation(m_stop, m_generation, generation));
        if (!connection)
          throw std::logic_error("preview connection was not opened");
        connection_generation = generation;
        ++m_result.connections;
      }
      if (!m_stop.load() && m_generation.load() == generation) {
        connection->Write(*packet);
        ++m_result.sent_packets;
        m_result.sent_bytes += packet->bytes.size();
        sent = true;
      }
    } catch (const NetworkError& error) {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (!m_stop.load() && m_generation.load() == generation) {
        if (connection_generation != generation)
          ++m_result.connection_failures;
        else
          ++m_result.send_failures;
        m_result.last_network_error = error.what();
        ResetLocked();
        retry = true;
      }
    }
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      --m_packets;
      m_bytes -= packet->bytes.size();
      if (!sent) ++m_result.discarded_packets;
    }
    if (m_generation.load() != generation || retry) connection.reset();
    if (retry) {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_changed.wait_for(lock, m_retry_delay, [&] { return m_stop.load(); });
      // Prefer an IDR produced after backoff to a queued, older one.
      ResetLocked();
    }
  }
}

}  // namespace EMBEDDEDIPC::PREVIEW::INTERNAL
