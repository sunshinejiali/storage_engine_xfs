// tests/xal_storage_engine_demo.cpp
#include <cstdio>
#include <cassert>
#include <memory>
#include <string>

#include "storage_engine.h"
#include "file_pool.h"
#include "xal_extent_resolver.h"
#include "l2p.h"
#include "l2p_publisher.h"

using namespace kvse;

/**
 * MockL2pPublisher: 仅打印 GPU 侧 L2P 视图，无真实 GPU 下发
 */
class MockL2pPublisher : public IL2pPublisher {
public:
    Status publish(const L2PEntry& entry) override {
        printf("\n========== GPU L2P PUBLISH ==========\n");
        printf("OBJECT      : 0x%llu\n", (unsigned long long)entry.object);
        printf("EPOCH       : %llu\n", (unsigned long long)entry.epoch);
        printf("MEDIA       : %s\n", entry.nand ? "NAND" : "DRAM-DATA");
        printf("STORED_BYTES: %llu\n", (unsigned long long)entry.stored_bytes);

        if (entry.nand) {
            for (size_t i = 0; i < entry.nand->segments.size(); ++i) {
                const auto& seg = entry.nand->segments[i];
                printf("GPU SEG[%zu] off=%llu lba_start=%llu lba_cnt=%llu chunk=%llu valid=%llu\n",
                    i,
                    (unsigned long long)seg.object_offset,
                    (unsigned long long)seg.extent.range.start,
                    (unsigned long long)seg.extent.range.count,
                    (unsigned long long)seg.extent.chunk,
                    (unsigned long long)seg.valid_bytes);
            }
        } else if (entry.dram) {
            for (size_t i = 0; i < entry.dram->segments.size(); ++i) {
                const auto& seg = entry.dram->segments[i];
                printf("GPU SEG[%zu] off=%llu lba_start=%llu lba_cnt=%llu chunk=%llu valid=%llu\n",
                    i,
                    (unsigned long long)seg.object_offset,
                    (unsigned long long)seg.extent.range.start,
                    (unsigned long long)seg.extent.range.count,
                    (unsigned long long)seg.extent.chunk,
                    (unsigned long long)seg.valid_bytes);
            }
        }
        return Status::Ok;
    }
};

static void print_extent_plan(uint64_t obj_id, const AssemblyResp& resp) {
    printf("\n========== BEGIN_ASSEMBLY EXTENT PLAN ==========\n");
    printf("OBJECT      : 0x%llu\n", (unsigned long long)obj_id);
    printf("ASSEMBLY_ID : %u\n", resp.assembly_id);
    printf("EXTENT COUNT: %zu\n", resp.extents.size());

    for (size_t i = 0; i < resp.extents.size(); ++i) {
        const auto& e = resp.extents[i];
        printf("EXT[%zu] obj_off=%llu lba_start=%llu lba_cnt=%llu token=%u\n",
            i,
            (unsigned long long)e.object_offset_bytes,
            (unsigned long long)e.range.start,
            (unsigned long long)e.range.count,
            e.access_token);
    }
}

static void print_cpu_l2p(uint64_t obj_id, L2PManager& l2p_mgr) {
    L2PEntry entry{};
    auto st = l2p_mgr.lookup(obj_id, entry);
    if (st != Status::Ok) {
        printf("\n[ERROR] L2P lookup 0x%llu failed: status=%d\n",
               (unsigned long long)obj_id, static_cast<int>(st));
        return;
    }

    printf("\n========== CPU L2P LOOKUP ==========\n");
    printf("OBJECT      : 0x%llu\n", (unsigned long long)entry.object);
    printf("EPOCH       : %llu\n", (unsigned long long)entry.epoch);
    printf("MEDIA       : %s\n", entry.nand ? "NAND" : "DRAM-DATA");
    printf("STORED_BYTES: %llu\n", (unsigned long long)entry.stored_bytes);

    if (entry.nand) {
        for (size_t i = 0; i < entry.nand->segments.size(); ++i) {
            const auto& seg = entry.nand->segments[i];
            printf("CPU SEG[%zu] off=%llu lba_start=%llu lba_cnt=%llu chunk=%llu gen=%llu valid=%llu\n",
                i,
                (unsigned long long)seg.object_offset,
                (unsigned long long)seg.extent.range.start,
                (unsigned long long)seg.extent.range.count,
                (unsigned long long)seg.extent.chunk,
                (unsigned long long)seg.extent.generation,
                (unsigned long long)seg.valid_bytes);
        }
    } else if (entry.dram) {
        for (size_t i = 0; i < entry.dram->segments.size(); ++i) {
            const auto& seg = entry.dram->segments[i];
            printf("CPU SEG[%zu] off=%llu lba_start=%llu lba_cnt=%llu chunk=%llu gen=%llu valid=%llu\n",
                i,
                (unsigned long long)seg.object_offset,
                (unsigned long long)seg.extent.range.start,
                (unsigned long long)seg.extent.range.count,
                (unsigned long long)seg.extent.chunk,
                (unsigned long long)seg.extent.generation,
                (unsigned long long)seg.valid_bytes);
        }
    }
}

