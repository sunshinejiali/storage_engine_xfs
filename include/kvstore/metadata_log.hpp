#pragma once
#include "interfaces.hpp"
#include <mutex>
#include <string>

namespace kvse {

class IMetadataLogVisitor {
public:
    virtual ~IMetadataLogVisitor() = default;
    virtual Status visit(uint16_t record_type, const void *payload,
                         uint32_t len) = 0;
};

class FileMetadataLog final : public IMetadataLog {
public:
    explicit FileMetadataLog(std::string path);
    ~FileMetadataLog() override;
    FileMetadataLog(const FileMetadataLog &) = delete;
    FileMetadataLog &operator=(const FileMetadataLog &) = delete;

    Status open() override;
    Status append(uint16_t type, const void *data, uint32_t bytes,
                  bool sync) override;
    Status replay(IMetadataLogVisitor &visitor);

private:
    int fd_{-1};
    bool poisoned_{};
    std::string path_;
    std::mutex mu_;
};

} // namespace kvse
