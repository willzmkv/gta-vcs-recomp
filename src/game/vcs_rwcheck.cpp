// [gta-recomp][sa] RSL hierarchy cycle guard and RslObject lifecycle guard for GTA: Vice City Stories (SLUS-21590).
//
// Strictly Rule 2 before-only hooks:
//   - 0x003C2B88 (CEntity::AttachToRwObject): track `rwObj -> entity` ownership.
//   - 0x003C2CA8 (CEntity::DetachFromRwObject): clear ownership if still owned by `entity`.
//   - 0x003C2D98 (CEntity::DeleteRwObject) & 0x0022C8C8 (CObject::DeleteRwObject): guard against corrupt pointers and
//     shared-ownership double-frees (e.g. CDummyObject -> CObject handoff in 0x00102BA8).
//   - 0x0039FAE8 (RslElementDestroy) & 0x002C0178 (RslElementGroupDestroy): reject bad pointers and clear tracking.
//   - 0x001B5040 (RslNodeSyncRoot): reject invalid root pointers before RslNodeSyncRecursive.
//   - 0x001B4FB8 (RslNodeSyncRecursive): guarded via rwFrameUpdateNative fast-path when VCS_NATIVE_RWFRAME!=0, or
//     directly hooked here when VCS_NATIVE_RWFRAME=0.
#include "game/vcs_rwcheck.h"

