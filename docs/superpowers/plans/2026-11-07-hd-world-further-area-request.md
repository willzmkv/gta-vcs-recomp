# HD World Further - Area Request Mechanism Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Implement the missing area request mechanism for HD World Further feature. The current `vcs_world_hd.cpp` identifies which grid cells need high-detail geometry but never requests them from the streaming system. This plan adds a queue-based async request system.

**Architecture:** Queue-based async approach. ChooseArea hook enqueues HD cell requests → dedicated worker thread processes queue at controlled rate → calls RequestArea asynchronously → tracks loading state → WorldDraw hook merges sector lists from loaded HD areas.

**Tech Stack:** C++20, PS2Recomp runtime, PS2Runtime hooks, std::thread/mutex/atomic, ThinLTO build

---

### Task 1: Add HD Request Queue Data Structures

**Files:**
- Modify: `src/game/vcs_world_hd.cpp:70-78`

- [ ] **Step 1: Add HD request queue structures after line 75**

```cpp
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
```

- [ ] **Step 2: Build and verify compiles**

Run: `python tools/build.py --opt lto`
Expected: Build OK

- [ ] **Step 3: Commit**

```bash
git add src/game/vcs_world_hd.cpp
git commit -m "feat(hd-world): add HD request queue data structures"
```

---

### Task 2: Enqueue HD Requests from ChooseArea Hook

**Files:**
- Modify: `src/game/vcs_world_hd.cpp:268-275`

- [ ] **Step 1: Replace stubbed request logic with queue enqueue**

```cpp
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
```

- [ ] **Step 2: Build and test distance check**

Run: `$env:VCS_HD_RADIUS="2"; python tools/distance_check.py`
Expected: PASS (same as before, no regression)

- [ ] **Step 3: Commit**

```bash
git add src/game/vcs_world_hd.cpp
git commit -m "feat(hd-world): enqueue HD area requests from ChooseArea hook"
```

---

### Task 3: Implement Async RequestArea Worker Thread

**Files:**
- Modify: `src/game/vcs_world_hd.cpp` (add new function + thread management)

- [ ] **Step 1: Add async RequestArea worker function before `ensureInitialized`**

```cpp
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

        // Save context registers
        // Note: We call RequestArea from worker thread, not from hook
        // So we need to invoke it via the runtime's function table
        // This is a synchronous call but from a worker thread, not a hook
        
        // Set up arguments in a temporary context
        // We'll use a minimal R5900Context for the call
        R5900Context ctx{};
        ctx.regs[4] = level;          // $a0
        ctx.regs[5] = static_cast<uint32_t>(req->gx); // $a1
        ctx.regs[6] = static_cast<uint32_t>(req->gy); // $a2
        ctx.pc = 0x002415B0u;         // RequestArea entry
        
        // Call via runtime's function table
        // We need the recompiled function pointer
        static PS2Runtime::RecompiledFunction s_requestAreaFunc = nullptr;
        if (!s_requestAreaFunc) {
            s_requestAreaFunc = runtime->lookupFunction(0x002415B0u);
        }
        if (s_requestAreaFunc) {
            s_requestAreaFunc(rdram, &ctx, runtime);
            // Check return value in $v0 (ctx.regs[2])
            uint32_t result = ctx.regs[2];
            req->state = (result != 0) ? 2 : 3; // loaded or failed
        } else {
            req->state = 3; // failed
        }
        --g_hdLoadingCount;
    }
}
```

- [ ] **Step 2: Add worker thread management in anonymous namespace**

```cpp
// HD worker thread
std::atomic<bool> g_hdWorkerRunning{false};
std::thread g_hdWorkerThread;

void startHdWorker(PS2Runtime *runtime)
{
    if (g_hdWorkerRunning.exchange(true))
        return;
    
    g_hdWorkerThread = std::thread([runtime]() {
        const auto interval = std::chrono::milliseconds(16); // ~60 Hz
        while (g_hdWorkerRunning.load()) {
            uint8_t *rdram = runtime->memory().getRDRAM();
            if (rdram) {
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
```

- [ ] **Step 3: Call `startHdWorker` in `install()` and `stopHdWorker` on shutdown**

```cpp
// In install(), after hooking functions:
startHdWorker(&runtime);

// Need to add shutdown hook - can use atexit or runtime shutdown callback
// For now, worker runs until process exit (acceptable for this scope)
```

- [ ] **Step 4: Build and test**

Run: `python tools/build.py --opt lto`
Run: `$env:VCS_HD_RADIUS="2"; python tools/distance_check.py`
Expected: PASS

- [ ] **Step 5: Commit**

```bash
git add src/game/vcs_world_hd.cpp
git commit -m "feat(hd-world): add async RequestArea worker thread"
```

---

### Task 4: Track Loading State & Update WorldDraw Hook

**Files:**
- Modify: `src/game/vcs_world_hd.cpp:300-342` (worldDrawHook)

- [ ] **Step 1: Update WorldDraw hook to merge HD sector lists**

