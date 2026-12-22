#include "kvstore/metadata_log.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
namespace kvse {
namespace {
struct Header {
  uint32_t magic;
  uint16_t version;
  uint16_t type;
  uint32_t bytes;
  uint32_t crc;
};
uint32_t crc32(const uint8_t *p, size_t n) {
  uint32_t c = ~0u;
  for (size_t i = 0; i < n; ++i) {
    c ^= p[i];
    for (int b = 0; b < 8; ++b)
      c = (c >> 1) ^ (0xedb88320u & -(c & 1u));
  }
  return ~c;
}
} // namespace
FileMetadataLog::FileMetadataLog(std::string p) : path_(std::move(p)) {}
FileMetadataLog::~FileMetadataLog() {
  if (fd_ >= 0)
    ::close(fd_);
}
Status FileMetadataLog::open() {
  fd_ = ::open(path_.c_str(), O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC, 0600);
  return fd_ < 0 ? Status::IoError : Status::Ok;
}
Status FileMetadataLog::append(uint16_t type, const void *data, uint32_t bytes,
                               bool sync) {
  if (fd_ < 0 || (!data && bytes))
    return Status::InvalidArg;
  std::lock_guard lk(mu_);
  Header h{0x4b565345u, 1, type, bytes,
           crc32(static_cast<const uint8_t *>(data), bytes)};
  auto write_all = [&](const void *p, size_t n) {
    auto *b = static_cast<const uint8_t *>(p);
    while (n) {
      ssize_t r = ::write(fd_, b, n);
      if (r < 0) {
        if (errno == EINTR)
          continue;
        return false;
      }
      b += r;
      n -= static_cast<size_t>(r);
    }
    return true;
  };
  if (!write_all(&h, sizeof(h)) || !write_all(data, bytes))
    return Status::IoError;
  if (sync && ::fdatasync(fd_))
    return Status::IoError;
  return Status::Ok;
}
} // namespace kvse
