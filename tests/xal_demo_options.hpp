#pragma once
#include "kvstore/xal_extent_resolver.hpp"
#include <charconv>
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
} // namespace demo
