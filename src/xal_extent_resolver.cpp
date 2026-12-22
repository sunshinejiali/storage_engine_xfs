#include "kvstore/xal_extent_resolver.hpp"
#ifdef KVSE_WITH_XAL
#include <cerrno>
namespace kvse {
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
  if (!xal_ || path.empty() || !aligned(expected))
    return Status::InvalidArg;
  // XAL index is a snapshot. Callers must serialize refresh_index() against
  // lookups.
  for (int retry = 0; retry < 8; ++retry) {
    int seq = xal_get_seq_lock(xal_);
    if (seq & 1)
      continue;
    struct xal_extents *spans = nullptr;
    std::string p = path;
    int rc = xal_get_extents(xal_, p.data(), &spans);
    if (rc)
      return rc == -ENOENT ? Status::NotFound : Status::IoError;
    if (!spans || spans->count == 0)
      return Status::IoError;
    std::vector<PhysicalExtent> tmp;
    uint64_t covered = 0;
    bool bad = false;
    for (uint32_t i = 0; i < spans->count; ++i) {
      auto *e = xal_extent_at(xal_, spans->extent_idx + i);
      if (!e) {
        bad = true;
        break;
      }
      if (e->flag &
          (XAL_EXTENT_UNWRITTEN | XAL_EXTENT_NOADDR | XAL_EXTENT_SHARED)) {
        bad = true;
        break;
      }
      xal_extent_converted c{};
      rc = xal_extent_in_lba(xal_, e, &c);
      if (rc || c.unit != XAL_EXTENT_UNIT_LBA || c.size == 0) {
        bad = true;
        break;
      }
      const uint32_t lba_bytes = xal_get_sb(xal_)->lba_blksze;
      if (!lba_bytes || c.start_offset % 4096 || (c.size * lba_bytes) % 4096) {
        bad = true;
        break;
      }
      tmp.push_back({c.start_offset, c.start_block, c.size, e->flag});
      covered += c.size * lba_bytes;
    }
    int seq2 = xal_get_seq_lock(xal_);
    if (seq != seq2 || (seq2 & 1))
      continue;
    if (bad || covered < expected)
      return Status::IoError;
    // Keep only extents intersecting [0, expected); XAL offsets are file byte
    // offsets.
    out = std::move(tmp);
    return Status::Ok;
  }
  return Status::Busy;
}
} // namespace kvse
#endif
