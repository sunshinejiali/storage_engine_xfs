#include "kvstore/file_pool.hpp"
#include "../temp_dir.hpp"
#include <iostream>

int main() {
    kvse::XfsFilePool::Config cfg;
    demo::TempDir tmp;
    cfg.directory = tmp.path.string();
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
