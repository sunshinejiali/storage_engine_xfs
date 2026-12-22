#include "kvstore/metadata_log.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace kvse {
namespace {

// 全局日志文件头，放在文件最开始
struct LogFileHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
};

// 单条记录头
struct RecordHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t payload_len;
    uint32_t payload_crc;
};

constexpr uint32_t kLogFileMagic  = 0x4b565345u;
constexpr uint32_t kRecordMagic   = 0x4b565342u;
constexpr uint16_t kLogVersion    = 1;

uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = ~0u;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b) {
            c = (c >> 1) ^ (0xedb88320u & -(c & 1u));
        }
    }
    return ~c;
}

static bool read_all(int fd, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t remain = len;
    while (remain > 0) {
        ssize_t r = ::read(fd, p, remain);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (r == 0)
            return false; // EOF / 不完整
        p += static_cast<size_t>(r);
        remain -= static_cast<size_t>(r);
    }
    return true;
}

} // namespace

FileMetadataLog::FileMetadataLog(std::string p) : path_(std::move(p)) {}

FileMetadataLog::~FileMetadataLog() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

Status FileMetadataLog::open() {
    // 打开读写，方便 replay 读，append 追加
    fd_ = ::open(path_.c_str(), O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC, 0600);
    if (fd_ < 0) {
        return Status::IoError;
    }

    // 检查文件是否为空：空则写入全局文件头
    off_t sz = ::lseek(fd_, 0, SEEK_END);
    if (sz < 0) {
        ::close(fd_);
        fd_ = -1;
        return Status::IoError;
    }
    if (sz == 0) {
        LogFileHeader fh{kLogFileMagic, kLogVersion, 0};
        if (!read_all(fd_, &fh, sizeof(fh))) {
            return Status::IoError;
        }
        if (::pwrite(fd_, &fh, sizeof(fh), 0) != static_cast<ssize_t>(sizeof(fh))) {
            ::close(fd_);
            fd_ = -1;
            return Status::IoError;
        }
        if (::fdatasync(fd_) != 0) {
            ::close(fd_);
            fd_ = -1;
            return Status::IoError;
        }
    }
    return Status::Ok;
}

Status FileMetadataLog::append(uint16_t type, const void* data, uint32_t bytes, bool sync) {
    if (fd_ < 0 || (!data && bytes != 0)) {
        return Status::InvalidArg;
    }
    std::lock_guard lk(mu_);

    RecordHeader h{};
    h.magic = kRecordMagic;
    h.version = kLogVersion;
    h.type = type;
    h.payload_len = bytes;
    h.payload_crc = crc32(static_cast<const uint8_t*>(data), bytes);

    auto write_all = [&](const void* p, size_t n) {
        auto* b = static_cast<const uint8_t*>(p);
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

    if (!write_all(&h, sizeof(h)) || !write_all(data, bytes)) {
        return Status::IoError;
    }
    if (sync && ::fdatasync(fd_) != 0) {
        return Status::IoError;
    }
    return Status::Ok;
}

Status FileMetadataLog::replay(IMetadataLogVisitor& visitor) {
    if (fd_ < 0) {
        return Status::InvalidArg;
    }
    // 重放从文件起始位置开始
    if (::lseek(fd_, 0, SEEK_SET) < 0) {
        return Status::IoError;
    }

    LogFileHeader fh{};
    if (!read_all(fd_, &fh, sizeof(fh))) {
        return Status::Corruption;
    }
    if (fh.magic != kLogFileMagic || fh.version != kLogVersion) {
        return Status::Corruption;
    }

    // 逐条扫描记录
    while (true) {
        RecordHeader rh{};
        if (!read_all(fd_, &rh, sizeof(rh))) {
            // 读到不完整 header：尾部半写，停止重放，属于正常边界
            break;
        }
        if (rh.magic != kRecordMagic || rh.version != kLogVersion) {
            return Status::Corruption;
        }

        std::vector<uint8_t> payload(rh.payload_len);
        if (rh.payload_len > 0 && !read_all(fd_, payload.data(), payload.size())) {
            // 头合法、payload 读不全：尾部半写，停止
            break;
        }

        uint32_t computed_crc = crc32(payload.data(), payload.size());
        if (computed_crc != rh.payload_crc) {
            return Status::Corruption;
        }

        Status st = visitor.visit(rh.type, payload.data(), payload.size());
        if (st != Status::Ok) {
            return st;
        }
    }
    return Status::Ok;
}

} // namespace kvse