int main() {
    // --------------------------
    // 1. 配置：NAND p4 / DRAM p6
    // --------------------------
    const std::string nand_dev   = "/dev/nvme0n2p4";
    const std::string nand_mnt   = "/mnt/kvse-nand";
    const std::string nand_pool_dir = "/mnt/kvse-nand/pool";

    const std::string dram_dev   = "/dev/nvme0n2p6";
    const std::string dram_mnt   = "/mnt/kvse-dram";
    const std::string dram_pool_dir = "/mnt/kvse-dram/pool";

    const size_t chunk_bytes = 4ULL * 1024 * 1024;
    const size_t nand_max_chunks = 1024;
    const size_t dram_max_chunks = 128;
    const size_t test_obj_bytes = 8ULL * 1024 * 1024;

    // --------------------------
    // 2. 双 XAL Resolver
    // --------------------------
    auto nand_xal = std::make_shared<XalExtentResolver>();
    auto dram_xal = std::make_shared<XalExtentResolver>();

    auto st = nand_xal->open(nand_dev, nand_mnt, XalBackend::FIEMAP);
    assert(st == Status::Ok && "nand XAL open failed");

    st = dram_xal->open(dram_dev, dram_mnt, XalBackend::FIEMAP);
    assert(st == Status::Ok && "dram XAL open failed");

    // --------------------------
    // 3. 双 FilePool
    // --------------------------
    XfsFilePool::Config nand_cfg{};
    nand_cfg.directory = nand_pool_dir;
    nand_cfg.chunk_bytes = chunk_bytes;
    nand_cfg.max_chunks = nand_max_chunks;
    auto nand_pool = std::make_shared<XfsFilePool>(nand_cfg);
    assert(nand_pool->initialize() == Status::Ok);

    XfsFilePool::Config dram_cfg{};
    dram_cfg.directory = dram_pool_dir;
    dram_cfg.chunk_bytes = chunk_bytes;
    dram_cfg.max_chunks = dram_max_chunks;
    auto dram_pool = std::make_shared<XfsFilePool>(dram_cfg);
    assert(dram_pool->initialize() == Status::Ok);

    // --------------------------
    // 4. StorageEngine + Mock Publisher
    // --------------------------
    StorageEngine::Config engine_cfg{};
    engine_cfg.lba_size = 4096;
    // 这里你后续要把 nand_partition_lbas / dram_partition_lbas 填入边界校验
    // engine_cfg.nand_partition_lbas = ...;
    // engine_cfg.dram_partition_lbas = ...;

    auto publisher = std::make_shared<MockL2pPublisher>();
    auto engine = std::make_shared<StorageEngine>(engine_cfg, publisher);

    // 注册两个介质池到引擎（按你们内部路由接口调整名称）
    st = engine->register_media_pool(TargetMedia::Nand, nand_pool, nand_xal);
    assert(st == Status::Ok);

    st = engine->register_media_pool(TargetMedia::DramData, dram_pool, dram_xal);
    assert(st == Status::Ok);

    // --------------------------
    // 5. 测试 NAND Object: 0x1001
    // --------------------------
    uint64_t obj_nand = 0x1001;
    BeginAssemblyReq req_nand{};
    req_nand.object_id = obj_nand;
    req_nand.object_size_bytes = test_obj_bytes;
    req_nand.target_media = TargetMedia::Nand;

    auto resp_nand = engine->begin_assembly(req_nand);
    assert(resp_nand.status == Status::Ok);
    print_extent_plan(obj_nand, resp_nand);

    // 模拟 GPU 写入完成
    ObjectWriteDoneReq done_nand{};
    done_nand.assembly_id = resp_nand.assembly_id;
    done_nand.result = WriteResult::Success;
    done_nand.failure_reason = WriteError::None;
    auto st_commit = engine->object_write_done(done_nand);
    assert(st_commit == Status::Ok);

    print_cpu_l2p(obj_nand, engine->l2p_manager());
    // publish 会由引擎内部在 commit 后触发，也可以显式再调用一次核对
    (void)publisher->publish(*engine->l2p_manager().lookup_entry(obj_nand));

    // --------------------------
    // 6. 测试 DRAM-DATA Object: 0x1002
    // --------------------------
    uint64_t obj_dram = 0x1002;
    BeginAssemblyReq req_dram{};
    req_dram.object_id = obj_dram;
    req_dram.object_size_bytes = test_obj_bytes;
    req_dram.target_media = TargetMedia::DramData;

    auto resp_dram = engine->begin_assembly(req_dram);
    assert(resp_dram.status == Status::Ok);
    print_extent_plan(obj_dram, resp_dram);

    ObjectWriteDoneReq done_dram{};
    done_dram.assembly_id = resp_dram.assembly_id;
    done_dram.result = WriteResult::Success;
    done_dram.failure_reason = WriteError::None;
    st_commit = engine->object_write_done(done_dram);
    assert(st_commit == Status::Ok);

    print_cpu_l2p(obj_dram, engine->l2p_manager());
    (void)publisher->publish(*engine->l2p_manager().lookup_entry(obj_dram));

    printf("\n===== DEMO FINISHED, ALL CHECKS PASSED =====\n");
    return 0;
}
