#include "check.hpp"
#include "temp_dir.hpp"
#include "kvstore/data_movement.hpp"
#include "kvstore/dram_pool.hpp"
#include "kvstore/storage_engine.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace kvse;
namespace fs = std::filesystem;

static void add_partition(const fs::path &root, int number, uint64_t start, uint64_t size) {
    const auto dir = root / ("ublkb7p" + std::to_string(number));
    fs::create_directory(dir);
    std::ofstream(dir / "partition") << number << '\n';
    std::ofstream(dir / "start") << start << '\n';
    std::ofstream(dir / "size") << size << '\n';
}

struct NoFiles final : IExtentResolver {
    Status refresh_index() override { return Status::IoError; }
    Status resolve_file(const std::string &, uint64_t, std::vector<PhysicalExtent> &) override {
        throw std::runtime_error("DRAM must not call XAL");
    }
};

static void allocation_test(const NamespaceLayout &layout, const fs::path &root) {
    FileMetadataLog log((root / "log").string());
    CHECK(log.open() == Status::Ok);
    L2PManager l2p(nullptr);
    StorageEngine engine(l2p, log);
    StorageEngine::DiskRuntime rt{};
    layout.apply(rt.config);
    auto pool = std::make_shared<DramPool>(layout);
    rt.dram_pool = pool;
    rt.xal = std::make_shared<NoFiles>();
    CHECK(engine.register_disk(rt) == Status::Ok);
    const auto size = layout.dram.capacity_4k * kIoAlign;
    CHECK(engine.begin_assembly({1, size + kIoAlign}).status == Status::OutOfSpace);
    auto plan = engine.begin_assembly({2, size});
    CHECK(plan.status == Status::Ok && plan.extents.size() == 383);
    CHECK(plan.extents.front().namespace_lba == layout.dram.base_lba);
    const auto &last = plan.extents.back();
    CHECK(last.namespace_lba + last.lba_count ==
          layout.dram.base_lba + size / layout.dram_partition.lba_bytes);
    CHECK(engine.begin_assembly({3, kIoAlign}).status == Status::OutOfSpace);
    CHECK(engine.object_write_done({plan.assembly_id, WriteResult::Failed,
                                    WriteError::Cancelled}).status == Status::Ok);
    auto small = engine.begin_assembly({4, kIoAlign});
    CHECK(small.status == Status::Ok && small.extents.front().namespace_lba == layout.dram.base_lba);
    CHECK(engine.object_write_done({small.assembly_id, WriteResult::Success}).status == Status::Ok);
    L2PEntry entry;
    CHECK(engine.read_lookup(4, 0, kIoAlign, entry) == Status::Ok && entry.dram);
    CmdRegionRange addr{};
    CHECK(engine.derive_cmd_address(entry.dram->front().extent, addr) == Status::Ok);
    CHECK(addr.offset_4k == 0 && addr.count_4k == 1);
}

