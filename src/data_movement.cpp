#include "kvstore/data_movement.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

#ifdef KVSE_WITH_XAL
#include <cerrno>
#include <sys/stat.h>
#endif

namespace kvse {
namespace {
Status run_cmd(ICmdTransport &transport, const CmdTransferConfig &cfg,
               uint8_t command) {
    if (cfg.slot >= NamespaceLayout::cmd_slots || !cfg.lba_size || !cfg.dram_capacity_4k || !cfg.nand_capacity_4k ||
        cfg.completion_timeout_ms == 0)
        return Status::InvalidArg;

    DramPage request{};
    request.pkt_id = 0;
    request.page_use = dram_page_to_dev;
    request.pkt_sum = 1;
    auto &pkt = request.packets[0];
    pkt.pkt_type = command;
    pkt.rsp_stu = dram_rsp_unuse;
    pkt.dram_lba = cfg.dram_lba;
    pkt.nand_lba = cfg.nand_lba;
    pkt.lba_size = cfg.lba_size;
    request.page_crc = page_crc32(request);

    const Status valid = validate_page(request, cfg.dram_capacity_4k,
                                       cfg.nand_capacity_4k);
    if (valid != Status::Ok)
        return valid;

    Status status = transport.submit(cfg.disk, cfg.slot, &request,
                                     sizeof(request));
    if (status != Status::Ok)
        return status;

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(cfg.completion_timeout_ms);
    DramPage completion{};
    bool completion_seen = false;
    do {
        status = transport.read_status(cfg.disk, cfg.slot, &completion,
                                       sizeof(completion));
        if (status == Status::Ok) {
            if (completion.page_use == dram_page_in_proc) {
                status = Status::Busy;
            } else if (completion.page_use != dram_page_cplt) {
                status = Status::Corruption;
                break;
            } else {
                completion_seen = true;
                if (completion.pkt_sum != 1 ||
                    completion.page_crc != page_crc32(completion)) {
                    status = Status::Corruption;
                } else if (completion.packets[0].rsp_stu != dram_rsp_ok) {
                    status = Status::IoError;
                }
                break;
            }
        }
        if (status != Status::Busy)
            break;
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    } while (std::chrono::steady_clock::now() < deadline);

    if (status == Status::Busy)
        status = Status::Timeout;

    // Never recycle a slot while firmware may still own it. On timeout or an
    // ambiguous transport error, leave it allocated for platform recovery.
    if (completion_seen) {
        const Status release_status =
            transport.release_slot(cfg.disk, cfg.slot);
        if (status == Status::Ok && release_status != Status::Ok)
            status = release_status;
    }
    return status;
}

#ifdef KVSE_WITH_XAL
Status file_size_bytes(const std::string &path, uint64_t &size) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || st.st_size < 0)
        return Status::IoError;
    size = static_cast<uint64_t>(st.st_size);
    return Status::Ok;
}

Status transfer_file(IExtentResolver &resolver, XnvmeDeviceIo &device,
                     const std::string &path, uint64_t file_offset,
                     void *buffer, size_t bytes, bool write) {
    if (path.empty() || !buffer || bytes == 0 || !aligned(file_offset) ||
        !aligned(bytes))
        return Status::InvalidArg;

    const uint32_t lba_bytes = device.lba_bytes();
    if (!lba_bytes || kIoAlign % lba_bytes != 0 ||
        file_offset % lba_bytes || bytes % lba_bytes)
        return Status::InvalidArg;

    uint64_t file_size = 0;
    Status status = file_size_bytes(path, file_size);
    if (status != Status::Ok)
        return status;
    if (file_offset > file_size || bytes > file_size - file_offset)
        return Status::InvalidArg;

    return resolver.with_file(path, file_size, write,
                              [&](const std::vector<PhysicalExtent> &extents) {
        const uint64_t request_end = file_offset + bytes;
        uint64_t covered = file_offset;
        auto *user = static_cast<uint8_t *>(buffer);
        for (const auto &extent : extents) {
            if (extent.length_bytes == 0 ||
                extent.file_offset > UINT64_MAX - extent.length_bytes)
                return Status::Corruption;
            const uint64_t extent_end = extent.file_offset + extent.length_bytes;
            const uint64_t begin = std::max(file_offset, extent.file_offset);
            const uint64_t end = std::min(request_end, extent_end);
            if (begin >= end)
                continue;
            if (begin != covered || (begin - extent.file_offset) % lba_bytes ||
                (end - begin) % lba_bytes)
                return Status::Corruption;

            uint64_t lba = extent.namespace_lba +
                           (begin - extent.file_offset) / lba_bytes;
            uint64_t remaining_lbas = (end - begin) / lba_bytes;
            uint64_t buffer_offset = begin - file_offset;
            while (remaining_lbas) {
                const uint32_t count = static_cast<uint32_t>(
                    std::min<uint64_t>(remaining_lbas, 65536));
                const size_t chunk_bytes = static_cast<size_t>(count) * lba_bytes;
                status = write ? device.write(lba, count, user + buffer_offset)
                               : device.read(lba, count, user + buffer_offset);
                if (status != Status::Ok)
                    return status;

                lba += count;
                remaining_lbas -= count;
                buffer_offset += chunk_bytes;
                covered += chunk_bytes;
            }
        }
        if (covered != request_end)
            return Status::Corruption;
        return write ? device.flush() : Status::Ok;
    });
}
#endif
} // namespace

