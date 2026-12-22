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
struct ExtentRef {
    DiskKey disk;
    LbaRange range;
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
    LbaRange range;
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
struct DiskConfig {
    DiskKey key;
    std::string device_uri;
    std::string mountpoint;
    std::string pool_dir;
    uint32_t lba_size{4096};
    uint64_t namespace_lbas{};
    bool online{true};
};
inline bool aligned(uint64_t x) { return x % kIoAlign == 0; }
} // namespace kvse
