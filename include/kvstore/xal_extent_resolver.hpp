#pragma once
#include "interfaces.hpp"
#ifdef KVSE_WITH_XAL
#include <libxal.h>
#include <cstdint>
#include <string>
#endif
namespace kvse {
#ifdef KVSE_WITH_XAL

// Linux sysfs start/size are converted to Namespace LBA.
struct PartitionInfo {
    std::string device_path;
    uint32_t partition_number{};
    uint64_t start_lba{};
    uint64_t lba_count{};
    uint32_t lba_bytes{};
};

class XalContext {
public:
    static constexpr const char *kDefaultNamespace = "/dev/nvme1n2";
    XalContext() = default;
    ~XalContext();
    XalContext(const XalContext &) = delete;
    XalContext &operator=(const XalContext &) = delete;
    Status open(const std::string &device_uri, const std::string &mountpoint,
                enum xal_backend backend, const char *xnvme_backend = nullptr);
    // Default entry: always use /dev/nvme1n2.
    Status open(const std::string &mountpoint, enum xal_backend backend,
                const char *xnvme_backend = nullptr);
    struct xnvme_dev *device() const { return dev_; }
    struct xal *handle() const { return xal_; }
    const PartitionInfo &partition() const { return partition_; }

private:
    struct xnvme_dev *dev_{};
    struct xal *xal_{};
    PartitionInfo partition_{};
};
class XalExtentResolver final : public IExtentResolver {
public:
    XalExtentResolver(struct xnvme_dev *dev, struct xal *xal,
                      PartitionInfo partition)
        : dev_(dev), xal_(xal), partition_(std::move(partition)) {}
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
