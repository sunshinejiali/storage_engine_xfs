#include "kvstore/file_pool.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

namespace kvse {
XfsFilePool::XfsFilePool(Config c) : cfg_(std::move(c)) {}
XfsFilePool::XfsFilePool(Config c, const NamespaceLayout &layout,
                         std::shared_ptr<IExtentResolver> resolver)
    : cfg_(std::move(c)), layout_(layout), resolver_(std::move(resolver)) {}

Status XfsFilePool::initialize() {
    if (layout_ && (!resolver_ || !layout_->valid_nand_region()))
        return Status::InvalidArg;
    if (cfg_.directory.empty() || !cfg_.chunk_bytes ||
        !aligned(cfg_.chunk_bytes) || !cfg_.max_chunks)
        return Status::InvalidArg;
    std::lock_guard lk(mu_);
    if (initialized_)
        return Status::Busy;
    try {
        std::filesystem::create_directories(cfg_.directory);
        chunks_.clear();
        next_ = 1;
        for (const auto &entry :
             std::filesystem::directory_iterator(cfg_.directory)) {
            if (!entry.is_regular_file())
                continue;
            const auto name = entry.path().filename().string();
            constexpr const char *prefix = "chunk-";
            constexpr const char *suffix = ".bin";
            if (name.rfind(prefix, 0) != 0 ||
                name.size() <= std::strlen(prefix) + std::strlen(suffix) ||
                name.substr(name.size() - std::strlen(suffix)) != suffix)
                continue;
            const auto digits = name.substr(std::strlen(prefix),
                                            name.size() - std::strlen(prefix) -
                                                std::strlen(suffix));
            ChunkId id{};
            try {
                size_t used{};
                id = std::stoull(digits, &used);
                if (used != digits.size() || id == 0)
                    continue;
            } catch (...) {
                continue;
            }
            const uint64_t bytes = entry.file_size();
            // Existing chunks are never assumed free: only durable log replay
            // may promote a recognized committed chunk. All others remain
            // quarantined.
            chunks_.emplace(
                id, Chunk{entry.path().string(), bytes, State::Quarantined});
            if (id >= next_) {
                if (id == std::numeric_limits<ChunkId>::max())
                    return Status::OutOfSpace;
                next_ = id + 1;
            }
        }
    } catch (...) {
        return Status::IoError;
    }
    initialized_ = true;
    return Status::Ok;
}
Status XfsFilePool::recover_committed(ChunkId id) {
    std::lock_guard lk(mu_);
    if (!initialized_)
        return Status::InvalidArg;
    auto it = chunks_.find(id);
    if (it == chunks_.end())
        return Status::NotFound;
    if (it->second.state == State::Committed)
        return Status::Ok;
    if (it->second.state != State::Quarantined)
        return Status::VersionMismatch;
    if (!it->second.bytes || !aligned(it->second.bytes))
        return Status::Corruption;
    it->second.state = State::Committed;
    return Status::Ok;
}
Status XfsFilePool::acquire(uint64_t min_bytes, ChunkId &id,
                            std::string &path) {
    std::lock_guard lk(mu_);
    if (!initialized_ || !aligned(min_bytes) || min_bytes == 0)
        return Status::InvalidArg;
    if (!layout_)
        return acquire_locked(min_bytes, id, path);

    // XFS owns the whole partition. Keep unsuitable files allocated so XFS
    // cannot hand the same prefix straight back. Never shift a physical LBA.
    const auto &p = layout_->nand_partition;
    const auto scale = kIoAlign / p.lba_bytes;
    const auto base = layout_->nand.base_lba;
    constexpr unsigned max_candidates = 8;
    for (unsigned i = 0; i < max_candidates; ++i) {
        ChunkId candidate{};
        std::string file;
        auto rc = acquire_locked(min_bytes, candidate, file);
        if (rc != Status::Ok)
            return rc;
        auto &chunk = chunks_.at(candidate);
        uint64_t lowest = UINT64_MAX;
        rc = resolver_->with_file(file, chunk.bytes, false, [&](const auto &extents) {
            uint64_t covered = 0;
            for (const auto &e : extents) {
                if (e.file_offset != covered || !e.length_bytes || !aligned(e.length_bytes) ||
                    e.length_bytes > chunk.bytes - covered || e.namespace_lba % scale ||
                    e.namespace_lba_count != e.length_bytes / p.lba_bytes ||
                    e.namespace_lba < p.start_lba || e.namespace_lba >= p.start_lba + p.lba_count ||
                    e.namespace_lba_count > p.start_lba + p.lba_count - e.namespace_lba)
                    return Status::Corruption;
                lowest = std::min(lowest, e.namespace_lba);
                covered += e.length_bytes;
            }
            return covered == chunk.bytes ? Status::Ok : Status::Corruption;
        });
        if (rc != Status::Ok) {
            // No raw I/O was issued. Propagate real resolver failures immediately.
            chunk.state = State::Free;
            std::fprintf(stderr, "[POOL] map %s status=%d\n", file.c_str(), int(rc));
            return rc;
        }
        if (lowest < base) {
            chunk.state = State::Quarantined;
            std::fprintf(stderr, "[POOL] skip %s min_lba=%llu NAND_base_lba=%llu (reserved)\n",
                         file.c_str(), (unsigned long long)lowest, (unsigned long long)base);
            continue;
        }
        id = candidate;
        path = std::move(file);
        return Status::Ok;
    }
    return Status::OutOfSpace;
}

Status XfsFilePool::acquire_locked(uint64_t min_bytes, ChunkId &id, std::string &path) {
    for (auto &[cid, c] : chunks_)
        if (c.state == State::Free && c.bytes >= min_bytes) {
            c.state = State::Reserved;
            id = cid;
            path = c.path;
            return Status::Ok;
        }
    if (chunks_.size() >= cfg_.max_chunks || next_ == 0)
        return Status::OutOfSpace;
    const uint64_t units =
        min_bytes / cfg_.chunk_bytes + (min_bytes % cfg_.chunk_bytes != 0);
    if (units > std::numeric_limits<uint64_t>::max() / cfg_.chunk_bytes)
        return Status::OutOfSpace;
    const uint64_t bytes = units * cfg_.chunk_bytes;
    if (bytes > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
        bytes > std::numeric_limits<size_t>::max())
        return Status::OutOfSpace;
    const ChunkId candidate = next_;
    path = cfg_.directory + "/chunk-" + std::to_string(candidate) + ".bin";
    int fd = ::open(path.c_str(),
                    O_CREAT | O_EXCL | O_RDWR | O_DIRECT | O_CLOEXEC, 0600);
    if (fd < 0)
        return errno == EEXIST
                   ? Status::Corruption
                   : (errno == ENOSPC ? Status::OutOfSpace : Status::IoError);
    int rc = ::posix_fallocate(fd, 0, static_cast<off_t>(bytes));
    if (rc != 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return rc == ENOSPC ? Status::OutOfSpace : Status::IoError;
    }
    void *zero = nullptr;
    const size_t batch =
        static_cast<size_t>(std::min<uint64_t>(bytes, 1024 * 1024));
    if (::posix_memalign(&zero, 4096, batch) != 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return Status::IoError;
    }
    std::memset(zero, 0, batch);
    uint64_t off = 0;
    bool ok = true;
    while (off < bytes) {
        const size_t n =
            static_cast<size_t>(std::min<uint64_t>(batch, bytes - off));
        ssize_t wr;
        do {
            wr = ::pwrite(fd, zero, n, static_cast<off_t>(off));
        } while (wr < 0 && errno == EINTR);
        if (wr != static_cast<ssize_t>(n)) {
            ok = false;
            break;
        }
        off += n;
    }
    std::free(zero);
    if (!ok || ::fdatasync(fd) != 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return Status::IoError;
    }
    if (::close(fd) != 0) {
        ::unlink(path.c_str());
        return Status::IoError;
    }
    chunks_.emplace(candidate, Chunk{path, bytes, State::Reserved});
    if (candidate == std::numeric_limits<ChunkId>::max())
        next_ = 0;
    else
        next_ = candidate + 1;
    id = candidate;
    return Status::Ok;
}
Status XfsFilePool::describe(ChunkId id, bool write, std::string &path, uint64_t &bytes) {
    std::lock_guard lk(mu_);
    auto it = chunks_.find(id);
    if (it == chunks_.end())
        return Status::NotFound;
    if (it->second.state != (write ? State::Reserved : State::Committed))
        return Status::VersionMismatch;
    path = it->second.path;
    bytes = it->second.bytes;
    return Status::Ok;
}
Status XfsFilePool::release(ChunkId id) {
    std::lock_guard lk(mu_);
    auto it = chunks_.find(id);
    if (it == chunks_.end())
        return Status::NotFound;
    if (it->second.state == State::Free)
        return Status::Ok;
    if (it->second.state != State::Reserved)
        return Status::VersionMismatch;
    it->second.state = State::Free;
    return Status::Ok;
}
Status XfsFilePool::mark_committed(ChunkId id) {
    std::lock_guard lk(mu_);
    auto it = chunks_.find(id);
    if (it == chunks_.end())
        return Status::NotFound;
    if (it->second.state == State::Committed)
        return Status::Ok;
    if (it->second.state != State::Reserved)
        return Status::VersionMismatch;
    it->second.state = State::Committed;
    return Status::Ok;
}
Status XfsFilePool::mark_retired(ChunkId id) {
    std::lock_guard lk(mu_);
    auto it = chunks_.find(id);
    if (it == chunks_.end())
        return Status::NotFound;
    if (it->second.state != State::Committed)
        return Status::VersionMismatch;
    it->second.state = State::Retired;
    return Status::Ok;
}
} // namespace kvse
