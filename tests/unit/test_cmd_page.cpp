#include "check.hpp"
#include "kvstore/cmd_page.hpp"

using namespace kvse;

int main() {
    CHECK(encode_dram_cmd(MoveDirection::Offload) == dram_cmd_write);
    CHECK(encode_dram_cmd(MoveDirection::Load) == dram_cmd_read);
    DramPage page{};
    page.pkt_id = 42;
    page.page_use = dram_page_to_dev;
    page.pkt_sum = 1;
    auto &p = page.packets[0];
    p.pkt_type = dram_cmd_write;
    p.dram_lba = 100;
    p.nand_lba = 200;
    p.lba_size = 16;
    // Independent CRC-32 of bytes [0,4) and [8,4096) in the little-endian page.
    page.page_crc = 0x848a7cd1;
    CHECK(validate_page(page, 116, 216) == Status::Ok);
    CHECK(validate_page(page, 115, 216) == Status::InvalidArg);
    CHECK(validate_page(page, 116, 215) == Status::InvalidArg);
    ++page.pkt_id;
    CHECK(validate_page(page, 116, 216) == Status::Corruption);
    --page.pkt_id;
    --p.lba_size;
    CHECK(validate_page(page, 116, 216) == Status::Corruption);
    p.lba_size = 0;
    page.page_crc = page_crc32(page);
    CHECK(validate_page(page, 116, 216) == Status::InvalidArg);
}
