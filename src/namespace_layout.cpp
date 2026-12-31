#include "kvstore/namespace_layout.hpp"
#include <algorithm>
#include <fstream>

namespace kvse {
namespace fs = std::filesystem;
namespace {
bool read_number(const fs::path &file, uint64_t &out) {
    std::ifstream in(file);
    return in && in.peek() != '-' && (in >> out) && (in >> std::ws).eof();
}

RegionConfig nand_region(const PartitionInfo &p) {
    constexpr auto reserved = NamespaceLayout::nand_reserved_4k;
    if ((p.lba_bytes != 512 && p.lba_bytes != 4096) ||
        p.lba_count > UINT64_MAX - p.start_lba)
        return {};
    const auto scale = kIoAlign / p.lba_bytes;
    const auto blocks = p.lba_count / scale; // drop incomplete trailing blocks
    if (p.start_lba % scale || blocks <= reserved)
        return {};
    return {p.start_lba + reserved * scale, blocks - reserved};
}

Status locate(const RegionConfig &region, uint32_t unit, uint64_t offset,
              uint64_t blocks, NamespaceRange &out) {
    out = {};
    if (!unit || kIoAlign % unit || !blocks || offset >= region.capacity_4k ||
        blocks > region.capacity_4k - offset)
        return Status::InvalidArg;
    const auto scale = kIoAlign / unit;
    if (region.capacity_4k > (UINT64_MAX - region.base_lba) / scale)
        return Status::Corruption;
    out = {region.base_lba + offset * scale, blocks * scale};
    return Status::Ok;
}
} // namespace

bool NamespaceLayout::valid_dram_region() const {
    const auto &p = dram_partition;
    if ((p.lba_bytes != 512 && p.lba_bytes != 4096) || p.start_lba > namespace_lbas ||
        p.lba_count > namespace_lbas - p.start_lba)
        return false;
    const auto scale = kIoAlign / p.lba_bytes;
    return p.start_lba % scale == 0 && p.lba_count == disk_blocks * scale &&
           cmd.base_lba == p.start_lba + cmd_offset * scale && cmd.capacity_4k == cmd_slots &&
           dram.base_lba == p.start_lba + data_offset * scale && dram.capacity_4k == data_blocks;
}

bool NamespaceLayout::valid_nand_region() const {
    const auto expected = nand_region(nand_partition);
    return nand_partition.lba_bytes == dram_partition.lba_bytes && expected.capacity_4k &&
           nand.base_lba == expected.base_lba && nand.capacity_4k == expected.capacity_4k;
}

Status NamespaceLayout::cmd_page(uint32_t slot, NamespaceRange &out) const {
    return locate(cmd, dram_partition.lba_bytes, slot, 1, out);
}

Status NamespaceLayout::dram_range(uint64_t offset, uint64_t blocks, NamespaceRange &out) const {
    return locate(dram, dram_partition.lba_bytes, offset, blocks, out);
}

void NamespaceLayout::apply(DiskConfig &disk) const {
    disk.namespace_lbas = namespace_lbas;
    disk.namespace_lba_bytes = dram_partition.lba_bytes;
    disk.dram = dram;
    disk.nand = nand;
    disk.cmd = cmd;
}

Status scan_namespace(const fs::path &root, uint32_t unit, uint64_t bytes,
                      NamespaceLayout &out) {
    out = {};
    if ((unit != 512 && unit != 4096) || !bytes || bytes % unit)
        return Status::InvalidArg;
    uint64_t sectors, logical;
    if (!read_number(root / "size", sectors) ||
        !read_number(root / "queue/logical_block_size", logical))
        return Status::IoError;
    if (logical != unit || sectors != bytes / 512)
        return Status::Corruption;

    std::vector<PartitionInfo> parts;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const auto path = it->path();
        if (!fs::exists(path / "partition", ec)) {
            if (ec)
                return Status::IoError;
            continue;
        }
        uint64_t number, start, length;
        if (!read_number(path / "partition", number) ||
            !read_number(path / "start", start) || !read_number(path / "size", length))
            return Status::IoError;
        // sysfs uses 512-byte sectors on both 512e and 4Kn. Bound first.
        if (!number || number > UINT32_MAX || !start || !length ||
            start >= sectors || length > sectors - start ||
            start * 512 % unit || length * 512 % unit)
            return Status::Corruption;
        parts.push_back({"/dev/" + path.filename().string(), static_cast<uint32_t>(number),
                         start * 512 / unit, length * 512 / unit, unit});
    }
    if (ec)
        return Status::IoError;
    if (parts.size() < 2)
        return Status::NotFound;
    std::sort(parts.begin(), parts.end(), [](const auto &a, const auto &b) {
        return a.partition_number < b.partition_number;
    });
    const auto &d = parts[parts.size() - 2];
    const auto &n = parts.back();
    const auto scale = kIoAlign / unit;
    const auto nand = nand_region(n);
    if (d.lba_count != NamespaceLayout::disk_blocks * scale ||
        d.start_lba % scale || !nand.capacity_4k)
        return Status::Corruption;
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto &p = parts[i];
        if (i && parts[i - 1].partition_number == p.partition_number)
            return Status::Corruption;
        for (const auto *target : {&d, &n})
            if (&p != target && p.start_lba < target->start_lba + target->lba_count &&
                target->start_lba < p.start_lba + p.lba_count)
                return Status::Corruption;
    }
    out.dram_partition = d;
    out.nand_partition = n;
    out.namespace_lbas = bytes / unit;
    out.cmd = {d.start_lba + NamespaceLayout::cmd_offset * scale, NamespaceLayout::cmd_slots};
    out.dram = {d.start_lba + NamespaceLayout::data_offset * scale, NamespaceLayout::data_blocks};
    out.nand = nand;
    return Status::Ok;
}
} // namespace kvse
