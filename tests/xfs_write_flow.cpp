#include "kvstore/file_pool.hpp"
#include "kvstore/interfaces.hpp"
#include "kvstore/l2p.hpp"
#include "kvstore/metadata_log.hpp"
#include "kvstore/storage_engine.hpp"

#include <cassert>
#include <fcntl.h>
#include <iostream>
#include <linux/fsmap.h>
#include <memory>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifndef FS_IOC_GETFSMAP
#define FS_IOC_GETFSMAP _IOWR('X', 59, struct fsmap_head)
#endif

namespace kvse {

class XfsFsmapExtentResolver final : public IExtentResolver {
public:
    // ns_start_lba：该 NVMe namespace 在块设备上的起始 LBA
    // lba_sz：namespace LBA 大小（你的场景固定 4096）
    XfsFsmapExtentResolver(uint64_t ns_start_lba, uint64_t lba_sz)
        : ns_start_lba_(ns_start_lba), lba_sz_(lba_sz) {}

    Status refresh_index() override {
        // fsmap 是实时 ioctl，不需要缓存索引；可留空
        return Status::Ok;
    }

    Status resolve_file(const std::string &absolute_path,
                        uint64_t expected_bytes,
                        std::vector<PhysicalExtent> &out) override {
        out.clear();

        int fd = open(absolute_path.c_str(), O_RDONLY | O_NOFOLLOW);
        if (fd < 0) {
            return Status::IoError;
        }

        // fsmap 缓冲区：按需分配，这里用固定批量
        constexpr int MAX_FSMAP = 128;
        struct {
            struct fsmap_head h;
            struct fsmap e[MAX_FSMAP];
        } fsmap_buf{};

        fsmap_buf.h.fmh_start = 0;
        fsmap_buf.h.fmh_count = MAX_FSMAP;
        fsmap_buf.h.fmh_flags = 0;

        uint64_t consumed = 0;
        while (consumed < expected_bytes) {
            fsmap_buf.h.fmh_start = consumed;
            int ret = ioctl(fd, FS_IOC_GETFSMAP, &fsmap_buf);
            if (ret < 0) {
                close(fd);
                return Status::IoError;
            }
            if (fsmap_buf.h.fmh_entries == 0)
                break;

            for (uint32_t i = 0; i < fsmap_buf.h.fmh_entries; ++i) {
                const struct fsmap &fe = fsmap_buf.e[i];
                // 跳过 hole / 未分配区域
                if ((fe.fmr_flags & FMR_OF_SPECIAL) || fe.fmr_device == 0) {
                    continue;
                }
                // fmr_physical：块设备块号；注意：块大小不一定等于 LBA size
                // 这里约定：底层块设备块大小 == namespace LBA size（4K）
                uint64_t dev_block = fe.fmr_physical;
                uint64_t extent_len = fe.fmr_length;

                PhysicalExtent e{};
                e.file_offset = fe.fmr_offset;
                // 换算：块设备块号 + namespace 起始偏移 → 最终 NVMe LBA
                e.device_lba = ns_start_lba_ + dev_block;
                e.lba_count = extent_len / lba_sz_;
                e.flags = 0;
                out.push_back(e);

                consumed = fe.fmr_offset + extent_len;
                if (consumed >= expected_bytes)
                    break;
            }
        }

        close(fd);
        return Status::Ok;
    }

private:
    uint64_t ns_start_lba_;
    uint64_t lba_sz_;
};

} // namespace kvse

