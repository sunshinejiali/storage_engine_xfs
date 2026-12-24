#include "kvstore/interfaces.hpp"
#include "kvstore/types.hpp"
#include <iostream>
#include <mutex>
#include <unordered_map>

namespace kvse {
class XfsFilePool final : public IFilePool {
public:
    struct Config {
        std::string directory;
        uint64_t chunk_bytes{4 * 1024 * 1024};
        uint32_t max_chunks{1024};
    };
    explicit XfsFilePool(Config cfg);
    Status initialize();
    Status recover_committed(ChunkId id) override;
    Status acquire(uint64_t min_bytes, ChunkId &id, std::string &path) override;
    Status release(ChunkId id) override;
    Status mark_committed(ChunkId id) override;
    Status mark_retired(ChunkId id) override;

private:
    enum class State : uint8_t {
        Free,
        Reserved,
        Committed,
        Retired,
        Quarantined
    };
    struct Chunk {
        std::string path;
        uint64_t bytes{};
        State state{State::Free};
    };
    Config cfg_;
    std::mutex mu_;
    std::unordered_map<ChunkId, Chunk> chunks_;
    ChunkId next_{1};
    bool initialized_{};
};
}

int main() {
    kvse::XfsFilePool::Config cfg;
    cfg.directory = "./pool_chunks";
    cfg.chunk_bytes = 4 * 1024 * 1024;
    cfg.max_chunks = 1024;

    kvse::XfsFilePool pool(cfg);

    auto st_init = pool.initialize();
    if (st_init != kvse::Status::Ok) {
        std::cerr << "pool initialize failed, status = " << static_cast<uint8_t>(st_init) << "\n";
        return 1;
    }
    std::cout << "pool initialized\n";

    kvse::ChunkId cid{};
    std::string path;
    auto st_acq1 = pool.acquire(4096, cid, path);
    if (st_acq1 != kvse::Status::Ok) {
        std::cerr << "acquire failed, status = " << static_cast<uint8_t>(st_acq1) << "\n";
        return 1;
    }
    std::cout << "acquired chunk id=" << cid << " path=" << path << "\n";

    auto st_commit = pool.mark_committed(cid);
    if (st_commit != kvse::Status::Ok) {
        std::cerr << "mark_committed failed, status = " << static_cast<uint8_t>(st_commit) << "\n";
        return 1;
    }
    std::cout << "chunk committed\n";

    auto st_acq2 = pool.acquire(4096, cid, path);
    if (st_acq2 != kvse::Status::Ok) {
        std::cerr << "second acquire failed, status = " << static_cast<uint8_t>(st_acq2) << "\n";
        return 1;
    }
    std::cout << "second acquire ok\n";

    std::cout << "demo done\n";
    return 0;
}

