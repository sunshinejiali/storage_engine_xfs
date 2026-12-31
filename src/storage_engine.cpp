#include "kvstore/storage_engine.hpp"
#include "kvstore/namespace_layout.hpp"
#include "kvstore/firmware_mover.hpp"
#include <algorithm>
#include <limits>
#ifdef KVSE_WITH_XAL
#include "kvstore/xnvme_device.hpp"
#include <filesystem>
#include <sys/stat.h>
#endif

namespace kvse {
namespace {
std::vector<StarExtentV2> gpu_plan(const SegmentList &segments) {
    std::vector<StarExtentV2> result;
    result.reserve(segments.size());
    for (const auto &s : segments) {
        const auto &e = s.extent;
        result.push_back({e.disk, s.object_offset, e.physical.start_lba,
                          e.physical.lba_count, static_cast<uint32_t>(e.chunk)});
    }
    return result;
}
} // namespace

#ifdef KVSE_WITH_XAL
Status StorageEngine::register_namespace(const XalContext &context, NodeId node, DevId dev,
                                         const std::string &dir) {
    if (!context.device() || !context.dram_pool() || !std::filesystem::path(dir).is_absolute() ||
        !context.layout().valid_dram_region() || !context.layout().valid_nand_region())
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
    runtime.xal = std::make_shared<XalExtentResolver>(context);
    auto nand = std::make_shared<XfsFilePool>(XfsFilePool::Config{dir}, context.layout(), runtime.xal);
    auto status = nand->initialize();
    if (status != Status::Ok)
        return status;
    runtime.nand_pool = std::move(nand);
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
    disks_.erase(it);
    return Status::Ok;
}
Status StorageEngine::build_segments(DiskRuntime &d, TargetMedia media,
                                     uint64_t bytes, SegmentList &segs,
                                     std::vector<ChunkId> &chunks) {
    auto *pool = d.pool_for(media);
    const RegionConfig &region =
        media == TargetMedia::DramData ? d.config.dram : d.config.nand;
    const uint32_t lba_bytes = d.config.namespace_lba_bytes;
    if (!pool || !d.xal || !bytes || !aligned(bytes) || !lba_bytes ||
        kIoAlign % lba_bytes != 0) {
        return Status::InvalidArg;
    }
    auto fail_and_rollback = [&](Status cause) {
        const Status cleanup = release_chunks(d, media, chunks);
        chunks.clear();
        segs.clear();
        return cleanup == Status::Ok ? cause : Status::IoError;
    };

    uint64_t remain = bytes, object_off = 0;
    while (remain > 0) {
        const uint64_t request = std::min(remain, kChunkBytes);
        ChunkId cid{};
        std::string path;
        Status st = pool->acquire(request, cid, path);
        if (st != Status::Ok)
            return fail_and_rollback(st);

        chunks.push_back(cid);
        if (cid > std::numeric_limits<uint32_t>::max())
            return fail_and_rollback(Status::OutOfSpace);

        std::vector<PhysicalExtent> phys;
        st = pool->resolve_reserved(cid, path, request, *d.xal, phys);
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
    auto *p = d.pool_for(m);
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
            if (ri->second.completed || ri->second.committed_epoch) {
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
            resp.extents = gpu_plan(ri->second.segments);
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
    Status last_allocation_error = Status::Offline;
    for (auto &[key, d] : disks_) {
        if (!d.config.online || (only && key != *only) ||
            (d.mover && d.mover->uncertain()))
            continue;
        if (!d.pool_for(req.target_media))
            continue;
        if (next_assembly_ == 0 ||
            next_assembly_ == std::numeric_limits<AssemblyId>::max()) {
            resp.status = Status::OutOfSpace;
            return resp;
        }
        Reservation r;
        r.id = next_assembly_++;
        r.req = req;
        r.disk = key;
        Status st = build_segments(d, req.target_media, req.object_size_bytes,
                                   r.segments, r.chunks);
        if (st != Status::Ok) {
            last_allocation_error = st;
            // 一个 Object 不跨盘；仅在本盘容量不足/离线时整体换下一盘。
            if (st == Status::OutOfSpace || st == Status::Offline)
                continue;
            resp.status = st;
            return resp;
        }
        st = append_intent(r, false);
        if (st != Status::Ok) {
            (void)release_chunks(d, req.target_media, r.chunks);
            resp.status = st;
            return resp;
        }
        resp.assembly_id = r.id;
        resp.status = Status::Ok;
        // Internal moves consume the segments directly and need no GPU write plan.
        if (!only)
            resp.extents = gpu_plan(r.segments);
        reservations_.emplace(r.id, std::move(r));
        if (req.request_id)
            begin_dedup_[req.request_id] = resp.assembly_id;
        return resp;
    }
    resp.status = last_allocation_error;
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
        out.status = Status::Ok;
        out.committed_epoch = r.committed_epoch;
        return out;
    }
    // A retried completion cannot abort or append a second durable COMMIT.
    if (r.committed_epoch) {
        out.status = Status::Busy;
        return out;
    }
    auto dit = disks_.find(r.disk);
    if (dit == disks_.end()) {
        out.status = Status::Offline;
        return out;
    }
    auto *pool = dit->second.pool_for(r.req.target_media);
    if (req.result == WriteResult::Failed) {
        Status s = append_intent(r, true);
        if (s != Status::Ok) {
            out.status = s;
            return out;
        }
        s = release_chunks(dit->second, r.req.target_media, r.chunks);
        if (s != Status::Ok) {
            out.status = s;
            return out;
        }
        r.complete();
        out.status = Status::Ok;
        return out;
    }
    L2PEntry next;
    next.object = r.req.object_id;
    next.stored_bytes = r.req.object_size_bytes;
    if (r.req.target_media == TargetMedia::DramData)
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
    s = append_commit(r, target_epoch);
    if (s != Status::Ok) {
        out.status = s;
        return out;
    }
    r.committed_epoch = target_epoch;
    s = l2p_.install_cpu_at_epoch(
        next, had ? std::optional<MapEpoch>(previous.epoch) : std::nullopt,
        target_epoch);
    if (s != Status::Ok) {
        out.status = s;
        return out;
    }
    // COMMIT is durable and CPU L2P is installed. Chunk state is reconciled
    // from this record after a crash; no rollback is allowed beyond this point.
    for (ChunkId cid : r.chunks) {
        s = pool->mark_committed(cid);
        if (s != Status::Ok) {
            out.status = s;
            return out;
        }
    }
    s = l2p_.publish_gpu(next.object);
    if (s != Status::Ok) {
        pending_gpu_publish_[next.object] = target_epoch;
        out.status = s;
        return out;
    }
    pending_gpu_publish_.erase(next.object);
    r.complete();
    out.status = Status::Ok;
    out.committed_epoch = target_epoch;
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
            if (reservation.req.object_id == id &&
                reservation.committed_epoch == entry.epoch)
                reservation.complete();
        }
    }
    return s;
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
Status StorageEngine::start_cmd_session(const DiskKey &disk, ChunkId *probe_chunk) {
    std::lock_guard lk(mu_);
    auto it = disks_.find(disk);
    if (it == disks_.end() || !it->second.config.online)
        return Status::Offline;
    auto &rt = it->second;
    auto *pool = dynamic_cast<XfsFilePool *>(rt.nand_pool.get());
    if (!pool || !rt.dram_pool || !rt.mover)
        return Status::Offline;
    return rt.mover->start(*rt.dram_pool, *pool, *rt.xal, probe_chunk);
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
        if (!r.committed_epoch)
            r.quarantined = true;
        return commit.status;
    }
    // Retire, never free: old GPU readers may still hold the previous epoch.
    auto *previous = rt.pool_for(src.front().extent.media);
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
