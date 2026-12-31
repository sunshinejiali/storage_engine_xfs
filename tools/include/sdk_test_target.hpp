#pragma once
#include "kvstore/ublk_discovery.hpp"
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

// root-setup.sh records the verified controller before the nvme names disappear.
// Match the current qublk export and the kernel disk instance, even after a restart.
// Deployment binding for this EdgeBlaze SSD. "blocked" records a P5 signature
// from setup, not a live mount. Only this exact dedicated layout accepts it.
// XalContext additionally verifies the XFS UUID and holds P5 O_EXCL.
inline bool dedicated_dram_disk(const kvse::UblkDevice &d, std::string_view serial) {
    const auto &l = d.layout;
    const auto &p = l.dram_partition;
    const auto &n = l.nand_partition;
    return serial == "YFZZLU0EXHSZBC46" && d.ready() && d.id == 2 &&
           d.device == "/dev/ublkb2" && d.homi.nsid == 1 && d.homi.homi_id == 1 &&
           d.mountpoint == "/mnt/nvme-ublk-p6" &&
           p.device_path == "/dev/ublkb2p5" && p.partition_number == 5 &&
           p.start_lba == 54687744 && p.lba_bytes == 512 && l.valid_dram_region() &&
           n.device_path == "/dev/ublkb2p6" && n.partition_number == 6 &&
           n.start_lba == 60979200 && n.lba_count == 1012760576 && l.valid_nand_region();
}

inline bool sdk_test_target(const kvse::UblkDevice &d) {
    const auto &bdf = d.homi.bdf;
    std::ifstream state("/run/kvse-ublkb2.target");
    std::ifstream disk("/sys/class/block/ublkb2/diskseq");
    std::string expected, serial, saved, policy, current;
    if (!(state >> expected >> serial >> saved >> policy) || !(disk >> current) ||
        expected != bdf || !dedicated_dram_disk(d, serial) || current != saved ||
        (policy != "blocked" && policy != "no-signature")) {
        std::cerr << "[STOP] Missing or stale root-setup target for ublkb2, BDF=" << bdf << '\n';
        return false;
    }
    std::cout << "[P5] dedicated raw DRAM_DISK, serial=" << serial
              << " setup_signature=" << (policy == "blocked" ? "present" : "none") << std::endl;
    return true;
}