int main() {
    using namespace kvse;
    std::cout << "===== Start XFS+fsmap real allocate demo =====" << std::endl;

    const std::string meta_log_path = "/tmp/kvse_demo_meta.log";
    FileMetadataLog meta_log(meta_log_path);
    assert(meta_log.open() == Status::Ok);

    L2PManager l2p_mgr(nullptr);
    StorageEngine engine(l2p_mgr, meta_log);

    StorageEngine::DiskRuntime rt;
    rt.config.key = {0, 1, 1};
    rt.config.lba_size = 4096;
    rt.config.online = true;
    // 这里必须是 XFS 挂载点
    rt.config.mountpoint = "/mnt/xfs_kvpool";
    rt.config.pool_dir = "/mnt/xfs_kvpool/kvse_demo_pool";

    XfsFilePool::Config pool_cfg;
    pool_cfg.directory = rt.config.pool_dir;
    pool_cfg.chunk_bytes = 4ULL * 1024 * 1024;
    pool_cfg.max_chunks = 16;
    auto file_pool = std::make_shared<XfsFilePool>(pool_cfg);
    assert(file_pool->initialize() == Status::Ok);

    // ========== 改成真实 resolver ==========
    // 示例：替换成你的 P6 分区起始 LBA
    uint64_t ns_start_lba = 0x0EE37900ULL;
    uint64_t lba_sz = 4096;
    auto real_resolver =
        std::make_shared<XfsFsmapExtentResolver>(ns_start_lba, lba_sz);

    rt.dram_pool = file_pool;
    rt.dram_xal = real_resolver;
    rt.nand_pool = nullptr;
    rt.nand_xal = nullptr;

    auto reg_st = engine.register_disk(rt);
    assert(reg_st == Status::Ok);
    std::cout << "[STEP1] register disk ok" << std::endl;

    // 下面 begin_assembly / write_done / read_lookup 全部和你原来的代码保持不变
    ObjectId test_obj_id = 0x1001;
    uint64_t obj_size = 8ULL * 1024 * 1024;
    TargetMedia target_media = TargetMedia::DramData;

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
        std::cout << "  gpu-extent off:" << e.object_offset_bytes
                  << " lba_start:" << e.range.start
                  << " lba_cnt:" << e.range.count << std::endl;
    }

    ObjectWriteDoneReq done_req{};
    done_req.assembly_id = asm_id;
    done_req.result = WriteResult::Success;
    done_req.failure_reason = WriteError::None;
    ObjectWriteDoneResp done_resp = engine.object_write_done(done_req);
    assert(done_resp.status == Status::Ok);
    assert(done_resp.committed_epoch.has_value());
    MapEpoch commit_epoch = done_resp.committed_epoch.value();
    std::cout << "[STEP3] object_write_done success, committed epoch:"
              << commit_epoch << std::endl;

    L2PEntry entry_out{};
    auto lookup_st = engine.read_lookup(test_obj_id, 0, obj_size, entry_out);
    assert(lookup_st == Status::Ok);
    assert(entry_out.object == test_obj_id);
    assert(entry_out.stored_bytes == obj_size);
    assert(entry_out.epoch == commit_epoch);
    assert(entry_out.dram.has_value());
    std::cout << "[STEP4] read_lookup verify ok, dram segments count:"
              << entry_out.dram->size() << std::endl;
    for (const auto &seg : *entry_out.dram) {
        std::cout << "  seg obj_off:" << seg.object_offset
                  << " valid_bytes:" << seg.valid_bytes
                  << " dev lba:" << seg.extent.range.start
                  << " lba_count:" << seg.extent.range.count
                  << " chunk_id:" << seg.extent.chunk << std::endl;
    }

    BeginAssemblyReq dup_req{};
    dup_req.object_id = test_obj_id;
    dup_req.object_size_bytes = obj_size;
    dup_req.target_media = TargetMedia::DramData;
    dup_req.request_id = 0xA001;
    auto dup_resp = engine.begin_assembly(dup_req);
    assert(dup_resp.status == Status::Ok);
    std::cout << "[STEP5] deduplicated begin_assembly ok, assembly_id:"
              << dup_resp.assembly_id << std::endl;

    ObjectId fail_obj = 0x2002;
    uint64_t fail_size = 4ULL * 1024 * 1024;
    BeginAssemblyReq fail_begin{};
    fail_begin.object_id = fail_obj;
    fail_begin.target_media = TargetMedia::DramData;
    auto fail_begin_resp = engine.begin_assembly(fail_begin);
    assert(fail_begin_resp.status == Status::Ok);

    ObjectWriteDoneReq fail_done{};
    fail_done.assembly_id = fail_begin_resp.assembly_id;
    fail_done.result = WriteResult::Failed;
    fail_done.failure_reason = WriteError::DeviceError;
    auto fail_resp = engine.object_write_done(fail_done);
    assert(fail_resp.status == Status::Ok);
    std::cout << "[STEP6] simulate GPU write-failed ok, chunks released"
              << std::endl;

    std::cout << "===== All XFS+fsmap real allocate demo passed ====="
              << std::endl;
    return 0;
}
