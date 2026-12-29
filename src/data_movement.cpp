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
    if (!cfg.lba_size || !cfg.dram_capacity_4k || !cfg.nand_capacity_4k ||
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

    status = resolver.refresh_index();
    if (status != Status::Ok)
        return status;

    std::vector<PhysicalExtent> extents;
    status = resolver.resolve_file(path, file_size, extents);
    if (status != Status::Ok)
        return status;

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
            void *aligned_buffer = nullptr;
            if (::posix_memalign(&aligned_buffer, kIoAlign, chunk_bytes) != 0)
                return Status::IoError;

            if (write)
                std::memcpy(aligned_buffer, user + buffer_offset, chunk_bytes);
            status = write ? device.write(lba, count, aligned_buffer)
                           : device.read(lba, count, aligned_buffer);
            if (status == Status::Ok && !write)
                std::memcpy(user + buffer_offset, aligned_buffer, chunk_bytes);
            std::free(aligned_buffer);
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
}
#endif
} // namespace

#ifdef KVSE_WITH_XAL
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

Status cw(ICmdTransport &transport, const CmdTransferConfig &config) {
    return run_cmd(transport, config, dram_cmd_write);
}

Status cr(ICmdTransport &transport, const CmdTransferConfig &config) {
    return run_cmd(transport, config, dram_cmd_read);
}

} // namespace kvse