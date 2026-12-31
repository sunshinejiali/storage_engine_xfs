#include "kvstore/xal_extent_resolver.hpp"
#ifdef KVSE_WITH_XAL
#include "kvstore/xnvme_device.hpp"
#include "kvstore/dram_pool.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/magic.h>
#include <memory>
#include <regex>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace kvse {
namespace fs = std::filesystem;
namespace {
Status xal_error(int rc) {
    switch (rc) {
    case 0: return Status::Ok;
    case -ENOENT: return Status::NotFound;
    case -ESTALE: return Status::VersionMismatch;
    case -EBUSY: case -EAGAIN: return Status::Busy;
    case -EXDEV: case -EINVAL: return Status::InvalidArg;
    default: return Status::IoError;
    }
}

// Compare the mounted filesystem UUID with the primary XFS superblock at
// this BDF/NSID. A different qublk export can have identical geometry.
Status verify_xfs(xnvme_dev *dev, const PartitionInfo &part, const xal_sb &sb) {
    std::array<unsigned char, kIoAlign> header{};
    XnvmeDeviceIo io(dev, part.start_lba, part.lba_count);
    Status st = io.read(part.start_lba, kIoAlign / part.lba_bytes, header.data());
    if (st != Status::Ok)
        return st;
    constexpr size_t uuid_offset = 32; // xfs_dsb.sb_uuid
    if (std::memcmp(header.data(), "XFSB", 4) ||
        std::all_of(std::begin(sb.uuid), std::end(sb.uuid), [](auto b) { return !b; }) ||
        std::memcmp(header.data() + uuid_offset, sb.uuid, sizeof(sb.uuid)))
        return Status::VersionMismatch;
    return Status::Ok;
}
} // namespace

XalContext::~XalContext() {
    if (lease_)
        xal_close(lease_);
    if (xal_)
        xal_close(xal_);
    if (dev_)
        xnvme_dev_close(dev_);
    if (dram_fd_ >= 0)
        ::close(dram_fd_);
}

Status XalContext::open_ublk(const UblkDevice &disk) {
    if (!disk.ready())
        return Status::Offline;
    return open_homi_impl(disk.homi, disk.mountpoint, &disk);
}

Status XalContext::open_homi(const HomiOptions &h, const std::string &mount) {
    return open_homi_impl(h, mount, nullptr);
}

Status XalContext::open_homi_impl(const HomiOptions &h, const std::string &mount,
                                  const UblkDevice *expected) {
    if (!h.nsid || !h.homi_id ||
        !std::regex_match(h.bdf, std::regex("[[:xdigit:]]{4}:[[:xdigit:]]{2}:[01][[:xdigit:]][.][0-7]")))
        return Status::InvalidArg;
    xnvme_opts opts{};
    xnvme_opts_set_defaults(&opts);
    opts.be = "upcie";
    opts.nsid = h.nsid;
    opts.homi_id = h.homi_id;
    return initialize(h.bdf, mount, XAL_BACKEND_FIEMAP, opts, expected);
}

Status XalContext::open(const std::string &uri, const std::string &mount,
                        enum xal_backend backend, const char *xbe) {
    // A PCI URI must never reach xnvme_dev_open with homi_id == 0.
    if (!std::regex_match(uri, std::regex("/dev/nvme[0-9]+n[0-9]+")) ||
        (xbe && std::string_view(xbe).starts_with("upcie")))
        return Status::InvalidArg;
    xnvme_opts opts{};
    xnvme_opts_set_defaults(&opts);
    if (xbe)
        opts.be = xbe;
    return initialize(uri, mount, backend, opts);
}

