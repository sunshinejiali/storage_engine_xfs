#include "kvstore/cmd_page.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {
using namespace kvse;
constexpr uint64_t kBlockBytes = kIoAlign;
constexpr uint32_t kDramBlocks = 16;
constexpr uint32_t kNandBlocks = 32;

class MockDramNand {
public:
    MockDramNand()
        : dram_(static_cast<size_t>(kDramBlocks) * kBlockBytes, 0),
          nand_(static_cast<size_t>(kNandBlocks) * kBlockBytes, 0) {}

    std::vector<uint8_t> &dram() { return dram_; }

    // Firmware CMD semantics: write/cw = DRAM->NAND; read/cr = NAND->DRAM.
    Status execute(DramPage &page) {
        if (page.page_use != dram_page_to_dev || page.pkt_sum == 0 ||
            page.pkt_sum > kCmdPackets || page.page_crc != page_crc32(page))
            return Status::Corruption;

        page.page_use = dram_page_in_proc;
        for (uint16_t i = 0; i < page.pkt_sum; ++i) {
            auto &pkt = page.packets[i];
            if (validate_packet(pkt, kDramBlocks, kNandBlocks) != Status::Ok) {
                pkt.rsp_stu = dram_rsp_lba_err;
                continue;
            }
            const size_t doff = static_cast<size_t>(pkt.dram_lba) * kBlockBytes;
            const size_t noff = static_cast<size_t>(pkt.nand_lba) * kBlockBytes;
            const size_t len = static_cast<size_t>(pkt.lba_size) * kBlockBytes;
            if (pkt.pkt_type == dram_cmd_write) {
                std::memcpy(nand_.data() + noff, dram_.data() + doff, len);
                pkt.rsp_stu = dram_rsp_ok;
            } else if (pkt.pkt_type == dram_cmd_read) {
                std::memcpy(dram_.data() + doff, nand_.data() + noff, len);
                pkt.rsp_stu = dram_rsp_ok;
            } else {
                pkt.rsp_stu = dram_rsp_type_err;
            }
        }
        page.page_use = dram_page_cplt;
        page.page_crc = page_crc32(page);
        return Status::Ok;
    }

private:
    std::vector<uint8_t> dram_;
    std::vector<uint8_t> nand_;
};

DramPage make_page(uint8_t command, uint32_t dram_lba,
                   uint32_t nand_lba, uint32_t blocks) {
    DramPage page{};
    page.pkt_id = 0;
    page.page_use = dram_page_to_dev;
    page.pkt_sum = 1;
    auto &pkt = page.packets[0];
    pkt.pkt_type = command;
    pkt.rsp_stu = dram_rsp_unuse;
    pkt.dram_lba = dram_lba;
    pkt.nand_lba = nand_lba;
    pkt.lba_size = blocks;
    page.page_crc = page_crc32(page);
    return page;
}

bool all_packets_ok(const DramPage &page) {
    if (page.page_use != dram_page_cplt) return false;
    for (uint16_t i = 0; i < page.pkt_sum; ++i)
        if (page.packets[i].rsp_stu != dram_rsp_ok) return false;
    return true;
}

void fill_pattern(std::vector<uint8_t> &buffer) {
    for (size_t i = 0; i < buffer.size(); ++i)
        buffer[i] = static_cast<uint8_t>(
            (i * 131u + (i >> 3u) * 17u + 0x2du) & 0xffu);
}

bool check(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "[FAIL] " << message << '\n';
        return false;
    }
    std::cout << "[PASS] " << message << '\n';
    return true;
}
} // namespace

int main() {
    using namespace kvse;
    MockDramNand device;
    constexpr uint32_t dram_lba = 0;
    constexpr uint32_t nand_lba = 6;
    constexpr uint32_t blocks = 1;
    constexpr size_t bytes = static_cast<size_t>(blocks) * kBlockBytes;
    constexpr size_t dram_offset = static_cast<size_t>(dram_lba) * kBlockBytes;

    std::vector<uint8_t> expected(bytes);
    fill_pattern(expected);
    std::copy(expected.begin(), expected.end(),
              device.dram().begin() + static_cast<std::ptrdiff_t>(dram_offset));

    std::cout << "=== Mock cw/cr round-trip ===\n"
              << "DRAM region-relative LBA : " << dram_lba << '\n'
              << "NAND region-relative LBA : " << nand_lba << '\n'
              << "Length                   : " << blocks << " x 4 KiB = "
              << bytes << " bytes\n";

    auto cw = make_page(dram_cmd_write, dram_lba, nand_lba, blocks);
    if (!check(validate_page(cw, kDramBlocks, kNandBlocks) == Status::Ok,
               "cw CMD Page validates")) return 1;
    if (!check(device.execute(cw) == Status::Ok && all_packets_ok(cw),
               "cw copies DRAM to NAND and reports rsp_stu=OK")) return 1;

    std::fill(device.dram().begin() + static_cast<std::ptrdiff_t>(dram_offset),
              device.dram().begin() +
                  static_cast<std::ptrdiff_t>(dram_offset + bytes), 0xA5);
    if (!check(!std::equal(expected.begin(), expected.end(),
                           device.dram().begin() +
                               static_cast<std::ptrdiff_t>(dram_offset)),
               "DRAM source overwritten before cr")) return 1;

    auto cr = make_page(dram_cmd_read, dram_lba, nand_lba, blocks);
    if (!check(validate_page(cr, kDramBlocks, kNandBlocks) == Status::Ok,
               "cr CMD Page validates")) return 1;
    if (!check(device.execute(cr) == Status::Ok && all_packets_ok(cr),
               "cr copies NAND back to DRAM and reports rsp_stu=OK")) return 1;

    const auto actual = device.dram().begin() +
                        static_cast<std::ptrdiff_t>(dram_offset);
    if (!check(std::equal(expected.begin(), expected.end(), actual),
               "4 KiB block compares byte-for-byte after cw -> cr")) return 1;

    auto bad = make_page(dram_cmd_write, kDramBlocks - 1, nand_lba, 2);
    if (!check(validate_page(bad, kDramBlocks, kNandBlocks) ==
                   Status::InvalidArg,
               "out-of-range packet is rejected")) return 1;

    std::cout << "=== RESULT: MOCK_CW_CR_PASS ===\n"
              << "Note: software model only; no NVMe namespace or firmware CMD "
                 "queue was accessed.\n";
    return 0;
}
