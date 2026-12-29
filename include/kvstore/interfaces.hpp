#pragma once
#include "types.hpp"
#include <memory>
namespace kvse {
struct PhysicalExtent {
    uint64_t file_offset{};
    uint64_t length_bytes{};

    // 仅输出 Namespace 绝对地址；CMD 相对地址在 StorageEngine 发 CMD 时派生。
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
    // submit() posts one 4KiB CMD page to the firmware queue. read_status()
    // returns Busy until page_use == dram_page_cplt, then copies the completed
    // page (including per-packet rsp_stu and updated page_crc). A slot must not
    // be reused until completion is observed and release_slot() succeeds.
    virtual Status submit(const DiskKey &, uint16_t slot, const void *page,
                          size_t bytes) = 0;
    virtual Status read_status(const DiskKey &, uint16_t slot, void *page,
                               size_t bytes) = 0;
    virtual Status release_slot(const DiskKey &, uint16_t slot) = 0;
};
} // namespace kvse
