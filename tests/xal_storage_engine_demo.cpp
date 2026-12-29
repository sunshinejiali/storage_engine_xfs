#include "kvstore/file_pool.hpp"
#include "kvstore/l2p.hpp"
#include "kvstore/metadata_log.hpp"
#include "kvstore/storage_engine.hpp"
#include "xal_demo_options.hpp"

#ifdef KVSE_WITH_XAL
#include <libxnvme.h>
#endif

#include <sys/stat.h>
#include <filesystem>
#include <iostream>
#include <memory>

using namespace kvse;

int main(int argc, char **argv) {
    if (argc != 4 && argc != 7) {
        std::cerr << "usage: " << argv[0]
                  << " <namespace|BDF> <NAND-XFS-mount> <pool-dir> [--homi <nsid> <id>]\n";
        return 2;
    }
    XalContext context;
    if (!demo::open(context, argc, argv, 4))
        return 1;
    const std::filesystem::path root(argv[3]);
    if (!root.is_absolute())
        return 2;
    std::filesystem::create_directories(root);
    struct stat dir{}, mount{};
    if (::stat(root.c_str(), &dir) || ::stat(argv[2], &mount) || dir.st_dev != mount.st_dev)
        return 1;
    FileMetadataLog log((root / "layout-demo.log").string());
    L2PManager l2p(nullptr);
    StorageEngine engine(l2p, log);
    if (log.open() != Status::Ok || engine.register_namespace(context, 0, 0, root) != Status::Ok)
        return 1;
    for (auto media : {TargetMedia::DramData, TargetMedia::Nand}) {
        const bool dram = media == TargetMedia::DramData;
        const auto &region = dram ? context.layout().dram : context.layout().nand;
        const auto plan = engine.begin_assembly({dram ? 1u : 2u, 4 * 1024 * 1024, media});
        if (plan.status != Status::Ok || plan.extents.empty())
            return 1;
        for (const auto &e : plan.extents) {
            CmdRegionRange relative{};
            if (!derive_cmd_region_range({e.namespace_lba, e.lba_count}, region,
                                         context.partition().lba_bytes, relative))
                return 1;
            std::cout << (dram ? "DRAM" : "NAND") << " ns_lba=" << e.namespace_lba
                      << " offset_4k=" << relative.offset_4k
                      << " blocks=" << relative.count_4k << '\n';
        }
        // Planning demo only. No GPU has written the reservation.
        if (engine.object_write_done({plan.assembly_id, WriteResult::Failed,
                                      WriteError::Cancelled}).status != Status::Ok)
            return 1;
    }
    std::cout << "[PASS] DRAM and NAND plans + rollback\n";
}
