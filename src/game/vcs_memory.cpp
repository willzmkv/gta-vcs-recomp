// The streaming heap in the port's upper 32 MB (game/vcs_memory.h, docs/game-internals.md 9e).
//
// FUN_002E5688(heap 0x51F420) is the streaming heap's construction, once at boot: FUN_002BD178(0x567000) allocates 5.4 MB
// from the main heap (0x51D6A0), the pointer goes to heap + 0x130, FUN_002BB768(heap, it, 0x567000, 0) builds the heap
// there, and heap + 0x12C = 1. CStreaming allocates every entry from it (FUN_003C6478) and, when it is full, unloads
// what it can and defragments (FUN_0021C300) - so the heap's size is all of the game's streaming budget
// (FUN_003CB760 makes room against its free space alone). The hook does the same with the upper memory: no main heap
// allocation, the two fields, and FUN_002BB768 as a guest tail call (DECISIONS.md, hooks) with the larger size.
//
// The cache cap: CStreaming's request (FUN_003C7ED8) also unloads the least recently used resource
// (FUN_003C9DE8(streaming, 0x83), the call at 0x3C8030) whenever its list of loaded ones (streaming + 0xD8,
// FUN_0047EBF8 counts it) holds 51 (0x33) or more - whatever the memory. With the larger heap that call is skipped,
// so what stays loaded is bounded by memory: FUN_003CB760 still unloads (through FUN_003C9F10, the other caller)
// when an entry does not fit.
//
// VCS_STREAMING_MB=<n> sets the size for one run (0: the game's own).
//
// Two limits of the game's own that the port's larger traffic runs into (game-internals.md 9e; VCS_STREAM_LIMITS=0: as on
// the PS2): the 20 vehicle models (vehicleModelLoaded) and what the main heap does when it is full (heapFull, pedAt, carAt).
#include "game/vcs_memory.h"

