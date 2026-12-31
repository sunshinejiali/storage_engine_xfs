#include "kvstore/ublk_discovery_internal.hpp"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif

namespace kvse {
namespace fs = std::filesystem;
namespace {
std::string block_number(const fs::path &path) {
#ifdef __linux__
    struct stat st{};
    if (!::lstat(path.c_str(), &st) && S_ISBLK(st.st_mode))
        return std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
#else
    (void)path;
#endif
    return {};
}

bool decimal(std::string_view value, uint32_t &n) {
    if (value.empty())
        return false;
    auto end = value.data() + value.size();
    auto [ptr, ec] = std::from_chars(value.data(), end, n);
    return ec == std::errc{} && ptr == end;
}

std::string option(const std::vector<std::string> &args, const std::string &name) {
    std::string value;
    for (size_t i = 3; i < args.size(); ++i) {
        if (args[i] == name || args[i].starts_with(name + "=")) {
            if (!value.empty())
                return {};
            if (args[i] == name) {
                if (++i == args.size())
                    return {};
                value = args[i];
            } else {
                value = args[i].substr(name.size() + 1);
            }
        }
    }
    return value;
}

using Exports = std::multimap<DevId, HomiOptions>;
Exports read_exports(const fs::path &proc) {
    Exports result;
    std::error_code ec;
    static const std::regex uri("([[:xdigit:]]{4}:[[:xdigit:]]{2}:[01][[:xdigit:]][.][0-7])"
                                "/?[?]nsid=([0-9]+)");
    for (fs::directory_iterator it(proc, ec), end; !ec && it != end; it.increment(ec)) {
        uint32_t pid{};
        const auto dir = it->path();
        if (!decimal(dir.filename().string(), pid))
            continue;
        // Ignore sudo wrappers and unrelated processes. Do not split on spaces.
        std::ifstream in(dir / "cmdline");
        std::string arg;
        if (!std::getline(in, arg, '\0') || fs::path(arg).filename() != "xnvme-qublk")
            continue;
        // A privileged scan must not use an unprivileged process's argv to
        // select the PCI device. The actual XFS UUID is verified on open.
        if (proc == "/proc" && ::geteuid() == 0) {
            struct stat st{};
            std::error_code err;
            if (::stat(dir.c_str(), &st) || st.st_uid != 0 ||
                fs::read_symlink(dir / "exe", err).filename() != "xnvme-qublk")
                continue;
        }
        std::vector<std::string> args{arg};
        while (std::getline(in, arg, '\0'))
            args.push_back(arg);
        DevId id{};
        if (args.size() < 3 || args[1] != "serve" ||
            !decimal(option(args, "--dev-id"), id))
            continue;
        HomiOptions h;
        std::smatch match;
        if (option(args, "--be") == "upcie" && std::regex_match(args[2], match, uri) &&
            decimal(match[2].str(), h.nsid) && h.nsid &&
            decimal(option(args, "--homi-id"), h.homi_id) && h.homi_id) {
            h.bdf = match[1].str();
            for (char &c : h.bdf)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        result.emplace(id, h); // retain ambiguous/unsupported exports
    }
    return ec ? Exports{} : result;
}

std::string unescape_mount(const std::string &s) {
    std::string path;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size()) {
            unsigned ch{};
            auto [p, ec] = std::from_chars(s.data() + i + 1, s.data() + i + 4, ch, 8);
            if (ec != std::errc{} || p != s.data() + i + 4 || !ch || ch > 255)
                return {};
            path += static_cast<char>(ch);
            i += 3;
        } else {
            path += s[i];
        }
    }
    return path;
}

// Keep all mounts (including non-XFS and bind mounts) for conflict detection.
using Mounts = std::multimap<std::string, std::string>;
Mounts read_mounts(const fs::path &proc) {
    Mounts result;
    std::ifstream in(proc / "self/mountinfo");
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream row(line);
        std::string field, dev, root, path, options, type;
        if (!(row >> field >> field >> dev >> root >> path >> options))
            return {};
        while (row >> field && field != "-") {}
        if (!(row >> type))
            return {};
        bool usable = type == "xfs" && root == "/" &&
                      ("," + options + ",").find(",rw,") != std::string::npos;
        result.emplace(dev, usable ? unescape_mount(path) : "");
    }
    return in.bad() ? Mounts{} : result;
}

