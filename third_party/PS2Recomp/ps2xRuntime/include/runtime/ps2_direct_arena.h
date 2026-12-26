// [gta-recomp] Direct 4 GiB virtual guest memory arena (PS2X_DIRECT_ARENA).
// Reserves 4 GiB + 64 KiB of virtual address space, commits RDRAM [0..ramSize) and Scratchpad
// [0x70000000..0x70004000) directly at their guest offsets, and traps MMIO / RDRAM mirrors /
// top-16B wrap / page-protected watchpoints via VEH (Windows) or SIGSEGV (Linux) so hot
// guest READ*/WRITE* paths execute without per-access limit branches.
#pragma once

#include <cstddef>
#include <cstdint>

class PS2Runtime;
struct R5900Context;

namespace ps2directarena
{
    inline constexpr uint32_t kArenaAddrMask = 0x5FFFFFFFu;          // collapses 0x20/0x80/0xA0 mirrors -> 0x00 and 0x70/0xF0 scratchpad -> 0x50
    inline constexpr uint32_t kArenaScratchpadOffset = 0x50000000u;  // PS2_SCRATCHPAD_BASE & kArenaAddrMask
    inline constexpr uint64_t kArenaReserveBytes = 0x60010000ULL;    // 1.5 GiB + 64 KiB guard tail

    struct Stats
    {
        uint64_t mmioReads = 0;
        uint64_t mmioWrites = 0;
        uint64_t mirrorReads = 0;
        uint64_t mirrorWrites = 0;
        uint64_t wrapReads = 0;
        uint64_t wrapWrites = 0;
        uint64_t scratchReads = 0;
        uint64_t scratchWrites = 0;
        uint64_t watchHits = 0;
        uint64_t rwatchHits = 0;
    };

    // Allocates the direct arena (or legacy memory when PS2X_DIRECT_ARENA compile flag is 0).
    // On success, returns rdram base and sets scratchpadOut.
    uint8_t *allocate(size_t ramSize, bool wantWriteWatch, uint8_t *&scratchpadOut);
    void release(uint8_t *rdram, uint8_t *scratchpad);
    void bindRuntime(uint8_t *rdram, PS2Runtime *runtime);

    bool active();
    bool isArenaAddress(const void *ptr);
    bool isScratchpadInArena(const uint8_t *rdram, const uint8_t *scratchpad);
    bool verifyOutOfArenaChaining();
    uint32_t lastTrapMxcsr(); // the MXCSR the last trapped access was carried out in

    void setWriteWatch(uint8_t *rdram, uint32_t lo, uint32_t hi);
    void setReadWatch(uint8_t *rdram, uint32_t lo, uint32_t hi);
    void clearWatches(uint8_t *rdram);

    Stats stats();
    void resetStats();

    // RAII scope for threads executing guest code outside EeScheduler::currentContext()
    // (such as animation worker slices and selftests).
    struct TlsContextScope
    {
        R5900Context *prev;
        explicit TlsContextScope(R5900Context *ctx) noexcept;
        ~TlsContextScope();
        TlsContextScope(const TlsContextScope &) = delete;
        TlsContextScope &operator=(const TlsContextScope &) = delete;
    };

    R5900Context *currentTlsContext() noexcept;
}
