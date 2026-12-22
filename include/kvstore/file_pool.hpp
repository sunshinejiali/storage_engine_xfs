#pragma once
#include "interfaces.hpp"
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
        uint64_t chunk_bytes{4 * 1024 * 1024};
        // Maximum number of chunk files managed by this pool.
        uint32_t max_chunks{1024};
    };
    explicit XfsFilePool(Config cfg);
    // Creates the pool directory and validates pool configuration.
    Status initialize();
    // Reserves a free chunk or creates a new chunk of at least min_bytes.
    // On success, id identifies the chunk and path identifies its file.
    Status acquire(uint64_t min_bytes, ChunkId &id, std::string &path) override;
    // Releases a reserved or retired chunk back to the Free state.
    Status release(ChunkId id) override;
    // Marks a successfully reserved chunk as immutable and committed.
    Status mark_committed(ChunkId id) override;
    // Marks a committed chunk as retired after it is no longer referenced.
    Status mark_retired(ChunkId id) override;

private:
    // Free -> Reserved -> Committed -> Retired -> Free.
    // Free and Retired chunks may be reused after an explicit release.
    enum class State : uint8_t { Free, Reserved, Committed, Retired };
    struct Chunk {
        // Absolute or configured-directory-relative path to the chunk file.
        std::string path;
        // Allocated byte size of the chunk file.
        uint64_t bytes{};
        State state{State::Free};
    };
    Config cfg_;
    std::mutex mu_;
    std::unordered_map<ChunkId, Chunk> chunks_;
    ChunkId next_{1};
};
} // namespace kvse
