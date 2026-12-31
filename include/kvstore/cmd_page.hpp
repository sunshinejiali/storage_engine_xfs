#pragma once
#include "types.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
namespace kvse {
#pragma pack(push, 1)
// CMD的地址规则
/*
cmd.dram_lba = dram_region_offset_4k;
cmd.nand_lba = nand_region_offset_4k;
cmd.lba_size = transfer_bytes / 4096;
*/
enum dram_cmd_type : uint8_t {
    dram_cmd_unuse = 0,
    dram_cmd_read = 1,
    dram_cmd_write = 2,
    dram_cmd_end = 3,
};
struct DramPacket {
    uint8_t pkt_type; // enum dram_cmd_type
    uint8_t rsp_stu;  // enum dram_rsp_stu
    uint8_t reserved[2];
    uint32_t dram_lba; // DRAM_DATA 区域内的相对 4KiB block offset
    uint32_t nand_lba; // NAND 区域内的相对 4KiB block offset
    uint32_t lba_size;  // 传输长度，单位 4KiB block
    uint8_t reserved2[8];
};
struct alignas(4096) DramPage {
    uint16_t pkt_id;   // request tag echoed by firmware
    uint8_t page_use;  // enum dram_pkt_step
    uint8_t pkt_sum;   // number of packets in page
    uint32_t page_crc; // CRC32 of the page
    uint8_t page_reserved[56];
    DramPacket packets[kCmdPackets];
    uint8_t padding[4096 - 64 - kCmdPackets * sizeof(DramPacket)];
};
enum dram_pkt_step {
    dram_page_unuse = 0,
    dram_page_to_dev,  // host write data
    dram_page_in_proc, // device in process
    dram_page_cplt,    // device update completed
    dram_page_max_step,
};
enum dram_rsp_stu : uint8_t {
    dram_rsp_unuse = 0,
    dram_rsp_ok,
    dram_rsp_type_err,
    dram_rsp_lba_err,
    dram_rsp_size_err,
    dram_rsp_raw_err,
    dram_rsp_io_err,
    dram_rsp_timeout_err,
    dram_rsp_max_err,
};
#pragma pack(pop)
static_assert(sizeof(DramPacket) == 24);
static_assert(offsetof(DramPage, padding) == 3088);
static_assert(sizeof(DramPage) == 4096);

static_assert(offsetof(DramPacket, pkt_type) == 0);
static_assert(offsetof(DramPacket, rsp_stu) == 1);
static_assert(offsetof(DramPacket, dram_lba) == 4);
static_assert(offsetof(DramPacket, nand_lba) == 8);
static_assert(offsetof(DramPacket, lba_size) == 12);
static_assert(offsetof(DramPacket, reserved2) == 16);
struct CmdPageRef {
    DiskKey disk;
    uint64_t session{};
    uint16_t slot{};
    uint64_t generation{};
};
uint32_t page_crc32(const DramPage &page);
Status validate_packet(const DramPacket &, uint64_t dram_capacity_lbas,
                       uint64_t nand_capacity_lbas);
Status validate_page(const DramPage &, uint64_t dram_capacity_lbas,
                     uint64_t nand_capacity_lbas);
} // namespace kvse
