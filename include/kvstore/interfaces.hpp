#pragma once
#include "types.hpp"
#include <memory>
namespace kvse {
struct PhysicalExtent {
    uint64_t file_offset{};
    uint64_t length_bytes{};

    // CMD 使用
    uint64_t region_offset_4k{};
    uint64_t count_4k{};

    // GPU 使用
    uint64_t namespace_lba{};
    uint64_t namespace_lba_count{};

    uint8_t flags{};
};
class IExtentResolver {
public:
    virtual ~IExtentResolver() = default;
    virtual Status refresh_index() = 0;
    virtual Status resolve_file(const std::string &absolute_path,
                                uint64_t expected_bytes,
                                std::vector<PhysicalExtent> &out) = 0;
};
class IFilePool {
public:
    virtual ~IFilePool() = default;
    virtual Status acquire(uint64_t min_bytes, ChunkId &id,
                           std::string &path) = 0;
    virtual Status release(ChunkId id) = 0;
    virtual Status mark_committed(ChunkId id) = 0;
    virtual Status mark_retired(ChunkId id) = 0;
    virtual Status recover_committed(ChunkId) { return Status::InvalidArg; }
};
class IDeviceIo {
public:
    virtual ~IDeviceIo() = default;
    virtual Status write(uint64_t lba, uint32_t lba_count,
                         const void *data) = 0;
    virtual Status read(uint64_t lba, uint32_t lba_count, void *data) = 0;
    virtual Status flush() = 0;
};
class IL2pPublisher {
public:
    virtual ~IL2pPublisher() = default;
    virtual Status publish(const L2PEntry &entry, MapEpoch global_epoch) = 0;
    virtual Status erase(ObjectId object, MapEpoch global_epoch) = 0;
};
class IMetadataLog {
public:
    virtual ~IMetadataLog() = default;
    virtual Status open() { return Status::Ok; }
    virtual Status append(uint16_t type, const void *data, uint32_t bytes,
                          bool sync) = 0;
};
class ICmdTransport {
public:
    virtual ~ICmdTransport() = default;
    virtual Status submit(const DiskKey &, uint16_t slot, const void *page,
                          size_t bytes) = 0;
    virtual Status read_status(const DiskKey &, uint16_t slot, void *page,
                               size_t bytes) = 0;
    virtual Status release_slot(const DiskKey &, uint16_t slot) = 0;
};
} // namespace kvse
