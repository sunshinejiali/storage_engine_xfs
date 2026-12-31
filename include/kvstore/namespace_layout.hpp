#pragma once
#include "types.hpp"
#include <filesystem>

namespace kvse {
struct PartitionInfo {
    std::string device_path;
    uint32_t partition_number{};
    uint64_t start_lba{};
    uint64_t lba_count{};
    uint32_t lba_bytes{};
    bool operator==(const PartitionInfo &) const = default;
};

// CMD and DATA offsets are relative to the penultimate partition.
struct NamespaceLayout {
    static constexpr uint64_t blocks_per_mib = (1ULL << 20) / kIoAlign;
    static constexpr uint64_t disk_blocks = 3072 * blocks_per_mib;
    static constexpr uint64_t cmd_offset = 64 * blocks_per_mib;
    static constexpr uint64_t cmd_slots = (4ULL << 20) / kCmdPageBytes;
    static constexpr uint64_t data_offset = 68 * blocks_per_mib;
    static constexpr uint64_t data_blocks = (1536 - 4) * blocks_per_mib;
    static_assert(kCmdPageBytes == kIoAlign && cmd_offset + cmd_slots == data_offset);
    static_assert(data_offset + data_blocks == 1600 * blocks_per_mib);

    // Firmware maps NAND block 0 to byte 0x400000 of the last partition.
    // Keep the full partition for XFS/FIEMAP and the usable region for CMD.
    static constexpr uint64_t nand_reserved_4k = 4 * blocks_per_mib;
    // DRAM_DISK is a raw region, even if its old filesystem signature remains.
    bool valid_dram_region() const;
    bool valid_nand_region() const;

    PartitionInfo dram_partition, nand_partition;
    RegionConfig cmd{}, dram{}, nand{};
    uint64_t namespace_lbas{};

    Status cmd_page(uint32_t slot, NamespaceRange &out) const;
    Status dram_range(uint64_t offset_4k, uint64_t blocks, NamespaceRange &out) const;
    void apply(DiskConfig &disk) const;
};

// sysfs_ns is the whole namespace directory, e.g. /sys/class/block/ublkb2.
// Read-only. The two highest partition numbers win even if numbering has gaps.
Status scan_namespace(const std::filesystem::path &sysfs_ns, uint32_t lba_bytes,
                      uint64_t namespace_bytes, NamespaceLayout &out);
} // namespace kvse
