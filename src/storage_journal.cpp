#include "kvstore/storage_engine.hpp"
#include <bit>
#include <cstring>

namespace kvse {
namespace {
constexpr uint16_t kLogBegin = 1, kLogAbort = 2, kLogCommit = 4;
static_assert(std::endian::native == std::endian::little,
              "Storage metadata v1 requires little-endian host encoding");
#pragma pack(push, 1)
struct CommitHeader {
    uint32_t magic;
    uint16_t version;
    uint8_t media;
    uint8_t reserved;
    ObjectId object;
    MapEpoch epoch;
    uint64_t bytes;
    uint32_t segment_count;
};
struct CommitSegment {
    uint64_t object_offset;
    uint32_t node, dev, ns;
    // Commit v1 already persists the canonical Namespace absolute address.
    uint64_t namespace_lba, namespace_lba_count, generation, chunk, valid_bytes;
};
#pragma pack(pop)
// Keep the original BEGIN/ABORT record layout (including native padding)
// stable.
struct BeginLog {
    ObjectId object;
    AssemblyId assembly;
    uint64_t bytes;
    uint8_t media;
    uint8_t state;
};
constexpr uint32_t kCommitMagic = 0x4b56434du;
constexpr uint16_t kCommitVersion = 1;
constexpr auto kMaxSegments = (UINT32_MAX - sizeof(CommitHeader)) / sizeof(CommitSegment);
static_assert(sizeof(CommitHeader) == 36 && sizeof(CommitSegment) == 60);
} // namespace

Status StorageEngine::append_intent(const Reservation &r, bool abort) {
    const auto &req = r.req;
    BeginLog rec{req.object_id, r.id, req.object_size_bytes,
                 static_cast<uint8_t>(req.target_media), static_cast<uint8_t>(abort ? 2 : 0)};
    return log_.append(abort ? kLogAbort : kLogBegin, &rec, sizeof(rec), true);
}

Status StorageEngine::append_commit(const Reservation &r, MapEpoch target_epoch) {
    if (!target_epoch || r.segments.size() > kMaxSegments)
        return Status::OutOfSpace;
    std::vector<uint8_t> payload(sizeof(CommitHeader) +
                                 r.segments.size() * sizeof(CommitSegment));
    CommitHeader h{kCommitMagic,
                   kCommitVersion,
                   static_cast<uint8_t>(r.req.target_media),
                   0,
                   r.req.object_id,
                   target_epoch,
                   r.req.object_size_bytes,
                   static_cast<uint32_t>(r.segments.size())};
    std::memcpy(payload.data(), &h, sizeof(h));
    auto *dst = reinterpret_cast<CommitSegment *>(payload.data() + sizeof(h));
    for (size_t i = 0; i < r.segments.size(); ++i) {
        const auto &x = r.segments[i];
        dst[i] = {
            x.object_offset,
            x.extent.disk.node,
            x.extent.disk.dev,
            x.extent.disk.ns,
            x.extent.physical.start_lba,
            x.extent.physical.lba_count,
            x.extent.generation,
            x.extent.chunk,
            x.valid_bytes
        };
    }
    return log_.append(kLogCommit, payload.data(),
                       static_cast<uint32_t>(payload.size()), true);
}

Status StorageEngine::recover() {
    std::lock_guard engine_lock(mu_);
    if (l2p_.epoch() != 0)
        return Status::Busy;
    class Visitor final : public IMetadataLogVisitor {
    public:
        explicit Visitor(StorageEngine &e) : engine(e) {}
        Status visit(uint16_t type, const void *data, uint32_t len) override {
            if (type == kLogBegin || type == kLogAbort) {
                if (len != sizeof(BeginLog))
                    return Status::Corruption;
                BeginLog record{};
                std::memcpy(&record, data, sizeof(record));
                const bool valid_media =
                    record.media ==
                        static_cast<uint8_t>(TargetMedia::DramData) ||
                    record.media == static_cast<uint8_t>(TargetMedia::Nand);
                if (!record.object || !record.assembly || !record.bytes ||
                    !valid_media || (type == kLogBegin && record.state != 0) ||
                    (type == kLogAbort && record.state != 2))
                    return Status::Corruption;
                return Status::Ok;
            }
            if (type != kLogCommit || len < sizeof(CommitHeader))
                return Status::Corruption;
            CommitHeader h{};
            std::memcpy(&h, data, sizeof(h));
            if (h.magic != kCommitMagic || h.version != kCommitVersion ||
                h.reserved || !h.object ||
                (h.media != static_cast<uint8_t>(TargetMedia::DramData) &&
                 h.media != static_cast<uint8_t>(TargetMedia::Nand)) ||
                h.segment_count > kMaxSegments ||
                len != sizeof(CommitHeader) +
                           h.segment_count * sizeof(CommitSegment))
                return Status::Corruption;
            L2PEntry e;
            e.object = h.object;
            e.stored_bytes = h.bytes;
            const bool dram = h.media == static_cast<uint8_t>(TargetMedia::DramData);
            auto &segs = (dram ? e.dram : e.nand).emplace();
            segs.reserve(h.segment_count);
            const auto *src = reinterpret_cast<const CommitSegment *>(
                static_cast<const uint8_t *>(data) + sizeof(h));
            for (uint32_t i = 0; i < h.segment_count; ++i) {
                const auto &x = src[i];
                ExtentRef extent{{x.node, x.dev, x.ns}, static_cast<TargetMedia>(h.media),
                                 {x.namespace_lba, x.namespace_lba_count}, x.generation, x.chunk};
                segs.push_back({x.object_offset, extent, x.valid_bytes});
            }
            if (validate_l2p_entry(e) != Status::Ok)
                return Status::Corruption;
            auto di = engine.disks_.find(segs.front().extent.disk);
            if (di == engine.disks_.end())
                return Status::Offline;
            auto &disk = di->second;
            auto *pool = disk.pool_for(static_cast<TargetMedia>(h.media));
            if (!pool)
                return Status::Offline;
            const auto &dc = disk.config;
            const auto &region = dram ? dc.dram : dc.nand;
            for (const auto &x : segs) {
                CmdRegionRange derived{};
                if (x.extent.physical.start_lba >= dc.namespace_lbas ||
                    x.extent.physical.lba_count > dc.namespace_lbas - x.extent.physical.start_lba ||
                    !derive_cmd_region_range(x.extent.physical, region,
                                              dc.namespace_lba_bytes, derived) ||
                    derived.count_4k * kIoAlign != x.valid_bytes) {
                    return Status::Corruption;
                }
                Status rs = pool->recover_committed(x.extent.chunk);
                if (rs != Status::Ok)
                    return rs;
            }
            L2PEntry old;
            bool had = engine.l2p_.lookup(e.object, old) == Status::Ok;
            Status s = engine.l2p_.install_cpu_at_epoch(
                e, had ? std::optional<MapEpoch>(old.epoch) : std::nullopt,
                h.epoch);
            if (s != Status::Ok)
                return s;
            engine.pending_gpu_publish_[e.object] = h.epoch;
            return Status::Ok;
        }
        StorageEngine &engine;
    } visitor(*this);
    auto *file_log = dynamic_cast<FileMetadataLog *>(&log_);
    return file_log ? file_log->replay(visitor) : Status::InvalidArg;
}
} // namespace kvse
