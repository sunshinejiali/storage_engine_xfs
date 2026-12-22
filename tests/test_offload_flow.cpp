#include "kvstore/cmd_page.hpp"
#include "kvstore/storage_engine.hpp"
#include <cassert>
#include <cstring>
#include <iostream>
#include <unordered_map>
#include <vector>

namespace kvse::test {

// 模拟盘状态：模拟 SsdCmdQueue 背后的盘上 APP
struct MockSsdDevice {
    // slot -> 页快照
    std::unordered_map<uint16_t, DramPage> slots;
    uint64_t dram_base_lba;
    uint64_t nand_base_lba;

    Status SubmitPage(const CmdPageRef &ref, const DramPage &page) {
        slots[ref.page_slot] = page;
        // 模拟盘收到：to_dev -> in_proc
        auto &p = slots[ref.page_slot];
        if (p.page_use != dram_page_to_dev)
            return Status::InvalidArg;
        p.page_use = dram_page_in_proc;
        return Status::Ok;
    }

    Status PollAndAdvance(const CmdPageRef &ref) {
        auto it = slots.find(ref.page_slot);
        if (it == slots.end())
            return Status::NotFound;
        DramPage &p = it->second;
        if (p.page_use != dram_page_in_proc)
            return Status::Busy;

        // 模拟固件逐包校验 + 执行 DRAM->NAND 复制
        for (uint16_t i = 0; i < p.pkt_sum; ++i) {
            DramPacket &pkt = p.packets[i];
            if (pkt.pkt_type != dram_cmd_write) {
                pkt.rsp_stu = dram_rsp_type_err;
                continue;
            }
            // 校验地址范围（这里用我们预先约定的盘区间）
            auto st =
                validate_packet(pkt, dram_base_lba, 1024, nand_base_lba, 4096);
            if (st != Status::Ok) {
                pkt.rsp_stu = dram_rsp_lba_err;
                continue;
            }
            pkt.rsp_stu = dram_rsp_ok;
        }
        p.page_use = dram_page_cplt;
        p.page_crc = page_crc32(p);
        return Status::Ok;
    }

