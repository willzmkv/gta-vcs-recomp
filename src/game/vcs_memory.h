// The game's memory past the PS2's 32 MB (docs/FORK.md T10, docs/game-internals.md 9e). The host holds 64 MB of EE RAM
// and the game sees the PS2's 32 (runtime/ps2_memory.h); the upper 32 MB are the port's. VCS streams every model and
// texture dictionary into one heap of 5.4 MB, which FUN_002E5688 takes from its main heap at boot: built in the upper
// memory instead, it can be larger, so more stays loaded (more car variety, room for large mods) - and the main heap
// keeps the 5.4 MB. The world's buildings are not in it (the level's areas: game-internals.md 9f).
#pragma once

#include "runtime/ps2_memory.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

class PS2Runtime;

namespace vcs::memory
{
    // Game > Memory > Streaming memory (applies at the next start: the heap is built at boot).
    void registerSettings();
    // The hook on FUN_002E5688, and the `memstate` command (tools: the streaming heap's size / in use / free).
    void install(PS2Runtime &runtime);

    // Where the upper memory starts (the PS2's 32 MB), and the first byte after the streaming heap there: what is free for
    // the port beyond it (resident model replacements, T10 step 4). 0 when the game's heap is used.
    constexpr uint32_t kExtendedBase = 0x02000000u;
    // The HD world's extra cells (game/vcs_world_hd.cpp): their pieces and the drawn lists, past the streaming heap's
    // largest size and below the 2 MB reserve at the top (runtime/ps2_memory.h: 128 MB on the host).
    constexpr uint32_t kHdWorldBase = 0x04000000u;
    constexpr uint32_t kHdWorldSize = 0x03000000u;
    // The world sectors' cached packets (the heap 0x6F3DB8, 512 KB in the main heap on the PS2: full, every sector's
    // packet is built again each frame into the frame's packet buffer) - 8 MB here with Streaming memory above the PS2's.
    constexpr uint32_t kPacketHeapBase = 0x07000000u;
    constexpr uint32_t kPacketHeapSize = 0x00800000u;
    // The double-buffered RSL/DMA packet buffer (0x00520F90): on PS2 two halves of 0xE6670 bytes at +0x20; on PC
    // expanded to 2 x 2 MB at 0x07800000..0x07BFFFFF (between kPacketHeap and vcs_world_hd_coronas at 0x07C00000) so
    // wide views / HD cells / high-speed camera shifts never hit the 921 KB guest cutoffs (VCS_PACKET_BUFFER_EXPAND=0).
    constexpr uint32_t kGuestPacketBuffer = 0x00520F90u;
    constexpr uint32_t kGuestPacketHalfBytes = 0x000E6670u;
    constexpr uint32_t kPacketBufferBase = 0x07800000u;
    constexpr uint32_t kPacketHalfBytes = 0x00200000u;

    inline bool expandedPacketBuffer() noexcept
    {
        static const bool enabled =
            !(std::getenv("VCS_PACKET_BUFFER_EXPAND") && *std::getenv("VCS_PACKET_BUFFER_EXPAND") == '0');
        return enabled;
    }

    inline bool isMainPacketBuffer(uint32_t pktObj) noexcept
    {
        return (pktObj & PS2_RAM_MASK) == kGuestPacketBuffer;
    }

    inline uint32_t packetHalfBytes(uint32_t pktObj = kGuestPacketBuffer) noexcept
    {
        return (expandedPacketBuffer() && isMainPacketBuffer(pktObj)) ? kPacketHalfBytes : kGuestPacketHalfBytes;
    }

    inline uint32_t packetHalfBase(uint32_t pktObj, uint32_t half) noexcept
    {
        if (expandedPacketBuffer() && isMainPacketBuffer(pktObj))
            return kPacketBufferBase + (half & 1u) * kPacketHalfBytes;
        return (pktObj & PS2_RAM_MASK) + 0x20u + (half & 1u) * kGuestPacketHalfBytes;
    }

    inline bool activeHalfBounds(const uint8_t *rdram, uint32_t &start, uint32_t &end,
                                 uint32_t pktObj = kGuestPacketBuffer) noexcept
    {
        uint32_t half = 0;
        std::memcpy(&half, rdram + ((pktObj + 0x14u) & PS2_RAM_MASK), 4);
        if (half > 1u)
            return false;
        start = packetHalfBase(pktObj, half);
        end = start + packetHalfBytes(pktObj);
        return true;
    }

