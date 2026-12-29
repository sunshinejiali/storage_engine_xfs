#include "kvstore/xal_extent_resolver.hpp"
#ifdef KVSE_WITH_XAL
#include <cerrno>
#include <cstdint>
#include <libxal.h>
#include <vector>
#include <libxnvme.h>

namespace kvse {
namespace {
} // namespace

XalContext::~XalContext() {
    if (xal_)
        xal_close(xal_);
    if (dev_)
        xnvme_dev_close(dev_);
}

Status XalContext::open(const std::string &uri, const std::string &mount,
                        enum xal_backend backend, const char *xbe) {
    if (uri.empty() || dev_ || xal_)
        return Status::InvalidArg;

    struct xnvme_opts xo {};
    xnvme_opts_set_defaults(&xo);
    if (xbe)
        xo.be = xbe;

    dev_ = xnvme_dev_open(uri.c_str(), &xo);
    if (!dev_)
        return Status::IoError;

    struct xal_opts opts {};
    opts.be = backend;
    opts.watch_mode = XAL_WATCHMODE_NONE;
    if (backend == XAL_BACKEND_FIEMAP) {
        if (mount.empty()) {
            xnvme_dev_close(dev_);
            dev_ = nullptr;
            return Status::InvalidArg;
        }
        opts.mountpoint = mount.c_str();
    }

    int rc = xal_open(dev_, &xal_, &opts);
    if (rc) {
        xnvme_dev_close(dev_);
        dev_ = nullptr;
        return Status::IoError;
    }

    rc = xal_dinodes_retrieve(xal_);
    if (!rc)
        rc = xal_index(xal_);
    if (rc) {
        xal_close(xal_);
        xal_ = nullptr;
        xnvme_dev_close(dev_);
        dev_ = nullptr;
        return Status::IoError;
    }
    return Status::Ok;
}

Status XalExtentResolver::refresh_index() {
    if (!xal_)
        return Status::InvalidArg;
    int rc = xal_dinodes_retrieve(xal_);
    if (rc)
        return Status::IoError;
    rc = xal_index(xal_);
    return rc ? Status::IoError : Status::Ok;
}

Status XalExtentResolver::resolve_file(const std::string &path,
                                       uint64_t expected,
                                       std::vector<PhysicalExtent> &out) {
    out.clear(); // 清除旧结果，失败不残留

    if (!xal_ || path.empty() || !aligned(expected))
        return Status::InvalidArg;

    const struct xnvme_geo *geo = xnvme_dev_get_geo(dev_);
    if (!geo)
        return Status::IoError;
    const uint64_t lba_bytes = geo->lba_nbytes;
    if (geo->lba_nbytes == 0 || geo->tbytes == 0) {
        return Status::Error("invalid xNVMe namespace geometry");
    }

    const uint64_t ns_lba_end =
        geo->tbytes / geo->lba_nbytes;
    if (!lba_bytes)
        return Status::IoError;

    for (int retry = 0; retry < 8; ++retry) {
        int seq = xal_get_seq_lock(xal_);
        if (seq & 1)
            continue;

        struct xal_extents *spans = nullptr;
        std::string mutable_path = path;
        int rc = xal_get_extents(xal_, mutable_path.data(), &spans);
        if (rc)
            return rc == -ENOENT ? Status::NotFound : Status::IoError;
        if (!spans || spans->count == 0)
            return Status::IoError;

        std::vector<PhysicalExtent> tmp;
        uint64_t next_file_off = 0;
        bool bad = false;

        for (uint32_t i = 0; i < spans->count; ++i) {
            auto *e = xal_extent_at(xal_, spans->extent_idx + i);
            if (!e) {
                bad = true;
                break;
            }
            if (e->flag & (XAL_EXTENT_UNWRITTEN | XAL_EXTENT_NOADDR |
                           XAL_EXTENT_SHARED)) {
                bad = true;
                break;
            }

            xal_extent_converted c{};
            rc = xal_extent_in_bytes(xal_, e, &c);
            if (rc || c.unit != XAL_EXTENT_UNIT_BYTES || c.size == 0 ||
                e->start_offset != next_file_off ||
                c.start_offset != e->start_offset ||
                c.start_block % lba_bytes || c.size % lba_bytes) {
                bad = true;
                break;
            }

            // XAL 的 start_block/size 是字节；仅在 Resolver 边界转换成设备 LBA。
            const uint64_t namespace_lba = c.start_block / lba_bytes;
            const uint64_t namespace_lba_count = c.size / lba_bytes;
            if (!namespace_lba_count ||
                namespace_lba > UINT64_MAX - namespace_lba_count ||
                namespace_lba >= ns_lba_end ||
                namespace_lba_count > ns_lba_end - namespace_lba ||
                next_file_off > UINT64_MAX - c.size) {
                bad = true;
                break;
            }
            const uint64_t lba_last = namespace_lba + namespace_lba_count;
            for (const auto &prior : tmp) {
                const uint64_t prior_end =
                    prior.namespace_lba + prior.namespace_lba_count;
                if (namespace_lba < prior_end && prior.namespace_lba < lba_last) {
                    bad = true;
                    break;
                }
            }
            if (bad)
                break;
            tmp.push_back({c.start_offset, c.size, namespace_lba,
                           namespace_lba_count, e->flag});
            next_file_off += c.size;
        }

        int seq2 = xal_get_seq_lock(xal_);
        if (seq != seq2 || (seq2 & 1))
            continue;

        if (bad)
            return Status::IoError;

        // 精确覆盖校验：必须刚好等于预期长度，不能多、不能少、不能有空洞
        if (next_file_off != expected)
            return Status::Corruption;

        out = std::move(tmp);
        return Status::Ok;
    }
    return Status::Busy;
}

} // namespace kvse
#endif
