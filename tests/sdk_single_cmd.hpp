#pragma once
#include "kvstore/data_movement.hpp"
#include <bit>
#include <cstring>
#include <iostream>

// Only for the attached dram_disk.cpp (one fresh, exclusive queue, 3 requests).
// No multi-packet support: the SDK copies 64 + pkt_sum * 3088 bytes!
namespace sdk_test {
using namespace kvse;
constexpr uint64_t bias = 3072ULL * 1024 * 1024 / 512; // FW adds 3 GiB
constexpr uint32_t data_block = 1024; // avoid DCMA [0,1024) used by command ring
constexpr uint32_t sectors = 8;
static_assert(std::endian::native == std::endian::little);
static_assert(offsetof(DramPage, packets) == 64 && sizeof(DramPage) == 4096);
static_assert(offsetof(DramPage, page_use) == 2 && offsetof(DramPage, page_crc) == 4);

struct LastPartition {
    // Linux sysfs units on DPU, on the same namespace as the host.
    uint64_t start, size;
    bool valid(const NamespaceLayout &l) const {
        const auto &p = l.nand_partition;
        return l.dram_partition.lba_bytes == 512 && p.lba_bytes == 512 &&
               l.cmd.base_lba == 0x3447800 && l.cmd.capacity_4k == 1024 &&
               l.dram.base_lba == l.cmd.base_lba + 1024 * sectors &&
               l.dram_partition.start_lba + bias == p.start_lba &&
               p.start_lba == l.nand.base_lba &&
               (start == p.start_lba || start == l.dram_partition.start_lba) &&
               start <= l.namespace_lbas && size <= l.namespace_lbas - start &&
               size >= bias + sectors;
    }
    bool translate(const NamespaceLayout &l, uint32_t relative, uint32_t &wire) const {
        if (!valid(l) || relative >= l.nand.capacity_4k)
            return false;
        const auto target = l.nand.base_lba + uint64_t(relative) * sectors;
        if (target < start + bias || target > start + size - sectors)
            return false;
        const auto delta = target - start - bias;
        if (delta % sectors || delta / sectors > UINT32_MAX)
            return false;
        wire = static_cast<uint32_t>(delta / sectors);
        return true;
    }
};

class Transport final : public ICmdTransport {
    IDeviceIo &io;
    const NamespaceLayout &layout;
    const CmdTransferConfig plan;
    const LastPartition dpu;
    const uint16_t tag;
    uint16_t next{};
    bool active{}, finished{};
    NamespaceRange page{};
    DramPage sent{}, original{};
    int last_step{-1}, last_rsp{-1}, last_id{-1};
public:
    Transport(IDeviceIo &cmd, const NamespaceLayout &l, CmdTransferConfig cfg,
              LastPartition part, uint16_t id)
        : io(cmd), layout(l), plan(cfg), dpu(part), tag(id) {}

    Status submit(const DiskKey &key, uint16_t slot, const void *buf, size_t n) override {
        if (active || !buf || n != sizeof(sent) || key != plan.disk || next >= 3 ||
            slot != next || layout.cmd_page(slot, page) != Status::Ok ||
            page.lba_count != sectors)
            return Status::InvalidArg;
        std::memcpy(&original, buf, n);
        const auto &p = original.packets[0];
        if (original.page_use != dram_page_to_dev || original.pkt_sum != 1 ||
            p.rsp_stu || p.pkt_type != (next == 1 ? dram_cmd_write : dram_cmd_read) ||
            p.dram_lba != data_block || p.nand_lba != plan.nand_lba || p.lba_size != 1 ||
            validate_page(original, layout.dram.capacity_4k, layout.nand.capacity_4k) != Status::Ok)
            return Status::InvalidArg;
        uint32_t wire{};
        if (!dpu.translate(layout, p.nand_lba, wire))
            return Status::InvalidArg;
        // Single packet: SDK bytes 0..23 match the host prefix. Never send a
        // second host packet at stride 32. Zero all unused bytes explicitly.
        sent = {};
        sent.pkt_id = static_cast<uint16_t>(tag + slot);
        sent.page_use = dram_page_to_dev;
        sent.pkt_sum = 1;
        auto &q = sent.packets[0];
        q.pkt_type = p.pkt_type;
        q.dram_lba = data_block;
        q.nand_lba = wire;
        q.lba_size = 1;
        sent.page_crc = page_crc32(sent);
        std::cout << "[POST] " << (next == 1 ? "cw" : "cr") << " slot=" << slot
                  << " id=" << sent.pkt_id << " CMD_lba=" << page.start_lba
                  << " dram_4k=" << data_block << " wire_nand_4k=" << wire
                  << " ioctl_bytes=" << (bias + uint64_t(wire) * sectors) * 512 << std::endl;
        active = true; // even an error may leave an in-flight request
        auto rc = io.write(page.start_lba, sectors, &sent);
        return rc == Status::Ok ? io.flush() : rc;
    }

    Status read_status(const DiskKey &key, uint16_t slot, void *buf, size_t n) override {
        if (!active || finished || !buf || key != plan.disk || slot != next || n != sizeof(sent))
            return Status::InvalidArg;
        DramPage got{};
        auto rc = io.read(page.start_lba, sectors, &got);
        if (rc != Status::Ok)
            return rc;
        const auto &q = got.packets[0];
        if (got.pkt_id != last_id || got.page_use != last_step || q.rsp_stu != last_rsp) {
            last_id = got.pkt_id;
            last_step = got.page_use;
            last_rsp = q.rsp_stu;
            std::cout << "[POLL] id=" << last_id << " step=" << last_step
                      << " rsp=" << last_rsp << std::endl;
        }
        // Firmware copies the submission CRC without updating it. Compare all
        // immutable bytes, including that CRC, before normalizing for run_cmd.
        if (got.pkt_id != sent.pkt_id || got.page_crc != sent.page_crc)
            return Status::Busy;
        const auto step = got.page_use;
        const auto rsp = q.rsp_stu;
        got.page_use = dram_page_to_dev;
        got.packets[0].rsp_stu = 0;
        if (std::memcmp(&got, &sent, 64 + 24) || step > dram_page_cplt || rsp > 7)
            return Status::Corruption;
        // The worker may still be executing after page_step becomes 3.
        if (step != dram_page_cplt || !rsp)
            return Status::Busy;
        DramPage done = original;
        done.page_use = dram_page_cplt;
        done.packets[0].rsp_stu = rsp;
        done.page_crc = page_crc32(done);
        std::memcpy(buf, &done, n);
        finished = true;
        return Status::Ok;
    }

    Status release_slot(const DiskKey &key, uint16_t slot) override {
        if (!active || !finished || key != plan.disk || slot != next)
            return Status::InvalidArg;
        // No zero write: that would enqueue another command. Never wrap.
        active = finished = false;
        ++next;
        return Status::Ok;
    }
};
} // namespace sdk_test
