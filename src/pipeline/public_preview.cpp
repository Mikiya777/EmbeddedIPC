#include "public_preview.h"

#include <sys/stat.h>

#include <ctime>
#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

#include "bounded_queue.h"

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr auto sc_demand_interval = 200ms;
constexpr auto sc_demand_lifetime = 8s;
constexpr auto sc_session_retry = 1000ms;

ENCODER::EncoderConfig ConfigureEncoder(ENCODER::EncoderConfig video,
                                      int target_bps) {
  video.codec = ENCODER::VideoCodec::kH265;
  video.rate_control = ENCODER::RateControl::kCbr;
  video.target_bps = target_bps;
  return video;
}
}  // namespace

class PublicPreview::Session {
 public:
  Session(const PublicPreviewConfig& config, const ENCODER::EncoderConfig& video)
      : encoder(video),
        frames(video.input_slots, std::numeric_limits<std::size_t>::max()),
        publisher(config.destination, encoder.Format(), encoder.Headers()) {}

  ENCODER::MppVideoEncoder encoder;
  BoundedQueue<ENCODER::MppVideoEncoder::InputFrame> frames;
  PREVIEW::NetworkPublisher publisher;
};

PublicPreview::PublicPreview(const PublicPreviewConfig& config,
                             ENCODER::EncoderConfig video)
    : m_config(config),
      m_video(ConfigureEncoder(video, config.target_bps)),
      m_thread(&PublicPreview::Run, this) {}

PublicPreview::~PublicPreview() { Join(); }

bool PublicPreview::Wanted() const noexcept {
  if (m_stop.load()) return false;
  struct stat file {};
  if (stat(m_config.demand_file.c_str(), &file) != 0 || !S_ISREG(file.st_mode))
    return false;
  const auto age = std::difftime(std::time(nullptr), file.st_mtime);
  return age >= 0 && age < sc_demand_lifetime.count();
}

void PublicPreview::Wait(std::chrono::milliseconds duration) {
  std::unique_lock<std::mutex> lock(m_stop_mutex);
  m_stop_changed.wait_for(lock, duration, [this] { return m_stop.load(); });
}

void PublicPreview::Submit(const ENCODER::Nv12FrameView& frame) noexcept {
  if (m_stop.load()) return;
  // A start/stop transition must never hold up the main capture callback.
  std::unique_lock<std::mutex> lock(m_active_mutex, std::try_to_lock);
  if (!lock || !m_active) return;
  try {
    auto prepared = m_active->encoder.TryPrepare(frame);
    if (prepared && m_active->frames.TryPush(*prepared, 0)) return;
  } catch (...) {
    // A failed secondary copy has no bearing on the primary frame.
  }
  ++m_input_drops;
}

void PublicPreview::Run() {
  while (!m_stop.load()) {
    if (!Wanted()) {
      Wait(sc_demand_interval);
      continue;
    }
    try {
      RunSession();
    } catch (const std::exception& error) {
      ++m_result.failures;
      m_result.last_error = error.what();
      Wait(sc_session_retry);
    } catch (...) {
      ++m_result.failures;
      m_result.last_error = "unknown public preview failure";
      Wait(sc_session_retry);
    }
  }
}

void PublicPreview::RunSession() {
  Session session(m_config, m_video);
  if (!Wanted()) return;
  {
    std::lock_guard<std::mutex> lock(m_active_mutex);
    m_active = &session;
  }
  ++m_result.starts;

  std::exception_ptr failure;
  bool encoded = false;
  try {
    auto next_check = Clock::now();
    while (!m_stop.load()) {
      const auto now = Clock::now();
      if (now >= next_check) {
        if (!Wanted()) break;
        next_check = now + sc_demand_interval;
      }
      if (session.publisher.Failed())
        throw std::runtime_error("public preview sender stopped");
      auto frame = session.frames.TakeFor(sc_demand_interval);
      if (!frame || m_stop.load()) continue;
      frame->ReleaseCapacity();
      auto packet = std::make_shared<const ENCODER::EncodedPacket>(
          session.encoder.Encode(std::move(frame->value)));
      ++m_result.encoded_frames;
      encoded = true;
      if (m_stop.load()) break;
      session.publisher.Publish(packet);
    }
  } catch (...) {
    failure = std::current_exception();
  }
  {
    std::lock_guard<std::mutex> lock(m_active_mutex);
    m_active = nullptr;
  }
  session.frames.Cancel();
  session.publisher.RequestStop();
  session.publisher.Join();
  const auto& sent = session.publisher.Result();
  m_result.sent_packets += sent.sent_packets;
  m_result.sent_bytes += sent.sent_bytes;
  m_result.connections += sent.connections;
  m_result.network_failures += sent.connection_failures + sent.send_failures;
  if (failure) std::rethrow_exception(failure);
  if (encoded) session.encoder.Finish();
}

void PublicPreview::RequestStop() {
  {
    std::lock_guard<std::mutex> lock(m_stop_mutex);
    m_stop.store(true);
  }
  m_stop_changed.notify_one();
}

void PublicPreview::Join() {
  RequestStop();
  if (m_thread.joinable()) m_thread.join();
}

PublicPreviewResult PublicPreview::Finish() {
  Join();
  m_result.input_drops = m_input_drops.load();
  return m_result;
}

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL
