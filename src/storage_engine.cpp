#include "kvstore/storage_engine.hpp"
#include "kvstore/namespace_layout.hpp"
#include "firmware_mover.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#ifdef KVSE_WITH_XAL
#include "kvstore/xnvme_device.hpp"
#include <filesystem>
#include <sys/stat.h>
#endif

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
} // namespace

#ifdef KVSE_WITH_XAL
Status StorageEngine::register_namespace(const XalContext &context, NodeId node, DevId dev,
                                         const std::string &dir) {
    if (!context.device() || !context.dram_pool() || !std::filesystem::path(dir).is_absolute())
        return Status::InvalidArg;
    struct stat mount{}, pool{};
    if (::stat(context.mountpoint().c_str(), &mount) || ::stat(dir.c_str(), &pool) ||
        !S_ISDIR(pool.st_mode) || pool.st_dev != mount.st_dev)
        return Status::InvalidArg;
    DiskRuntime runtime{};
    context.layout().apply(runtime.config);
    runtime.config.key = {node, dev, xnvme_dev_get_nsid(context.device())};
    runtime.config.device_uri = context.uri();
    runtime.config.mountpoint = context.mountpoint();
    runtime.config.pool_dir = dir;
    runtime.dram_pool = context.dram_pool();
    auto nand = std::make_shared<XfsFilePool>(XfsFilePool::Config{dir});
    auto status = nand->initialize();
    if (status != Status::Ok)
        return status;
    runtime.nand_pool = std::move(nand);
    runtime.xal = std::make_shared<XalExtentResolver>(context);
    const auto &layout = context.layout();
    auto device = [&](const RegionConfig &region) {
        return std::make_shared<XnvmeDeviceIo>(context.device(), region.base_lba,
            region.capacity_4k * (kIoAlign / layout.dram_partition.lba_bytes));
    };
    runtime.mover = std::make_shared<FirmwareMover>(runtime.config.key, layout,
        device(layout.cmd), device(layout.dram), device(layout.nand));
    return register_disk(std::move(runtime));
}
#endif

Status StorageEngine::register_disk(DiskRuntime r) {
    const auto &c = r.config;
    if (!c.online || !c.namespace_lbas || !c.namespace_lba_bytes || !r.xal ||
        kIoAlign % c.namespace_lba_bytes != 0)
        return Status::InvalidArg;
    const uint64_t lbas_per_4k = kIoAlign / c.namespace_lba_bytes;
    auto valid_region = [&](const RegionConfig &region) {
        if (!region.capacity_4k || region.base_lba % lbas_per_4k)
            return false;
        if (region.capacity_4k > UINT64_MAX / lbas_per_4k)
            return false;
        const uint64_t count = region.capacity_4k * lbas_per_4k;
        return region.base_lba <= c.namespace_lbas &&
               count <= c.namespace_lbas - region.base_lba;
    };
    if (!valid_region(c.dram) || !valid_region(c.nand))
        return Status::InvalidArg;
    const uint64_t dram_count = c.dram.capacity_4k * lbas_per_4k;
    const uint64_t nand_count = c.nand.capacity_4k * lbas_per_4k;
    const uint64_t dram_end = c.dram.base_lba + dram_count;
    const uint64_t nand_end = c.nand.base_lba + nand_count;
    if (c.dram.base_lba < nand_end && c.nand.base_lba < dram_end)
        return Status::InvalidArg;
    std::lock_guard lk(mu_);
    if (disks_.contains(r.config.key))
        return Status::AlreadyExists;
    disks_.emplace(r.config.key, std::move(r));
    return Status::Ok;
}
Status StorageEngine::remove_disk(const DiskKey &d) {
    std::lock_guard lk(mu_);
    auto it = disks_.find(d);
    if (it == disks_.end())
        return Status::NotFound;
    for (const auto &[id, r] : reservations_) {
        (void)id;
        if (r.disk == d && !r.completed)
            return Status::Busy;
    }
    if (l2p_.references_disk(d))
        return Status::Busy;
    it->second.config.online = false;
    disks_.erase(it);
    return Status::Ok;
}
Status StorageEngine::build_segments(DiskRuntime &d, TargetMedia media,
                                     uint64_t bytes, SegmentList &segs,
                                     std::vector<ChunkId> &chunks,
                                     std::vector<StarExtentV2> &gpu) {
    auto pool = media == TargetMedia::DramData ? d.dram_pool : d.nand_pool;
    auto xal = d.xal;
    const RegionConfig &region =
        media == TargetMedia::DramData ? d.config.dram : d.config.nand;
    const uint32_t lba_bytes = d.config.namespace_lba_bytes;
    if (!pool || !xal || !bytes || !aligned(bytes) || !lba_bytes ||
        kIoAlign % lba_bytes != 0) {
        return Status::InvalidArg;
    }
    auto fail_and_rollback = [&](Status cause) {
        const Status cleanup = release_chunks(d, media, chunks);
        chunks.clear();
        segs.clear();
        gpu.clear();
        return cleanup == Status::Ok ? cause : Status::IoError;
    };

    uint64_t remain = bytes, object_off = 0;
    while (remain > 0) {
        const uint64_t request = std::min<uint64_t>(remain, 4ULL * 1024 * 1024);
        ChunkId cid{};
        std::string path;
        Status st = pool->acquire(request, cid, path);
        if (st != Status::Ok)
            return fail_and_rollback(st);

        if (cid > std::numeric_limits<uint32_t>::max()) {
            const Status current_release = pool->release(cid);
            const Status rollback = fail_and_rollback(Status::OutOfSpace);
            return current_release == Status::Ok ? rollback : Status::IoError;
        }
        chunks.push_back(cid);

        std::vector<PhysicalExtent> phys;
        st = pool->resolve_reserved(cid, path, request, *xal, phys);
        if (st != Status::Ok)
            return fail_and_rollback(st);

        uint64_t file_cursor = 0;
        for (const auto &p : phys) {
            // 校验：LBA 计数不能为 0、溢出
            if (!p.namespace_lba_count ||
                p.namespace_lba_count > std::numeric_limits<uint64_t>::max() / lba_bytes ||
                p.length_bytes != p.namespace_lba_count * lba_bytes ||
                p.length_bytes % kIoAlign) {
                return fail_and_rollback(Status::Corruption);
            }
            const uint64_t capacity = p.length_bytes;
            NamespaceRange absolute{p.namespace_lba, p.namespace_lba_count};
            CmdRegionRange cmd_range{};
            if (p.file_offset != file_cursor || file_cursor > request ||
                capacity > request - file_cursor ||
                p.namespace_lba >= d.config.namespace_lbas ||
                p.namespace_lba_count > d.config.namespace_lbas - p.namespace_lba ||
                !derive_cmd_region_range(absolute, region, lba_bytes, cmd_range) ||
                cmd_range.count_4k * kIoAlign != capacity) {
                return fail_and_rollback(Status::Corruption);
            }

            if (next_gen_ == 0 ||
                next_gen_ == std::numeric_limits<AllocGen>::max()) {
                return fail_and_rollback(Status::OutOfSpace);
            }

            // L2P 只保存 Namespace 绝对地址；CMD 地址由 RegionConfig 派生。
            ExtentRef e{
                d.config.key,
                media,
                absolute,
                next_gen_++,
                cid
            };

            segs.push_back({object_off + file_cursor, e, capacity});
            gpu.push_back({
                e.disk,
                object_off + file_cursor,
                e.physical.start_lba,
                e.physical.lba_count,
                static_cast<uint32_t>(cid & 0xffffffffu)
            });

            file_cursor += capacity;
        }

        if (file_cursor != request)
            return fail_and_rollback(Status::Corruption);

        object_off += request;
        remain -= request;
    }

    Status validation = validate_segments(segs, bytes);
    if (validation != Status::Ok)
        return fail_and_rollback(validation);
    return Status::Ok;
}

