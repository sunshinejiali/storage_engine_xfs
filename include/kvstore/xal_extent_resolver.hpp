#pragma once
#include "interfaces.hpp"
#ifdef KVSE_WITH_XAL
#include <libxal.h>
#endif
namespace kvse {
#ifdef KVSE_WITH_XAL
class XalContext {
public:
    XalContext() = default;
    ~XalContext();
    XalContext(const XalContext &) = delete;
    XalContext &operator=(const XalContext &) = delete;
    Status open(const std::string &device_uri, const std::string &mountpoint,
                enum xal_backend backend, const char *xnvme_backend = nullptr);
    struct xnvme_dev *device() const { return dev_; }
    struct xal *handle() const { return xal_; }

private:
    struct xnvme_dev *dev_{};
    struct xal *xal_{};
};
class XalExtentResolver final : public IExtentResolver {
public:
    XalExtentResolver(struct xnvme_dev *dev, struct xal *xal)
        : dev_(dev), xal_(xal) {}
    Status refresh_index() override;
    Status resolve_file(const std::string &, uint64_t,
                        std::vector<PhysicalExtent> &) override;
    // 同步契约：上层必须串行调度 refresh_index() / resolve_file()，
    // 本类内部不做锁保护。
private:
    struct xnvme_dev *dev_{};
    struct xal *xal_{};
};
#endif
} // namespace kvse
