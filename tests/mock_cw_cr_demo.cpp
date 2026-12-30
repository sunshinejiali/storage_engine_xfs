#include "kvstore/data_movement.hpp"
#include "kvstore/file_pool.hpp"
#include "xal_demo_options.hpp"
#include <algorithm>
#include <filesystem>
#include <random>
#include <sys/stat.h>

using namespace kvse;

// The platform must bind slots to layout->cmd_page(slot). Never reuse a
// provider compiled for the old single-partition offsets without rebinding.
extern "C" ICmdTransport *kvse_create_cmd_transport_for_layout(
    xnvme_dev *, const NamespaceLayout *) __attribute__((weak));

static int run(XalContext &ctx, const std::string &pool_dir, DiskKey key, uint16_t slot,
               uint32_t offset, uint32_t blocks) {
    key.ns = xnvme_dev_get_nsid(ctx.device());
    const auto &layout = ctx.layout();
    NamespaceRange dram{}, page{};
    if (layout.dram_range(offset, blocks, dram) != Status::Ok ||
        layout.cmd_page(slot, page) != Status::Ok)
        return 2;
    const auto bytes = blocks * kIoAlign;
    std::vector<uint8_t> original(bytes), verify(bytes);
    std::mt19937 rng(12345);
    std::generate(original.begin(), original.end(), [&] { return static_cast<uint8_t>(rng()); });
    if (dw(ctx, offset, original.data(), bytes) != Status::Ok ||
        dr(ctx, offset, verify.data(), bytes) != Status::Ok || verify != original)
        return 1;
    std::cout << "[PASS] DRAM dw/dr ns_lba=" << dram.start_lba
              << " bytes=" << bytes << " cmd_page_lba=" << page.start_lba << '\n';
    if (!kvse_create_cmd_transport_for_layout) {
        std::cout << "[SKIP] No layout-aware firmware transport. cw/cr not issued.\n";
        return 77;
    }
    std::unique_ptr<ICmdTransport> transport(
        kvse_create_cmd_transport_for_layout(ctx.device(), &layout));
    if (!transport)
        return 77;
    // Never use an arbitrary NAND offset on mounted XFS. Reserve a new file
    // and hold its write lease until both firmware commands complete.
    XfsFilePool pool({pool_dir, bytes});
    ChunkId id{};
    std::string file;
    struct stat dir{}, mount{};
    if (!std::filesystem::path(pool_dir).is_absolute() ||
        pool.initialize() != Status::Ok || ::stat(pool_dir.c_str(), &dir) ||
        ::stat(ctx.mountpoint().c_str(), &mount) || dir.st_dev != mount.st_dev ||
        pool.acquire(bytes, id, file) != Status::Ok)
        return 1;
    XalExtentResolver resolver(ctx);
    const Status rc = resolver.with_file(file, bytes, true, [&](const auto &extents) {
        // A single packet requires a contiguous destination.
        if (extents.size() != 1)
            return Status::InvalidArg;
        CmdTransferConfig cfg{};
        const auto &e = extents.front();
        auto status = make_cmd_transfer(layout, key, slot, dram,
                                        {e.namespace_lba, e.namespace_lba_count}, cfg);
        if (status != Status::Ok)
            return status;
        status = cw(*transport, cfg);
        if (status != Status::Ok)
            return status;
        std::fill(verify.begin(), verify.end(), 0);
        if (dw(ctx, offset, verify.data(), bytes) != Status::Ok ||
            dr(ctx, offset, verify.data(), bytes) != Status::Ok ||
            std::any_of(verify.begin(), verify.end(), [](auto b) { return b != 0; }))
            return Status::IoError;
        status = cr(*transport, cfg);
        if (status != Status::Ok)
            return status;
        return dr(ctx, offset, verify.data(), bytes);
    });
    if (rc != Status::Ok || verify != original)
        return 1;
    std::cout << "[PASS] DRAM -> NAND -> DRAM payload verified\n";
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 1)
        return 77;
    if (argc == 6 && std::string_view(argv[1]) == "--scan" &&
        std::string_view(argv[5]) == "--dram-rw") {
        uint16_t slot;
        uint32_t offset, blocks;
        if (!demo::number(argv[2], slot) || !demo::number(argv[3], offset) ||
            !demo::number(argv[4], blocks) || !blocks || blocks > 65536)
            return 2;
        return demo::for_each_ublk([&](XalContext &ctx, const std::string &pool, DevId id) {
            return run(ctx, pool, {0, id, 0}, slot, offset, blocks);
        });
    }
    if ((argc != 10 && argc != 13) || std::string_view(argv[9]) != "--dram-rw") {
        std::cerr << "usage: " << argv[0] << " --scan <slot> <dram-offset-4k> <blocks-4k> --dram-rw\n       " << argv[0]
                  << " <namespace|BDF> <NAND-XFS-mount> <pool-dir> <node> <dev>"
                     " <slot> <dram-offset-4k> <blocks-4k> --dram-rw [--homi <nsid> <id>]\n";
        return 2;
    }
    DiskKey key{};
    uint16_t slot;
    uint32_t offset, blocks;
    if (!demo::number(argv[4], key.node) || !demo::number(argv[5], key.dev) ||
        !demo::number(argv[6], slot) || !demo::number(argv[7], offset) ||
        !demo::number(argv[8], blocks) || !blocks || blocks > 65536)
        return 2;
    XalContext ctx;
    if (!demo::open(ctx, argc, argv, 10))
        return 1;
    return run(ctx, argv[3], key, slot, offset, blocks);
}
