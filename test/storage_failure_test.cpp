#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>

#include "embeddedipc/storage/h264_file_writer.h"

namespace {
bool fail_sync = false;
bool short_write = false;
bool fail_write = false;

void Check(bool condition) {
  if (!condition) throw std::runtime_error("storage invariant failed");
}

template <typename Function>
void ExpectError(Function function, int expected_error) {
  try {
    function();
  } catch (const std::system_error& error) {
    Check(error.code().value() == expected_error);
    return;
  }
  throw std::runtime_error("expected storage error");
}
}  // namespace

// Only this test executable interposes the two I/O calls.
extern "C" int fdatasync(int fd) {
  if (fail_sync) {
    errno = ENOSPC;
    return -1;
  }
  return static_cast<int>(syscall(SYS_fdatasync, fd));
}

extern "C" ssize_t write(int fd, const void* data, size_t size) {
  if (fail_write) {
    errno = ENOSPC;
    return -1;
  }
  if (short_write) {
    short_write = false;
    fail_write = true;
    return syscall(SYS_write, fd, data, size < 2 ? size : 2);
  }
  return syscall(SYS_write, fd, data, size);
}

int main() {
  namespace STORAGE = EMBEDDEDIPC::STORAGE;
  // /dev/shm is a separate mounted filesystem in the Linux build container.
  char pattern[] = "/dev/shm/embeddedipc-storage.XXXXXX";
  const char* directory = mkdtemp(pattern);
  Check(directory != nullptr);
  const std::filesystem::path root(directory);
  const std::uint8_t payload[] = {0, 0, 1, 5};
  const auto config = [&](const char* name) {
    STORAGE::FileConfig result;
    result.path = (root / name).string();
    result.mount_root = "/dev/shm";
    return result;
  };

  {
    STORAGE::H264FileWriter writer(config("normal.h264"));
    writer.Write(payload, sizeof(payload));
    writer.Finish();
    Check(writer.BytesWritten() == sizeof(payload));
  }
  ExpectError([&] { STORAGE::H264FileWriter writer(config("normal.h264")); },
              EEXIST);
  {
    std::ifstream input(root / "normal.h264", std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
    Check(bytes ==
          std::string(reinterpret_cast<const char*>(payload), sizeof(payload)));
  }
  {
    STORAGE::H264FileWriter writer(config("partial.h264"));
    short_write = true;
    ExpectError([&] { writer.Write(payload, sizeof(payload)); }, ENOSPC);
    fail_write = false;
    Check(writer.BytesWritten() == 2);
  }
  {
    STORAGE::H264FileWriter writer(config("sync.h264"));
    writer.Write(payload, sizeof(payload));
    fail_sync = true;
    ExpectError([&] { writer.Finish(); }, ENOSPC);
    fail_sync = false;
  }
  std::filesystem::remove_all(root);
}