#include "game/vcs_hook.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace vcs::memory
{
    namespace
    {
        constexpr uint32_t kBuildStreamingHeap = 0x002E5688u;
        constexpr uint32_t kBuildHeap = 0x002BB768u;
        constexpr uint32_t kRemoveLeastUsed = 0x003C9DE8u;
        constexpr uint32_t kCapCallReturn = 0x003C8038u; // the return address of the 51-cap's call in FUN_003C7ED8
        constexpr uint32_t kStreamingHeap = 0x0051F420u;
        constexpr uint32_t kMainHeap = 0x0051D6A0u;
        constexpr uint32_t kGameSize = 0x00567000u;
        // the upper memory's top 2 MB stay free for the port's own (resident models, T10 step 4)
        constexpr uint32_t kReserve = 2u * 1024u * 1024u;

        constexpr uint32_t kPacketHeap = 0x006F3DB8u; // the world sectors' cached packets (game-internals.md 9j)
        constexpr uint32_t kBeginPacketHalf = 0x00317C38u; // FUN_00317C38(0x520F90): initialize active DMA buffer half
        constexpr uint32_t kKickChain = 0x00272268u;       // FUN_00272268(chainStart, 1): kick DMA chain
        constexpr uint32_t kKickReturn = 0x00317A44u;      // caller inside FUN_003179A0 closing/kicking 0x520F90 half
        constexpr uint32_t kPacketUsed = 0x00476770u;      // FUN_00476770(buffer): bytes used in active half
        constexpr uint32_t kPacketRoom = 0x00478628u;      // FUN_00478628(buffer): bytes remaining in active half

        PS2Runtime::RecompiledFunction g_original = nullptr;
        PS2Runtime::RecompiledFunction g_originalRemove = nullptr;
        PS2Runtime::RecompiledFunction g_originalBuild = nullptr;
        PS2Runtime::RecompiledFunction g_originalBeginHalf = nullptr;
        PS2Runtime::RecompiledFunction g_originalKickChain = nullptr;
        PS2Runtime::RecompiledFunction g_originalPacketUsed = nullptr;
        PS2Runtime::RecompiledFunction g_originalPacketRoom = nullptr;
        std::atomic<uint64_t> g_capSkips{0};
        std::atomic<int> g_megabytes{30}; // Default to 30 MB streaming heap on PC
        std::atomic<uint32_t> g_end{0};
        std::atomic<uint8_t *> g_guestRamPub{nullptr};
        uint8_t *g_rdram = nullptr;

        uint32_t rd32(const uint8_t *rdram, uint32_t a)
        {
            uint32_t v;
            std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 4);
            return v;
        }
        void wr32(uint8_t *rdram, uint32_t a, uint32_t v) { std::memcpy(rdram + (a & PS2_RAM_MASK), &v, 4); }

        PS2_GUEST_CC void buildStreamingHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            int megabytes = g_megabytes.load(std::memory_order_relaxed);
            if (megabytes <= 0 && !std::getenv("VCS_STREAMING_MB"))
                megabytes = 30; // Default to 30 MB streaming heap on PC
            if (megabytes <= 0)
                return g_original(rdram, ctx, runtime);
            const uint32_t heap = GPR_U32(ctx, 4);
            const uint32_t room = PS2_RAM_SIZE - kExtendedBase - kReserve;
            const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(megabytes) * 1024u * 1024u, room);
            wr32(rdram, heap + 0x130u, kExtendedBase); // what FUN_002BD178 would have returned
            wr32(rdram, heap + 0x12Cu, 1u);            // the original sets it after the build; the build does not read it
            SET_GPR_U32(ctx, 5, kExtendedBase);
            SET_GPR_U32(ctx, 6, size);
            SET_GPR_U32(ctx, 7, 0u);
            ctx->pc = kBuildHeap; // FUN_002BB768(heap, base, size, 0), returning to our caller
            g_end.store(kExtendedBase + size, std::memory_order_relaxed);
            std::fprintf(stderr, "[memory] streaming heap: %u KB at 0x%08x (the game's: %u KB from its main heap)\n", size / 1024u,
                         kExtendedBase, kGameSize / 1024u);
        }

        // FUN_002BB768(heap, base, size, granularity): the sector packet heap (built once at boot, 512 KB taken from the
        // main heap) built in the upper memory instead, larger - with Streaming memory above the PS2's. The main heap's
        // block stays allocated (unused). Every other heap as it was.
        PS2_GUEST_CC void buildHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 4) == kPacketHeap && g_megabytes.load(std::memory_order_relaxed) > 0)
            {
                std::fprintf(stderr, "[memory] sector packet heap: %u KB at 0x%08x (the game's: %u KB at 0x%08x)\n",
                             kPacketHeapSize / 1024u, kPacketHeapBase, GPR_U32(ctx, 6) / 1024u, GPR_U32(ctx, 5));
                SET_GPR_U32(ctx, 5, kPacketHeapBase);
                SET_GPR_U32(ctx, 6, kPacketHeapSize);
            }
            g_originalBuild(rdram, ctx, runtime);
        }

        // FUN_003C9DE8(streaming, flags): from the 51-cap's call with the larger heap, nothing unloaded (v0 = 0, the call's
        // result is not read there); every other call runs the original
        PS2_GUEST_CC void removeLeastUsed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kCapCallReturn)
            {
                g_capSkips.fetch_add(1, std::memory_order_relaxed);
                SET_GPR_U32(ctx, 2, 0u);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_originalRemove(rdram, ctx, runtime);
        }

        // Redirect 0x00520F90's two data halves to kPacketBufferBase (2 x 2 MB) after original initialization when enabled.
        PS2_GUEST_CC void beginPacketHalf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = GPR_U32(ctx, 4);
            const bool unset = isMainPacketBuffer(obj) && rd32(rdram, obj + 0x14u) == 0xFFFFFFFFu;
            g_originalBeginHalf(rdram, ctx, runtime);
            if (!unset || !expandedPacketBuffer())
                return;
            const uint32_t half = rd32(rdram, obj + 0x14u);
            if (half > 1u)
                return;
            const uint32_t base = packetHalfBase(obj, half);
            wr32(rdram, obj + 0x18u, base);
            wr32(rdram, obj + 0x1Cu, base + kPacketHalfBytes);
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                std::fprintf(stderr, "[memory] packet buffer: 2 x %u KB at 0x%08x (the game's: 2 x %u KB at 0x%08x)\n",
                             kPacketHalfBytes / 1024u, kPacketBufferBase, kGuestPacketHalfBytes / 1024u, kGuestPacketBuffer);
            }
        }

        // FUN_003179A0 passes the guest half address (0x520FB0 / 0x607620) to FUN_00272268($a0, 1); rewrite to expanded half.
        PS2_GUEST_CC void kickPacketChain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (expandedPacketBuffer() && GPR_U32(ctx, 31) == kKickReturn)
            {
                const uint32_t a0 = GPR_U32(ctx, 4) & PS2_RAM_MASK;
                for (uint32_t h = 0; h < 2u; ++h)
                {
                    if (a0 == kGuestPacketBuffer + 0x20u + h * kGuestPacketHalfBytes)
                    {
                        SET_GPR_U32(ctx, 4, packetHalfBase(kGuestPacketBuffer, h));
                        break;
                    }
                }
            }
            g_originalKickChain(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void packetUsedHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = GPR_U32(ctx, 4);
            if (expandedPacketBuffer() && isMainPacketBuffer(obj))
            {
                SET_GPR_U64(ctx, 2, static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(packetGuestUsed(rdram, obj)))));
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_originalPacketUsed(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void packetRoomHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t obj = GPR_U32(ctx, 4);
            if (expandedPacketBuffer() && isMainPacketBuffer(obj))
            {
                SET_GPR_U64(ctx, 2, static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(packetSpace(rdram, obj)))));
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_originalPacketRoom(rdram, ctx, runtime);
        }
    }

    namespace
    {
        // CStreaming keeps the loaded vehicle models in 20 slots (streaming + 0x20, count +0x18, wanted +0x1C). A model that
        // has just been read is added by FUN_003C8CD8(streaming, id), which removes one nobody uses when there are enough,
        // else takes a free slot. With all 20 used by cars in the street it refuses, FUN_003C7048 unloads the model and
        // requests it again: every frame, and for ever inside LOAD_ALL_MODELS_NOW / LOAD_SCENE. Each turn leaves the
        // model's four wheels in the main heap (FUN_003C8618 frees them only for a model marked as loaded) until that is
        // full too. Here the model stays, on the list of all the other loaded models (+0xCC), where FUN_003C9F10 unloads
        // it when it is unused and room is needed; the traffic keeps choosing among the 20.
        constexpr uint32_t kVehicleModelLoaded = 0x003C8CD8u;
        constexpr uint32_t kVehicleSlots = 20u, kModelInfoPtrs = 0x00486518u;
        constexpr uint32_t kKept = 0x83u; // entry flags (+0xD): asked for by a script or the game; not on the list
        PS2Runtime::RecompiledFunction g_originalVehicleLoaded = nullptr;
        std::atomic<uint32_t> g_unlisted{0};

        PS2_GUEST_CC void vehicleModelLoaded(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t streaming = GPR_U32(ctx, 4), model = GPR_U32(ctx, 5), entries = rd32(rdram, streaming + 0xC8u);
            auto flags = [&](uint32_t id) { return rdram[(entries + id * 24u + 0xDu) & PS2_RAM_MASK]; };
            bool room = false;
            for (uint32_t i = 0; i < kVehicleSlots && !room; ++i)
            {
                const uint32_t id = rd32(rdram, streaming + 0x20u + 4u * i);
                if (id == 0xFFFFFFFFu)
                    room = true;
                else if (!(flags(id) & kKept)) // unused: the original replaces it
                    room = (rd32(rdram, rd32(rdram, rd32(rdram, kModelInfoPtrs) + 4u * id) + 0x1Cu) & 0xFFFFu) == 0u;
            }
            if (room)
                return g_originalVehicleLoaded(rdram, ctx, runtime);
            const uint32_t entry = entries + model * 24u, head = streaming + 0xCCu;
            if (!(flags(model) & kKept) && !rd32(rdram, entry + 4u)) // as FUN_003C72A8 does for every other model
            {
                const uint32_t last = rd32(rdram, head + 8u);
                wr32(rdram, entry + 4u, head);
                wr32(rdram, entry + 8u, last);
                wr32(rdram, last + 4u, entry);
                wr32(rdram, head + 8u, entry);
            }
            if (g_unlisted.fetch_add(1, std::memory_order_relaxed) == 0)
                std::fprintf(stderr, "[memory] all %u vehicle models are in use: model %u loaded beside them\n", kVehicleSlots, model);
            SET_GPR_U64(ctx, 2, 1u);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // The main heap full: FUN_0021C468(heap, bytes) removes peds and cars the player does not see and tries again. It
        // passes its loop counter as a pool handle (slot << 8 | the slot's flag byte), so it only ever looks at slot 0,
        // where the counter equals the flag byte. A free slot's byte has bit 7: the PS2's 70 peds and 40 cars never count
        // that far, the port's 240 and 140 do. It then deleted the dead ped of slot 0 once more, whose destructor (by then
        // the base class's) gives the address back to the heap - slot 0's is the pool's own: every ped's memory was handed
        // out again. Counters past 127 find nothing here, as on the PS2.
        constexpr uint32_t kHeapFull = 0x0021C468u, kPedAt = 0x00471788u, kCarAt = 0x004717D0u;
        constexpr uint32_t kPedAtReturn = 0x0021C4D8u, kCarAtReturn = 0x0021C548u;
        PS2Runtime::RecompiledFunction g_originalHeapFull = nullptr, g_originalPedAt = nullptr, g_originalCarAt = nullptr;

        bool pastPool(R5900Context *ctx, uint32_t caller)
        {
            if (GPR_U32(ctx, 31) != caller || GPR_U32(ctx, 5) < 0x80u)
                return false;
            SET_GPR_U64(ctx, 2, 0u);
            ctx->pc = caller;
            return true;
        }
        PS2_GUEST_CC void pedAt(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!pastPool(ctx, kPedAtReturn))
                g_originalPedAt(rdram, ctx, runtime);
        }
        PS2_GUEST_CC void carAt(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!pastPool(ctx, kCarAtReturn))
                g_originalCarAt(rdram, ctx, runtime);
        }
        std::atomic<uint32_t> g_hiddenFreeList{0};
        PS2_GUEST_CC void heapFull(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (const uint32_t list = g_hiddenFreeList.exchange(0u)) // `memstate full`: the callback's own second try succeeds
                wr32(rdram, kMainHeap + 8u, list);
            static uint32_t times = 0;
            if (times++ < 8u)
                std::fprintf(stderr, "[memory] the main heap is full: %u bytes asked for, %u of %u KB in use\n", GPR_U32(ctx, 5),
                             rd32(rdram, kMainHeap + 0x14u) / 1024u, rd32(rdram, kMainHeap) / 1024u);
            g_originalHeapFull(rdram, ctx, runtime);
        }

        void installLimits(PS2Runtime &runtime)
        {
            vcs_hook::replace(runtime, kHeapFull, &heapFull, g_originalHeapFull, "memory");
            const char *env = std::getenv("VCS_STREAM_LIMITS");
            if (env && env[0] == '0')
                return;
            vcs_hook::replace(runtime, kVehicleModelLoaded, &vehicleModelLoaded, g_originalVehicleLoaded, "memory");
            vcs_hook::replace(runtime, kPedAt, &pedAt, g_originalPedAt, "memory");
            vcs_hook::replace(runtime, kCarAt, &carAt, g_originalCarAt, "memory");
        }
    }

    uint32_t extendedUsedEnd() { return g_end.load(std::memory_order_relaxed); }

    uint8_t *guestRam() noexcept { return g_guestRamPub.load(std::memory_order_acquire); }

    int streamingMegabytes() { return g_megabytes.load(std::memory_order_relaxed); }

    void registerSettings()
    {
        using settings::Type;
        settings::Spec s;
        s.key = "memory.streaming";
        s.page = "Game";
        s.section = "Memory";
        s.label = "Streaming memory";
        s.help = "Room for the models and textures the game streams from the disc (cars, people, props, weapons). The PS2 "
                 "has 5.4 MB; more keeps more of them loaded (more different cars in traffic) and leaves room for large mods "
                 "(PC car mods). The city's buildings stream on their own. From the next start.";
        s.type = Type::Choice;
        s.choices = {{"PS2 (5.4 MB)", 0}, {"12 MB", 12}, {"20 MB", 20}, {"30 MB (Recommended)", 30}};
        s.defaultValue = 30;
        s.apply = settings::Apply::Restart;
        s.env = "VCS_STREAMING_MB";
        s.onChange = [](int v) { g_megabytes.store(std::max(0, v), std::memory_order_relaxed); };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        g_guestRamPub.store(runtime.memory().getRDRAM(), std::memory_order_release);
        installLimits(runtime);
        g_original = runtime.lookupFunction(kBuildStreamingHeap);
        if (!g_original)
        {
            std::fprintf(stderr, "[memory] FUN_%08X not found: the streaming heap stays the game's\n", kBuildStreamingHeap);
            return;
        }
        runtime.replaceFunction(kBuildStreamingHeap, &buildStreamingHeap);
        if ((g_originalRemove = runtime.lookupFunction(kRemoveLeastUsed)))
            runtime.replaceFunction(kRemoveLeastUsed, &removeLeastUsed);
        if ((g_originalBuild = runtime.lookupFunction(kBuildHeap)))
            runtime.replaceFunction(kBuildHeap, &buildHeap);
        if ((g_originalBeginHalf = runtime.lookupFunction(kBeginPacketHalf)))
            runtime.replaceFunction(kBeginPacketHalf, &beginPacketHalf);
        if ((g_originalKickChain = runtime.lookupFunction(kKickChain)))
            runtime.replaceFunction(kKickChain, &kickPacketChain);
        if (!std::getenv("VCS_TRACE_PACKETS") && (g_originalPacketUsed = runtime.lookupFunction(kPacketUsed)))
            runtime.replaceFunction(kPacketUsed, &packetUsedHook);
        if ((g_originalPacketRoom = runtime.lookupFunction(kPacketRoom)))
            runtime.replaceFunction(kPacketRoom, &packetRoomHook);
        // memstate -> ok streaming=<base>,<size>,<in use> main=<size>,<in use> cap_skips=<n> (bytes; heap +0xC first block,
        // +0 size, +0x14 used; n: the 51-cap's unloads skipped), unlisted=<n>: vehicle models loaded beside the 20.
        // memstate full: the main heap is full for the next thing asked of it (its list of free blocks hidden until heapFull)
        ps2control::addCommand("memstate", [](const std::string &args, ps2control::Reply reply) {
            if (!g_rdram)
                return reply("error the heaps are not built yet");
            if (args.find("full") != std::string::npos && !g_hiddenFreeList.load())
            {
                g_hiddenFreeList.store(rd32(g_rdram, kMainHeap + 8u));
                wr32(g_rdram, kMainHeap + 8u, 0u);
            }
            char text[224];
            std::snprintf(text, sizeof(text), "ok streaming=0x%08x,%u,%u main=%u,%u cap_skips=%llu unlisted=%u", rd32(g_rdram, kStreamingHeap + 0xCu),
                          rd32(g_rdram, kStreamingHeap), rd32(g_rdram, kStreamingHeap + 0x14u), rd32(g_rdram, kMainHeap),
                          rd32(g_rdram, kMainHeap + 0x14u), static_cast<unsigned long long>(g_capSkips.load()), g_unlisted.load());
            reply(text);
        });
    }
}
