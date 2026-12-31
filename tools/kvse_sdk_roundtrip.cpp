#include "kvstore/data_movement.hpp"
#include "kvstore/storage_engine.hpp"
#include "include/sdk_test_target.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <optional>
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
              << ". If CMD completion is uncertain, keep files, DATA and slots reserved.\n";
    return 1;
}

template<size_t N>
bool read_xfs(const std::string &path, const std::array<uint8_t, N> &expected, int flags = 0) {
    alignas(4096) std::array<uint8_t, N> got{};
    int fd = ::open(path.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC | O_NOFOLLOW | flags);
    if (fd < 0) {
        std::perror("[XFS] open O_DIRECT");
        return false;
    }
    const auto n = ::pread(fd, got.data(), got.size(), 0);
    if (n < 0)
        std::perror("[XFS] pread O_DIRECT");
    else if (n != ssize_t(got.size()))
        std::cerr << "[XFS] short read bytes=" << n << '\n';
    if (::close(fd)) {
        std::perror("[XFS] close");
        return false;
    }
    return n == ssize_t(got.size()) && got == expected;
}

template<bool Sequence>
int roundtrip(XalContext &, StorageEngine &, const DiskKey &, const std::string &, ChunkId);

// Verify the two independent data paths before posting anything to firmware.
// The NAND scratch file belongs to a separate pool and never backs the CW/CR object.
int direct_io(const XalContext &ctx, const std::string &dir) {
    constexpr size_t bytes = 2 * kIoAlign;
    std::array<uint8_t, bytes> payload{}, got{};
    if (::getrandom(payload.data(), bytes, 0) != ssize_t(bytes))
        return fail("direct pattern", Status::IoError);
    payload[0] = 0x35;
    payload[kIoAlign] = 0xca;

    auto resolver = std::make_shared<XalExtentResolver>(ctx);
    XfsFilePool pool({dir + "/direct", bytes}, ctx.layout(), resolver);
    std::string path;
    ChunkId file{};
    auto rc = pool.initialize();
    if (rc == Status::Ok)
        rc = pool.acquire(bytes, file, path);
    if (rc != Status::Ok)
        return fail("allocate private NAND file", rc);
    const auto &region = ctx.layout().nand;
    XnvmeDeviceIo io(ctx.device(), region.base_lba,
                     region.capacity_4k * (kIoAlign / ctx.partition().lba_bytes));
    rc = dw(*resolver, io, path, 0, payload.data(), bytes);
    if (rc == Status::Ok)
        rc = dr(*resolver, io, path, 0, got.data(), bytes);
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

// Inspect the last failed probe without creating a pool, submitting a CMD,
// clearing a slot or turning a late observation into a successful transfer.
int inspect_probe(const XalContext &ctx, std::string_view suffix, uint64_t tag,
                  std::optional<uint64_t> nand) {
    const auto &l = ctx.layout();
    constexpr auto scratch = NamespaceLayout::cmd_slots;
    ChunkId chunk = 1; // Accept pre-fix logs and command lines.
    const auto sep = suffix.find(':');
    if (sep != std::string_view::npos) {
        if (!number(suffix.substr(sep + 1), chunk) || !chunk || chunk > UINT32_MAX)
            return fail("invalid probe chunk", Status::InvalidArg);
        suffix = suffix.substr(0, sep);
    }
    if (suffix.size() != 6 || !std::all_of(suffix.begin(), suffix.end(),
            [](unsigned char c) { return std::isalnum(c); }) ||
        tag > UINT16_MAX || (nand && (*nand >= l.nand.capacity_4k || *nand > UINT32_MAX)))
        return fail("invalid probe arguments", Status::InvalidArg);
    const auto dir = ctx.mountpoint() + "/kvse-sdk." + std::string(suffix);
    const auto path = dir + "/chunk-" + std::to_string(chunk) + ".bin";
    std::error_code ec;
    if (std::filesystem::canonical(path, ec) != path || ec)
        return fail("missing or redirected probe file", Status::InvalidArg);
    const auto scale = static_cast<uint32_t>(kIoAlign / l.dram_partition.lba_bytes);
    XalExtentResolver resolver(ctx);
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec || bytes != kChunkBytes)
        return fail("unexpected probe chunk size", Status::VersionMismatch);
    XnvmeDeviceIo ni(ctx.device(), l.nand.base_lba, l.nand.capacity_4k * scale);
    std::array<uint8_t, kIoAlign> marker{}, dest{}, zero{};
    // Pin the current mapping for the raw read. With no POST there is no
    // historical address, tag or expected reply that could be reconstructed.
    const char *phase = "read-only XAL lease";
    auto rc = resolver.with_file(path, bytes, false, [&](const auto &extents) {
        phase = "probe extent";
        if (extents.empty() || extents.front().file_offset ||
            extents.front().namespace_lba_count < scale)
            return Status::Corruption;
        const auto lba = extents.front().namespace_lba;
        std::cout << "[INSPECT] marker_lba=" << lba << " NAND_base_lba=" << l.nand.base_lba
                  << " post_in_log=" << nand.has_value() << std::endl;
        CmdRegionRange region{};
        phase = "probe outside usable NAND (+4 MiB)";
        if (!derive_cmd_region_range({lba, scale}, l.nand, l.nand_partition.lba_bytes, region))
            return Status::InvalidArg;
        phase = "probe extent changed";
        if (nand && region.offset_4k != *nand)
            return Status::VersionMismatch;
        phase = "probe NAND read";
        auto st = ni.read(lba, scale, marker.data());
        if (st == Status::Ok)
            phase = "read-only XAL release";
        return st;
    });
    if (rc != Status::Ok)
        return fail(phase, rc);
    if (marker == zero)
        return fail("probe NAND is all zero", Status::Corruption);
    if (!read_xfs(path, marker, O_NOATIME))
        return fail("probe NAND vs XFS O_DIRECT", Status::Corruption);
    if (!nand) {
        rc = dr(ctx, scratch, dest.data(), dest.size());
        if (rc != Status::Ok)
            return fail("probe DRAM read", rc);
        std::cout << "[INSPECT] NAND=XFS nonzero bytes=" << kIoAlign << " DATA[" << scratch << "]="
                  << (dest == zero ? "zero" : dest == marker ? "marker" : "different")
                  << " snapshot only, CR unverified\n";
        return 0;
    }

    DramPage expected{}, cmd{};
    expected.pkt_id = static_cast<uint16_t>(tag);
    expected.page_use = dram_page_to_dev;
    expected.pkt_sum = 1;
    auto &p = expected.packets[0];
    p.pkt_type = dram_cmd_read;
    p.dram_lba = scratch;
    p.nand_lba = static_cast<uint32_t>(*nand);
    p.lba_size = 1;
    expected.page_crc = page_crc32(expected);
    XnvmeDeviceIo ci(ctx.device(), l.cmd.base_lba, l.cmd.capacity_4k * scale);
    std::vector<DramPage> ring(scratch);
    if (ci.read(l.cmd.base_lba, scale, &cmd) != Status::Ok ||
        dr(ctx, 0, ring.data(), scratch * kIoAlign) != Status::Ok ||
        dr(ctx, scratch, dest.data(), dest.size()) != Status::Ok)
        return fail("read CMD or DATA", Status::IoError);
    auto describe = [&](const char *area, size_t index, const DramPage &page) {
        auto copy = page;
        copy.page_use = dram_page_to_dev;
        copy.packets[0].rsp_stu = dram_rsp_unuse;
        copy.page_crc = expected.page_crc;
        constexpr auto active = offsetof(DramPage, packets) + sizeof(DramPacket);
        const bool fields = !std::memcmp(&copy, &expected, active);
        std::cout << "[INSPECT] " << area << "[" << index << "] id=" << page.pkt_id
                  << " step=" << unsigned(page.page_use) << " rsp=" << unsigned(page.packets[0].rsp_stu)
                  << " fields_match=" << fields << " echo_crc=" << (page.page_crc == expected.page_crc)
                  << " computed_crc=" << (page.page_crc == page_crc32(page))
                  << " exact_echo=" << !std::memcmp(&page, &expected, sizeof(page)) << '\n';
    };
    std::cout << "[INSPECT] NSID=" << xnvme_dev_get_nsid(ctx.device())
              << std::hex << " CMD_ns_lba=0x" << l.cmd.base_lba
              << " DATA_ns_lba=0x" << l.dram.base_lba
              << " CMD_ns_4k=0x" << l.cmd.base_lba / scale
              << " DATA_ns_4k=0x" << l.dram.base_lba / scale
              << " NAND_partition_bytes=0x" << (*nand + NamespaceLayout::nand_reserved_4k) * kIoAlign
              << std::dec << '\n';
    describe("CMD", 0, cmd);
    size_t matches = 0;
    for (size_t i = 0; i < ring.size(); ++i) {
        const bool hit = ring[i].pkt_id == tag && ring[i].pkt_sum == 1;
        if (!i || hit)
            describe("DATA", i, ring[i]);
        if (hit)
            ++matches;
        if (!std::memcmp(&ring[i], marker.data(), marker.size()))
            std::cout << "[INSPECT] marker unexpectedly present in DATA[" << i << "]\n";
    }
    if (!matches && dest == zero && !std::memcmp(&cmd, &expected, sizeof(cmd)))
        std::cout << "[INSPECT] request echo only, no matching DCMA reply or marker. "
                     "Check firmware CMD routing and completion visibility. Do not resubmit.\n";
    std::cout << "[INSPECT] ring_tag_hits=" << matches << " DATA[" << scratch << "]="
              << (dest == marker ? "marker" : dest == zero ? "zero" : "different")
              << " snapshot only, queue state not reset\n";
    return 0;
}

