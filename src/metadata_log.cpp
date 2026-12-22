#include "kvstore/metadata_log.hpp"
#include <bit>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

namespace kvse {
namespace {
static_assert(std::endian::native == std::endian::little,
              "Metadata Log v1 requires little-endian host encoding");
#pragma pack(push, 1)
struct LogFileHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t header_bytes;
};
struct RecordHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t payload_len;
    uint32_t payload_crc;
};
#pragma pack(pop)
constexpr uint32_t kLogFileMagic = 0x4b565345u;
constexpr uint32_t kRecordMagic = 0x4b565342u;
constexpr uint16_t kLogVersion = 1;
constexpr uint32_t kMaxPayload = 16u * 1024u * 1024u;
uint32_t crc32(const uint8_t *p, size_t n) {
    uint32_t c = ~0u;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}
bool pread_all(int fd, void *buf, size_t len, off_t off, size_t &got) {
    auto *p = static_cast<uint8_t *>(buf);
    got = 0;
    while (got < len) {
        ssize_t n =
            ::pread(fd, p + got, len - got, off + static_cast<off_t>(got));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return true;
        got += static_cast<size_t>(n);
    }
    return true;
}
bool write_all(int fd, const void *buf, size_t len) {
    auto *p = static_cast<const uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t n = ::write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        done += static_cast<size_t>(n);
    }
    return true;
}
} // namespace
FileMetadataLog::FileMetadataLog(std::string p) : path_(std::move(p)) {}
FileMetadataLog::~FileMetadataLog() {
    if (fd_ >= 0)
        ::close(fd_);
}
Status FileMetadataLog::open() {
    std::lock_guard lk(mu_);
    if (fd_ >= 0)
        return Status::Busy;
    fd_ = ::open(path_.c_str(), O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC, 0600);
    if (fd_ < 0)
        return Status::IoError;
    struct stat st {};
    if (::fstat(fd_, &st) != 0) {
        ::close(fd_);
        fd_ = -1;
        return Status::IoError;
    }
    if (st.st_size == 0) {
        const LogFileHeader h{kLogFileMagic, kLogVersion,
                              sizeof(LogFileHeader)};
        if (!write_all(fd_, &h, sizeof(h)) || ::fdatasync(fd_) != 0) {
            ::close(fd_);
            fd_ = -1;
            return Status::IoError;
        }
    } else {
        LogFileHeader h{};
        size_t got{};
        if (!pread_all(fd_, &h, sizeof(h), 0, got) || got != sizeof(h) ||
            h.magic != kLogFileMagic || h.version != kLogVersion ||
            h.header_bytes != sizeof(h)) {
            ::close(fd_);
            fd_ = -1;
            return Status::Corruption;
        }
    }
    return Status::Ok;
}
Status FileMetadataLog::append(uint16_t type, const void *data, uint32_t bytes,
                               bool sync) {
    std::lock_guard lk(mu_);
    if (fd_ < 0 || (!data && bytes) || bytes > kMaxPayload)
        return Status::InvalidArg;
    if (poisoned_)
        return Status::Busy;
    const off_t start = ::lseek(fd_, 0, SEEK_END);
    if (start < 0)
        return Status::IoError;
    RecordHeader h{kRecordMagic, kLogVersion, type, bytes,
                   crc32(static_cast<const uint8_t *>(data), bytes)};
    if (!write_all(fd_, &h, sizeof(h)) ||
        (bytes && !write_all(fd_, data, bytes))) {
        // A failed append must not leave a torn record in front of future
        // appends.
        if (::ftruncate(fd_, start) != 0 || ::fdatasync(fd_) != 0)
            poisoned_ = true;
        return Status::IoError;
    }
    if (sync && ::fdatasync(fd_) != 0) {
        poisoned_ = true;
        return Status::IoError;
    }
    return Status::Ok;
}
Status FileMetadataLog::replay(IMetadataLogVisitor &visitor) {
    std::lock_guard lk(mu_);
    if (fd_ < 0)
        return Status::InvalidArg;
    if (poisoned_)
        return Status::Busy; // durability outcome is ambiguous; restart and
                             // replay
    struct stat st {};
    if (::fstat(fd_, &st) != 0)
        return Status::IoError;
    const off_t file_size = st.st_size;
    const off_t header_end = static_cast<off_t>(sizeof(LogFileHeader));
    if (file_size < header_end)
        return Status::Corruption;
    off_t off = 0;
    size_t got{};
    LogFileHeader fh{};
    if (!pread_all(fd_, &fh, sizeof(fh), off, got) || got != sizeof(fh) ||
        fh.magic != kLogFileMagic || fh.version != kLogVersion ||
        fh.header_bytes != sizeof(fh))
        return Status::Corruption;
    off = header_end;
    while (off < file_size) {
        RecordHeader rh{};
        if (!pread_all(fd_, &rh, sizeof(rh), off, got))
            return Status::IoError;
        if (got < sizeof(rh))
            break; // incomplete tail header
        if (rh.magic != kRecordMagic || rh.version != kLogVersion ||
            rh.payload_len > kMaxPayload)
            return Status::Corruption;
        const off_t payload_off = off + static_cast<off_t>(sizeof(rh));
        if (static_cast<uint64_t>(file_size - payload_off) < rh.payload_len)
            break;
        std::vector<uint8_t> payload(rh.payload_len);
        if (rh.payload_len && (!pread_all(fd_, payload.data(), payload.size(),
                                          payload_off, got) ||
                               got != payload.size()))
            return Status::IoError;
        if (crc32(payload.data(), payload.size()) != rh.payload_crc)
            return Status::Corruption;
        Status s = visitor.visit(rh.type, payload.data(), rh.payload_len);
        if (s != Status::Ok)
            return s;
        off = payload_off + static_cast<off_t>(rh.payload_len);
    }
    // Remove a torn tail before any subsequent O_APPEND write can follow it.
    if (off != file_size) {
        if (::ftruncate(fd_, off) != 0 || ::fdatasync(fd_) != 0)
            return Status::IoError;
    }
    return Status::Ok;
}
} // namespace kvse
