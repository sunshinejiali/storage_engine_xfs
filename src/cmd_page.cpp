#include "kvstore/cmd_page.hpp"
#include "kvstore/crc32.hpp"
namespace kvse {
namespace {
bool valid_type(uint8_t t) { return t == dram_cmd_read || t == dram_cmd_write; }
bool valid_status(uint8_t s) {
    return s < dram_rsp_max_err;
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
    // Firmware excludes the CRC field entirely, including its four bytes.
    constexpr size_t prefix = offsetof(DramPage, page_crc);
    constexpr size_t tail = prefix + sizeof(p.page_crc);
    return detail::crc32(b + tail, sizeof(p) - tail, detail::crc32(b, prefix));
}
Status validate_packet(const DramPacket &p, uint64_t dram_cap,
                       uint64_t nand_cap) {
    if (!valid_type(p.pkt_type) || !valid_status(p.rsp_stu) ||
        !all_zero(p.reserved, sizeof(p.reserved)) ||
        !all_zero(p.reserved2, sizeof(p.reserved2)) || p.lba_size == 0)
        return Status::InvalidArg;
    if (p.dram_lba > dram_cap ||
        p.lba_size > dram_cap - p.dram_lba ||
        p.nand_lba > nand_cap ||
        p.lba_size > nand_cap - p.nand_lba)
        return Status::InvalidArg;
    return Status::Ok;
}
Status validate_page(const DramPage &p, uint64_t dram_cap, uint64_t nand_cap) {
    if (p.page_use >= dram_page_max_step || p.pkt_sum > kCmdPackets ||
        !all_zero(p.padding, sizeof(p.padding)) ||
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