int run(const UblkDevice &disk, uint64_t start, uint64_t size, std::string_view mode,
        std::string_view suffix, uint64_t tag, std::optional<uint64_t> nand, std::string_view dedicated) {
    if (!sdk_test_target(disk, mode == "--check" || mode == "--inspect", dedicated))
        return 1;
    if (disk.layout.nand_partition.start_lba != start || disk.layout.nand_partition.lba_count != size) {
        std::cerr << "[STOP] NAND start or size differs from command line\n";
        return 1;
    }
    XalContext ctx;
    auto rc = ctx.open_ublk(disk);
    if (rc != Status::Ok)
        return fail("open_ublk", rc);
    std::cout << "[NAND] start_lba=" << start << " size=" << size
              << " reserved_4k=" << NamespaceLayout::nand_reserved_4k
              << " NAND_base_lba=" << disk.layout.nand.base_lba << std::endl;
    if (mode == "--inspect")
        return inspect_probe(ctx, suffix, tag, nand);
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
    ChunkId probe_chunk{};
    rc = engine.start_cmd_session(key, &probe_chunk);
    if (rc != Status::Ok)
        return fail("CR probe, CW blocked", rc);
    std::cout << "[PASS] NAND CR marker verified" << std::endl;
    if (mode == "--probe")
        return 0;

    if (mode == "--sequence")
        return roundtrip<true>(ctx, engine, key, dir, probe_chunk);
    return roundtrip<false>(ctx, engine, key, dir, probe_chunk);
}

