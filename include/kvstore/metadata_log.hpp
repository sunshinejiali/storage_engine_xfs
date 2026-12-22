#pragma once
#include "interfaces.hpp"
#include <string>
namespace kvse {
class FileMetadataLog final : public IMetadataLog {
public:
  explicit FileMetadataLog(std::string path);
  ~FileMetadataLog();
  Status open();
  Status append(uint16_t, const void *, uint32_t, bool) override;

private:
  int fd_{-1};
  std::string path_;
  std::mutex mu_;
};
} // namespace kvse
