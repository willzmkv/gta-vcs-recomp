// [vcs][sa] Dynamic post-boot GTA3PS2.IMG streaming-table relocation & live eviction coordinator (Master Plan Task 5.5).
//
// When a mod toggled at runtime replaces a GTA3PS2.IMG entry with a larger file (e.g. a converted PC car
// `.dff`/`.txd` that outgrows the disc's sector span), `vcs_stream.cpp` places its bytes at virtual LSNs
// past the disc (`>= kVirtualLsn`) and queues the `CStreamingInfo` (`+0x10` offset, `+0x14` sectors) update
// here. Moves are applied atomically on the game thread only when none of the target entries is currently
// reading or finishing (`state == 3 || state == 4`), preventing mid-DMA corruption.
//
// VCS_IMGMOVE=0 disables post-boot streaming-table relocation.
// VCS_LIVE_EVICT=0 disables automatic live eviction (#68) of dirty vehicle/ped/weapon models.
// Control command: `imgmove [status]`.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vcs::imgmove
{
    struct Move
    {
        std::string name;
        uint32_t resourceIndex = 0;
        uint32_t newOffsetSectors = 0; // relative to GTA3PS2.IMG start LSN
        uint32_t newSectorCount = 0;
    };

    struct Stats
    {
        bool enabled = true;
        uint64_t batchesQueued = 0;
        uint64_t batchesApplied = 0;
        uint64_t entriesPatched = 0;
        uint64_t deferredWaits = 0;
        size_t waitingBatches = 0;
    };

    // Returns true unless VCS_IMGMOVE=0.
    bool enabled();

    // Pure helper (unit-tested in selftest.cpp): checks if a VCS CStreamingInfo load state byte
    // is safe to relocate (not reading=3 or finishing=4).
    bool isStateSafeToMove(uint8_t loadState) noexcept;

    // Pure helper (unit-tested in selftest.cpp): applies a move batch directly onto a synthetic or real
    // VCS CStreamingInfo array (`stride = 0x18`, `+0x0C` state, `+0x10` offset, `+0x14` sectors).
    // Returns true if applied atomically, false if any entry in `moves` was actively reading/finishing.
    bool applyBatchToTable(uint8_t *streamingTable, uint32_t resourceCount, const std::vector<Move> &moves);

    // Queues a batch of moves to apply on the game thread at the next safe frame.
    void queueMoves(std::vector<Move> moves, uint32_t imgLsn, uint32_t newArchiveBytes);

    // Called from the game thread (e.g. via vcs_stream / rig tick) to apply pending batches safely.
    void pumpOnGameThread(uint8_t *rdram);

    // Registers the `imgmove` control command.
    void installControlCommand();

    void resetForTests();
    Stats stats();
} // namespace vcs::imgmove
