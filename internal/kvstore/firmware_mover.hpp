#pragma once
#include "kvstore/sdk_cmd_transport.hpp"
#include "kvstore/file_pool.hpp"

namespace kvse {
// Owned by one registered disk. Calls serialized by StorageEngine.
// Data devices are used for verification, never as a CW/CR fallback.
class FirmwareMover {
public:
    FirmwareMover(DiskKey, const NamespaceLayout &, std::shared_ptr<IDeviceIo> cmd,
                  std::shared_ptr<IDeviceIo> dram, std::shared_ptr<IDeviceIo> nand);
    Status start(IFilePool &dram, XfsFilePool &nand, IExtentResolver &resolver,
                 ChunkId *probe_chunk = nullptr);
    Status copy(MoveDirection, const SegmentList &dram, const SegmentList &nand,
                XfsFilePool &pool, IExtentResolver &resolver);
    bool ready() const { return verified_ && !transport_.uncertain(); }
    bool uncertain() const { return transport_.uncertain(); }

private:
    Status copy_range(MoveDirection, NamespaceRange dram, NamespaceRange nand);
    const DiskKey disk_;
    const NamespaceLayout layout_;
    SdkCmdTransport transport_;
    std::shared_ptr<IDeviceIo> dram_io_, nand_io_;
    bool started_{}, verified_{};
};
} // namespace kvse
