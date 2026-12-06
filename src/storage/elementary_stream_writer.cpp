#include "embeddedipc/storage/elementary_stream_writer.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace EMBEDDEDIPC::STORAGE {
namespace {
[[noreturn]] void Fail(const char* operation) {
  throw std::system_error(errno, std::generic_category(), operation);
}

dev_t ValidateVolume(const FileConfig& config) {
  namespace fs = std::filesystem;
  const auto mount = fs::canonical(config.mount_root);
  const auto parent = fs::canonical(fs::path(config.path).parent_path().empty()
                                        ? fs::path(".")
                                        : fs::path(config.path).parent_path());
  const auto relative = parent.lexically_relative(mount);
  if (relative.empty() || *relative.begin() == ".." ||
      mount == mount.root_path()) {
    throw std::invalid_argument(
        "output must be inside the required mount root");
  }
  struct stat volume{}, containing{}, destination{};
  if (stat(mount.c_str(), &volume) == -1 ||
      stat(mount.parent_path().c_str(), &containing) == -1 ||
      stat(parent.c_str(), &destination) == -1) {
    Fail("stat recording volume");
  }
  if (volume.st_dev == containing.st_dev ||
      volume.st_dev != destination.st_dev) {
    throw std::runtime_error(
        "recording volume is not mounted at the expected root");
  }
  return volume.st_dev;
}
}  // namespace

ElementaryStreamWriter::ElementaryStreamWriter(const FileConfig& config)
    : m_sync_interval(config.sync_interval),
      m_last_sync(std::chrono::steady_clock::now()) {
  if (config.path.empty() || config.mount_root.empty() ||
      config.sync_interval <= std::chrono::milliseconds::zero()) {
    throw std::invalid_argument("invalid recording file configuration");
  }
  const auto expected_device = ValidateVolume(config);
  m_fd = open(config.path.c_str(),
              O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
  if (m_fd == -1) Fail("create recording file");
  struct stat actual{};
  if (fstat(m_fd, &actual) == -1 || actual.st_dev != expected_device ||
      !S_ISREG(actual.st_mode)) {
    const int error = errno;
    close(m_fd);
    m_fd = -1;
    throw std::system_error(error ? error : EXDEV, std::generic_category(),
                            "recording file is outside expected volume");
  }
}

ElementaryStreamWriter::~ElementaryStreamWriter() noexcept {
  if (m_fd >= 0) close(m_fd);
}

void ElementaryStreamWriter::Write(const std::uint8_t* data, std::size_t size) {
  if (m_fd < 0 || (!data && size != 0)) {
    throw std::logic_error("invalid recording write");
  }
  // Stay below FAT32's per-file boundary even on a different filesystem.
  constexpr std::uint64_t sc_max_file_bytes = 0xffffffffULL;
  if (size > sc_max_file_bytes - m_bytes) {
    throw std::runtime_error("recording reached the single-file size limit");
  }
  std::size_t offset = 0;
  while (offset < size) {
    const auto length =
        std::min(size - offset,
                 static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
    const auto written = write(m_fd, data + offset, length);
    if (written == -1 && errno == EINTR) continue;
    if (written == -1) Fail("write recording");
    if (written == 0)
      throw std::runtime_error("recording write made no progress");
    offset += static_cast<std::size_t>(written);
    m_bytes += static_cast<std::size_t>(written);
  }
  if (std::chrono::steady_clock::now() - m_last_sync >= m_sync_interval) Sync();
}

void ElementaryStreamWriter::Sync() {
  int result;
  do {
    result = fdatasync(m_fd);
  } while (result == -1 && errno == EINTR);
  if (result == -1) Fail("fdatasync recording");
  m_last_sync = std::chrono::steady_clock::now();
}

void ElementaryStreamWriter::Finish() {
  if (m_fd < 0) return;
  Sync();
  const int fd = m_fd;
  m_fd = -1;
  if (close(fd) == -1) Fail("close recording");
}

std::uint64_t ElementaryStreamWriter::BytesWritten() const noexcept { return m_bytes; }

}  // namespace EMBEDDEDIPC::STORAGE