Status StorageEngine::release_chunks(DiskRuntime &d, TargetMedia m,
                                     const std::vector<ChunkId> &ids) {
    auto p = m == TargetMedia::DramData ? d.dram_pool : d.nand_pool;
    if (!p)
        return Status::InvalidArg;
    Status result = Status::Ok;
    for (auto id : ids) {
        Status s = p->release(id);
        if (s != Status::Ok)
            result = s;
    }
    return result;
}
BeginAssemblyResp StorageEngine::begin_assembly(const BeginAssemblyReq &req) {
    std::lock_guard lk(mu_);
    return begin_locked(req, nullptr);
}
BeginAssemblyResp StorageEngine::begin_locked(const BeginAssemblyReq &req, const DiskKey *only) {
    BeginAssemblyResp resp;
    if (!req.object_id || !req.object_size_bytes ||
        !aligned(req.object_size_bytes) ||
        (req.target_media != TargetMedia::DramData &&
         req.target_media != TargetMedia::Nand)) {
        resp.status = Status::InvalidArg;
        return resp;
    }
    if (req.request_id) {
        auto di = begin_dedup_.find(req.request_id);
        if (di != begin_dedup_.end()) {
            auto ri = reservations_.find(di->second);
            if (ri == reservations_.end()) {
                resp.status = Status::Corruption;
                return resp;
            }
            if (ri->second.completed || ri->second.commit_durable) {
                resp.status = Status::AlreadyExists;
                return resp;
            }
            const auto &old = ri->second.req;
            if (old.object_id != req.object_id ||
                old.object_size_bytes != req.object_size_bytes ||
                old.target_media != req.target_media) {
                resp.status = Status::InvalidArg;
                return resp;
            }
            resp.status = Status::Ok;
            resp.assembly_id = ri->second.id;
            for (const auto &s : ri->second.segments)
                resp.extents.push_back({
                    s.extent.disk,
                    s.object_offset,
                    s.extent.physical.start_lba,
                    s.extent.physical.lba_count,
                    static_cast<uint32_t>(s.extent.chunk & 0xffffffffu)
                });
            return resp;
        }
    }
    for (const auto &[assembly_id, reservation] : reservations_) {
        (void)assembly_id;
        if (reservation.req.object_id == req.object_id &&
            !reservation.completed) {
            resp.status = Status::Busy;
            return resp;
        }
    }
    bool online_disk_seen = false;
    bool eligible_pool_seen = false;
    Status last_allocation_error = Status::OutOfSpace;
    for (auto &[key, d] : disks_) {
        if (!d.config.online || (only && key != *only) ||
            (d.mover && d.mover->uncertain()))
            continue;
        online_disk_seen = true;
        auto pool = req.target_media == TargetMedia::DramData ? d.dram_pool
                                                              : d.nand_pool;
        if (!pool)
            continue;
        eligible_pool_seen = true;
        if (next_assembly_ == 0 ||
            next_assembly_ == std::numeric_limits<AssemblyId>::max()) {
            resp.status = Status::OutOfSpace;
            return resp;
        }
        Reservation r;
        r.id = next_assembly_++;
        r.req = req;
        r.disk = key;
        r.media = req.target_media;
        Status st = build_segments(d, req.target_media, req.object_size_bytes,
                                   r.segments, r.chunks, resp.extents);
        if (st != Status::Ok) {
            resp.extents.clear();
            last_allocation_error = st;
            // 一个 Object 不跨盘；仅在本盘容量不足/离线时整体换下一盘。
            if (st == Status::OutOfSpace || st == Status::Offline)
                continue;
            resp.status = st;
            return resp;
        }
        BeginLog rec{req.object_id, r.id, req.object_size_bytes,
                     static_cast<uint8_t>(req.target_media), 0};
        st = log_.append(kLogBegin, &rec, sizeof(rec), true);
        if (st != Status::Ok) {
            (void)release_chunks(d, req.target_media, r.chunks);
            resp.extents.clear();
            resp.status = st;
            return resp;
        }
        resp.assembly_id = r.id;
        resp.status = Status::Ok;
        reservations_.emplace(r.id, std::move(r));
        if (req.request_id)
            begin_dedup_[req.request_id] = resp.assembly_id;
        return resp;
    }
    resp.status = !online_disk_seen ? Status::Offline
                  : !eligible_pool_seen ? Status::Offline
                                        : last_allocation_error;
    return resp;
}
ObjectWriteDoneResp
StorageEngine::object_write_done(const ObjectWriteDoneReq &req) {
    std::lock_guard lk(mu_);
    return finish_locked(req);
}
ObjectWriteDoneResp StorageEngine::finish_locked(const ObjectWriteDoneReq &req) {
    ObjectWriteDoneResp out;
    auto it = reservations_.find(req.assembly_id);
    if (it == reservations_.end()) {
        out.status = Status::NotFound;
        return out;
    }
    auto &r = it->second;
    if (r.quarantined) {
        out.status = Status::Busy;
        return out;
    }
    if ((req.result != WriteResult::Success &&
         req.result != WriteResult::Failed) ||
        (req.failure_reason != WriteError::None &&
         req.failure_reason != WriteError::SubmitFailed &&
         req.failure_reason != WriteError::DeviceError &&
         req.failure_reason != WriteError::Cancelled)) {
        out.status = Status::InvalidArg;
        return out;
    }
    if (r.completed) {
        if (r.commit_durable) {
            out.status = Status::Ok;
            out.committed_epoch = r.committed_epoch;
        } else
            out.status = Status::Ok;
        return out;
    }
    auto dit = disks_.find(r.disk);
    if (dit == disks_.end()) {
        out.status = Status::Offline;
        return out;
    }
    auto pool = r.media == TargetMedia::DramData ? dit->second.dram_pool
                                                 : dit->second.nand_pool;
    if (req.result == WriteResult::Failed) {
        BeginLog rec{r.req.object_id, r.id, r.req.object_size_bytes,
                     static_cast<uint8_t>(r.media), 2};
        Status s = log_.append(kLogAbort, &rec, sizeof(rec), true);
        if (s != Status::Ok) {
            out.status = s;
            return out;
        }
        s = release_chunks(dit->second, r.media, r.chunks);
        if (s != Status::Ok) {
            out.status = s;
            return out;
        }
        r.completed = true;
        out.status = Status::Ok;
        return out;
    }
    L2PEntry next;
    next.object = r.req.object_id;
    next.stored_bytes = r.req.object_size_bytes;
    if (r.media == TargetMedia::DramData)
        next.dram = r.segments;
    else
        next.nand = r.segments;
    Status s = validate_l2p_entry(next);
    if (s != Status::Ok) {
        out.status = s;
        return out;
    }
    L2PEntry previous;
    const bool had = l2p_.lookup(next.object, previous) == Status::Ok;
    if (had && previous.dram.has_value() == previous.nand.has_value()) {
        out.status = Status::Corruption;
        return out;
    }
    const MapEpoch target_epoch = l2p_.epoch() + 1;
    if (!target_epoch ||
        r.segments.size() >
            (std::numeric_limits<uint32_t>::max() - sizeof(CommitHeader)) /
                sizeof(CommitSegment)) {
        out.status = Status::OutOfSpace;
        return out;
    }
    std::vector<uint8_t> payload(sizeof(CommitHeader) +
                                 r.segments.size() * sizeof(CommitSegment));
    CommitHeader h{kCommitMagic,
                   kCommitVersion,
                   static_cast<uint8_t>(r.media),
                   0,
                   next.object,
                   target_epoch,
                   next.stored_bytes,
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
    s = log_.append(kLogCommit, payload.data(),
                    static_cast<uint32_t>(payload.size()), true);
    if (s != Status::Ok) {
        out.status = s;
        return out;
    }
    r.commit_durable = true;
    r.committed_epoch = target_epoch;
    MapEpoch installed{};
    s = l2p_.install_cpu_at_epoch(
        next, had ? std::optional<MapEpoch>(previous.epoch) : std::nullopt,
        target_epoch);
    if (s == Status::Ok)
        installed = target_epoch;
    if (s != Status::Ok || installed != target_epoch) {
        out.status = s == Status::Ok ? Status::Corruption : s;
        return out;
    }
    r.cpu_installed = true;
    // COMMIT is durable and CPU L2P is installed. Chunk state is reconciled
    // from this record after a crash; no rollback is allowed beyond this point.
    for (ChunkId cid : r.chunks) {
        s = pool->mark_committed(cid);
        if (s != Status::Ok) {
            pending_gpu_publish_[next.object] = installed;
            out.status = s;
            return out;
        }
    }
    pending_gpu_publish_[next.object] = installed;
    s = l2p_.publish_gpu(next.object);
    if (s != Status::Ok) {
        out.status = s;
        return out;
    }
    pending_gpu_publish_.erase(next.object);
    r.completed = true;
    out.status = Status::Ok;
    out.committed_epoch = installed;
    return out;
}
Status StorageEngine::retry_gpu_publish(ObjectId id) {
    std::lock_guard lk(mu_);
    auto it = pending_gpu_publish_.find(id);
    if (it == pending_gpu_publish_.end())
        return Status::NotFound;
    L2PEntry entry;
    Status s = l2p_.lookup(id, entry);
    if (s != Status::Ok)
        return s;
    if (entry.epoch != it->second)
        return Status::VersionMismatch;
    s = l2p_.publish_gpu(id);
    if (s == Status::Ok) {
        pending_gpu_publish_.erase(it);
        for (auto &[assembly_id, reservation] : reservations_) {
            (void)assembly_id;
            if (reservation.req.object_id == id && reservation.commit_durable &&
                reservation.committed_epoch == entry.epoch)
                reservation.completed = true;
        }
    }
    return s;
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
            if (type != kLogCommit)
                return Status::Corruption;
            if (len < sizeof(CommitHeader))
                return Status::Corruption;
            CommitHeader h{};
            std::memcpy(&h, data, sizeof(h));
            if (h.magic != kCommitMagic || h.version != kCommitVersion ||
                h.reserved || !h.object ||
                (h.media != static_cast<uint8_t>(TargetMedia::DramData) &&
                 h.media != static_cast<uint8_t>(TargetMedia::Nand)) ||
                h.segment_count > (std::numeric_limits<uint32_t>::max() -
                                   sizeof(CommitHeader)) /
                                      sizeof(CommitSegment) ||
                len != sizeof(CommitHeader) +
                           h.segment_count * sizeof(CommitSegment))
                return Status::Corruption;
            L2PEntry e;
            e.object = h.object;
            e.stored_bytes = h.bytes;
            SegmentList segs;
            segs.reserve(h.segment_count);
            const auto *src = reinterpret_cast<const CommitSegment *>(
                static_cast<const uint8_t *>(data) + sizeof(h));
            for (uint32_t i = 0; i < h.segment_count; ++i) {
                const auto &x = src[i];
                segs.push_back({
                  x.object_offset,
                  ExtentRef{
                      {x.node, x.dev, x.ns},
                      // media 要从 h.media 来，这里要往上拿
                      static_cast<TargetMedia>(h.media),
                      NamespaceRange{x.namespace_lba, x.namespace_lba_count},
                      x.generation,
                      x.chunk
                  },
                  x.valid_bytes
              });
            }
            if (h.media == static_cast<uint8_t>(TargetMedia::DramData))
                e.dram = segs;
            else
                e.nand = segs;
            if (validate_l2p_entry(e) != Status::Ok)
                return Status::Corruption;
            auto di = engine.disks_.find(segs.front().extent.disk);
            if (di == engine.disks_.end())
                return Status::Offline;
            auto pool = h.media == static_cast<uint8_t>(TargetMedia::DramData)
                            ? di->second.dram_pool
                            : di->second.nand_pool;
            if (!pool)
                return Status::Offline;
            for (const auto &x : segs) {
                const auto &dc = di->second.config;
                const RegionConfig &region =
                    h.media == static_cast<uint8_t>(TargetMedia::DramData)
                        ? dc.dram : dc.nand;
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
            MapEpoch epoch{};
            L2PEntry old;
            bool had = engine.l2p_.lookup(e.object, old) == Status::Ok;
            Status s = engine.l2p_.install_cpu_at_epoch(
                e, had ? std::optional<MapEpoch>(old.epoch) : std::nullopt,
                h.epoch);
            if (s != Status::Ok)
                return s;
            epoch = h.epoch;
            engine.pending_gpu_publish_[e.object] = epoch;
            return Status::Ok;
        }
        StorageEngine &engine;
    } visitor(*this);
    auto *file_log = dynamic_cast<FileMetadataLog *>(&log_);
    return file_log ? file_log->replay(visitor) : Status::InvalidArg;
}
Status StorageEngine::read_lookup(ObjectId id, uint64_t off, uint64_t bytes,
                                  L2PEntry &e) const {
    if (!bytes)
        return Status::InvalidArg;
    Status s = l2p_.lookup(id, e);
    if (s != Status::Ok)
        return s;
    if (off > e.stored_bytes || bytes > e.stored_bytes - off)
        return Status::InvalidArg;
    if (e.dram.has_value() == e.nand.has_value())
        return Status::Corruption;
    const auto &segments = e.dram ? *e.dram : *e.nand;
    for (const auto &segment : segments) {
        CmdRegionRange derived{};
        Status ds = derive_cmd_address(segment.extent, derived);
        if (ds != Status::Ok || derived.count_4k > UINT64_MAX / kIoAlign ||
            derived.count_4k * kIoAlign != segment.valid_bytes)
            return ds == Status::Offline ? ds : Status::Corruption;
    }
    return Status::Ok;
}
Status StorageEngine::derive_cmd_address(const ExtentRef &extent,
                                                CmdRegionRange &out) const {
    std::lock_guard lk(mu_);
    auto it = disks_.find(extent.disk);
    if (it == disks_.end() || !it->second.config.online)
        return Status::Offline;
    const auto &config = it->second.config;
    const RegionConfig *region = nullptr;
    switch (extent.media) {
    case TargetMedia::DramData:
        region = &config.dram;
        break;
    case TargetMedia::Nand:
        region = &config.nand;
        break;
    default:
        return Status::InvalidArg;
    }
    return derive_cmd_region_range(extent.physical, *region,
                                   config.namespace_lba_bytes, out)
               ? Status::Ok
               : Status::Corruption;
}
Status StorageEngine::select_offload_victims(const DiskKey &d, uint64_t bytes,
                                             std::vector<ObjectId> &out) const {
    std::lock_guard lk(mu_);
    if (!disks_.contains(d))
        return Status::Offline;
    (void)bytes;
    out.clear();
    return Status::Ok;
}
Status StorageEngine::start_cmd_session(const DiskKey &disk) {
    std::lock_guard lk(mu_);
    auto it = disks_.find(disk);
    if (it == disks_.end() || !it->second.config.online)
        return Status::Offline;
    auto &rt = it->second;
    auto *pool = dynamic_cast<XfsFilePool *>(rt.nand_pool.get());
    if (!pool || !rt.dram_pool || !rt.mover)
        return Status::Offline;
    return rt.mover->start(*rt.dram_pool, *pool, *rt.xal);
}

