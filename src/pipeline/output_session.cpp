#include "output_session.h"

#include <exception>
#include <stdexcept>
#include <utility>

namespace EMBEDDEDIPC::PIPELINE::INTERNAL {

OutputSession::OutputSession(const RecordingConfig& config,
                             FailureHandler on_failure)
    : m_mode(config.output_mode),
      m_on_failure(std::move(on_failure)),
      m_packets(config.output_packet_limit, config.output_byte_limit) {}

OutputSession::~OutputSession() { Join(); }

bool OutputSession::Start(const RecordingFactory& record,
                          const PreviewFactory& preview) {
  if (m_mode != OutputMode::kPreview) {
    try {
      m_recording = record();
    } catch (const std::exception& error) {
      m_recording_error = error.what();
    }
  }
  if (m_mode != OutputMode::kRecord) {
    try {
      m_preview = preview();
    } catch (const std::exception& error) {
      m_preview_start_error = error.what();
    }
  }
  if (m_recording) {
    m_recording_active.store(true);
    try {
      m_recording_worker = std::thread(&OutputSession::WriteRecording, this);
    } catch (const std::exception& error) {
      m_recording_active.store(false);
      m_recording_error = error.what();
    }
  }
  return m_recording_active.load() || PreviewActive();
}

bool OutputSession::Publish(ENCODER::EncodedPacket packet) {
  PacketPtr shared =
      std::make_shared<ENCODER::EncodedPacket>(std::move(packet));
  if (m_preview) m_preview->Publish(shared);
  if (m_recording_active.load()) {
    const auto bytes = shared->bytes.size();
    const auto sequence = shared->sequence;
    if (!m_packets.TryPush(shared, bytes) &&
        m_recording_active.exchange(false)) {
      ++m_output_rejections;
      m_recording_rejection =
          "storage queue rejected sequence=" + std::to_string(sequence);
      m_packets.Close();
    }
  }
  if (m_recording_active.load() || PreviewActive()) return true;

  m_on_failure(m_recording_rejection.empty() ? "all outputs stopped"
                                             : m_recording_rejection);
  return false;
}

void OutputSession::EndInput() { m_packets.Close(); }

bool OutputSession::BeginStop() {
  if (m_preview && !m_preview_stopping) {
    m_preview->RequestStop();
    m_preview_stopping = true;
  }
  return m_recording_active.load();
}

void OutputSession::Finish(RecordingResult& result) {
  Join();
  result.written_frames = m_written_frames;
  if (m_recording) result.written_bytes = m_recording->BytesWritten();
  result.output_rejections = m_output_rejections;
  const auto peaks = m_packets.HighWatermark();
  result.output_peak_packets = peaks.items;
  result.output_peak_bytes = peaks.bytes;
  result.storage_error =
      m_recording_error.empty() ? m_recording_rejection : m_recording_error;
  if (m_preview) {
    result.preview = m_preview->Result();
  } else {
    result.preview.worker_error = m_preview_start_error;
  }
}

bool OutputSession::PreviewActive() const noexcept {
  return m_preview && !m_preview->Failed();
}

void OutputSession::WriteRecording() {
  try {
    while (auto entry = m_packets.Take()) {
      if (m_written_frames == 0 && !entry->value->is_idr) {
        throw std::runtime_error("recording must start on an IDR");
      }
      m_recording->Write(*entry->value);
      ++m_written_frames;
    }
    m_recording->Finish();
  } catch (const std::exception& error) {
    FailRecording(error.what());
  } catch (...) {
    FailRecording("unknown failure");
  }
}

void OutputSession::FailRecording(const std::string& error) {
  m_recording_error = error;
  m_recording_active.store(false);
  m_packets.Cancel();
  if (!PreviewActive()) m_on_failure("storage: " + error);
}

void OutputSession::Join() {
  if (m_joined) return;
  BeginStop();
  EndInput();
  if (m_recording_worker.joinable()) m_recording_worker.join();
  if (m_preview) m_preview->Join();
  m_joined = true;
}

}  // namespace EMBEDDEDIPC::PIPELINE::INTERNAL