std::string sys_number(const fs::path &path) {
    std::string number;
    std::ifstream(path / "dev") >> number;
    return number;
}

void inspect(UblkDevice &d, const fs::path &root, detail::DeviceNumber number,
             const Mounts &mounts, const Exports &exports) {
    const auto name = fs::path(d.device).filename();
    const auto sys = root / "sys/class/block" / name;
    uint32_t unit{};
    uint64_t sectors{};
    if (!(std::ifstream(sys / "queue/logical_block_size") >> unit) ||
        !(std::ifstream(sys / "size") >> sectors) || sectors > UINT64_MAX / 512 ||
        number(root / "dev" / name) != sys_number(sys)) {
        d.layout_status = Status::IoError;
        d.issue = "missing or mismatched sysfs geometry/device";
        return;
    }
    d.layout_status = scan_namespace(sys, unit, sectors * 512, d.layout);
    if (d.layout_status != Status::Ok) {
        d.issue = "expected a raw 3 GiB penultimate partition and final NAND partition";
        return;
    }
    auto partition = [&](const PartitionInfo &p) -> std::string {
        const auto part = name.string() + "p" + std::to_string(p.partition_number);
        const auto id = sys_number(sys / part);
        if (p.device_path != "/dev/" + part || number(root / "dev" / part) != id)
            return {};
        return id;
    };
    const auto dram = partition(d.layout.dram_partition);
    const auto nand = partition(d.layout.nand_partition);
    if (dram.empty() || nand.empty() || dram == nand) {
        d.issue = "missing or mismatched partition nodes";
        return;
    }
    if (mounts.count(dram)) {
        d.issue = "DRAM partition is mounted or used for swap";
        return;
    }
    if (mounts.count(nand) != 1 || mounts.find(nand)->second.empty()) {
        d.issue = "need one writable XFS mount on NAND";
        return;
    }
    d.mountpoint = mounts.find(nand)->second;
    if (exports.count(d.id) != 1 || exports.find(d.id)->second.bdf.empty()) {
        d.issue = "need one xnvme-qublk serve mapping with --dev-id " + std::to_string(d.id);
        return;
    }
    d.homi = exports.find(d.id)->second;
    for (const auto &[id, h] : exports)
        if (id != d.id && h.bdf == d.homi.bdf && h.nsid == d.homi.nsid)
            d.issue = "BDF/NSID exported more than once";
}
} // namespace

Status detail::discover(const fs::path &root, DeviceNumber number, std::vector<UblkDevice> &out) {
    out.clear();
    std::error_code ec;
    for (fs::directory_iterator it(root / "dev", ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        UblkDevice d;
        if (!name.starts_with("ublkb") || !decimal(std::string_view(name).substr(5), d.id) ||
            name != "ublkb" + std::to_string(d.id) || number(it->path()).empty())
            continue;
        d.device = "/dev/" + name;
        out.push_back(std::move(d));
    }
    if (ec) {
        out.clear();
        return Status::IoError;
    }
    if (out.empty())
        return Status::NotFound;
    std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
    auto mounts = read_mounts(root / "proc");
    std::ifstream swaps(root / "proc/swaps");
    std::string line;
    std::getline(swaps, line); // header
    while (std::getline(swaps, line)) {
        std::string file;
        std::istringstream(line) >> file;
        if (file.starts_with("/dev/")) {
            auto dev = number(root / fs::path(unescape_mount(file)).relative_path());
            if (!dev.empty())
                mounts.emplace(dev, "");
        }
    }
    const auto exports = read_exports(root / "proc");
    for (auto &d : out)
        inspect(d, root, number, mounts, exports);
    return Status::Ok;
}

Status discover_ublks(std::vector<UblkDevice> &out) {
    return detail::discover("/", block_number, out);
}
} // namespace kvse
