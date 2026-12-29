#pragma once
#include "interfaces.hpp"
#include "namespace_layout.hpp"
#include <map>
#include <mutex>

namespace kvse {
// No file or FIEMAP on the DRAM partition. A chunk ID is the first 4K
// block within DATA plus one (zero is an invalid chunk ID).
class DramPool final : public IFilePool {
public:
    explicit DramPool(const NamespaceLayout &layout) : layout_(layout) {}
    Status acquire(uint64_t, ChunkId &, std::string &) override;
    Status resolve_reserved(ChunkId, const std::string &, uint64_t, IExtentResolver &,
                            std::vector<PhysicalExtent> &) override;
    Status release(ChunkId) override;
    Status mark_committed(ChunkId) override;
    Status mark_retired(ChunkId) override;
    // The journal alone cannot prove volatile DRAM survived a reset.
    Status recover_committed(ChunkId) override { return Status::Offline; }

private:
    enum class State { Reserved, Committed, Retired };
    struct Allocation { uint64_t blocks; State state; };
    const NamespaceLayout layout_;
    std::map<ChunkId, Allocation> used_;
    std::mutex mu_;
};
} // namespace kvse