Status StorageEngine::begin_offload(ObjectId id, MapEpoch expected) {
    return move_object(id, expected, MoveDirection::Offload);
}

Status StorageEngine::begin_load(ObjectId id, MapEpoch expected) {
    return move_object(id, expected, MoveDirection::Load);
}

Status StorageEngine::move_object(ObjectId id, MapEpoch expected, MoveDirection dir) {
    // Serialize the snapshot, allocation and publish with other engine writers.
    // Do not expose a destination assembly or allow placement on another disk.
    std::lock_guard lk(mu_);
    L2PEntry old{};
    auto rc = l2p_.lookup(id, old);
    if (rc != Status::Ok)
        return rc;
    if (old.epoch != expected)
        return Status::VersionMismatch;
    if (validate_l2p_entry(old) != Status::Ok)
        return Status::Corruption;
    const bool offload = dir == MoveDirection::Offload;
    if (old.dram.has_value() != offload)
        return Status::InvalidArg;
    const auto &src = offload ? *old.dram : *old.nand;
    const auto &disk = src.front().extent.disk;
    auto it = disks_.find(disk);
    if (it == disks_.end() || !it->second.config.online)
        return Status::Offline;
    auto &rt = it->second;
    auto *pool = dynamic_cast<XfsFilePool *>(rt.nand_pool.get());
    if (!pool || !rt.mover || !rt.mover->ready())
        return Status::Offline;
    const auto target = offload ? TargetMedia::Nand : TargetMedia::DramData;
    auto plan = begin_locked({id, old.stored_bytes, target, 0}, &disk);
    if (plan.status != Status::Ok)
        return plan.status;
    auto &r = reservations_.at(plan.assembly_id);
    rc = rt.mover->copy(dir, offload ? src : r.segments, offload ? r.segments : src,
                        *pool, *rt.xal);
    if (rc != Status::Ok) {
        if (rt.mover->uncertain()) {
            // Firmware might still DMA into the destination. Never return it
            // to a free list or let a late write_done publish this reservation.
            r.quarantined = true;
            return rc;
        }
        auto abort = finish_locked({r.id, WriteResult::Failed, WriteError::DeviceError});
        return abort.status == Status::Ok ? rc : abort.status;
    }
    auto commit = finish_locked({r.id, WriteResult::Success, WriteError::None});
    if (commit.status != Status::Ok) {
        if (!r.commit_durable)
            r.quarantined = true;
        return commit.status;
    }
    // Retire, never free: old GPU readers may still hold the previous epoch.
    auto previous = offload ? rt.dram_pool : rt.nand_pool;
    ChunkId last{};
    for (const auto &s : src) {
        if (last == s.extent.chunk)
            continue;
        last = s.extent.chunk;
        auto st = previous->mark_retired(last);
        if (st != Status::Ok)
            return st;
    }
    return Status::Ok;
}
} // namespace kvse
