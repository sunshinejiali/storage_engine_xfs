#pragma once
#include "kvstore/ublk_discovery.hpp"
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

// root-setup.sh records the verified controller before the nvme names disappear.
// Match the current qublk export and the kernel disk instance, even after a restart.
// scan_namespace selected the two highest partition numbers. Match both
// to the snapshot taken before binding and rechecked after qublk startup.
inline bool dedicated_dram_disk(const kvse::UblkDevice &d, std::string_view serial) {
    const auto &l = d.layout;
    const auto &p = l.dram_partition;
    const auto &n = l.nand_partition;
    return serial == "YFZZLU0EXHSZBC46" && d.ready() && d.id == 2 &&
           d.device == "/dev/ublkb2" && d.homi.nsid == 1 && d.homi.homi_id == 1 &&
           p.partition_number && p.partition_number < n.partition_number &&
           p.device_path == d.device + "p" + std::to_string(p.partition_number) &&
           n.device_path == d.device + "p" + std::to_string(n.partition_number) &&
           d.mountpoint == "/mnt/nvme-ublk-p" + std::to_string(n.partition_number) &&
           p.lba_bytes == 512 && l.valid_dram_region() && l.valid_nand_region() &&
           p.start_lba + p.lba_count <= n.start_lba &&
           n.start_lba + n.lba_count <= l.namespace_lbas;
}

inline bool matches_setup(std::istream &state, const kvse::NamespaceLayout &l) {
    const auto &p = l.dram_partition;
    const auto &n = l.nand_partition;
    uint64_t dram{}, ds{}, dn{}, nand{}, ns{}, nn{};
    return (state >> dram >> ds >> dn >> nand >> ns >> nn) &&
           dram == p.partition_number && ds == p.start_lba && dn == p.lba_count &&
           nand == n.partition_number && ns == n.start_lba && nn == n.lba_count;
}

// This is an assertion about the discovered target, never an input to device selection.
inline std::string dram_identity(const kvse::PartitionInfo &p) {
    return p.device_path + "@" + std::to_string(p.start_lba);
}

inline bool raw_dram_allowed(const kvse::NamespaceLayout &l, std::string_view policy,
                             std::string_view dedicated) {
    const auto &p = l.dram_partition;
    const auto &n = l.nand_partition;
    if (policy != "blocked" && policy != "no-signature")
        return false;
    if (!dedicated.empty())
        return dedicated == dram_identity(p);
    // Keep the previously approved exception confined to its original layout.
    return policy == "no-signature" ||
           (p.partition_number == 5 && p.start_lba == 54687744 &&
            n.partition_number == 6 && n.start_lba == 60979200 && n.lba_count == 1012760576);
}

inline bool sdk_test_target(const kvse::UblkDevice &d, bool read_only = false,
                            std::string_view dedicated = {}) {
    const auto &bdf = d.homi.bdf;
    std::ifstream state("/run/kvse-ublkb2.target");
    std::ifstream disk("/sys/class/block/ublkb2/diskseq");
    std::string expected, serial, saved, policy, current;
    if (!(state >> expected >> serial >> saved >> policy) || !(disk >> current) ||
        expected != bdf || !dedicated_dram_disk(d, serial) || current != saved ||
        !matches_setup(state, d.layout) || (policy != "blocked" && policy != "no-signature")) {
        std::cerr << "[STOP] Missing or stale root-setup target for ublkb2, BDF=" << bdf << '\n';
        return false;
    }
    const auto &p = d.layout.dram_partition;
    if (!read_only && !raw_dram_allowed(d.layout, policy, dedicated)) {
        if (dedicated.empty())
            std::cerr << "[STOP] Signature on " << p.device_path << ". Raw writes disabled. "
                      << "Only for dedicated, disposable DRAM use sequence --fresh-exclusive "
                      << "--dedicated-dram " << dram_identity(p) << '\n';
        else
            std::cerr << "[STOP] Dedicated DRAM does not match " << dram_identity(p) << '\n';
        return false;
    }
    if (!read_only && !dedicated.empty())
        std::cerr << "[DRAM] Explicit raw CMD/DATA access on " << dedicated
                  << ". Existing filesystem contents may be destroyed.\n";
    std::cout << "[DRAM] " << p.device_path << " serial=" << serial
              << " setup_signature=" << (policy == "blocked" ? "present" : "none") << std::endl;
    return true;
}
