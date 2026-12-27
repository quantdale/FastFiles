#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <windows.h>

#include "ffprotocol/SnapshotFormat.h"

namespace ffengine {

// Task 4.7/4.8: publishes the engine's current view of enumerated
// directories into immutable, generation-sized memory-mapped sections
// (design.md D3) so a UI client can read already-published directory contents
// with zero IPC round trip. The stable prefix is suffixed by the Terminal
// Services session ID and a per-engine GUID epoch so concurrently logged-on
// sessions and restarts cannot collide.
//
// Immutable generations: Publish() creates and completely initializes a new
// mapping named <prefix>.<generation>, then the UI is notified of that name's
// generation. The engine keeps only the current mapping; a UI that still holds
// the previous mapping can finish reading it safely.
//
// Generation zero is the "no committed generation" sentinel and is never
// published. Start() commits a canonical empty snapshot (zero directories,
// non-empty payload) as the first usable generation
// (kFirstGeneration), so a successful Start always exposes a valid,
// parseable snapshot to a subscribing client before any directory has been
// requested or any index rebuild has published (fix-initial-snapshot-handshake).
class SnapshotPublisher {
public:
    // fix-initial-snapshot-handshake: the generation committed by Start().
    // First content Publish() therefore returns kFirstGeneration + 1.
    static constexpr uint64_t kFirstGeneration = 1;
    // Retain up to 4 preceding generation mappings across rapid publishes so
    // a UI client catching up between SubscribeAck/NewGeneration and
    // MapSnapshotGeneration never encounters a vanished mapping.
    static constexpr size_t kMaxRetainedPreviousMappings = 4;

#ifdef FF_SNAPSHOT_PUBLISHER_TESTING
    // fix-initial-snapshot-handshake failure-injection seams (test-only).
    // A hook returning nullptr simulates a CreateFileMappingW/MapViewOfFile
    // failure; the production calls are used whenever no hook is installed.
    using TestCreateFileMapping = std::function<HANDLE(const std::wstring& name)>;
    using TestMapViewOfFile = std::function<uint8_t*(HANDLE mapping)>;
    using TestWriteSnapshot = std::function<bool(uint8_t* destination, size_t capacity)>;
    static void SetCreateFileMappingHook(TestCreateFileMapping hook);
    static void SetMapViewOfFileHook(TestMapViewOfFile hook);
    static void SetWriteSnapshotHook(TestWriteSnapshot hook);
#endif

    // Optional attribution seam for the explicit scalability benchmark. The
    // regular publisher call passes no timing object and emits no logging.
    struct PublishTimings {
        double serializationMs = 0.0;
        double copyAndCommitMs = 0.0;
        size_t serializedBytes = 0;
    };

    ~SnapshotPublisher();

    bool Start(DWORD sessionId, const std::wstring& sectionPrefixOverride = {});
    void Stop();

    // Replaces the full published view with a new immutable generation.
    // Returns the new generation ID, or 0 on failure (e.g. serialized size
    // exceeds the bounded 256 MiB payload capacity).
    uint64_t Publish(const std::map<std::wstring, ffprotocol::SnapshotDirectory>& directories,
                     PublishTimings* timings = nullptr);
    uint64_t Publish(const ffprotocol::CaseInsensitiveSnapshotMap& directories,
                     PublishTimings* timings = nullptr);
    // performance-closure-and-multisurface-acceleration 6.1: pooled-name
    // model overload. Emits exactly the same bytes as the owning overloads
    // (shared layout implementation) without per-entry owning strings.
    uint64_t Publish(const ffprotocol::PooledCaseInsensitiveSnapshotMap& directories,
                     PublishTimings* timings = nullptr);
    uint64_t Publish(const ffprotocol::PooledSnapshotMap& directories,
                     PublishTimings* timings = nullptr);

    // Stable prefix sent in SubscribeAck. The generation suffix is appended
    // by CurrentSectionName() and is intentionally not part of this value.
    const std::wstring& SectionName() const noexcept { return sectionPrefix_; }
    std::wstring CurrentSectionName() const;
    uint64_t CurrentGeneration() const noexcept { return generation_.load(); }

private:
    using SnapshotWriter = std::function<bool(uint8_t* destination, size_t capacity)>;

    bool CreateGenerationMapping(uint64_t generation, size_t payloadSize,
                                 const SnapshotWriter& writer, HANDLE& mapping,
                                 uint8_t*& view, double* serializationMs) noexcept;
    uint64_t PublishPayload(size_t payloadSize, const SnapshotWriter& writer,
                            PublishTimings* timings);

    struct MappingSlot {
        HANDLE mapping = nullptr;
        uint8_t* view = nullptr;
    };

    HANDLE mapping_ = nullptr;
    uint8_t* view_ = nullptr;
    // Retain the most recent previous generation mappings (up to
    // kMaxRetainedPreviousMappings) so rapid refreshes do not invalidate a
    // generation that a UI client is in the middle of mapping.
    std::deque<MappingSlot> previousMappings_;
    std::wstring sectionPrefix_;
    std::atomic<uint64_t> generation_{0};
    mutable std::mutex publishMutex_;
};

} // namespace ffengine
