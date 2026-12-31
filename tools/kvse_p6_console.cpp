// Isolate the existing dram_disk console path from host CMD-page delivery.
// Run only on the dedicated test namespace. No writes to P5 or SDK changes.
#include "kvstore/data_movement.hpp"
#include "kvstore/file_pool.hpp"
#include "include/sdk_test_target.hpp"
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <string_view>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace kvse;
using Page = std::array<uint32_t, 1024>;
static_assert(sizeof(Page) == 4096 && std::endian::native == std::endian::little);
constexpr unsigned scratch = 1026;
constexpr unsigned long long dcma = 0xa0000000ULL + scratch * sizeof(Page);

bool sample(const std::string &line, const Page &page, size_t first) {
    const auto at = line.find("]:");
    if (at == std::string::npos) return false;
    std::istringstream in(line.substr(at + 2));
    for (size_t i = first; i < first + 8; ++i) {
        uint32_t got{};
        if (!(in >> std::hex >> got) || got != page[i]) return false;
    }
    return true;
}

// Paste only the output of one phase. A wrong device/offset or a stale
// sample blocks the next phase. The console includes only the ends of a page.
bool confirm(std::istream &in, const Page &expected, uint64_t offset, bool write) {
    bool address = false, completed = false, head = false, tail = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "done") return address && completed && (write || (head && tail));
        if (line == "stop") return false;
        auto pos = line.find("dev_name:");
        if (pos != std::string::npos) {
            unsigned long long phys{}, off{};
            unsigned bytes{}, flag{};
            // Some builds print a separate debug device line before the full record.
            if (line.find("paddr:", pos) == std::string::npos) continue;
            auto record = std::string_view(line).substr(pos + sizeof("dev_name:") - 1);
            const auto start = record.find_first_not_of(" \t");
            if (start == std::string_view::npos) return false;
            record.remove_prefix(start);
            if (record.starts_with("/dev/")) record.remove_prefix(5);
            if (address || std::sscanf(record.data(),
                    "nvme0n1p6, paddr: %llx, nofst: %llx, size: %x, flag: %x",
                    &phys, &off, &bytes, &flag) != 4 ||
                phys != dcma || off != offset || bytes != sizeof(Page) || flag != unsigned(write)) {
                std::cerr << "[STOP] Unexpected device, paddr, nofst, size or direction.\n";
                return false;
            }
            address = true;
        }
        pos = line.find(write ? "[w] ret:" : "[r] ret:");
        if (pos != std::string::npos) {
            int rc{}, rsp{};
            if (!address || completed ||
                std::sscanf(line.c_str() + pos + 3, " ret: %d, rsp_stu: %d", &rc, &rsp) != 2 ||
                rc != 0 || rsp != 1) return false;
            completed = true;
        }
        if (write) continue;
        if (line.find("start[") != std::string::npos) {
            if (!completed || head || !sample(line, expected, 0)) return false;
            head = true;
        }
        if (line.find("end[") != std::string::npos) {
            if (!head || tail || !sample(line, expected, expected.size() - 8)) return false;
            tail = true;
        }
    }
    return false;
}

bool file_matches(const std::string &path, const Page &expected) {
    alignas(4096) Page readback{};
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECT | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    const auto n = ::pread(fd, readback.data(), sizeof(Page), 0);
    return ::close(fd) == 0 && n == ssize_t(sizeof(Page)) && readback == expected;
}

