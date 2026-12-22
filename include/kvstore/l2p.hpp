#pragma once
#include "interfaces.hpp"
#include <shared_mutex>
#include <unordered_map>
namespace kvse {
class L2PManager {
public:
    explicit L2PManager(IL2pPublisher *publisher = nullptr)
        : publisher_(publisher) {}
    // CPU map installation and GPU publication are deliberately separate.
    Status install_cpu(const L2PEntry &next, std::optional<MapEpoch> expected,
                       MapEpoch &out);
    Status install_cpu_at_epoch(const L2PEntry &next,
                                std::optional<MapEpoch> expected,
                                MapEpoch target_epoch);
    Status publish_gpu(ObjectId id);
    Status commit(const L2PEntry &next, std::optional<MapEpoch> expected,
                  MapEpoch &out);
    Status lookup(ObjectId id, L2PEntry &out) const;
    bool references_disk(const DiskKey &disk) const;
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
Status validate_l2p_entry(const L2PEntry &, uint32_t lba_bytes = 4096);
} // namespace kvse
