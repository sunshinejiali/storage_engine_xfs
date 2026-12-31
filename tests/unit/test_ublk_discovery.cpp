#include "check.hpp"
#include "temp_dir.hpp"
#include "kvstore/ublk_discovery_internal.hpp"
#include "kvstore/storage_engine.hpp"
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace kvse;
namespace fs = std::filesystem;

static std::string fake_number(const fs::path &file) {
    std::string number;
    if (!fs::is_symlink(file))
        std::ifstream(file) >> number;
    return number;
}

static void disk(const fs::path &root, std::string name, int unit, int minor, int d, int n) {
    auto sys = root / "sys/class/block" / name;
    fs::create_directories(sys / "queue");
    std::ofstream(sys / "queue/logical_block_size") << unit;
    std::ofstream(sys / "size") << 20000000;
    auto node = [&](fs::path dir, int id) {
        std::ofstream(dir / "dev") << "259:" << id;
        std::ofstream(root / "dev" / dir.filename()) << "259:" << id;
    };
    node(sys, minor);
    auto add = [&](int part, int start, int length, int id) {
        auto path = sys / (name + "p" + std::to_string(part));
        fs::create_directory(path);
        std::ofstream(path / "partition") << part;
        std::ofstream(path / "start") << start;
        std::ofstream(path / "size") << length;
        node(path, id);
    };
    add(n, 6299648, 16384, minor + 3);
    add(1, 2048, 2048, minor + 1);
    add(d, 8192, 6291456, minor + 2);
}

static void serve(const fs::path &proc, int pid, const std::string &id, std::string uri) {
    auto dir = proc / std::to_string(pid);
    fs::create_directory(dir);
    std::ofstream file(dir / "cmdline");
    for (auto &s : std::vector<std::string>{"/opt/aisio tools/xnvme-qublk", "serve", uri,
             "--homi-id", "1", "--be", "upcie", "--dev-id", id, "--qdepth", "128"})
        file << s << '\0';
}

// Check both namespaces coexist in one engine even when NSID is identical.
static void registration(const fs::path &root, const std::vector<UblkDevice> &disks) {
    struct NoIo final : IExtentResolver {
        Status refresh_index() override { return Status::IoError; }
        Status resolve_file(const std::string &, uint64_t, std::vector<PhysicalExtent> &) override {
            return Status::IoError;
        }
    };
    FileMetadataLog log((root / "meta").string());
    L2PManager l2p(nullptr);
    StorageEngine engine(l2p, log);
    for (const auto &disk : disks) {
        StorageEngine::DiskRuntime rt{};
        disk.layout.apply(rt.config);
        rt.config.key = {0, disk.id, disk.homi.nsid};
        rt.xal = std::make_shared<NoIo>();
        CHECK(engine.register_disk(std::move(rt)) == Status::Ok);
    }
    for (const auto &disk : disks) {
        const auto scale = kIoAlign / disk.layout.nand_partition.lba_bytes;
        for (auto media : {TargetMedia::DramData, TargetMedia::Nand}) {
            const auto &region = media == TargetMedia::Nand ? disk.layout.nand : disk.layout.dram;
            ExtentRef extent{{0, disk.id, disk.homi.nsid}, media, {region.base_lba + scale, scale}};
            CmdRegionRange range{};
            CHECK(engine.derive_cmd_address(extent, range) == Status::Ok);
            CHECK(range.offset_4k == 1 && range.count_4k == 1);
        }
    }
}

int main() {
    demo::TempDir temp;
    const auto root = temp.path;
    const auto proc = root / "proc";
    const auto info = proc / "self/mountinfo";
    fs::create_directories(proc / "self");
    fs::create_directory(root / "dev");
    std::vector<UblkDevice> disks;
    auto scan = [&] { return detail::discover(root, fake_number, disks); };
    for (auto name : {"ublk-control", "ublkc2", "ublkb2p6", "nvme1n1", "ublkb2x", "ublkb02"})
        std::ofstream(root / "dev" / name) << "1:1";
    fs::create_symlink("nvme1n1", root / "dev/ublkb99");
    CHECK(scan() == Status::NotFound && disks.empty());
    disk(root, "ublkb10", 4096, 20, 9, 12);
    disk(root, "ublkb2", 512, 10, 5, 6);
    CHECK(scan() == Status::Ok && disks.size() == 2);
    CHECK(disks[0].id == 2 && disks[1].id == 10);
    CHECK(disks[0].layout.dram_partition.device_path == "/dev/ublkb2p5");
    CHECK(disks[0].layout.nand_partition.device_path == "/dev/ublkb2p6");
    CHECK(disks[1].layout.dram_partition.device_path == "/dev/ublkb10p9");
    CHECK(disks[1].layout.nand_partition.device_path == "/dev/ublkb10p12");
    CHECK(disks[0].layout.nand.base_lba == 6299648 + 8192);
    CHECK(disks[1].layout.nand.base_lba == 6299648 / 8 + 1024);
    CHECK(disks[0].layout.nand.capacity_4k == 1024 && disks[1].layout.nand.capacity_4k == 1024);
    CHECK(!disks[0].ready() && !disks[1].ready());
    std::ofstream(info) << "1 0 259:23 / /mnt/other\\040disk rw shared:1 - xfs /dev/alias rw\n"
                        << "2 0 259:13 / /mnt/data rw,relatime - xfs /dev/ublkb2p6 rw\n";
    serve(proc, 101, "10", "0000:06:00.0/?nsid=1");
    CHECK(scan() == Status::Ok && !disks[0].ready() && disks[1].ready());
    serve(proc, 103, "2", "0000:03:00.0/?nsid=1");
    CHECK(scan() == Status::Ok && disks[0].ready() && disks[1].ready());
    CHECK(disks[0].homi.bdf == "0000:03:00.0" && disks[0].mountpoint == "/mnt/data");
    CHECK(disks[1].homi.bdf == "0000:06:00.0" && disks[1].mountpoint == "/mnt/other disk");
    registration(root, disks);
    std::ofstream(proc / "swaps") << "Filename Type Size Used Priority\n"
                                  << "/dev/ublkb2p5 partition 1024 0 -1\n";
    CHECK(scan() == Status::Ok && !disks[0].ready() && disks[1].ready());
    fs::remove(proc / "swaps");
    serve(proc, 104, "2", "0000:03:00.0/?nsid=1");
    CHECK(scan() == Status::Ok && !disks[0].ready() && disks[1].ready());
    fs::remove_all(proc / "104");
    serve(proc, 103, "2", "0000:06:00.0/?nsid=1");
    CHECK(scan() == Status::Ok && !disks[0].ready() && !disks[1].ready());
    serve(proc, 103, "2", "0000:03:00.0/?nsid=1");
    std::ofstream(info, std::ios::app) << "3 0 259:12 / /mnt/busy rw - ext4 /dev/alias rw\n";
    CHECK(scan() == Status::Ok && !disks[0].ready() && disks[1].ready());
    std::ofstream(root / "sys/class/block/ublkb2/ublkb2p5/size") << 4096;
    CHECK(scan() == Status::Ok && disks[0].layout_status == Status::Corruption && disks[1].ready());
    std::ofstream(root / "dev/ublkb10p12") << "259:99";
    CHECK(scan() == Status::Ok && !disks[1].ready());
    std::cout << "multi-ublk discovery, layouts, mounts and qublk bindings passed\n";
}