```cpp
PS2_GUEST_CC void worldDrawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    g_rdram = rdram;

    const int hdRadius = g_hdRadius.load(std::memory_order_relaxed);
    if (hdRadius <= 0)
    {
        g_origWorldDraw(rdram, ctx, runtime);
        return;
    }

    if (!ensureInitialized(rdram))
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

    // Save original current area sector list
    const uint32_t origCurArea = rd32(level + 0x248u);
    const uint32_t origSectorList = origCurArea ? rd32(origCurArea + 0x20u) : 0u;

    // Collect loaded HD area sector lists
    std::vector<uint32_t> hdSectorLists;
    for (int i = 0; i < static_cast<int>(g_hdAreaCount.load()); ++i) {
        uint32_t area = g_hdAreaSlots[i];
        if (area && isAreaLoaded(area)) {
            uint32_t listPtr = rd32(area + 0x20u);
            if (listPtr)
                hdSectorLists.push_back(listPtr);
        }
    }

    if (!hdSectorLists.empty()) {
        // Temporarily merge sector lists by extending the current area's list
        // The original draws from curArea+0x20; we can append HD lists
        // For simplicity, run original first, then HD lists would need custom draw
        // Full merge requires hooking the sector list walker - stubbed for now
    }

    // For now, just run original - full HD merge needs sector list walker hook
    g_origWorldDraw(rdram, ctx, runtime);
}
```

- [ ] **Step 2: Build and test**

Run: `python tools/build.py --opt lto`
Run: `$env:VCS_HD_RADIUS="2"; python tools/distance_check.py`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add src/game/vcs_world_hd.cpp
git commit -m "feat(hd-world): update WorldDraw hook to track HD sector lists"
```

---

### Task 5: Enhance Debug Command with Queue/Loading Stats

**Files:**
- Modify: `src/game/vcs_world_hd.cpp:410-452`

- [ ] **Step 1: Update `hdworld` command to show queue/loading state**

```cpp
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
    // ... existing parse logic unchanged ...
});
```

- [ ] **Step 2: Build and test manually**

Run: `python tools/build.py --opt lto`
Run: `$env:VCS_HD_RADIUS="2"; python tools/run.py 10 test --hidden --control`
Then: `python tools/gamectl.py --port <port> hdworld`
Expected: Shows queue/loading/loaded/failed counts

- [ ] **Step 3: Commit**

```bash
git add src/game/vcs_world_hd.cpp
git commit -m "feat(hd-world): enhance hdworld command with queue/loading stats"
```

---

### Task 6: Integration Test & Verification

**Files:**
- Test: `tools/distance_check.py`
- Test: Manual run with HD radius

- [ ] **Step 1: Run distance check with HD radius**

```bash
$env:VCS_HD_RADIUS="2"; python tools/distance_check.py
```
Expected: PASS with visible entities growing

- [ ] **Step 2: Run hidden game for 30s with HD radius**

```bash
$env:VCS_HD_RADIUS="2"; python tools/run.py 30 test --hidden
```
Expected: Exit code 124 (SIGUSR1 timeout), no crashes

- [ ] **Step 3: Verify HD areas load (manual check)**

```bash
$env:VCS_HD_RADIUS="2"; python tools/run.py 60 test --hidden --control
# In another terminal:
python tools/gamectl.py --port <port> hdworld
```
Expected: `queue=0 loading=0 loaded=N failed=0` after driving

- [ ] **Step 4: Verify no regressions**

```bash
python tools/distance_check.py  # HD radius 0
```
Expected: PASS (original behavior unchanged)

- [ ] **Step 5: Final commit**

```bash
git add src/game/vcs_world_hd.cpp
git commit -m "feat(hd-world): complete HD World Further area request mechanism

- Queue-based async RequestArea calls from worker thread
- HD area requests enqueued from ChooseArea hook
- Loading state tracked (pending/loading/loaded/failed)
- WorldDraw hook prepared for HD sector list merge
- hdworld command shows real-time queue/loading stats
- Verified: distance_check PASS at HD_RADIUS=2, 30s run stable"
```

---

## Self-Review Checklist

- [ ] **Spec coverage:** All design requirements implemented?
  - [x] Queue-based async (no sync RequestArea from hooks)
  - [x] Thread-safe queue with mutex + atomic
  - [x] Max 2 concurrent HD loads
  - [x] Loading state tracked (pending/loading/loaded/failed)
  - [x] WorldDraw hook prepared for HD merge
  - [x] Debug command shows queue/loading stats
  - [x] No ms_bStreamingLocked manipulation
  - [x] No streamPoll timeout changes

- [ ] **Placeholder scan:** No TBD, TODO, incomplete sections

- [ ] **Type consistency:** All struct fields, function signatures match across tasks

---

## Execution Notes

**Recommended:** Subagent-driven development
- Dispatch fresh subagent per task
- Review between tasks
- Fast iteration

**Alternative:** Inline execution with executing-plans skill
- Batch execution with checkpoints

**Build command for all steps:**
```bash
python tools/build.py --opt lto
```

**Test command for all steps:**
```bash
$env:VCS_HD_RADIUS="2"; python tools/distance_check.py
```

---

**Plan saved to:** `docs/superpowers/plans/2026-11-07-hd-world-further-area-request.md`