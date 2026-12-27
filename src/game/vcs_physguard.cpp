// [gta-recomp][sa] Physics & world pointer-list stability guard for GTA: Vice City Stories (SLUS-21590).
//
// All hooks are strictly Rule 2 before-only (no post-call state restoration across yieldable guest bodies):
//   - 0x001933C0 (CWorld::Process): sanitize active Vehicle/Ped/Object pools and sweep moving/big-building/sector lists.
//   - 0x00347348 (CPhysical::Add), 0x00347740 (CPhysical::Move): sanitize entity before sector insertion/re-insertion.
//   - 0x0034A220 (CPhysical::CheckCollision), 0x0034A2B8 (CheckCollision_SimpleCar): sanitize entity + EntryInfoNode list.
#include "game/vcs_physguard.h"

#include "game/vcs_hook.h"
#include "game/vcs_memory.h"
#include "game/vcs_world_hd.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace vcs::physguard
{
    namespace
    {
        // Verified VCS SLUS-21590 addresses (docs/game-internals.md).
        constexpr uint32_t kFnWorldProcess = 0x001933C0u;
        constexpr uint32_t kFnPhysicalAdd = 0x00347348u;
        constexpr uint32_t kFnPhysicalMove = 0x00347740u;
        constexpr uint32_t kFnCheckCollision = 0x0034A220u;
        constexpr uint32_t kFnCheckCollisionSimpleCar = 0x0034A2B8u;

        // CPools global pointers: struct { uint32_t entries, flags, size, last; }.
        constexpr uint32_t kPedPoolPtr = 0x00487A94u;     // stride 0xD20
        constexpr uint32_t kVehiclePoolPtr = 0x00487A98u; // stride 0x8C0
        constexpr uint32_t kObjectPoolPtr = 0x00487AA4u;  // stride 0x220
        constexpr uint32_t kPedStride = 0xD20u;
        constexpr uint32_t kVehicleStride = 0x8C0u;
        constexpr uint32_t kObjectStride = 0x220u;

        // World pointer lists.
        constexpr uint32_t kSectorsPtrAddr = 0x00486464u;       // -> CSector[2500], stride 0x38
        constexpr uint32_t kBigBuildingsPtrAddr = 0x0048646Cu;  // -> uint32_t[4] CPtrList heads (FUN_00243350: slti 0x4)
        constexpr uint32_t kMovingEntityListAddr = 0x004E4AA0u; // direct CPtrList head
        constexpr uint32_t kSectorCount = 2500u;                // 50 x 50
        constexpr uint32_t kSectorStride = 0x38u;
        constexpr uint32_t kBigBuildingListCount = 4u;          // verified in FUN_00243350 (0x24347C: slti $a0, 4)
        constexpr uint32_t kSectorsPerFrame = 250u; // full 2500-sector sweep every 10 frames

        // Verified CSector CPtrNodeDoubleLink list offsets (+0x00 and +0x04 m_buildingsOverlap from FUN_001943B8 /
        // FUN_001944B8; +0x08..+0x34 from ScanSectorList 0x35FAE8 and CPhysical::Add 0x347348).
        constexpr uint32_t kSectorListOffsets[] = {
            0x00u, 0x04u, 0x08u, 0x0Cu, 0x10u, 0x14u, 0x18u, 0x1Cu, 0x20u, 0x24u, 0x28u, 0x2Cu, 0x30u, 0x34u,
        };

        constexpr uint32_t kMaxGlobalListNodes = 4096u;
        constexpr uint32_t kMaxEntryInfoNodes = 256u;

        // Fixed-size direct-mapped cache for last-good entity positions (game thread only, zero allocations).
        struct LastGoodSlot
        {
            uint32_t entity = 0u;
            float pos[3] = {0.0f, 0.0f, 0.0f};
            bool valid = false;
        };
        constexpr uint32_t kCacheSize = 1024u;
        constexpr uint32_t kCacheMask = kCacheSize - 1u;
        LastGoodSlot g_lastGood[kCacheSize];

        std::atomic<bool> g_enabled{true};
        std::atomic<bool> g_loopGuard{true};
        std::atomic<bool> g_forceFullScan{false};
        std::atomic<uint64_t> g_posFixes{0};
        std::atomic<uint64_t> g_velFixes{0};
        std::atomic<uint64_t> g_matFixes{0};
        std::atomic<uint64_t> g_extMatFixes{0};
        std::atomic<uint64_t> g_cyclesBroken{0};
        std::atomic<uint64_t> g_badLinksBroken{0};
        std::atomic<uint64_t> g_listsTruncated{0};
        std::atomic<uint64_t> g_badEntities{0};
        std::atomic<uint64_t> g_fullScans{0};

        // Cached static layout flags (avoid std::getenv on hot game frames; refresh dynamic arenas atomically).
        bool g_hdCoronasEnv = true;
        bool g_packetBufExpanded = true;
        bool g_streamCfgOn = false;
        uint32_t g_sectorCursor = 0u;
        uint32_t g_logCount = 0u;
        constexpr uint32_t kMaxLogs = 64u;

        PS2Runtime::RecompiledFunction g_origWorldProcess = nullptr;
        PS2Runtime::RecompiledFunction g_origPhysicalAdd = nullptr;
        PS2Runtime::RecompiledFunction g_origPhysicalMove = nullptr;
        PS2Runtime::RecompiledFunction g_origCheckCollision = nullptr;
        PS2Runtime::RecompiledFunction g_origCheckCollisionSimpleCar = nullptr;

        inline vcs_guest::ExtendedLayout currentLayout() noexcept
        {
            vcs_guest::ExtendedLayout l{};
            l.streamingEnd = vcs::memory::extendedUsedEnd();
            const bool hd = vcs::world_hd::radius() > 0;
            l.hdWorldMapped = hd;
            l.packetHeapMapped = (l.streamingEnd > vcs::memory::kExtendedBase) || g_streamCfgOn;
            l.packetBufExpanded = g_packetBufExpanded;
            l.hdCoronasMapped = hd && g_hdCoronasEnv;
            l.topReserveBytes = vcs_guest::kNodeOverflowBytes;
            return l;
        }

        inline uint32_t readU32Raw(const uint8_t *ram, uint32_t phys) noexcept
        {
            uint32_t v = 0u;
            std::memcpy(&v, ram + phys, 4);
            return v;
        }

        inline void writeU32Raw(uint8_t *ram, uint32_t phys, uint32_t v) noexcept
        {
            std::memcpy(ram + phys, &v, 4);
        }

        inline float readF32Raw(const uint8_t *ram, uint32_t phys) noexcept
        {
            float v = 0.0f;
            std::memcpy(&v, ram + phys, 4);
            return v;
        }

        inline void writeF32Raw(uint8_t *ram, uint32_t phys, float v) noexcept
        {
            std::memcpy(ram + phys, &v, 4);
        }

        inline bool posValid(float x, float y, float z) noexcept
        {
            return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && std::fabs(x) <= kMaxPosXY &&
                   std::fabs(y) <= kMaxPosXY && z >= kMinPosZ && z <= kMaxPosZ;
        }

        inline bool basisValid(const uint8_t *ram, uint32_t matPhys) noexcept
        {
            constexpr uint32_t kRows[3] = {kMatrixRightOff, kMatrixForwardOff, kMatrixUpOff};
            for (uint32_t row : kRows)
            {
                for (uint32_t c = 0u; c < 3u; ++c)
                {
                    const float v = readF32Raw(ram, matPhys + row + c * 4u);
                    if (!std::isfinite(v) || std::fabs(v) > kMaxBasisComponent)
                        return false;
                }
            }
            return true;
        }

        inline void writeIdentityBasis(uint8_t *ram, uint32_t matPhys) noexcept
        {
            writeF32Raw(ram, matPhys + kMatrixRightOff + 0u, 1.0f);
            writeF32Raw(ram, matPhys + kMatrixRightOff + 4u, 0.0f);
            writeF32Raw(ram, matPhys + kMatrixRightOff + 8u, 0.0f);
            writeF32Raw(ram, matPhys + kMatrixForwardOff + 0u, 0.0f);
            writeF32Raw(ram, matPhys + kMatrixForwardOff + 4u, 1.0f);
            writeF32Raw(ram, matPhys + kMatrixForwardOff + 8u, 0.0f);
            writeF32Raw(ram, matPhys + kMatrixUpOff + 0u, 0.0f);
            writeF32Raw(ram, matPhys + kMatrixUpOff + 4u, 0.0f);
            writeF32Raw(ram, matPhys + kMatrixUpOff + 8u, 1.0f);
        }

        inline bool sanitizeVec3(uint8_t *ram, uint32_t vecPhys, float maxAbs) noexcept
        {
            const float x = readF32Raw(ram, vecPhys + 0u);
            const float y = readF32Raw(ram, vecPhys + 4u);
            const float z = readF32Raw(ram, vecPhys + 8u);
            if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && std::fabs(x) <= maxAbs &&
                std::fabs(y) <= maxAbs && std::fabs(z) <= maxAbs)
                return false;
            writeF32Raw(ram, vecPhys + 0u, 0.0f);
            writeF32Raw(ram, vecPhys + 4u, 0.0f);
            writeF32Raw(ram, vecPhys + 8u, 0.0f);
            return true;
        }

        inline void zeroAllVelocities(uint8_t *ram, uint32_t entPhys) noexcept
        {
            constexpr uint32_t kVels[4] = {kMoveSpeedOff, kTurnSpeedOff, kFrictionMoveSpeedOff, kFrictionTurnSpeedOff};
            for (uint32_t off : kVels)
            {
                writeF32Raw(ram, entPhys + off + 0u, 0.0f);
                writeF32Raw(ram, entPhys + off + 4u, 0.0f);
                writeF32Raw(ram, entPhys + off + 8u, 0.0f);
            }
        }

        inline void copyMatrixBasisAndPos(uint8_t *ram, uint32_t dstPhys, uint32_t srcPhys) noexcept
        {
            if (dstPhys == srcPhys)
                return;
            constexpr uint32_t kRows[4] = {kMatrixRightOff, kMatrixForwardOff, kMatrixUpOff, kMatrixPosOff};
            for (uint32_t row : kRows)
                std::memmove(ram + dstPhys + row, ram + srcPhys + row, 12u);
        }

        inline LastGoodSlot &cacheSlotFor(uint32_t entityAddr) noexcept
        {
            const uint32_t idx = ((entityAddr >> 4u) * 2654435761u) & kCacheMask;
            LastGoodSlot &slot = g_lastGood[idx];
            if (slot.entity != entityAddr)
            {
                slot.entity = entityAddr;
                slot.valid = false;
            }
            return slot;
        }

        void recordSanitize(const SanitizeResult &r, uint32_t entityAddr, const char *where) noexcept
        {
            if (r.invalidEntity)
            {
                g_badEntities.fetch_add(1, std::memory_order_relaxed);
                if (g_logCount < kMaxLogs)
                {
                    ++g_logCount;
                    std::fprintf(stderr, "[physguard] invalid entity 0x%08x at %s\n", entityAddr, where);
                }
                return;
            }
            if (!r.modified)
                return;
            if (r.posFixed)
                g_posFixes.fetch_add(1, std::memory_order_relaxed);
            if (r.velFixed)
                g_velFixes.fetch_add(1, std::memory_order_relaxed);
            if (r.matFixed)
                g_matFixes.fetch_add(1, std::memory_order_relaxed);
            if (r.extMatFixed)
                g_extMatFixes.fetch_add(1, std::memory_order_relaxed);
            if (g_logCount < kMaxLogs)
            {
                ++g_logCount;
                std::fprintf(stderr, "[physguard] repaired entity 0x%08x at %s (pos=%d vel=%d mat=%d ext=%d)\n",
                             entityAddr, where, int(r.posFixed), int(r.velFixed), int(r.matFixed), int(r.extMatFixed));
            }
        }

        void recordListRepair(const ListRepairResult &r, uint32_t listAddr, const char *what) noexcept
        {
            if (r.brokeCycle)
                g_cyclesBroken.fetch_add(1, std::memory_order_relaxed);
            if (r.brokeBadLink)
                g_badLinksBroken.fetch_add(1, std::memory_order_relaxed);
            if (r.truncated)
                g_listsTruncated.fetch_add(1, std::memory_order_relaxed);
            if ((r.brokeCycle || r.brokeBadLink || r.truncated) && g_logCount < kMaxLogs)
            {
                ++g_logCount;
                std::fprintf(stderr, "[physguard] list 0x%08x (%s) cycle=%d bad=%d trunc=%d visited=%u\n", listAddr,
                             what, int(r.brokeCycle), int(r.brokeBadLink), int(r.truncated), r.visited);
            }
        }

        bool sanitizeOneEntity(uint8_t *rdram, uint32_t entityAddr, const vcs_guest::ExtendedLayout &layout,
                               const char *where) noexcept
        {
            LastGoodSlot &slot = cacheSlotFor(entityAddr);
            const SanitizeResult r = sanitizePhysical(rdram, entityAddr, slot.pos, slot.valid, layout);
            recordSanitize(r, entityAddr, where);
            return !r.invalidEntity;
        }

        void sanitizePool(uint8_t *rdram, uint32_t poolPtrGlobal, uint32_t stride,
                          const vcs_guest::ExtendedLayout &layout, const char *poolName) noexcept
        {
            uint32_t poolAddr = 0u;
            if (!vcs_guest::readIn(rdram, poolPtrGlobal, poolAddr, layout) || poolAddr == 0u)
                return;
            uint32_t poolPhys = 0u;
            if ((poolAddr & 3u) != 0u || !vcs_guest::unmaskRam(poolAddr, poolPhys) ||
                !vcs_guest::inRam(poolPhys, 16u, layout))
                return;
            const uint32_t entries = readU32Raw(rdram, poolPhys + 0u);
            const uint32_t flags = readU32Raw(rdram, poolPhys + 4u);
            const uint32_t size = readU32Raw(rdram, poolPhys + 8u);
            if (entries == 0u || flags == 0u || size == 0u || size > 4096u)
                return;
            uint32_t entriesPhys = 0u, flagsPhys = 0u;
            if ((entries & 3u) != 0u || !vcs_guest::unmaskRam(entries, entriesPhys) ||
                !vcs_guest::unmaskRam(flags, flagsPhys) || !vcs_guest::inRam(flagsPhys, size, layout) ||
                !vcs_guest::inRam(entriesPhys, size * stride, layout))
                return;
            for (uint32_t i = 0u; i < size; ++i)
            {
                if ((rdram[flagsPhys + i] & 0x80u) != 0u)
                    continue; // free slot
                sanitizeOneEntity(rdram, entries + i * stride, layout, poolName);
            }
        }

        void sweepSectorRange(uint8_t *rdram, uint32_t sectorsBase, uint32_t sectorsPhys, uint32_t startIdx,
                              uint32_t count, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t idx = (startIdx + i) % kSectorCount;
                const uint32_t secOff = idx * kSectorStride;
                const uint32_t secAddr = sectorsBase + secOff;
                const uint32_t secPhys = sectorsPhys + secOff;
                for (uint32_t off : kSectorListOffsets)
                {
                    if (readU32Raw(rdram, secPhys + off) == 0u)
                        continue;
                    const ListRepairResult r = breakPtrListCycle(rdram, secAddr + off, kPtrNodeNextOff, kPtrNodeSize,
                                                                 kMaxGlobalListNodes, layout);
                    if (r.brokeCycle || r.brokeBadLink || r.truncated)
                        recordListRepair(r, secAddr + off, "sector");
                }
            }
        }

        void sweepWorldLists(uint8_t *rdram, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            // Moving entities list (direct head at 0x004E4AA0).
            recordListRepair(breakPtrListCycle(rdram, kMovingEntityListAddr, kPtrNodeNextOff, kPtrNodeSize,
                                               kMaxGlobalListNodes, layout),
                             kMovingEntityListAddr, "moving");

            // Big buildings list array (*0x0048646C -> uint32_t[4]).
            uint32_t bigBase = 0u;
            uint32_t bigPhys = 0u;
            if (vcs_guest::readIn(rdram, kBigBuildingsPtrAddr, bigBase, layout) && bigBase != 0u &&
                (bigBase & 3u) == 0u && vcs_guest::unmaskRam(bigBase, bigPhys) &&
                vcs_guest::inRam(bigPhys, kBigBuildingListCount * 4u, layout))
            {
                for (uint32_t i = 0u; i < kBigBuildingListCount; ++i)
                {
                    if (readU32Raw(rdram, bigPhys + i * 4u) == 0u)
                        continue;
                    const uint32_t headAddr = bigBase + i * 4u;
                    recordListRepair(breakPtrListCycle(rdram, headAddr, kPtrNodeNextOff, kPtrNodeSize,
                                                       kMaxGlobalListNodes, layout),
                                     headAddr, "bigbuilding");
                }
            }

            // Sector grid (*0x00486464 -> CSector[2500]).
            uint32_t sectorsBase = 0u;
            uint32_t sectorsPhys = 0u;
            if (vcs_guest::readIn(rdram, kSectorsPtrAddr, sectorsBase, layout) && sectorsBase != 0u &&
                (sectorsBase & 3u) == 0u && vcs_guest::unmaskRam(sectorsBase, sectorsPhys) &&
                vcs_guest::inRam(sectorsPhys, kSectorCount * kSectorStride, layout))
            {
                if (g_forceFullScan.exchange(false, std::memory_order_acq_rel))
                {
                    sweepSectorRange(rdram, sectorsBase, sectorsPhys, 0u, kSectorCount, layout);
                    g_fullScans.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    sweepSectorRange(rdram, sectorsBase, sectorsPhys, g_sectorCursor, kSectorsPerFrame, layout);
                    g_sectorCursor = (g_sectorCursor + kSectorsPerFrame) % kSectorCount;
                }
            }
        }

        PS2_GUEST_CC void hookWorldProcess(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const vcs_guest::ExtendedLayout layout = currentLayout();
                sanitizePool(rdram, kVehiclePoolPtr, kVehicleStride, layout, "pool-veh");
                sanitizePool(rdram, kPedPoolPtr, kPedStride, layout, "pool-ped");
                sanitizePool(rdram, kObjectPoolPtr, kObjectStride, layout, "pool-obj");
                if (g_loopGuard.load(std::memory_order_relaxed))
                    sweepWorldLists(rdram, layout);
            }
            g_origWorldProcess(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hookPhysicalAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                if (!sanitizeOneEntity(rdram, ent, layout, "CPhysical::Add"))
                {
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
            }
            g_origPhysicalAdd(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hookPhysicalMove(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                if (!sanitizeOneEntity(rdram, ent, layout, "CPhysical::Move"))
                {
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
            }
            g_origPhysicalMove(rdram, ctx, runtime);
        }

        template <PS2Runtime::RecompiledFunction *OrigFn>
        PS2_GUEST_CC void hookCheckCollision(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                uint32_t entPhys = 0u;
                if (ent == 0u || (ent & 3u) != 0u || !vcs_guest::unmaskRam(ent, entPhys) ||
                    !vcs_guest::inRam(entPhys, kPhysicalMinSize, layout))
                {
                    SanitizeResult bad{};
                    bad.invalidEntity = true;
                    recordSanitize(bad, ent, "CheckCollision");
                    SET_GPR_U64(ctx, 2, 0u); // bool return false
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                sanitizeOneEntity(rdram, ent, layout, "CheckCollision");
                if (g_loopGuard.load(std::memory_order_relaxed))
                {
                    recordListRepair(breakPtrListCycle(rdram, ent + kEntryInfoListOff, kEntryNodeNextOff,
                                                       kEntryNodeSize, kMaxEntryInfoNodes, layout),
                                     ent + kEntryInfoListOff, "EntryInfoList");
                }
            }
            (*OrigFn)(rdram, ctx, runtime);
        }
    } // namespace

    SanitizeResult sanitizePhysical(uint8_t *ram, uint32_t entityAddr, float lastGoodPos[3], bool &hasLastGood,
                                    const vcs_guest::ExtendedLayout &layout) noexcept
    {
        SanitizeResult res{};
        uint32_t entPhys = 0u;
        if (!ram || entityAddr == 0u || (entityAddr & 3u) != 0u || !vcs_guest::unmaskRam(entityAddr, entPhys) ||
            !vcs_guest::inRam(entPhys, kPhysicalMinSize, layout))
        {
            res.invalidEntity = true;
            return res;
        }

        // 1. Embedded position (+0x30..+0x38).
        const float px = readF32Raw(ram, entPhys + kMatrixPosOff + 0u);
        const float py = readF32Raw(ram, entPhys + kMatrixPosOff + 4u);
        const float pz = readF32Raw(ram, entPhys + kMatrixPosOff + 8u);
        if (posValid(px, py, pz))
        {
            if (lastGoodPos)
            {
                lastGoodPos[0] = px;
                lastGoodPos[1] = py;
                lastGoodPos[2] = pz;
                hasLastGood = true;
            }
        }
        else
        {
            const float rx = (lastGoodPos && hasLastGood) ? lastGoodPos[0] : 0.0f;
            const float ry = (lastGoodPos && hasLastGood) ? lastGoodPos[1] : 0.0f;
            const float rz = (lastGoodPos && hasLastGood) ? lastGoodPos[2] : 15.0f;
            writeF32Raw(ram, entPhys + kMatrixPosOff + 0u, rx);
            writeF32Raw(ram, entPhys + kMatrixPosOff + 4u, ry);
            writeF32Raw(ram, entPhys + kMatrixPosOff + 8u, rz);
            zeroAllVelocities(ram, entPhys);
            res.posFixed = true;
            res.velFixed = true;
            res.modified = true;
        }

        // 2. Embedded basis vectors (+0x00, +0x10, +0x20).
        if (!basisValid(ram, entPhys))
        {
            writeIdentityBasis(ram, entPhys);
            res.matFixed = true;
            res.modified = true;
        }

        // 3. Velocity vectors (CPhysical move/turn + friction velocities).
        if (!res.posFixed)
        {
            uint64_t flags = 0ULL;
            std::memcpy(&flags, ram + entPhys + kEntityFlagsOff, 8);
            const uint32_t entType = static_cast<uint32_t>((flags >> 1u) & 7u);
            const float moveCap = (entType == 4u) ? kMaxObjectMoveSpeed : kMaxMoveSpeed;
            bool velBad = false;
            velBad |= sanitizeVec3(ram, entPhys + kMoveSpeedOff, moveCap);
            velBad |= sanitizeVec3(ram, entPhys + kTurnSpeedOff, kMaxTurnSpeed);
            velBad |= sanitizeVec3(ram, entPhys + kFrictionMoveSpeedOff, moveCap);
            velBad |= sanitizeVec3(ram, entPhys + kFrictionTurnSpeedOff, kMaxTurnSpeed);
            if (velBad)
            {
                res.velFixed = true;
                res.modified = true;
            }
        }

        // 4. Optional external RslMatrix* at +0x40: keep synced when embedded matrix changed or external matrix is bad.
        const uint32_t extPtr = readU32Raw(ram, entPhys + kExtMatrixPtrOff);
        uint32_t extPhys = 0u;
        if (extPtr != 0u && (extPtr & 3u) == 0u && vcs_guest::unmaskRam(extPtr, extPhys) &&
            vcs_guest::inRam(extPhys, 0x40u, layout))
        {
            const float ex = readF32Raw(ram, extPhys + kMatrixPosOff + 0u);
            const float ey = readF32Raw(ram, extPhys + kMatrixPosOff + 4u);
            const float ez = readF32Raw(ram, extPhys + kMatrixPosOff + 8u);
            if (res.posFixed || res.matFixed || !posValid(ex, ey, ez) || !basisValid(ram, extPhys))
            {
                copyMatrixBasisAndPos(ram, extPhys, entPhys);
                res.extMatFixed = true;
                res.modified = true;
            }
        }

        return res;
    }

    ListRepairResult breakPtrListCycle(uint8_t *ram, uint32_t headFieldAddr, uint32_t nextOff, uint32_t nodeSize,
                                       uint32_t maxNodes, const vcs_guest::ExtendedLayout &layout) noexcept
    {
        ListRepairResult res{};
        uint32_t headFieldPhys = 0u;
        if (!ram || headFieldAddr == 0u || (headFieldAddr & 3u) != 0u || nodeSize < 4u || nextOff > nodeSize - 4u ||
            maxNodes == 0u || !vcs_guest::unmaskRam(headFieldAddr, headFieldPhys) ||
            !vcs_guest::inRam(headFieldPhys, 4u, layout))
            return res;

        const uint32_t head = readU32Raw(ram, headFieldPhys);
        if (head == 0u)
            return res;

        auto validNode = [&](uint32_t addr, uint32_t &phys) noexcept -> bool {
            return addr != 0u && (addr & 3u) == 0u && vcs_guest::unmaskRam(addr, phys) &&
                   vcs_guest::inRam(phys, nodeSize, layout);
        };

        uint32_t headPhys = 0u;
        if (!validNode(head, headPhys))
        {
            writeU32Raw(ram, headFieldPhys, 0u);
            res.brokeBadLink = true;
            return res;
        }

        // Fast O(N) time, O(1) space Brent cycle detection (1x pointer chase per node instead of Floyd's 3x).
        uint32_t power = 1u;
        uint32_t lam = 1u;
        uint32_t tortoise = head;
        uint32_t prevPhys = headPhys;
        uint32_t cur = readU32Raw(ram, headPhys + nextOff);
        res.visited = 1u;

        for (uint32_t steps = 0u; steps < maxNodes; ++steps)
        {
            if (cur == 0u)
                return res;

            uint32_t curPhys = 0u;
            if (!validNode(cur, curPhys))
            {
                writeU32Raw(ram, prevPhys + nextOff, 0u);
                res.brokeBadLink = true;
                return res;
            }

            ++res.visited;
            if (cur == tortoise)
            {
                // Cycle of exact length `lam`: advance `ahead` by `lam` from `head`, then walk `entry` and `ahead`
                // in lockstep so `aheadPrevPhys` lands directly on the back-edge tail.
                uint32_t ahead = head;
                uint32_t aheadPhys = headPhys;
                uint32_t aheadPrevPhys = headPhys;
                bool ok = true;
                for (uint32_t i = 0u; i < lam; ++i)
                {
                    aheadPrevPhys = aheadPhys;
                    ahead = readU32Raw(ram, aheadPhys + nextOff);
                    if (!validNode(ahead, aheadPhys))
                    {
                        ok = false;
                        break;
                    }
                }
                if (ok)
                {
                    uint32_t entry = head;
                    uint32_t entryPhys = headPhys;
                    for (uint32_t i = 0u; i < maxNodes && entry != ahead; ++i)
                    {
                        aheadPrevPhys = aheadPhys;
                        ahead = readU32Raw(ram, aheadPhys + nextOff);
                        entry = readU32Raw(ram, entryPhys + nextOff);
                        if (!validNode(ahead, aheadPhys) || !validNode(entry, entryPhys))
                        {
                            ok = false;
                            break;
                        }
                    }
                    if (ok && entry == ahead)
                    {
                        writeU32Raw(ram, aheadPrevPhys + nextOff, 0u);
                        res.brokeCycle = true;
                        return res;
                    }
                }
                writeU32Raw(ram, prevPhys + nextOff, 0u);
                res.brokeCycle = true;
                return res;
            }

            if (lam == power)
            {
                tortoise = cur;
                power <<= 1u;
                lam = 0u;
            }
            prevPhys = curPhys;
            cur = readU32Raw(ram, curPhys + nextOff);
            ++lam;
        }

        // If `cur` already points to null (exact length maxNodes + 1), the list is acyclic and complete.
        if (cur == 0u)
            return res;

        // Exceeded maxNodes without terminating: truncate cleanly at the last valid node.
        writeU32Raw(ram, prevPhys + nextOff, 0u);
        res.truncated = true;
        return res;
    }

    bool enabled() noexcept { return g_enabled.load(std::memory_order_relaxed); }
    bool loopGuardEnabled() noexcept { return g_enabled.load(std::memory_order_relaxed) && g_loopGuard.load(std::memory_order_relaxed); }

    void install(PS2Runtime &runtime)
    {
        g_enabled.store(!vcs_env::off("VCS_PHYSGUARD"), std::memory_order_relaxed);
        g_loopGuard.store(!vcs_env::off("VCS_PHYS_LOOP_GUARD"), std::memory_order_relaxed);
        g_hdCoronasEnv = vcs_env::defaultOn("VCS_HD_CORONAS");
        g_packetBufExpanded = vcs::memory::expandedPacketBuffer();
        g_streamCfgOn = vcs::memory::streamingMegabytes() > 0;

        if (g_enabled.load(std::memory_order_relaxed))
        {
            vcs_hook::replace(runtime, kFnWorldProcess, &hookWorldProcess, g_origWorldProcess, "physguard");
            vcs_hook::replace(runtime, kFnPhysicalAdd, &hookPhysicalAdd, g_origPhysicalAdd, "physguard");
            vcs_hook::replace(runtime, kFnPhysicalMove, &hookPhysicalMove, g_origPhysicalMove, "physguard");
            vcs_hook::replace(runtime, kFnCheckCollision, &hookCheckCollision<&g_origCheckCollision>,
                              g_origCheckCollision, "physguard");
            vcs_hook::replace(runtime, kFnCheckCollisionSimpleCar, &hookCheckCollision<&g_origCheckCollisionSimpleCar>,
                              g_origCheckCollisionSimpleCar, "physguard");
        }

        std::fprintf(stderr, "[physguard] %s (VCS_PHYSGUARD=0 disables), list cycle guard %s (VCS_PHYS_LOOP_GUARD=0)\n",
                     enabled() ? "active" : "disabled", loopGuardEnabled() ? "active" : "disabled");

        ps2control::addCommand("physguard", [](const std::string &args, ps2control::Reply reply) {
            if (args == "scan" && loopGuardEnabled())
                g_forceFullScan.store(true, std::memory_order_release);
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "ok on=%d loop=%d pos=%llu vel=%llu mat=%llu extmat=%llu cycles=%llu badlinks=%llu trunc=%llu badent=%llu fullscans=%llu",
                          enabled() ? 1 : 0, loopGuardEnabled() ? 1 : 0,
                          static_cast<unsigned long long>(g_posFixes.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_velFixes.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_matFixes.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_extMatFixes.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_cyclesBroken.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_badLinksBroken.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_listsTruncated.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_badEntities.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_fullScans.load(std::memory_order_relaxed)));
            reply(buf);
        });
    }
}
