#include "kvstore/cmd_page.hpp"
namespace kvse {
uint32_t page_crc32(const DramPage &p) {
    const auto *b = reinterpret_cast<const uint8_t *>(&p);
    uint32_t c = ~0u;
    for (size_t i = 0; i < sizeof(DramPage); ++i) {
        if (i >= offsetof(DramPage, page_crc) &&
            i < offsetof(DramPage, page_crc) + 4)
            continue;
        c ^= b[i];
        for (int j = 0; j < 8; ++j)
            c = (c >> 1) ^ (0xedb88320u & -(c & 1u));
    }
    return ~c;
}
bool valid_dram_cmd_type(uint8_t type) {
    return type == dram_cmd_read || type == dram_cmd_write;
}
Status validate_packet(const DramPacket &p, uint64_t db, uint64_t dn,
                       uint64_t nb, uint64_t nn) {
    if (!valid_dram_cmd_type(p.pkt_type)) {
        return Status::InvalidArg;
    }

    if (p.lba_size == 0) {
        return Status::InvalidArg;
    }
    uint64_t de = uint64_t(p.dram_lba) + p.lba_size,
             ne = uint64_t(p.nand_lba) + p.lba_size;
    if (p.dram_lba < db || de > db + dn || p.nand_lba < nb || ne > nb + nn)
        return Status::InvalidArg;
    return Status::Ok;
}
bool valid_dram_rsp_status(uint8_t status) {
    switch (status) {
    case dram_rsp_unuse:
    case dram_rsp_ok:
    case dram_rsp_type_err:
    case dram_rsp_lba_err:
    case dram_rsp_size_err:
    case dram_rsp_max_err:
        return true;
    default:
        return false;
    }
}
} // namespace kvse
