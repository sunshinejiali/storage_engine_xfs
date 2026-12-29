#pragma once

#include "cmd_page.hpp"
#include "namespace_layout.hpp"
#include "interfaces.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef KVSE_WITH_XAL
#include "xal_extent_resolver.hpp"
#include "xnvme_device.hpp"

namespace kvse {

// Direct DRAM_DATA access. Offset in 4 KiB blocks, length in bytes.
// The caller must own this DATA range. CMD and reserved areas are excluded.
Status dw(const XalContext &, uint64_t offset_4k, const void *, size_t bytes);
Status dr(const XalContext &, uint64_t offset_4k, void *, size_t bytes);

// Direct Namespace I/O against the physical extents of an existing XFS file.
// Caller must keep the file exclusive and its extents immutable for the whole
// operation. file_offset and bytes must be 4KiB aligned. The device adapter
// stages ordinary CPU buffers in DMA memory. Discard data on any failed read,
// including VersionMismatch returned by lease release.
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

Status make_cmd_transfer(const NamespaceLayout &, DiskKey, uint16_t slot,
                         NamespaceRange dram, NamespaceRange nand, CmdTransferConfig &);

// Firmware CMD path only. No xNVMe read/write is performed here.
// cw: DRAM -> NAND (dram_cmd_write); cr: NAND -> DRAM (dram_cmd_read).
Status cw(ICmdTransport &transport, const CmdTransferConfig &config);
Status cr(ICmdTransport &transport, const CmdTransferConfig &config);

} // namespace kvse