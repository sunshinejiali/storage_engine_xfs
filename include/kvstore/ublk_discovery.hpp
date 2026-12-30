#pragma once
#include "namespace_layout.hpp"

namespace kvse {
struct HomiOptions {
    std::string bdf;
    uint32_t nsid{};
    uint32_t homi_id{};
};

struct UblkDevice {
    DevId id{}; // kernel ublkbN number, not a position in the scan
    std::string device;
    NamespaceLayout layout;
    Status layout_status{Status::NotFound};
    std::string mountpoint;
    HomiOptions homi;
    std::string issue;
    bool ready() const {
        return layout_status == Status::Ok && issue.empty() && !mountpoint.empty() &&
               !homi.bdf.empty() && homi.nsid && homi.homi_id;
    }
};

// Read-only snapshot, sorted by numeric device ID. Ok means enumeration
// succeeded. Inspect each entry, including offline/invalid namespaces.
Status discover_ublks(std::vector<UblkDevice> &out);
} // namespace kvse
