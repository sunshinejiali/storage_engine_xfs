#include "check.hpp"
#include "kvstore/sdk_cmd_transport.hpp"
#include "../../tools/include/sdk_test_target.hpp"
#include <cstring>

using namespace kvse;
namespace {
// Emulate the SDK's single-packet reply. The device echoes the submitted CRC.
struct Queue final : IDeviceIo {
    DramPage sent{};
    uint64_t last_lba{};
    uint8_t reply{dram_rsp_ok};
    bool echo{};
    Status write(uint64_t lba, uint32_t count, const void *data) override {
        CHECK(count == 8);
        std::memcpy(&sent, data, sizeof(sent));
        last_lba = lba;
        return Status::Ok;
    }
    Status read(uint64_t lba, uint32_t count, void *data) override {
        CHECK(lba == last_lba && count == 8);
        auto done = sent;
        if (!echo) {
            done.page_use = dram_page_cplt;
            done.packets[0].rsp_stu = reply;
        }
        std::memcpy(data, &done, sizeof(done));
        return Status::Ok;
    }
    Status flush() override { return Status::Ok; }
};
// Simulate a read-only DCMA ring while the CMD LBA echoes the request.
struct Ring final : IDeviceIo {
    Queue &queue;
    enum Mode { Complete, Stale, WrongAddress, NoResponse } mode;
    explicit Ring(Queue &q, Mode m) : queue(q), mode(m) {}
    Status write(uint64_t, uint32_t, const void *) override { throw std::logic_error("DCMA write"); }
    Status flush() override { throw std::logic_error("DCMA flush"); }
    Status read(uint64_t lba, uint32_t n, void *buf) override {
        CHECK(lba == 16384 && n == 8);
        auto page = queue.sent;
        if (!queue.last_lba || mode == Stale) page.pkt_id = 42;
        if (mode == WrongAddress) ++page.packets[0].nand_lba;
        page.page_use = dram_page_cplt;
        page.packets[0].rsp_stu = mode == NoResponse ? dram_rsp_unuse : dram_rsp_ok;
        std::memcpy(buf, &page, sizeof(page));
        return Status::Ok;
    }
};

void dedicated_layout() {
    UblkDevice d{};
    d.id = 2;
    d.device = "/dev/ublkb2";
    d.homi = {"0000:02:00.0", 1, 1};
    d.mountpoint = "/mnt/nvme-ublk-p6";
    d.layout_status = Status::Ok;
    auto &l = d.layout;
    l.dram_partition = {"/dev/ublkb2p5", 5, 54687744, 6291456, 512};
    l.nand_partition = {"/dev/ublkb2p6", 6, 60979200, 1012760576, 512};
    l.namespace_lbas = 60979200 + 1012760576;
    l.cmd = {54818816, 1024};
    l.dram = {54827008, 392192};
    l.nand = {60987392, 126594048};
    const auto allowed = [&] { return dedicated_dram_disk(d, "YFZZLU0EXHSZBC46"); };
    CHECK(allowed() && !dedicated_dram_disk(d, "other-device"));
    d.issue = "mounted";
    CHECK(!allowed());
    d.issue.clear();
    ++l.dram.base_lba;
    CHECK(!allowed());
    --l.dram.base_lba;
    --l.dram_partition.lba_count;
    CHECK(!allowed());
}
} // namespace

int main() {
    dedicated_layout();
    NamespaceLayout layout{};
    layout.dram_partition.lba_bytes = layout.nand_partition.lba_bytes = 512;
    layout.cmd = {8192, 1024};
    layout.dram = {16384, 1024};
    layout.nand_partition.start_lba = 32768;
    layout.nand_partition.lba_count = 40960;
    layout.nand = {40960, 4096};
    auto queue = std::make_shared<Queue>();
    SdkCmdTransport transport({0, 2, 1}, layout, queue, 42);
    auto transfer = [&](MoveDirection dir) {
        return transport.transfer(dir, {16392, 8}, {41064, 8});
    };
    // P6 block 1023 is reserved. Reject the request before any I/O or slot advance.
    CHECK(transport.transfer(MoveDirection::Offload, {16392, 8}, {40952, 8}) == Status::InvalidArg);
    CHECK(queue->last_lba == 0 && !transport.uncertain());
    CHECK(transfer(MoveDirection::Offload) == Status::Ok);
    CHECK(queue->last_lba == 8192 && queue->sent.pkt_id == 42);
    auto &p = queue->sent.packets[0];
    CHECK(p.pkt_type == dram_cmd_write && p.dram_lba == 1 && p.nand_lba == 13 && p.lba_size == 1);
    CHECK(transfer(MoveDirection::Load) == Status::Ok);
    CHECK(queue->last_lba == 8200 && queue->sent.pkt_id == 43 && p.pkt_type == dram_cmd_read);
    CHECK(!transport.uncertain());
    // Literal region offsets are safe here because Queue has no backing device.
    // Hardware uses an allocated DATA window and a leased XFS file instead.
    NamespaceRange first{}, sixth{};
    CHECK(layout.dram_range(0, 2, first) == Status::Ok);
    CHECK(layout.dram_range(6, 2, sixth) == Status::Ok);
    const NamespaceRange nand{layout.nand.base_lba, 16}; // two 4 KiB blocks at 512 B/LBA
    CHECK(transport.transfer(MoveDirection::Offload, first, nand) == Status::Ok);
    CHECK(p.pkt_type == dram_cmd_write && p.dram_lba == 0 && p.nand_lba == 0 && p.lba_size == 2);
    CHECK(transport.transfer(MoveDirection::Load, sixth, nand) == Status::Ok);
    CHECK(p.pkt_type == dram_cmd_read && p.dram_lba == 6 && p.nand_lba == 0 && p.lba_size == 2);
    queue->reply = dram_rsp_timeout_err;
    CHECK(transfer(MoveDirection::Load) == Status::Timeout);
    CHECK(transport.uncertain());
    CHECK(transfer(MoveDirection::Offload) == Status::Busy);
    layout.dram.capacity_4k = 2048;
    for (auto mode : {Ring::Complete, Ring::Stale, Ring::WrongAddress, Ring::NoResponse}) {
        auto echo = std::make_shared<Queue>();
        echo->echo = true;
        auto ring = std::make_shared<Ring>(*echo, mode);
        SdkCmdTransport session({0, 2, 1}, layout, echo, 42, ring);
        const auto result = session.transfer(MoveDirection::Load, {24576, 8}, {41064, 8}, 10);
        CHECK(echo->sent.pkt_id == 43);
        CHECK(result == (mode == Ring::Complete ? Status::Ok :
                         mode == Ring::WrongAddress ? Status::Corruption : Status::Timeout));
        CHECK(session.uncertain() == (mode != Ring::Complete));
    }
}
