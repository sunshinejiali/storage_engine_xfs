#include "check.hpp"
#include "kvstore/storage_engine.hpp"
#include "temp_dir.hpp"
#include <fstream>

using namespace kvse;
namespace {
constexpr uint64_t base = 0x20000;
constexpr BeginAssemblyReq request{42, 2 * kChunkBytes, TargetMedia::Nand, 99};

struct Resolver final : IExtentResolver {
    uint64_t next = base;
    Status refresh_index() override { return Status::Ok; }
    Status resolve_file(const std::string &, uint64_t bytes,
                        std::vector<PhysicalExtent> &out) override {
        out = {{0, bytes, next, bytes / kIoAlign}};
        next += bytes / kIoAlign;
        return Status::Ok;
    }
};

struct Publisher final : IL2pPublisher {
    int calls{};
    Status publish(const L2PEntry &entry, MapEpoch epoch) override {
        CHECK(entry.object == request.object_id && epoch == 1);
        return ++calls == 1 ? Status::IoError : Status::Ok;
    }
    Status erase(ObjectId, MapEpoch) override { return Status::InvalidArg; }
};

void register_disk(StorageEngine &engine, const std::filesystem::path &dir) {
    StorageEngine::DiskRuntime disk{};
    disk.config.key = {0, 1, 1};
    disk.config.namespace_lbas = 1ULL << 30;
    disk.config.dram = {0x10000, 16384};
    disk.config.nand = {base, 16384};
    auto pool = std::make_shared<XfsFilePool>(XfsFilePool::Config{dir.string()});
    CHECK(pool->initialize() == Status::Ok);
    disk.nand_pool = pool;
    disk.xal = std::make_shared<Resolver>();
    CHECK(engine.register_disk(disk) == Status::Ok);
}

void write_and_retry(StorageEngine &engine) {
    L2PEntry entry;
    auto plan = engine.begin_assembly(request);
    CHECK(plan.status == Status::Ok && plan.extents.size() == 2);
    CHECK(engine.read_lookup(42, 0, kIoAlign, entry) == Status::NotFound);
    auto retry = engine.begin_assembly(request);
    CHECK(retry.status == Status::Ok && retry.assembly_id == plan.assembly_id);
    CHECK(retry.extents.size() == plan.extents.size());
    for (size_t i = 0; i < plan.extents.size(); ++i) {
        const auto &a = plan.extents[i], &b = retry.extents[i];
        CHECK(a.disk == b.disk && a.access_token == b.access_token);
        CHECK(a.namespace_lba == base + i * kChunkBytes / kIoAlign);
        CHECK(a.namespace_lba == b.namespace_lba && a.lba_count == b.lba_count);
        CHECK(a.object_offset_bytes == i * kChunkBytes && b.object_offset_bytes == i * kChunkBytes);
    }
    const ObjectWriteDoneReq done{plan.assembly_id, WriteResult::Success};
    CHECK(engine.object_write_done(done).status == Status::IoError);
    CHECK(engine.read_lookup(42, 0, kIoAlign, entry) == Status::Ok && entry.epoch == 1);
    CHECK(engine.object_write_done(done).status == Status::Busy);
    CHECK(engine.object_write_done({plan.assembly_id, WriteResult::Failed}).status == Status::Busy);
    CHECK(engine.retry_gpu_publish(42) == Status::Ok);
    CHECK(engine.object_write_done(done).committed_epoch == 1);
    CHECK(engine.begin_assembly(request).status == Status::AlreadyExists);
    auto failed = engine.begin_assembly({43, kIoAlign, TargetMedia::Nand});
    CHECK(failed.status == Status::Ok);
    CHECK(engine.object_write_done({failed.assembly_id, WriteResult::Failed,
                                    WriteError::DeviceError}).status == Status::Ok);
    CHECK(engine.read_lookup(43, 0, kIoAlign, entry) == Status::NotFound);
}
} // namespace

int main() {
    demo::TempDir tmp;
    auto path = tmp.path / "metadata.log";
    {
        FileMetadataLog log(path.string());
        CHECK(log.open() == Status::Ok);
        Publisher publisher;
        L2PManager map(&publisher);
        StorageEngine engine(map, log);
        register_disk(engine, tmp.path);
        write_and_retry(engine);
        CHECK(publisher.calls == 2 && map.epoch() == 1);
    }
    const auto size = std::filesystem::file_size(path);
    std::ofstream(path, std::ios::app) << "torn";
    FileMetadataLog log(path.string());
    CHECK(log.open() == Status::Ok);
    L2PManager map;
    StorageEngine recovered(map, log);
    register_disk(recovered, tmp.path);
    CHECK(recovered.recover() == Status::Ok);
    CHECK(std::filesystem::file_size(path) == size);
    L2PEntry entry;
    CHECK(recovered.read_lookup(42, 0, request.object_size_bytes, entry) == Status::Ok);
    CHECK(entry.epoch == 1 && entry.nand && entry.nand->size() == 2 && !entry.dram);
    CHECK(entry.nand->front().extent.physical.start_lba == base);
    CHECK(recovered.read_lookup(43, 0, kIoAlign, entry) == Status::NotFound);
}