#ifdef KVSE_WITH_XAL
static Status dram_io(const XalContext &context, uint64_t offset, void *data,
                      size_t bytes, bool write) {
    const auto &layout = context.layout();
    NamespaceRange range{};
    if (!context.device() || !data || !aligned(bytes) ||
        layout.dram_range(offset, bytes / kIoAlign, range) != Status::Ok ||
        range.lba_count > UINT32_MAX)
        return Status::InvalidArg;
    const auto scale = kIoAlign / layout.dram_partition.lba_bytes;
    XnvmeDeviceIo io(context.device(), layout.dram.base_lba, layout.dram.capacity_4k * scale);
    const auto count = static_cast<uint32_t>(range.lba_count);
    if (!write)
        return io.read(range.start_lba, count, data);
    auto status = io.write(range.start_lba, count, data);
    return status == Status::Ok ? io.flush() : status;
}

Status dw(const XalContext &context, uint64_t offset, const void *data, size_t bytes) {
    return dram_io(context, offset, const_cast<void *>(data), bytes, true);
}

Status dr(const XalContext &context, uint64_t offset, void *data, size_t bytes) {
    return dram_io(context, offset, data, bytes, false);
}

Status dw(IExtentResolver &resolver, XnvmeDeviceIo &device,
          const std::string &path, uint64_t offset, const void *data,
          size_t bytes) {
    return transfer_file(resolver, device, path, offset,
                         const_cast<void *>(data), bytes, true);
}

Status dr(IExtentResolver &resolver, XnvmeDeviceIo &device,
          const std::string &path, uint64_t offset, void *data,
          size_t bytes) {
    return transfer_file(resolver, device, path, offset, data, bytes, false);
}
#endif

Status make_cmd_transfer(const NamespaceLayout &layout, DiskKey key, uint16_t slot,
                         NamespaceRange dram, NamespaceRange nand, CmdTransferConfig &out) {
    out = {};
    CmdRegionRange d{}, n{};
    NamespaceRange page{};
    const auto unit = layout.dram_partition.lba_bytes;
    if (!layout.valid_nand_region() || layout.cmd_page(slot, page) != Status::Ok ||
        !derive_cmd_region_range(dram, layout.dram, unit, d) ||
        !derive_cmd_region_range(nand, layout.nand, unit, n) ||
        d.count_4k != n.count_4k || d.count_4k > UINT32_MAX ||
        d.offset_4k > UINT32_MAX || n.offset_4k > UINT32_MAX ||
        d.count_4k - 1 > UINT32_MAX - d.offset_4k ||
        n.count_4k - 1 > UINT32_MAX - n.offset_4k)
        return Status::InvalidArg;
    out.disk = key;
    out.slot = slot;
    out.dram_lba = static_cast<uint32_t>(d.offset_4k);
    out.nand_lba = static_cast<uint32_t>(n.offset_4k);
    out.lba_size = static_cast<uint32_t>(d.count_4k);
    out.dram_capacity_4k = layout.dram.capacity_4k;
    out.nand_capacity_4k = layout.nand.capacity_4k;
    return Status::Ok;
}

Status cw(ICmdTransport &transport, const CmdTransferConfig &config) {
    return run_cmd(transport, config, dram_cmd_write);
}

Status cr(ICmdTransport &transport, const CmdTransferConfig &config) {
    return run_cmd(transport, config, dram_cmd_read);
}

} // namespace kvse