Status XalContext::open(const std::string &mount, enum xal_backend backend,
                        const char *xbe) {
    if (backend != XAL_BACKEND_FIEMAP)
        return Status::InvalidArg;
    std::error_code ec;
    auto path = fs::canonical(mount, ec);
    if (ec)
        return Status::IoError;
    std::vector<UblkDevice> devices;
    auto status = discover_ublks(devices);
    if (status == Status::Ok) {
        for (const auto &disk : devices)
            if (disk.mountpoint == path)
                return open_ublk(disk);
    }
    // Keep native NVMe usable without hard-coding a controller or NSID.
    struct stat st{};
    if (::stat(path.c_str(), &st))
        return Status::IoError;
    auto part = fs::canonical("/sys/dev/block/" + std::to_string(major(st.st_dev)) +
                              ":" + std::to_string(minor(st.st_dev)), ec);
    if (ec || !part.parent_path().filename().string().starts_with("nvme"))
        return Status::NotFound;
    return open("/dev/" + part.parent_path().filename().string(), mount, backend, xbe);
}

Status XalContext::initialize(const std::string &uri, const std::string &mount,
                              enum xal_backend backend, xnvme_opts &opts,
                              const UblkDevice *expected) {
    if (dev_ || mount.empty() || mount.size() > XAL_PATH_MAXLEN ||
        !fs::path(mount).is_absolute())
        return Status::InvalidArg;
    struct stat st{};
    struct statfs fsinfo{};
    if (::stat(mount.c_str(), &st) || ::statfs(mount.c_str(), &fsinfo))
        return Status::IoError;
    if (!S_ISDIR(st.st_mode) || fsinfo.f_type != XFS_SUPER_MAGIC)
        return Status::InvalidArg;
    std::error_code ec;
    const auto part = fs::canonical("/sys/dev/block/" + std::to_string(major(st.st_dev)) +
                                    ":" + std::to_string(minor(st.st_dev)), ec);
    if (ec)
        return Status::IoError;
    std::unique_ptr<xnvme_dev, decltype(&xnvme_dev_close)> dev(
        xnvme_dev_open(uri.c_str(), &opts), xnvme_dev_close);
    if (!dev) {
        std::perror("xnvme_dev_open");
        return Status::IoError;
    }
    const auto *geo = xnvme_dev_get_geo(dev.get());
    if (!geo || !geo->lba_nbytes || !geo->tbytes ||
        (opts.homi_id && xnvme_dev_get_nsid(dev.get()) != opts.nsid))
        return Status::IoError;
    const auto parent = part.parent_path();
    const auto name = parent.filename().string();
    if (backend != XAL_BACKEND_FIEMAP ||
        (opts.homi_id ? !std::regex_match(name, std::regex("ublkb[0-9]+"))
                      : uri != "/dev/" + name))
        return Status::InvalidArg;
    NamespaceLayout layout;
    auto status = scan_namespace(parent, geo->lba_nbytes, geo->tbytes, layout);
    if (status != Status::Ok) {
        std::fprintf(stderr, "Invalid namespace layout on %s (need 3 GiB DRAM + NAND)\n",
                     name.c_str());
        return status;
    }
    // Recheck the snapshot before accepting a mount that may have changed.
    if (expected && (expected->device != "/dev/" + name ||
                     name != "ublkb" + std::to_string(expected->id) ||
                     layout.namespace_lbas != expected->layout.namespace_lbas ||
                     layout.dram_partition != expected->layout.dram_partition ||
                     layout.nand_partition != expected->layout.nand_partition))
        return Status::VersionMismatch;
    const auto &selected = layout.nand_partition;
    if (selected.device_path != "/dev/" + part.filename().string()) {
        std::fprintf(stderr, "NAND XFS must be mounted from %s\n", selected.device_path.c_str());
        return Status::InvalidArg;
    }
    xal_opts xo{};
    xo.be = backend;
    xo.watch_mode = XAL_WATCHMODE_NONE;
    if (backend == XAL_BACKEND_FIEMAP)
        xo.mountpoint = mount.c_str();
    struct xal *raw = nullptr;
    int rc = xal_open(dev.get(), &raw, &xo);
    if (rc)
        return xal_error(rc);
    std::unique_ptr<struct xal, decltype(&xal_close)> index(raw, xal_close);
    const auto *sb = xal_get_sb(raw);
    if (!sb || sb->lba_blksze != selected.lba_bytes)
        return Status::Corruption;
    if (opts.homi_id) {
        status = verify_xfs(dev.get(), selected, *sb);
        if (status != Status::Ok) {
            std::fprintf(stderr, "XFS superblock verification failed for %s nsid=%u %s\n",
                         uri.c_str(), opts.nsid, selected.device_path.c_str());
            return status;
        }
    }
    rc = xal_index(raw);
    if (rc)
        return xal_error(rc);
    // No filesystem may claim the raw DRAM partition while this context lives.
    // Do not format, mount or write the partition during discovery.
    xo.watch_mode = XAL_WATCHMODE_READ_LEASE;
    raw = nullptr;
    rc = xal_open(dev.get(), &raw, &xo);
    if (rc)
        return xal_error(rc);
    std::unique_ptr<struct xal, decltype(&xal_close)> lease(raw, xal_close);
    int fd = ::open(layout.dram_partition.device_path.c_str(),
                    O_RDONLY | O_EXCL | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        const auto err = errno;
        std::perror("claim raw DRAM partition");
        return xal_error(-err);
    }
    dram_fd_ = fd;
    dev_ = dev.release();
    xal_ = index.release();
    lease_ = lease.release();
    mount_ = mount;
    uri_ = uri;
    layout_ = std::move(layout);
    dram_pool_ = std::make_shared<DramPool>(layout_);
    std::printf("[KVSE] uri=%s nsid=%u homi_id=%u lba_bytes=%u\n"
                "DRAM=%s CMD_lba=%llu slots=%llu DATA_lba=%llu DATA_4k=%llu\n"
                "NAND=%s base_lba=%llu NAND_4k=%llu\n",
                uri.c_str(), xnvme_dev_get_nsid(dev_), opts.homi_id, geo->lba_nbytes,
                layout_.dram_partition.device_path.c_str(),
                static_cast<unsigned long long>(layout_.cmd.base_lba),
                static_cast<unsigned long long>(layout_.cmd.capacity_4k),
                static_cast<unsigned long long>(layout_.dram.base_lba),
                static_cast<unsigned long long>(layout_.dram.capacity_4k),
                layout_.nand_partition.device_path.c_str(),
                static_cast<unsigned long long>(layout_.nand.base_lba),
                static_cast<unsigned long long>(layout_.nand.capacity_4k));
    return Status::Ok;
}

