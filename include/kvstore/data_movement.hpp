#pragma once

#include "cmd_page.hpp"
#include "interfaces.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef KVSE_WITH_XAL
#include "xal_extent_resolver.hpp"
#include "xnvme_device.hpp"

namespace kvse {

// Direct Namespace I/O against the physical extents of an existing XFS file.
// Caller must keep the file exclusive and its extents immutable for the whole
// operation. file_offset/bytes/data must be 4KiB aligned.
Status dw(IExtentResolver &resolver, XnvmeDeviceIo &device,
          const std::string &file_path, uint64_t file_offset,
          const void *data, size_t bytes);
Status dr(IExtentResolver &resolver, XnvmeDeviceIo &device,
          const std::string &file_path, uint64_t file_offset,
          void *data, size_t bytes);

} // namespace kvse
#endif // KVSE_WITH_XAL

namespace kvse {

struct CmdTransferConfig {
    DiskKey disk;
    uint16_t slot{};
    uint32_t dram_lba{};       // DRAM_DATA region-relative 4KiB block offset
    uint32_t nand_lba{};       // NAND region-relative 4KiB block offset
    uint32_t lba_size{};       // transfer length in 4KiB blocks
    uint64_t dram_capacity_4k{};
    uint64_t nand_capacity_4k{};
    uint32_t completion_timeout_ms{5000};
};

// Firmware CMD path only. No xNVMe read/write is performed here.
// cw: DRAM -> NAND (dram_cmd_write); cr: NAND -> DRAM (dram_cmd_read).
Status cw(ICmdTransport &transport, const CmdTransferConfig &config);
Status cr(ICmdTransport &transport, const CmdTransferConfig &config);

} // namespace kvse