int run(const UblkDevice &d) {
    const auto &p = d.layout.nand_partition;
    if (!d.ready() || !sdk_test_target(d.homi.bdf, false) || d.homi.nsid != 1 || d.homi.homi_id != 1 ||
        d.mountpoint != "/mnt/nvme-ublk-p6" || p.device_path != "/dev/ublkb2p6" ||
        p.start_lba != 60979200 || p.lba_count != 1012760576 || p.lba_bytes != 512 ||
        !d.layout.valid_nand_region() || d.layout.dram.base_lba != 54827008)
        return 1;
    XalContext ctx;
    if (ctx.open_ublk(d) != Status::Ok) return 1;
    std::string root = ctx.mountpoint() + "/kvse-console.XXXXXX";
    if (!::mkdtemp(root.data())) return 1;
    struct stat st{}, mount{};
    if (::stat(root.c_str(), &st) || ::stat(ctx.mountpoint().c_str(), &mount) ||
        st.st_dev != mount.st_dev) return 1;
    XfsFilePool pool({root, sizeof(Page)});
    std::string path;
    ChunkId id{};
    if (pool.initialize() != Status::Ok || pool.acquire(sizeof(Page), id, path) != Status::Ok)
        return 1;
    std::cout << "Keep " << path << std::endl;
    XalExtentResolver resolver(ctx);
    const auto &nand = d.layout.nand;
    XnvmeDeviceIo io(ctx.device(), nand.base_lba, nand.capacity_4k * (kIoAlign / p.lba_bytes));
    Page marker{}, got{}, zero{};
    if (::getrandom(marker.data(), sizeof(Page), 0) != ssize_t(sizeof(Page)) || marker == zero ||
        dw(resolver, io, path, 0, marker.data(), sizeof(Page)) != Status::Ok ||
        dr(resolver, io, path, 0, got.data(), sizeof(Page)) != Status::Ok ||
        got != marker || !file_matches(path, marker)) return 1;
    std::cout << "[PASS] P6 dw/dr + XFS 4096 bytes\n";
    // Keep this exclusive lease across both console commands. Never offer a
    // fixed CW address. The same physical block must pass the CR challenge.
    auto rc = resolver.with_file(path, sizeof(Page), true, [&](const auto &extents) {
        if (extents.size() != 1 || extents[0].namespace_lba_count != 8)
            return Status::Corruption;
        const auto lba = extents[0].namespace_lba;
        CmdRegionRange range{};
        if (!derive_cmd_region_range({lba, 8}, nand, p.lba_bytes, range) ||
            range.offset_4k > UINT32_MAX) return Status::Corruption;
        const auto block = range.offset_4k;
        const auto offset = (lba - p.start_lba) * p.lba_bytes;
        auto matches = [&](const Page &want) {
            return io.read(lba, 8, got.data()) == Status::Ok && got == want;
        };
        if (!matches(marker)) return Status::IoError;
        std::cout << "Expected nvme0n1p6 nofst=0x" << std::hex << offset
                  << " paddr=0x" << dcma << std::dec
                  << "\nCOM5 (one command at a time, wait for [r] before dr)\n"
                  << "cr " << scratch << ' ' << block << " 1\ndr " << scratch << " 1\n"
                  << "Paste dev_name, [r] ret, start and end lines here, then type done.\n"
                  << std::flush;
        if (!confirm(std::cin, marker, offset, false)) return Status::Corruption;
        Page host{};
        if (dr(ctx, scratch, host.data(), sizeof(Page)) != Status::Ok) return Status::IoError;
        std::cout << "[INFO] P5 host read vs DCMA marker: "
                  << (host == marker ? "MATCH" : "DIFFERENT") << std::endl;
        // Erase only the new file's block. A no-op CW must fail the final check.
        if (!matches(marker) || io.write(lba, 8, zero.data()) != Status::Ok ||
            io.flush() != Status::Ok || !matches(zero)) return Status::IoError;
        std::cout << "[PASS] CR samples + P6 cleared\nCOM5 (only while this process waits)\n"
                  << "cw " << scratch << ' ' << block << " 1\n"
                  << "Paste dev_name and [w] ret lines here, then type done.\n" << std::flush;
        if (!confirm(std::cin, marker, offset, true)) return Status::Corruption;
        if (io.flush() != Status::Ok || !matches(marker)) return Status::IoError;
        return Status::Ok;
    });
    if (rc != Status::Ok || !file_matches(path, marker)) return 1;
    std::cout << "[PASS] COM5 CR/CW + P6 uPCIe and XFS O_DIRECT 4096 bytes. Host CMD untested.\n";
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 2 || std::string_view(argv[1]) != "--exclusive-dcma-1026" ||
        !::isatty(STDIN_FILENO)) {
        std::cerr << "Interactive only. Reserve DCMA block 1026 and use --exclusive-dcma-1026\n";
        return 2;
    }
    std::vector<kvse::UblkDevice> disks;
    if (kvse::discover_ublks(disks) == kvse::Status::Ok) {
        for (const auto &disk : disks) {
            if (disk.device == "/dev/ublkb2" && run(disk) == 0) return 0;
        }
    }
    std::cerr << "[STOP] Check device, lease, console log and data. Keep the file. "
                 "Never reuse a printed CW command.\n";
    return 1;
}
