#include "kvstore/data_movement.hpp"

#ifdef KVSE_WITH_XAL
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

// Platform integration may provide this factory in a separate source/library.
// It must return a heap-owned real firmware CMD transport (never a mock).
extern "C" kvse::ICmdTransport *kvse_create_cmd_transport()
    __attribute__((weak));

namespace {
using namespace kvse;

void fill_pattern(std::vector<uint8_t> &data, uint8_t seed) {
    for (size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<uint8_t>((i * 131u + (i >> 3u) * 17u + seed) & 0xffu);
}

bool check(Status s, const char *what) {
    if (s != Status::Ok) {
        std::cerr << "[FAIL] " << what << ", status="
                  << static_cast<unsigned>(s) << '\n';
        return false;
    }
    std::cout << "[PASS] " << what << '\n';
    return true;
}

bool check_equal(const std::vector<uint8_t> &a,
                 const std::vector<uint8_t> &b, const char *what) {
    if (a != b) {
        std::cerr << "[FAIL] " << what << '\n';
        return false;
    }
    std::cout << "[PASS] " << what << '\n';
    return true;
}

bool prepare_xfs_file(const std::string &path, uint64_t bytes) {
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC,
                          0600);
    if (fd < 0) {
        std::cerr << "open test file: " << std::strerror(errno) << '\n';
        return false;
    }
    const int rc = ::posix_fallocate(fd, 0, static_cast<off_t>(bytes));
    const int sync_rc = rc == 0 ? ::fdatasync(fd) : -1;
    const int saved_errno = errno;
    ::close(fd);
    if (rc != 0) {
        std::cerr << "posix_fallocate: " << std::strerror(rc) << '\n';
        return false;
    }
    if (sync_rc != 0) {
        std::cerr << "fdatasync: " << std::strerror(saved_errno) << '\n';
        return false;
    }
    return true;
}
} // namespace

int main(int argc, char **argv) {
    using namespace kvse;
    if (argc != 13) {
        std::cerr << "Usage: " << argv[0]
                  << " <nvme-uri> <xfs-mount> <test-file> <node-id> <dev-id>"
                     " <ns-id> <cmd-slot> <dram-lba-4k> <nand-lba-4k>"
                     " <blocks-4k> <dram-capacity-4k> <nand-capacity-4k>\n";
        return 2;
    }

    const std::string device_uri = argv[1];
    const std::string mountpoint = argv[2];
    const std::string file_path = argv[3];
    const uint32_t node_id = static_cast<uint32_t>(std::strtoul(argv[4], nullptr, 0));
    const uint32_t dev_id = static_cast<uint32_t>(std::strtoul(argv[5], nullptr, 0));
    const uint32_t ns_id = static_cast<uint32_t>(std::strtoul(argv[6], nullptr, 0));
    const uint16_t cmd_slot = static_cast<uint16_t>(std::strtoul(argv[7], nullptr, 0));
    const uint32_t dram_lba = static_cast<uint32_t>(std::strtoul(argv[8], nullptr, 0));
    const uint32_t nand_lba = static_cast<uint32_t>(std::strtoul(argv[9], nullptr, 0));
    const uint32_t blocks = static_cast<uint32_t>(std::strtoul(argv[10], nullptr, 0));
    const uint64_t dram_capacity = std::strtoull(argv[11], nullptr, 0);
    const uint64_t nand_capacity = std::strtoull(argv[12], nullptr, 0);
    if (!blocks || blocks > 65536u) {
        std::cerr << "blocks must be in [1, 65536]\n";
        return 2;
    }
    const size_t bytes = static_cast<size_t>(blocks) * kIoAlign;
    if (!prepare_xfs_file(file_path, bytes))
        return 1;

    XalContext context;
    if (!check(context.open(mountpoint, XAL_BACKEND_FIEMAP),
               "open xNVMe device + XAL FIEMAP context"))
        return 1;
    XalExtentResolver resolver(context.device(), context.handle(),
                         context.partition());
    XnvmeDeviceIo device(context.device(),
                         context.partition().start_lba,
                         context.partition().lba_count);
    // 1) dw -> dr verifies direct xNVMe write/read against XAL-resolved XFS extents.
    std::vector<uint8_t> original(bytes), readback(bytes);
    fill_pattern(original, 0x2d);
    if (!check(dw(resolver, device, file_path, 0, original.data(), bytes),
               "dw writes file extents through xNVMe"))
        return 1;
    if (!check(dr(resolver, device, file_path, 0, readback.data(), bytes),
               "dr reads file extents through xNVMe"))
        return 1;
    if (!check_equal(original, readback, "dw/dr data compare"))
        return 1;

    // The firmware CMD transport is deliberately not synthesized here.
    // A platform must link/provide the real CMD queue adapter.
    if (!kvse_create_cmd_transport) {
        std::cout << "[SKIP] real ICmdTransport provider is not linked; "
                     "cw/cr were not emulated.\n";
        std::cout << "=== RESULT: DW_DR_PASS_CW_CR_PENDING ===\n";
        return 77;
    }
    ICmdTransport *transport = kvse_create_cmd_transport();
    if (!transport) {
        std::cout << "[SKIP] real ICmdTransport factory returned null.\n";
        return 77;
    }

    CmdTransferConfig cmd{};
    cmd.disk = {node_id, dev_id, ns_id};
    cmd.slot = cmd_slot;
    cmd.dram_lba = dram_lba;
    cmd.nand_lba = nand_lba;
    cmd.lba_size = blocks;
    cmd.dram_capacity_4k = dram_capacity;
    cmd.nand_capacity_4k = nand_capacity;

    if (!check(cw(*transport, cmd), "cw submits DRAM -> NAND firmware CMD"))
        return 1;

    // dw overwrites the XFS file's Namespace extents. This is intentionally
    // independent of the firmware DRAM buffer; the two address spaces are not
    // aliases. dr below therefore validates dw/dr only, not the data restored
    // by cr. CMD payload verification requires a real DRAM-region read API.
    std::vector<uint8_t> overwritten(bytes), final_read(bytes);
    fill_pattern(overwritten, 0xa5);
    if (!check(dw(resolver, device, file_path, 0, overwritten.data(), bytes),
               "dw overwrites the XFS file extents"))
        return 1;
    if (!check(cr(*transport, cmd), "cr submits NAND -> DRAM firmware CMD"))
        return 1;
    if (!check(dr(resolver, device, file_path, 0, final_read.data(), bytes),
               "dr reads the XFS file extents after CMD operations"))
        return 1;
    if (!check_equal(overwritten, final_read,
                     "post-CMD dr confirms independent XFS extent contents"))
        return 1;

    std::cout << "[PASS] cw/cr firmware CMD completions\n"
              << "[WARN] cw/cr data round-trip is not byte-verified: ICmdTransport "
                 "returns CMD completion only; no DRAM-region read interface "
                 "exists in this project.\n"
              << "=== RESULT: DW_DR_PASS_CW_CR_CMD_PASS_DATA_VERIFY_PENDING ===\n";
    delete transport;
    return 0;
}
#else
#include <iostream>
int main() {
    std::cerr << "KVSE_WITH_XAL=ON is required for this integration test.\n";
    return 77;
}
#endif