    Status ReadPageStatus(const CmdPageRef &ref, DramPage &out) {
        auto it = slots.find(ref.page_slot);
        if (it == slots.end())
            return Status::NotFound;
        out = it->second;
        return Status::Ok;
    }
};

// 模拟后台 offload 工作上下文：一条搬运任务
struct OffloadWork {
    ObjectId oid;
    MapEpoch expected_epoch;
    SegmentList source_dram;
    SegmentList target_nand;
    std::vector<CmdPageRef> pending_pages;
    bool any_failed = false;
    uint64_t remaining_pkts = 0;
};

// 辅助：把一组 Segment 切分成 4K packet，打包到页
// 输出：(page ref list, owner 映射)
Status
BuildOffloadPackets(MockSsdDevice &dev, ObjectId oid, MapEpoch exp_epoch,
                    const SegmentList &src, const SegmentList &dst,
                    std::vector<CmdPageRef> &out_pages,
                    std::vector<std::pair<CmdPageRef, uint8_t>> &pkt_owners) {
    // 简单策略：顺序遍历，每包最多 1 个 4K，一页最多 126 包
    uint16_t slot = 0;
    DramPage current_page{};
    memset(&current_page, 0, sizeof(current_page));
    current_page.page_use = dram_page_to_dev;
    current_page.pkt_sum = 0;

    auto flush_page = [&]() -> Status {
        if (current_page.pkt_sum == 0)
            return Status::Ok;
        current_page.page_crc = page_crc32(current_page);
        CmdPageRef ref{};
        ref.disk = DiskKey{0, 1, 1};
        ref.session = 1;
        ref.slot = slot++;
        ref.generation = 1;
        auto st = dev.SubmitPage(ref, current_page);
        if (st != Status::Ok)
            return st;
        out_pages.push_back(ref);
        for (uint8_t i = 0; i < current_page.pkt_sum; ++i) {
            pkt_owners.emplace_back(ref, i);
        }
        memset(&current_page, 0, sizeof(current_page));
        current_page.page_use = dram_page_to_dev;
        current_page.pkt_sum = 0;
        return Status::Ok;
    };

    // 配对：源段、目标段按 4K 块生成 write packet
    // 测试简化：假设 src、dst 分段对齐、总长度一致
    for (size_t seg_idx = 0; seg_idx < src.size(); ++seg_idx) {
        const auto &s = src[seg_idx];
        const auto &t = dst[seg_idx];
        uint64_t off = 0;
        uint64_t total_bytes = s.extent.range.lba_count * 4096;
        while (off < total_bytes) {
            if (current_page.pkt_sum >= 126) {
                auto st = flush_page();
                if (st != Status::Ok)
                    return st;
            }
            DramPacket &pkt = current_page.packets[current_page.pkt_sum];
            memset(&pkt, 0, sizeof(pkt));
            pkt.pkt_type = dram_cmd_write;
            pkt.rsp_stu = dram_rsp_unuse;
            // 源 DRAM LBA
            pkt.dram_lba =
                static_cast<uint32_t>(s.extent.range.start_lba + off / 4096);
            // 目标 NAND LBA
            pkt.nand_lba =
                static_cast<uint32_t>(t.extent.range.start_lba + off / 4096);
            pkt.lba_size = 1; // 1 * 4K
            current_page.pkt_sum += 1;
            off += 4096;
        }
    }
    return flush_page();
}

// 轮询所有提交页，收集全部 packet 终态
Status
PollAllOffloadPages(MockSsdDevice &dev, const std::vector<CmdPageRef> &pages,
                    std::vector<std::pair<CmdPageRef, uint8_t>> &pkt_owners,
                    bool &any_fail) {
    any_fail = false;
    for (const auto &ref : pages) {
        // 驱动盘模拟器推进状态
        auto st = dev.PollAndAdvance(ref);
        if (st != Status::Ok && st != Status::Busy)
            return st;
        DramPage pg;
        st = dev.ReadPageStatus(ref, pg);
        if (st != Status::Ok)
            return st;
        if (pg.page_use != dram_page_cplt)
            return Status::Busy;

        for (uint8_t i = 0; i < pg.pkt_sum; ++i) {
            const auto &pkt = pg.packets[i];
            if (!valid_dram_rsp_status(pkt.rsp_stu))
                return Status::DataCorruption;
            if (pkt.rsp_stu != dram_rsp_ok)
                any_fail = true;
        }
    }
    return Status::Ok;
}

// 模拟 L2P 与分配表更新（对应 StorageEngine 内部逻辑）
// 全部包成功：把 nand 段挂上，dram 段标记 retired
Status CommitOffloadSuccess(L2PManager &l2p, ObjectId oid, MapEpoch exp_epoch,
                            const SegmentList &src_dram,
                            const SegmentList &dst_nand) {
    L2PEntry entry{};
    auto st = l2p.LookupLatest(oid, entry, entry.map_epoch);
    if (st != Status::Ok)
        return st;
    if (entry.map_epoch != exp_epoch)
        return Status::VersionMismatch;

    // 新条目：保留对象、长度，同时保留 dram + nand 后备
    L2PEntry next = entry;
    next.nand = dst_nand;
    // 这里按设计：如果是“下刷完成、以后优先 NAND”，你可以在这里清空 dram，
    // 本测试：保留 dram 作为热副本，按需再走 GC 回收
    MapEpoch published{};
    return l2p.CommitObject(next, exp_epoch, published);
}

// 失败分支：归还 NAND 预留，L2P 不变
void RollbackOffload(/* 模拟归还 FilePool / xal 分配 */) {
    // 真实实现：把 target_nand 里的 ExtentRef 归还到 NAND TierAllocator
}

void RunOffloadTest() {
    using namespace kvse;
    // 1. 准备模拟盘
    MockSsdDevice dev{};
    dev.dram_base_lba = 0x10000;
    dev.nand_base_lba = 0x20000;

    // 2. 准备 L2P、先写一个只有 DRAM 的对象（前置条件：前台 BeginAssembly
    // 成功）
    L2PManager l2p(nullptr);
    ObjectId oid = 0xA001;
    MapEpoch base_epoch = 100;
    SegmentList dram_segs;
    ExtentRef er{};
    er.disk = DiskKey{0, 1, 1};
    er.range.start_lba = dev.dram_base_lba;
    er.range.lba_count = 4;
    er.alloc_gen = 1;
    dram_segs.push_back({0, er});

    L2PEntry entry{};
    entry.object_id = oid;
    entry.stored_bytes = 4 * 4096;
    entry.map_epoch = base_epoch;
    entry.dram = dram_segs;
    entry.nand = std::nullopt;
    MapEpoch published;
    assert(l2p.CommitObject(entry, std::nullopt, published) == Status::Ok);
    std::cout << "[PRE] object written, epoch=" << published << "\n";

    // 3. 选择受害者：DRAM 水位触发，选出这个对象
    std::vector<OffloadCandidate> victims =
        StorageEngine::SelectOffloadVictims(DiskKey{0, 1, 1}, 16 * 1024);
    bool found = false;
    for (auto &v : victims) {
        if (v.object_id == oid) {
            found = true;
            break;
        }
    }
    assert(found);
    std::cout << "[SELECT] victim object 0xA001\n";

    // 4. BeginOffload：分配 NAND 目标段、生成搬运计划
    Status st = StorageEngine::BeginOffload(oid, published);
    assert(st == Status::Ok);
    std::cout << "[BEGIN_OFFLOAD] accepted\n";

    // 测试简化：构造目标 NAND 段（真实实现由 TierAllocator + FilePool 分配）
    SegmentList nand_segs;
    ExtentRef nand_er{};
    nand_er.disk = DiskKey{0, 1, 1};
    nand_er.range.start_lba = dev.nand_base_lba;
    nand_er.range.lba_count = 4;
    nand_er.alloc_gen = 2;
    nand_segs.push_back({0, nand_er});

    // 5. 打包成 CMD 页 packet，提交到 SSD CMD 队列
    std::vector<CmdPageRef> pages;
    std::vector<std::pair<CmdPageRef, uint8_t>> pkt_owners;
    st = BuildOffloadPackets(dev, oid, published, dram_segs, nand_segs, pages,
                             pkt_owners);
    assert(st == Status::Ok);
    std::cout << "[SUBMIT] pages count: " << pages.size() << "\n";

    // 6. 轮询盘，等待全部 packet 终态
    bool any_fail = false;
    st = PollAllOffloadPages(dev, pages, pkt_owners, any_fail);
    assert(st == Status::Ok);

    if (!any_fail) {
        // 全部搬运成功：更新 L2P，挂上 NAND 后备
        st = CommitOffloadSuccess(l2p, oid, published, dram_segs, nand_segs);
        assert(st == Status::Ok);
        std::cout << "[OFFLOAD SUCCESS] NAND backup installed\n";
    } else {
        RollbackOffload();
        std::cout << "[OFFLOAD FAIL] rollback, L2P unchanged\n";
    }

    // 7. 校验：Lookup 看到同时有 dram + nand
    L2PEntry verify;
    MapEpoch obs_epoch;
    assert(l2p.LookupLatest(oid, verify, obs_epoch) == Status::Ok);
    assert(verify.dram.has_value());
    assert(verify.nand.has_value());
    std::cout << "[VERIFY] L2P now has dram + nand\n";

    std::cout << "===== Offload test PASS =====" << std::endl;
}

} // namespace kvse::test

int main() {
    kvse::test::RunOffloadTest();
    return 0;
}
