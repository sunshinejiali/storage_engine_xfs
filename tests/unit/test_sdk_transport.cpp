#include "check.hpp"
#include "temp_dir.hpp"
#include "kvstore/dram_pool.hpp"
#include "kvstore/firmware_mover.hpp"
#include "kvstore/sdk_cmd_transport.hpp"
#include "../../tools/include/sdk_test_target.hpp"
#include <cstring>
#include <sstream>

using namespace kvse;
namespace {
// Emulate the SDK's single-packet reply. The device echoes the submitted CRC.
struct Queue final : IDeviceIo {
    DramPage sent{};
    uint64_t last_lba{};
    uint8_t reply{dram_rsp_ok};
    bool echo{}, dirty_tail{}, progress{};
    unsigned posts{};
    Status write(uint64_t lba, uint32_t count, const void *data) override {
        CHECK(count == 8);
        std::memcpy(&sent, data, sizeof(sent));
        last_lba = lba;
        ++posts;
        return Status::Ok;
    }
    Status read(uint64_t lba, uint32_t count, void *data) override {
        CHECK(count == 8);
        if (echo && lba != last_lba) {
            std::memset(data, 0, sizeof(sent));
            return Status::Ok;
        }
        CHECK(lba == last_lba);
        auto done = sent;
        if (!echo) {
            done.page_use = dram_page_cplt;
            done.packets[0].rsp_stu = reply;
        }
        if (dirty_tail) done.padding[0] = 0xa5;
        if (progress) done.page_use = dram_page_in_proc;
        std::memcpy(data, &done, sizeof(done));
        return Status::Ok;
    }
    Status flush() override { return Status::Ok; }
};
// Simulate a read-only DCMA ring while the CMD LBA echoes the request.
struct Ring final : IDeviceIo {
    Queue &queue;
    enum Mode { Complete, Stale, WrongAddress, NoResponse, Shifted, DirtyTail, Recomputed, BadCrc,
                Duplicate, UnsafeSlot, Late, ReadError, NoConsumer } mode;
    unsigned reads{};
    explicit Ring(Queue &q, Mode m) : queue(q), mode(m) {}
    Status write(uint64_t, uint32_t, const void *) override { throw std::logic_error("DCMA write"); }
    Status flush() override { throw std::logic_error("DCMA flush"); }
    Status read(uint64_t lba, uint32_t n, void *buf) override {
        CHECK(lba >= 16384 && (lba - 16384) % 8 == 0 && (n == 8 || n == 8192));
        const auto start = (lba - 16384) / 8;
        CHECK(start + n / 8 <= 1024);
        auto *out = static_cast<DramPage *>(buf);
        std::memset(buf, 0, size_t(n) * 512);
        if (!queue.posts) {
            CHECK(start == 0 && n == 8192);
            out[99].pkt_id = 42; // prior tag even outside the expected slot
            return Status::Ok;
        }
        if (mode == ReadError) return Status::IoError;
        if (mode == NoConsumer) return Status::Ok;
        ++reads;
        const auto slot = (mode == Shifted ? 7u : mode == UnsafeSlot ? 511u : 0u) + queue.posts - 1;
        if (start == slot + 1 && n == 8) return Status::Ok; // pre-read the next slot
        CHECK(slot >= start && slot < start + n / 8);
        auto page = queue.sent;
        if (mode == Stale) page.pkt_id = 42;
        if (mode == WrongAddress) ++page.packets[0].nand_lba;
        page.page_use = dram_page_cplt;
        page.packets[0].rsp_stu = mode == NoResponse || (mode == Late && reads == 1)
                                     ? dram_rsp_unuse : dram_rsp_ok;
        if (mode == Recomputed) page.page_crc = page_crc32(page);
        if (mode == BadCrc) page.page_crc ^= 1;
        out[slot - start] = page;
        if (mode == Duplicate) out[5] = page;
        return Status::Ok;
    }
};

// No preflight failure may reach CMD or touch DATA before the NAND marker matches.
void probe_preflight(const NamespaceLayout &layout) {
    struct Mapping final : IExtentResolver {
        uint64_t lba{};
        Status refresh_index() override { return Status::Ok; }
        Status resolve_file(const std::string &, uint64_t bytes,
                            std::vector<PhysicalExtent> &out) override {
            out = {{0, bytes, lba, bytes / 512, 0}};
            return Status::Ok;
        }
    } mapping;
    struct Source final : IDeviceIo {
        unsigned reads{};
        Status result{};
        Status read(uint64_t, uint32_t count, void *data) override {
            ++reads;
            std::memset(data, 0, count * 512);
            return result;
        }
        Status write(uint64_t, uint32_t, const void *) override { throw std::logic_error("write"); }
        Status flush() override { throw std::logic_error("flush"); }
    };
    auto check = [&](uint64_t lba, Status read, Status expected, unsigned reads) {
        demo::TempDir temp;
        XfsFilePool pool({temp.path.string(), kIoAlign});
        CHECK(pool.initialize() == Status::Ok);
        DramPool dram(layout);
        auto cmd = std::make_shared<Queue>();
        auto data = std::make_shared<Source>();
        auto nand = std::make_shared<Source>();
        mapping.lba = lba;
        nand->result = read;
        FirmwareMover mover({0, 2, 1}, layout, cmd, data, nand);
        CHECK(mover.start(dram, pool, mapping) == expected);
        CHECK(!mover.ready() && !mover.uncertain() && !cmd->posts);
        CHECK(nand->reads == reads && !data->reads);
    };
    check(layout.nand.base_lba - 8, Status::Ok, Status::InvalidArg, 0);
    check(layout.nand.base_lba, Status::IoError, Status::IoError, 1);
    check(layout.nand.base_lba, Status::Ok, Status::Corruption, 1);
}

void nand_pool_prefix(const NamespaceLayout &layout) {
    struct Mapping final : IExtentResolver {
        uint64_t start{}, base{};
        unsigned calls{};
        Status refresh_index() override { return Status::Ok; }
        Status resolve_file(const std::string &, uint64_t bytes,
                            std::vector<PhysicalExtent> &out) override {
            const auto n = bytes / 512;
            switch (++calls) {
            case 1: // Actual P9 allocation: physical blocks 24..1047.
                out = {{0, bytes, start + 24 * 8, n, 0}};
                break;
            case 2: // File starts in range, but its second extent is reserved.
                out = {{0, 4096, base, 8, 0}, {4096, bytes - 4096, start, n - 8, 0}};
                break;
            case 3: // The first usable block is valid.
                out = {{0, bytes, base, n, 0}};
                break;
            case 4:
                return Status::IoError;
            default:
                out = {{0, bytes, start, n, 0}};
            }
            return Status::Ok;
        }
    };
    auto map = std::make_shared<Mapping>();
    map->start = layout.nand_partition.start_lba;
    map->base = layout.nand.base_lba;
    demo::TempDir tmp;
    XfsFilePool pool({tmp.path.string()}, layout, map);
    CHECK(pool.initialize() == Status::Ok);
    ChunkId id{};
    std::string path;
    CHECK(pool.acquire(4096, id, path) == Status::Ok);
    CHECK(id == 3 && path == (tmp.path / "chunk-3.bin").string());
    CHECK(pool.release(1) == Status::VersionMismatch);
    CHECK(pool.release(2) == Status::VersionMismatch);
    CHECK(pool.release(id) == Status::Ok);
    CHECK(pool.acquire(4096, id, path) == Status::IoError && map->calls == 4);
    XfsFilePool small({(tmp.path / "small").string(), 8192}, layout, map);
    CHECK(small.initialize() == Status::Ok);
    CHECK(small.acquire(8192, id, path) == Status::OutOfSpace && map->calls == 12);
}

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
    CHECK(raw_dram_allowed(l, "blocked", ""));
    CHECK(!raw_dram_allowed(l, "blocked", "/dev/ublkb2p8@67108864"));
    d.issue = "mounted";
    CHECK(!allowed());
    d.issue.clear();
    ++l.dram.base_lba;
    CHECK(!allowed());
    --l.dram.base_lba;
    --l.dram_partition.lba_count;
    CHECK(!allowed());

