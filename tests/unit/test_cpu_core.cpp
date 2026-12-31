#include "check.hpp"
#include "kvstore/file_pool.hpp"
#include "temp_dir.hpp"

using namespace kvse;

int main() {
    demo::TempDir tmp;
    XfsFilePool pool({tmp.path.string(), kIoAlign, 2});
    CHECK(pool.initialize() == Status::Ok);
    ChunkId first{}, second{}, reused{};
    std::string path;
    CHECK(pool.acquire(kIoAlign, first, path) == Status::Ok);
    CHECK(pool.mark_committed(first) == Status::Ok);
    CHECK(pool.release(first) == Status::VersionMismatch);
    CHECK(pool.acquire(kIoAlign, second, path) == Status::Ok && second != first);
    CHECK(pool.acquire(kIoAlign, reused, path) == Status::OutOfSpace);
    CHECK(pool.release(second) == Status::Ok);
    CHECK(pool.acquire(kIoAlign, reused, path) == Status::Ok && reused == second);
    CHECK(pool.mark_retired(first) == Status::Ok);
    CHECK(pool.acquire(kIoAlign, reused, path) == Status::OutOfSpace);
}