template<bool Sequence>
int roundtrip(XalContext &ctx, StorageEngine &engine, const DiskKey &key, const std::string &dir,
              ChunkId probe_chunk) {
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

        // Only the released CR marker chunk is reusable in this fresh pool.
        // Require a single 8 KiB prefix so CW and CR each use one packet.
        std::vector<PhysicalExtent> prefix;
        XalExtentResolver resolver(ctx);
        st = resolver.resolve_prefix(dir + "/chunk-" + std::to_string(probe_chunk) + ".bin",
                                     bytes, prefix);
        if (st != Status::Ok)
            return fail("resolve NAND test file", st);
        CmdRegionRange file{};
        if (prefix.size() != 1 || prefix.front().file_offset != 0 ||
            !derive_cmd_region_range({prefix[0].namespace_lba, prefix[0].namespace_lba_count},
                                     ctx.layout().nand, ctx.partition().lba_bytes, file) ||
            file.count_4k != blocks)
            return fail("need contiguous private NAND extent", Status::Corruption);
        planned_lba = prefix[0].namespace_lba;
        std::cout << "[MAP] logical DATA 0 -> " << base << ", DATA 6 -> " << base + destination
                  << ", file 0 -> NAND block " << file.offset_4k
                  << ", partition block " << NamespaceLayout::nand_reserved_4k + file.offset_4k << std::endl;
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
        if (e.chunk != probe_chunk || e.physical.start_lba != planned_lba ||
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
    const bool inspect = mode == "--inspect";
    std::string_view dedicated;
    if (mode == "--sequence" && argc == 7 && std::string_view(argv[5]) == "--dedicated-dram" &&
        argv[6][0] != '\0') {
        dedicated = argv[6];
        argc -= 2;
    }
    uint64_t start{}, size{}, tag{}, nand{};
    const bool posted = inspect && argc == 7;
    if (argc != (posted ? 7 : check ? 4 : 5) ||
        !number(argv[2], start) || !number(argv[3], size) ||
        (posted && (!number(argv[5], tag) || !number(argv[6], nand))) ||
        (!check && !inspect &&
         ((mode != "--probe" && mode != "--roundtrip" && mode != "--sequence") ||
          std::string_view(argv[4]) != "--fresh-exclusive"))) {
        std::cerr << "usage: kvse_sdk_roundtrip --check|--probe|--roundtrip|--sequence "
                     "NAND_START_512 NAND_SIZE_512 [--fresh-exclusive]\n"
                     "       --sequence alone accepts an additional --dedicated-dram DEVICE@START_512\n"
                     "       kvse_sdk_roundtrip --inspect NAND_START_512 NAND_SIZE_512 POOL_SUFFIX[:CHUNK] [ID NAND_4K]\n";
        return 2;
    }
    std::vector<UblkDevice> disks;
    if (discover_ublks(disks) == Status::Ok)
        for (const auto &disk : disks)
            if (disk.device == "/dev/ublkb2")
                return run(disk, start, size, mode, inspect ? argv[4] : "", tag,
                           posted ? std::optional{nand} : std::nullopt, dedicated);
    std::cerr << "[STOP] /dev/ublkb2 not found\n";
    return 1;
}
