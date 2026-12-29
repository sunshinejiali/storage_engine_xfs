#pragma once
#include "interfaces.hpp"
#ifdef KVSE_WITH_XAL
#include <libxnvme.h>
namespace kvse {
class XnvmeDeviceIo final : public IDeviceIo {
public:
    explicit XnvmeDeviceIo(struct xnvme_dev *dev,
                            uint64_t partition_start_lba,
                            uint64_t partition_lba_count)
        : dev_(dev),
          partition_start_lba_(partition_start_lba),
          partition_lba_count_(partition_lba_count) {}
    Status write(uint64_t lba, uint32_t count, const void *data) override;
    Status read(uint64_t lba, uint32_t count, void *data) override;
    Status flush() override;
    uint32_t lba_bytes() const;

private:
    Status transfer(bool write, uint64_t, uint32_t, void *);
    struct xnvme_dev *dev_{};
    uint64_t partition_start_lba_{};
    uint64_t partition_lba_count_{};
};
} // namespace kvse
#endif
