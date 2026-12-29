#include "kvstore/namespace_layout.hpp"
#include <fstream>
#include <iostream>

int main(int argc, char **argv) {
    namespace fs = std::filesystem;
    if (argc != 2) {
        std::cerr << "usage: kvse_layout /dev/nvme1n2 | /dev/ublkb2\n";
        return 2;
    }
    const fs::path device(argv[1]);
    if (device.parent_path() != "/dev" || device.filename().empty() ||
        device.filename() == "." || device.filename() == "..")
        return 2;
    const auto root = fs::path("/sys/class/block") / device.filename();
    uint32_t unit{};
    uint64_t sectors{};
    if (!(std::ifstream(root / "queue/logical_block_size") >> unit) ||
        !(std::ifstream(root / "size") >> sectors) || sectors > UINT64_MAX / 512) {
        std::cerr << "Cannot read namespace geometry for " << device << '\n';
        return 1;
    }
    kvse::NamespaceLayout layout;
    const auto status = kvse::scan_namespace(root, unit, sectors * 512, layout);
    if (status != kvse::Status::Ok) {
        std::cerr << "Invalid layout. Expected a 3072 MiB penultimate partition and "
                     "a final NAND partition. status=" << static_cast<int>(status) << '\n';
        return 1;
    }
    const auto &d = layout.dram_partition;
    const auto &n = layout.nand_partition;
    std::cout << "namespace=" << device << " lba_bytes=" << unit << '\n'
              << "DRAM_DISK=" << d.device_path << " start_lba=" << d.start_lba << '\n'
              << "  reserved [0,64) MiB\n"
              << "  CMD [64,68) MiB base_lba=" << layout.cmd.base_lba
              << " slots=" << layout.cmd.capacity_4k << '\n'
              << "  DATA [68,1600) MiB base_lba=" << layout.dram.base_lba
              << " blocks_4k=" << layout.dram.capacity_4k << '\n'
              << "  reserved [1600,3072) MiB\n"
              << "NAND=" << n.device_path << " start_lba=" << n.start_lba
              << " base_lba=" << layout.nand.base_lba
              << " blocks_4k=" << layout.nand.capacity_4k << '\n';
}
