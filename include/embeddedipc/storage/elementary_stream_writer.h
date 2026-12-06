#ifndef EMBEDDEDIPC_STORAGE_ELEMENTARY_STREAM_WRITER_H_
#define EMBEDDEDIPC_STORAGE_ELEMENTARY_STREAM_WRITER_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace EMBEDDEDIPC::STORAGE {

struct FileConfig {
  std::string path;
  std::string mount_root = "/media/usb0";
  std::chrono::milliseconds sync_interval{2000};
};

// Single-threaded, exclusively created file on the specified mounted volume.
// Write/Finish report I/O errors. Destruction closes the fd without throwing.
class ElementaryStreamWriter {
 public:
  explicit ElementaryStreamWriter(const FileConfig& config);
  ~ElementaryStreamWriter() noexcept;
  ElementaryStreamWriter(const ElementaryStreamWriter&) = delete;
  ElementaryStreamWriter& operator=(const ElementaryStreamWriter&) = delete;

  void Write(const std::uint8_t* data, std::size_t size);
  void Finish();
  std::uint64_t BytesWritten() const noexcept;

 private:
  void Sync();
  int m_fd = -1;
  std::uint64_t m_bytes = 0;
  std::chrono::milliseconds m_sync_interval;
  std::chrono::steady_clock::time_point m_last_sync;
};

}  // namespace EMBEDDEDIPC::STORAGE
#endif  // EMBEDDEDIPC_STORAGE_ELEMENTARY_STREAM_WRITER_H_
