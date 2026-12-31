#pragma once
#include "file_pool.hpp"
#include "l2p.hpp"
#include "metadata_log.hpp"
#include "xal_extent_resolver.hpp"
#include <mutex>
#include <unordered_map>
namespace kvse {
class FirmwareMover;
class StorageEngine {
public:
    struct DiskRuntime {
        DiskConfig config;

        std::shared_ptr<IFilePool> dram_pool;
        std::shared_ptr<IFilePool> nand_pool;

        // Only NAND files are resolved through XAL.
        std::shared_ptr<IExtentResolver> xal;
        std::shared_ptr<FirmwareMover> mover{};
    };
    StorageEngine(L2PManager &l2p, IMetadataLog &log) : l2p_(l2p), log_(log) {}
    Status register_disk(DiskRuntime runtime);
#ifdef KVSE_WITH_XAL
    // The open context must outlive all engine operations on this disk.
    Status register_namespace(const XalContext &, NodeId, DevId,
                              const std::string &nand_pool_dir);
#endif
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
    // Call once after register_namespace(), before DRAM allocation. Requires
    // exclusive hardware ownership and a fresh firmware queue (head == 0).
    // Posts one real CR probe and enables moves only on a full marker match.
    Status start_cmd_session(const DiskKey &disk);
    // Synchronous moves of a committed object. Each publishes a new epoch.
    Status begin_offload(ObjectId id, MapEpoch expected);
    Status begin_load(ObjectId id, MapEpoch expected);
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
        bool quarantined{};
        bool commit_durable{};
        bool cpu_installed{};
        MapEpoch committed_epoch{};
    };
    struct Retired {
        DiskKey disk;
        ChunkId chunk;
        MapEpoch after_epoch;
    };
    BeginAssemblyResp begin_locked(const BeginAssemblyReq &, const DiskKey *only);
    ObjectWriteDoneResp finish_locked(const ObjectWriteDoneReq &);
    Status move_object(ObjectId, MapEpoch, MoveDirection);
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