Status XalExtentResolver::refresh_index() {
    return xal_ ? xal_error(xal_index(xal_)) : Status::InvalidArg;
}

Status XalExtentResolver::convert(struct xal *handle, const xal_extents *spans,
                                  uint64_t expected, std::vector<PhysicalExtent> &out) const {
    const auto *geo = dev_ ? xnvme_dev_get_geo(dev_) : nullptr;
    const auto lba = partition_.lba_bytes;
    if (!geo || !lba || geo->lba_nbytes != lba || kIoAlign % lba ||
        partition_.start_lba > geo->tbytes / lba ||
        partition_.lba_count > geo->tbytes / lba - partition_.start_lba ||
        !spans || !spans->count || spans->count - 1 > UINT32_MAX - spans->extent_idx)
        return Status::Corruption;

    std::vector<PhysicalExtent> tmp;
    uint64_t cursor = 0;
    for (uint32_t i = 0; i < spans->count; ++i) {
        const auto *e = xal_extent_at(handle, spans->extent_idx + i);
        xal_extent_converted c{};
        // e->start_offset counts filesystem blocks. Compare only converted bytes.
        if (!e || (e->flag & (XAL_EXTENT_UNWRITTEN | XAL_EXTENT_NOADDR | XAL_EXTENT_SHARED)) ||
            xal_extent_in_bytes(handle, e, &c) || c.unit != XAL_EXTENT_UNIT_BYTES ||
            c.start_offset != cursor || !c.size || c.size > expected - cursor ||
            !aligned(c.start_block) || !aligned(c.size))
            return Status::Corruption;
        const auto rel = c.start_block / lba;
        const auto count = c.size / lba;
        if (rel >= partition_.lba_count || count > partition_.lba_count - rel)
            return Status::Corruption;
        const auto absolute = partition_.start_lba + rel;
        for (const auto &prev : tmp)
            if (absolute < prev.namespace_lba + prev.namespace_lba_count &&
                prev.namespace_lba < absolute + count)
                return Status::Corruption;
        tmp.push_back({cursor, c.size, absolute, count, e->flag});
        cursor += c.size;
    }
    if (cursor != expected)
        return Status::Corruption;
    out = std::move(tmp);
    return Status::Ok;
}

