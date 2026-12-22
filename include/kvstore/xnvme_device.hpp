#pragma once
#include "interfaces.hpp"
#ifdef KVSE_WITH_XAL
#include <libxnvme.h>
namespace kvse {
class XnvmeDeviceIo final : public IDeviceIo {
public:
    explicit XnvmeDeviceIo(struct xnvme_dev *dev) : dev_(dev) {}
    Status write(uint64_t lba, uint32_t count, const void *data) override;
    Status read(uint64_t lba, uint32_t count, void *data) override;
    Status flush() override;

private:
    Status transfer(bool write, uint64_t, uint32_t, void *);
    struct xnvme_dev *dev_{};
};
} // namespace kvse
#endif
