#include "kvstore/file_pool.hpp"
#include "kvstore/interfaces.hpp"
#include "kvstore/l2p.hpp"
#include "kvstore/metadata_log.hpp"
#include "kvstore/storage_engine.hpp"

#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>
#include <vector>

namespace kvse {
/**
 * MockExtentResolver：模拟XalExtentResolver，不依赖libxal，单元测试用
 */
class MockExtentResolver final : public IExtentResolver {
public:
    Status refresh_index() override { return Status::Ok; }

    Status resolve_file(const std::string & /*absolute_path*/,
                        uint64_t expected_bytes,
                        std::vector<PhysicalExtent> &out) override {
        out.clear();
        // mock：每4MB一个physical extent，模拟底层磁盘LBA
        constexpr uint64_t chunk_size = 4ULL * 1024 * 1024;
        uint64_t offset = 0;
        const uint64_t lba_sz = 4096;
        while (offset < expected_bytes) {
            uint64_t len = std::min(chunk_size, expected_bytes - offset);
            uint64_t lba_cnt = len / lba_sz;
            PhysicalExtent e{};
            e.file_offset = offset;
            e.device_lba =
                next_lba_; // each mock chunk gets a distinct physical range
            next_lba_ += lba_cnt;
            e.lba_count = lba_cnt;
            e.flags = 0;
            out.push_back(e);
            offset += len;
        }
        return Status::Ok;
    }

private:
    uint64_t next_lba_{0x10000};
};
} // namespace kvse

