# HD World Further - Area Request Mechanism Design

> **Status:** DESIGN - Ready for review
> **Date:** 2026-11-07
> **Author:** Agent

---

## Goal

Implement the missing **area request mechanism** for the HD World Further feature (`src/game/vcs_world_hd.cpp`). The current implementation identifies which grid cells need high-detail geometry but **never actually requests them** from the streaming system. This design specifies how to request additional HD cells without causing deadlocks or breaking the PS2 streaming protocol.

---

## Current State Analysis

### What Works
- ✅ Settings registered: `world.hd_radius` (0-6), `world.hd_focus_ahead`, `world.hd_focus_velocity`
- ✅ Hooks installed: `ChooseArea` (FUN_0023C820), `SwapArea` (FUN_0023D740), `WorldDraw` (FUN_0023E748)
- ✅ Hex ring traversal identifies which grid cells need HD detail
- ✅ HD area slots allocated from level's buffer pool (+0x25C through +0x288)

### What's Missing (THE BUG)
- ❌ **Area requests never made** - Line 270-275 in `vcs_world_hd.cpp` is stubbed
- ❌ HD cells identified but never requested from streaming system
- ❌ HD cells never loaded into memory
- ❌ `WorldDraw` hook doesn't merge sector lists from HD areas

### Root Cause
Synchronous call to `FUN_002415B0` (RequestArea) from `ChooseArea` hook causes **deadlock** because:
1. `ChooseArea` runs inside `CGame::Process` frame loop
2. `RequestArea` enqueues streaming work and may yield to scheduler
3. Synchronous call from hook corrupts guest stack frames and `$ra` (PS2Recomp anti-pattern #1)

---

## Architecture

### Streaming System Overview (from `T2_POPULATION_AND_DISTANT_LIFE_PLAN.md` §4 Step 4)

```
CGame::Process (frame loop)
    └─ CWorld::Process (0x001933C0)        ← ChooseArea runs here
        └─ FUN_0023C820 (ChooseArea)
            └─ FUN_002415B0 (RequestArea)  ← Enqueues streaming request
                └─ FUN_002213D0 (streamEnqueue)
                    └─ callback → FUN_00241440 → FUN_00241278 (pieceDone)
                        └─ FUN_002417D0 (ReadPiece) → async CDVD read
```

### Key Functions
| Address | Name | Purpose |
|---------|------|---------|
| `0x0023C820` | `ChooseArea` | Picks next area 50m ahead + 150× velocity |
| `0x0023D740` | `SwapArea` | Swaps current/next when camera nears next |
| `0x002415B0` | `RequestArea` | Requests area by grid coords (level, gx, gy) |
| `0x0035FAE8` | `ScanSectorList` | Walks sector list, calls `RequestModel` |
| `0x0035F910` | `ShouldModelBeStreamed` | Prefetch distance multiplier |
| `0x004CD5AC` | `ms_bStreamingLocked` | When 1, skips sector RequestModel |

---

## Design: Queue-Based HD Area Requests

### Core Principle
**Never call `RequestArea` synchronously from hooks.** Instead, queue HD cell requests and let the streaming system process them naturally.

### Data Flow
```
ChooseArea Hook (every frame)
    │
    ├─ Runs original (sets up current/next/another)
    │
    └─ Identifies needed HD grid cells (hex rings around focus)
         │
         ├─ Filters out already-loaded / already-queued cells
         │
         └─ Enqueues HD requests to thread-safe queue
              │
              ▼
    Streaming Worker (new thread or hijacked streamPump)
         │
         ├─ Processes HD queue at controlled rate (max 2/frame)
         │
         ├─ Calls RequestArea for each HD cell
         │
         └─ Tracks loading state (requested → loading → loaded)
              │
              ▼
    WorldDraw Hook
         │
         ├─ Merges sector lists from HD areas
         │
         └─ Renders HD geometry
```

### Components

#### 1. HD Request Queue (thread-safe)
```cpp
struct HdAreaRequest {
    int gx, gy;           // grid coordinates
    uint32_t slotPtr;     // HD area slot to load into
    uint32_t frameRequested;
    uint8_t state;        // 0=pending, 1=loading, 2=loaded, 3=failed
};

std::mutex g_hdQueueMutex;
std::deque<HdAreaRequest> g_hdRequestQueue;
std::atomic<int> g_hdLoadingCount{0};
constexpr int kMaxConcurrentHdLoads = 2;
```

#### 2. ChooseArea Hook → Enqueue
```cpp
// In chooseAreaHook, after identifying needed HD cells:
if (!covered && slotIdx < kMaxHDAreas) {
    std::lock_guard<std::mutex> lock(g_hdQueueMutex);
    g_hdRequestQueue.push_back({
        gx, gy, 
        g_hdAreaSlots[slotIdx],
        g_frameCounter,
        0 // pending
    });
    ++slotIdx;
}
```

#### 3. Streaming Processor (hijack `streamPump` or dedicated thread)
```cpp
// Hook FUN_00220FA8 (streamPump) or spawn worker thread
void processHdAreaQueue(uint8_t *rdram) {
    if (g_hdLoadingCount >= kMaxConcurrentHdLoads) return;
    
    std::vector<HdAreaRequest*> toProcess;
    {
        std::lock_guard<std::mutex> lock(g_hdQueueMutex);
        for (auto &req : g_hdRequestQueue) {
            if (req.state == 0 && g_hdLoadingCount < kMaxConcurrentHdLoads) {
                req.state = 1; // loading
                toProcess.push_back(&req);
                ++g_hdLoadingCount;
            }
        }
    }
    
    for (auto req : toProcess) {
        // Call RequestArea ASYNCHRONOUSLY
        requestHdAreaAsync(req);
    }
}
```

#### 4. Async RequestArea Call
```cpp
void requestHdAreaAsync(HdAreaRequest *req) {
    // Save context, set up args, call RequestArea
    // Use a callback/completion mechanism
    // On completion: req->state = 2 (loaded), --g_hdLoadingCount
}
```

#### 5. WorldDraw Hook → Merge Sector Lists
```cpp
// In worldDrawHook:
if (hdRadius > 0 && ensureInitialized(rdram)) {
    // Collect sector lists from current + next + another + ALL loaded HD areas
    std::vector<uint32_t> hdAreaSectorLists;
    for (int i = 0; i < g_hdAreaCount; ++i) {
        uint32_t area = g_hdAreaSlots[i];
        if (isAreaLoaded(area)) {
            uint32_t listPtr = rd32(area + 0x20);
            if (listPtr) hdAreaSectorLists.push_back(listPtr);
        }
    }
    // Run original draw with merged sector lists
    // (Need to temporarily swap sector list pointer)
}
```

---

## Anti-Patterns to Avoid

| Anti-Pattern | Consequence | Solution |
|--------------|-------------|----------|
| Sync `RequestArea` from hook | Deadlock, stack corruption, `[guest-branch:missing-target]` | Queue + async worker |
| Multiple concurrent CDVD reads on same channel | Out-of-order completion, corrupted textures/models | Serialize per channel |
| Unconditional `ms_bStreamingLocked = 0` | Queue flood, 15ms game thread, input lag | Only clear when queue < 32 entries |
| `streamPoll` 250us timeout | Premature busy returns, 1-frame defer per read | Keep 20ms conditional wait |

---

## Testing & Verification

### Unit Tests (Hidden Rig)
```bash
# 1. Distance check with HD radius
$env:VCS_HD_RADIUS="2"; python tools/distance_check.py
# PASS: visible entities grow with HD radius

# 2. Streaming state via control command
python tools/gamectl.py hdworld
# Shows: radius=2, areas=12, loading=0, queue=0

# 3. Verify HD areas actually load
# Check isAreaLoaded() returns true for requested slots
```

### Acceptance Criteria
1. ✅ `tools/distance_check.py` passes with `VCS_HD_RADIUS=2`
2. ✅ `hdworld` command shows `areas=12`, `queue=0` after driving
3. ✅ No deadlocks, no `[guest-branch:missing-target]` errors
4. ✅ No `[ee] thread N -> dormant` (game thread death)
5. ✅ No NaN cascades, no pool overflows
6. ✅ FPS maintained > 55 at HD_RADIUS=2

---

## Implementation Order

1. **Task 1**: Add HD request queue + thread-safe enqueue from ChooseArea hook
2. **Task 2**: Implement async RequestArea caller (worker thread or hijacked streamPump)
3. **Task 3**: Track loading state (pending → loading → loaded)
4. **Task 4**: WorldDraw hook merges sector lists from loaded HD areas
4. **Task 5**: Debug command shows queue/loading counts
5. **Task 6**: Integration test with `tools/distance_check.py`

---

## Files to Modify

| File | Changes |
|------|---------|
| `src/game/vcs_world_hd.cpp` | Add queue, async worker, WorldDraw merge, debug command |
| `src/game/vcs_world_hd.h` | No changes needed |
| `src/main.cpp` | Already includes vcs_world_hd.h and calls install() |

---

## Review Checklist

- [ ] No synchronous `RequestArea` calls from hooks
- [ ] Queue is thread-safe (mutex + atomic)
- [ ] Max concurrent HD loads limited (2)
- [ ] Loading state tracked (pending/loading/loaded/failed)
- [ ] WorldDraw merges HD sector lists
- [ ] No streaming queue floods (rate limited)
- [ ] No `ms_bStreamingLocked` manipulation
- [ ] Debug command shows real-time state
- [ ] All existing tests still pass

---

**Please review this design and approve before I create the implementation plan.**