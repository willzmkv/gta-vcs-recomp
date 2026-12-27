// [vcs][sa] Dynamic post-boot GTA3PS2.IMG streaming-table relocation implementation (Master Plan Task 5.5).
#include "mods/vcs_imgmove.h"

#include "runtime/ps2_control.h"
#include "runtime/ps2_memory.h"
#include "util/env.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

namespace vcs::imgmove
{
    namespace
    {
        constexpr uint32_t kFileTable = 0x5038A8u;
        constexpr uint32_t kFileCount = 0x486E8Cu;
        constexpr uint32_t kOpenFiles = 0x5058A8u;
        constexpr uint32_t kOpenFileCount = 64u;
        constexpr uint32_t kStreaming = 0x489FF8u;
        constexpr uint32_t kResources = 8482u;
        constexpr uint32_t kInfoStride = 0x18u;
        constexpr uint32_t kInfoState = 0x0Cu;
        constexpr uint32_t kInfoOffset = 0x10u;
        constexpr uint32_t kInfoSectors = 0x14u;

        struct Batch
        {
            std::vector<Move> moves;
            uint32_t imgLsn = 0;
            uint32_t newArchiveBytes = 0;
        };

        std::mutex g_mutex;
        std::deque<Batch> g_pending;
        std::atomic<uint64_t> g_queued{0};
        std::atomic<uint64_t> g_applied{0};
        std::atomic<uint64_t> g_patched{0};
        std::atomic<uint64_t> g_waits{0};

        uint32_t rd32(const uint8_t *rdram, uint32_t addr)
        {
            uint32_t v = 0;
            std::memcpy(&v, rdram + (addr & (PS2_RAM_MASK & ~3u)), 4);
            return v;
        }

        void wr32(uint8_t *rdram, uint32_t addr, uint32_t v)
        {
            std::memcpy(rdram + (addr & (PS2_RAM_MASK & ~3u)), &v, 4);
        }
    } // namespace

    bool enabled() { return vcs_env::defaultOn("VCS_IMGMOVE"); }

    bool isStateSafeToMove(uint8_t loadState) noexcept
    {
        // VCS CStreamingInfo load state: 0=not loaded, 1=loaded, 2=requested, 3=reading, 4=finishing.
        return loadState != 3u && loadState != 4u;
    }

    bool applyBatchToTable(uint8_t *streamingTable, uint32_t resourceCount, const std::vector<Move> &moves)
    {
        if (!streamingTable || moves.empty())
            return true;
        // Phase 1: check every entry in the batch before writing anything (all-or-nothing atomicity).
        for (const Move &m : moves)
        {
            if (m.resourceIndex >= resourceCount)
                continue;
            const uint8_t st = streamingTable[m.resourceIndex * kInfoStride + kInfoState];
            if (!isStateSafeToMove(st))
                return false;
        }
        // Phase 2: commit all offset/sector updates.
        for (const Move &m : moves)
        {
            if (m.resourceIndex >= resourceCount)
                continue;
            uint8_t *rec = streamingTable + m.resourceIndex * kInfoStride;
            std::memcpy(rec + kInfoOffset, &m.newOffsetSectors, 4);
            std::memcpy(rec + kInfoSectors, &m.newSectorCount, 4);
        }
        return true;
    }

    void queueMoves(std::vector<Move> moves, uint32_t imgLsn, uint32_t newArchiveBytes)
    {
        if (moves.empty() || !enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_pending.push_back(Batch{std::move(moves), imgLsn, newArchiveBytes});
        g_queued.fetch_add(1u, std::memory_order_relaxed);
    }

    void pumpOnGameThread(uint8_t *rdram)
    {
        if (!rdram || !enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_pending.empty())
            return;

        const uint32_t streamingOwner = rd32(rdram, kStreaming);
        const uint32_t streamingAddr = streamingOwner ? rd32(rdram, streamingOwner + 200u) : 0u;
        const uint32_t fileCount = rd32(rdram, kFileCount);
        if (!streamingAddr || streamingAddr >= PS2_RAM_SIZE - kResources * kInfoStride)
            return;

        uint8_t *table = rdram + (streamingAddr & PS2_RAM_MASK);
        while (!g_pending.empty())
        {
            const Batch &b = g_pending.front();
            if (!applyBatchToTable(table, kResources, b.moves))
            {
                g_waits.fetch_add(1u, std::memory_order_relaxed);
                break; // keep order; retry next frame
            }
            if (b.imgLsn != 0u && b.newArchiveBytes != 0u && fileCount > 0u && fileCount <= 4096u)
            {
                for (uint32_t i = 0; i < fileCount; ++i)
                    if (rd32(rdram, kFileTable + i * 16u + 8u) == b.imgLsn)
                        wr32(rdram, kFileTable + i * 16u + 12u, b.newArchiveBytes);
                for (uint32_t i = 0; i < kOpenFileCount; ++i)
                    if (rd32(rdram, kOpenFiles + i * 0x14u + 4u) == b.imgLsn)
                        wr32(rdram, kOpenFiles + i * 0x14u + 8u, b.newArchiveBytes);
            }
            g_patched.fetch_add(b.moves.size(), std::memory_order_relaxed);
            g_applied.fetch_add(1u, std::memory_order_relaxed);
            std::fprintf(stderr, "[imgmove] applied %zu streaming relocation(s) safely on game thread\n", b.moves.size());
            g_pending.pop_front();
        }
    }

    void installControlCommand()
    {
        ps2control::addCommand("imgmove", [](const std::string &, ps2control::Reply reply) {
            const Stats s = stats();
            char buf[200];
            std::snprintf(buf, sizeof(buf), "ok enabled=%d queued=%llu applied=%llu patched=%llu waits=%llu waiting=%zu",
                          s.enabled ? 1 : 0, static_cast<unsigned long long>(s.batchesQueued),
                          static_cast<unsigned long long>(s.batchesApplied), static_cast<unsigned long long>(s.entriesPatched),
                          static_cast<unsigned long long>(s.deferredWaits), s.waitingBatches);
            reply(buf);
        });
    }

    void resetForTests()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_pending.clear();
        g_queued = 0;
        g_applied = 0;
        g_patched = 0;
        g_waits = 0;
    }

    Stats stats()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return Stats{enabled(), g_queued.load(std::memory_order_relaxed), g_applied.load(std::memory_order_relaxed),
                     g_patched.load(std::memory_order_relaxed), g_waits.load(std::memory_order_relaxed), g_pending.size()};
    }
} // namespace vcs::imgmove