#include "game/vcs_hook.h"
#include "game/vcs_memory.h"
#include "game/vcs_world_hd.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace vcs::rwcheck
{
    namespace
    {
        constexpr uint32_t kFnAttachToRwObject = 0x003C2B88u;
        constexpr uint32_t kFnDetachFromRwObject = 0x003C2CA8u;
        constexpr uint32_t kFnEntityDeleteRwObject = 0x003C2D98u;
        constexpr uint32_t kFnObjectDeleteRwObject = 0x0022C8C8u;
        constexpr uint32_t kFnRslElementDestroy = 0x0039FAE8u;
        constexpr uint32_t kFnRslElementGroupDestroy = 0x002C0178u;
        constexpr uint32_t kFnRslNodeSyncRoot = 0x001B5040u;
        constexpr uint32_t kFnRslNodeSyncRecursive = 0x001B4FB8u;

        std::atomic<bool> g_enabled{true};
        std::atomic<bool> g_loopGuard{true};
        std::atomic<bool> g_checkLog{false};
        std::atomic<uint64_t> g_cyclesBroken{0};
        std::atomic<uint64_t> g_badLinksCleared{0};
        std::atomic<uint64_t> g_badRootBlocked{0};
        std::atomic<uint64_t> g_corruptDeleteCleared{0};
        std::atomic<uint64_t> g_sharedDetachProtected{0};
        std::atomic<uint64_t> g_badDestroyBlocked{0};
        std::atomic<uint64_t> g_trackedCount{0};

        // Game-thread only state.
        RslOwnershipTable g_ownership;
        bool g_hdCoronasEnv = true;
        bool g_packetBufExpanded = true;
        bool g_streamCfgOn = false;
        uint32_t g_logCount = 0u;
        constexpr uint32_t kMaxLogs = 64u;

        PS2Runtime::RecompiledFunction g_origAttach = nullptr;
        PS2Runtime::RecompiledFunction g_origDetach = nullptr;
        PS2Runtime::RecompiledFunction g_origEntityDelete = nullptr;
        PS2Runtime::RecompiledFunction g_origObjectDelete = nullptr;
        PS2Runtime::RecompiledFunction g_origElementDestroy = nullptr;
        PS2Runtime::RecompiledFunction g_origElementGroupDestroy = nullptr;
        PS2Runtime::RecompiledFunction g_origNodeSyncRoot = nullptr;
        PS2Runtime::RecompiledFunction g_origNodeSyncRecursive = nullptr;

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

        inline bool validNodeAddr(uint32_t addr, const vcs_guest::ExtendedLayout &layout, uint32_t &phys) noexcept
        {
            return addr != 0u && (addr & 3u) == 0u && vcs_guest::unmaskRam(addr, phys) &&
                   vcs_guest::inRam(phys, kRslNodeSize, layout);
        }

        void recordTreeRepair(const NodeTreeRepair &r, uint32_t rootAddr, const char *where) noexcept
        {
            if (r.badRoot)
                g_badRootBlocked.fetch_add(1, std::memory_order_relaxed);
            if (r.cyclesBroken)
                g_cyclesBroken.fetch_add(r.cyclesBroken, std::memory_order_relaxed);
            if (r.badLinksCleared)
                g_badLinksCleared.fetch_add(r.badLinksCleared, std::memory_order_relaxed);
            if ((r.badRoot || r.cyclesBroken || r.badLinksCleared || r.truncated) && g_logCount < kMaxLogs)
            {
                ++g_logCount;
                std::fprintf(stderr,
                             "[rwguard] RslNode tree 0x%08x at %s (badRoot=%d cycles=%u badLinks=%u trunc=%d visited=%u)\n",
                             rootAddr, where, int(r.badRoot), r.cyclesBroken, r.badLinksCleared, int(r.truncated),
                             r.visited);
            }
        }

        PS2_GUEST_CC void hookAttach(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const uint32_t rwObj = GPR_U32(ctx, 5);
                if (ent != 0u && rwObj != 0u)
                {
                    if (g_checkLog.load(std::memory_order_relaxed))
                    {
                        const uint32_t prev = g_ownership.ownerOf(rwObj);
                        if (prev != 0u && prev != ent && g_logCount < kMaxLogs)
                        {
                            ++g_logCount;
                            std::fprintf(stderr, "[rwcheck] handoff rwObj=0x%08x prevOwner=0x%08x -> newOwner=0x%08x\n",
                                         rwObj, prev, ent);
                        }
                    }
                    g_ownership.onAttach(ent, rwObj);
                    g_trackedCount.store(g_ownership.size(), std::memory_order_relaxed);
                }
            }
            g_origAttach(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hookDetach(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                uint32_t entPhys = 0u;
                if (rdram != nullptr && ent != 0u && (ent & 3u) == 0u && vcs_guest::unmaskRam(ent, entPhys) &&
                    vcs_guest::inRam(entPhys, kEntityMinSize, layout))
                {
                    const uint32_t rwObj = readU32Raw(rdram, entPhys + kEntityRwObjectOff);
                    if (rwObj != 0u)
                    {
                        g_ownership.onDetach(ent, rwObj);
                        g_trackedCount.store(g_ownership.size(), std::memory_order_relaxed);
                    }
                }
            }
            g_origDetach(rdram, ctx, runtime);
        }

        template <PS2Runtime::RecompiledFunction *OrigFn>
        PS2_GUEST_CC void hookDeleteRwObject(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                const vcs_guest::ExtendedLayout layout = currentLayout();
                const DeleteDecision d = g_ownership.checkDeleteRwObject(rdram, ent, layout);
                if (d == DeleteDecision::InvalidEntity)
                {
                    g_corruptDeleteCleared.fetch_add(1, std::memory_order_relaxed);
                    if (g_logCount < kMaxLogs)
                    {
                        ++g_logCount;
                        std::fprintf(stderr, "[rwguard] blocked DeleteRwObject on invalid ent=0x%08x\n", ent);
                    }
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                if (d == DeleteDecision::ClearCorrupt)
                {
                    g_corruptDeleteCleared.fetch_add(1, std::memory_order_relaxed);
                    if (g_logCount < kMaxLogs)
                    {
                        ++g_logCount;
                        std::fprintf(stderr, "[rwguard] cleared corrupt RslObject on DeleteRwObject ent=0x%08x\n", ent);
                    }
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                if (d == DeleteDecision::DetachShared)
                {
                    g_sharedDetachProtected.fetch_add(1, std::memory_order_relaxed);
                    if (g_logCount < kMaxLogs)
                    {
                        ++g_logCount;
                        std::fprintf(stderr,
                                     "[rwguard] detached shared RslObject on DeleteRwObject ent=0x%08x (live owner kept)\n",
                                     ent);
                    }
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
            }
            (*OrigFn)(rdram, ctx, runtime);
        }

        template <PS2Runtime::RecompiledFunction *OrigFn>
        PS2_GUEST_CC void hookRslDestroy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_enabled.load(std::memory_order_relaxed))
            {
                const uint32_t obj = GPR_U32(ctx, 4);
                if (obj != 0u)
                {
                    const vcs_guest::ExtendedLayout layout = currentLayout();
                    uint32_t objPhys = 0u;
                    if ((obj & 3u) != 0u || !vcs_guest::unmaskRam(obj, objPhys) ||
                        !vcs_guest::inRam(objPhys, kRslObjMinSize, layout))
                    {
                        g_badDestroyBlocked.fetch_add(1, std::memory_order_relaxed);
                        if (g_logCount < kMaxLogs)
                        {
                            ++g_logCount;
                            std::fprintf(stderr, "[rwguard] blocked RslDestroy on bad ptr 0x%08x\n", obj);
                        }
                        SET_GPR_U64(ctx, 2, 1u); // RslElementDestroy returns non-zero on completion
                        ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    g_ownership.onDestroy(obj);
                    g_trackedCount.store(g_ownership.size(), std::memory_order_relaxed);
                }
            }
            (*OrigFn)(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hookNodeSyncRoot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (loopGuardEnabled())
            {
                const uint32_t root = GPR_U32(ctx, 4);
                if (root != 0u)
                {
                    const vcs_guest::ExtendedLayout layout = currentLayout();
                    uint32_t rootPhys = 0u;
                    if (!validNodeAddr(root, layout, rootPhys))
                    {
                        NodeTreeRepair r{};
                        r.badRoot = true;
                        recordTreeRepair(r, root, "RslNodeSyncRoot");
                        ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                }
            }
            g_origNodeSyncRoot(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hookNodeSyncRecursive(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (loopGuardEnabled())
            {
                const uint32_t node = GPR_U32(ctx, 4);
                if (node != 0u)
                {
                    const vcs_guest::ExtendedLayout layout = currentLayout();
                    const NodeTreeRepair r = sanitizeNodeTree(rdram, node, kMaxSanitizeNodes, layout);
                    if (r.badRoot || r.cyclesBroken || r.badLinksCleared || r.truncated)
                        recordTreeRepair(r, node, "RslNodeSyncRecursive");
                    if (r.badRoot)
                    {
                        ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                }
            }
            g_origNodeSyncRecursive(rdram, ctx, runtime);
        }
    } // namespace

    NodeTreeRepair sanitizeNodeTree(uint8_t *ram, uint32_t rootChildAddr, uint32_t maxNodes,
                                    const vcs_guest::ExtendedLayout &layout) noexcept
    {
        NodeTreeRepair res{};
        if (!ram || rootChildAddr == 0u || maxNodes == 0u)
            return res;

        uint32_t rootPhys = 0u;
        if (!validNodeAddr(rootChildAddr, layout, rootPhys))
        {
            res.badRoot = true;
            return res;
        }

        // Fixed inline stack & visited set (capped at kMaxSanitizeNodes = 512) -> 100% noexcept, zero heap allocation.
        constexpr uint32_t kInlineCap = kMaxSanitizeNodes;
        const uint32_t limit = std::min(maxNodes, kInlineCap);
        uint32_t visitedArr[kInlineCap];
        uint32_t stackArr[kInlineCap];

        uint32_t visitedCount = 0u;
        uint32_t sp = 0u;

        auto alreadyVisited = [&](uint32_t phys) noexcept -> bool {
            for (uint32_t i = 0u; i < visitedCount; ++i)
                if (visitedArr[i] == phys)
                    return true;
            return false;
        };

        visitedArr[visitedCount++] = rootPhys;
        stackArr[sp++] = rootPhys;

        while (sp > 0u)
        {
            const uint32_t curPhys = stackArr[--sp];
            ++res.visited;

            // Validate parent (+0x04) when dirty flag (bit 1) would multiply against parent->ltm.
            const uint32_t parent = readU32Raw(ram, curPhys + kRslNodeParentOff);
            uint32_t parentPhys = 0u;
            if (parent != 0u && !validNodeAddr(parent, layout, parentPhys))
            {
                writeU32Raw(ram, curPhys + kRslNodeParentOff, 0u);
                ram[curPhys + kRslNodeFlagsOff] = static_cast<uint8_t>(ram[curPhys + kRslNodeFlagsOff] & ~0x02u);
                ++res.badLinksCleared;
            }

            auto inspectEdge = [&](uint32_t edgeOff) noexcept {
                const uint32_t target = readU32Raw(ram, curPhys + edgeOff);
                if (target == 0u)
                    return;
                uint32_t targetPhys = 0u;
                if (!validNodeAddr(target, layout, targetPhys))
                {
                    writeU32Raw(ram, curPhys + edgeOff, 0u);
                    ++res.badLinksCleared;
                    return;
                }
                if (alreadyVisited(targetPhys))
                {
                    writeU32Raw(ram, curPhys + edgeOff, 0u);
                    ++res.cyclesBroken;
                    return;
                }
                if (visitedCount >= limit)
                {
                    writeU32Raw(ram, curPhys + edgeOff, 0u);
                    res.truncated = true;
                    return;
                }
                visitedArr[visitedCount++] = targetPhys;
                stackArr[sp++] = targetPhys;
            };

            // Push sibling first, then child so child is popped first (matches RslNodeSyncRecursive order).
            inspectEdge(kRslNodeSiblingOff);
            inspectEdge(kRslNodeChildOff);
        }

        return res;
    }

    void RslOwnershipTable::clear() noexcept
    {
        m_slots.fill(Slot{});
        m_count = 0u;
        m_stamp = 0u;
    }

    static inline size_t ownerSetBase(uint32_t rwObjAddr) noexcept
    {
        const uint32_t h = (rwObjAddr >> 4u) * 2654435761u;
        return static_cast<size_t>(h & (RslOwnershipTable::kSets - 1u)) * RslOwnershipTable::kWays;
    }

    void RslOwnershipTable::onAttach(uint32_t entityAddr, uint32_t rwObjAddr) noexcept
    {
        if (entityAddr == 0u || rwObjAddr == 0u)
            return;
        const size_t base = ownerSetBase(rwObjAddr);
        size_t freeIdx = kCapacity;
        size_t lruIdx = base;
        uint32_t oldestAge = 0u;
        const uint32_t now = ++m_stamp;
        for (size_t w = 0u; w < kWays; ++w)
        {
            Slot &s = m_slots[base + w];
            if (s.rwObj == rwObjAddr)
            {
                s.owner = entityAddr;
                s.stamp = now;
                return;
            }
            if (s.rwObj == 0u)
            {
                if (freeIdx == kCapacity)
                    freeIdx = base + w;
            }
            else
            {
                const uint32_t age = now - s.stamp;
                if (age >= oldestAge)
                {
                    oldestAge = age;
                    lruIdx = base + w;
                }
            }
        }
        if (freeIdx != kCapacity)
        {
            m_slots[freeIdx] = {rwObjAddr, entityAddr, now};
            ++m_count;
        }
        else
        {
            m_slots[lruIdx] = {rwObjAddr, entityAddr, now};
        }
    }

    void RslOwnershipTable::onDetach(uint32_t entityAddr, uint32_t rwObjAddr) noexcept
    {
        if (rwObjAddr == 0u)
            return;
        const size_t base = ownerSetBase(rwObjAddr);
        for (size_t w = 0u; w < kWays; ++w)
        {
            Slot &s = m_slots[base + w];
            if (s.rwObj == rwObjAddr)
            {
                if (s.owner == entityAddr)
                {
                    s = Slot{};
                    if (m_count > 0u)
                        --m_count;
                }
                return;
            }
        }
    }

    void RslOwnershipTable::onDestroy(uint32_t rwObjAddr) noexcept
    {
        if (rwObjAddr == 0u)
            return;
        const size_t base = ownerSetBase(rwObjAddr);
        for (size_t w = 0u; w < kWays; ++w)
        {
            Slot &s = m_slots[base + w];
            if (s.rwObj == rwObjAddr)
            {
                s = Slot{};
                if (m_count > 0u)
                    --m_count;
                return;
            }
        }
    }

    uint32_t RslOwnershipTable::ownerOf(uint32_t rwObjAddr) const noexcept
    {
        if (rwObjAddr == 0u)
            return 0u;
        const size_t base = ownerSetBase(rwObjAddr);
        for (size_t w = 0u; w < kWays; ++w)
        {
            const Slot &s = m_slots[base + w];
            if (s.rwObj == rwObjAddr)
                return s.owner;
        }
        return 0u;
    }

    DeleteDecision RslOwnershipTable::checkDeleteRwObject(uint8_t *ram, uint32_t entityAddr,
                                                          const vcs_guest::ExtendedLayout &layout) noexcept
    {
        uint32_t entPhys = 0u;
        if (!ram || entityAddr == 0u || (entityAddr & 3u) != 0u || !vcs_guest::unmaskRam(entityAddr, entPhys) ||
            !vcs_guest::inRam(entPhys, kEntityMinSize, layout))
            return DeleteDecision::InvalidEntity;

        const uint32_t rwObj = readU32Raw(ram, entPhys + kEntityRwObjectOff);
        if (rwObj == 0u)
            return DeleteDecision::SkipNull;

        uint32_t objPhys = 0u;
        if ((rwObj & 3u) != 0u || !vcs_guest::unmaskRam(rwObj, objPhys) ||
            !vcs_guest::inRam(objPhys, kRslObjMinSize, layout))
        {
            // Crash-avoidance tradeoff: early-returning in hookDeleteRwObject skips CModelInfo::RemoveRef and
            // extMatrix free on this already-corrupted entity to guarantee zero wild dereferences.
            writeU32Raw(ram, entPhys + kEntityRwObjectOff, 0u);
            writeU32Raw(ram, entPhys + kEntityExtMatrixOff, 0u);
            return DeleteDecision::ClearCorrupt;
        }

        const uint32_t owner = ownerOf(rwObj);
        if (owner != 0u && owner != entityAddr)
        {
            uint32_t ownerPhys = 0u;
            if ((owner & 3u) == 0u && vcs_guest::unmaskRam(owner, ownerPhys) &&
                vcs_guest::inRam(ownerPhys, kEntityMinSize, layout) &&
                readU32Raw(ram, ownerPhys + kEntityRwObjectOff) == rwObj)
            {
                // Another live entity still owns this RslObject: detach this entity cleanly without destroying rwObj
                // (intentionally skips guest DeleteRwObject/RemoveRef to prevent double-free during CDummy->CObject handoff).
                writeU32Raw(ram, entPhys + kEntityRwObjectOff, 0u);
                writeU32Raw(ram, entPhys + kEntityExtMatrixOff, 0u);
                return DeleteDecision::DetachShared;
            }
        }

        return DeleteDecision::Proceed;
    }

    bool enabled() noexcept { return g_enabled.load(std::memory_order_relaxed); }

    bool loopGuardEnabled() noexcept
    {
        return g_enabled.load(std::memory_order_relaxed) && g_loopGuard.load(std::memory_order_relaxed);
    }

    bool sanitizeFrameUpdateAnomaly(uint8_t *ram, uint32_t rootChildAddr) noexcept
    {
        if (!loopGuardEnabled())
            return false;
        const vcs_guest::ExtendedLayout layout = currentLayout();
        const NodeTreeRepair r = sanitizeNodeTree(ram, rootChildAddr, kMaxSanitizeNodes, layout);
        recordTreeRepair(r, rootChildAddr, "rwFrameUpdateNative");
        return !r.badRoot;
    }

    bool validateNodeRoot(uint32_t rootAddr, const char *where) noexcept
    {
        if (!loopGuardEnabled())
            return true;
        uint32_t rootPhys = 0u;
        if (validNodeAddr(rootAddr, currentLayout(), rootPhys))
            return true;
        g_badRootBlocked.fetch_add(1u, std::memory_order_relaxed);
        if (g_logCount < kMaxLogs)
        {
            ++g_logCount;
            std::fprintf(stderr, "[rwguard] %s blocked invalid root RslNode=0x%08x\n", where ? where : "root", rootAddr);
        }
        return false;
    }

    vcs_guest::ExtendedLayout activeGuestLayout() noexcept { return currentLayout(); }

    void install(PS2Runtime &runtime)
    {
        g_enabled.store(!vcs_env::off("VCS_RW_GUARD"), std::memory_order_relaxed);
        g_loopGuard.store(!vcs_env::off("VCS_RW_LOOP_GUARD"), std::memory_order_relaxed);
        g_checkLog.store(vcs_env::is1("VCS_RW_CHECK"), std::memory_order_relaxed);
        g_hdCoronasEnv = vcs_env::defaultOn("VCS_HD_CORONAS");
        g_packetBufExpanded = vcs::memory::expandedPacketBuffer();
        g_streamCfgOn = vcs::memory::streamingMegabytes() > 0;

        if (g_enabled.load(std::memory_order_relaxed))
        {
            vcs_hook::replace(runtime, kFnAttachToRwObject, &hookAttach, g_origAttach, "rwguard");
            vcs_hook::replace(runtime, kFnDetachFromRwObject, &hookDetach, g_origDetach, "rwguard");
            vcs_hook::replace(runtime, kFnEntityDeleteRwObject, &hookDeleteRwObject<&g_origEntityDelete>,
                              g_origEntityDelete, "rwguard");
            vcs_hook::replace(runtime, kFnObjectDeleteRwObject, &hookDeleteRwObject<&g_origObjectDelete>,
                              g_origObjectDelete, "rwguard");
            vcs_hook::replace(runtime, kFnRslElementDestroy, &hookRslDestroy<&g_origElementDestroy>,
                              g_origElementDestroy, "rwguard");
            vcs_hook::replace(runtime, kFnRslElementGroupDestroy, &hookRslDestroy<&g_origElementGroupDestroy>,
                              g_origElementGroupDestroy, "rwguard");

            if (g_loopGuard.load(std::memory_order_relaxed))
            {
                vcs_hook::replace(runtime, kFnRslNodeSyncRoot, &hookNodeSyncRoot, g_origNodeSyncRoot, "rwguard");
                // When VCS_NATIVE_RWFRAME=0, rwFrameUpdateNative is not installed; guard guest 0x001B4FB8 directly.
                if (vcs_env::off("VCS_NATIVE_RWFRAME"))
                    vcs_hook::replace(runtime, kFnRslNodeSyncRecursive, &hookNodeSyncRecursive, g_origNodeSyncRecursive,
                                      "rwguard");
            }
        }

        std::fprintf(stderr,
                     "[rwguard] %s (VCS_RW_GUARD=0), RslNode loop guard %s (VCS_RW_LOOP_GUARD=0), check log %s (VCS_RW_CHECK=1)\n",
                     enabled() ? "active" : "disabled", loopGuardEnabled() ? "active" : "disabled",
                     g_checkLog.load(std::memory_order_relaxed) ? "on" : "off");

        ps2control::addCommand("rwguard", [](const std::string &, ps2control::Reply reply) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "ok on=%d loop=%d check=%d cycles=%llu badlinks=%llu badroot=%llu corrupt_del=%llu shared_detach=%llu bad_destroy=%llu tracked=%llu",
                          enabled() ? 1 : 0, loopGuardEnabled() ? 1 : 0,
                          g_checkLog.load(std::memory_order_relaxed) ? 1 : 0,
                          static_cast<unsigned long long>(g_cyclesBroken.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_badLinksCleared.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_badRootBlocked.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_corruptDeleteCleared.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_sharedDetachProtected.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_badDestroyBlocked.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_trackedCount.load(std::memory_order_relaxed)));
            reply(buf);
        });
    }
}
