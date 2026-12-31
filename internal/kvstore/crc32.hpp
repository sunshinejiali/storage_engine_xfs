#pragma once
#include <cstddef>
#include <cstdint>

namespace kvse::detail {
// Continue from the finalized CRC of the previous span, or zero for a new record.
inline uint32_t crc32(const uint8_t *data, size_t size, uint32_t previous = 0) {
    uint32_t crc = ~previous;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
} // namespace kvse::detail
