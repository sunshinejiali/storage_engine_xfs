#include "kvstore/firmware_mover.hpp"
#include "kvstore/l2p.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <fcntl.h>
#include <random>
#include <unistd.h>

namespace kvse {
namespace {
using Block = std::array<uint32_t, kIoAlign / sizeof(uint32_t)>;

Status seed_file(const std::string &path, const Block &marker) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
    if (fd < 0)
        return Status::IoError;
    const bool ok = ::pwrite(fd, marker.data(), kIoAlign, 0) == ssize_t(kIoAlign) &&
                    ::fdatasync(fd) == 0;
    return ::close(fd) == 0 && ok ? Status::Ok : Status::IoError;
}
} // namespace

FirmwareMover::FirmwareMover(DiskKey disk, const NamespaceLayout &layout,
                             std::shared_ptr<IDeviceIo> cmd, std::shared_ptr<IDeviceIo> dram,
                             std::shared_ptr<IDeviceIo> nand)
    : disk_(disk), layout_(layout),
      transport_(disk, layout, std::move(cmd), static_cast<uint16_t>(std::random_device{}()), dram),
      dram_io_(std::move(dram)), nand_io_(std::move(nand)) {}

Status FirmwareMover::start(IFilePool &dram, XfsFilePool &nand, IExtentResolver &resolver,
                            ChunkId *probe_chunk) {
    if (started_)
        return ready() ? Status::AlreadyExists : Status::Busy;
    // In the supplied SDK the DCMA command ring aliases the first 4 MiB of
    // DATA offsets. Keep it and one private probe block out of object plans.
    constexpr auto scratch = NamespaceLayout::cmd_slots;
    NamespaceRange drange{};
    if (layout_.dram_range(scratch, 1, drange) != Status::Ok)
        return Status::InvalidArg;
    std::string path;
    ChunkId guard{}, chunk{};
    auto rc = dram.acquire((scratch + 1) * kIoAlign, guard, path);
    if (rc != Status::Ok)
        return rc;
    if (guard != 1) {
        (void)dram.release(guard);
        return Status::Busy; // enable before the first DRAM allocation
    }
    started_ = true;
    rc = dram.mark_committed(guard);
    if (rc != Status::Ok)
        return rc;
    // This private allocation is never an object. It is the only host seed
    // write. Verify the real firmware address convention before allowing CW.
    rc = nand.acquire(kIoAlign, chunk, path);
    if (rc != Status::Ok)
        return rc;
    uint64_t bytes{};
    rc = nand.describe(chunk, true, path, bytes);
    if (rc != Status::Ok)
        return rc;
    alignas(4096) Block marker{}, zero{}, got{};
    std::random_device rng;
    std::generate(marker.begin(), marker.end(), [&] { return rng(); });
    if (marker == zero || seed_file(path, marker) != Status::Ok)
        return Status::IoError;
    std::fprintf(stderr, "[PROBE] private marker %s\n", path.c_str());
    const char *phase = "xal-lease";
    rc = resolver.with_file(path, bytes, true, [&](const auto &extents) {
        phase = "extent";
        const auto count = static_cast<uint32_t>(drange.lba_count);
        if (extents.empty() || extents.front().file_offset != 0 ||
            extents.front().namespace_lba_count < count)
            return Status::Corruption;
        NamespaceRange nrange{extents.front().namespace_lba, count};
        phase = "nand-range";
        CmdRegionRange offset{};
        std::fprintf(stderr, "[PROBE] marker_lba=%llu NAND_base_lba=%llu DATA[%u]_lba=%llu\n",
                     (unsigned long long)nrange.start_lba, (unsigned long long)layout_.nand.base_lba,
                     unsigned(scratch), (unsigned long long)drange.start_lba);
        if (!derive_cmd_region_range(nrange, layout_.nand, layout_.nand_partition.lba_bytes, offset))
            return Status::InvalidArg;
        phase = "nand-read";
        auto st = nand_io_->read(nrange.start_lba, count, got.data());
        if (st != Status::Ok)
            return st;
        phase = "nand-marker-compare";
        if (got != marker)
            return Status::Corruption;
        phase = "dram-zero-write";
        st = dram_io_->write(drange.start_lba, count, zero.data());
        if (st != Status::Ok)
            return st;
        phase = "dram-flush";
        st = dram_io_->flush();
        if (st != Status::Ok)
            return st;
        phase = "dram-read";
        st = dram_io_->read(drange.start_lba, count, got.data());
        if (st != Status::Ok)
            return st;
        phase = "dram-zero-compare";
        if (got != zero)
            return Status::Corruption;
        phase = "cr-transfer";
        st = transport_.transfer(MoveDirection::Load, drange, nrange);
        if (st != Status::Ok) {
            // Observation only. Data visibility cannot release an in-flight slot.
            const auto read = dram_io_->read(drange.start_lba, count, got.data());
            std::fprintf(stderr, "[PROBE] DATA[%u]=%s after failed CR, no retry or CW\n",
                         unsigned(scratch), read != Status::Ok ? "read-error" :
                         got == marker ? "marker" : got == zero ? "zero" : "different");
            return st;
        }
        phase = "cr-readback";
        st = dram_io_->read(drange.start_lba, count, got.data());
        if (st != Status::Ok)
            return st;
        if (got != marker) {
            std::fprintf(stderr, "[STOP] CR marker mismatch. CW disabled. Check DPU NAND nofst.\n");
            return Status::VersionMismatch;
        }
        phase = "xal-release";
        return Status::Ok;
    });
    // On ambiguous completion keep both reservations pinned for recovery.
    if (rc != Status::Ok) {
        std::fprintf(stderr, "[PROBE] phase=%s status=%d pending=%d\n",
                     phase, int(rc), int(transport_.uncertain()));
        return rc;
    }
    rc = nand.release(chunk);
    verified_ = rc == Status::Ok;
    if (verified_ && probe_chunk)
        *probe_chunk = chunk;
    return rc;
}

