#include "kvstore/cmd_page.hpp"
#include <limits>
namespace kvse {
namespace {
bool valid_type(uint8_t t) { return t == dram_cmd_read || t == dram_cmd_write; }
bool valid_status(uint8_t s) {
    return s == dram_rsp_unuse || s == dram_rsp_ok || s == dram_rsp_type_err ||
           s == dram_rsp_lba_err || s == dram_rsp_size_err ||
           s == dram_rsp_max_err;
}
bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i])
            return false;
    return true;
}
} // namespace
uint32_t page_crc32(const DramPage &p) {
    const auto *b = reinterpret_cast<const uint8_t *>(&p);
    uint32_t c = ~0u;
    for (size_t i = 0; i < sizeof(DramPage); ++i) {
        if (i >= offsetof(DramPage, page_crc) &&
            i < offsetof(DramPage, page_crc) + sizeof(p.page_crc))
            continue;
        c ^= b[i];
        for (int j = 0; j < 8; ++j)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}
Status validate_packet(const DramPacket &p, uint64_t dram_cap,
                       uint64_t nand_cap) {
    if (!valid_type(p.pkt_type) || !valid_status(p.rsp_stu) ||
        !all_zero(p.reserved, sizeof(p.reserved)) ||
        !all_zero(p.reserved2, sizeof(p.reserved2)) || p.lba_size == 0)
        return Status::InvalidArg;
    const uint64_t d = p.dram_lba, n = p.nand_lba, count = p.lba_size;
    if (d > dram_cap || count > dram_cap - d || n > nand_cap ||
        count > nand_cap - n)
        return Status::InvalidArg;
    return Status::Ok;
}
Status validate_page(const DramPage &p, uint64_t dram_cap, uint64_t nand_cap) {
    if (p.page_use >= dram_page_max_step || p.pkt_sum > kCmdPackets ||
        !all_zero(p.page_reserved, sizeof(p.page_reserved)) ||
        p.page_crc != page_crc32(p))
        return Status::Corruption;
    for (uint16_t i = 0; i < p.pkt_sum; ++i) {
        Status s = validate_packet(p.packets[i], dram_cap, nand_cap);
        if (s != Status::Ok)
            return s;
    }
    return Status::Ok;
}
} // namespace kvse
