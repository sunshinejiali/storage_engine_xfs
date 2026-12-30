#pragma once
#include "interfaces.hpp"
#include "ublk_discovery.hpp"
#ifdef KVSE_WITH_XAL
#include <libxnvme.h>
extern "C" {
#include <libxal.h>
}
#include <utility>

namespace kvse {

class XalContext {
public:
    XalContext() = default;
    ~XalContext();
    XalContext(const XalContext &) = delete;
    XalContext &operator=(const XalContext &) = delete;
    Status open(const std::string &device_uri, const std::string &mountpoint,
                enum xal_backend backend, const char *xnvme_backend = nullptr);
    Status open(const std::string &mountpoint, enum xal_backend backend,
                const char *xnvme_backend = nullptr);
    Status open_ublk(const UblkDevice &);
    Status open_homi(const HomiOptions &, const std::string &mountpoint);
    struct xnvme_dev *device() const { return dev_; }
    struct xal *handle() const { return xal_; }
    struct xal *lease_handle() const { return lease_; }
    const std::shared_ptr<IFilePool> &dram_pool() const { return dram_pool_; }
    const NamespaceLayout &layout() const { return layout_; }
    // XAL always resolves files on NAND.
    const PartitionInfo &partition() const { return layout_.nand_partition; }
    const std::string &mountpoint() const { return mount_; }
    const std::string &uri() const { return uri_; }

private:
    Status open_homi_impl(const HomiOptions &, const std::string &, const UblkDevice *);
    Status initialize(const std::string &, const std::string &, enum xal_backend,
                      struct xnvme_opts &, const UblkDevice *expected = nullptr);
    struct xnvme_dev *dev_{};
    struct xal *xal_{};
    struct xal *lease_{};
    NamespaceLayout layout_{};
    std::string mount_, uri_;
    int dram_fd_{-1};
    std::shared_ptr<IFilePool> dram_pool_;
};

// Context must outlive the resolver. Serialize operations on the same handles.
class XalExtentResolver final : public IExtentResolver {
public:
    explicit XalExtentResolver(const XalContext &context)
        : XalExtentResolver(context.device(), context.handle(),
                            context.partition(), context.lease_handle()) {}
    XalExtentResolver(struct xnvme_dev *dev, struct xal *index,
                      PartitionInfo partition, struct xal *lease = nullptr)
        : dev_(dev), xal_(index), lease_(lease), partition_(std::move(partition)) {}
    Status refresh_index() override;
    Status resolve_file(const std::string &, uint64_t,
                        std::vector<PhysicalExtent> &) override;
    Status resolve_prefix(const std::string &, uint64_t,
                          std::vector<PhysicalExtent> &) override;
    Status with_file(const std::string &, uint64_t, bool, const Visitor &) override;

private:
    Status convert(struct xal *, const struct xal_extents *, uint64_t,
                   std::vector<PhysicalExtent> &) const;
    struct xnvme_dev *dev_{};
    struct xal *xal_{};
    struct xal *lease_{};
    PartitionInfo partition_{};
};
} // namespace kvse
#endif
