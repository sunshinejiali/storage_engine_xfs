#include "kvstore/storage_engine.hpp"
#include <algorithm>
#include <cstring>

namespace kvse {
namespace {
struct BeginLog {
    ObjectId object;
    AssemblyId assembly;
    uint64_t bytes;
    uint8_t media;
    uint8_t state;
};

struct CommitLog {
    ObjectId object;
    MapEpoch epoch;
    uint64_t bytes;
    uint32_t segments;
};
} // namespace

Status StorageEngine::register_disk(DiskRuntime r) {
    if (!r.config.online || !r.dram_pool || !r.dram_xal)
        return Status::InvalidArg;
    std::lock_guard lk(mu_);
    auto it = disks_.find(r.config.key);
    if (it != disks_.end())
        return Status::AlreadyExists;
    disks_.emplace(r.config.key, std::move(r));
    return Status::Ok;
}

Status StorageEngine::remove_disk(const DiskKey &d) {
    std::lock_guard lk(mu_);
    auto it = disks_.find(d);
    if (it == disks_.end())
        return Status::NotFound;
    it->second.config.online = false;
    for (const auto &[id, r] : reservations_)
        if (r.disk == d && !r.completed)
            return Status::Busy;
    disks_.erase(it);
    return Status::Ok;
}

Status StorageEngine::build_segments(DiskRuntime &d, TargetMedia media,
                                     uint64_t bytes, SegmentList &segs,
                                     std::vector<ChunkId> &chunks,
                                     std::vector<StarExtentV2> &gpu) {
    auto pool = media == TargetMedia::DramData ? d.dram_pool : d.nand_pool;
    auto xal = media == TargetMedia::DramData ? d.dram_xal : d.nand_xal;
    if (!pool || !xal)
        return Status::OutOfSpace;

    uint64_t remain = bytes, off = 0;
    while (remain) {
        ChunkId cid{};
        std::string path;
        uint64_t request = std::min<uint64_t>(remain, 4 * 1024 * 1024);
        request = (request + kIoAlign - 1) & ~(kIoAlign - 1);

        auto st = pool->acquire(request, cid, path);
        if (st != Status::Ok) {
            release_chunks(d, media, chunks);
            chunks.clear();
            return st;
        }
        chunks.push_back(cid);

        st = xal->refresh_index();
        if (st != Status::Ok) {
            release_chunks(d, media, chunks);
            chunks.clear();
            return st;
        }

        std::vector<PhysicalExtent> phys;
        st = xal->resolve_file(path, request, phys);
        if (st != Status::Ok) {
            release_chunks(d, media, chunks);
            chunks.clear();
            return st;
        }

        uint64_t file_covered = 0;
        for (const auto &p : phys) {
            if (p.file_offset >= request)
                continue;
            uint64_t n = std::min<uint64_t>(p.lba_count * d.config.lba_size,
                                            request - p.file_offset);
            if (!aligned(n) || p.file_offset != file_covered) {
                release_chunks(d, media, chunks);
                chunks.clear();
                return Status::Corruption;
            }
            uint64_t n_lba = n / d.config.lba_size;
            ExtentRef e{d.config.key, {p.device_lba, n_lba}, next_gen_++, cid};
            segs.push_back({off + p.file_offset, e, n});
            gpu.push_back({d.config.key, off + p.file_offset, e.range,
                           static_cast<uint32_t>(cid & 0xffffffffu)});
            file_covered += n;
        }
        if (file_covered < request) {
            release_chunks(d, media, chunks);
            chunks.clear();
            return Status::Corruption;
        }
        off += request;
        remain = remain > request ? remain - request : 0;
    }
    return Status::Ok;
}

Status StorageEngine::release_chunks(DiskRuntime &d, TargetMedia m,
                                     const std::vector<ChunkId> &ids) {
    auto p = m == TargetMedia::DramData ? d.dram_pool : d.nand_pool;
    if (!p)
        return Status::InvalidArg;
    Status result = Status::Ok;
    for (auto id : ids) {
        auto s = p->release(id);
        if (s != Status::Ok)
            result = s;
    }
    return result;
}

BeginAssemblyResp StorageEngine::begin_assembly(const BeginAssemblyReq &req) {
    BeginAssemblyResp resp;
    if (!req.object_id || !req.object_size_bytes ||
        !aligned(req.object_size_bytes)) {
        resp.status = Status::InvalidArg;
        return resp;
    }
    std::lock_guard lk(mu_);
    if (req.request_id) {
        auto di = begin_dedup_.find(req.request_id);
        if (di != begin_dedup_.end()) {
            auto ri = reservations_.find(di->second);
            if (ri != reservations_.end()) {
                resp.status = Status::Ok;
                resp.assembly_id = ri->second.id;
                for (auto &s : ri->second.segments)
                    resp.extents.push_back(
                        {s.extent.disk, s.object_offset, s.extent.range,
                         static_cast<uint32_t>(s.extent.chunk)});
                return resp;
            }
        }
    }
    for (const auto &[key, d] : disks_) {
        if (!d.config.online)
            continue;
        Reservation r;
        r.id = next_assembly_++;
        r.req = req;
        r.disk = key;
        r.media = req.target_media;
        auto st = build_segments(const_cast<DiskRuntime &>(d), req.target_media,
                                 req.object_size_bytes, r.segments, r.chunks,
                                 resp.extents);
        if (st != Status::Ok) {
            resp.status = st;
            return resp;
        }
        r.completed = false;
        BeginLog rec{req.object_id, r.id, req.object_size_bytes,
                     static_cast<uint8_t>(req.target_media), 0};
        st = log_.append(1, &rec, sizeof(rec), true);
        if (st != Status::Ok) {
            release_chunks(const_cast<DiskRuntime &>(d), req.target_media,
                           r.chunks);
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
    resp.status = Status::Offline;
    return resp;
}

ObjectWriteDoneResp
StorageEngine::object_write_done(const ObjectWriteDoneReq &req) {
    ObjectWriteDoneResp out;
    std::lock_guard lk(mu_);
    auto it = reservations_.find(req.assembly_id);
    if (it == reservations_.end()) {
        out.status = Status::NotFound;
        return out;
    }
    auto &r = it->second;
    if (r.completed) {
        L2PEntry old;
        if (l2p_.lookup(r.req.object_id, old) == Status::Ok) {
            out.status = Status::Ok;
            out.committed_epoch = old.epoch;
        } else
            out.status = Status::VersionMismatch;
        return out;
    }
    auto dit = disks_.find(r.disk);
    if (dit == disks_.end()) {
        out.status = Status::Offline;
        return out;
    }
    if (req.result == WriteResult::Failed) {
        BeginLog rec{r.req.object_id, r.id, r.req.object_size_bytes,
                     static_cast<uint8_t>(r.media), 2};
        auto s = log_.append(2, &rec, sizeof(rec), true);
        if (s != Status::Ok) {
            out.status = s;
            return out;
        }
        release_chunks(dit->second, r.media, r.chunks);
        r.completed = true;
        out.status = Status::Ok;
        return out;
    }

    // 前提：GPU 数据写入、extent / generation 校验已经完成
    auto pool = r.media == TargetMedia::DramData ? dit->second.dram_pool
                                                 : dit->second.nand_pool;
    L2PEntry next;
    next.object = r.req.object_id;
    next.stored_bytes = r.req.object_size_bytes;
    if (r.media == TargetMedia::DramData)
        next.dram = r.segments;
    else
        next.nand = r.segments;

    L2PEntry previous;
    bool had = l2p_.lookup(next.object, previous) == Status::Ok;
    MapEpoch epoch{};

    // 先构造 commit 日志，以持久化 commit 记录作为恢复权威
    CommitLog rec{next.object, epoch, next.stored_bytes,
                  static_cast<uint32_t>(r.segments.size())};
    auto s = log_.append(3, &rec, sizeof(rec), true);
    if (s != Status::Ok) {
        out.status = s;
        return out;
    }

    // 日志持久成功之后，再安装 L2P
    s = l2p_.commit(
        next, had ? std::optional<MapEpoch>(previous.epoch) : std::nullopt,
        epoch);
    if (s != Status::Ok) {
        out.status = s;
        return out;
    }

    // L2P 安装成功后，标记 chunk 为 committed
    for (auto cid : r.chunks) {
        auto ps = pool->mark_committed(cid);
        if (ps != Status::Ok) {
            out.status = Status::Corruption;
            return out;
        }
    }

    r.completed = true;
    out.status = Status::Ok;
    out.committed_epoch = epoch;
    return out;
}

Status StorageEngine::read_lookup(ObjectId id, uint64_t off, uint64_t bytes,
                                  L2PEntry &e) const {
    if (!bytes)
        return Status::InvalidArg;
    auto s = l2p_.lookup(id, e);
    if (s != Status::Ok)
        return s;
    if (off > e.stored_bytes || bytes > e.stored_bytes - off)
        return Status::InvalidArg;
    if (!e.dram && !e.nand)
        return Status::NotFound;
    return Status::Ok;
}

Status StorageEngine::select_offload_victims(const DiskKey &d, uint64_t bytes,
                                             std::vector<ObjectId> &out) const {
    std::lock_guard lk(mu_);
    if (!disks_.contains(d))
        return Status::Offline; // L2P iteration is deliberately exposed through
                                // a future victim index; do not guess recency
                                // here.
    (void)bytes;
    out.clear();
    return Status::Ok;
}

Status StorageEngine::begin_offload(ObjectId, MapEpoch) { return Status::Busy; }
} // namespace kvse
