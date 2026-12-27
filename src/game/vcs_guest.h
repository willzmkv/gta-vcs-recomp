// [gta-recomp][sa] Safe guest RAM view for host modules (src/game/vcs_guest.h).
// Parameterized by PS2_RAM_SIZE (128 MB), PS2_RAM_MASK, and PS2_GUEST_RAM_SIZE (32 MB):
// accesses <= 32 MB stay inside [kGuestRamLow, PS2_GUEST_RAM_SIZE); pointers > 32 MB are accepted ONLY when strictly
// contained inside a single mapped VCS extended region (streaming heap, HD world, sector packet heap, expanded
// packet buffer, HD coronas buffer, or EntryInfoNode overflow reserve). Misaligned or unmapped accesses return 0 / false.
#pragma once

#include "game/vcs_memory.h"
#include "game/vcs_world_hd.h"
#include "runtime/ps2_memory.h"
#include "util/env.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>

namespace vcs_guest
{
    constexpr uint32_t kGuestRamLow = 0x00010000u;     // above PS2 kernel low vectors; includes 0x6xxxx font/prompt tables
    constexpr uint32_t kHdCoronasBase = 0x07C00000u;
    constexpr uint32_t kHdCoronasSize = 0x00040000u;
    constexpr uint32_t kTopReserveBase = PS2_RAM_SIZE - 2u * 1024u * 1024u;
    constexpr uint32_t kTopReserveMaxSize = PS2_RAM_SIZE - kTopReserveBase;
    // Default EntryInfoNode overflow pool footprint in top reserve: 8000 * 0x14 entries + 8000 flag bytes (vcs_distance.cpp).
    constexpr uint32_t kNodeOverflowBytes = 8000u * 0x14u + 8000u;

    struct ExtendedLayout
    {
        uint32_t streamingEnd = 0u;
        bool hdWorldMapped = false;
        bool packetHeapMapped = false;
        bool packetBufExpanded = true;
        bool hdCoronasMapped = false;
        uint32_t topReserveBytes = kNodeOverflowBytes;
    };

    inline ExtendedLayout defaultLayout()
    {
        ExtendedLayout l{};
        l.streamingEnd = vcs::memory::extendedUsedEnd();
        const int hdRadius = vcs::world_hd::radius();
        l.hdWorldMapped = hdRadius > 0;
        l.packetHeapMapped = (l.streamingEnd > vcs::memory::kExtendedBase) || (vcs::memory::streamingMegabytes() > 0);
        l.packetBufExpanded = vcs::memory::expandedPacketBuffer();
        l.hdCoronasMapped = (hdRadius > 0) && vcs_env::defaultOn("VCS_HD_CORONAS");
        l.topReserveBytes = kNodeOverflowBytes;
        return l;
    }

    // Overflow-safe check that `[a, a + n)` fits inside `[0, size)` without wrapping.
    inline bool inSpan(uint32_t a, uint32_t n, uint32_t size = PS2_RAM_SIZE)
    {
        return n != 0u && n <= size && a <= size - n;
    }

    // Overflow-safe check that `[a, a + n)` lies completely inside `[base, base + size)`.
    inline bool inRegion(uint32_t a, uint32_t n, uint32_t base, uint32_t size)
    {
        return n != 0u && a >= base && n <= size && (a - base) <= (size - n);
    }

