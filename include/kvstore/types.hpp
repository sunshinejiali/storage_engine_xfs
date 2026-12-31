#pragma once
#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace kvse {
using NodeId = uint32_t;
using DevId = uint32_t;
using NsId = uint32_t;
using ObjectId = uint64_t;
using AssemblyId = uint64_t;
using MapEpoch = uint64_t;
using AllocGen = uint64_t;
using ChunkId = uint64_t;
using RequestId = uint64_t;
constexpr uint64_t kIoAlign = 4096;
constexpr uint64_t kChunkBytes = 4ULL << 20;
constexpr size_t kCmdPageBytes = 4096;
constexpr size_t kCmdPackets = 126;
enum class TargetMedia : uint8_t { DramData, Nand };
enum class Status : uint8_t {
    Ok,
    Busy,
    NotFound,
    AlreadyExists,
    OutOfSpace,
    InvalidArg,
    VersionMismatch,
    IoError,
    Timeout,
    Offline,
    Corruption
};
enum class WriteResult : uint8_t { Success, Failed };
enum class WriteError : uint8_t { None, SubmitFailed, DeviceError, Cancelled };
enum class MoveDirection : uint8_t {
    Offload, // DRAM -> NAND
    Load     // NAND -> DRAM
};
inline uint8_t encode_dram_cmd(MoveDirection direction) {
    switch (direction) {
    case MoveDirection::Offload:
        return 2;

    case MoveDirection::Load:
        return 1;
    }

    return 0;
}
struct DiskKey {
    NodeId node{};
    DevId dev{};
    NsId ns{};
    auto operator<=>(const DiskKey &) const = default;
};
struct DiskKeyHash {
    size_t operator()(const DiskKey &k) const noexcept {
        size_t h = k.node;
        h = (h * 16777619u) ^ k.dev;
        return (h * 16777619u) ^ k.ns;
    }
};
struct LbaRange {
    uint64_t start{};
    uint64_t count{};
};

// 唯一权威物理地址：CPU L2P、持久化元数据和 GPU 均使用 Namespace 绝对 LBA。
// CMD 的 Region-relative 4KiB block 地址由 RegionConfig 按需派生，不写入 L2P。
struct NamespaceRange {
    uint64_t start_lba{};
    uint64_t lba_count{};
};

struct CmdRegionRange {
    uint64_t offset_4k{};
    uint64_t count_4k{};
};

struct ExtentRef {
    DiskKey disk;
    TargetMedia media{TargetMedia::DramData};
    NamespaceRange physical;

    AllocGen generation{};
    ChunkId chunk{};
};
struct Segment {
    uint64_t object_offset{};
    ExtentRef extent;
    uint64_t valid_bytes{};
};
using SegmentList = std::vector<Segment>;
struct L2PEntry {
    ObjectId object{};
    uint64_t stored_bytes{};
    MapEpoch epoch{};
    std::optional<SegmentList> dram;
    std::optional<SegmentList> nand;
};
struct StarExtentV2 {
    DiskKey disk;
    uint64_t object_offset_bytes{};

    // GPU 使用 Namespace 绝对 LBA
    uint64_t namespace_lba{};
    uint64_t lba_count{};

    uint32_t access_token{};
};
struct BeginAssemblyReq {
    ObjectId object_id{};
    uint64_t object_size_bytes{};
    TargetMedia target_media{TargetMedia::DramData};
    RequestId request_id{};
};
struct BeginAssemblyResp {
    Status status{Status::InvalidArg};
    AssemblyId assembly_id{};
    std::vector<StarExtentV2> extents;
};
struct ObjectWriteDoneReq {
    AssemblyId assembly_id{};
    WriteResult result{WriteResult::Failed};
    WriteError failure_reason{WriteError::None};
    RequestId request_id{};
};
struct ObjectWriteDoneResp {
    Status status{Status::InvalidArg};
    std::optional<MapEpoch> committed_epoch;
};
struct RegionConfig {
    uint64_t base_lba;       // Namespace 绝对 LBA
    uint64_t capacity_4k;    // 区域容量，单位 4KiB block
};
struct DiskConfig {
    DiskKey key;             // node/dev/ns
    std::string device_uri;
    std::string mountpoint;
    std::string pool_dir;

    uint64_t namespace_lbas; // 整个 Namespace 的 LBA 容量
    uint32_t namespace_lba_bytes{4096}; // 设备 LBA 字节数；4KiB Region block 据此换算
    RegionConfig dram;
    RegionConfig nand;

    bool online{true};
    RegionConfig cmd{}; // 1024 contiguous 4 KiB slots in the DRAM partition
};
inline bool derive_cmd_region_range(const NamespaceRange &absolute,
                                    const RegionConfig &region,
                                    uint32_t namespace_lba_bytes,
                                    CmdRegionRange &out) {
    if (!absolute.lba_count || !namespace_lba_bytes ||
        kIoAlign % namespace_lba_bytes != 0 ||
        absolute.start_lba < region.base_lba ||
        absolute.start_lba > UINT64_MAX - absolute.lba_count)
        return false;
    const uint64_t lbas_per_4k = kIoAlign / namespace_lba_bytes;
    const uint64_t delta_lba = absolute.start_lba - region.base_lba;
    if (delta_lba % lbas_per_4k || absolute.lba_count % lbas_per_4k)
        return false;
    const uint64_t offset = delta_lba / lbas_per_4k;
    const uint64_t count = absolute.lba_count / lbas_per_4k;
    if (offset > region.capacity_4k || count > region.capacity_4k - offset ||
        count > UINT64_MAX / kIoAlign)
        return false;
    out = {offset, count};
    return true;
}
inline bool aligned(uint64_t x) { return x % kIoAlign == 0; }
} // namespace kvse
