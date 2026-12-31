#include "kvstore/data_movement.hpp"
#include "kvstore/file_pool.hpp"
#include "xal_demo_options.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <sys/stat.h>

using namespace kvse;
static int run(XalContext &ctx, const std::string &pool_dir, bool rw) {
    const auto &part = ctx.partition();
    XalExtentResolver resolver(ctx);
    XnvmeDeviceIo device(ctx.device(), part.start_lba, part.lba_count);
    constexpr size_t bytes = 4 * 1024 * 1024;
    XfsFilePool pool({pool_dir, bytes});
    ChunkId id{};
    std::string file;
    struct stat m{}, dir{};
    if (!std::filesystem::path(pool_dir).is_absolute() ||
        pool.initialize() != Status::Ok || stat(ctx.mountpoint().c_str(), &m) || stat(pool_dir.c_str(), &dir) ||
        m.st_dev != dir.st_dev || pool.acquire(bytes, id, file) != Status::Ok) {
        std::cerr << "failed to allocate exclusive chunk on mounted XFS\n";
        return 1;
    }
    std::cout << "file=" << file << '\n';
    std::vector<PhysicalExtent> plan;
    if (resolver.resolve_prefix(file, bytes, plan) != Status::Ok)
        return 1;
    const auto mapped = resolver.with_file(file, bytes, false, [&](const auto &extents) {
        if (extents.size() != plan.size())
            return Status::Corruption;
        for (size_t i = 0; i < plan.size(); ++i) {
            const auto &e = extents[i];
            if (e.namespace_lba != plan[i].namespace_lba ||
                e.length_bytes != plan[i].length_bytes || e.file_offset != plan[i].file_offset)
                return Status::Corruption;
            std::cout << "offset=" << e.file_offset << " part_lba="
                      << e.namespace_lba - part.start_lba << " ns_lba=" << e.namespace_lba
                      << " ns_lba4k=" << e.namespace_lba / (kIoAlign / part.lba_bytes)
                      << " count=" << e.namespace_lba_count << '\n';
        }
        return Status::Ok;
    });
    if (mapped != Status::Ok) {
        std::cerr << "lease/index mismatch or lease failure: " << static_cast<int>(mapped) << '\n';
        return 1;
    }
    std::cout << "[PASS] FIEMAP index + fd lease\n";
    if (!rw)
        return 0;

    std::vector<uint8_t> data(bytes), readback(bytes);
    std::mt19937 rng(0x4b565345);
    std::generate(data.begin(), data.end(), [&] { return static_cast<uint8_t>(rng()); });
    if (dw(resolver, device, file, 0, data.data(), bytes) != Status::Ok ||
        dr(resolver, device, file, 0, readback.data(), bytes) != Status::Ok ||
        readback != data) {
        std::cerr << "[FAIL] dw/dr or data mismatch\n";
        return 1;
    }
    // Independent verification through XFS detects a wrong but self-consistent LBA.
    std::ifstream stream(file, std::ios::binary);
    std::fill(readback.begin(), readback.end(), 0);
    if (!stream.read(reinterpret_cast<char *>(readback.data()), bytes) || readback != data) {
        std::cerr << "[FAIL] XFS readback\n";
        return 1;
    }
    std::cout << "[PASS] dw + flush + dr + XFS readback bytes=" << bytes << '\n';
    return 0;
}

int main(int argc, char **argv) {
    const bool rw = argc > 1 && std::string_view(argv[argc - 1]) == "--rw";
    if (rw)
        --argc;
    if (argc == 2 && std::string_view(argv[1]) == "--scan")
        return demo::for_each_ublk([&](XalContext &ctx, const std::string &pool, DevId) {
            return run(ctx, pool, rw);
        });
    if (argc != 4 && argc != 7) {
        std::cerr << "usage: " << argv[0] << " --scan [--rw]\n       " << argv[0]
                  << " <namespace-path|BDF> <XFS-mount> <pool-dir>"
                     " [--homi <nsid> <homi-id>] [--rw]\n";
        return 2;
    }
    XalContext ctx;
    if (!demo::open(ctx, argc, argv, 4))
        return 1;
    return run(ctx, argv[3], rw);
}