    // Return the single mapped `[regBase, regEnd)` containing physical byte address `a`, or false if unmapped.
    inline bool regionBounds(uint32_t a, const ExtendedLayout &layout, uint32_t &regBase, uint32_t &regEnd)
    {
        if (a >= PS2_RAM_SIZE)
            return false;
        if (a < PS2_GUEST_RAM_SIZE)
        {
            if (a < kGuestRamLow)
                return false;
            regBase = kGuestRamLow;
            regEnd = PS2_GUEST_RAM_SIZE;
            return true;
        }
        if (layout.streamingEnd > vcs::memory::kExtendedBase)
        {
            const uint32_t ceiling = layout.hdWorldMapped ? vcs::memory::kHdWorldBase : kTopReserveBase;
            const uint32_t end = std::min(layout.streamingEnd, ceiling);
            if (a >= vcs::memory::kExtendedBase && a < end)
            {
                regBase = vcs::memory::kExtendedBase;
                regEnd = end;
                return true;
            }
        }
        if (layout.hdWorldMapped && inRegion(a, 1u, vcs::memory::kHdWorldBase, vcs::memory::kHdWorldSize))
        {
            regBase = vcs::memory::kHdWorldBase;
            regEnd = vcs::memory::kHdWorldBase + vcs::memory::kHdWorldSize;
            return true;
        }
        if (layout.packetHeapMapped && inRegion(a, 1u, vcs::memory::kPacketHeapBase, vcs::memory::kPacketHeapSize))
        {
            regBase = vcs::memory::kPacketHeapBase;
            regEnd = vcs::memory::kPacketHeapBase + vcs::memory::kPacketHeapSize;
            return true;
        }
        if (layout.packetBufExpanded && inRegion(a, 1u, vcs::memory::kPacketBufferBase, 2u * vcs::memory::kPacketHalfBytes))
        {
            regBase = vcs::memory::kPacketBufferBase;
            regEnd = vcs::memory::kPacketBufferBase + 2u * vcs::memory::kPacketHalfBytes;
            return true;
        }
        if (layout.hdCoronasMapped && inRegion(a, 1u, kHdCoronasBase, kHdCoronasSize))
        {
            regBase = kHdCoronasBase;
            regEnd = kHdCoronasBase + kHdCoronasSize;
            return true;
        }
        const uint32_t topBytes = std::min(layout.topReserveBytes, kTopReserveMaxSize);
        if (topBytes > 0u && inRegion(a, 1u, kTopReserveBase, topBytes))
        {
            regBase = kTopReserveBase;
            regEnd = kTopReserveBase + topBytes;
            return true;
        }
        return false;
    }

    // True when physical address `[a, a + n)` fits inside a single mapped guest or >32 MB port region.
    inline bool inRam(uint32_t a, uint32_t n, const ExtendedLayout &layout)
    {
        uint32_t regBase = 0u, regEnd = 0u;
        return n != 0u && a < PS2_RAM_SIZE && regionBounds(a, layout, regBase, regEnd) &&
               inRegion(a, n, regBase, regEnd - regBase);
    }

    inline bool inRam(uint32_t a, uint32_t n) { return inRam(a, n, defaultLayout()); }

    // Fold physical addresses (< PS2_RAM_SIZE) directly, and PS2 RDRAM mirrors (0x20/0x30/0x80/0xA0) only into base
    // 32 MB guest RAM (< PS2_GUEST_RAM_SIZE) without aliasing I/O, VU, GS, or stray high-bit addresses into RAM.
    inline bool unmaskRam(uint32_t a, uint32_t &phys)
    {
        if (a < PS2_RAM_SIZE)
        {
            phys = a;
            return true;
        }
        const uint32_t tag = a & ~PS2_RAM_MASK;
        if (tag == 0x20000000u || tag == 0x30000000u || tag == 0x80000000u || tag == 0xA0000000u)
        {
            phys = a & PS2_RAM_MASK;
            return phys < PS2_GUEST_RAM_SIZE;
        }
        return false;
    }

    inline bool inRamMasked(uint32_t a, uint32_t n, const ExtendedLayout &layout)
    {
        uint32_t phys = 0u;
        return unmaskRam(a, phys) && inRam(phys, n, layout);
    }

    inline bool inRamMasked(uint32_t a, uint32_t n) { return inRamMasked(a, n, defaultLayout()); }

