#include "kvstore/xnvme_device.hpp"
#ifdef KVSE_WITH_XAL
#include <algorithm>
#include <cstring>
#include <memory>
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
        
    // uPCIe requires a registered DMA buffer, including for synchronous I/O.
    // Bound heap pressure and respect MDTS as well as the NVMe NLB field.
    constexpr uint32_t cap = 512 * 1024;
    const auto limit = geo->mdts_nbytes ? std::min(geo->mdts_nbytes, cap) : cap;
    const auto batch = std::min({count, 65536u, limit / geo->lba_nbytes});
    if (!batch)
        return Status::InvalidArg;
    auto release = [this](void *buf) { xnvme_buf_free(dev_, buf); };
    std::unique_ptr<void, decltype(release)> dma(
        xnvme_buf_alloc(dev_, batch * geo->lba_nbytes), release);
    if (!dma)
        return Status::IoError;
    const auto nsid = xnvme_dev_get_nsid(dev_);
    auto *user = static_cast<uint8_t *>(data);
    for (uint32_t done = 0; done < count;) {
        const uint32_t n = std::min(count - done, batch);
        const auto bytes = n * geo->lba_nbytes;
        const auto nlb = static_cast<uint16_t>(n - 1);
        auto ctx = xnvme_cmd_ctx_from_dev(dev_);
        if (wr)
            std::memcpy(dma.get(), user, bytes);
        int rc = wr ? xnvme_nvm_write(&ctx, nsid, lba + done, nlb, dma.get(), nullptr)
                    : xnvme_nvm_read(&ctx, nsid, lba + done, nlb, dma.get(), nullptr);
        if (rc || xnvme_cmd_ctx_cpl_status(&ctx))
            return Status::IoError;
        if (!wr)
            std::memcpy(user, dma.get(), bytes);
        user += bytes;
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
    const auto *geo = dev_ ? xnvme_dev_get_geo(dev_) : nullptr;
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
