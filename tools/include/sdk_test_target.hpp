#pragma once
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

// root-setup.sh records the verified controller before the nvme names disappear.
// Match the current qublk export and the kernel disk instance, even after a restart.
inline bool sdk_test_target(std::string_view bdf, bool writes_p5) {
    std::ifstream state("/run/kvse-ublkb2.target");
    std::ifstream disk("/sys/class/block/ublkb2/diskseq");
    std::string expected, serial, saved, policy, current;
    if (!(state >> expected >> serial >> saved >> policy) || !(disk >> current) ||
        expected != bdf || serial != "YFZZLU0EXHSZBC46" || current != saved ||
        (policy != "blocked" && policy != "no-signature")) {
        std::cerr << "[STOP] Missing or stale root-setup target for ublkb2, BDF=" << bdf << '\n';
        return false;
    }
    if (writes_p5 && policy != "no-signature") {
        std::cerr << "[STOP] P5 has a signature. Raw CMD/DATA writes disabled. Check P5 ownership.\n";
        return false;
    }
    return true;
}
