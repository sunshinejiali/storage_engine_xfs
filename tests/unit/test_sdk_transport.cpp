#include "check.hpp"
#include "kvstore/sdk_cmd_transport.hpp"
#include <cstring>

using namespace kvse;
namespace {
// Emulate the SDK's single-packet reply. The device echoes the submitted CRC.
struct Queue final : IDeviceIo {
    DramPage sent{};
    uint64_t last_lba{};
    uint8_t reply{dram_rsp_ok};
    Status write(uint64_t lba, uint32_t count, const void *data) override {
        CHECK(count == 8);
        std::memcpy(&sent, data, sizeof(sent));
        last_lba = lba;
        return Status::Ok;
    }
    Status read(uint64_t lba, uint32_t count, void *data) override {
        CHECK(lba == last_lba && count == 8);
        auto done = sent;
        done.page_use = dram_page_cplt;
        done.packets[0].rsp_stu = reply;
        std::memcpy(data, &done, sizeof(done));
        return Status::Ok;
    }
    Status flush() override { return Status::Ok; }
};
} // namespace

int main() {
    NamespaceLayout layout{};
    layout.dram_partition.lba_bytes = layout.nand_partition.lba_bytes = 512;
    layout.cmd = {8192, 1024};
    layout.dram = {16384, 1024};
    layout.nand_partition.start_lba = 32768;
    layout.nand = {32768, 4096};
    auto queue = std::make_shared<Queue>();
    SdkCmdTransport transport({0, 2, 1}, layout, queue, 42);
    auto transfer = [&](MoveDirection dir) {
        return transport.transfer(dir, {16392, 8}, {32872, 8});
    };
    CHECK(transfer(MoveDirection::Offload) == Status::Ok);
    CHECK(queue->last_lba == 8192 && queue->sent.pkt_id == 42);
    auto &p = queue->sent.packets[0];
    CHECK(p.pkt_type == dram_cmd_write && p.dram_lba == 1 && p.nand_lba == 13 && p.lba_size == 1);
    CHECK(transfer(MoveDirection::Load) == Status::Ok);
    CHECK(queue->last_lba == 8200 && queue->sent.pkt_id == 43 && p.pkt_type == dram_cmd_read);
    CHECK(!transport.uncertain());
    queue->reply = dram_rsp_timeout_err;
    CHECK(transfer(MoveDirection::Load) == Status::Timeout);
    CHECK(transport.uncertain());
    CHECK(transfer(MoveDirection::Offload) == Status::Busy);
}