Status FirmwareMover::copy_range(MoveDirection dir, NamespaceRange dram, NamespaceRange nand) {
    auto rc = transport_.transfer(dir, dram, nand);
    if (rc != Status::Ok)
        return rc;
    // Independently verify the two regions. Never repair a mismatch by
    // copying the source buffer to the destination through the host.
    auto &target = dir == MoveDirection::Offload ? nand_io_ : dram_io_;
    rc = target->flush();
    if (rc != Status::Ok)
        return rc;
    auto n = static_cast<uint32_t>(dram.lba_count);
    const size_t bytes = size_t(n) * layout_.dram_partition.lba_bytes;
    std::vector<uint8_t> a(bytes), b(bytes);
    if (dram_io_->read(dram.start_lba, n, a.data()) != Status::Ok ||
        nand_io_->read(nand.start_lba, n, b.data()) != Status::Ok)
        return Status::IoError;
    return a == b ? Status::Ok : Status::Corruption;
}

Status FirmwareMover::copy(MoveDirection dir, const SegmentList &dram, const SegmentList &nand,
                           XfsFilePool &pool, IExtentResolver &resolver) {
    if (!ready())
        return Status::Offline;
    if (dram.empty() || nand.empty())
        return Status::InvalidArg;
    const auto bytes = dram.back().object_offset + dram.back().valid_bytes;
    const auto unit = layout_.dram_partition.lba_bytes;
    if (!unit || validate_segments(dram, bytes) != Status::Ok ||
        validate_segments(nand, bytes) != Status::Ok)
        return Status::Corruption;
    const bool write = dir == MoveDirection::Offload;
    size_t d = 0;
    // Each engine chunk starts at file offset zero. XFS can split one
    // chunk across several extents. Hold its lease through all completions.
    for (size_t first = 0; first < nand.size();) {
        const auto chunk = nand[first].extent.chunk;
        size_t end = first + 1;
        while (end < nand.size() && nand[end].extent.chunk == chunk)
            ++end;
        std::string path;
        uint64_t file_bytes{};
        auto rc = pool.describe(chunk, write, path, file_bytes);
        if (rc != Status::Ok)
            return rc;
        rc = resolver.with_file(path, file_bytes, write, [&](const auto &extents) {
            if (extents.size() < end - first)
                return Status::VersionMismatch;
            // Validate the entire leased prefix before submitting its first packet.
            for (size_t i = first; i < end; ++i) {
                const auto &s = nand[i];
                const auto &x = extents[i - first];
                if (s.extent.disk != disk_ || s.extent.media != TargetMedia::Nand ||
                    s.valid_bytes / unit != s.extent.physical.lba_count ||
                    x.file_offset != s.object_offset - nand[first].object_offset ||
                    x.namespace_lba != s.extent.physical.start_lba ||
                    x.namespace_lba_count < s.extent.physical.lba_count ||
                    x.length_bytes < s.valid_bytes)
                    return Status::VersionMismatch;
            }
            for (size_t i = first; i < end; ++i) {
                const auto &s = nand[i];
                uint64_t done = 0;
                while (done < s.valid_bytes) {
                    const auto pos = s.object_offset + done;
                    if (d >= dram.size() || dram[d].object_offset > pos)
                        return Status::Corruption;
                    const auto &a = dram[d];
                    const auto delta = pos - a.object_offset;
                    if (a.extent.disk != disk_ || a.extent.media != TargetMedia::DramData ||
                        a.valid_bytes / unit != a.extent.physical.lba_count || delta >= a.valid_bytes)
                        return Status::Corruption;
                    const auto len = std::min(a.valid_bytes - delta, s.valid_bytes - done);
                    auto status = copy_range(dir,
                        {a.extent.physical.start_lba + delta / unit, len / unit},
                        {s.extent.physical.start_lba + done / unit, len / unit});
                    if (status != Status::Ok)
                        return status;
                    done += len;
                    if (delta + len == a.valid_bytes)
                        ++d;
                }
            }
            return Status::Ok;
        });
        if (rc != Status::Ok) {
            verified_ = false;
            return rc;
        }
        first = end;
    }
    return d == dram.size() ? Status::Ok : Status::Corruption;
}
} // namespace kvse
