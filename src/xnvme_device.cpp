#include "kvstore/xnvme_device.hpp"
#ifdef KVSE_WITH_XAL
#include <cerrno>
namespace kvse {
Status XnvmeDeviceIo::transfer(bool wr, uint64_t lba, uint32_t count,
                               void *data) {
    if (!dev_ || !data || !count || !partition_lba_count_)
        return Status::InvalidArg;
    
    const auto *geo = xnvme_dev_get_geo(dev_);
    if (!geo || !geo->lba_nbytes || !geo->tbytes)
        return Status::IoError;

    const uint64_t namespace_lbas =
        geo->tbytes / geo->lba_nbytes;

    // Namespace boundary.
    if (lba >= namespace_lbas ||
        count > namespace_lbas - lba)
        return Status::InvalidArg;

    // Selected partition boundary.
    if (lba < partition_start_lba_)
        return Status::InvalidArg;

    const uint64_t relative_lba = lba - partition_start_lba_;

    if (relative_lba >= partition_lba_count_ ||
        count > partition_lba_count_ - relative_lba)
        return Status::InvalidArg;
        
    uint32_t nsid = xnvme_dev_get_nsid(dev_);
    uint32_t done = 0;
    while (done < count) {
        uint32_t n = (count - done) > 65536u ? 65536u : (count - done);
        auto ctx = xnvme_cmd_ctx_from_dev(dev_);
        int rc =
            wr ? xnvme_nvm_write(&ctx, nsid, lba + done,
                                 static_cast<uint16_t>(n - 1),
                                 static_cast<const uint8_t *>(data) +
                                     static_cast<size_t>(done) *
                                         geo->lba_nbytes,
                                 nullptr)
               : xnvme_nvm_read(&ctx, nsid, lba + done,
                                static_cast<uint16_t>(n - 1),
                                static_cast<uint8_t *>(data) +
                                    static_cast<size_t>(done) *
                                        geo->lba_nbytes,
                                nullptr);
        if (rc || xnvme_cmd_ctx_cpl_status(&ctx))
            return Status::IoError;
        done += n;
    }
    return Status::Ok;
}
Status XnvmeDeviceIo::write(uint64_t l, uint32_t n, const void *p) {
    return transfer(true, l, n, const_cast<void *>(p));
}
Status XnvmeDeviceIo::read(uint64_t l, uint32_t n, void *p) {
    return transfer(false, l, n, p);
}
uint32_t XnvmeDeviceIo::lba_bytes() const {
    const auto* geo = xnvme_dev_get_geo(dev_);
    return geo ? geo->lba_nbytes : 0;
}
Status XnvmeDeviceIo::flush() {
    if (!dev_)
        return Status::InvalidArg;
    auto ctx = xnvme_cmd_ctx_from_dev(dev_);
    xnvme_prep_nvm(&ctx, XNVME_SPEC_NVM_OPC_FLUSH, xnvme_dev_get_nsid(dev_), 0,
                   0);
    int rc = xnvme_cmd_pass(&ctx, nullptr, 0, nullptr, 0);
    return (rc || xnvme_cmd_ctx_cpl_status(&ctx)) ? Status::IoError
                                                  : Status::Ok;
}
} // namespace kvse
#endif
