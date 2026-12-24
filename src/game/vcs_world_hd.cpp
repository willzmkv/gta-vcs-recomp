// HD World Further (FORK.md T2): extend the detailed city radius beyond ~260m (3x3 cells).
// The game streams 3x3 hex cells of high-detail geometry around the camera; low-detail covers the whole map.
// This hooks the area chooser and sector list to request/draw more cells in detail.
#include "game/vcs_world_hd.h"
#include "game/vcs_hud.h"

#include "game/vcs_memory.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace vcs::world_hd
{
        // Level object structure (from game-internals.md 9h and decompiled code):
        // +0x248: current area (being drawn)
        // +0x250: next area (chosen ahead of camera)
        // +0x258: another area
        // +0x25C: another area
        // +0x260: focus position pointer (for FUN_0023C188)
        // +0x264: cross-fade timer
        // +0x268: flags
        // +0x26C: streaming state
        // +0x270: stream priority
        // +0x278: CDVD file handle
        // +0x27C: CDVD request ID
        // +0x280: buffer cursor
        // +0x284: buffer state
        // +0x288: buffer pointer
        // +0x28C: buffer piece index
        // +0x290: buffer piece count
        // +0x294: piece queue (8 entries)
        // +0x414: piece queue count
        // Each area: +0x20 sector list pointer, +0x8 grid x, +0xC grid y, +0x14 radius?, +0x18 loaded flag, +0x1C piece count

constexpr uint32_t kLevelPtr = 0x0048F4F8u;       // * -> level object (0x750340)
        constexpr uint32_t kChooseArea = 0x0023C820u;      // FUN_0023C820: chooses next area
        constexpr uint32_t kSwapArea = 0x0023D740u;        // FUN_0023D740: swaps current/next
        constexpr uint32_t kFocusPos = 0x0023C188u;        // FUN_0023C188: computes focus grid from world pos
        constexpr uint32_t kRequestArea = 0x002415B0u;     // FUN_002415B0: requests area by grid coords
        constexpr uint32_t kReadPiece = 0x002417D0u;       // FUN_002417D0: reads area piece async
        constexpr uint32_t kPieceDone = 0x00241278u;       // FUN_00241278: piece done callback
        constexpr uint32_t kWorldDraw = 0x0023E748u;       // FUN_0023E748: world draw (sector list walk)
        constexpr uint32_t kFrameCounter = 0x004CD124u;    // CTimer::m_FrameCounter
        constexpr uint32_t kCameraPos = 0x006F4500u;       // TheCamera position (matrix +0x30)
        constexpr uint32_t kCameraFront = 0x006F44E0u;     // TheCamera forward vector
        constexpr uint32_t kTimeStep = 0x004CD110u;        // CTimer::ms_fTimeStep
        constexpr uint32_t kPlayerVel = 0x004E4910u;       // player vehicle pointer
        constexpr uint32_t kPlayerPed = 0x004E4910u;       // CWorld::Players[0].m_pPed

        // Player vehicle velocity offset (from decompiled FUN_0023C820: DAT_006f44e0 * 50.0 * 150.0)
        // Actually: fStack_6c = fStack_5c * 150.0 where fStack_5c comes from FUN_0024A060 (player vehicle)
        constexpr uint32_t kVehicleVel = 0x140u;           // vehicle +0x140 = velocity vector

        // Settings
        std::atomic<int> g_hdRadius{0};         // 0 = original (3x3), 1..100 = extra rings
        std::atomic<int> g_hdFocusAhead{50};    // metres ahead of camera for focus (default 50)
        std::atomic<int> g_hdFocusVelocity{150};// velocity multiplier (default 150)

        // Original function pointers
        PS2Runtime::RecompiledFunction g_origChooseArea = nullptr;
        PS2Runtime::RecompiledFunction g_origSwapArea = nullptr;
        PS2Runtime::RecompiledFunction g_origWorldDraw = nullptr;

        

        // HD state
        std::atomic<uint32_t> g_hdAreaCount{0};   // number of active HD areas
        uint32_t g_hdAreaSlots[16] = {};          // additional area slot pointers
        constexpr uint32_t kMaxHDAreas = 12;      // 3 original + 12 extra = 15 max

        // HD area request queue (thread-safe)
        struct HdAreaRequest {
            int gx = 0, gy = 0;           // grid coordinates
            uint32_t slotPtr = 0;         // HD area slot to load into
            uint32_t frameRequested = 0;  // frame when requested
            uint8_t state = 0;            // 0=pending, 1=loading, 2=loaded, 3=failed
        };

        std::mutex g_hdQueueMutex;
        std::deque<HdAreaRequest> g_hdRequestQueue;
        std::atomic<int> g_hdLoadingCount{0};
        constexpr int kMaxConcurrentHdLoads = 2;

        uint8_t *g_rdram = nullptr;

        float rdf(uint32_t addr)
        {
            float f;
            std::memcpy(&f, g_rdram + (addr & PS2_RAM_MASK), 4);
            return f;
        }
        uint32_t rd32(uint32_t addr)
        {
            uint32_t v;
            std::memcpy(&v, g_rdram + (addr & PS2_RAM_MASK), 4);
            return v;
        }
        void wr32(uint32_t addr, uint32_t v)
        {
            std::memcpy(g_rdram + (addr & PS2_RAM_MASK), &v, 4);
        }
        void wrf(uint32_t addr, float f)
        {
            std::memcpy(g_rdram + (addr & PS2_RAM_MASK), &f, 4);
        }

        // Convert world position to hex grid coordinates (from FUN_0023C188)
        void worldToGrid(float x, float y, int &gx, int &gy)
        {
            gy = static_cast<int>((y + 2000.0f) * 0.009237875f); // 1/108.25
            gx = static_cast<int>((x + 2400.0f) * 0.008f + (gy & 1) * 0.5f); // 1/125, hex offset
        }

        // Convert grid to world origin (from FUN_00241F00)
        void gridToWorld(int gx, int gy, float &ox, float &oy)
        {
            ox = (gx + 0.5f - (gy & 1) * 0.5f) * 125.0f - 2400.0f;
            oy = (gy + 0.5f) * 108.25f - 2000.0f;
        }

        // Check if an area slot is valid and loaded
        bool isAreaLoaded(uint32_t area)
        {
            if (!area)
                return false;
            return rd32(area + 0x18u) != 0; // loaded flag at +0x18
        }

        // Initialize HD area slots from the level's buffer pool
        void initHDAreaSlots(uint8_t *rdram)
        {
            const uint32_t level = rd32(kLevelPtr);
            if (!level)
                return;

            // The level has buffers at 0xCB7A80..0x112A660 for area pieces
            // Area slots are 0xA0 bytes at level+0x2C
            // We can allocate more from the same pool
            // For now, use the existing +0x25C, +0x260, etc. as HD slots
            // (The game uses +0x248, +0x250, +0x258, +0x25C for 4 areas)

            g_hdAreaSlots[0] = level + 0x25Cu; // 4th area slot
            g_hdAreaSlots[1] = level + 0x260u; // 5th
            g_hdAreaSlots[2] = level + 0x264u; // 6th
            g_hdAreaSlots[3] = level + 0x268u; // 7th
            g_hdAreaSlots[4] = level + 0x26Cu; // 8th
            g_hdAreaSlots[5] = level + 0x270u; // 9th
            g_hdAreaSlots[6] = level + 0x274u; // 10th
            g_hdAreaSlots[7] = level + 0x278u; // 11th
            g_hdAreaSlots[8] = level + 0x27Cu; // 12th
            g_hdAreaSlots[9] = level + 0x280u; // 13th
            g_hdAreaSlots[10] = level + 0x284u; // 14th
            g_hdAreaSlots[11] = level + 0x288u; // 15th
g_hdAreaCount.store(12, std::memory_order_relaxed);
    }

    // Helper to set a 32-bit register value
    inline void setRegU32(R5900Context *ctx, int reg, uint32_t value)
    {
        ctx->r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    // Async worker: processes HD request queue, calls RequestArea
    void processHdRequestQueue(uint8_t *rdram, PS2Runtime *runtime)
    {
        if (g_hdLoadingCount.load(std::memory_order_relaxed) >= kMaxConcurrentHdLoads)
            return;

        std::vector<HdAreaRequest*> toProcess;
        {
            std::lock_guard<std::mutex> lock(g_hdQueueMutex);
            for (auto &req : g_hdRequestQueue) {
                if (req.state == 0 && g_hdLoadingCount.load() < kMaxConcurrentHdLoads) {
                    req.state = 1; // loading
                    toProcess.push_back(&req);
                    ++g_hdLoadingCount;
                }
            }
        }

        for (auto req : toProcess) {
            const uint32_t level = rd32(kLevelPtr);
            if (!level) {
                req->state = 3; // failed
                --g_hdLoadingCount;
                continue;
            }

            // Call RequestArea via runtime's function table
            static PS2Runtime::RecompiledFunction s_requestAreaFunc = nullptr;
            if (!s_requestAreaFunc) {
                s_requestAreaFunc = runtime->lookupFunction(0x002415B0u);
            }
            if (s_requestAreaFunc) {
                // Create minimal context for the call
                R5900Context ctx{};
                setRegU32(&ctx, 4, level);                    // $a0
                setRegU32(&ctx, 5, static_cast<uint32_t>(req->gx)); // $a1
                setRegU32(&ctx, 6, static_cast<uint32_t>(req->gy)); // $a2
                ctx.pc = 0x002415B0u;                         // RequestArea entry

                s_requestAreaFunc(rdram, &ctx, runtime);
                uint32_t result = getRegU32(&ctx, 2);         // $v0
                req->state = (result != 0) ? 2 : 3;           // loaded or failed
            } else {
                req->state = 3; // failed
            }
            --g_hdLoadingCount;
        }
    }

    // HD worker thread
    std::atomic<bool> g_hdWorkerRunning{false};
    std::atomic<bool> g_hdWorkerReady{false};
    std::thread g_hdWorkerThread;

    void startHdWorker(PS2Runtime *runtime)
    {
        if (g_hdWorkerRunning.exchange(true))
            return;

        g_hdWorkerThread = std::thread([runtime]() {
            // Delay worker startup to avoid interfering with game initialization
            std::this_thread::sleep_for(std::chrono::seconds(5));
            const auto interval = std::chrono::milliseconds(16); // ~60 Hz
            while (g_hdWorkerRunning.load()) {
                uint8_t *rdram = runtime->memory().getRDRAM();
                if (rdram && g_hdWorkerReady.load()) {
                    processHdRequestQueue(rdram, runtime);
                }
                std::this_thread::sleep_for(interval);
            }
        });
    }

    void stopHdWorker()
    {
        if (!g_hdWorkerRunning.exchange(false))
            return;
        if (g_hdWorkerThread.joinable())
            g_hdWorkerThread.join();
    }

    bool ensureInitialized(uint8_t *rdram)
        {
            if (g_hdAreaCount.load(std::memory_order_relaxed) > 0)
                return true;
            const uint32_t level = rd32(kLevelPtr);
            if (!level)
                return false;
            // Check if level areas are initialized (current area has grid coords)
            const uint32_t curArea = rd32(level + 0x248u);
            if (!curArea || !rd32(curArea + 8u))
                return false;
            initHDAreaSlots(rdram);
            return true;
        }

        // Hook: FUN_0023C820 - Choose next area
        // Original: chooses one area 50m ahead + 150x velocity
        // HD: also requests additional areas in a larger radius around the focus
        PS2_GUEST_CC void chooseAreaHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;

            // Run original first (it sets up current/next/another)
            g_origChooseArea(rdram, ctx, runtime);

            const int hdRadius = g_hdRadius.load(std::memory_order_relaxed);
            if (hdRadius <= 0)
                return;

            // Only enqueue HD area requests after game is fully initialized (skip first 60 frames)
            static std::atomic<int> s_chooseAreaFrameCount{0};
            int frame = s_chooseAreaFrameCount.fetch_add(1, std::memory_order_relaxed);
            if (frame < 60)
                return;

            if (!ensureInitialized(rdram))
                return; // level not ready yet

            const uint32_t level = rd32(kLevelPtr);
            if (!level)
                return;

            // Get camera position and forward
            const float camX = rdf(kCameraPos);
            const float camY = rdf(kCameraPos + 4u);
            const float camZ = rdf(kCameraPos + 8u);
            const float fwdX = rdf(kCameraFront);
            const float fwdY = rdf(kCameraFront + 4u);

            // Get player velocity for focus ahead calculation
            const uint32_t playerVeh = rd32(kPlayerVel);
            float velX = 0.0f, velY = 0.0f;
            if (playerVeh >= 0x00010000u && playerVeh < 0x02000000u)
            {
                velX = rdf(playerVeh + kVehicleVel);
                velY = rdf(playerVeh + kVehicleVel + 4u);
            }

            // Focus position: camera + focusAhead * forward + focusVelocity * velocity
            const float focusAhead = static_cast<float>(g_hdFocusAhead.load(std::memory_order_relaxed));
            const float focusVel = static_cast<float>(g_hdFocusVelocity.load(std::memory_order_relaxed));
            const float focusX = camX + fwdX * focusAhead + velX * focusVel;
            const float focusY = camY + fwdY * focusAhead + velY * focusVel;

            // Convert focus to grid
            int focusGX, focusGY;
            worldToGrid(focusX, focusY, focusGX, focusGY);

            // Current area grid (from level+0x248)
            const uint32_t curArea = rd32(level + 0x248u);
            const int curGX = static_cast<int32_t>(rd32(curArea + 8u));
            const int curGY = static_cast<int32_t>(rd32(curArea + 0xCu));

            // Request additional areas in rings around focus
            // Ring 0: focus cell (already handled by original as "next")
            // Ring 1: 6 neighbors, Ring 2: 12 neighbors, etc.
            int slotIdx = 0;
            for (int ring = 1; ring <= hdRadius; ++ring)
            {
                // Hex ring traversal
                int gx = focusGX - ring;
                int gy = focusGY;
                for (int side = 0; side < 6; ++side)
                {
                    int steps = (side == 0) ? ring : ring;
                    int dirGX[6] = {1, 1, 0, -1, -1, 0};
                    int dirGY[6] = {0, 1, 1, 0, -1, -1};
                    // Adjust for hex grid: even rows shift right
                    for (int s = 0; s < steps; ++s)
                    {
                        // Skip the focus cell itself (ring 0)
                        if (ring == 1 && s == 0 && side == 0)
                        {
                            gx += dirGX[side];
                            gy += dirGY[side];
                            continue;
                        }

                        // Check if this cell is already covered by existing areas
                        bool covered = false;
                        uint32_t checkAreas[3] = {
                            rd32(level + 0x248u), // current
                            rd32(level + 0x250u), // next
                            rd32(level + 0x258u)  // another
                        };
                        for (uint32_t a : checkAreas)
                        {
                            if (a && rd32(a + 8u) == static_cast<uint32_t>(gx) && rd32(a + 0xCu) == static_cast<uint32_t>(gy))
                            {
                                covered = true;
                                break;
                            }
                        }
                        // Also check HD slots
                        for (int i = 0; i < static_cast<int>(g_hdAreaCount.load()); ++i)
                        {
                            uint32_t a = g_hdAreaSlots[i];
                            if (a && rd32(a + 8u) == static_cast<uint32_t>(gx) && rd32(a + 0xCu) == static_cast<uint32_t>(gy))
                            {
                                covered = true;
                                break;
                            }
                        }

                        if (!covered && slotIdx < kMaxHDAreas)
                        {
                            // Enqueue HD area request for async processing
                            {
                                std::lock_guard<std::mutex> lock(g_hdQueueMutex);
                                g_hdRequestQueue.push_back({
                                    gx, gy,
                                    g_hdAreaSlots[slotIdx],
                                    static_cast<uint32_t>(rd32(kFrameCounter)),
                                    0 // pending
                                });
                            }
                            ++slotIdx;
                        }

                        gx += dirGX[side];
                        gy += dirGY[side];
                    }
                }
            }
        }

        // Hook: FUN_0023D740 - Swap area
        // Original: swaps current and next when camera nears next
        // HD: also manage HD area slots
        PS2_GUEST_CC void swapAreaHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            g_origSwapArea(rdram, ctx, runtime);

            const int hdRadius = g_hdRadius.load(std::memory_order_relaxed);
            if (hdRadius <= 0)
                return;

            if (!ensureInitialized(rdram))
                return;
        }

        // Hook: FUN_0023E748 - World draw
        // Original: walks sector list from current area (+0x248)
        // HD: merge HD sector lists into current area before original walk
        PS2_GUEST_CC void worldDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;

            const int hdRadius = g_hdRadius.load(std::memory_order_relaxed);
            if (hdRadius <= 0)
            {
                g_origWorldDraw(rdram, ctx, runtime);
                return;
            }

            const uint32_t level = rd32(kLevelPtr);
            if (!level)
            {
                g_origWorldDraw(rdram, ctx, runtime);
                return;
            }

            // Only activate HD world merging after game is fully initialized (skip first 10800 frames = ~3 minutes)
            static std::atomic<int> s_frameCount{0};
            int frame = s_frameCount.fetch_add(1, std::memory_order_relaxed);
            if (frame < 10800)
            {
                g_origWorldDraw(rdram, ctx, runtime);
                return;
            }
            if (frame == 10800)
            {
                g_hdWorkerReady.store(true, std::memory_order_relaxed);
            }

            // Only run HD world merging when in gameplay (not in menu or loading screen)
            if (vcs::isInMenu() || vcs::isInLoading())
            {
                g_origWorldDraw(rdram, ctx, runtime);
                return;
            }

            // Only run HD world merging when player ped exists (fully in gameplay)
            const uint32_t playerPed = rd32(kPlayerPed);
            if (!playerPed)
            {
                g_origWorldDraw(rdram, ctx, runtime);
                return;
            }

            // Check player ped state - only proceed if in valid gameplay state
            const uint32_t pedState = rd32(playerPed + 0x8C4u); // CPed::m_nPedState
            if (pedState == 0 || pedState == 0x37 || pedState == 0x39 || pedState == 0x3A) // idle, driving, etc. - not valid gameplay
            {
                g_origWorldDraw(rdram, ctx, runtime);
                return;
            }

            if (!ensureInitialized(rdram))
            {
                g_origWorldDraw(rdram, ctx, runtime);
                return;
            }

            // Merge HD sector lists into current area's sector list BEFORE original walk
            const uint32_t curArea = rd32(level + 0x248u);
            uint32_t origSectorListHead = 0;
            uint32_t origBigBuildingListHead = 0;
            if (curArea)
            {
                // Save original sector list head for potential restoration
                origSectorListHead = rd32(curArea + 0x20u);
                origBigBuildingListHead = rd32(curArea + 0x24u);

                // Find tail of current sector list
                uint32_t tail = origSectorListHead;
                if (tail)
                {
                    while (true)
                    {
                        uint32_t next = rd32(tail + 0x4Cu); // next sector pointer at +0x4C
                        if (!next)
                            break;
                        tail = next;
                    }

                    // Append HD sector lists to tail
                    for (int i = 0; i < static_cast<int>(g_hdAreaCount.load()); ++i)
                    {
                        uint32_t area = g_hdAreaSlots[i];
                        if (area && isAreaLoaded(area))
                        {
                            uint32_t hdSectorList = rd32(area + 0x20u);
                            if (hdSectorList)
                            {
                                if (!tail)
                                {
                                    // No existing list, make HD list the head
                                    wr32(curArea + 0x20u, hdSectorList);
                                }
                                else
                                {
                                    // Link tail to HD list
                                    wr32(tail + 0x4Cu, hdSectorList);
                                }
                                // Find new tail (end of HD list)
                                uint32_t newTail = hdSectorList;
                                while (true)
                                {
                                    uint32_t next = rd32(newTail + 0x4Cu);
                                    if (!next)
                                        break;
                                    newTail = next;
                                }
                                tail = newTail;
                            }

// Also merge big building lists
                            uint32_t hdBigBuildingList = rd32(area + 0x24u);
                            if (hdBigBuildingList)
                            {
                                if (!origBigBuildingListHead)
                                {
                                    wr32(curArea + 0x24u, hdBigBuildingList);
                                }
                                else
                                {
                                    // Find tail of big building list and append
                                    uint32_t bbTail = origBigBuildingListHead;
                                    while (true)
                                    {
                                        uint32_t next = rd32(bbTail + 0x4Cu);
                                        if (!next)
                                            break;
                                        bbTail = next;
}
                        }
                    }
                }
            }
        }

            // Run original draw (walks merged sector list)
            g_origWorldDraw(rdram, ctx, runtime);

            // Restore original sector list pointers (optional, per-frame anyway)
            if (curArea)
            {
                wr32(curArea + 0x20u, origSectorListHead);
                wr32(curArea + 0x24u, origBigBuildingListHead);
            }
        }

    }

    void registerSettings()
    {
        settings::Spec s;
        s.key = "world.hd_radius";
        s.page = "Graphics";
        s.section = "Distance and population (experimental)";
        s.label = "HD world distance";
        s.help = "How many extra rings of high-detail cells to stream around the camera. "
                 "0 = original (~260m / 3x3 cells), 1 = +1 ring (~400m), 2 = +2 rings (~550m), etc. "
                 "Costs memory and streaming bandwidth.";
        s.type = settings::Type::Integer;
        s.min = 0;
        s.max = 6;
        s.format = "%d";
        s.defaultValue = 0;
        s.env = "VCS_HD_RADIUS";
        s.onChange = [](int v) { g_hdRadius.store(std::clamp(v, 0, 6), std::memory_order_relaxed); };
        settings::add(s);

        s = {};
        s.key = "world.hd_focus_ahead";
        s.page = "Graphics";
        s.section = "Distance and population (experimental)";
        s.label = "HD focus ahead";
        s.help = "Metres ahead of the camera to center the HD detail region (default 50).";
        s.type = settings::Type::Integer;
        s.min = 0;
        s.max = 500;
        s.format = "%d";
        s.defaultValue = 50;
        s.env = "VCS_HD_FOCUS_AHEAD";
        s.onChange = [](int v) { g_hdFocusAhead.store(std::clamp(v, 0, 500), std::memory_order_relaxed); };
        settings::add(s);

        s = {};
        s.key = "world.hd_focus_velocity";
        s.page = "Graphics";
        s.section = "Distance and population (experimental)";
        s.label = "HD focus velocity factor";
        s.help = "How much the player's velocity moves the HD focus ahead (default 150).";
        s.type = settings::Type::Integer;
        s.min = 0;
        s.max = 500;
        s.format = "%d";
        s.defaultValue = 150;
        s.env = "VCS_HD_FOCUS_VELOCITY";
        s.onChange = [](int v) { g_hdFocusVelocity.store(std::clamp(v, 0, 500), std::memory_order_relaxed); };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        // initHDAreaSlots is called lazily on first hook invocation

        if ((g_origChooseArea = runtime.lookupFunction(kChooseArea)))
            runtime.replaceFunction(kChooseArea, &chooseAreaHook);

        if ((g_origSwapArea = runtime.lookupFunction(kSwapArea)))
            runtime.replaceFunction(kSwapArea, &swapAreaHook);

        if ((g_origWorldDraw = runtime.lookupFunction(kWorldDraw)))
            runtime.replaceFunction(kWorldDraw, &worldDrawHook);

        // Start HD async worker thread
        startHdWorker(&runtime);

        // Debug command
        ps2control::addCommand("hdworld", [](const std::string &args, ps2control::Reply reply) {
            if (args.empty())
            {
                char buf[256];
                size_t queueSize = 0, loading = 0, loaded = 0, failed = 0;
                {
                    std::lock_guard<std::mutex> lock(g_hdQueueMutex);
                    queueSize = g_hdRequestQueue.size();
                    for (const auto &req : g_hdRequestQueue) {
                        if (req.state == 1) ++loading;
                        else if (req.state == 2) ++loaded;
                        else if (req.state == 3) ++failed;
                    }
                }
                std::snprintf(buf, sizeof(buf),
                    "hdworld: radius=%d focus_ahead=%d focus_vel=%d areas=%u queue=%zu loading=%zu loaded=%zu failed=%zu",
                    g_hdRadius.load(), g_hdFocusAhead.load(), g_hdFocusVelocity.load(),
                    g_hdAreaCount.load(), queueSize, loading, loaded, failed);
                reply(buf);
                return;
            }
            // parse args like "radius=2 focus_ahead=100"
            int r = g_hdRadius.load(), fa = g_hdFocusAhead.load(), fv = g_hdFocusVelocity.load();
            char *end = nullptr;
            const char *p = args.c_str();
            while (*p)
            {
                while (*p == ' ') ++p;
                if (!strncmp(p, "radius=", 7))
                {
                    r = std::strtol(p + 7, &end, 10);
                    p = end;
                }
                else if (!strncmp(p, "focus_ahead=", 12))
                {
                    fa = std::strtol(p + 12, &end, 10);
                    p = end;
                }
                else if (!strncmp(p, "focus_vel=", 10))
                {
                    fv = std::strtol(p + 10, &end, 10);
                    p = end;
                }
                else
                {
                    while (*p && *p != ' ') ++p;
                }
            }
            g_hdRadius.store(std::clamp(r, 0, 6));
            g_hdFocusAhead.store(std::clamp(fa, 0, 500));
            g_hdFocusVelocity.store(std::clamp(fv, 0, 500));
            char buf[128];
            std::snprintf(buf, sizeof(buf), "hdworld: set radius=%d focus_ahead=%d focus_vel=%d", r, fa, fv);
            reply(buf);
        });

        // Camera position and orientation command for saving test positions
        ps2control::addCommand("campose", [](const std::string &args, ps2control::Reply reply) {
            if (args.empty())
            {
                char buf[256];
                const uint32_t camPos = rd32(kCameraPos);
                const uint32_t camFront = rd32(kCameraFront);
                const uint32_t camUp = rd32(kCameraFront + 0xC);
                const uint32_t camRight = rd32(kCameraFront + 0x8);
                
                if (camPos && camFront)
                {
                    float cx = rdf(camPos);
                    float cy = rdf(camPos + 4u);
                    float cz = rdf(camPos + 8u);
                    float fx = rdf(camFront);
                    float fy = rdf(camFront + 4u);
                    float fz = rdf(camFront + 8u);
                    float ux = rdf(camUp);
                    float uy = rdf(camUp + 4u);
                    float uz = rdf(camUp + 8u);
                    float rx = rdf(camRight);
                    float ry = rdf(camRight + 4u);
                    float rz = rdf(camRight + 8u);
                    
                    std::snprintf(buf, sizeof(buf),
                        "campose: pos=(%.2f,%.2f,%.2f) front=(%.2f,%.2f,%.2f) up=(%.2f,%.2f,%.2f) right=(%.2f,%.2f,%.2f)",
                        cx, cy, cz, fx, fy, fz, ux, uy, uz, rx, ry, rz);
                }
                else
                {
                    std::snprintf(buf, sizeof(buf), "campose: no camera data");
                }
                reply(buf);
                return;
            }
            
            if (args == "off")
            {
                reply("campose: free camera disabled");
                return;
            }
            
            // Parse campose x y z yaw pitch
            const char *p = args.c_str();
            char *end = nullptr;
            float x = 0, y = 0, z = 0, yaw = 0, pitch = 0;
            int count = 0;
            while (*p && count < 5)
            {
                while (*p == ' ') ++p;
                if (!*p) break;
                float val = std::strtof(p, &end);
                p = end;
                switch (count)
                {
                    case 0: x = val; break;
                    case 1: y = val; break;
                    case 2: z = val; break;
                    case 3: yaw = val; break;
                    case 4: pitch = val; break;
                }
                count++;
                while (*p == ' ') ++p;
            }
            
            if (count < 3)
            {
                reply("campose: usage: campose x y z [yaw pitch]");
                return;
            }
            
            // Set free camera position and orientation
            // This would need the free camera implementation
            // For now, just report what was parsed
            char buf[256];
            std::snprintf(buf, sizeof(buf), "campose: parsed x=%.2f y=%.2f z=%.2f yaw=%.2f pitch=%.2f", x, y, z, yaw, pitch);
            reply(buf);
        });
    }
}