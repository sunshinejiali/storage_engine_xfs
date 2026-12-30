#include "sdk_single_cmd.hpp"
#include "kvstore/file_pool.hpp"
#include "xal_demo_options.hpp"
#include <algorithm>
#include <array>
#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

namespace {
using namespace sdk_test;
using Block = std::array<uint8_t, kIoAlign>;

bool xfs_block(const std::string &path, Block &block, bool seed) {
    int fd = ::open(path.c_str(), (seed ? O_WRONLY : O_RDONLY) |
                    O_DIRECT | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    const bool ok = seed ? (::pwrite(fd, block.data(), block.size(), 0) == 4096 &&
                            ::fdatasync(fd) == 0)
                         : ::pread(fd, block.data(), block.size(), 0) == 4096;
    return ::close(fd) == 0 && ok;
}

int run(const UblkDevice &disk, LastPartition dpu, bool write, bool probe) {
    if (!disk.ready() || disk.device != "/dev/ublkb2" || disk.homi.bdf != "0000:03:00.0" ||
        disk.homi.nsid != 1 || disk.homi.homi_id != 1 ||
        disk.mountpoint != "/mnt/nvme-ublk-p6" ||
        disk.layout.dram_partition.device_path != "/dev/ublkb2p5" ||
        disk.layout.nand_partition.device_path != "/dev/ublkb2p6" ||
        !dpu.valid(disk.layout)) {
        std::cerr << "[STOP] unexpected ublk, BDF, mount or DPU geometry " << disk.issue << '\n';
        return 1;
    }
    XalContext ctx;
    if (ctx.open_ublk(disk) != Status::Ok)
        return 1;
    const auto &l = ctx.layout();
    NamespaceRange dram{};
    if (!dpu.valid(l) || l.dram_range(data_block, 1, dram) != Status::Ok)
        return 1;
    std::cout << "DPU effective base (512B)=" << dpu.start + bias
              << " host P6=" << l.nand.base_lba << " DATA_lba=" << dram.start_lba << '\n';
    if (!write) {
        std::cout << "[CHECK] host geometry only. No test writes or firmware commands.\n";
        return 0;
    }
    alignas(4096) Block marker{}, payload{}, readback{}, zero{};
    uint16_t id{};
    if (::getrandom(marker.data(), marker.size(), 0) != 4096 ||
        ::getrandom(payload.data(), payload.size(), 0) != 4096 ||
        ::getrandom(&id, sizeof(id), 0) != 2 || marker == payload ||
        marker == zero || payload == zero)
        return 1;
    std::string dir = ctx.mountpoint() + "/kvse-sdk.XXXXXX";
    if (!::mkdtemp(dir.data()))
        return 1;
    XfsFilePool pool({dir, kIoAlign});
    ChunkId chunk{};
    std::string path;
    if (pool.initialize() != Status::Ok || pool.acquire(kIoAlign, chunk, path) != Status::Ok)
        return 1;
    std::cout << "Keep test file " << path << std::endl;
    if (!xfs_block(path, marker, true))
        return 1;
    XalExtentResolver resolver(ctx);
    XnvmeDeviceIo nand(ctx.device(), l.nand_partition.start_lba, l.nand_partition.lba_count);
    XnvmeDeviceIo cmd(ctx.device(), l.cmd.base_lba, l.cmd.capacity_4k * sectors);
    const char *phase = "XAL lease / extent";
    auto result = resolver.with_file(path, kIoAlign, true, [&](const auto &extents) {
        if (extents.size() != 1 || extents[0].file_offset ||
            extents[0].length_bytes != kIoAlign || extents[0].namespace_lba_count != sectors)
            return Status::Corruption;
        const auto target = extents[0].namespace_lba;
        CmdTransferConfig cfg{};
        uint32_t wire{};
        if (make_cmd_transfer(l, {0, disk.id, disk.homi.nsid}, 0, dram,
                              {target, sectors}, cfg) != Status::Ok ||
            !dpu.translate(l, cfg.nand_lba, wire)) {
            std::cerr << "[STOP] file outside DPU window, ns_lba=" << target << '\n';
            return Status::InvalidArg;
        }
        std::cout << "file ns_lba=" << target << " P6_4k=" << cfg.nand_lba
                  << " SDK_4k=" << wire << std::endl;
        Transport transport(cmd, l, cfg, dpu, id);
        auto nand_matches = [&](const Block &b) {
            readback.fill(0);
            return nand.read(target, sectors, readback.data()) == Status::Ok && readback == b;
        };
        auto dram_matches = [&](const Block &b) {
            readback.fill(0x5a);
            return dr(ctx, data_block, readback.data(), kIoAlign) == Status::Ok && readback == b;
        };
        auto put = [&](const Block &b) {
            return dw(ctx, data_block, b.data(), kIoAlign) == Status::Ok && dram_matches(b);
        };
        phase = "verify XFS marker via namespace / initialize DRAM";
        if (!nand_matches(marker) || !put(zero))
            return Status::IoError;
        phase = "cr probe (cw blocked)";
        auto rc = cr(transport, cfg);
        if (rc != Status::Ok)
            return rc;
        if (!dram_matches(marker))
            return Status::VersionMismatch;
        std::cout << "[PASS] cr probe matched fresh XFS marker\n";
        if (probe)
            return Status::Ok;
        phase = "dw/dr payload";
        if (!put(payload))
            return Status::IoError;
        std::cout << "[PASS] dw/dr payload\n";
        phase = "cw / independent NAND read";
        cfg.slot = 1;
        rc = cw(transport, cfg);
        if (rc != Status::Ok)
            return rc;
        if (!nand_matches(payload))
            return Status::VersionMismatch;
        std::cout << "[PASS] cw and NAND readback\n";
        phase = "clear DRAM and verify zero";
        if (!put(zero))
            return Status::IoError;
        phase = "cr / dr payload";
        cfg.slot = 2;
        rc = cr(transport, cfg);
        if (rc != Status::Ok)
            return rc;
        if (!dram_matches(payload))
            return Status::VersionMismatch;
        std::cout << "[PASS] cr and dr after clear\n";
        phase = "XAL lease release";
        return Status::Ok;
    });
    if (result != Status::Ok) {
        std::cerr << "[STOP] " << phase << " status=" << static_cast<int>(result)
                  << " (8=timeout). Keep file, DATA and slots reserved. Check DPU before reuse.\n";
        return 1;
    }
    readback.fill(0);
    if (!xfs_block(path, readback, false) || readback != (probe ? marker : payload)) {
        std::cerr << "[FAIL] independent XFS O_DIRECT readback\n";
        return 1;
    }
    std::cout << (probe ? "[PROBE ONLY] cr verified; no cw issued\n"
                        : "[PASS] dw/dr/cw/cr + XFS O_DIRECT bytes=4096\n");
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 1)
        return 77;
    std::string_view mode(argv[1]);
    const bool check = mode == "--check";
    LastPartition dpu{};
    if ((check ? argc != 4 : argc != 5) ||
        (!check && ((mode != "--probe" && mode != "--roundtrip") ||
                     std::string_view(argv[4]) != "--fresh-exclusive")) ||
        !demo::number(argv[2], dpu.start) || !demo::number(argv[3], dpu.size)) {
        std::cerr << "usage: kvse_sdk_roundtrip --check|--probe|--roundtrip "
                     "DPU_LAST_START_512 DPU_LAST_SIZE_512 [--fresh-exclusive]\n";
        return 2;
    }
    std::vector<UblkDevice> disks;
    if (discover_ublks(disks) == Status::Ok)
        for (const auto &disk : disks)
            if (disk.device == "/dev/ublkb2")
                return run(disk, dpu, !check, mode == "--probe");
    std::cerr << "[STOP] /dev/ublkb2 missing\n";
    return 1;
}
