#include "kvstore/data_movement.hpp"
#include "kvstore/file_pool.hpp"
#include "../temp_dir.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <random>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace kvse;
#define CHECK(x) do { if (!(x)) { std::cerr << "line " << __LINE__ << ": " #x "\n"; return 1; } } while (0)

// Map a real temporary file through XAL. All xNVMe I/O targets an independent
// sparse image, never the disk backing the test directory.
static int file_test(const fs::path &root) {
    const auto image = root / "image";
    const auto mount = root / "files";
    fs::create_directory(mount);
    std::ofstream(image).close();
    std::error_code ec;
    // FIEMAP offsets are relative to the filesystem's block device. The
    // capacity reported by statvfs can exclude metadata even on ext4.
    constexpr uint64_t base = 1ULL << 20;
    struct stat st{};
    CHECK(::stat(mount.c_str(), &st) == 0);
    const auto dev_id = std::to_string(major(st.st_dev)) + ":" +
                        std::to_string(minor(st.st_dev));
    std::ifstream size_file("/sys/dev/block/" + dev_id + "/size");
    uint64_t sectors = 0;
    uint64_t image_bytes = 0;
    if (size_file >> sectors && sectors) {
        // sysfs size is in 512-byte units, independent of the image LBA.
        CHECK(sectors <= (INT64_MAX - base) / 512);
        image_bytes = base + sectors * 512;
    } else {
        // Keep the previous estimate for environments without block sysfs.
        const auto capacity = fs::space(root, ec).capacity;
        CHECK(!ec && capacity <= INT64_MAX - (1ULL << 30));
        image_bytes = capacity + (1ULL << 30);
        std::cerr << "No sysfs size for " << dev_id << ", estimating image size\n";
    }
    std::cout << "dev=" << dev_id << " image_bytes=" << image_bytes << '\n';
    fs::resize_file(image, image_bytes, ec);
    if (ec) {
        std::cout << "Sparse image unavailable: " << ec.message() << '\n';
        return 77;
    }
    xnvme_opts opts{};
    xnvme_opts_set_defaults(&opts);
    std::unique_ptr<xnvme_dev, decltype(&xnvme_dev_close)> dev(
        xnvme_dev_open(image.c_str(), &opts), xnvme_dev_close);
    CHECK(dev);
    const auto *geo = xnvme_dev_get_geo(dev.get());
    CHECK(geo && geo->lba_nbytes && geo->tbytes > base);
    const auto lba = geo->lba_nbytes;
    CHECK(base % lba == 0);
    PartitionInfo part{"image", 1, base / lba, (geo->tbytes - base) / lba, lba};
    XnvmeDeviceIo io(dev.get(), part.start_lba, part.lba_count);

    xal_opts config{};
    config.be = XAL_BACKEND_FIEMAP;
    config.mountpoint = mount.c_str();
    struct xal *handle = nullptr;
    CHECK(!xal_open(dev.get(), &handle, &config));
    std::unique_ptr<struct xal, decltype(&xal_close)> index(handle, xal_close);
    CHECK(!xal_index(index.get()));
    config.watch_mode = XAL_WATCHMODE_READ_LEASE;
    handle = nullptr;
    CHECK(!xal_open(dev.get(), &handle, &config));
    std::unique_ptr<struct xal, decltype(&xal_close)> lease(handle, xal_close);
    XalExtentResolver resolver(dev.get(), index.get(), part, lease.get());
    XfsFilePool pool({mount.string()});
    CHECK(pool.initialize() == Status::Ok);
    ChunkId id{};
    std::string file;
    CHECK(pool.acquire(4096, id, file) == Status::Ok);
    // Inserting a hole splits one contiguous allocation. A raw mapping must
    // reject the hole, then handle the non-contiguous blocks after we fill it.
    const int fd = ::open(file.c_str(), O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    const bool inserted = ::fallocate(fd, FALLOC_FL_INSERT_RANGE, 4096, 4096) == 0;
    if (inserted) {
        std::vector<PhysicalExtent> spans;
        CHECK(resolver.refresh_index() == Status::Ok);
        CHECK(resolver.resolve_file(file, fs::file_size(file), spans) != Status::Ok);
        CHECK(spans.empty());
        char block[4096]{};
        CHECK(::pwrite(fd, block, sizeof(block), 4096) == sizeof(block));
        CHECK(::fdatasync(fd) == 0);
    }
    CHECK(::close(fd) == 0);
    const size_t bytes = fs::file_size(file);
    std::vector<PhysicalExtent> prefix;
    CHECK(resolver.resolve_prefix(file, 4096, prefix) == Status::Ok);
    CHECK(prefix.size() == 1 && prefix[0].namespace_lba_count == 4096 / lba);
    std::vector<PhysicalExtent> plan;
    CHECK(resolver.resolve_file(file, bytes, plan) == Status::Ok);
    CHECK(!inserted || plan.size() > 1);
    std::cout << "extents=" << plan.size() << " bytes=" << bytes << '\n';
    std::vector<uint8_t> src(bytes), dst(bytes);
    std::mt19937 rng(123);
    std::generate(src.begin(), src.end(), [&] { return static_cast<uint8_t>(rng()); });
    CHECK(dw(resolver, io, file, 0, src.data(), bytes) == Status::Ok);
    CHECK(dr(resolver, io, file, 0, dst.data(), bytes) == Status::Ok && dst == src);
    std::fill(dst.begin(), dst.end(), 0);
    CHECK(dr(resolver, io, file, 4096, dst.data(), 8192) == Status::Ok);
    CHECK(std::equal(dst.begin(), dst.begin() + 8192, src.begin() + 4096));
    CHECK(dw(resolver, io, file, 1, src.data(), 4096) == Status::InvalidArg);
    CHECK(dr(resolver, io, file, bytes, dst.data(), 4096) == Status::InvalidArg);
    CHECK(io.write(part.start_lba - 1, 1, src.data()) == Status::InvalidArg);
    CHECK(io.read(part.start_lba + part.lba_count - 1, 2, dst.data()) == Status::InvalidArg);
    CHECK(resolver.with_file(file, bytes, false, [](const auto &) {
        return Status::IoError;
    }) == Status::IoError);
    CHECK(dr(resolver, io, file, 0, dst.data(), 4096) == Status::Ok);
    // XAL checks ctime for a write lease. Make the metadata change after
    // the original ctime tick, even on kernels with coarse timestamp updates.
    CHECK(resolver.with_file(file, bytes, true, [&](const auto &) {
        ::usleep(30000);
        return ::chmod(file.c_str(), 0400) == 0 ? Status::Ok : Status::IoError;
    }) == Status::VersionMismatch);
    std::cout << "FIEMAP, prefix, leases, stale detection and xNVMe image I/O passed\n";
    return 0;
}

int main() {
    XalContext ctx;
    CHECK(ctx.open_homi({"0000:c5:00.0", 1, 0}, "/") == Status::InvalidArg);
    CHECK(ctx.open_homi({"0000:c5:00.0", 0, 1}, "/") == Status::InvalidArg);
    CHECK(ctx.open("0000:c5:00.0", "/", XAL_BACKEND_FIEMAP) == Status::InvalidArg);
    demo::TempDir tmp;
    return file_test(tmp.path);
}
