#include "kvstore/sdk_cmd_transport.hpp"
#include <bit>
#include <cstdio>
#include <cstring>
#include <utility>

namespace kvse {
static_assert(std::endian::native == std::endian::little);
static_assert(offsetof(DramPage, packets) == 64 && sizeof(DramPage) == 4096);

SdkCmdTransport::SdkCmdTransport(DiskKey disk, const NamespaceLayout &layout,
                                 std::shared_ptr<IDeviceIo> io, uint16_t tag,
                                 std::shared_ptr<IDeviceIo> dcma)
    : disk_(disk), layout_(layout), io_(std::move(io)), dcma_(std::move(dcma)), tag_(tag) {}

bool SdkCmdTransport::uncertain() const {
    std::lock_guard lock(mutex_);
    return pending_;
}

Status SdkCmdTransport::transfer(MoveDirection direction, NamespaceRange dram,
                                 NamespaceRange nand, uint32_t timeout_ms) {
    std::lock_guard lock(mutex_);
    if (pending_)
        return Status::Busy;
    // Supplied dram_disk.cpp advances head modulo 1024 but tail modulo
    // SGL_MAX_CMD (512). Never send the request that would strand the tail.
    if (slot_ >= 511)
        return Status::OutOfSpace;
    if (!io_ || !timeout_ms || (direction != MoveDirection::Load &&
        direction != MoveDirection::Offload))
        return Status::InvalidArg;
    CmdTransferConfig cfg{};
    auto st = make_cmd_transfer(layout_, disk_, slot_, dram, nand, cfg);
    if (st != Status::Ok || cfg.lba_size > 1024)
        return Status::InvalidArg; // engine chunks are at most 4 MiB
    cfg.completion_timeout_ms = timeout_ms;
    st = direction == MoveDirection::Offload ? cw(*this, cfg) : cr(*this, cfg);
    if (st != Status::Ok)
        std::fprintf(stderr, "[CMD] status=%d pending=%d\n", int(st), int(pending_));
    return st;
}

Status SdkCmdTransport::submit(const DiskKey &key, uint16_t slot,
                               const void *buf, size_t n) {
    if (pending_ || !buf || n != sizeof(sent_) || key != disk_ || slot != slot_ ||
        layout_.cmd_page(slot, page_) != Status::Ok)
        return Status::InvalidArg;
    std::memcpy(&sent_, buf, n);
    const auto &p = sent_.packets[0];
    if (sent_.page_use != dram_page_to_dev || sent_.pkt_sum != 1 || p.rsp_stu ||
        validate_page(sent_, layout_.dram.capacity_4k, layout_.nand.capacity_4k) != Status::Ok)
        return Status::InvalidArg;
    // Some controllers echo the original submission on CMD reads. The SDK
    // updates cmd_page[slot] in DCMA. Never write that second view, and avoid
    // accepting an old reply if the random initial 16-bit tag was reused.
    use_dcma_ = false;
    if (dcma_ && p.dram_lba >= NamespaceLayout::cmd_slots &&
        layout_.dram_range(slot, 1, reply_) == Status::Ok) {
        DramPage before{};
        if (dcma_->read(reply_.start_lba, static_cast<uint32_t>(reply_.lba_count), &before)
            == Status::Ok) {
            if (before.pkt_id == tag_) ++tag_;
            use_dcma_ = true;
        }
    }
    sent_.pkt_id = tag_++;
    sent_.page_crc = page_crc32(sent_);
    last_id_ = last_step_ = last_rsp_ = -1;
    std::fprintf(stderr, "[POST] %s slot=%u id=%u CMD_lba=%llu dram_4k=%u "
                 "nand_4k=%u blocks=%u P6_bytes=0x%llx\n",
                 p.pkt_type == dram_cmd_write ? "cw" : "cr", unsigned(slot),
                 unsigned(sent_.pkt_id), (unsigned long long)page_.start_lba,
                 p.dram_lba, p.nand_lba, p.lba_size,
                 (unsigned long long)(NamespaceLayout::nand_reserved_4k + p.nand_lba) * kIoAlign);
    // A failed write/flush can be ambiguous. Keep the session blocked.
    pending_ = true;
    auto rc = io_->write(page_.start_lba, static_cast<uint32_t>(page_.lba_count), &sent_);
    if (rc != Status::Ok)
        return rc;
    return io_->flush();
}

Status SdkCmdTransport::read_status(const DiskKey &key, uint16_t slot,
                                    void *buf, size_t n) {
    if (!pending_ || completed_ || !buf || n != sizeof(sent_) ||
        key != disk_ || slot != slot_)
        return Status::InvalidArg;
    DramPage got{};
    auto rc = io_->read(page_.start_lba, static_cast<uint32_t>(page_.lba_count), &got);
    if (rc != Status::Ok)
        return rc;
    // Only consult the protected view for an exact, unchanged request echo.
    // A matching id, CRC, immutable packet and final status are still mandatory.
    if (use_dcma_ && !std::memcmp(&got, &sent_, sizeof(got))) {
        DramPage reply{};
        if (dcma_->read(reply_.start_lba, static_cast<uint32_t>(reply_.lba_count), &reply)
                == Status::Ok &&
            reply.pkt_id == sent_.pkt_id && reply.page_crc == sent_.page_crc &&
            reply.page_use == dram_page_cplt && reply.packets[0].rsp_stu != dram_rsp_unuse) {
            got = reply;
            std::fprintf(stderr, "[POLL] DCMA reply slot=%u lba=%llu\n", unsigned(slot),
                         (unsigned long long)reply_.start_lba);
        }
    }
    const auto step = got.page_use;
    const auto rsp = got.packets[0].rsp_stu;
    if (got.pkt_id != last_id_ || step != last_step_ || rsp != last_rsp_) {
        last_id_ = got.pkt_id;
        last_step_ = step;
        last_rsp_ = rsp;
        std::fprintf(stderr, "[POLL] slot=%u id=%d step=%d rsp=%d\n",
                     unsigned(slot), last_id_, last_step_, last_rsp_);
    }
    // The SDK echoes the request CRC. Only the first packet is submitted.
    if (got.pkt_id != sent_.pkt_id || got.page_crc != sent_.page_crc)
        return Status::Busy;
    got.page_use = dram_page_to_dev;
    got.packets[0].rsp_stu = dram_rsp_unuse;
    if (std::memcmp(&got, &sent_, offsetof(DramPage, packets) + sizeof(DramPacket)) ||
        step >= dram_page_max_step || rsp >= dram_rsp_max_err)
        return Status::Corruption;
    // The SDK dispatches a worker before setting page_step=3.
    if (step != dram_page_cplt || rsp == dram_rsp_unuse)
        return Status::Busy;
    if (rsp == dram_rsp_timeout_err)
        return Status::Timeout;
    // Normalize only the host copy after checking the actual firmware reply.
    DramPage done = sent_;
    done.page_use = step;
    done.packets[0].rsp_stu = rsp;
    done.page_crc = page_crc32(done);
    std::memcpy(buf, &done, sizeof(done));
    completed_ = true;
    return Status::Ok;
}

Status SdkCmdTransport::release_slot(const DiskKey &key, uint16_t slot) {
    if (!pending_ || !completed_ || key != disk_ || slot != slot_)
        return Status::InvalidArg;
    // Writing zeros would enqueue a new command. The device owns its ring.
    pending_ = completed_ = false;
    ++slot_;
    return Status::Ok;
}
} // namespace kvse
