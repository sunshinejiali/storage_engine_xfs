#pragma once
#include "file_pool.hpp"
#include "l2p.hpp"
#include "metadata_log.hpp"
#include "xal_extent_resolver.hpp"
#include <mutex>
#include <unordered_map>
namespace kvse {
class StorageEngine {
public:
    struct DiskRuntime {
        DiskConfig config;

        std::shared_ptr<IFilePool> dram_pool;
        std::shared_ptr<IFilePool> nand_pool;

        // 同一 Namespace 使用一个 XAL Resolver
        std::shared_ptr<IExtentResolver> xal;
    };
    StorageEngine(L2PManager &l2p, IMetadataLog &log) : l2p_(l2p), log_(log) {}
    Status register_disk(DiskRuntime runtime);
    Status remove_disk(const DiskKey &disk);
    BeginAssemblyResp begin_assembly(const BeginAssemblyReq &req);
    ObjectWriteDoneResp object_write_done(const ObjectWriteDoneReq &req);
    Status read_lookup(ObjectId id, uint64_t offset, uint64_t bytes,
                       L2PEntry &entry) const;
    // CMD 下发前按 ExtentRef.media 派生 Region-relative 4KiB 地址。
    Status derive_cmd_address(const ExtentRef &extent,
                              CmdRegionRange &out) const;
    Status select_offload_victims(const DiskKey &, uint64_t bytes,
                                  std::vector<ObjectId> &out) const;
    Status begin_offload(ObjectId id, MapEpoch expected);
    // Replay durable COMMIT records after disks and their pools are registered.
    Status recover();
    Status retry_gpu_publish(ObjectId id);

private:
    struct Reservation {
        AssemblyId id{};
        BeginAssemblyReq req;
        DiskKey disk;
        TargetMedia media{};
        SegmentList segments;
        std::vector<ChunkId> chunks;
        bool completed{};
        bool commit_durable{};
        bool cpu_installed{};
        MapEpoch committed_epoch{};
    };
    struct Retired {
        DiskKey disk;
        ChunkId chunk;
        MapEpoch after_epoch;
    };
    Status build_segments(DiskRuntime &, TargetMedia, uint64_t, SegmentList &,
                          std::vector<ChunkId> &, std::vector<StarExtentV2> &);
    Status release_chunks(DiskRuntime &, TargetMedia,
                          const std::vector<ChunkId> &);
    L2PManager &l2p_;
    IMetadataLog &log_;
    mutable std::mutex mu_;
    std::unordered_map<DiskKey, DiskRuntime, DiskKeyHash> disks_;
    std::unordered_map<AssemblyId, Reservation> reservations_;
    std::unordered_map<RequestId, AssemblyId> begin_dedup_;
    std::vector<Retired> retired_;
    std::unordered_map<ObjectId, MapEpoch> pending_gpu_publish_;
    AssemblyId next_assembly_{1};
    AllocGen next_gen_{1};
};
} // namespace kvse
