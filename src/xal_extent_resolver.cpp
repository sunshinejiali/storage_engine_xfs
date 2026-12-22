#include "kvstore/xal_extent_resolver.hpp"
#ifdef KVSE_WITH_XAL
#include <cerrno>
#include <cstdint>
#include <libxal.h>
#include <vector>
#include <xnvme.h>

namespace kvse {
namespace {
static bool mul_checked(uint64_t a, uint64_t b, uint64_t &out) {
    if (a == 0 || b == 0) {
        out = 0;
        return true;
    }
    if (UINT64_MAX / a < b) {
        return false;
    }
    out = a * b;
    return true;
}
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
    const uint64_t ns_lba_end = geo->nlb;

    for (int retry = 0; retry < 8; ++retry) {
        int seq = xal_get_seq_lock(xal_);
        if (seq & 1)
            continue;

        struct xal_extents *spans = nullptr;
        int rc = xal_get_extents(xal_, path.data(), &spans);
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
            rc = xal_extent_in_lba(xal_, e, &c);
            if (rc || c.unit != XAL_EXTENT_UNIT_LBA || c.size == 0) {
                bad = true;
                break;
            }

            uint64_t extent_bytes;
            if (!mul_checked(c.size, lba_bytes, extent_bytes)) {
                bad = true;
                break;
            }

            // 校验 file offset 严格连续，禁止空洞
            if (e->file_offset != next_file_off) {
                bad = true;
                break;
            }

            // start_block/size 已经是 LBA 单位，不能再对 lba_bytes 取模。
            if (c.start_block > UINT64_MAX - c.size) {
                bad = true;
                break;
            }
            const uint64_t lba_last = c.start_block + c.size;
            if (c.start_block >= ns_lba_end || lba_last > ns_lba_end ||
                next_file_off > UINT64_MAX - extent_bytes) {
                bad = true;
                break;
            }
            for (const auto &prior : tmp) {
                const uint64_t prior_end = prior.device_lba + prior.lba_count;
                if (c.start_block < prior_end && prior.device_lba < lba_last) {
                    bad = true;
                    break;
                }
            }
            if (bad)
                break;
            tmp.push_back({e->file_offset, c.start_block, c.size, e->flag});
            next_file_off += extent_bytes;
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
