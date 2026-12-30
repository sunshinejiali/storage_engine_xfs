#pragma once
#include "kvstore/ublk_discovery.hpp"

namespace kvse::detail {
// Unit tests supply a fixture tree and a substitute for lstat(2).
using DeviceNumber = std::string (*)(const std::filesystem::path &);
Status discover(const std::filesystem::path &root, DeviceNumber, std::vector<UblkDevice> &);
} // namespace kvse::detail