    // Observed P8/P9 geometry. A signature needs an explicit per-run target.
    d.mountpoint = "/mnt/nvme-ublk-p9";
    l.dram_partition = {"/dev/ublkb2p8", 8, 67108864, 6291456, 512};
    l.nand_partition = {"/dev/ublkb2p9", 9, 73400320, 996145152, 512};
    l.namespace_lbas = 1073741824;
    l.cmd.base_lba = 67108864 + 64 * 2048;
    l.dram.base_lba = 67108864 + 68 * 2048;
    l.nand = {73400320 + 8192, 996145152 / 8 - 1024};
    CHECK(allowed());
    probe_preflight(l);
    nand_pool_prefix(l);
    CHECK(!raw_dram_allowed(l, "blocked", ""));
    CHECK(raw_dram_allowed(l, "blocked", "/dev/ublkb2p8@67108864"));
    CHECK(!raw_dram_allowed(l, "blocked", "/dev/ublkb2p9@73400320"));
    CHECK(!raw_dram_allowed(l, "blocked", "/dev/ublkb2p8@67108872"));
    CHECK(!raw_dram_allowed(l, "unknown", "/dev/ublkb2p8@67108864"));
    CHECK(raw_dram_allowed(l, "no-signature", ""));
    CHECK(!raw_dram_allowed(l, "no-signature", "/dev/ublkb2p5@54687744"));
    std::istringstream current("8 67108864 6291456 9 73400320 996145152");
    std::istringstream stale("8 67108864 6291456 9 73400328 996145152");
    CHECK(matches_setup(current, l) && !matches_setup(stale, l));
    d.mountpoint = "/mnt/nvme-ublk-p6";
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
    auto exercise = [&](Ring::Mode mode, Status expected) {
        auto echo = std::make_shared<Queue>();
        echo->echo = true;
        echo->dirty_tail = mode == Ring::DirtyTail;
        echo->progress = mode == Ring::Recomputed;
        auto ring = std::make_shared<Ring>(*echo, mode);
        SdkCmdTransport session({0, 2, 1}, layout, echo, 42, ring);
        auto issue = [&](MoveDirection direction) {
            return session.transfer(direction, {24576, 8}, {41064, 8}, 40);
        };
        CHECK(issue(MoveDirection::Load) == expected);
        CHECK(echo->sent.pkt_id == 43 && echo->posts == 1);
        CHECK(session.uncertain() == (expected != Status::Ok));
        if (expected != Status::Ok) {
            CHECK(issue(MoveDirection::Offload) == Status::Busy && echo->posts == 1);
        } else if (mode == Ring::Shifted) {
            CHECK(issue(MoveDirection::Offload) == Status::Ok);
            CHECK(issue(MoveDirection::Load) == Status::Ok);
            CHECK(echo->posts == 3 && echo->last_lba == 8208);
        }
        if (mode == Ring::Late) CHECK(ring->reads >= 2);
    };
    for (auto mode : {Ring::Complete, Ring::Shifted, Ring::DirtyTail, Ring::Recomputed, Ring::Late})
        exercise(mode, Status::Ok);
    for (auto mode : {Ring::Stale, Ring::NoResponse, Ring::BadCrc, Ring::NoConsumer})
        exercise(mode, Status::Timeout);
    for (auto mode : {Ring::WrongAddress, Ring::Duplicate, Ring::UnsafeSlot})
        exercise(mode, Status::Corruption);
    exercise(Ring::ReadError, Status::IoError);
}