Status XalExtentResolver::resolve_file(const std::string &path, uint64_t expected,
                                       std::vector<PhysicalExtent> &out) {
    out.clear();
    if (!xal_ || path.empty() || !expected || !aligned(expected))
        return Status::InvalidArg;
    for (int retry = 0; retry < 8; ++retry) {
        const int seq = xal_get_seq_lock(xal_);
        if (seq & 1)
            continue;
        struct xal_extents *spans = nullptr;
        auto name = path;
        int rc = xal_get_extents(xal_, name.data(), &spans);
        std::vector<PhysicalExtent> tmp;
        auto status = rc ? xal_error(rc) : convert(xal_, spans, expected, tmp);
        if (seq == xal_get_seq_lock(xal_)) {
            out = std::move(tmp);
            return status;
        }
    }
    return Status::Busy;
}

Status XalExtentResolver::resolve_prefix(const std::string &path, uint64_t bytes,
                                         std::vector<PhysicalExtent> &out) {
    // Persistent GPU plans require engine-owned, immutable chunks. The index
    // is a snapshot, separate from the short-lived leases used for CPU I/O.
    out.clear();
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || !bytes || !aligned(bytes) || bytes > size)
        return Status::InvalidArg;
    auto st = refresh_index();
    if (st != Status::Ok)
        return st;
    st = resolve_file(path, size, out);
    if (st != Status::Ok)
        return st;
    while (out.back().file_offset >= bytes)
        out.pop_back();
    auto &last = out.back();
    last.length_bytes = bytes - last.file_offset;
    last.namespace_lba_count = last.length_bytes / partition_.lba_bytes;
    return Status::Ok;
}

Status XalExtentResolver::with_file(const std::string &path, uint64_t bytes,
                                    bool write, const Visitor &visit) {
    if (!bytes || !aligned(bytes) || !visit)
        return Status::InvalidArg;
    if (!lease_)
        return IExtentResolver::with_file(path, bytes, write, visit);
    auto error = [](const char *op, int rc) {
        std::fprintf(stderr, "[XAL] %s rc=%d\n", op, rc);
        return xal_error(rc);
    };
    const int fd = ::open(path.c_str(), (write ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return error("open", -errno);
    struct Guard {
        int fd;
        struct xal *handle;
        xal_inode *inode{};
        bool held{};
        Status finish() {
            int rc = held ? xal_extents_release(handle, inode) : 0;
            int detach = inode ? xal_extents_detach_fd(handle, inode) : 0;
            int closed = ::close(fd);
            if (rc || detach || closed)
                std::fprintf(stderr, "[XAL] release=%d detach=%d close=%d\n", rc, detach, closed);
            fd = -1;
            return rc ? xal_error(rc) : (detach || closed ? Status::IoError : Status::Ok);
        }
        ~Guard() { if (fd >= 0) finish(); }
    } guard{fd, lease_};
    struct stat st{};
    if (::fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) != bytes)
        return Status::VersionMismatch;
    int rc = xal_extents_attach_fd(lease_, nullptr, fd, &guard.inode);
    if (rc)
        return error("attach_fd", rc);
    struct xal_extents *spans = nullptr;
    rc = xal_extents_acquire(lease_, guard.inode, &spans);
    if (rc)
        return error("acquire", rc);
    guard.held = true;
    std::vector<PhysicalExtent> extents;
    Status status = convert(lease_, spans, bytes, extents);
    // A raw write bypasses the page cache. Drain previous buffered writes
    // and drop clean cached copies under the exclusive lease.
    if (status == Status::Ok && write) {
        if (::fdatasync(fd))
            status = error("fdatasync", -errno);
        else if (const int err = ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED))
            status = error("fadvise", -err);
    }
    if (status == Status::Ok)
        status = visit(extents);
    const auto released = guard.finish();
    return released == Status::Ok ? status : released;
}
} // namespace kvse
#endif
