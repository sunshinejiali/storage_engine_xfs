#include "kvstore/dram_pool.hpp"

namespace kvse {
Status DramPool::acquire(uint64_t bytes, ChunkId &id, std::string &path) {
    path.clear();
    id = 0;
    if (!bytes || !aligned(bytes))
        return Status::InvalidArg;
    const auto blocks = bytes / kIoAlign;
    std::lock_guard lock(mu_);
    uint64_t next = 0;
    for (const auto &[key, allocation] : used_) {
        if (blocks <= key - 1 - next)
            break;
        next = key - 1 + allocation.blocks;
    }
    if (blocks > layout_.dram.capacity_4k - next)
        return Status::OutOfSpace;
    id = next + 1;
    used_.emplace(id, Allocation{blocks, State::Reserved});
    return Status::Ok;
}

Status DramPool::resolve_reserved(ChunkId id, const std::string &, uint64_t bytes,
                                  IExtentResolver &, std::vector<PhysicalExtent> &out) {
    out.clear();
    std::lock_guard lock(mu_);
    auto it = used_.find(id);
    if (it == used_.end() || it->second.state != State::Reserved ||
        bytes != it->second.blocks * kIoAlign)
        return Status::InvalidArg;
    NamespaceRange range{};
    auto status = layout_.dram_range(id - 1, it->second.blocks, range);
    if (status == Status::Ok)
        out.push_back({0, bytes, range.start_lba, range.lba_count, 0});
    return status;
}

Status DramPool::release(ChunkId id) {
    std::lock_guard lock(mu_);
    auto it = used_.find(id);
    if (it == used_.end() || it->second.state != State::Reserved)
        return Status::VersionMismatch;
    used_.erase(it);
    return Status::Ok;
}

Status DramPool::mark_committed(ChunkId id) {
    std::lock_guard lock(mu_);
    auto it = used_.find(id);
    if (it == used_.end() || it->second.state == State::Retired)
        return Status::VersionMismatch;
    it->second.state = State::Committed;
    return Status::Ok;
}

Status DramPool::mark_retired(ChunkId id) {
    std::lock_guard lock(mu_);
    auto it = used_.find(id);
    if (it == used_.end() || it->second.state != State::Committed)
        return Status::VersionMismatch;
    // Keep retired blocks unavailable until GPU read drain is confirmed.
    it->second.state = State::Retired;
    return Status::Ok;
}
} // namespace kvse
