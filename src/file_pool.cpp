#include "kvstore/file_pool.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
namespace kvse {
XfsFilePool::XfsFilePool(Config c) : cfg_(std::move(c)) {}
Status XfsFilePool::initialize() {
  try {
    // Ensure that the configured chunk directory exists before acquisition.
    std::filesystem::create_directories(cfg_.directory);
  } catch (...) {
    return Status::IoError;
  }
  if (!cfg_.chunk_bytes || !aligned(cfg_.chunk_bytes))
    return Status::InvalidArg;
  return Status::Ok;
}
Status XfsFilePool::acquire(uint64_t min_bytes, ChunkId &id,
                            std::string &path) {
  std::lock_guard lk(mu_);
  // Chunk allocation and the backing file must use 4K-aligned sizes.
  if (!aligned(min_bytes) || min_bytes == 0)
    return Status::InvalidArg;
  // Reuse a sufficiently large Free chunk before allocating a new file.
  for (auto &[cid, c] : chunks_)
    if (c.state == State::Free && c.bytes >= min_bytes) {
      c.state = State::Reserved;
      id = cid;
      path = c.path;
      return Status::Ok;
    }
  if (chunks_.size() >= cfg_.max_chunks)
    return Status::OutOfSpace;
  // Round the file size up to the pool's configured chunk increment.
  const uint64_t bytes =
      ((min_bytes + cfg_.chunk_bytes - 1) / cfg_.chunk_bytes) *
      cfg_.chunk_bytes;
  id = next_++;
  path = cfg_.directory + "/chunk-" + std::to_string(id) + ".bin";
  int fd = ::open(path.c_str(),
                  O_CREAT | O_EXCL | O_RDWR | O_DIRECT | O_CLOEXEC, 0600);
  if (fd < 0)
    return Status::IoError;
  int rc = ::posix_fallocate(fd, 0, static_cast<off_t>(bytes));
  if (rc) {
    ::close(fd);
    ::unlink(path.c_str());
    return rc == ENOSPC ? Status::OutOfSpace : Status::IoError;
  }
  // XFS reports fallocated-but-never-written blocks as XAL_EXTENT_UNWRITTEN.
  // Materialize the whole chunk before asking XAL for raw LBAs.
  void *zero = nullptr;
  if (::posix_memalign(
          &zero, 4096,
          static_cast<size_t>(std::min<uint64_t>(bytes, 1024 * 1024)))) {
    ::close(fd);
    ::unlink(path.c_str());
    return Status::IoError;
  }
  const size_t batch =
      static_cast<size_t>(std::min<uint64_t>(bytes, 1024 * 1024));
  std::memset(zero, 0, batch);
  uint64_t off = 0;
  bool ok = true;
  while (off < bytes) {
    size_t n = static_cast<size_t>(std::min<uint64_t>(batch, bytes - off));
    ssize_t wr = ::pwrite(fd, zero, n, static_cast<off_t>(off));
    if (wr < 0 && errno == EINTR)
      continue;
    if (wr != static_cast<ssize_t>(n)) {
      ok = false;
      break;
    }
    off += n;
  }
  std::free(zero);
  if (!ok || ::fdatasync(fd)) {
    ::close(fd);
    ::unlink(path.c_str());
    return Status::IoError;
  }
  ::close(fd);
  chunks_.emplace(id, Chunk{path, bytes, State::Reserved});
  return Status::Ok;
}
Status XfsFilePool::release(ChunkId id) {
  std::lock_guard lk(mu_);
  auto it = chunks_.find(id);
  if (it == chunks_.end())
    return Status::NotFound;
  if (it->second.state == State::Committed)
    return Status::Busy;
  it->second.state = State::Free;
  return Status::Ok;
}
Status XfsFilePool::mark_committed(ChunkId id) {
  std::lock_guard lk(mu_);
  auto it = chunks_.find(id);
  if (it == chunks_.end() || it->second.state != State::Reserved)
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
