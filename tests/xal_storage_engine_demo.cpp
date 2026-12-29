#include "kvstore/file_pool.hpp"
#include "kvstore/l2p.hpp"
#include "kvstore/metadata_log.hpp"
#include "kvstore/storage_engine.hpp"
#include "kvstore/xal_extent_resolver.hpp"

#ifdef KVSE_WITH_XAL
#include <libxnvme.h>
#endif

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>

namespace {
class LoggingPublisher final : public kvse::IL2pPublisher {
public:
    kvse::Status publish(const kvse::L2PEntry &entry,
                         kvse::MapEpoch epoch) override {
        const auto &segments = entry.dram ? *entry.dram : *entry.nand;
        std::cout << "GPU publish object=" << entry.object << " epoch=" << epoch
                  << " segments=" << segments.size() << '\n';
        for (const auto &segment : segments) {
            const auto &a = segment.extent.physical;
            std::cout << "  object_offset=" << segment.object_offset
                      << " namespace_lba=" << a.start_lba
                      << " lba_count=" << a.lba_count << '\n';
        }
        return kvse::Status::Ok;
    }
    kvse::Status erase(kvse::ObjectId, kvse::MapEpoch) override {
        return kvse::Status::Ok;
    }
};
} // namespace

int main(int argc, char **argv) {
#ifndef KVSE_WITH_XAL
    (void)argc;
    (void)argv;
    return 0;
#else
    // This hardware demo is disabled in CTest. It requires explicit device and
    // region parameters; it never guesses partition offsets.
    if (argc != 9) {
        std::cerr << "usage: " << argv[0]
                  << " <device-uri> <mountpoint> <pool-dir> <namespace-lbas>"
                     " <dram-base-lba> <dram-capacity-4k>"
                     " <nand-base-lba> <nand-capacity-4k>\n";
        return 2;
    }
    const std::string device_uri = XalContext::kDefaultNamespace;
    const std::string mountpoint = argv[2];
    const std::string pool_root = argv[3];
    const auto parse = [](const char *v) { return std::strtoull(v, nullptr, 0); };

    kvse::XalContext context;
    auto status = context.open(mountpoint, XAL_BACKEND_FIEMAP);
    if (status != kvse::Status::Ok) {
        std::cerr << "XAL open failed\n";
        return 1;
    }
    const auto *geo = xnvme_dev_get_geo(context.device());
    if (!geo || !geo->lba_nbytes || kvse::kIoAlign % geo->lba_nbytes) {
        std::cerr << "unsupported Namespace LBA geometry\n";
        return 1;
    }

    std::filesystem::create_directories(pool_root + "/dram");
    std::filesystem::create_directories(pool_root + "/nand");
    kvse::XfsFilePool::Config dram_cfg{};
    dram_cfg.directory = pool_root + "/dram";
    kvse::XfsFilePool::Config nand_cfg{};
    nand_cfg.directory = pool_root + "/nand";
    auto dram_pool = std::make_shared<kvse::XfsFilePool>(dram_cfg);
    auto nand_pool = std::make_shared<kvse::XfsFilePool>(nand_cfg);
    if (dram_pool->initialize() != kvse::Status::Ok ||
        nand_pool->initialize() != kvse::Status::Ok) {
        std::cerr << "file pool initialization failed\n";
        return 1;
    }

    auto resolver = std::make_shared<kvse::XalExtentResolver>(
        context.device(), context.handle(), context.partition());
    kvse::FileMetadataLog log(pool_root + "/metadata.log");
    if (log.open() != kvse::Status::Ok) {
        std::cerr << "metadata log open failed\n";
        return 1;
    }
    LoggingPublisher publisher;
    kvse::L2PManager l2p(&publisher);
    kvse::StorageEngine engine(l2p, log);

    kvse::StorageEngine::DiskRuntime runtime{};
    runtime.config.key = {0, 0, 0};
    runtime.config.device_uri = device_uri;
    runtime.config.mountpoint = mountpoint;
    runtime.config.pool_dir = pool_root;
    runtime.config.namespace_lbas = parse(argv[4]);
    runtime.config.namespace_lba_bytes = geo->lba_nbytes;
    runtime.config.dram = {parse(argv[5]), parse(argv[6])};
    runtime.config.nand = {parse(argv[7]), parse(argv[8])};
    runtime.dram_pool = std::move(dram_pool);
    runtime.nand_pool = std::move(nand_pool);
    runtime.xal = std::move(resolver);
    status = engine.register_disk(std::move(runtime));
    if (status != kvse::Status::Ok) {
        std::cerr << "register_disk failed: " << static_cast<int>(status) << '\n';
        return 1;
    }

    kvse::BeginAssemblyReq req{};
    req.object_id = 0x1001;
    req.object_size_bytes = 4ULL * 1024 * 1024;
    req.target_media = kvse::TargetMedia::DramData;
    const auto resp = engine.begin_assembly(req);
    if (resp.status != kvse::Status::Ok) {
        std::cerr << "begin_assembly failed: " << static_cast<int>(resp.status)
                  << '\n';
        return 1;
    }
    std::cout << "assembly=" << resp.assembly_id
              << " absolute-address extents=" << resp.extents.size() << '\n';
    return 0;
#endif
}
