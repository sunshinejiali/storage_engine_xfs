#include "kvstore/sdk_cmd_transport.hpp"
#include <bit>
#include <bitset>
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
    if (slot_ >= 511 || reply_slot_ >= 511)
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
    if (!ring_.empty())
        std::vector<DramPage>().swap(ring_);
    if (st != Status::Ok)
        std::fprintf(stderr, "[CMD] status=%d pending=%d polls=%u reply_slot=%u\n",
                     int(st), int(pending_), polls_, unsigned(reply_slot_));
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
    polls_ = 0;
    use_dcma_ = dcma_ && p.dram_lba >= NamespaceLayout::cmd_slots;
    if (use_dcma_) {
        auto rc = prepare_reply();
        if (rc != Status::Ok)
            return rc;
    }
    sent_.pkt_id = tag_++;
    sent_.page_crc = page_crc32(sent_);
    last_id_ = last_step_ = last_rsp_ = -1;
    std::fprintf(stderr, "[POST] %s slot=%u id=%u CMD_lba=%llu dram_4k=%u "
                 "nand_4k=%u blocks=%u NAND_bytes=0x%llx\n",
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

// The SDK copies the request to cmd_page[head]. The host submission LBA
// does not select head. Inspect only the ring reserved by FirmwareMover.
Status SdkCmdTransport::read_ring() {
    NamespaceRange region{};
    if (layout_.dram_range(0, NamespaceLayout::cmd_slots, region) != Status::Ok)
        return Status::InvalidArg;
    return dcma_->read(region.start_lba, static_cast<uint32_t>(region.lba_count), ring_.data());
}

Status SdkCmdTransport::read_reply(DramPage &page) {
    NamespaceRange range{};
    if (layout_.dram_range(reply_slot_, 1, range) != Status::Ok)
        return Status::InvalidArg;
    return dcma_->read(range.start_lba, static_cast<uint32_t>(range.lba_count), &page);
}

Status SdkCmdTransport::prepare_reply() {
    // On the initial CR, choose a tag absent from every candidate *before*
    // submission. Later requests poll just the next slot in the same session.
    DramPage before{};
    auto rc = io_->read(page_.start_lba, static_cast<uint32_t>(page_.lba_count), &before);
    if (rc != Status::Ok)
        return rc;
    std::bitset<65536> occupied;
    occupied.set(before.pkt_id);
    if (!slot_) {
        // Allocate once before POST. The first probe reuses this buffer.
        ring_.resize(NamespaceLayout::cmd_slots);
        rc = read_ring();
        if (rc != Status::Ok)
            return rc;
        for (const auto &p : ring_)
            occupied.set(p.pkt_id);
    } else {
        rc = read_reply(before);
        if (rc != Status::Ok)
            return rc;
        occupied.set(before.pkt_id);
    }
    while (!tag_ || occupied.test(tag_))
        ++tag_;
    return Status::Ok;
}

Status SdkCmdTransport::decode(const DramPage &page) const {
    if (page.pkt_id != sent_.pkt_id)
        return Status::Busy;
    const auto step = page.page_use;
    const auto rsp = page.packets[0].rsp_stu;
    // The SDK echoes the original CRC. Also accept a properly checksummed
    // completion, but never a different command with the same 16-bit tag.
    if (page.page_crc != sent_.page_crc && page.page_crc != page_crc32(page))
        return Status::Busy;
    auto normalized = page;
    normalized.page_use = dram_page_to_dev;
    normalized.packets[0].rsp_stu = dram_rsp_unuse;
    normalized.page_crc = sent_.page_crc;
    if (std::memcmp(&normalized, &sent_, offsetof(DramPage, packets) + sizeof(DramPacket)) ||
        step >= dram_page_max_step || rsp >= dram_rsp_max_err)
        return Status::Corruption;
    // page_step can reach 3 before the worker stores the packet status.
    if (step != dram_page_cplt || rsp == dram_rsp_unuse)
        return Status::Busy;
    return rsp == dram_rsp_timeout_err ? Status::Timeout : Status::Ok;
}

Status SdkCmdTransport::read_status(const DiskKey &key, uint16_t slot,
                                    void *buf, size_t n) {
    if (!pending_ || completed_ || !buf || n != sizeof(sent_) ||
        key != disk_ || slot != slot_)
        return Status::InvalidArg;
    ++polls_;
    DramPage got{};
    auto rc = io_->read(page_.start_lba, static_cast<uint32_t>(page_.lba_count), &got);
    if (rc != Status::Ok)
        return rc;
    if (got.pkt_id != last_id_ || got.page_use != last_step_ || got.packets[0].rsp_stu != last_rsp_) {
        last_id_ = got.pkt_id;
        last_step_ = got.page_use;
        last_rsp_ = got.packets[0].rsp_stu;
        std::fprintf(stderr, "[POLL] slot=%u id=%d step=%d rsp=%d echo=%d crc_match=%d\n",
                     unsigned(slot), last_id_, last_step_, last_rsp_,
                     !std::memcmp(&got, &sent_, sizeof(got)), got.page_crc == sent_.page_crc);
    }
    rc = decode(got);
    // Never gate DCMA reads on equality of all 4096 bytes. The device may
    // copy only the active prefix, or leave a stale submission page visible.
    if (use_dcma_ && rc == Status::Busy) {
        // Only the first CR may discover a different device head. A snapshot
        // is bounded to the reserved 4 MiB and never triggers a second POST.
        // Back off full scans while the worker starts. Once located, read
        // a single 4 KiB page even when the packet response is still zero.
        const bool scan = !ring_.empty() && sent_.packets[0].pkt_type == dram_cmd_read &&
                          (polls_ == 1 || (polls_ >= 16 && std::has_single_bit(polls_)));
        if (scan) {
            rc = read_ring();
            if (rc != Status::Ok)
                return rc;
            unsigned matches = 0;
            for (size_t i = 0; i < ring_.size(); ++i) {
                if (ring_[i].pkt_id != sent_.pkt_id)
                    continue;
                if (++matches > 1 || i >= 511) {
                    std::fprintf(stderr, "[STOP] ambiguous or unsafe DCMA slot=%zu\n", i);
                    return Status::Corruption;
                }
                reply_slot_ = static_cast<uint16_t>(i);
            }
            got = ring_[reply_slot_];
            if (matches)
                std::vector<DramPage>().swap(ring_);
        } else {
            rc = read_reply(got);
            if (rc != Status::Ok)
                return rc;
        }
        rc = decode(got);
        if (polls_ == 1 || rc != Status::Busy || (scan && got.pkt_id == sent_.pkt_id))
            std::fprintf(stderr, "[DCMA] slot=%u id=%u step=%u rsp=%u crc_match=%d\n",
                         unsigned(reply_slot_), unsigned(got.pkt_id), unsigned(got.page_use),
                         unsigned(got.packets[0].rsp_stu), got.page_crc == sent_.page_crc);
    }
    if (rc != Status::Ok)
        return rc;
    const auto step = got.page_use;
    const auto rsp = got.packets[0].rsp_stu;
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
    ++reply_slot_;
    return Status::Ok;
}
} // namespace kvse