static void test(uint32_t unit) {
    demo::TempDir tmp;
    const auto root = tmp.path / "ublkb7";
    fs::create_directories(root / "queue");
    constexpr uint64_t mib = 1ULL << 20, sectors = mib / 512, bytes = 5120 * mib;
    std::ofstream(root / "size") << bytes / 512;
    std::ofstream(root / "queue/logical_block_size") << unit;
    NamespaceLayout layout;
    auto scan = [&] { return scan_namespace(root, unit, bytes, layout); };
    // Numeric order, gaps, and directory enumeration in a different order.
    add_partition(root, 12, 3584 * sectors, 1024 * sectors);
    CHECK(scan() == Status::NotFound);
    add_partition(root, 2, sectors, 100 * sectors);
    add_partition(root, 9, 512 * sectors, 3072 * sectors);
    CHECK(scan() == Status::Ok);
    CHECK(layout.dram_partition.partition_number == 9 && layout.nand_partition.partition_number == 12);
    CHECK(layout.cmd.capacity_4k == 1024 && layout.dram.capacity_4k == 392192);
    CHECK(layout.cmd.base_lba * unit == (512 + 64) * mib);
    CHECK(layout.dram.base_lba * unit == (512 + 68) * mib);
    CHECK(layout.nand_partition.start_lba * unit == 3584 * mib);
    CHECK(layout.nand.base_lba * unit == 3588 * mib && layout.nand.capacity_4k == 261120);
    CHECK(layout.valid_nand_region());
    NamespaceRange range{};
    CHECK(layout.cmd_page(1023, range) == Status::Ok);
    CHECK(range.start_lba + range.lba_count == layout.dram.base_lba);
    CHECK(layout.cmd_page(1024, range) == Status::InvalidArg);
    CHECK(layout.dram_range(392191, 1, range) == Status::Ok);
    CHECK((range.start_lba + range.lba_count) * unit == (512 + 1600) * mib);
    CHECK(layout.dram_range(392191, 2, range) == Status::InvalidArg);
    CHECK(layout.dram_range(UINT64_MAX, 1, range) == Status::InvalidArg);
    CHECK(layout.dram_range(0, 1, range) == Status::Ok);
    CmdTransferConfig cfg{};
    NamespaceRange nand{layout.nand.base_lba, kIoAlign / unit};
    CHECK(make_cmd_transfer(layout, {}, 1023, range, nand, cfg) == Status::Ok);
    CHECK(!cfg.dram_lba && !cfg.nand_lba && cfg.lba_size == 1);
    CHECK(make_cmd_transfer(layout, {}, 1024, range, nand, cfg) == Status::InvalidArg);
    range.start_lba -= kIoAlign / unit;
    CHECK(make_cmd_transfer(layout, {}, 0, range, nand, cfg) == Status::InvalidArg);
    allocation_test(layout, tmp.path);
    for (auto size : {4 * sectors - 8, 4 * sectors}) {
        add_partition(root, 12, 3584 * sectors, size);
        CHECK(scan() == Status::Corruption && !layout.nand.capacity_4k);
    }
    add_partition(root, 12, 3584 * sectors, 4 * sectors + 8);
    CHECK(scan() == Status::Ok && layout.nand.capacity_4k == 1);
    add_partition(root, 12, 3584 * sectors, 1024 * sectors);
    add_partition(root, 9, 512 * sectors, 3072 * sectors - 8);
    CHECK(scan() == Status::Corruption && !layout.dram.capacity_4k);
    add_partition(root, 9, 512 * sectors, 3072 * sectors + 8);
    CHECK(scan() == Status::Corruption);
    add_partition(root, 9, 512 * sectors, 3072 * sectors);
    add_partition(root, 12, 3583 * sectors, 1024 * sectors);
    CHECK(scan() == Status::Corruption);
    add_partition(root, 12, UINT64_MAX, 8);
    CHECK(scan() == Status::Corruption);
    add_partition(root, 12, 3584 * sectors + 1, 1024 * sectors);
    CHECK(scan() == Status::Corruption);
    fs::remove(root / "ublkb7p9/size");
    CHECK(scan() == Status::IoError);
    std::cout << "PASS unit=" << unit << " partition selection, bounds, slots, allocation, rollback\n";
}
// Regression for the actual ublkb2p5/p6 namespace. No device I/O here.
static void p6_offsets() {
    NamespaceLayout l{};
    l.dram_partition = {"/dev/ublkb2p5", 5, 54687744, 6291456, 512};
    l.nand_partition = {"/dev/ublkb2p6", 6, 60979200, 1012760576, 512};
    l.cmd = {54818816, 1024};
    l.dram = {54827008, 392192};
    l.nand = {60987392, 126594048};
    CmdTransferConfig c{};
    auto build = [&](uint64_t lba) {
        return make_cmd_transfer(l, {0,2,1}, 0, {54835200,8}, {lba,8}, c);
    };
    CHECK(build(60979200) == Status::InvalidArg);
    CHECK(build(60987384) == Status::InvalidArg);
    CHECK(build(60987392) == Status::Ok && c.nand_lba == 0 && c.nand_capacity_4k == 126594048);
    CHECK(build(60987496) == Status::Ok && c.nand_lba == 13 &&
          c.dram_lba == 1024 && c.lba_size == 1);
    CHECK(build(60979192) == Status::InvalidArg);
    CHECK(build(60987497) == Status::InvalidArg);
    // The previous hardware probe logged P6 byte 0x40819000, not a CMD-relative offset.
    CHECK(build(60979200 + 0x40819000 / 512) == Status::Ok && c.nand_lba == 263193);
    CHECK(0x400000ULL + c.nand_lba * kIoAlign == 0x40819000);
    CHECK(build(60979200 + 1012760576 - 8) == Status::Ok && c.nand_lba == 126594047);
    CHECK(build(60979200 + 1012760576) == Status::InvalidArg);
    CHECK(make_cmd_transfer(l, {}, 0, {54835200,16}, {60979200 + 1012760576 - 8,16}, c)
          == Status::InvalidArg);
    l.nand = {60979200, 126595072}; // reject a stale zero-bias layout
    CHECK(build(60987392) == Status::InvalidArg);
}

int main() {
    p6_offsets();
    test(512);
    test(4096);
}
