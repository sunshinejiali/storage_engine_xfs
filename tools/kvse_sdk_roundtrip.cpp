#include "kvstore/data_movement.hpp"
#include "kvstore/storage_engine.hpp"
#include "include/sdk_test_target.hpp"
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

template<size_t N>
bool read_xfs(const std::string &path, const std::array<uint8_t, N> &expected) {
    alignas(4096) std::array<uint8_t, N> got{};
    int fd = ::open(path.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    const auto n = ::pread(fd, got.data(), got.size(), 0);
    return ::close(fd) == 0 && n == ssize_t(got.size()) && got == expected;
}

template<bool Sequence>
int roundtrip(XalContext &, StorageEngine &, const DiskKey &, const std::string &);

// Verify the two independent data paths before posting anything to firmware.
// The P6 scratch file belongs to a separate pool and never backs the CW/CR object.
int direct_io(const XalContext &ctx, const std::string &dir) {
    constexpr size_t bytes = 2 * kIoAlign;
    std::array<uint8_t, bytes> payload{}, got{};
    if (::getrandom(payload.data(), bytes, 0) != ssize_t(bytes))
        return fail("direct pattern", Status::IoError);
    payload[0] = 0x35;
    payload[kIoAlign] = 0xca;

    XfsFilePool pool({dir + "/direct", bytes});
    std::string path;
    ChunkId file{};
    auto rc = pool.initialize();
    if (rc == Status::Ok)
        rc = pool.acquire(bytes, file, path);
    if (rc != Status::Ok)
        return fail("allocate private NAND file", rc);
    const auto &region = ctx.layout().nand;
    XalExtentResolver resolver(ctx);
    XnvmeDeviceIo io(ctx.device(), region.base_lba,
                     region.capacity_4k * (kIoAlign / ctx.partition().lba_bytes));
    rc = dw(resolver, io, path, 0, payload.data(), bytes);
    if (rc == Status::Ok)
        rc = dr(resolver, io, path, 0, got.data(), bytes);
    if (rc != Status::Ok)
        return fail("direct NAND dw/dr", rc);
    if (got != payload || !read_xfs(path, payload))
        return fail("NAND vs XFS", Status::Corruption);
    std::cout << "[PASS] NAND dw/dr + XFS O_DIRECT bytes=" << bytes << std::endl;

    // Reserve through DATA[1032] before starting the CMD session. Leave a
    // different pattern in the eventual CR destination to expose stale data.
    constexpr uint64_t dest = NamespaceLayout::cmd_slots + 1 + 6;
    ChunkId reservation{};
    auto &dram = *ctx.dram_pool();
    std::string unused;
    rc = dram.acquire(dest * kIoAlign + bytes, reservation, unused);
    if (rc != Status::Ok)
        return fail("direct DRAM reservation", rc);
    if (reservation != 1) {
        (void)dram.release(reservation);
        return fail("DRAM already in use", Status::Busy);
    }
    for (auto &b : payload) b ^= 0xff;
    got.fill(0);
    rc = dw(ctx, dest, payload.data(), bytes);
    if (rc == Status::Ok)
        rc = dr(ctx, dest, got.data(), bytes);
    if (rc != Status::Ok)
        return fail("direct DRAM dw/dr", rc);
    if (got != payload)
        return fail("direct DRAM comparison", Status::Corruption);
    rc = dram.release(reservation);
    if (rc != Status::Ok)
        return fail("release direct DRAM reservation", rc);
    std::cout << "[PASS] DRAM dw/dr bytes=" << bytes << " DATA=" << dest << std::endl;
    return 0;
}

int run(const UblkDevice &disk, uint64_t start, uint64_t size, std::string_view mode) {
    if (!sdk_test_target(disk) || disk.layout.nand_partition.start_lba != start ||
        disk.layout.nand_partition.lba_count != size) {
        std::cerr << "[STOP] ublk2 / BDF / P5 / P6 geometry mismatch " << disk.issue << '\n';
        return 1;
    }
    XalContext ctx;
    auto rc = ctx.open_ublk(disk);
    if (rc != Status::Ok)
        return fail("open_ublk", rc);
    std::cout << "[P6] start_lba=" << start << " size=" << size
              << " reserved_4k=" << NamespaceLayout::nand_reserved_4k
              << " NAND_base_lba=" << disk.layout.nand.base_lba << std::endl;
    if (mode == "--check")
        return 0;
    std::string dir = ctx.mountpoint() + "/kvse-sdk.XXXXXX";
    if (!::mkdtemp(dir.data()))
        return fail("mkdtemp", Status::IoError);
    std::cout << "Keep engine pool " << dir << std::endl;
    if (mode == "--sequence" && direct_io(ctx, dir))
        return 1;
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

    if (mode == "--sequence")
        return roundtrip<true>(ctx, engine, key, dir);
    return roundtrip<false>(ctx, engine, key, dir);
}

template<bool Sequence>
int roundtrip(XalContext &ctx, StorageEngine &engine, const DiskKey &key, const std::string &dir) {
    constexpr ObjectId object = 1;
    constexpr size_t blocks = Sequence ? 2 : 1;
    constexpr size_t bytes = blocks * kIoAlign;
    // DATA [0,1024) is guarded by the engine. Block 1024 is the CR probe.
    constexpr uint64_t base = NamespaceLayout::cmd_slots + 1;
    constexpr uint64_t destination = Sequence ? 6 : 1;
    using Block = std::array<uint8_t, bytes>;
    Block payload{}, zero{}, got{};
    if (::getrandom(payload.data(), payload.size(), 0) != ssize_t(payload.size()) || payload == zero)
        return fail("getrandom", Status::IoError);
    if constexpr (Sequence) {
        // Different first bytes expose a swap even in a short diagnostic dump.
        payload[0] = 0xa1;
        payload[kIoAlign] = 0xb2;
    }
    const auto plan = engine.begin_assembly({object, bytes, TargetMedia::DramData, 1});
    if (plan.status != Status::Ok)
        return fail("begin_assembly", plan.status);
    CmdRegionRange src{};
    if (plan.extents.size() != 1 || plan.extents[0].disk != key ||
        !derive_cmd_region_range({plan.extents[0].namespace_lba, plan.extents[0].lba_count},
                                 ctx.layout().dram, ctx.partition().lba_bytes, src) ||
        src.count_4k != blocks || src.offset_4k != base)
        return fail("DRAM reservation", Status::Corruption);
    ChunkId gap{};
    uint64_t planned_lba{};
    if constexpr (Sequence) {
        // Hold logical blocks [2,6) without writing them. First-fit allocation
        // for begin_load will then return [6,8), with [0,2) still retired.
        std::string unused;
        auto st = ctx.dram_pool()->acquire((destination - blocks) * kIoAlign, gap, unused);
        if (st != Status::Ok)
            return fail("reserve gap", st);
        if (gap != base + blocks + 1) // DramPool IDs are one-based
            return fail("gap placement", Status::Corruption);

        // The fresh pool contains only the released CR marker chunk.
        // Require a single 8 KiB prefix so CW and CR each use one packet.
        std::vector<PhysicalExtent> prefix;
        XalExtentResolver resolver(ctx);
        st = resolver.resolve_prefix(dir + "/chunk-1.bin", bytes, prefix);
        if (st != Status::Ok)
            return fail("resolve P6 test file", st);
        CmdRegionRange file{};
        if (prefix.size() != 1 || prefix.front().file_offset != 0 ||
            !derive_cmd_region_range({prefix[0].namespace_lba, prefix[0].namespace_lba_count},
                                     ctx.layout().nand, ctx.partition().lba_bytes, file) ||
            file.count_4k != blocks)
            return fail("need contiguous private P6 extent", Status::Corruption);
        planned_lba = prefix[0].namespace_lba;
        std::cout << "[MAP] logical DATA 0 -> " << base << ", DATA 6 -> " << base + destination
                  << ", file 0 -> NAND block " << file.offset_4k
                  << ", P6 block " << NamespaceLayout::nand_reserved_4k + file.offset_4k << std::endl;
    }
    auto put = [&](const Block &b) {
        if constexpr (Sequence)
            std::cout << "[1/5] dw 0 2" << std::endl;
        auto st = dw(ctx, src.offset_4k, b.data(), b.size());
        if (st != Status::Ok)
            return st;
        if constexpr (Sequence)
            std::cout << "[2/5] dr 0 2" << std::endl;
        got.fill(0x5a);
        st = dr(ctx, src.offset_4k, got.data(), got.size());
        if (st != Status::Ok)
            return st;
        return got == b ? Status::Ok : Status::Corruption;
    };
    auto rc = put(payload);
    if (rc != Status::Ok) {
        (void)engine.object_write_done({plan.assembly_id, WriteResult::Failed, WriteError::DeviceError});
        return fail("dw/dr", rc);
    }
    auto done = engine.object_write_done({plan.assembly_id, WriteResult::Success, WriteError::None});
    if (done.status != Status::Ok || !done.committed_epoch)
        return fail("commit DRAM", done.status);
    std::cout << "[PASS] dw/dr epoch=" << *done.committed_epoch << std::endl;
    if constexpr (Sequence)
        std::cout << "[3/5] cw 0 0 2" << std::endl;
    rc = engine.begin_offload(object, *done.committed_epoch);
    if (rc != Status::Ok)
        return fail("begin_offload/CW", rc);
    L2PEntry nand{};
    if (engine.read_lookup(object, 0, bytes, nand) != Status::Ok || !nand.nand ||
        nand.dram || nand.nand->size() != 1 || nand.epoch <= *done.committed_epoch)
        return fail("NAND L2P", Status::Corruption);
    const auto &e = nand.nand->front().extent;
    if constexpr (Sequence) {
        if (e.chunk != 1 || e.physical.start_lba != planned_lba ||
            nand.nand->front().valid_bytes != bytes)
            return fail("unexpected NAND mapping", Status::VersionMismatch);
    }
    const auto path = dir + "/chunk-" + std::to_string(e.chunk) + ".bin";
    if (!read_xfs(path, payload))
        return fail("XFS after CW", Status::Corruption);
    std::cout << "[PASS] CW + XFS O_DIRECT file=" << path << " ns_lba="
              << e.physical.start_lba << " epoch=" << nand.epoch << std::endl;
    if constexpr (Sequence) {
        std::cout << "[4/5] cr 6 0 2" << std::endl;
    } else {
        // Preserve the original single-block diagnostic.
        rc = put(zero);
        if (rc != Status::Ok)
            return fail("clear old DRAM", rc);
    }
    rc = engine.begin_load(object, nand.epoch);
    if (rc != Status::Ok)
        return fail("begin_load/CR", rc);
    L2PEntry loaded{};
    CmdRegionRange dst{};
    if (engine.read_lookup(object, 0, bytes, loaded) != Status::Ok || loaded.nand ||
        !loaded.dram || loaded.dram->size() != 1 || loaded.epoch <= nand.epoch ||
        engine.derive_cmd_address(loaded.dram->front().extent, dst) != Status::Ok ||
        dst.count_4k != blocks || dst.offset_4k != base + destination)
        return fail("DRAM L2P", Status::Corruption);
    if constexpr (Sequence)
        std::cout << "[5/5] dr 6 2" << std::endl;
    got.fill(0);
    rc = dr(ctx, dst.offset_4k, got.data(), got.size());
    if (rc != Status::Ok)
        return fail("final dr", rc);
    if (got != payload || !read_xfs(path, payload))
        return fail("final DRAM/XFS comparison", Status::Corruption);
    if constexpr (Sequence) {
        rc = ctx.dram_pool()->release(gap);
        if (rc != Status::Ok)
            return fail("release gap", rc);
    }
    if constexpr (Sequence)
        std::cout << "[PASS] DRAM -> NAND -> DRAM, L2P epochs " << *done.committed_epoch
                  << " -> " << nand.epoch << " -> " << loaded.epoch << std::endl;
    std::cout << "[PASS] CR + DR epoch=" << loaded.epoch << '\n'
              << "[PASS] dw/dr/cw/cr + XFS O_DIRECT bytes=" << bytes << "\n";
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
        (!check && ((mode != "--probe" && mode != "--roundtrip" && mode != "--sequence") ||
                     std::string_view(argv[4]) != "--fresh-exclusive")) ||
        !number(argv[2], start) || !number(argv[3], size)) {
        std::cerr << "usage: kvse_sdk_roundtrip --check|--probe|--roundtrip|--sequence "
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