    inline bool halfBoundsForAddr(uint32_t addr, uint32_t &start, uint32_t &end,
                                  uint32_t pktObj = kGuestPacketBuffer) noexcept
    {
        const uint32_t a = addr & PS2_RAM_MASK;
        const uint32_t halfLen = packetHalfBytes(pktObj);
        for (uint32_t h = 0; h < 2u; ++h)
        {
            const uint32_t lo = packetHalfBase(pktObj, h);
            const uint32_t hi = lo + halfLen;
            if (a >= lo && a < hi)
            {
                start = lo;
                end = hi;
                return true;
            }
        }
        return false;
    }

    inline bool inPacketBuffer(uint32_t addr) noexcept
    {
        const uint32_t a = addr & PS2_RAM_MASK;
        if (a >= kGuestPacketBuffer && a < kGuestPacketBuffer + 0x20u + 2u * kGuestPacketHalfBytes)
            return true;
        return expandedPacketBuffer() && a >= kPacketBufferBase && a < kPacketBufferBase + 2u * kPacketHalfBytes;
    }

    inline uint32_t packetUsedRaw(const uint8_t *rdram, uint32_t pktObj = kGuestPacketBuffer) noexcept
    {
        uint32_t start = 0, end = 0;
        if (!activeHalfBounds(rdram, start, end, pktObj))
            return 0u;
        uint32_t cur = 0, tail = 0;
        std::memcpy(&cur, rdram + ((pktObj + 0x18u) & PS2_RAM_MASK), 4);
        std::memcpy(&tail, rdram + ((pktObj + 0x1Cu) & PS2_RAM_MASK), 4);
        cur &= PS2_RAM_MASK;
        tail &= PS2_RAM_MASK;
        const int32_t up = (static_cast<int32_t>(cur - (start - 0x10u)) >> 4) << 4;
        const int32_t down = static_cast<int32_t>(end - tail);
        const int32_t total = up + down;
        return total > 0 ? static_cast<uint32_t>(total) : 0u;
    }

    inline uint32_t packetSpace(const uint8_t *rdram, uint32_t pktObj = kGuestPacketBuffer) noexcept
    {
        const uint32_t half = packetHalfBytes(pktObj);
        const uint32_t used = packetUsedRaw(rdram, pktObj);
        return used < half ? (half - used) : 0u;
    }

    // Virtual usage reported to guest FUN_00476770 callers that compute (0xE6670 - used): keeps remaining headroom above
    // 512 KB until actual remaining space enters the last 512 KB, then maps 1:1 to real remaining bytes.
    inline uint32_t packetGuestUsed(const uint8_t *rdram, uint32_t pktObj = kGuestPacketBuffer) noexcept
    {
        const uint32_t raw = packetUsedRaw(rdram, pktObj);
        if (!expandedPacketBuffer() || !isMainPacketBuffer(pktObj))
            return raw;
        constexpr uint32_t kSafetyWindow = 0x00080000u;
        static_assert(kPacketHalfBytes > kSafetyWindow);
        static_assert(kGuestPacketHalfBytes > kSafetyWindow);
        const uint32_t avail = raw < kPacketHalfBytes ? (kPacketHalfBytes - raw) : 0u;
        if (avail <= kSafetyWindow)
            return kGuestPacketHalfBytes - avail;
        constexpr uint32_t kGuestHead = kGuestPacketHalfBytes - kSafetyWindow;
        constexpr uint32_t kRealHead = kPacketHalfBytes - kSafetyWindow;
        return static_cast<uint32_t>((static_cast<uint64_t>(raw) * (kGuestHead - 1u)) / kRealHead);
    }

    uint32_t extendedUsedEnd();
    // Base RDRAM host pointer (PS2_RAM_SIZE bytes), published with release semantics on memory::install().
    uint8_t *guestRam() noexcept;
    // The Streaming memory setting in MB (0: the PS2's heap, inside the main heap). Above 0 the main heap keeps the PS2's
    // 5.4 MB, which the larger pools use (game/vcs_distance.cpp).
    int streamingMegabytes();
}
