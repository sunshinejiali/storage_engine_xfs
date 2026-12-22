#pragma once
#include "interfaces.hpp"
#include <shared_mutex>
#include <unordered_map>
namespace kvse {
class L2PManager {
public:
    explicit L2PManager(IL2pPublisher *publisher = nullptr)
        : publisher_(publisher) {}
    Status commit(const L2PEntry &next, std::optional<MapEpoch> expected,
                  MapEpoch &out);
    Status lookup(ObjectId id, L2PEntry &out) const;
    Status erase(ObjectId id, std::optional<MapEpoch> expected, MapEpoch &out);
    MapEpoch epoch() const;

private:
    mutable std::shared_mutex mu_;
    std::unordered_map<ObjectId, L2PEntry> entries_;
    MapEpoch epoch_{0};
    IL2pPublisher *publisher_{};
};
Status validate_segments(const SegmentList &, uint64_t object_bytes,
                         uint32_t lba_bytes);
} // namespace kvse
