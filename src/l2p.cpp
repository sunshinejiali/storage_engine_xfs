#include "kvstore/l2p.hpp"
#include <algorithm>
#include <mutex>
namespace kvse {
Status validate_segments(const SegmentList &s, uint64_t bytes, uint32_t lba) {
    if (s.empty() || !lba)
        return Status::InvalidArg;
    uint64_t cursor = 0;
    for (const auto &x : s) {
        if (x.object_offset != cursor || !x.valid_bytes ||
            !aligned(x.extent.range.start * lba) ||
            !aligned(x.extent.range.count * lba))
            return Status::Corruption;
        uint64_t cap = x.extent.range.count * lba;
        if (x.valid_bytes > cap || x.valid_bytes > bytes - cursor)
            return Status::Corruption;
        cursor += x.valid_bytes;
    }
    return cursor == bytes ? Status::Ok : Status::Corruption;
}
Status L2PManager::commit(const L2PEntry &n, std::optional<MapEpoch> expected,
                          MapEpoch &out) {
    std::unique_lock lk(mu_);
    auto it = entries_.find(n.object);
    if (expected) {
        if (it == entries_.end() || it->second.epoch != *expected)
            return Status::VersionMismatch;
    } else if (it != entries_.end())
        return Status::AlreadyExists;
    MapEpoch next = epoch_ + 1;
    L2PEntry v = n;
    v.epoch = next;
    if (publisher_) {
        auto st = publisher_->publish(v, next);
        if (st != Status::Ok)
            return st;
    }
    entries_[n.object] = std::move(v);
    epoch_ = next;
    out = next;
    return Status::Ok;
}
Status L2PManager::lookup(ObjectId id, L2PEntry &out) const {
    std::shared_lock lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end())
        return Status::NotFound;
    out = it->second;
    return Status::Ok;
}
Status L2PManager::erase(ObjectId id, std::optional<MapEpoch> expected,
                         MapEpoch &out) {
    std::unique_lock lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end())
        return Status::NotFound;
    if (expected && it->second.epoch != *expected)
        return Status::VersionMismatch;
    MapEpoch n = epoch_ + 1;
    if (publisher_) {
        auto st = publisher_->erase(id, n);
        if (st != Status::Ok)
            return st;
    }
    entries_.erase(it);
    epoch_ = n;
    out = n;
    return Status::Ok;
}
MapEpoch L2PManager::epoch() const {
    std::shared_lock lk(mu_);
    return epoch_;
}
} // namespace kvse
