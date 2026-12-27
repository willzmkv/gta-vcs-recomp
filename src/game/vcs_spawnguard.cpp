// [gta-recomp][sa] Entity world-add and ped-spawn stability guard for GTA: Vice City Stories (SLUS-21590).
//
// Strictly Rule 2 before-only hooks:
//   - 0x0018F8F8 (CWorld::Add): validate entity pointer (+0x60) and non-BIGBuilding vtable+0x08 (Add()).
//   - 0x00347348 (CPhysical::Add): validate entity pointer (+0xEC) and vtable+0x2C (GetBoundRect()).
//   - 0x002B2908 (CPopulation::AddPed): validate CVector* pos ($a2) and modelId ($a1 >= 0 && < modelCount).
#include "game/vcs_spawnguard.h"

#include "game/vcs_hook.h"
#include "game/vcs_memory.h"
#include "game/vcs_world_hd.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace vcs::spawnguard
{
    namespace
    {
        constexpr uint32_t kFnWorldAdd = 0x0018F8F8u;
        constexpr uint32_t kFnPhysicalAdd = 0x00347348u;
        constexpr uint32_t kFnPopulationAddPed = 0x002B2908u;

        constexpr uint32_t kModelInfoCountAddr = 0x004CD10Cu;
        constexpr uint32_t kEntityMinSize = 0x60u;
        constexpr uint32_t kPhysicalAddMinSize = 0xECu;

        std::atomic<bool> g_enabled{true};
        std::atomic<uint64_t> g_worldAddBlocked{0};
        std::atomic<uint64_t> g_physAddBlocked{0};
        std::atomic<uint64_t> g_addPedBlocked{0};

        bool g_hdCoronasEnv = true;
        bool g_packetBufExpanded = true;
        bool g_streamCfgOn = false;
        uint32_t g_logCount = 0u;
        constexpr uint32_t kMaxLogs = 64u;

        PS2Runtime::RecompiledFunction g_origWorldAdd = nullptr;
        PS2Runtime::RecompiledFunction g_origPhysicalAdd = nullptr;
        PS2Runtime::RecompiledFunction g_origAddPed = nullptr;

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

        bool runtimeHasFunction(uint32_t addr, void *user) noexcept
        {
            auto *rt = static_cast<PS2Runtime *>(user);
            return rt && rt->hasFunction(addr);
        }

        const char *reasonName(RejectReason r) noexcept
        {
            switch (r)
            {
            case RejectReason::Ok: return "ok";
            case RejectReason::NullOrUnaligned: return "null/unaligned";
            case RejectReason::OutOfRam: return "out-of-ram";
            case RejectReason::BadVtable: return "bad-vtable";
            case RejectReason::MissingVtableTarget: return "missing-vtable-target";
            case RejectReason::InvalidModelId: return "invalid-model-id";
            case RejectReason::BadPosPtr: return "bad-pos-ptr";
            }
            return "unknown";
        }

        PS2_GUEST_CC void hookWorldAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                bool needVtable = true;
                uint32_t entPhys = 0u;
                if (ent != 0u && (ent & 3u) == 0u && vcs_guest::unmaskRam(ent, entPhys) &&
                    vcs_guest::inRam(entPhys, kEntityMinSize, layout))
                {
                    uint64_t flags = 0ULL;
                    std::memcpy(&flags, rdram + entPhys + kEntityFlagsOff, 8);
                    needVtable = (flags & kFlagBigBuilding) == 0ULL;
                }
                const RejectReason r = validateEntityVtableCall(rdram, ent, kEntityMinSize, kVtableAddSlotOff,
                                                                needVtable, &runtimeHasFunction, runtime, layout);
                if (r != RejectReason::Ok)
                {
                    g_worldAddBlocked.fetch_add(1, std::memory_order_relaxed);
                    if (g_logCount < kMaxLogs)
                    {
                        ++g_logCount;
                        std::fprintf(stderr, "[spawnguard] blocked CWorld::Add ent=0x%08x (%s)\n", ent, reasonName(r));
                    }
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
            }
            g_origWorldAdd(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hookPhysicalAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                const RejectReason r = validateEntityVtableCall(rdram, ent, kPhysicalAddMinSize,
                                                                kVtableGetBoundRectSlotOff, true, &runtimeHasFunction,
                                                                runtime, layout);
                if (r != RejectReason::Ok)
                {
                    g_physAddBlocked.fetch_add(1, std::memory_order_relaxed);
                    if (g_logCount < kMaxLogs)
                    {
                        ++g_logCount;
                        std::fprintf(stderr, "[spawnguard] blocked CPhysical::Add ent=0x%08x (%s)\n", ent,
                                     reasonName(r));
                    }
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
            }
            g_origPhysicalAdd(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hookAddPed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const int32_t modelId = GPR_S32(ctx, 5);
                const uint32_t posAddr = GPR_U32(ctx, 6);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                uint32_t modelCount = 0u;
                (void)vcs_guest::readIn(rdram, kModelInfoCountAddr, modelCount, layout);
                const RejectReason r = validateAddPedArgs(rdram, modelId, posAddr, modelCount, layout);
                if (r != RejectReason::Ok)
                {
                    g_addPedBlocked.fetch_add(1, std::memory_order_relaxed);
                    if (g_logCount < kMaxLogs)
                    {
                        ++g_logCount;
                        std::fprintf(stderr,
                                     "[spawnguard] blocked CPopulation::AddPed type=%d model=%d pos=0x%08x (%s)\n",
                                     GPR_S32(ctx, 4), modelId, posAddr, reasonName(r));
                    }
                    SET_GPR_U64(ctx, 2, 0u); // $v0 = nullptr
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
            }
            g_origAddPed(rdram, ctx, runtime);
        }

        // CCopPed's constructor FUN_00324D08(this, cop type, n) sets the model from the cop type by a table of 7 (0x4B7700).
        // Past it no model is set: a ped with model -1, an empty collision box and, in water, a hang (game-internals.md 9h).
        // A model given for the type becomes that model's cop type, anything else a street policeman.
        constexpr uint32_t kFnCopPed = 0x00324D08u, kCopTypes = 7u;
        std::atomic<uint64_t> g_copFixed{0};
        PS2Runtime::RecompiledFunction g_origCopPed = nullptr;
        PS2_GUEST_CC void hookCopPed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t type = GPR_U32(ctx, 5);
            if (ctx->pc == kFnCopPed && type >= kCopTypes)
            {
                const uint32_t good = static_cast<uint32_t>(std::max(0, vcs::copTypeOfModel(type)));
                SET_GPR_U32(ctx, 5, good);
                if (g_copFixed.fetch_add(1, std::memory_order_relaxed) < static_cast<uint64_t>(kMaxLogs))
                    std::fprintf(stderr, "[spawnguard] CCopPed: cop type %u does not exist, made type %u (from 0x%08x)\n", type, good,
                                 GPR_U32(ctx, 31));
            }
            g_origCopPed(rdram, ctx, runtime);
        }

        // The buoyancy (FUN_00369450: cars, bikes, boats, peds) sweeps the collision box in steps of half its size
        // (FUN_00369DB0(this): this + 0xC8 / + 0xCC; from min + 0xB0 to max + 0xA0). A box of no size, or not a number,
        // makes a step that never gets to the end: the game thread hangs. Nothing of such a box is under water: the sweep
        // is left out, as the original does for a box with its max below its min. VCS_BUOYANCY_GUARD=0: always swept.
        constexpr uint32_t kFnBuoyancySweep = 0x00369DB0u;
        std::atomic<uint64_t> g_sweepsSkipped{0};
        PS2Runtime::RecompiledFunction g_origBuoyancySweep = nullptr;
        PS2_GUEST_CC void hookBuoyancySweep(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t self = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            float step[2], lo[2], hi[2];
            std::memcpy(step, rdram + self + 0xC8u, 8);
            std::memcpy(lo, rdram + self + 0xB0u, 8);
            std::memcpy(hi, rdram + self + 0xA0u, 8);
            bool sound = true;
            for (int i = 0; i < 2; ++i) // (three steps each way: from min over the middle to max)
                sound &= step[i] > 0.0f && std::isfinite(lo[i]) && std::isfinite(hi[i]) && (hi[i] - lo[i]) / step[i] < 64.0f &&
                         hi[i] + step[i] > hi[i];
            if (ctx->pc == kFnBuoyancySweep && !sound)
            {
                if (g_sweepsSkipped.fetch_add(1, std::memory_order_relaxed) == 0)
                    std::fprintf(stderr, "[spawnguard] buoyancy: an entity (0x%08x) with an empty collision box left out\n",
                                 GPR_U32(ctx, 16));
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_origBuoyancySweep(rdram, ctx, runtime);
        }
    } // namespace

    RejectReason validateEntityVtableCall(const uint8_t *ram, uint32_t entityAddr, uint32_t entityMinSize,
                                          uint32_t vtableSlotOff, bool requireVtable, FunctionExistsFn fnExists,
                                          void *user, const vcs_guest::ExtendedLayout &layout) noexcept
    {
        if (!ram || entityAddr == 0u || (entityAddr & 3u) != 0u || entityMinSize < kEntityVtableOff + 4u)
            return RejectReason::NullOrUnaligned;
        uint32_t entPhys = 0u;
        if (!vcs_guest::unmaskRam(entityAddr, entPhys) || !vcs_guest::inRam(entPhys, entityMinSize, layout))
            return RejectReason::OutOfRam;
        if (!requireVtable)
            return RejectReason::Ok;

        uint32_t vtable = 0u;
        std::memcpy(&vtable, ram + entPhys + kEntityVtableOff, 4);
        uint32_t vtPhys = 0u;
        if (vtable == 0u || (vtable & 3u) != 0u || vtableSlotOff > PS2_RAM_SIZE - 4u ||
            !vcs_guest::unmaskRam(vtable, vtPhys) || !vcs_guest::inRam(vtPhys, vtableSlotOff + 4u, layout))
            return RejectReason::BadVtable;

        uint32_t target = 0u;
        std::memcpy(&target, ram + vtPhys + vtableSlotOff, 4);
        if (target == 0u || (target & 3u) != 0u)
            return RejectReason::MissingVtableTarget;
        if (fnExists && !fnExists(target, user))
            return RejectReason::MissingVtableTarget;
        return RejectReason::Ok;
    }

    RejectReason validateAddPedArgs(const uint8_t *ram, int32_t modelId, uint32_t posAddr, uint32_t modelCount,
                                    const vcs_guest::ExtendedLayout &layout) noexcept
    {
        if (!ram || posAddr == 0u || (posAddr & 3u) != 0u)
            return RejectReason::BadPosPtr;
        uint32_t posPhys = 0u;
        if (!vcs_guest::unmaskRam(posAddr, posPhys) || !vcs_guest::inRam(posPhys, 12u, layout))
            return RejectReason::BadPosPtr;
        float pos[3] = {};
        std::memcpy(pos, ram + posPhys, sizeof(pos));
        if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2]))
            return RejectReason::BadPosPtr;
        if (modelId < 0)
            return RejectReason::InvalidModelId;
        if (modelCount > 0u && static_cast<uint32_t>(modelId) >= modelCount)
            return RejectReason::InvalidModelId;
        return RejectReason::Ok;
    }

    bool enabled() noexcept { return g_enabled.load(std::memory_order_relaxed); }

    void install(PS2Runtime &runtime)
    {
        g_enabled.store(!vcs_env::off("VCS_SPAWNGUARD"), std::memory_order_relaxed);
        g_hdCoronasEnv = vcs_env::defaultOn("VCS_HD_CORONAS");
        g_packetBufExpanded = vcs::memory::expandedPacketBuffer();
        g_streamCfgOn = vcs::memory::streamingMegabytes() > 0;

        if (g_enabled.load(std::memory_order_relaxed))
        {
            vcs_hook::replace(runtime, kFnWorldAdd, &hookWorldAdd, g_origWorldAdd, "spawnguard");
            vcs_hook::replace(runtime, kFnPhysicalAdd, &hookPhysicalAdd, g_origPhysicalAdd, "spawnguard");
            vcs_hook::replace(runtime, kFnPopulationAddPed, &hookAddPed, g_origAddPed, "spawnguard");
            vcs_hook::replace(runtime, kFnCopPed, &hookCopPed, g_origCopPed, "spawnguard");
        }
        if (!vcs_env::off("VCS_BUOYANCY_GUARD"))
            vcs_hook::replace(runtime, kFnBuoyancySweep, &hookBuoyancySweep, g_origBuoyancySweep, "spawnguard");

        std::fprintf(stderr, "[spawnguard] %s (VCS_SPAWNGUARD=0 disables)\n", enabled() ? "active" : "disabled");

        ps2control::addCommand("spawnguard", [](const std::string &, ps2control::Reply reply) {
            char buf[224];
            std::snprintf(buf, sizeof(buf), "ok on=%d world_add_blocked=%llu phys_add_blocked=%llu add_ped_blocked=%llu cop_fixed=%llu "
                          "sweeps_skipped=%llu",
                          enabled() ? 1 : 0,
                          static_cast<unsigned long long>(g_worldAddBlocked.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_physAddBlocked.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_addPedBlocked.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_copFixed.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_sweepsSkipped.load(std::memory_order_relaxed)));
            reply(buf);
        });
    }
}
