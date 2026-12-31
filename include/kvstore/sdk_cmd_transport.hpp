#pragma once
#include "data_movement.hpp"
#include <memory>
#include <mutex>
#include <vector>

namespace kvse {
// One queue per exclusively opened namespace. Firmware assigns slots in
// submission order, independently of the LBA written by the host.
class SdkCmdTransport final : private ICmdTransport {
public:
    SdkCmdTransport(DiskKey disk, const NamespaceLayout &layout,
                    std::shared_ptr<IDeviceIo> cmd_region, uint16_t first_tag,
                    std::shared_ptr<IDeviceIo> dcma = {});
    // serialize the whole submit/poll/release sequence, not individual I/O calls
    Status transfer(MoveDirection direction, NamespaceRange dram, NamespaceRange nand,
                    uint32_t timeout_ms = 5000);
    bool uncertain() const;
private:
    Status submit(const DiskKey &, uint16_t, const void *, size_t) override;
    Status read_status(const DiskKey &, uint16_t, void *, size_t) override;
    Status release_slot(const DiskKey &, uint16_t) override;
    mutable std::mutex mutex_;
    const DiskKey disk_;
    const NamespaceLayout layout_;
    std::shared_ptr<IDeviceIo> io_;
    // The engine reserves DATA[0,1024) for the firmware's DCMA command ring.
    std::shared_ptr<IDeviceIo> dcma_;
    Status prepare_reply();
    Status read_reply(DramPage &);
    Status decode(const DramPage &) const;
    Status read_ring();
    std::vector<DramPage> ring_;
    uint16_t reply_slot_{};
    uint32_t polls_{};
    bool use_dcma_{};
    uint16_t tag_, slot_{};
    bool pending_{}, completed_{};
    NamespaceRange page_{};
    DramPage sent_{};
    int last_step_{-1}, last_rsp_{-1}, last_id_{-1};
};
} // namespace kvse