    template <class T>
    inline bool readIn(const uint8_t *ram, uint32_t a, T &v, const ExtendedLayout &layout)
    {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) > 0u && (sizeof(T) & (sizeof(T) - 1u)) == 0u,
                      "readIn<T> requires trivially copyable power-of-two size T");
        if (!ram || (a & (static_cast<uint32_t>(sizeof(T)) - 1u)) != 0u ||
            !inRam(a, static_cast<uint32_t>(sizeof(T)), layout))
            return false;
        std::memcpy(&v, ram + a, sizeof(T));
        return true;
    }

    template <class T>
    inline bool readIn(const uint8_t *ram, uint32_t a, T &v)
    {
        return readIn(ram, a, v, defaultLayout());
    }

    template <class T>
    inline bool writeIn(uint8_t *ram, uint32_t a, T v, const ExtendedLayout &layout)
    {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) > 0u && (sizeof(T) & (sizeof(T) - 1u)) == 0u,
                      "writeIn<T> requires trivially copyable power-of-two size T");
        if (!ram || (a & (static_cast<uint32_t>(sizeof(T)) - 1u)) != 0u ||
            !inRam(a, static_cast<uint32_t>(sizeof(T)), layout))
            return false;
        std::memcpy(ram + a, &v, sizeof(T));
        return true;
    }

    template <class T>
    inline bool writeIn(uint8_t *ram, uint32_t a, T v)
    {
        return writeIn(ram, a, v, defaultLayout());
    }

    template <class T>
    inline T readOrZero(const uint8_t *ram, uint32_t a)
    {
        T v{};
        readIn(ram, a, v);
        return v;
    }

    template <class T>
    inline T readOrZeroMasked(const uint8_t *ram, uint32_t a)
    {
        T v{};
        uint32_t phys = 0u;
        if (unmaskRam(a, phys))
            readIn(ram, phys, v);
        return v;
    }

    template <class T>
    inline void writeMasked(uint8_t *ram, uint32_t a, T v)
    {
        uint32_t phys = 0u;
        if (unmaskRam(a, phys))
            (void)writeIn(ram, phys, v);
    }

    inline float asFloat(uint32_t bits)
    {
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    }

    inline uint8_t *liveRam() noexcept { return vcs::memory::guestRam(); }

    inline int rd8(const uint8_t *ram, uint32_t a) { return readOrZero<uint8_t>(ram, a); }
    inline int rd8(uint32_t a) { return rd8(liveRam(), a); }
    inline int rd8Masked(const uint8_t *ram, uint32_t a) { return readOrZeroMasked<uint8_t>(ram, a); }

    inline uint32_t rd16(const uint8_t *ram, uint32_t a) { return readOrZero<uint16_t>(ram, a); }
    inline uint32_t rd16(uint32_t a) { return rd16(liveRam(), a); }
    inline uint32_t rd16Masked(const uint8_t *ram, uint32_t a) { return readOrZeroMasked<uint16_t>(ram, a); }

    inline int rd16s(const uint8_t *ram, uint32_t a) { return readOrZero<int16_t>(ram, a); }
    inline int rd16s(uint32_t a) { return rd16s(liveRam(), a); }
    inline int rd16sMasked(const uint8_t *ram, uint32_t a) { return readOrZeroMasked<int16_t>(ram, a); }

    inline uint32_t rd32(const uint8_t *ram, uint32_t a) { return readOrZero<uint32_t>(ram, a); }
    inline uint32_t rd32(uint32_t a) { return rd32(liveRam(), a); }
    inline uint32_t rd32Masked(const uint8_t *ram, uint32_t a) { return readOrZeroMasked<uint32_t>(ram, a); }

    inline float rdf(const uint8_t *ram, uint32_t a) { return asFloat(rd32(ram, a)); }
    inline float rdf(uint32_t a) { return rdf(liveRam(), a); }
    inline float rdfMasked(const uint8_t *ram, uint32_t a) { return asFloat(rd32Masked(ram, a)); }

    inline void wr16(uint8_t *ram, uint32_t a, uint16_t v) { (void)writeIn<uint16_t>(ram, a, v); }
    inline void wr16(uint32_t a, uint16_t v) { wr16(liveRam(), a, v); }
    inline void wr16Masked(uint8_t *ram, uint32_t a, uint16_t v) { writeMasked<uint16_t>(ram, a, v); }

    inline void wr32(uint8_t *ram, uint32_t a, uint32_t v) { (void)writeIn<uint32_t>(ram, a, v); }
    inline void wr32(uint32_t a, uint32_t v) { wr32(liveRam(), a, v); }
    inline void wr32Masked(uint8_t *ram, uint32_t a, uint32_t v) { writeMasked<uint32_t>(ram, a, v); }

    inline void wrf(uint8_t *ram, uint32_t a, float f) { (void)writeIn<float>(ram, a, f); }
    inline void wrf(uint32_t a, float f) { wrf(liveRam(), a, f); }
    inline void wrfMasked(uint8_t *ram, uint32_t a, float f) { writeMasked<float>(ram, a, f); }

    // Read a NUL-terminated string strictly within the single mapped region containing `a`.
    inline std::string readCString(const uint8_t *ram, uint32_t a, uint32_t max = 256u,
                                   const ExtendedLayout &layout = defaultLayout())
    {
        std::string s;
        uint32_t phys = 0u, regBase = 0u, regEnd = 0u;
        if (!ram || !unmaskRam(a, phys) || !regionBounds(phys, layout, regBase, regEnd))
            return s;
        while (s.size() < max && phys < regEnd && ram[phys] != '\0')
        {
            s.push_back(static_cast<char>(ram[phys]));
            ++phys;
        }
        return s;
    }
}
