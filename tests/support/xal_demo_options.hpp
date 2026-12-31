#pragma once
#include "kvstore/xal_extent_resolver.hpp"
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <string_view>

namespace demo {
template<class T> bool number(std::string_view s, T &value) {
    const bool hex = s.starts_with("0x");
    if (hex)
        s.remove_prefix(2);
    auto end = s.data() + s.size();
    auto [p, ec] = std::from_chars(s.data(), end, value, hex ? 16 : 10);
    return p == end && ec == std::errc{};
}

// Optional suffix shared by all three hardware executables.
inline bool open(kvse::XalContext &ctx, int argc, char **argv, int required) {
    kvse::Status status;
    if (argc == required) {
        status = ctx.open(argv[1], argv[2], XAL_BACKEND_FIEMAP);
    } else {
        kvse::HomiOptions h{argv[1]};
        if (argc != required + 3 || std::string_view(argv[required]) != "--homi" ||
            !number(argv[required + 1], h.nsid) || !number(argv[required + 2], h.homi_id))
            return false;
        status = ctx.open_homi(h, argv[2]);
    }
    if (status != kvse::Status::Ok)
        std::cerr << "XAL open failed, status=" << static_cast<int>(status) << '\n';
    return status == kvse::Status::Ok;
}

// A failed disk must never be counted as a successful run of the whole fleet.
template<class Test> int for_each_ublk(Test test) {
    std::vector<kvse::UblkDevice> disks;
    if (kvse::discover_ublks(disks) != kvse::Status::Ok) {
        std::cerr << "[FAIL] Cannot discover any /dev/ublkbN block devices\n";
        return 1;
    }
    size_t passed = 0, skipped = 0;
    for (const auto &disk : disks) {
        std::cout << "[RUN] " << disk.device << " dev=" << disk.id << std::endl;
        if (!disk.ready()) {
            std::cerr << "[FAIL] " << disk.device << " " << disk.issue << '\n';
            continue;
        }
        kvse::XalContext ctx;
        auto status = ctx.open_ublk(disk);
        if (status != kvse::Status::Ok) {
            std::cerr << "[FAIL] " << disk.device << " open status=" << static_cast<int>(status) << '\n';
            continue;
        }
        std::string pool = ctx.mountpoint() + "/kvse-test.XXXXXX";
        if (!::mkdtemp(pool.data())) {
            std::cerr << "[FAIL] Cannot create a private pool on " << disk.device << '\n';
            continue;
        }
        std::cout << "Keep test files in " << pool << std::endl;
        const int rc = test(ctx, pool, disk.id);
        passed += rc == 0;
        skipped += rc == 77;
        std::cout << (rc == 0 ? "[PASS] " : rc == 77 ? "[SKIP] " : "[FAIL] ")
                  << disk.device << " rc=" << rc << '\n';
    }
    const auto failed = disks.size() - passed - skipped;
    std::cout << "found=" << disks.size() << " passed=" << passed
              << " failed=" << failed << " skipped=" << skipped << '\n';
    return failed ? 1 : skipped ? 77 : 0;
}
} // namespace demo
