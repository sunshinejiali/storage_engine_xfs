#pragma once
#include "interfaces.hpp"
#include "namespace_layout.hpp"
#include <mutex>
#include <unordered_map>
namespace kvse {
// Manages fixed-size XFS chunk files and their reservation lifecycle.
// A chunk may be reused only while it is in the Free state.
class XfsFilePool final : public IFilePool {
public:
    struct Config {
        // Directory on the XFS filesystem that will store chunk files.
        std::string directory;
        // Size used to round each newly allocated chunk.
        uint64_t chunk_bytes{kChunkBytes};
        // Maximum number of chunk files managed by this pool.
        uint32_t max_chunks{1024};
    };
    explicit XfsFilePool(Config cfg);
    // Production NAND pools must exclude the firmware-reserved XFS prefix.
    XfsFilePool(Config, const NamespaceLayout &, std::shared_ptr<IExtentResolver>);
    // Creates the pool directory and validates pool configuration.
    Status initialize();
    // Reconciles a chunk found on disk with a durable COMMIT record.
    Status recover_committed(ChunkId id) override;
    // Reserves a free chunk or creates a new chunk of at least min_bytes.
    // On success, id identifies the chunk and path identifies its file.
    Status acquire(uint64_t min_bytes, ChunkId &id, std::string &path) override;
    // Only engine-owned reservations (CW) or committed chunks (CR).
    Status describe(ChunkId id, bool write, std::string &path, uint64_t &bytes);
    // Releases an uncommitted Reserved chunk after its I/O has drained.
    Status release(ChunkId id) override;
    // Marks a successfully reserved chunk as immutable and committed.
    Status mark_committed(ChunkId id) override;
    // Marks a committed chunk as retired after it is no longer referenced.
    Status mark_retired(ChunkId id) override;

private:
    // Free -> Reserved -> Committed -> Retired. Retired is not reusable until
    // GC.
    enum class State : uint8_t {
        Free,
        Reserved,
        Committed,
        Retired,
        Quarantined
    };
    struct Chunk {
        // Absolute or configured-directory-relative path to the chunk file.
        std::string path;
        // Allocated byte size of the chunk file.
        uint64_t bytes{};
        State state{State::Free};
    };
    Status acquire_locked(uint64_t, ChunkId &, std::string &);
    Config cfg_;
    std::optional<NamespaceLayout> layout_;
    std::shared_ptr<IExtentResolver> resolver_;
    std::mutex mu_;
    std::unordered_map<ChunkId, Chunk> chunks_;
    ChunkId next_{1};
    bool initialized_{};
};
} // namespace kvse
