#include "kvstore/l2p.hpp"
#include <algorithm>
#include <limits>
#include <mutex>

namespace kvse {
Status validate_segments(const SegmentList &segments, uint64_t bytes) {
    if (segments.empty() || !bytes || !aligned(bytes))
        return Status::InvalidArg;

    uint64_t cursor = 0;
    for (const auto &s : segments) {
        const auto &p = s.extent.physical;
        if (!s.valid_bytes || s.object_offset != cursor || !p.lba_count ||
            !s.extent.generation || !s.extent.chunk ||
            p.start_lba > std::numeric_limits<uint64_t>::max() - p.lba_count ||
            cursor > bytes || s.valid_bytes > bytes - cursor ||
            !aligned(s.valid_bytes))
            return Status::Corruption;
        cursor += s.valid_bytes;
    }
    return cursor == bytes ? Status::Ok : Status::Corruption;
}

Status validate_l2p_entry(const L2PEntry &e) {
    if (!e.object || !e.stored_bytes ||
        e.dram.has_value() == e.nand.has_value())
        return Status::InvalidArg;

    const auto &segments = e.dram ? *e.dram : *e.nand;
    const TargetMedia expected = e.dram ? TargetMedia::DramData : TargetMedia::Nand;
    Status s = validate_segments(segments, e.stored_bytes);
    if (s != Status::Ok)
        return s;

    const DiskKey owner = segments.front().extent.disk;
    for (const auto &segment : segments) {
        if (segment.extent.disk != owner || segment.extent.media != expected)
            return Status::Corruption;
    }

    for (size_t i = 0; i < segments.size(); ++i) {
        const auto &a = segments[i].extent.physical;
        const uint64_t ae = a.start_lba + a.lba_count;
        for (size_t j = i + 1; j < segments.size(); ++j) {
            const auto &b = segments[j].extent.physical;
            const uint64_t be = b.start_lba + b.lba_count;
            if (a.start_lba < be && b.start_lba < ae)
                return Status::Corruption;
        }
    }
    return Status::Ok;
}

Status L2PManager::install_cpu_at_epoch(const L2PEntry &n,
                                        std::optional<MapEpoch> expected,
                                        MapEpoch target_epoch) {
    if (validate_l2p_entry(n) != Status::Ok || !target_epoch)
        return Status::Corruption;

    std::unique_lock lk(mu_);
    if (epoch_ == std::numeric_limits<MapEpoch>::max() ||
        epoch_ + 1 != target_epoch)
        return Status::VersionMismatch;

    auto it = entries_.find(n.object);
    if (expected) {
        if (it == entries_.end() || it->second.epoch != *expected)
            return Status::VersionMismatch;
    } else if (it != entries_.end()) {
        return Status::AlreadyExists;
    }

    auto entry = entries_.insert_or_assign(n.object, n).first;
    entry->second.epoch = target_epoch;
    epoch_ = target_epoch;
    return Status::Ok;
}

Status L2PManager::install_cpu(const L2PEntry &n,
                                std::optional<MapEpoch> expected,
                                MapEpoch &out) {
    const MapEpoch target = epoch() + 1;
    Status s = install_cpu_at_epoch(n, expected, target);
    if (s == Status::Ok)
        out = target;
    return s;
}

Status L2PManager::publish_gpu(ObjectId id) {
    std::shared_lock lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end())
        return Status::NotFound;
    return publisher_ ? publisher_->publish(it->second, it->second.epoch)
                      : Status::Ok;
}

Status L2PManager::commit(const L2PEntry &n, std::optional<MapEpoch> expected,
                          MapEpoch &out) {
    Status s = install_cpu(n, expected, out);
    if (s != Status::Ok)
        return s;
    return publish_gpu(n.object);
}

Status L2PManager::lookup(ObjectId id, L2PEntry &out) const {
    std::shared_lock lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end())
        return Status::NotFound;
    out = it->second;
    return Status::Ok;
}

bool L2PManager::references_disk(const DiskKey &disk) const {
    std::shared_lock lk(mu_);
    for (const auto &[id, entry] : entries_) {
        (void)id;
        const auto &segments = entry.dram ? *entry.dram : *entry.nand;
        for (const auto &segment : segments)
            if (segment.extent.disk == disk)
                return true;
    }
    return false;
}

Status L2PManager::erase(ObjectId id, std::optional<MapEpoch> expected,
                         MapEpoch &out) {
    std::unique_lock lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end())
        return Status::NotFound;
    if (expected && it->second.epoch != *expected)
        return Status::VersionMismatch;
    if (epoch_ == std::numeric_limits<MapEpoch>::max())
        return Status::OutOfSpace;

    const MapEpoch n = epoch_ + 1;
    if (publisher_) {
        auto s = publisher_->erase(id, n);
        if (s != Status::Ok)
            return s;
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