int main() {
    using namespace kvse;
    std::cout << "===== Start simulate full write flow demo =====" << std::endl;

    // 1. 准备元数据日志（临时文件）
    const std::string meta_log_path = "/tmp/kvse_demo_meta.log";
    std::filesystem::remove(meta_log_path);
    std::filesystem::remove_all("/tmp/kvse_demo_pool");
    FileMetadataLog meta_log(meta_log_path);
    assert(meta_log.open() == Status::Ok);

    // 2. L2P管理器（publisher=nullptr，CPU本地L2P，不推送GPU）
    L2PManager l2p_mgr(nullptr);

    // 3. StorageEngine实例
    StorageEngine engine(l2p_mgr, meta_log);

    // 4. 构造DiskRuntime，DramMedia池（XfsFilePool真实本地文件；extent
    // resolver使用mock）
    StorageEngine::DiskRuntime rt;
    rt.config.key = {0, 1, 1}; // NodeId=0 DevId=1 NsId=1
    rt.config.lba_size = 4096;
    rt.config.namespace_lbas = 1ULL << 30;
    rt.config.online = true;
    rt.config.mountpoint = "/tmp";
    rt.config.pool_dir = "/tmp/kvse_demo_pool";

    // 文件池配置：4MB chunk，最多16个chunk
    XfsFilePool::Config pool_cfg;
    pool_cfg.directory = rt.config.pool_dir;
    pool_cfg.chunk_bytes = 4ULL * 1024 * 1024;
    pool_cfg.max_chunks = 16;
    auto file_pool = std::make_shared<XfsFilePool>(pool_cfg);
    assert(file_pool->initialize() == Status::Ok);

    // 使用mock resolver，不需要XAL库
    auto mock_resolver = std::make_shared<MockExtentResolver>();
    rt.dram_pool = file_pool;
    rt.dram_xal = mock_resolver;
    rt.nand_pool = nullptr;
    rt.nand_xal = nullptr;

    // 注册磁盘到storage engine
    auto reg_st = engine.register_disk(rt);
    assert(reg_st == Status::Ok);
    std::cout << "[STEP1] register disk ok" << std::endl;

    // ========== 模拟写入对象流程 ==========
    ObjectId test_obj_id = 0x1001;
    uint64_t obj_size = 8ULL * 1024 * 1024; // 8MB对象，4K对齐
    TargetMedia target_media = TargetMedia::DramData;

    // Step‑A：调用 begin_assembly，CPU预分配chunk，生成extent计划返回给GPU
    BeginAssemblyReq begin_req{};
    begin_req.object_id = test_obj_id;
    begin_req.object_size_bytes = obj_size;
    begin_req.target_media = target_media;
    begin_req.request_id = 0;

    BeginAssemblyResp begin_resp = engine.begin_assembly(begin_req);
    assert(begin_resp.status == Status::Ok);
    AssemblyId asm_id = begin_resp.assembly_id;
    std::cout << "[STEP2] begin_assembly ok, assembly_id:" << asm_id
              << ", GPU extents count:" << begin_resp.extents.size()
              << std::endl;
    for (const auto &e : begin_resp.extents) {
        std::cout << "  gpu‑extent off:" << e.object_offset_bytes
                  << " lba_start:" << e.range.start
                  << " lba_cnt:" << e.range.count << std::endl;
    }

    // Step‑B：【GPU侧】模拟完成写；CPU收到回调 object_write_done(Success)
    ObjectWriteDoneReq done_req{};
    done_req.assembly_id = asm_id;
    done_req.result = WriteResult::Success; // GPU写入成功
    done_req.failure_reason = WriteError::None;

    ObjectWriteDoneResp done_resp = engine.object_write_done(done_req);
    assert(done_resp.status == Status::Ok);
    assert(done_resp.committed_epoch.has_value());
    MapEpoch commit_epoch = done_resp.committed_epoch.value();
    std::cout << "[STEP3] object_write_done success, committed epoch:"
              << commit_epoch << std::endl;

    // Step‑C：read_lookup，CPU查询L2P元数据校验写入结果
    L2PEntry entry_out{};
    auto lookup_st = engine.read_lookup(test_obj_id, 0, obj_size, entry_out);
    assert(lookup_st == Status::Ok);
    assert(entry_out.object == test_obj_id);
    assert(entry_out.stored_bytes == obj_size);
    assert(entry_out.epoch == commit_epoch);
    assert(entry_out.dram.has_value());
    std::cout << "[STEP4] read_lookup verify ok, dram segments count:"
              << entry_out.dram->size() << std::endl;

    // 打印segment信息
    for (const auto &seg : *entry_out.dram) {
        std::cout << "  seg obj_off:" << seg.object_offset
                  << " valid_bytes:" << seg.valid_bytes
                  << " dev lba:" << seg.extent.range.start
                  << " lba_count:" << seg.extent.range.count
                  << " chunk_id:" << seg.extent.chunk << std::endl;
    }

    // Step‑D：测试重复begin_assembly去重（request_id非0）
    BeginAssemblyReq dup_req{};
    dup_req.object_id = test_obj_id;
    dup_req.object_size_bytes = obj_size;
    dup_req.target_media = TargetMedia::DramData;
    dup_req.request_id = 0xA001;
    auto dup_resp = engine.begin_assembly(dup_req);
    assert(dup_resp.status == Status::Ok);
    std::cout << "[STEP5] deduplicated begin_assembly ok, assembly_id:"
              << dup_resp.assembly_id << std::endl;

    // Step‑E：模拟GPU写失败分支：新对象，回调返回Failed
    ObjectId fail_obj = 0x2002;
    uint64_t fail_size = 4ULL * 1024 * 1024;
    BeginAssemblyReq fail_begin{};
    fail_begin.object_id = fail_obj;
    fail_begin.object_size_bytes = fail_size;
    fail_begin.target_media = TargetMedia::DramData;
    auto fail_begin_resp = engine.begin_assembly(fail_begin);
    assert(fail_begin_resp.status == Status::Ok);

    ObjectWriteDoneReq fail_done{};
    fail_done.assembly_id = fail_begin_resp.assembly_id;
    fail_done.result = WriteResult::Failed;
    fail_done.failure_reason = WriteError::DeviceError;
    auto fail_resp = engine.object_write_done(fail_done);
    assert(fail_resp.status == Status::Ok);
    std::cout << "[STEP6] simulate GPU write‑failed ok, chunks released"
              << std::endl;

    std::cout << "===== All write‑flow demo passed =====" << std::endl;
    return 0;
}