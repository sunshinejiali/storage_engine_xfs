#include "kvstore/data_movement.hpp"
#include "kvstore/storage_engine.hpp"
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <string_view>
#include <sys/random.h>
#include <unistd.h>

namespace {
using namespace kvse;
using Block = std::array<uint8_t, kIoAlign>;

bool number(std::string_view arg, uint64_t &n) {
    auto end = arg.data() + arg.size();
    auto [p, e] = std::from_chars(arg.data(), end, n);
    return e == std::errc{} && p == end;
}

int fail(const char *phase, Status st) {
    std::cerr << "[STOP] " << phase << " status=" << int(st)
              << ". Keep files, DATA and slots reserved until DPU I/O is drained.\n";
    return 1;
}

bool read_xfs(const std::string &path, const Block &expected) {
    alignas(4096) Block got{};
    int fd = ::open(path.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    const auto n = ::pread(fd, got.data(), got.size(), 0);
    return ::close(fd) == 0 && n == ssize_t(got.size()) && got == expected;
}

int run(const UblkDevice &disk, uint64_t start, uint64_t size, std::string_view mode) {
    if (!disk.ready() || disk.homi.bdf != "0000:03:00.0" || disk.homi.nsid != 1 ||
        disk.homi.homi_id != 1 || disk.mountpoint != "/mnt/nvme-ublk-p6" ||
        disk.layout.dram_partition.device_path != "/dev/ublkb2p5" ||
        disk.layout.nand_partition.device_path != "/dev/ublkb2p6" ||
        disk.layout.cmd.base_lba != 54818816 || disk.layout.dram.base_lba != 54827008 ||
        disk.layout.nand_partition.lba_bytes != 512 ||
        disk.layout.nand_partition.start_lba != start ||
        disk.layout.nand_partition.lba_count != size || disk.layout.nand.base_lba != start) {
        std::cerr << "[STOP] ublk2 / BDF / P5 / P6 geometry mismatch " << disk.issue << '\n';
        return 1;
    }
    XalContext ctx;
    auto rc = ctx.open_ublk(disk);
    if (rc != Status::Ok)
        return fail("open_ublk", rc);
    std::cout << "[P6] base_lba=" << start << " size=" << size << " extra_offset=0" << std::endl;
    if (mode == "--check")
        return 0;
    std::string dir = ctx.mountpoint() + "/kvse-sdk.XXXXXX";
    if (!::mkdtemp(dir.data()))
        return fail("mkdtemp", Status::IoError);
    std::cout << "Keep engine pool " << dir << std::endl;
    FileMetadataLog log(dir + "/objects.log");
    L2PManager l2p;
    StorageEngine engine(l2p, log);
    rc = log.open();
    if (rc != Status::Ok)
        return fail("metadata", rc);
    rc = engine.register_namespace(ctx, 0, disk.id, dir);
    if (rc != Status::Ok)
        return fail("register_namespace", rc);
    const DiskKey key{0, disk.id, disk.homi.nsid};
    rc = engine.start_cmd_session(key);
    if (rc != Status::Ok)
        return fail("CR probe, CW blocked", rc);
    std::cout << "[PASS] P6 CR marker verified" << std::endl;
    if (mode == "--probe")
        return 0;

    constexpr ObjectId object = 1;
    Block payload{}, zero{}, got{};
    if (::getrandom(payload.data(), payload.size(), 0) != ssize_t(payload.size()) || payload == zero)
        return fail("getrandom", Status::IoError);
    const auto plan = engine.begin_assembly({object, kIoAlign, TargetMedia::DramData, 1});
    if (plan.status != Status::Ok)
        return fail("begin_assembly", plan.status);
    CmdRegionRange src{};
    if (plan.extents.size() != 1 || plan.extents[0].disk != key ||
        !derive_cmd_region_range({plan.extents[0].namespace_lba, plan.extents[0].lba_count},
                                 ctx.layout().dram, ctx.partition().lba_bytes, src) ||
        src.count_4k != 1 || src.offset_4k != 1025)
        return fail("DRAM reservation", Status::Corruption);
    auto put = [&](const Block &b) {
        got.fill(0x5a);
        return dw(ctx, src.offset_4k, b.data(), b.size()) == Status::Ok &&
               dr(ctx, src.offset_4k, got.data(), got.size()) == Status::Ok && got == b;
    };
    if (!put(payload)) {
        (void)engine.object_write_done({plan.assembly_id, WriteResult::Failed, WriteError::DeviceError});
        return fail("dw/dr", Status::IoError);
    }
    auto done = engine.object_write_done({plan.assembly_id, WriteResult::Success, WriteError::None});
    if (done.status != Status::Ok || !done.committed_epoch)
        return fail("commit DRAM", done.status);
    std::cout << "[PASS] dw/dr epoch=" << *done.committed_epoch << std::endl;
    rc = engine.begin_offload(object, *done.committed_epoch);
    if (rc != Status::Ok)
        return fail("begin_offload/CW", rc);
    L2PEntry nand{};
    if (engine.read_lookup(object, 0, kIoAlign, nand) != Status::Ok || !nand.nand ||
        nand.dram || nand.nand->size() != 1 || nand.epoch <= *done.committed_epoch)
        return fail("NAND L2P", Status::Corruption);
    const auto &e = nand.nand->front().extent;
    const auto path = dir + "/chunk-" + std::to_string(e.chunk) + ".bin";
    if (!read_xfs(path, payload))
        return fail("XFS after CW", Status::Corruption);
    std::cout << "[PASS] CW + XFS O_DIRECT file=" << path << " ns_lba="
              << e.physical.start_lba << " epoch=" << nand.epoch << std::endl;
    // No GPU publisher or other readers in this exclusive, single-object run.
    if (!put(zero))
        return fail("clear old DRAM", Status::IoError);
    rc = engine.begin_load(object, nand.epoch);
    if (rc != Status::Ok)
        return fail("begin_load/CR", rc);
    L2PEntry loaded{};
    CmdRegionRange dst{};
    if (engine.read_lookup(object, 0, kIoAlign, loaded) != Status::Ok || loaded.nand ||
        !loaded.dram || loaded.dram->size() != 1 || loaded.epoch <= nand.epoch ||
        engine.derive_cmd_address(loaded.dram->front().extent, dst) != Status::Ok ||
        dst.count_4k != 1 || dst.offset_4k != 1026)
        return fail("DRAM L2P", Status::Corruption);
    got.fill(0);
    if (dr(ctx, dst.offset_4k, got.data(), got.size()) != Status::Ok ||
        got != payload || !read_xfs(path, payload))
        return fail("final DRAM/XFS comparison", Status::Corruption);
    std::cout << "[PASS] CR + DR epoch=" << loaded.epoch << '\n'
              << "[PASS] dw/dr/cw/cr + XFS O_DIRECT bytes=4096\n";
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 1)
        return 77;
    std::string_view mode(argv[1]);
    const bool check = mode == "--check";
    uint64_t start{}, size{};
    if ((check ? argc != 4 : argc != 5) ||
        (!check && ((mode != "--probe" && mode != "--roundtrip") ||
                     std::string_view(argv[4]) != "--fresh-exclusive")) ||
        !number(argv[2], start) || !number(argv[3], size)) {
        std::cerr << "usage: kvse_sdk_roundtrip --check|--probe|--roundtrip "
                     "P6_START_512 P6_SIZE_512 [--fresh-exclusive]\n";
        return 2;
    }
    std::vector<UblkDevice> disks;
    if (discover_ublks(disks) == Status::Ok)
        for (const auto &disk : disks)
            if (disk.device == "/dev/ublkb2")
                return run(disk, start, size, mode);
    std::cerr << "[STOP] /dev/ublkb2 not found\n";
    return 1;
}
