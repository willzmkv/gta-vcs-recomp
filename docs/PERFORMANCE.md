# Performance: well past 100 fps everywhere

The goal (the user, 2026-10-25): at the PS2's resolution the port runs well past 100 fps everywhere, without changing
what the game does. This is the working list: what was measured, what was done (with numbers), what is next.

## Where it stands (2026-10-25)

Display > Game timing "Frame-rate independent" with the frame rate cap at 240 or Unlimited (= up to 240; the game's
time step stops getting shorter there). The PGO + ThinLTO build (`tools/build.py --opt pgo`), i7-7700K + GTX 1080 Ti,
640x448 internal resolution:

| | before (uncapped, floor lowered) | now |
|---|---|---|
| Fort Baxter | 111 fps | 223 |
| city 575,175 / -675,1425 / 1325,-325 / -1425,-575 | 166 / 118 / 130 / 125 | 240 (ceiling) / 201 / 226 / 220 |
| AI drive | 95 | 150 |
| world tour, 40 points (median / slowest 10% / slowest) | - (200 / 140 / 110 after step 1) | 208 / 165 / 120 |
| 30-minute uncapped autodrive soak | - | 60/60 legs ok; frame time median 6.5 ms, worst 30 s average 9.0 ms |

Before this work the game could not run above 100 fps in any setting (independent timing's ceiling) and the AI drive
did not hold 60 in original timing. Original timing (30 / 60) is unchanged: reference scenes identical throughout.
Where the slowest frames are now: heavy views (~1,950 draws: a rooftop facing the city) at ~120 fps, the game thread
(6.2 ms + 1.6 ms submitting the chain) and the render worker (6.2 ms) both near the limit. Memory: the RSL replay's
recordings grew with the blocks seen (~1.3 GB private after 15 minutes of driving) - and, other than was written here
("then flat - keyed by address, so bounded by the world"), never stopped: section 31, bounded since 2026-11-10.

## How it is measured

- `python tools/bench.py OUT --fps 0 VCS_TIMING=1 VCS_MIN_STEP=0.05`: uncapped, frame-rate independent timing with the
  step floor lowered (so the 100 fps cap of independent timing does not apply - see "The 100 fps cap" below). Five
  standing spots (Fort Baxter, four city spots from the world tour) and the AI drive from the first city spot.
  Columns: fps, game-thread ms, render-worker ms, GS-stage ms, frame ms. The build is `--opt none` unless noted (PGO
  was ~20-30% faster on the game thread before this work, ~5-10% after it). Since section 5 the floor is 50/240 by
  default: `VCS_TIMING=1 --fps 0` alone is the user-facing "Unlimited (up to 240)".
- `VCS_TIMING=1 VCS_FPS=0 tools/tour.py OUT --every 3 --limit 40`: the world tour uncapped (perf per point).
- Stutters: `tools/cruise.py run OUT [ENV=VAL ...]` - the car along a fixed route at 144 km/h, every frame in a CSV,
  then a hitch report (section 21). A/B by the switches of a change, or two builds; two runs each.
- At the default cap (`tools/bench.py` with no options: 60 fps, original timing) `game` is the game thread's work
  per frame, the rest of the frame is waiting.
- Game-thread / worker profiles: `VCS_PROFILE=5` (+ `VCS_PROFILE_THREAD=RenderWorker`, `VCS_PROFILE_CALLERS=name,...`
  for call stacks).
- Behaviour: `tools/scenes.py capture` + `compare` against `build/scenes/reference`, `tools/tour.py OUT --every 9
  --limit 18` (15 ok, 2 relocated, 1 falling at (-925, 1175) - unchanged since before this work).

## Where it started (2026-10-25, `--opt none`)

At 60 fps (original timing): game thread Fort Baxter 10.9 ms, city 6.7 / 11.2 / 7.0 / 10.2, AI drive 17.1 ms (52 fps:
the drive did not hold 60). Uncapped the game was held at ~100 fps by the EE clock (below).

## Done

### 1. Guest memory accesses: one compare (2026-10-25)

Every guest load / store ran ~25 instructions inline: a vector compare against five special ranges, the debug
watchpoint test (two global loads), a wrap-around check, then the access - and jumps to and from an out-of-line
block. Now (`ps2_runtime_macros.h`, `ps2Read` / `ps2Write`): `addr < g_ps2FastReadLimit` (main RAM, 0x01FFFFF0) ->
the access in place; everything else (scratchpad, I/O, the last 16 bytes of RAM, mirrors, and every access while a
`VCS_WATCH` / `VCS_RWATCH` is armed - the limit drops to 0) goes through the out-of-line checked path, which does what
every access did before. Also:
- the scratchpad: the recompiler resolves VCS's scratchpad addresses (render state at 0x70002020+) as constants and
  calls `runtime->Load32 / Store32` for them - an out-of-line call, a `try`, PS2Memory's range decoding and, for
  32-bit stores, a mutex (`drainCompletedDmacHandlers`). `PS2Runtime::LoadN / StoreN` are inline now with the
  scratchpad in place (an aligned access: one subtract, one test); DMAC completions are flagged by an atomic, so the
  32-bit store checks one flag instead of taking the mutex;
- guest register writes are a 64-bit store of the low half instead of a 128-bit read-blend-write (no dependency on the
  register's previous value).

The executable went from 154 MB to 73 MB. Game thread at 60 fps: Fort Baxter 10.9 -> 4.8 ms, city 6.7 -> 3.3,
11.2 -> 5.3, 7.0 -> 3.7, 10.2 -> 4.7, AI drive 17.1 -> 8.7 ms (now at the 60 cap). Scenes and tour unchanged.

### 2. Recompiler: pc stores only where something reads them (lean pc)

The generated code stored `ctx->pc` before every load / store and around every branch (the branch's pc, the delay
slot's pc, `in_delay_slot`, `branch_pc`, the target, the fallthrough) - four to six stores per branch. Nothing reads
them while straight-line code runs except the runtime calls it makes. Now (ps2xRecomp `pc_observation.h`):
- RAM / scratchpad accesses take their pc as a constant `ps2AccessPc` next to the access, stored only by the checked
  path (I/O, watches, exceptions);
- branches whose delay slot reads no pc: no pc / delay-slot stores; forward gotos and the not-taken fallthrough store
  nothing; back-edges keep theirs (a checkpoint resumes at the loop head); JAL's dispatch stores the pc itself;
- a function entered at its start (the common case) skips the resume `switch`.
What sees a stale pc now: the sampling profiler's guest pc and crash reports (the last call / loop head / I/O
access). `PS2X_RECOMP_FULL_PC=1` when running the recompiler restores the old emission. Game thread at 60 fps:
city 3.1-4.8 ms (-5-10%), AI drive 8.7 -> 7.6 ms.

### 3. Recompiler: `ctx` as `__restrict`

Guest registers live in `ctx`; every guest store goes through `rdram` (a `uint8_t *`, which may alias anything), so
the compiler reloaded every register from `ctx` after each store. Generated functions now take
`R5900Context *__restrict ctx`: every runtime call that touches the context is handed `ctx` (checked: dispatch,
syscalls, breaks, traps, VU0 calls, the unlisted-resume report; `eeCheckpointDue()` only reads the scheduler's clock),
and the guest's RAM never holds the register file. The busiest function's assembly went from 72.8k to 25.7k lines.
Fort Baxter 5.3 -> 4.4 ms, city a few percent. `PS2X_RECOMP_NO_RESTRICT=1` (recompiler) = off.

### 4. Runtime overheads on the game thread

- **The EE clock held the game at ~100 fps.** Guest work is charged estimated EE cycles (8 per call, 32 per loop
  iteration); above ~100 fps the clock ran ahead of real time and the scheduler held the EE at every due event (VBlank)
  until real time caught up: `wait_ms` ~3 ms a frame. Frame-rate independent timing tops the clock up to real time at
  each frame's end anyway, so it now charges a quarter (`EeScheduler::setGuestChargeShift(2)`, `VCS_EE_CHARGE_SHIFT`);
  original timing is unchanged.
- **The flip waited for the render worker.** FUN_003706c8 reads GS CSR for the FIELD bit; a CSR read fences on the
  render worker (SIGNAL / FINISH come from GS work), so the game thread waited for the worker to drain once a frame -
  ~25% of the game thread uncapped. FIELD is set at VBlank on the game thread: that one read skips the fence
  (game-internals.md 6a; `VCS_CSR_FENCE=1` = as before).
- **Unlimited frame rate was 180 fps.** The main loop executes the frames the game queued (at most 3 ahead) and was
  paced at `max(60, cap)` - 60 for an unlimited cap: at most 180 game frames a second. Unlimited paces it at the
  platform's maximum (1000 Hz).
- VU0 microprogram calls: the native lookup (a `memcmp` of the program every call) is redone only when VU0 code
  memory changed (its write generation); the VU's rounding mode is set in MXCSR alone (`fesetround` also reprograms
  the x87 unit); the call no longer reads the clock unless `PS2X_TRACE_VU0` is set.
- The scheduler's event queue and due-deadline list are buffers kept between calls (a container was allocated and
  freed per call, ~2% of the game thread with the other allocations).

Uncapped after 1-4 (`--opt none`): Fort Baxter 209 fps (game 4.2 ms), city 331 / 202 / 135 / 232, AI drive 126 fps
(game 5.6 ms, worker 8.0 ms). The render worker is now the limit at the busy city spot (7.4 ms) and on the drive.

### 5. Past 100 fps: the ped-movement step bug (2026-10-25)

Frame-rate independent timing was capped at 100 fps because below CTimer's 0.5 step (1/100 s) peds ran at a quarter
speed. Write watches on the player's move speed at 1/100 vs 1/110 s steps traced it to one branch in FUN_001f1d38
that the PS2 never takes (game-internals.md 4); one instruction patch fixes it without changing steps >= 0.5. The audit
matches 1/30 - 1/100 up to 1/240 s, so the ceiling is now 240 fps: caps 120 / 144 / 165 / 240 added, display refresh
and unlimited go up to 240 (DECISIONS.md 2026-10-25). Also fixed on the way: `tools/gamectl.py` closes its sockets
without TIME_WAIT (the audit at 200+ fps ran out of ports) and the rig kills the game with its launcher when it does
not quit.

### 6. Render worker, first pass (2026-10-25)

Now the limit at busy spots (the game thread waits on it ~400 ms a second at city 1325,-325). Done: ped skinning in SSE
lanes (same operation order, bit-identical - `VCS_SKIN_VERIFY=1` checked 850k packets), recorded unpacks copied in one
`memcpy` / one blend per qword, the CLUT hash in four lanes (VCS loads a CLUT before nearly every draw). City 1325,-325
worker 7.4 -> 6.7 ms, drive 8.0 -> 7.1 ms. What the worker spends its time on there (inclusive profile): native draws
from VU1 programs ~55% (of which the packed draws' recording ~25%), GIF data (texture / CLUT uploads: ~1,070 uploads
and ~930 CLUT loads a frame, nearly all overwritten before use) ~30%, the chain / replay ~15%.

Uncapped at the user-facing settings (independent timing, unlimited = up to 240, `--opt none`): Fort Baxter 170 fps,
city 149 / 192 / 205 / 239 (at the ceiling), AI drive 136 fps.

Then: packed 3D draws recorded per packet (one state check, triangles appended at once - the same draws), and a memo of
texture binds (by their registers, valid while the texture's pages / CLUT / render targets / evictions are unchanged).
Small gains: at the busy spot ~2,700 binds a frame, 69% the same as the last, ~840 through the full lookup (which finds
the texture cached 99.9% of the time; ~1 texture a frame is decoded); the memo catches ~20% of those - VCS uploads each
texture into shared VRAM before its draw, so the pages' generations change constantly. Content-derived page generations
would let more of them hit (not done).

### 7. The GS stage: the render worker on two threads (2026-10-25)

The world tour uncapped (40 points, `VCS_TIMING=1 VCS_FPS=0 tools/tour.py`) had a median of 200 fps and its slowest
points at ~110 fps, all limited by the render worker (8.5-8.8 ms, ~1,900 draws). Its work splits cleanly: the VIF1 /
VU1 / native-draw side ~45%, the GS front end and frame building ~55%. The GS side now runs on its own thread behind
the worker (NATIVE_RENDERER.md "The GS stage", `PS2X_GS_THREAD=0` = off). Uncapped (`--opt none`, independent timing):

| spot | before | after (game / worker / GS stage ms) |
|---|---|---|
| Fort Baxter | 211 | 194 (4.6 / 2.1 / 1.7) |
| city 575,175 | 235 | 239 - the ceiling |
| city -675,1425 | 204 | 213 (4.2 / 0.8 / 0.7) |
| city 1325,-325 | 151 | 215 (3.6 / 3.5 / 4.5) |
| city -1425,-575 | 220 | 203 (4.5 / 0.9 / 0.7) |
| AI drive | 129-136 | 133 (6.3 / 4.4 / 4.3) |

(standing spots vary +-10% between runs with the scene). Now the game thread is the limit nearly everywhere.

### 8. Guest functions without register saves (2026-10-25)

Every generated function used the Win64 convention: its prologue saved 8 general and 6 vector registers and its
epilogue restored them, on every guest call - though generated code keeps nothing in registers across a guest call (the
guest's state lives in R5900Context). Guest functions now use clang's `preserve_none` (`ps2_guest_cc.h`,
`PS2_GUEST_CC`): the recompiler emits it on every generated function and stub wrapper, `RecompiledFunction` carries it,
and the host functions that replace guest ones (src/game, src/debug) are marked; named stub / syscall handlers keep the
platform convention behind a thunk. Host code calling into guest code pays for the saves at that boundary (the
scheduler, an override calling its original). The scheduler's `EeDispatcherTransfer` exceptions unwind through the
guest frames as before. A/B against the build before (same route, two alternating rounds, 60 fps): game thread
standing 4.18 -> 3.90 ms, driving 7.18 -> 6.97 ms (~3-7%). Scenes unchanged.

### 9. Game-thread odds and ends (2026-10-25)

- The FPU multiply took its out-of-line path for every zero result (`ps2_fnormal(0)` is false) - multiplying by 0 is
  common; an exact +-0 product is the PS2's result too, so it returns inline now (`ps2_fmul_slow` was 1.3% driving).
- Chain buffers taken from the render worker's pool went back to PS2Memory's own 4-buffer pool for the transfers handled
  on the game thread; it filled and the rest were freed every frame (VirtualFree, ~1.6% driving) while the worker's
  pool allocated new ones. They go back where they came from.
- FUN_003F9E50 (identity matrix: 16 words zeroed in a loop, a checkpoint per iteration) runs natively
  (`VCS_NATIVE_IDENTITY=0` = the original).
Each was ~1%: gone from the profile (guest share 65.7 -> 67.8% of the busy game thread), below what the A/B resolves.
Scenes unchanged.

### 10. PGO retrained; what did not help (2026-10-25)

- PGO + ThinLTO retrained on the new code (`--opt pgo --train`): smaller gain than before (the codegen work removed much
  of what it used to optimise). Uncapped, user-facing settings: Fort Baxter 213 fps, city 212 / 239 / 221 / 223, busy
  city 1325,-325 223, AI drive 144 (game thread 6.0 ms + 0.8 ms submission; worker 4.2, GS stage 3.8).
- The write-watch fold (~0.155 ms per frame, ~430 pages written per fold) cannot be narrowed to a page range: the
  marked blocks span pages 376-8155 of 8192. Its cost follows the pages written, not the range. Not changed.
- The sampling profiler counted a host sample as guest code when it fell within 1 MB after a generated function; it now
  uses each generated function's own symbol size (ThinLTO / PGO builds interleave runtime and generated functions).

### 11. VU0 natives on the context's registers (2026-10-25)

The VU0 natives (~3,100 calls a frame driving: box clip, 3x matrix product, sphere / segment vs triangle) copied the
whole VU0 register file in and out per call; they now work on the context's VF / ACC in place (VF0 reads (0, 0, 0, 1)
during the call, the context's own VF0 put back after, as the copy left it). `PS2X_VU0_VERIFY=1`: millions of runs of
each against the interpreter, 0 differed. Their share of the game thread 6.75 -> 6.4% (smaller than the copy's size
suggested).

### 12. Render worker: rounding mode without the CRT; what is left there (2026-10-25)

The native draws switch the SSE rounding mode around every VU1 program (VU maths rounds toward zero, the caller's mode
is put back for the GIF packets): `std::fegetround` / `std::fesetround` also read and reprogram the x87 unit, unused on
x64, and were ~3% of the render worker's first stage driving. They are now `sseRounding()` / `setSseRounding()` in
`src/game/vcs_hle_world.cpp` (MXCSR bits 13-14 only). `vcsvu::vuExact`'s `std::signbit` (a CRT call, `ldsign` in the
profile, from every matrix set-up) is a bit test. `PS2X_HLE_VERIFY=1` at a city spot: re-draws 147,761 exact, C++
clipper and env pass exact; the world fast path's 16 packets "within 1" (37 vertices, ST LSBs) are the same on the build
before (14 / 34 there). Scenes: static pictures identical.

What the first stage does now (`--opt none`, uncapped drive, worker 3.8-4.4 ms a frame against the game thread's
6-8 ms): idle ~58% of the time; of the rest, about a third is copying - the RSL replay writing recorded unpacks into VU
memory, `GS::submitNative` / `submitPackedKick` putting draws on the GS stage's ring, VIF DIRECT data to the GIF. Those
copies are what step 4 of docs/FULLY_NATIVE.md removes (draws replayed without going through VU memory); smaller
trims there are worth little while the game thread is the slower of the two. The 16 KB save of VU memory before each
native re-draw (restored if it falls back) is not visible in the profile.

Looked at and left (measured on the drive, uncapped):
- **The write-watch fold** at each VIF1 kick: 0.15 ms per fold, ~400 of 8,192 pages written per frame. With the watch
  off (`PS2X_WRITE_WATCH=0`) the standing game thread is ~0.35 ms faster (the fold and the observer's page snapshots),
  but driving is slower overall: the worker loses the RSL replay's skips (worker 3.9 -> 4.3 ms, 121 -> 113 fps). The
  skip decisions are taken during the walk, so the fold cannot run beside it.
- **Copying the VIF1 chain off the game thread** (the kick's walk and copy, 1.0-1.6 ms): the game has no VIF1 DMA wait
  before rewriting what the chain reads - the flip (`FUN_003706c8`) kicks it through `FUN_002721f8` / `FUN_002723E8`
  (game-internals.md 6a); the DMA syncs (`FUN_00272480`) are only in other paths. The chain CALLs packets rebuilt every
  frame and reads RSL's matrix blocks, so a copy running beside the next frame's code would race with it.
- **Checked memory accesses** (`ps2ReadChecked` / `ps2WriteChecked`, ~0.8% of the game thread): nearly all from the
  busiest draw function `FUN_002b8ed0` through scratchpad pointers held in registers; the scratchpad path behind the
  check is already inline (section 4).

### 13. Draw items (FULLY_NATIVE.md step 4c, 2026-10-25)

World / model draw calls became items (one tag in the chain each). Measured even: A/B, three alternating rounds,
`--opt none`, uncapped - driving 110.5 -> 111.3 fps, chain submission 1.12 -> 1.02 ms, worker 4.38 -> 4.29 ms; standing
within noise. The walker's share falls by about what making the items costs (`itemDraw` ~0.5% of the game thread):
step 4b had already taken the copy savings. Where the render worker's time goes did not change: the replay's copies
into VU memory are ~5% of its samples (~12% of its busy time while driving), `GS::submitNative`'s ring copy 3.4%.

### 14. Long-run frame-time spikes (2026-10-26)

**How they were found.** A 24-minute uncapped soak (`tools/soak.py`: autodrive, a teleport to the next city spot every
2 minutes) with the per-frame CSV (`PS2X_PERF_LOG`, `tools/perf_report.py`), then three new tools:
- `VCS_PROFILE_SPIKES=<ms>` (with `VCS_PROFILE`): a frame longer than <ms> gets its own report - the samples taken during
  it, by guest function / host symbol, with a timestamp; `VCS_PROFILE_THREAD` takes a list (`GameThread,RenderWorker,
  GsStage`, threads found as they start) and `VCS_PROFILE_CALLERS` adds the call chains of matching host samples to
  the spike lines (what a wait waits in).
- `PS2X_WAIT_LOG=<ms>`: the EE scheduler logs a wait longer than <ms> - pacing the EE clock to a deadline, or idle with
  every guest thread waiting - with each thread's state, wait reason and pc / ra.
- `VCS_NATIVE_INFLATE_LOG=1`: inflate time per 10 s and the slowest call.

**What they were, and what was done** (each kept bit-exact, each with a switch back):
- **An upstream VAG decoder on every sound-file read.** PS2Recomp's file I/O copied every read of a file starting with
  `VAGp` and decoded it to PCM at close, for a guessed-sample playback that is off (the sound is the SPU2 core's): ~25 ms
  on the game thread per sound-bank load and the PCM kept for good. Now skipped (`PS2X_VAG_DECODE=1` = before).
- **zlib's `inflate_fast` natively** (`src/game/vcs_inflate.cpp`): a line-for-line port of zlib 1.2.2's `inffast.c` on
  guest memory (the EE build's `z_stream` / `inflate_state` layout, OFF = 1), non-overlapping match copies as one
  `memcpy` each. The game inflates whole files with `avail_in` ~16 MB ("enough"): the input is checked by its start and
  every read stays inside main RAM. 0.64% of the game thread while driving before; a whole area (~5.5 MB at a
  Beach / Mainland swap or a teleport) now ~20 ms. `VCS_NATIVE_INFLATE_VERIFY=1` (decode into a shadow copy, compared
  with the original's output at the next call of the same stream): tour subset 1,920 + 1,757 calls, boot + drive 419,
  all the same (a ring of small chunks the game relocates in place before the next call shows as a false
  "differs" - the 21 bytes are the relocated pointers). `VCS_NATIVE_INFLATE=0` = the original.
- **A model-id search every 30 s.** `FUN_0025A348` calls `FUN_00255188` (a linear search of MAIN.SCM's 1,092-entry
  model table, game-internals.md 11a) once per entry of a list: millions of guest loop iterations, charged to the EE
  clock, which then held the frame until real time caught up (`PS2X_WAIT_LOG`: "pacing to a deadline" at pc 0x2551a8,
  ~14 ms, every 30 s). Native, with the registers the loop leaves (`VCS_NATIVE_MODEL_INDEX=0` = the original).
- **Texture decodes on the GS stage.** A texture missing from the cache is decoded from the upload that wrote it,
  mapping every texel through the GS swizzle (`GSMem::PixelBits`, three calls a texel): ~60 ms frames with both the game
  thread and the render worker waiting on `GsStage` after a teleport. When the upload and the texture share format,
  base, width and origin (every decode in the game so far) the texel at (x, y) is the upload's pixel at (x, y): taken
  directly. `PS2X_HW_DECODE_VERIFY=1`: 3,500 textures the same as the VRAM decode (`PS2X_HW_DECODE_FAST=0` = before).

**Result**, the same 24-minute soak before / after (uncapped, `--opt none`): 133.3 -> 138.4 fps, p99 13.7 -> 11.9 ms;
frames of 17-34 ms 291 -> 138, over 100 ms 40 -> 23; away from the teleports, frames over 25 ms with the game thread
the cause 39 -> 15. An uncapped AI drive of 150 s after boot: 3 frames over 17 ms (worst 26.5 ms), p99 9.3 ms.
`tools/bench.py --fps 0 VCS_TIMING=1 VCS_MIN_STEP=0.05`, two alternating rounds: Fort Baxter 203 / 206 -> 219 / 217 fps,
city (1325, -325) 196 / 203 -> 216 / 222 (render worker 5.0 -> 3.3 ms), the other spots and the drive within noise.

**What is left, and why it stays:**
- Teleports and area loads (a black fade, then 150-450 ms): the game's own load - the EE idle while the native sound
  engine plays out sound-bank DMA in real time (its duration is kept: the game relies on it, game-internals.md 9a) -
  then the area's inflate (~20 ms). A soak artefact too: its screenshot per leg (a GPU read-back, 130-170 ms).
- The EE clock's pacing (charged guest cycles running ahead of real time) remains for authentic timing; in
  frame-rate-independent timing a smaller charge (1/16 instead of 1/4) changed nothing measurable.
- Memory grows while new places are visited (529 -> 1,587 MB over the 24-minute soak) and converges when they repeat
  (three rounds of the same 8 spots: +260, +89, +45 MB): caches filling (texture and mesh caches are LRU-bounded; the
  RSL recordings ~115 MB of it), not a leak.
  **Correction (2026-11-12):** the RSL recordings (`g_recordings`, src/game/vcs_rsl_world.cpp) were never dropped -
  one per (kind, address, length), ~32 KB each. With the detailed city drawn far (its sector packets move about their
  heap) a 5-minute loop of the cruise route left 28,000 of them (+180 MB a minute) and a 3-hour soak reached 6.3 GB;
  without it the climb was slower (1.1 -> 2.75 GB in an hour of soak). They are now capped at 16,384, the least
  recently met half dropped when over (a dropped one is recorded again when next met): the loop stays at 1.6-1.7 GB
  (it was 3.4 GB at 11 minutes), cruise 144.7 fps against 145.0 before.
  RSL recordings ~115 MB of it), not a leak. (Wrong for the recordings, as GitHub issue 115 showed: over 16 spots
  moved between every 30 s they grew by as much on the second round as on the first - section 31.)

### 15. The helicopter's dust at high internal resolutions (2026-10-30)

**The report.** At 3x internal resolution with 2x MSAA, a helicopter flying low made the frame time spike (the overlay's
graph: the render phase). Reproduced with the rig: the Fort Baxter save, `trainer setwanted 4`, the police helicopter
hovering over the player (a script for it: 3x, 16:9, MSAA 2x, perf every 0.5 s). Game 60 -> ~47 fps, presented frames
60 -> ~16 a second; at 1x nothing (60 fps throughout); MSAA on or off the same.

**The cause** (game-internals.md 6j): the rotor dust is one GS-path draw of ~1,040 large additive triangles, 60-66
screens of overdraw - ~206 Mpixels a frame at 2560x1344 through the GS-emulating pixel shader. Every CPU thread was
waiting (render worker, GS stage ~85%, main thread ~90% in `ZwWaitForSingleObject`): the GPU. The overlay's "GPU" is
the main thread's submit time, so it showed 1.7 ms. New: `PS2X_GPU_TIMING=1` (D3D11 timestamp queries around a marker
per draw, ms per frame by kind / target / texture every 5 s) - 46 of 61 ms of a presented frame on that draw kind, ~14 ms
a game frame on the dust's one 32x32 texture. Ruled out on the way: MSAA resolves and the self-copy (the dust samples no
render target), early Z (declaring conservative depth changed nothing), the shader's tail (a lean early-out path:
-1.2 ms). Dropping its depth test entirely took it to ~5.7 ms - the late, per-pixel depth test of the GS's exact Z is a
real part of the rest and stays.

**What was done** (bit-exact; `PS2X_HW_GATHER=0` = the four loads):
- REPEAT wrapping by a mask for power-of-two sizes instead of `((c % size) + size) % size` - two integer divisions per
  coordinate, eight per bilinear tap set.
- **Bilinear by Gather**: for a game texture (power-of-two, plain REPEAT / CLAMP, no mip chain, not a render target) the
  shader wraps / clamps the top-left texel itself and gathers the 2x2 block at that texel corner through a nearest sampler
  with the texture's wrapping; the GS's weights as before. 96% of textured draws take it (`PS2X_HW_ANISO_LOG=1` counts:
  4.04M gather, 0.16M region wrap in the helicopter run).
- **A pixel shader built for that path alone** (`GATHER_ONLY`: 10 temporaries / 119 instruction slots against the full
  shader's 16 / 1,234 - the render-target paths' registers held occupancy down), chosen per pipeline.
- Checked: `PS2X_HW_GATHER=verify` computes both and paints a pixel magenta where any of its four texels differ - 0
  magenta pixels over the reference scenes and 12 shots of the helicopter scene at 3x (a positive control, comparing
  against the wrong texel, marks ~29% of the screen). Reference scenes four loads vs gather: static scenes 0.00.

**Result** (3x 16:9, MSAA 2x, GTX 1080 Ti, `--opt none`; two alternating rounds each, from 35 s on, the dust on screen):

| | game fps | dust GPU ms / game frame | presented / s |
|---|---|---|---|
| before (first runs) | ~47 | ~14.4 | ~16 |
| mask only (`PS2X_HW_GATHER=0`) | 52.9 / 53.1 | 11.8 / 12.3 | 18 / 18 |
| gather, full shader | 60.0 / 60.0 | 9.7 / 9.5 | 36 / 30 |
| gather, its own shader (now) | 60.0 / 60.0 | 8.9 / 8.9 | 46 / 56 |

Away from the dust the GPU frame at 3x is unchanged (6-7 ms). What is left is the fill itself: ~9 ms for ~206 Mpixels with
the exact Z; anisotropic filtering (the hardware's sampling, an option) or a lower internal resolution take it lower.

**Seen on the way, fixed after** (below): the effect buffers FBP 420 / 384 were re-created ~4 times every frame, helicopter or
not (game-internals.md 6j: a CLUT upload inside them drops both; FBP 420 then flips between the reflection map's window
scale and the bloom write-back's integer scale) - new textures of up to 1536x1536 at 3x, each with a rescaling blit.
`PS2X_RHI_LOG_CREATES=1` shows them.

**The effect buffers' re-creation** (the same day; `PS2X_HW_RT_REUSE=0` = before). What a target holds is unchanged -
the drop stays, a re-made target starts cleared as before:
- one scale per FBP: any windowScale role at the FBP (FBP 420's reflection map) scales every draw into it, the native
  bloom's write-back (width 4) included - no flip, no rescaling blit;
- a dropped or outgrown colour target's texture is kept (up to 8) and taken by the next target of its size, cleared;
- a dropped target is re-made at the size it had, not grown again a step at a time (a copy each).

Result (3x 16:9, MSAA 2x, the helicopter run, two alternating rounds): `gs target` textures created per run ~2,000 (the
log's cap, reached within seconds) -> 7, all at start-up; the main thread's submit time ~1.1 -> ~1.05 ms before the
helicopter, ~1.85 -> ~1.6 ms with it; 60 fps either way. A clean-up more than a speed-up on this machine: the
allocations were cheap here, but they were ~200 a second of up to 9 MB each. Checked: the evening step of
`tools/regress.py` (12:00 / 20:00 / 21:00 at the hospital, at 3x: no black frames), reference scenes reuse off / on at
1x and 3x 16:9 (below).

### 16. Linux on the modest-hardware laptop (2026-10-30)

First numbers of the Linux build (docs/LINUX.md): i5 Skylake (4 threads), Intel HD 520 on Mesa ANV / Vulkan, 1x
internal resolution, a 960x672 window, the title flyover and intro cutscene from an empty card.

| build | timing | game fps | host fps | game ms | main thread draw (`gl_ms`) |
|---|---|---|---|---|---|
| quick (`--opt none`) | original (30 cap) | 26.7-29.3 | 45-51 | 10-14 | 2.5-6 |
| ThinLTO (`--opt lto`, 14 m 49 s, largest process 1.3 GB) | original (30 cap) | **30.0 locked** | 43-51 | 16-20 | - |
| ThinLTO | frame-rate independent, uncapped | 28-51 | 12-17 | 12-13 | 20-47 |

Locked 30 on this machine meets the roadmap's modest-hardware bar for 30 fps. Uncapped (first look), it is the GPU: the Linux
profiler (`VCS_PROFILE_THREAD=MainThread`) puts the main thread 49% in `ioctl` (the i915 driver waiting for the GPU)
and 30% in Mesa's Vulkan driver itself. Next for Vulkan, by that profile: push descriptors only for the bindings that
changed (all 20 go with every changed draw now), barriers narrower than ALL_COMMANDS, and the textures gs_hw makes and
drops each frame (`mmap` / `munmap` show up) kept for reuse. GPU timing per pass (`PS2X_GPU_TIMING`, D3D11 only so far)
would say which passes the HD 520 spends its time on.

**Vulkan work, measured** (same machine, the same 75 s flyover + intro, frame-rate independent timing, window visible,
no control channel - `tools/run.py` with `PS2X_PERF_LOG`; averages of the [perf] windows from 20 to 70 s):
- The first look above was skewed: the control channel turns on the brightness probe (`frameLuma`), a synchronous
  readback - a full GPU wait - every frame. Players never run it; test runs always do. Without it, uncapped: game 84 fps,
  host 29.5 fps, the main thread waiting 16 ms a frame on the GPU fence: **GPU bound**, 33.8 ms of GPU per shown frame,
  which carries three game frames' rendering (~11 ms each; bloom and trails ~2.4 ms each of those).
- **At a 60 fps cap the HD 520 holds 60**: game 59.7 fps, p95 17.0 ms, host 59.9 fps, GPU 12.8-13.0 ms a frame.
- GPU timing for Vulkan (timestamps): `PS2X_GPU_TIMING=1` as on D3D11 (gs_hw then breaks the pass around every draw,
  which on Vulkan costs a pass and two barriers per draw - use it for per-draw shares only), and `PS2X_RHI_GPU_TIME=1`:
  the passes as they are and the whole frame. `PS2X_RHI_STATS` now gives the CPU's waits (fence, acquire, submit,
  present) and the descriptor writes.
- Barriers from the image layouts (stages and accesses of what used / will use it) instead of ALL_COMMANDS / MEMORY:
  GPU 33.8 -> 33.2 ms uncapped - small; kept (`PS2X_RHI_FULL_BARRIERS=1` = before). Synchronization validation
  (`VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true` with `PS2X_RHI_DEBUG=1`) is clean; it caught the swapchain image's
  transitions, which must chain to the acquire / present semaphores at COLOR_ATTACHMENT_OUTPUT.
- Push descriptors: only the slots that changed since the command buffer's last push: 14,499 -> 1,683 descriptor writes
  a frame at 60; main thread 6.1 -> 5.5 ms a frame (GPU unchanged).
- `spirv-opt -O` over the SPIR-V (the GS pixel shader 46.6 -> 39.5 KB): GPU 12.44 / 13.11 ms against 12.77 / 12.97 - noise;
  Mesa optimises the same. Not kept.
- At 60 the main thread now sleeps 69% of the time (frame pacing), 11% in Mesa's driver. Large textures are made ~24 times
  a minute (no churn). What is left is GPU time in the GS emulation's passes (bloom, trails, the world's draws through the
  GS pixel shader) - the renderer's work, the same on D3D11, not the backend's.

### 17. Show every frame the GPU renders (frame-rate independent timing, 2026-10-30)

The game thread may run up to three frames ahead of the main thread, and each host frame rendered every queued frame
and showed the last (gs_hw.cpp). With the GPU behind, that settles at batches of three: the HD 520 rendered 84 frames a
second and showed 30. Under frame-rate independent timing game time follows the clock, so a game thread that waits
loses nothing: `gsHwSetShowEveryFrame` (vcs_framerate.cpp turns it on with that timing) queues one frame and renders
and shows one per host frame. Original timing keeps the old pacing (game time there is frames: waiting would slow the
game, as the PS2 did, where dropping shown frames keeps its pace). `PS2X_HW_QUEUE=<n>` / `PS2X_HW_BATCH_MAX=<n>` (0: all)
override either. Laptop, quick build, flyover + intro, window visible:

| | game fps | shown fps | p95 ms | GPU ms / shown frame |
|---|---|---|---|---|
| before (queue 3, whole batch) | 84.0 | 30.2 | 19.0 | 33.4 |
| batch 2, queue 3 | 81.2 | 42.6 | 17.3 | 23.2 |
| batch 1, queue 3 | 75.3 | 76.5 | 16.2 | 12.6 |
| **batch 1, queue 1 (now)** | 74.9 | **76.5** | 16.3 | 12.5 |
| now, 60 cap | 59.3 | 60.1 | 16.9 | 12.2 |
| original timing (unchanged) | 29.9 | 60.2 | 33.4 | 6.5 |

The ~10% fewer game frames were frames never shown. Queue 1 shows the newest frame (least input delay) at the same
rate as queue 3. On Windows it matters wherever the GPU is the limit (3x / 4x internal resolution).

### 18. The GS pixel shader built per texture read (both renderers, 2026-10-30)

The GS draw pixel shader (gs_draw.hlsl) chose its texture read per draw from the constants: none, nearest, the GS's
bilinear by four loads, the hardware sampler, Gather, a render target read 1:1 at full resolution. Every draw paid the
registers of the largest path (the render-target and four-load reads), the effect passes (bloom, trails: render targets)
most. Only Gather had a variant of its own (section 15). Now `SAMPLE_MODE` 1-6 builds one variant per read (7 x 2 with
the dual-source output; 0 is the full shader) and gs_hw.cpp's `drawSampleMode` picks it from the same constants the full
shader branches on, in the same order - the same code per draw, so the same pixels. `PS2X_HW_SPECIALISE=0` = the full
shader for all but Gather, as before. The variants are 5-22 KB of SPIR-V against the full shader's 47 KB.

Laptop (HD 520, Vulkan), quick build, flyover + intro, frame-rate independent timing, pairs run alternately:

| | GPU ms / frame, 60 cap | bloom ms | trails ms | uncapped shown fps | GPU ms / frame uncapped |
|---|---|---|---|---|---|
| full shader | 11.75 / 12.90 | 2.23 / 2.34 | 2.19 / 2.61 | 76.2 / 76.5 | 12.59 / 12.61 |
| per read | 11.39 / 10.81 | 1.91 / 1.84 | 1.69 / 1.60 | **83.0 / 82.9** | **11.66 / 11.38** |

Pictures: `scenes.py capture` with and without (original timing): the scenes that show the same frame in both runs -
loading, the flyover road (the world and the post effects), the pause map - are identical (mean difference 0.00); the
moving ones differ less than two runs of the same build do. On Windows (D3D11, fxc) the same variants are built; there
the gain wants measuring at 3x / 4x, where the GPU counts (and a picture check: `scenes.py compare`).

### 19. Input delay (2026-10-30)

The user felt more input lag after section 17. Measured now, not guessed: `PS2X_RHI_STATS=1` reports **input to GPU
done** per shown frame (Vulkan) - from the input snapshot the game read (`platform::inputSnapshotNs`, stamped on the
pad read and on the frame) to the GPU's end of that frame on the CPU's clock (`VK_KHR_calibrated_timestamps`); the
display adds up to a refresh. gs_hw splits the part before the GPU: input -> queued (game, render worker, GS stage) and
queued -> taken (waiting for the main thread). Laptop (HD 520), quick build, flyover + intro, frame-rate independent:

| | old pacing | section 17 | now |
|---|---|---|---|
| 60 cap: input -> GPU done | 44.5 ms | 50.4 ms | **33.9-35.0 ms** |
| 60 cap: game fps, p95 frame | 59.5, 16.8 | 59.7, 16.9 | 58.7-58.9, 17.1-18.2 |
| 144 cap (GPU bound here) / uncapped | 84 ms, 30 shown fps | 45 ms, 76-80 | **44.6 ms**, 80.9 |

What was wrong, in order:
- **Two clocks.** The game slept to its own deadline, the main thread to its own; a finished frame waited for the next
  host frame - on this machine almost a whole one. Now the main thread's frame paces the game's
  (`ps2HostTick` / `ps2WaitHostTick`, ps2_present.h): at a cap of 60 or more (or none) with frame-rate independent timing.
- **A standing backlog.** Once one frame queued behind another, production and consumption at the same rate kept it
  there for good - every frame a host frame late (input -> queued and queued -> taken both exactly one period). A tick
  counts the frames on their way (posted by the game, not yet taken); with a backlog, at a cap the tick starts nothing (the
  next one starts in time again), GPU or CPU bound it goes when the waiting frame is taken (that frame keeps the GPU fed:
  dropping it measured 36 ms but 77 fps and a p95 of 18.9 ms - judder).
- **Late start.** The game's frame (11 ms here) plus the render worker's and GS stage's tail (5.6 ms) just missed a
  60 Hz host frame. The **frame lead**: the main thread wakes before the next host frame by the frame's build time (the
  95th percentile of recent frames' input -> ready, `gsHwFrameBuildNs`) plus 1.5 ms, refreshes the input
  (`pumpEvents(false)`: key-press edges kept for the frame-start pump, so hotkeys miss nothing) and starts the game's
  frame then: it is ready just in time, on input read just before it started.
- Tried and dropped: a hand-over wait at the GS stage (stalls the pipeline, not the game: 70 fps); a frames-in-flight
  limit alone (1 starves the pipeline - 51-54 fps -, 2-3 change nothing); releasing a backlog's tick late (the backlog
  comes back).
Switches: `PS2X_HOST_PACED=0` (the game's own deadline), `PS2X_FRAME_LEAD=0`, `PS2X_FRAME_LEAD_MARGIN_US=<us>`.
Original timing is paced by the emulated VBlank and unchanged (49.8 ms at 30 fps). What is left at a cap: the frame's
build (~10 ms) and the GPU (~11 ms + recording). On Windows (D3D11) the pacing is the same code; DXGI's default of
three queued frames might add delay when GPU bound there - to measure (the delay report is Vulkan's only so far).

### 20. Linux: PGO, and the write watch (2026-10-30)

- **PGO** (`build.py --opt pgo`): training no longer needs the rig's card copies - `bench.py` starts a new game from
  an empty card when `build/rig/saves/fortbaxter` is missing (`rig.Game.new_game`: Cross until the player is outdoors),
  so the profile covers the city spots and the AI drive as well as the reference scenes (a profile from the scenes alone
  would have marked the driving code cold). Laptop, ThinLTO + PGO against ThinLTO of the same code (a second tree),
  bench alternating twice: game thread over the six spots 9.7 / 10.0 ms against 9.95 / 9.8 ms, the worker and frame
  times alike - no measurable gain here (as on Windows, section 10). ThinLTO stays the default for players.
- **The write watch on Linux** (`ps2_write_watch.cpp`): userfaultfd's asynchronous write-protect over guest RAM
  (`UFFD_USER_MODE_ONLY`, as unprivileged processes get it) and `PAGEMAP_SCAN`, which lists the written pages and
  protects them again in one call (Linux 6.7+). A prototype checked first that a kernel write (`read()` from a file into
  protected guest RAM, as the stream thread does) succeeds and counts. In the game: ~217 pages written per fold,
  0.10-0.16 ms a fold; `VCS_RSL_SKIP_VERIFY=1` over the bench (2.21 M decisions) and the reference scenes (1.35 M):
  **0 wrong**. A/B, same build, alternating twice: render worker 7.83 / 8.68 -> 7.53 / 8.20 ms, but the game thread
  9.30 / 10.30 -> 9.95 / 10.68 ms and fps unchanged: the first write to a page after each fold is a page fault on Linux
  (Windows reads dirty bits), ~220 a frame on the game thread. So it is **opt-in on Linux** (`PS2X_WRITE_WATCH=1`):
  the game thread is the longest CPU stage and on the input-delay path. Soft-dirty bits would avoid per-page work only
  by clearing the whole process's page tables at every fold.
- What is left for the game thread is guest code (64-80% of it, flat): deeper code generation in the recompiler
  (guest registers held in host registers across calls) - a project of its own.

### 21. Stutters while driving: the stutter rig, texture bursts, the level swap (2026-11-02)

**The reports.** Issue #29 (GTX 1060, 2560x1080, MSAA 4x, anisotropic 8x, 60 fps cap): hitches up to 150 ms driving
fast through the city, with the logs to show it - every episode had a burst of texture uploads (38-630 in a frame),
`wait_ms` carried the time, the stall often a frame or two after the burst. Issue #16 (RTX 4070): micro-stutter
whatever the timing and cap, gone under DXVK. Nothing more was found online.

**The rig: `tools/cruise.py`** (the user asked for one that travels through the city at driving speed). The rig's
`cruise` command (src/debug/rig.cpp) puts the player's car, every game frame, at the point of a route `speed x step`
further on, facing along it, with that move speed - streaming, the camera and the renderer get the same load every
run. The default route (tools/routes/city.txt) is a low flight, 35 m over the roofs, through the busiest cells of the
world tour on both sides of the bay: ~6 km at 40 m/s (144 km/h), 140 s, seven Beach / Mainland swaps. Routes from AI
drives were the plan (`cruise.py record`), but the AI cars the rig makes stood more than they drove. The game writes
its per-frame CSV; the report counts hitches (a frame over twice the running median and 8 ms over it), frames over
25 / 33 / 50 / 100 ms, and gives each hitch's texture uploads, decode / create times and the main thread's longest
host frame (new CSV columns `tex_create_us`, `tex_kb`, `tex_decode_us`, `host_max_ms`). The control channel's
brightness probe is off for it (`PS2X_FRAME_STATS=0`): its read-back waits for the GPU every host frame.

**What the hitches were** (the rig, then `VCS_PROFILE_SPIKES`, `PS2X_WAIT_LOG`, `VCS_TRACE_DELAY`):
- **Texture bursts**: a new area brings 100-400 new textures in one frame. The GS stage decoded each - a paletted one
  through the CLUT addressing and TEXA per texel - and the main thread made each one between its draws; with
  anisotropic filtering each was a render-target texture with a `GenerateMips` pass. A 399-texture burst: 52 ms of
  texture creation on the main thread, its longest host frame 77 ms, the game frame 144 ms.
- **The level swap** (the largest, 150-450 ms, all of it the game thread idle): crossing between Beach and Mainland,
  FUN_003C6D08 stops the music and waits in `DelayThread(1000)` steps until the stream says stopped - which the IOP's
  music thread only sees at its next refill IRQ, up to 448 ms later (game-internals.md 9a). The PS2 stood just as long.

**What was done** (each with a switch back):
- Paletted textures decode through a 256-entry table of the converted texels (`GSCpuBackend::paletteTable`; the same
  values - `PS2X_HW_PALETTE_TABLE=0`).
- Anisotropic filtering's mip chain is built on the CPU and the texture made with all its levels in one creation
  (`createTextureLevels`, immutable, no render target; `PS2X_HW_CPU_MIPS=0`).
- D3D11: new textures are made by two helper threads (the device is free-threaded), the mip chain with them; the main
  thread takes each at its `TexCreate` (`PS2X_HW_EARLY_TEXTURES=0`). Vulkan keeps its creation on the main thread (its
  first contents go into the frame's set-up commands).
- The native music driver runs the music thread's step at once for a stop while the stream plays, so the level swap no
  longer waits up to 448 ms for an IRQ (`VCS_MUSIC_STOP_WAIT=1`; the sound replay comparison keeps the IRQ timing).

**Result** (the cruise, `--opt none`, frame-rate independent timing at the 60 cap; all four switches off vs on,
GTX 1080 Ti / i7-7700K):

| | fps | p99.9 ms | max ms | frames > 33 / 50 / 100 ms | hitch time lost a minute |
|---|---|---|---|---|---|
| 3x 16:9, MSAA 4x, AF 8x, before (two runs) | 59.1 / 59.2 | 68.3 / 67.3 | 400 / 365 | 27 / 11 / 5, 23 / 12 / 6 | 799 / 779 ms |
| 3x 16:9, MSAA 4x, AF 8x, now | 59.9 / 59.9 | 33.4 / 33.0 | **46 / 48** | 9 / 0 / 0, 9 / 0 / 0 | **86 / 72 ms** |
| defaults (1x 4:3), before | 59.4 | 35.8 | 448 | 15 / 4 / 4 | 567 ms |
| defaults, now | 59.9 | 31.7 | **45** | 6 / 0 / 0 | **51 ms** |

Pictures: reference scenes with the four switches off vs on - the static scenes identical (0.00), the moving ones
within run-to-run noise; anisotropic 8x, mip chains by `GenerateMips` vs on the CPU: static scenes 0.00, the moving
ones 0.00-0.5 apart from the flyover's tower (timing).

**What is left on the route**: the level swap's own load, one game frame of ~36-46 ms (the .LVZ, its inflate and setup)
per crossing; the largest texture bursts still cost the GS stage ~10-20 ms of decoding (the frame ~45 ms); the rest
of the drive holds 16.7 ms.

### 22. VU0 natives: what repeats out of the loops (2026-11-02)

The uncapped cruise (`tools/cruise.py run OUT --fps 0`, `VCS_PROFILE=10`) puts the VU0 natives at ~9.4% of the game
thread: `matrixTimes3From` 3.7%, `maddBc` 3.4% (called by both), `boxClip` 2.3%. Each multiply-add re-loaded and
re-cleaned (VU operand rules) its matrix row, the broadcast input lane and ACC from memory. The 3x matrix product and
the sector box clip now clean their constant inputs once per call and each matrix row once per matrix, and keep ACC in a
register (stored once at the end); every operation is the same one, ACC still cleaned as an operand.
`PS2X_VU0_VERIFY=1` over a whole cruise: 5.06 M matrix products and 5.56 M box clips, 0 differed. Game thread: 9.4% ->
7.9% for the three; the uncapped cruise 168.3 -> 171.1 fps (`--opt none`).

### 23. The script VM's CollectParameters natively; the RSL skip test's lookups (2026-11-02)

The same uncapped profile, next items on the game thread:
- **FUN_00254B90, CollectParameters** (game-internals.md 11c): the script VM decodes every command's typed arguments
  through it (1,100 call sites; 1.4% of the game thread in guest code). Natively in `src/game/vcs_overrides.cpp`
  (`collectParamsNative`): the same reads of ScriptSpace and the script's locals, FUN_00254FF8's variable rules (timers,
  locals, local / global arrays with the dummy word for an index out of range), the same `*ip` and `$v0`; anything
  outside main RAM runs the original. Check: `VCS_NATIVE_PARAMS_VERIFY=1` lets the original run and compares its words
  with the native decode at the next call - words 1.. only, since a command often writes its result into word 0 (a new
  handle) before the next call. A cruise: 24 M calls, the types checked there int8 3.3 M, int16 0.1 M, packed floats
  2.2 M, zero 2.7 M, locals 1.7 M, globals 0.3 M, global arrays 2.4 M, strings and int32 a few hundred; 40 differed, all
  early, two call sites whose command writes its outputs into the block (a float result, a counter). 1.4% -> 0.6%:
  below what an A/B of the whole frame resolves (game thread 4.79 / 4.80 ms off vs 4.76 / 4.86 on), kept as measured
  in the profile. `VCS_NATIVE_PARAMS=0` = the original.
- **rslworld's `skippable`** (2.4%): per marked block (~2,000 a frame) two `std::unordered_map` lookups and an
  out-of-line call into the runtime per page for its write-watch generation. Now an open-addressing table
  (`FlatMap`: lookups and inserts only) and `ps2writewatch::generation` / `unchangedSince` inline over an exported view
  of the generations: 2.4% -> 1.3%. `VCS_RSL_SKIP_VERIFY=1 VCS_RSL_WORLD_LOG=1` over a cruise: 2,163,873 skip decisions
  would have replayed their recording rightly, 0 wrongly.

Uncapped cruise after 22 and 23: 182-185 fps (from 168), game thread p50 5.2 ms.

**The player's build** (ThinLTO, `--opt lto`; sections 21-23 all off by their switches vs on, the 60 cap):

| | max ms | frames > 33 / 50 / 100 ms | hitch time lost a minute |
|---|---|---|---|
| defaults, before / now | 370 / **45.6** | 17 / 4 / 4 -> 5 / 0 / 0 | 546 / **47 ms** |
| 3x 16:9, MSAA 4x, AF 8x, before / now | 346 / **45.0** | 20 / 9 / 5 -> 7 / 0 / 0 | 666 / **58 ms** |

Uncapped (defaults): 188 fps, frame p50 5.1 ms.

### 24. The level swap's inflate: a 64-bit bit reader, short copies (2026-11-02)

After sections 21-23 the cruise's only hitches on the ThinLTO build are the four Beach / Mainland swaps: one game frame
of 36-41 ms each, about half of it zlib's `inflate_fast` (native since section 14): ~5 MB per swap in ~150 calls,
~20 ms - 247 MB/s. Tried, each exact:
- **A 64-bit bit buffer** refilled 8 bytes at a time at the top of each symbol (a symbol takes at most 48 bits), with
  zlib's own `in` / `bits` still counted byte for byte as zlib pulls them - only counted. zlib's state after a call
  (next_in, bits, the unconsumed bits in hold) follows from the bits consumed, and its loop test reads its own input
  pointer, which is the counted one: so every call leaves zlib's state, not only the same output (`decodeT<Fast>` in
  `src/game/vcs_inflate.cpp`). 247 -> 267 MB/s.
- **Short copies** (most matches are 3-32 bytes) as two fixed-size moves of the first and last bytes instead of a
  `memcpy` call; a repeat at distance 1 as a fill; at distance 8 or more in 8-byte steps (each reads bytes already
  written). Exactly the bytes zlib's byte loops write. 267 -> 270 MB/s.

Check: `VCS_NATIVE_INFLATE_FAST_VERIFY=1` decodes every call with both readers into their own copies of the output and
compares the bytes and the whole state left: a cruise (boot, the swaps, streaming) 1,200+ calls, 0 differ.
`VCS_NATIVE_INFLATE_FAST=0` = the byte-wise reader. The gain is small - about 2 ms of a swap's 40 ms frame: the time is
in the per-symbol decode itself (a literal per iteration, the literal / match branch), where zlib's own bookkeeping has
to run per symbol to stay exact. A bigger step would be multi-symbol tables (libdeflate's), checked the same way.

### 25. Linux: the stutter work on Vulkan (2026-11-02)

Sections 21-24 were made and measured on Windows (D3D11). On Linux:
- **Portable, so already in the Linux build**: the palette table, the CPU mip chains (`createTextureLevels`, implemented
  for Vulkan in 21), the level swap's music stop, the VU0 natives, CollectParameters and the inflate reader - plain C++,
  no platform code. The RSL skip test (23) only runs with write watch, opt-in on Linux (section 20).
- **Texture helper threads (21) were D3D11 only.** Vulkan now has free-threaded creation too: off the recording thread
  the image and its views are made and the pixels copied into a staging buffer of their own (`stage`); the recording
  thread puts the copies into the set-up commands at its next submit (`drainStaged`), before anything recorded can use
  the texture. A texture released off that thread is never bound: its frees wait (`Core::orphans`) for the next submit
  and go with that frame. Three cruises with it on: no Vulkan errors in the logs.
- **Measured** (the cruise from a copy of the player's card - the rig's `fortbaxter` card is on the Windows machine only;
  quick build, defaults, i7-6600U / HD 520, three runs each, alternated, the laptop warming up over them: hitch time
  818-1,576 ms a minute either way). What holds in every run: in frames with 50+ new textures the main thread's
  longest host frame is ~3 ms shorter with the helpers (27-29 vs 30-32 ms) - its creation cost was ~8 ms a 350-texture
  burst, against D3D11's 52 - while the GS stage's decode is ~2.5 ms longer (7.4-7.9 vs 3.9-6.0 ms: two helpers on a
  2-core CPU take it from the game's threads), and such frames over 20 ms: 23-29 with vs 20-23 without. No gain here,
  so with Vulkan the helpers are off unless asked for (`PS2X_HW_EARLY_TEXTURES=1`); D3D11 keeps them on. To measure on
  a 4+ core machine before changing that default.
- **What the cruise shows on this laptop**: the largest hitches are game-thread frames of 58-76 ms with nothing to
  upload - the level swaps on a slower CPU (Windows: 36-46 ms) - and frames held behind the GPU (`wait_ms` 30-60).

### 26. Linux: hitches driving in the city (2026-11-02)

The user felt hitches driving around the city on the laptop (i7-6600U, 2 cores / 4 threads, HD 520, 15 W shared by
both; the 60 cap with frame-rate independent timing, 1x, the window maximised at 1920x993), apart from the level swaps.
The cruise from the player's card shows them: 120-230 frames over 33 ms in 140 s.

**What they are.** ~70% of the slow game frames are 33.3 ms (one 60 Hz slot missed) with the game thread only ~11 ms
busy and ~20 ms waiting for its tick: the main thread's host frame ran over 16.7 ms. New: `PS2X_HOST_SPIKES=<ms>` (the
main loop's phases and its CPU time per slow frame; Vulkan: the frame's waits, draws, binds, pushes, CPU time in
`prepareDraw` / `vkCmdDraw`). In those frames the main thread either
- spends 16-24 ms of its own CPU executing one game frame (`UploadFrame`: wall ~ CPU, so not blocked or preempted) -
  dense views, 1,300-2,200 draws at ~4.5 us each, almost all of it in Intel's driver (`vkCmdDraw` ~2 us, a pipeline bind
  ~2.5 us; 40-60% of draws change pipeline), or
- waits 10-20 ms for the GPU fence: the GPU's frame averaged 13-15 ms (`PS2X_RHI_GPU_TIME`), so heavier views pass
  16.7. At 2x the game's frame takes 3.6x as long: the GPU is bound by pixels, not draws.
Ruled out on the way: device memory churn (`PS2X_RHI_LOG_MEMORY=1`: 6 allocations a run, all at boot), new pipelines,
readback waits, swapchain acquire, texture creation (section 25), the specialised shaders' pipeline count
(`PS2X_HW_SPECIALISE=0`: the same binds per draw).

**What was done** (each with a switch back):
- **No shader depth on Vulkan.** The GS pixel shader wrote its depth (SV_Depth) for every draw - GL's fix for its NDC
  precision (PS2RECOMP_PATCHES.md), not needed with D3D / Vulkan's 0..1 depth: the rasterised value is the same vertex
  depth interpolated linearly in screen space. A shader depth turns early depth rejection off, so every hidden pixel of
  the city's overdraw was shaded and textured. Pixel shaders without it (`drawPSNoDepth`, SHADER_DEPTH=0): the game's
  frame 10.7 -> 9.3 ms of GPU. Reference scenes: static ones as before (0.02, and the map's player arrow), moving ones
  within run-to-run noise, the ground decals intact. Default with Vulkan; on D3D11 since 2026-11-03, when the shader
  depth turned out to hide the game's fire (game-internals.md 6u; `PS2X_HW_SHADER_DEPTH=1` / `0` forces either way).
  within run-to-run noise, the ground decals intact. Default with Vulkan; D3D11 kept the shader depth until a Windows
  scenes compare (`PS2X_HW_SHADER_DEPTH=1` / `0` forces either way) - dropped there too on 2026-11-04 for issue 4 (fire
  hidden on AMD GPUs; DECISIONS.md).
- **Constants written only when they change** (`gs_hw` `updateConstants`): 45% of the draw constants' and 63% of the
  native constants' writes were the same bytes as the draw before; each was a ring slice and a descriptor push.
  Descriptor writes ~2,900 -> ~1,700 a frame. `PS2X_HW_CB_DEDUPE=0`.
- **Redundant state not recorded** (Vulkan): viewport, scissor, blend constants and vertex / index buffers only when they
  differ from what the command buffer has (the renderer sets them before every draw; each recorded one made the driver
  send that state again). ~9% less CPU per draw in the slow frames. Static scenes identical (0.00). `PS2X_RHI_REDUNDANT=1`.

**Result** (the same binary, all three off vs on, two runs each alternated, the laptop warm): GPU frame 13.2 / 13.1 ->
11.9 / 11.9 ms; the main thread's frame execution (`gl_ms`) 9.1 / 9.7 -> 8.3 / 8.3 ms; frames over 33 ms 191 / 228 ->
189 / 172. Real, but the hitches remain: in the dense views the laptop's CPU and GPU are both at the 60 Hz budget.

**Next, for this class of machine:** the driver's per-draw CPU on the main thread - fewer pipeline variants (blend and
depth state as dynamic state, VK_EXT_extended_dynamic_state3), textures through one descriptor array instead of a push
per draw, or the frame's commands recorded off the main thread; on the GPU, the window pass (1.2-1.5 ms at 1920x993)
and the bloom / trails (~3.7 ms).

### 27. Linux: the main thread's Vulkan cost per draw (2026-11-02)

After section 26 the main thread's slow host frames were mostly its own CPU in Intel's driver (~4.5 us a draw). What
changes between draws (`PS2X_RHI_STATS=1` now splits pipeline binds and descriptor writes): 450-650 pipeline binds a
frame, two thirds of them only the depth state (test / write / compare), the rest shader changes (the vertex kinds and
dual-source variants - `PS2X_HW_SPECIALISE=0` changes nothing); ~1,000 descriptor writes (two thirds constant buffers).
Mesa 25.2 here has extended dynamic state 1-3, shader objects and descriptor buffers.

- **Depth state as dynamic state** (core Vulkan 1.3): pipelines that differ only in depth share one VkPipeline (the
  device's cache keyed by everything else), and the depth state is set per draw when it differs from what the command
  buffer has. No change in gs_hw. Binds 450-650 -> 140-270 a frame, nearly all of them shader changes now.
  `PS2X_RHI_STATIC_DEPTH=1` = the depth state in each pipeline.
- **Vertex buffers copy what was written**: the renderer's dynamic vertex buffers are sized for the largest frame seen,
  and each frame's ring slice copied the whole capacity. Now the bytes the last update wrote (WRITE_DISCARD: the rest is
  undefined; constant buffers stay whole - their descriptors cover the buffer). Uploads 3.3-4.2 -> 1.4-2.9 MB a frame,
  the binding step 1.0-1.5 -> 0.4-0.7 ms. `PS2X_RHI_FULL_COPY=1`.
- New `VCS_PROFILE_RAW=<file>` (Linux): the samples dladdr cannot name, for llvm-symbolizer - gs_hw and the RHI live in
  anonymous namespaces. The main thread's busy samples now: Intel's driver 46%, libc (copies) 25%, ours 28% - of that,
  `RhiExecutor::draw` 39% (mostly its `m_meshes` / `m_textures` lookups: node-based maps of thousands), `prepareDraw` 25%.

Checked: Vulkan validation over the reference scenes (no errors; the no-depth shaders' unread vertex output is a
performance warning), scenes against section 26's: static ones and two of the three flyover shots identical (0.00).

**Result** (the same binary, both off vs on, two runs each alternated): the main thread's frame execution (`gl_ms`)
8.48 / 8.47 -> 7.09 / 7.49 ms; frames over 33 ms 86 / 89 vs 82 / 96 - at the laptop's state that day the hitch count did
not separate. With `PS2X_HOST_SPIKES=20`: main-thread frames over 20 ms 61 -> 24 (its own CPU 39 -> 14, the GPU fence
12 -> 7). What remains of the ~70-90 frames over 33 ms: frames where the game thread itself takes 24-26 ms (guest code),
texture bursts (~30: the GS stage's decode), and main-thread frames just over 16.7 ms.

**Next here**: the per-draw map lookups (a flat table, or the resolved pointer carried in the command), the constant
buffers' descriptor pushes (dynamic offsets in a set of their own: the SPIR-V's set for cbuffers, a set cache), and the
game thread's own slow frames (`VCS_PROFILE_SPIKES`).

### 28. Linux: the game thread's slow frames (2026-11-02)

After section 27 the cruise's slow frames on the laptop include 40-75 a run where the game thread itself takes 24-26 ms
(the CSV's `game_ms`, the host-tick wait not in it). Looked at with the profiler's spike mode and `VCS_PROFILE_RAW`:
- They are not waits for the render side: `PS2X_RENDER_THREAD_LOG=1` shows no fences and almost no full queues;
  `PS2X_WAIT_LOG=5` shows no scheduler idling during the drive. Their samples are a flat spread of game code (streaming in
  a new area, building texture uploads, game logic) with our host code on top - no single cause.
- **A profiler bug (Linux, fixed):** a host function dladdr cannot name - a hook in an anonymous namespace installed
  with replaceFunction - was taken for generated code with a 1 MB window, so the host code laid out after a hook was
  charged to the hooked guest function. `FUN_003298D8` (texture upload REFs) showed 5.3% of the game thread that way;
  its hook really costs ~270 cycles a call (~0.1 ms a frame). Generated functions are exported (-rdynamic), so an unnamed
  one is never generated code now. With that, the game thread's samples on the cruise: guest code 27%, our host code 37%
  - the VU0 natives `boxClip` / `matrixTimes3From` (~1,100 cycles a call, ~11 M calls each a run: ~0.8 ms a frame) and the
  RSL observer (`closeBlock`, `observe`, `flattenBlock`, `settleRegion`, the page snapshots) about equal - and waits.
- **Tried, not kept:**
  - `FUN_003298D8` natively while a material cache is filled (40-70k calls a second, all going to the original): the
    same bytes (3.2 M calls compared as the original returned; game-internals.md 6i has what it writes) but the cruise
    hitched more - frames over 33 ms 97-126 against 52-76 in four runs each way, both orders, isolated from the other
    change. Most likely the emulated EE clock: the recompiled code advances it as it runs, and ~200 guest instructions
    55k times a second no longer did, which moves timers / interrupts against the game's work. Average game time did not
    drop either.
  - The page snapshots skipped without write watch (they only serve the skip test, off on Linux): no change in game time
    or hitches.

**End to end, sections 26-27 together** (2026-11-03, the same binary with all their switches back vs the defaults, two
runs each alternated, the laptop cool): frames over 33 ms 61 / 61 vs 66 / 65, over 50 ms 12 / 12 vs 11 / 14; GPU frame
13.7 / 13.4 -> 11.9 / 11.9 ms; the main thread's frame execution 7.3 / 7.3 vs 7.4 / 7.1 ms; game thread 10.0 vs 9.8. So the
GPU saving holds; the main-thread saving of 27 (8.5 -> 7.1-7.5 ms) showed only with the laptop warm, when the CPU was the
limit; the hitch count follows the machine's state (133 the first morning, 120-230 warm, ~60 cool) more than these
changes.

**Next here**: the VU0 natives' remaining cost (register copies in and out, the per-operation VU float rules), the RSL
observer's per-block work, and natives that keep the guest clock's accounting (a native step must charge the cycles the
original would have run, or the game's timing moves - worth checking for the natives already in).

### 38. Optional PCSX2 PNG texture packs (2026-10-31)

The shared texture cache can replace a sampled texture with a PCSX2-named PNG (`docs/TEXTURE_PACKS.md`). Pixel
and palette hashing only runs for cache misses whose format/size occurs in the pack; matches/misses are memoized.
PNG decoding is on a worker, GPU images shared by pack identity, originals used while a decode is pending.

Windows/D3D11, same quick build, two sequential `bench.py` runs from empty isolated cards, 60 fps independent
timing, VSync off, 1x, MSAA/anisotropy off, default 512 MiB replacement cache. Off -> on, milliseconds:

| Spot | Game | Render worker | GS stage |
|---|---|---|---|
| Fort Baxter | 3.88 -> 4.03 | 1.55 -> 1.52 | 1.20 -> 1.30 |
| City 575,175 | 2.77 -> 2.98 | 0.50 -> 0.50 | 0.40 -> 0.47 |
| City -675,1425 | 5.03 -> 4.65 | 1.00 -> 0.82 | 0.80 -> 0.70 |
| City 1325,-325 | 3.62 -> 3.80 | 2.73 -> 2.88 | 3.05 -> 3.42 |
| City -1425,-575 | 4.05 -> 3.83 | 0.53 -> 0.50 | 0.47 -> 0.47 |
| AI drive | 5.50 -> 5.58 | 3.32 -> 3.32 | 2.95 -> 2.97 |

Both runs held 60.0 fps at all spots (16.7 ms). This is one capped pair with changing traffic and the first mission
running, not a measurement of maximum frame rate or a precise overhead claim. Outputs:
`build/bench/texture_pack_final/{0,1}/bench.json`. The original pre-change empty-card benchmark is discarded:
`rig.Game.new_game()` previously accepted the title flyover's area 0 and advancing frames before a player existed.

A 64 MiB cache stress capture exposed eviction on empty alternate VBlanks at original 30 fps: active HUD images
were repeatedly decoded (938 loads for 25 unique files over the scene sequence). Eviction now protects the current
and two preceding frames. The targeted five-location 64 MiB / bilinear check loads 25 distinct files, 58 image
loads including later reloads after changing views, no per-VBlank churn or failures. The active working set is
protected even when it exceeds the budget. All 160 PNGs decode in the standalone check; pack pixels total 805 MiB
at RGBA8 before mips, so loading on demand matters.

### 39. The player's mods while driving: larger streaming memory, VC cars, an HD pack (2026-11-03)

The player saw the game lose a lot of speed with their mods (FORK.md T10). `cruise.py run` (144 fps cap, D3D11, the
quick build, `build/rig/saves/fortbaxter`), each from its own card copy, the mods through test folders of junctions
(`build/bench_mods` all, `build/bench_cars` the VC cars only, `build/bench_tex` the HD texture pack only):

| Run | fps | p95 ms | p99 ms | hitches | excess ms / min |
|---|---|---|---|---|---|
| no mods, PS2 streaming memory | 142.3 | 7.2 | 9.3 | 20 | 160 |
| no mods, 30 MB streaming memory | 141.7 | 7.3 | 10.8 | 30 | 200 |
| the VC cars (Fixed Xbox Vehicles) | 132.5 | 11.4 | 16.4 | 160 | 854 |
| the HD texture pack | 134.5 | 10.7 | 15.7 | 207 | 1100 |
| the HD texture pack, its images made off the main thread | 140.6 | 7.4 | 13.3 | 31 | 227 |
| all the player's mods, the same | 131.1 | 12.2 | 16.4 | 163 | 880 |

- **The streaming memory itself costs nothing measurable** (the 30 MB run is within the runs' noise).
- **The HD pack's hitches**: its DDS images (with their mip levels, 16 with anisotropy) were created on the main
  thread when the GS stage first met the texture. The pack's ready images now go through the same early-creation path
  as decoded textures (`gs_hw.cpp` `makeReplacementEarly`, the helper threads; PS2RECOMP_PATCHES.md): 207 -> 31
  hitches, p95 10.7 -> 7.4 ms.
- **The VC cars** stay the cost: the main thread's frame phase rises to ~11 ms in traffic, ~7 us per draw against 4.5
  for VCS's cars - VC's models have many small materials (one draw and one texture bind each; the conversion already
  merges parts sharing a texture and colour). Next: fewer state changes per car (a texture atlas per converted car),
  measured the same way.
- Outputs: `build/cruise/t10_{nomods,30only,cars,cars_noaa,tex,mods}`, `t10b_{tex,mods}` (after the pack change).

### 40. PC mods: their conversion at boot, an HD weapon's frame cost (2026-11-03)

- **Conversion at boot** (src/game/vcs_stream.cpp): the mod loader converts PC `.dff` / `.txd` once, on the stream
  thread, before the game's first read, while the game waits. One file at a time, the player's mods took ~5.3 s
  (160 car files ~4.1 s, 22 weapon files ~1.2 s). Now they convert on every core first (`[mods] N PC file(s) ready on
  T thread(s)`): 194 files in **1.7 s on 16 threads**. The converters share no mutable state and the disc image is
  mapped memory, so concurrent reads are safe.
- **An HD weapon in view** (`HD Weapons`; Vic holding it, the free camera 1.7 m away, uncapped, D3D11, quick build):

  | Weapon | fps | frame ms | game ms | worker ms | GS ms | draws |
  |---|---|---|---|---|---|---|
  | VCS's minigun / HD (12.5k triangles) | 180.7 / 154.9 | 5.56 / 6.62 | 4.92 / 5.40 | 4.04 / 4.98 | 3.94 / 5.02 | 1767 / 2158 |
  | VCS's chainsaw / HD (12.2k triangles) | 188.2 / 134.6 | 5.32 / 7.48 | 4.66 / 5.80 | 3.80 / 6.32 | 3.82 / 5.86 | 1777 / 2668 |

  The cost is the strips, then the draws. The HD chainsaw is faceted: every triangle has its own normals and UVs, so
  no two triangles share a vertex. Its 12,220 triangles become strips of one triangle each, 61,098 strip vertices
  (5 per triangle); welding identical vertices first would save 6 %. The PS2 meshes are batches of ~70 vertices, and
  each batch is one native draw with its own mesh and constants: +891 draws, ~2.4 us each over the game thread
  (decoding), the GS stage and the worker. The VC cars pay the same way (section 30). Next, in the native path: one draw
  for consecutive batches of one mesh with the same state and constants (their meshes joined, or one buffer per
  element), measured here and on the cruise.
- Since then (2026-11-03): the rasterised depth on D3D11 (game-internals.md 6u) took most of the HD weapons' cost - it
  was GPU overdraw without early depth rejection: chainsaw 208 -> 189 fps, minigun 188 -> 172 (was 188 -> 135 and
  181 -> 155); the joined draws (section 32) the rest of the per-draw cost.

### 32. Native draws joined (2026-11-03)

On this machine (Ryzen 7 5800X, Radeon RX 7700 XT) the VC car mods cost the main thread, not the GPU: a profile of
MainThread on the cruise had ~40% in AMD's D3D11 driver and the kernel's submit / sync calls, the draw executor 4%. The
native draws are one per VU1 batch (~70 vertices); counted on the cruise, **50%** had the same state, texture, kind and
constants as the draw before - the batches of one mesh of one model. `gs_hw.cpp` (SubmitNative) now joins those: while
nothing else is recorded after a native draw, the next one of the same state and constants joins it, the strips
linked by two repeated vertices (degenerate triangles; the rasteriser does not cull); the joined mesh is cached by its
parts' keys, its creation reserved ahead of the draw and filled when the group ends (or left empty when cached).
`PS2X_HW_NATIVE_MERGE=0` draws one per batch.

| Cruise (ThinLTO) | fps | p95 ms | p99 ms | hitches | worst ms |
|---|---|---|---|---|---|
| VC cars, 144 cap, one draw per batch | 130.9 | 11.8 | 17.7 | 199 | 107.8 |
| VC cars, 144 cap, joined | **138.0** | **8.9** | **13.9** | **44** | **37.0** |
| no mods, uncapped, one per batch / joined | 192.1 / 199.2 | 8.4 / 8.2 | 10.5 / 9.3 | | 59.5 / 34.4 |

(No mods, uncapped, run to run: 179-200 fps either way.) Reference scenes with and without: the static ones identical
(loading 0.01, pause map 0.00), the moving ones within run-to-run noise; `fire_check` passes. The player, playing it:
"o jogo melhorou muito os engasgos, praticamente inexistentes".

### 33. Object distance (2026-11-03)

Graphics > Draw distance > Object distance (game-internals.md 9h) scales the entities' LOD and stream distances; the
city's sectors are not entities and cost the same. The cruise (no mods, uncapped, ThinLTO, one run each):

| Cruise | fps | p50 ms | p95 ms | p99 ms | hitches | worst ms |
|---|---|---|---|---|---|---|
| Object distance 100 % (the game's) | 189.0 | 4.86 | 8.26 | 9.86 | 39 | 36.0 |
| Object distance 400 % | 177.5 | 5.23 | 8.46 | 10.64 | 53 | 41.0 |

~6% at the maximum - more entities through SetupEntityVisibility and drawn (at Vice Point beach the visible list
grows from 1 to 17-20), and more models streamed (texture uploads the same, 168 a second).

### 34. Dense crowds (T2's population, 2026-11-04)

The player's route (Viceport docks -> Little Havana -> Downtown and back, every population slider at 100, uncapped,
ThinLTO; `build/analysis/t2_scratch/route_probe.py`) ran Little Havana and Downtown at 33-63 fps: the game thread 15-27 ms,
the render worker 8-16 ms but ~58 % idle. An inclusive profile (`VCS_PROFILE_INCLUSIVE=1`, new) put CWorld::Process at
~49 % of the samples: collision ~18 % (CPhysical::ProcessCollision `FUN_00348d40` -> `FUN_0034fd60` ->
`FUN_002b8ed0`), the random peds' ProcessControl ~16 %, the clump animation update ~8.5 %, the entity render setup ~10 %.
The simulation is the game's own single-threaded code (ordered collision responses, the allocator, animation callbacks):
not something to run on several threads as it is.
- **Crowd LOD** (far random peds every second / third frame, the animation advanced by the frames skipped; the
  root-only update out of the camera's cone): up to ~10 %, often within the noise - most peds were not far.
- **The crowd around the player** was the cost: AddToPopulation's ring out of view is a fixed 10-20 m, and with the
  larger caps it took most of them (92 of 152 within 30 m). Scaled with the population distance: Little Havana
  124-127 fps (7.2 ms game), Downtown 76 fps (12.2 ms), the rest of the route 124-240 fps.
- Next, if needed: the clump animation natively and on worker threads (`build/analysis/t2_agents/anim.md`: ~0.8-1.4 ms
  in the densest frames), PGO for the release.
### 29. Windows: llvm-mingw against clang-cl (2026-11-03)

The same commit built both ways (DECISIONS.md 2026-11-03): clang-cl 23 + MSVC's STL (14.29) and llvm-mingw 20261020
(clang 23.1.4, libc++, UCRT). The compiler version is the same, so this measures the ABI, the C++ library and the
linker driver. `tools/bench.py`, 60 fps, the i7-7700K desktop with its usual background load; game thread ms.

| Spot | clang-cl quick | llvm-mingw quick | clang-cl ThinLTO, median of 5 | llvm-mingw ThinLTO, median of 5 |
|---|---|---|---|---|
| fortbaxter | 4.9 | 4.7 | 5.10 | 5.35 (+5%) |
| city_575_175 | 3.6 | 3.6 | 3.70 | 3.95 (+7%) |
| city_-675_1425 | 5.2 | 5.2 | 5.62 | 5.60 (0%) |
| city_1325_-325 | 4.3 | 4.1 | 4.83 | 5.45 (+13%) |
| city_-1425_-575 | 4.6 | 4.8 | 4.88 | 6.22 (+28%) |
| drive | 6.9 | 7.0 | 7.70 | 8.77 (+14%; worker / GS stage +14% too) |

The quick builds (one round each) are level. The ThinLTO rounds alternated (clang-cl, llvm-mingw, ...) so the
machine's drift falls on both, and llvm-mingw is slower in nearly every round; single rounds spread by 20-60%.

The sampling profiler over a whole bench run (57k samples each, `VCS_PROFILE=5`) puts the difference in the C++
library and its calls into Windows, not in the generated code (guest share 22.0% / 21.6%):

| Host function, share of the game thread's samples | clang-cl | llvm-mingw |
|---|---|---|
| `std::chrono::steady_clock::now` | 0.00% (inline: QueryPerformanceCounter) | 1.07% (libc++'s, out of line) |
| `RtlSleepConditionVariableSRW` (waiting) | 0.41% | 1.59% |
| `NtGetWriteWatch` | 0.02% | 0.49% |
| `memcmp` | 0.00% (inlined) | 0.38% |
| `GetLastError`, `RtlNtStatusToDosError`, `system_clock::now`, `GetSystemTimePreciseAsFileTime` | 0.09% | 0.70% (libc++'s timed condition-variable waits) |

About 4% of all samples, which is ~12% of the game thread's busy time (it works ~5 of 16.7 ms): the size of the gap.
Not the cause: C++ exceptions (the scheduler's `EeDispatcherTransfer`: the quick builds are level), TLS (llvm-mingw
uses native TLS), libc++ hardening (off: `_LIBCPP_HARDENING_MODE_DEFAULT` is NONE).

**The gap, closed (same day).** `VCS_PROFILE_CALLERS` named the callers, and a 30-line test program
(`wait_until` / `wait_for` / `steady_clock::now` in a loop, built both ways) showed what libc++ does on Windows:

- Its timed waits (`__libcpp_condvar_timedwait`) convert the deadline to `system_clock` and truncate what is left to
  whole milliseconds, so with under 1 ms left `SleepConditionVariableSRW(0)` returns at once and the wait loops:
  305 wake-ups in one 1 ms `wait_until` (MSVC's STL rounds up: 1). The EE scheduler's pacing waits
  (`processPendingEvents`, `waitForNextEvent`) spun their last millisecond every time, and the GS stage drain's
  `wait_for(1 ms)` guard was a busy loop - that was the `system_clock::now`, `GetLastError` and
  `RtlSleepConditionVariableSRW` samples, and a core taken from the worker threads' hyperthread siblings.
- `steady_clock::now` is out of line with two 64-bit divisions: 34 ns against MSVC's 15 (inline, a multiply for the
  10 MHz counter). The hot caller: the IOP catch-up in `advanceIopEeCycles`, from `checkpointDue`.
- `recursive_mutex` is a CRITICAL_SECTION (MSVC's: an SRW lock): the GS front end's state lock, taken for every GIF
  packet, packed kick and native submit, 0.67% of the GS stage's samples in `RtlEnter/LeaveCriticalSection`.
- Not differences: `memcmp` is UCRT's `memcpy` named by the nearest export (no symbols for ucrtbase); the memcpy family
  adds up the same (GS stage 1.1% clang-cl, 1.0% llvm-mingw). `GetWriteWatch`: the same folds (~300 per 5 s) at the
  same cost (0.17 / 0.18 ms each, `PS2X_WRITE_WATCH_LOG=1`) - the profile's difference was noise.

`runtime/ps2_host_std.h` (PS2RECOMP_PATCHES.md): `ps2x::hostNow()` (QueryPerformanceCounter, the frequency read once,
the same values as `steady_clock::now`), `waitUntil` / `waitFor` (`SleepConditionVariableSRW` with the timeout rounded
up, on the native handles) and `RecursiveMutex` (a `std::mutex` - an SRW lock - with an owner and a depth). On Windows
with libc++ only; with MSVC's STL and on Linux they are the standard ones. The runtime and `src/game` read the clock
through `hostNow`; the timed waits on the game thread, the GS stage, the render worker and the streamer go through
`waitUntil` / `waitFor`.

ThinLTO, median of 5 alternating rounds each, game / worker / GS stage ms:

| Spot | clang-cl | llvm-mingw, the clock and waits | llvm-mingw, + the lock |
|---|---|---|---|
| fortbaxter | 4.05 / 1.75 / 1.60 | 4.05 / 1.80 / 1.65 | 4.03 (-0.5%) / 1.77 / 1.65 |
| city_575_175 | 3.05 / 0.50 / 0.50 | 3.15 / 0.50 / 0.55 | 3.12 (+2.3%) / 0.50 / 0.55 |
| city_-675_1425 | 4.67 / 0.88 / 0.72 | 4.85 / 0.82 / 0.72 | 4.67 (0%) / 0.80 / 0.68 |
| city_1325_-325 | 3.60 / 2.68 / 3.42 | 3.70 / 2.80 / 3.52 | 3.68 (+2.2%) / 2.80 / 3.58 |
| city_-1425_-575 | 4.22 / 0.75 / 0.57 | 4.30 / 0.65 / 0.60 | 4.40 (+4.3%) / 0.72 / 0.60 |
| drive | 6.05 / 4.02 / 4.30 | 6.18 / 4.30 / 4.70 | 5.93 (-2.0%) / 4.18 (+4%) / 4.53 (+5%) |

(The clang-cl column is the last set of rounds; the first set's was within 0.1 ms of it. Both builds are ~20% faster
than the morning's table above: the machine's background load, not the code - the clang-cl build has no change on
its path.) The game thread is level, -2% to +4% by spot inside the round-to-round spread; the worker and the GS stage
are within ~5% while driving (0.15-0.2 ms, the same as the spread between rounds). So llvm-mingw became the default
(DECISIONS.md 2026-11-03). Left, if it ever matters: the GS stage's remaining few percent (no single symbol stands out
in its profile any more), and the IOP host's / SIF RPC's `recursive_mutex`es (rare calls with the native IOP).

### 30. Density and draw distance: what they cost (2026-11-07)

`tools/world_check.py` (quick build, hidden, pinned to 30 fps; the spot city_-675_1425 at noon; perf means of 3
one-second readings). The numbers move with what walks past, so read them as a size, not a figure:
- **Defaults**: the module reads two pools and writes nothing (values already equal): no measurable cost; scenes with
  it on and off (`VCS_WORLD_DETAIL_HOOKS=0`) give identical static frames.
- **Pedestrian density 300%**: about 50% more peds (22-24 -> 34-36); game thread within the spread (7.7 -> 8.0 ms in
  one run, 8.5 -> 7.9 in another).
- **Draw distance**, game / worker / GS stage ms and draws over three runs: 100% 6.0-8.2 / 2.1-4.2 / 1.8-3.3, 530-1330
  draws; 300% 7.2-8.7 / 3.5-5.8 / 2.5-4.5, 1080-1870 draws. Roughly +1 ms game thread, +1.5 ms worker, +1 ms GS stage
  at 300% with people about; in an emptied street +9% draws. The packet buffer's peak while driving stays 170-220 KB
  of 921 KB (the game drops sectors below 74 KB free), so the setting is applied as it is, with no step back.
- Not measured yet: the cost with the optimised (`lto`) build and at 144 fps (bench.py with `VCS_DRAW_DISTANCE=300`).

### 31. Memory: the RSL recordings get a limit (GitHub issue 115, 2026-11-10)

**The report.** Task Manager showing `vcs.exe` at 5,291 MB on a PC with 8 GB and an Intel HD 4000 (which takes its
video memory from the same 8 GB); a screenshot only - no log, and not how long the game had run.

**The cause.** The RSL replay's recordings (FULLY_NATIVE.md steps 3-5: a marked world / model block processed once,
its UNPACKs, MSCALs with their meshes and DIRECTs kept and replayed) are keyed by the block's guest address and
length, and nothing ever dropped one. The summary at the top and section 14 took them for bounded by the world. They
are not: the game streams a model back in at another address, and the packets it builds itself land at other places
in the packet buffer, so new keys keep coming for as long as the player moves about. `g_recordings` only grew; the
game thread's maps for the skip test (a page snapshot and a confirmation per key, the "flattenable" notes) with it.

**Measured** with `tools/memcheck.py` (new): the Fort Baxter card, hidden, 60 fps frame-rate independent timing, an
AI-driven car moved to the next of 16 spots across the map every 30 s; two games side by side; quick build, the dev
machine's `build/vcs.ini` (3x). The figure is the private working set, Task Manager's Memory column, in MB:

| run | start | 5 min | 10 min | 15 min | trend over the second half |
|---|---|---|---|---|---|
| no limit (as it was) | 245 | 525 | 630 | 842 | +39.9 MB a minute |
| recordings off (`VCS_RSL_WORLD=0 VCS_RSL_MODELS=0`) | 205 | 298 | 295 | 316 | +0.2 |
| limit 256 MB (the default now) | 241 | 442 | 587 | 631 | +5.1 (the limit was reached after about 8 minutes) |
| limit 64 MB | 243 | 445 | 423 | 451 | +3.2 |

Without a limit: 23,872 recordings after 15 minutes, ~23 KB of the process's memory each (14 KB of it their own
data as the heap holds it), and no sign of settling: the second round over the same 16 spots added 85% as many as the
first. 2.3 GB an hour on this route; a player's own
driving streams less than a move every 30 s, so 5.3 GB is a session of a few hours.

**The limit** (`src/game/vcs_rsl_world.cpp`, `trimRecordings`). Each recording knows its bytes (as the heap holds
them) and the chain that last used it. At the end of a chain, when the recordings hold more than
`VCS_RSL_RECORDINGS_MB` (256; 0: no limit, as before), the least recently used are chosen until three quarters of the
limit are left - none that was used in the last 120 chains, so a limit smaller than what one place needs (~36 MB
standing in the city) does not drop and record the same blocks every frame.

Dropping takes two steps, because of step 4's skip: the game thread sends a block without its bytes when its pages
are unchanged since a copy the worker confirmed its recording for, and the worker's fall-back without a recording
reads the block from guest RAM - while the game thread runs on. So the worker first takes its confirmation back (an
entry in the confirmations it hands over at each chain's end); the game thread applies it at its next kick, before
any skip decision, and names the batch in that chain's table. From that chain on nothing skips the block unless the
worker confirmed it again, which is a use - and a use keeps the recording. At the end of that chain the ones still
marked are freed, 0.2 ms of them a chain (thousands of recordings, each as many frees as it has ops: 256 at once
took up to 10 ms in a quick build). The game thread's own maps are bounded with it: a withdrawn confirmation is erased
(`FlatMap` got an erase that moves the run back), and past 16,384 page snapshots those no chain asked for in 1,800
chains go, with their "flattenable" note - such a block is copied once and drawn by the packet path once when it
comes back, as on its first frame.

**What it costs.** A dropped recording that is needed again is recorded again (one pass through the VIF interpreter
instead of a replay); `VCS_RSL_WORLD_LOG=1`'s new `memory:` line counts them.
- At 256 MB on the route: 8,792 dropped in 3 sweeps over 15 minutes, and as many blocks recorded as with no limit
  (world 11.7k against 10.8k, model 10.4k / 12.4k, other calls 4.8k / 5.2k - the AI never drives the same way twice).
- At 64 MB: 30,827 dropped in 28 sweeps, twice the world blocks recorded (20.4k). At 24 MB, less than one place in the
  city needs: 19,527 dropped in 6 minutes, 44% of them recorded again.
- On the worker, at a chain's end, with the game alone on the machine (the stutter rig at 24 MB, 10,119 dropped in 23
  sweeps): the slowest sweep (the scan and the sort) 0.31 ms, the slowest slice of frees 0.34 ms, the slowest single
  recording 0.23 ms (2,628 ops, 2 MB). With two or three games side by side the worst were 0.5-2.8 ms and 17-31 ms -
  and in the scenes run 1.4 ms for a recording of 10 ops: the thread waiting (the scheduler, the heap's lock), not
  the work.
- The stutter rig (`tools/cruise.py`, section 21: the fixed route at 144 km/h, 60 fps cap), no limit against 24 MB:
  p50 16.7 / 16.7, p95 16.9 / 17.0, p99 17.7 / 17.7, p99.9 33.5 / 32.7, longest 75.5 / 70.0 ms; hitches 12 / 7; frames
  over 25 / 33 / 50 ms 25 / 14 / 3 against 19 / 8 / 1 (a second run at 24 MB: 21 / 11 / 0, hitches 8, longest 44.3).
  The same within what two runs differ by; the hitches are the known ones (the level swap's 40 ms on the game thread,
  texture bursts). Not measured: uncapped, above 100 fps, where the worker is the limit.

**Checked.**
- No skipped block was ever rebuilt from guest RAM: 12.3M / 15.5M skipped blocks in the 15 minutes at 256 / 64 MB.
- With the limit at 24 MB, 6 minutes of the route each: `VCS_RSL_SKIP_VERIFY=1` 4,872,657 skip decisions, 0 wrong
  (13 recordings kept because they were used again before they were freed); `VCS_RSL_WORLD_VERIFY=1` 7,322,903
  recordings the same as the packet path, 0 differ.
- 40 minutes of the route, three games side by side (so ~50 fps each), MB every five minutes and the trend over the
  second half:

  | run | 5 | 10 | 15 | 20 | 25 | 30 | 35 | 40 min | trend |
  |---|---|---|---|---|---|---|---|---|---|
  | limit 64 MB | 387 | 453 | 480 | 461 | 459 | 470 | 461 | 484 | +0.02 MB a minute |
  | limit 256 MB (the default) | 397 | 559 | 623 | 644 | 672 | 695 | 675 | 687 | +1.45 |
  | recordings off | 315 | 295 | 339 | 331 | 336 | 349 | 336 | 355 | +0.78 |

  At 64 MB 78,504 recordings were dropped on the way (1.3 GB of them; 43% recorded again), at 256 MB 33,167 in 10
  sweeps (14% recorded again); 29.4M / 26.4M blocks skipped, none rebuilt from guest RAM. (No limit was 842 MB after
  15 minutes and rising by 40 a minute.)
- Pictures: the reference scenes captured with the default and with a 4 MB limit (7,056 recordings dropped during
  the capture): the static scenes the same (0.03, 0.13), the moving ones within what two captures differ by, every
  scene complete on the contact sheet. Against `build/scenes/reference` only the two known differences (the loading
  screen's art, the pause map's prompts).
- `tools/memcheck.py` fails a run whose memory still rises by more than 8 MB a minute over its second half, or that
  read a skipped block from guest RAM. It runs with a 64 MB limit unless told otherwise, so most of a run is plateau.

**Left.** An `Op` is 104 bytes even for an UNPACK of one qword (each carries a mesh and a raster name it does not
use): a leaner layout would hold more recordings per MB - how many more was not measured. What else the process holds at its plateau
beyond the recordings and the 300 MB without them (meshes and textures made for replays, both LRU-bounded; the heap's
own) was not taken apart.

### 41. The player's stutters with their mods: the texture pack's log on the GS stage (2026-11-12)

The player recorded 5.4 minutes of play (F4's CSV; 3840x2160, all of Distance and population at 100, HD world radius
3, their four mods with the HD texture pack): 67 fps, 200 hitches, the worst 237 ms, 1.1 s lost a minute. In every
large one the game thread computed as usual (~11 ms) and waited: on the render worker (`render_ms` 32-151, normally
1.3) and idle (`wait_ms` 50-130), with 55-145 new textures (3-14 MB) in the frame.

The cruise with the player's settings and mods (`cruise.py run --fps 0`, `VCS_TEST_MODS=1`, 1x - `PS2X_HW_SCALE=5` is
not a choice), the spike profiler on the game thread, the render worker, the GS stage and the main thread:
- **The pack is not the main cost**: with it 114.6 fps, max 138 ms, 1662 ms lost a minute; without it 107.0 fps, max
  92 ms, 1413 ms.
- In the worst spikes the GS stage sat in `NtWriteFile` (15-19 samples): the pack's `[textures] matched` line, written
  by the GS stage for every first match - stderr is unbuffered, a file-system call per line, and the launcher sends it
  to a file (`build/run/launcher_game.log`). 2,600 matched and 3,400 loaded lines in 140 s. The matched lines now go
  through the pack's loader thread (`texture_replacements.cpp`; the same lines, `texture_check.py` still counts them).
- Disc reads are not it (the player's idea of a dumped disc): the game's streaming reads the ISO natively on a host
  thread (game-internals.md 9, 14 MB in ~5 ms), the ISO and the pack are on an NVMe SSD; only `sceCdSt` (music,
  movies) is paced at a 4x DVD's rate.

| cruise, the player's mods and pack | fps | p99.9 | max | frames > 50 / 100 ms |
|---|---|---|---|---|
| before | 114.6 | 35.0 | 138 | 5 / 2 |
| the matched lines off the GS stage | 112.6 | 32.0 | **63** | **1 / 0** |

What is left in the largest frames (~48 s into the route, 14,000 draws): the GS stage working - `UploadImage`, `LoadClut`,
`recordPrimitive`, the GS path's own work - with the game thread and the render worker waiting on it. Outputs:
`build/cruise/user_full`, `user_notex`, `user_full2`.

### 42. The GS stage's hashes: XXH3 (2026-11-12)

The GS stage on the cruise with the player's mods (`VCS_PROFILE_THREAD=GsStage`, 90,000 samples): 80% busy - UploadImage
12.2% on its own, `gsRun` 10.7, memcpy 7.8, the CLUT (LoadClut, LoadClutFromRect, ClutHash) ~8.7, bindTexture 4.3, the
heap ~2.8. Most of UploadImage was `hashBytes`: every whole upload is hashed to skip the ones the game sends again;
ClutHash runs on nearly every draw (a CLUT load before each). Both are now XXH3 (`render::textureHash`, already in the
build for the texture packs), the values only key the backend's caches (PS2RECOMP_PATCHES.md):

| GS stage, share of its samples | before | after |
|---|---|---|
| UploadImage | 12.2% | 6.3% |
| ClutHash | 1.18% | 0.06% |
| render::textureHash (the XXH3 itself) | - | 0.02% |

About 7% of the GS stage's time. Uncapped, the stage spends what it saves on more frames, so its busy share hardly moves
(80.3 -> 78.5%); the cruise's fps varies 106-119 between identical runs, too much to show it. Checked:
`texture_check.py`'s game check with the HD pack (1647 files matched and loaded, the five spots drawn).
`build/cruise/gs_prof`, `gs_prof2`.

### 43. The far crowd's draws: real peds as proxies; the proxies were never drawn (2026-11-12)

The player's settings with the population sliders at 50 (police station, noon, ~130 peds): game thread 13.7 ms, render
worker 13.5 ms, 65 fps; with the population at the game's own 6.6 / 6.0 ms, 135 fps. View distance, HD world, distant
traffic / crowds cost nothing measurable - the real population does. Most of it stands 100-325 m out and each ped
went through the game's whole draw: the skin palette (~30 bones, a 3x4 product each, inside `FUN_0039EC18`), its
packets, the worker's skinning and copies. Not drawing peds past 110 m (`VCS_PED_DRAW_MAX=110`, a probe) took the
render worker 16.8 -> 11.2 ms and the game thread 1.6 ms lower: the ceiling of a cheaper far draw.

- **Real peds as proxies** (vcs_distant.cpp, `VCS_PED_PROXY=<m>`, 0 off): past 110 m a random ped skips CEntity::Render
  and is drawn as the template's posed mesh at its own place (the distant crowds' way); the first of each model a
  frame draws as the game does and is the template. Only with the population raised.
- **The proxies had never been drawn**: `drawLitProxies` / the rigid proxies tested a proxy's box against rows 28-31
  (the GS screen matrix) instead of the clip matrix 24-27 (`litClip`'s), and skipped any part under ~6 pixels - a
  ped's part (0.3-0.8 m) past ~100 m. Every run counted 0 drawn, millions culled: distant traffic and distant crowds
  simulated their proxies but never showed them. Now 24-27 and ~1.5 pixels: 15.6M drawn, 10.5M culled in a run.
  `VCS_PROXY_DEBUG=1` logs a sample of the culls with the reason.

Little Havana, distant traffic / crowds off, two alternating rounds:

| | game thread | render worker | GS stage | fps |
|---|---|---|---|---|
| real peds as proxies | 13.3-13.7 | 14.7-15.0 | 14.9-15.8 | 58-59 |
| the game's draw | 13.3-14.1 | 14.7-15.6 | 17.8-18.3 | 59-60 |

The GS stage gains ~2.5 ms; the frame rate does not move here - the three threads sit at 13-15 ms each, and a proxy
is still one native draw per part. With distant traffic / crowds at 100 (now drawn) the GS stage rises to 17-20 ms in
Little Havana. Next for the far crowd: one draw for all of a template's proxies (instancing).

### 44. The crowd LOD's farther tiers (2026-11-12)

The population's simulation (CWorld::Process 2.1 -> 5.4 ms at sliders 50) is mostly the far crowd's. Its random peds
on foot are now processed every fourth frame past 110 m and every sixth past 180 m (were every third past 110 m;
`VCS_CROWD_LOD_TIERS=3,3` as before) - drawn as proxies there (section 43), their animation still advanced by the
frames they stand for. Police station, sliders 50, three alternating rounds:

| | CWorld::Process | game thread | fps |
|---|---|---|---|
| every 4 / 6 | 3.99 / 4.37 / 4.12 ms | 12.0 / 12.9 / 12.2 ms | 59.7 / 59.9 / 60.0 |
| every 3 (before) | 4.69 / 5.49 / 5.56 ms | 13.0 / 14.1 / 13.5 ms | 62.7 / 55.9 / 53.5 |

About 1.1 ms off the game thread. Past 180 m a ped moves ~10 times a second at 60 fps, a few pixels tall there.

### 45. Far peds as proxies skip their PreRender too (2026-11-12)

The proxy decision moved from CEntity::Render to the random ped's PreRender (vtable 0x490840 +0x40 `FUN_00200660`,
read from the vtable in the game): a far ped whose model already has a template this frame skips its PreRender (the
bones' pose, its shadow, a gun's flash) and its whole Render (+0x44 `FUN_00201300`), not only CEntity::Render; the
first of each model (or a nearer one) is drawn by the game, so a template's pose is always the frame's. Police
station, sliders 50, distant traffic / crowds off, three alternating rounds (`VCS_PED_PROXY=0` against the default):

| | game thread | render worker | GS stage | fps | peds |
|---|---|---|---|---|---|
| proxies | 13.7 ms | 14.6 ms | 12.2 ms | 60.9 | ~129 |
| the game's draw | 14.6 ms | 15.8 ms | 12.2 ms | 59.7 | ~121 |

Modest: a proxy is still a native draw per part. The single-spot measurement varies ±1-2 ms with the random
population (one round each in Little Havana showed nothing either way); three rounds or more per side.

### 46. The far crowd seen as fake: proxies and LOD tiers moved out (2026-11-12)

The player saw "fake" people close by turn into NPCs as they came nearer. Two of the changes above showed: a real ped
past 110 m wore its model's template's pose - a walking one first, so a standing ped walked on the spot and stopped
when it came into the game's own draw - and past 110 / 180 m peds moved 15 / 10 times a second. Now:

- templates per model **and** per walking / standing (a ped's speed, +0x140): a proxy wears a pose like its own; the
  decorative walkers take the walking one;
- `VCS_PED_PROXY` defaults to **150 m** (was 110);
- the crowd LOD keeps every third frame to 150 m, every fourth past 150 m, every sixth past 220 m (were 110 / 180).

No real ped proxy was ever shown as another model (the `proxies` command's `realorphans=`: 0 at both spots). The cost
of the farther tiers is to be measured again.

Then the far crowd **flickered** (the player's report, 2026-11-13, like the street lamps once): a template was the first
ped of its key drawn in a frame - or, for the proxies' table, the farthest - and the draw order changes from frame to
frame, so every proxy of a model took another ped's pose (another walking phase) each frame. Now a template stays the
same ped while it is drawn (vcs_distant.cpp `stickyTemplate`, `keptTemplate`); a ped stays a proxy until 10 m nearer
than where it became one (no back and forth on the 150 m line); and a proxy's part is drawn down to ~0.6 pixels of a
1080-line picture (`drawLitProxies`: 0.0004 of the distance, was 0.001 - a head or a hand around 1.5 pixels came and
went with each sub-pixel step). A template's parts drawn later in the frame from the sorted alpha list (another group
of the same entity) now carry the same proxies (vcs_distant.cpp `frameKicked`), and a template is kept only while it
was drawn the frame before.

The player's picture also showed the crowd **piled in one band far down the street** in view and thin near them: the
in-view spawn ring starts at 35 x the generation factor (~105 m with the population distance at its most, up to the
node cache's ~155-200 m) and nothing in view nearer than 250 m is recycled, so new peds kept collecting there. Now the
ring out of view reaches 60 m instead of 20 (`VCS_PED_OUT_FAR_K`, not for the camera-cut fill): side streets and the
ones behind fill too, out of sight. At the player's spot (their card, 4K, two pictures after 2 minutes): in view within
200 m 49-57 -> 41-43 peds, the total kept (~140). Closing the in-view ring while 20 peds stood far in view
(`VCS_PED_INVIEW_CAP`, off by default) was tried: the game makes nearly every ped through that ring, and the city kept
40 of its 140.

### 47. The distant proxies instanced (2026-11-13)

Every proxy - a distant walker, a far car, a real ped past 150 m - was one native draw per part of its template: the
template's vertices copied into the frame again (a skinned ped's are transient), the GS stage's state work, a constant
buffer update and a driver call each, on the AMD D3D11 driver the most expensive part (user-hardware). Now a template's
part is drawn once for all its proxies: `GSNativeDraw::instances` carries per proxy the 11 rows that differ (the GS
window matrix, the clip matrix, the light directions; 44 floats), up to 64 a draw; `vs_lit_inst` reads them from
cbuffer b2 by SV_InstanceID; one `drawInstanced` (D3D11, D3D12, Vulkan). Culling stays per proxy on the worker.
`VCS_PROXY_INSTANCING=0` draws them one by one (PS2RECOMP_PATCHES.md).

Checked: proxies lit red (`VCS_DISTANT_TINT=1`) along the avenue by day, 3 pictures each: 605-675 red pixels instanced,
593-607 one by one; the same scene otherwise.

**Test runs had no population.** Hidden runs play at 30 fps; with the player's `world.fps_target=60` the population
governor took its budget to 0 and every probe had the original ~7 peds (cap 25). Runs about the population now take
`VCS_POPULATION_FPS=0 VCS_FPS=60`, the player's card copy, `PS2X_HIDDEN_WINDOW=3840x2160` (their 4K, `display.scale=0`)
and ~100 s at the spot for the pool to fill (`distancestate`: peds 127/127). So, at the player's Little Havana spot,
one round, the frame held (`pause on`):

| | draws | main (render) | worker | GS stage | host fps |
|---|---|---|---|---|---|
| instanced | 3973 | 1.0 ms | 11.0 ms | 13.0 ms | 54 |
| one by one | 7080 | 14.8 ms | 33.5 ms | 33.7 ms | 20 |

One round only (the machine was then busy with other work): to be measured again with alternating rounds. The
sections above measured with the population governor at work may have measured less population than they say.

### 48. The animation's node loop on worker threads (2026-11-13)

The game thread is single: the game's simulation (AI, physics, scripts, the population) reads and writes shared state
everywhere and in a fixed order. What can leave it is pure arithmetic with no effect on anyone else. The largest such
piece with the population full (127 peds, the player's card; VCS_PROFILE inclusive): the clump animation update's node
loop (game-internals.md 12f) - FUN_00401ad8 6.4% of the game thread, ~1.4 ms; the skin palette (FUN_0039EC18, 9.2%) is
next.

- **The game's own code, copied to run anywhere** (`tools/anim_worker_gen.py`): the 52 recompiled functions the
  per-node callbacks reach (sampling, slerp, half floats, sinf / cosf / rem_pio2f stubs) copied out of generated/ee
  into generated/anim/anim_worker.cpp, each direct call a plain C++ call, the scheduler checkpoints and the EE clock's
  dispatch charge dropped - nothing else changed, so bit for bit the game's arithmetic, without a hand port. It refuses
  if the call graph reaches anything else (an indirect call, a syscall, a non-pure stub). CMake runs it at configure
  time; the copies are game code, never committed.
- **vcs_anim.cpp** replaces FUN_00401ad8 (quaternion and matrix callbacks; the root-motion-only one stays the game's):
  a clump's nodes split in slices (6 nodes or more each, up to the workers + 1), each slice on its own context, its
  own 16 KB of guest RAM (0x20000..: its args copy, its stack), the game thread's MXCSR; the game thread takes the first
  slice and waits for the rest - the order of everything around it is the game's. A clump stays in one piece when two
  root-motion nodes share its delta, two nodes' frames overlap, or one association's node states reach another's.
  3 workers by default (a ped's ~25 nodes make 4 slices; 6 spinning workers starved the GS stage on a busy machine).
- **Checked**: `VCS_NATIVE_ANIM=serial` against the game's loop (verify, compared at the next clump update's entry,
  same game frame): 0 differences in 23810 loops; `=slices` (one piece against slices on the same input, at once):
  0 differences in 16189 loops with no independence check at all, 13580 with it. The verify mode's other differences
  were the game turning bones after the update (a head looking at something) and node states freed in between.
- **Cost**, the player's benchmark (tools/bench_avenue.py: Little Havana's avenue to downtown's police station on
  the roads, their card and settings, 4K, the population full; 2 alternating rounds, ~10600 frames each):

  | | frame | game thread | host | p99 | frames > 25 ms | > 33 ms |
  |---|---|---|---|---|---|---|
  | in slices (3 workers) | 9.93 ms | 7.87 ms | 8.78 ms | 24.1 ms | 90 | 8 |
  | the game's loop | 10.01 ms | 7.88 ms | 8.95 ms | 25.0 ms | 106 | 10 |

  Within the noise on the game thread: at this population the node loop is ~0.5 ms, and the fork / join per clump
  (127 clumps a frame, a few microseconds each) takes most of what the slices save. It stays on - bit for bit the
  game's, a little better on the slow frames.
- **The skin palette is not the next one.** Decompiled (`build/analysis/decomp/skin_39ec18.c`): the per-bone 3x4
  product is a loop inside FUN_0039EC18 (the skinned clump's render: its packets, its meshes' draws through
  FUN_002f7d58, the lights), not a function of its own - no hook point short of replacing the whole render, which calls
  the game's functions throughout (the hook rule forbids calling them from host code). And the loop itself is small
  (~30 bones of 3x4 products a ped, ~0.4 ms for 127 peds): the 9% is the render function as a whole.

### 49. Crowd bands, step 2: fewer real peds (2026-11-13)

docs/CROWD_BANDS_PLAN.md (the player's plan). `VCS_CROWD_BANDS=1`: the real crowd held to 20 peds within 100 m and 20 at
100-200 m, spawned out of view where a band is short, faded past 210 m (vcs_distance.cpp `bandRings`, `trimBands`).

**Measured with the machine busy** (Premiere Pro and OBS open, the GPU shared): the same default drive took 9.9 ms a
frame the night before, 13.9-18.1 ms in this session's runs. Only alternating A / B pairs within one session are
compared; the absolute numbers are not.

The avenue benchmark (`tools/bench_avenue.py`, now with the peds seen on the way - `popview` every 10 s: the pool's
peds, drivers included, and those in view within 200 m):

| | rounds | peds (in view < 200 m) | frame | game thread | p99 | frames > 25 ms |
|---|---|---|---|---|---|---|
| bands off | 2 | 117 (48) | 13.94 ms | 11.92 ms | 23.9 ms | 61 |
| bands on | 2 | 56 (10) | 12.88 ms | 10.33 ms | 30.4 ms | 256 |
| bands off | 1 | 112 (42) | 13.97 ms | 12.04 ms | 25.5 ms | 86 |
| bands on | 1 | 59 (10) | 12.31 ms | 10.10 ms | 27.7 ms | 149 |
| Vehicle density 100 | 2 | 107 (42) | 18.11 ms | 15.59 ms | 52.1 ms | 718 |
| Vehicle density 0 | 2 | 92 (33) | 15.72 ms | 13.30 ms | 45.1 ms | 588 |

- About **1.6-1.9 ms off the game thread** for ~55 fewer street peds (~0.03 ms each): less than the plan's guess (3-4
  ms). The cars at density 100 against 0 cost about as much (2.3 ms).
- More frames over 25 ms with the bands: those are frames where the game waits for the pipeline (`wait_ms` 40-110,
  `game_ms` 8-20 - cruise's `worst`), not the game's own work. The churn is not it: births on the drive (`popview`
  `births=`, the ped count's rises) 791 without the bands, 416 with. Likely the faster game thread meeting the shared GPU
  more often; to measure again on a quiet machine.
- The middle band fills poorly from out of view (2-5 of 20 at the Little Havana spot): the game's node list reaches
  160 m. In view it is to be fed by the walkers' handover (step 4).
- **The in-view cap's starvation explained** (PERFORMANCE.md 46): the ped spot finder takes links within the circle of
  "farthest in view" for both rings (game-internals.md "The ped spot finder"), so closing the in-view ring as (1e6, 0)
  closed the out-of-view one too. Closed now as nearest = farthest at the out-of-view reach.

**Steps 3-4 in (walkers from 200 m, the handover both ways; Graphics > Distance and population > Crowd bands)**, the
same benchmark, two alternating rounds, the machine still busy:

| | peds (in view < 200 m) | frame | game thread | p99 | frames > 25 ms |
|---|---|---|---|---|---|
| bands off | 113 (43) | 14.15 ms | 12.16 ms | 25.8 ms | 92 |
| bands on | 70 (25) | 13.40 ms | 10.82 ms | 30.2 ms | 182 |

~350 walkers became real peds on each drive (none the other way: driving on, the peds left behind leave out of view
and fade). Draws a frame the same either way (~3.7k, native ~2.7k): the 160 walkers add none to speak of. The slow
frames are again waits for the pipeline with the game's own work normal (`worst`: game 8-17 ms, wait 27-87 ms) - both
modes have them, the bands twice as many. Not resolved on this machine; to measure on a quiet one before the bands
become the default (CROWD_BANDS_PLAN.md step 5).

At a fixed spot (Little Havana, the free camera 12 m up looking north, 4K) the frame stays ~18-22 ms whatever the crowd:
there the GPU at 4K is the limit (the game's own population: 18 ms; the full one at 1080p: 17 ms).

### 49. Issue #113: Little Havana, RHI & streaming optimization pass (`2026-11-25`)

Dense 4K Little Havana driving and Fort Baxter -> Airport -> Washington Bridge streaming exposed CPU/RHI/texture bottlenecks in both D3D12 (~41 fps, p99 ~88 ms, max 217 ms on user capture; 193 ms D3D12 texture bursts before placed allocation) and Vulkan (~45 fps, p99 ~106 ms, max 137 ms). Three optimization rounds (all Rule 1 toggleable, verified on ThinLTO `--opt lto`):

- **GameThread / EE & RSL (`ps2_runtime.cpp`, `ps2_write_watch.cpp`, `vcs_overrides.cpp`, `vcs_hle_world.cpp`, `vcs_world_hd.cpp`, `vcs_rsl_world.cpp`):**
  - 128 MB fast inline RDRAM bounds (`PS2X_FAST_RAM_32MB=1` fallback), native `RwMatrixMultiply` (`0x002C0A40`) + `RwFrameUpdateObjects` (`0x001B4FB8`) (`VCS_NATIVE_RWFRAME=0`), 4-lane SSE `setupMatrices` (`VCS_SSE_SETUP=0`), flat `kFlatGids` mirrors in `vcs_world_hd.cpp` (`VCS_HD_FLAT_MAP=0`), RSL `FlatMap` `g_flatOk`, 4-page inline `PageSnapshot`, `closeBlock` snapshot handoff, O(1) `taken()` suffix trim, `settleIm2D` fast skip (`VCS_RSL_FAST_SKIP=0`), and guarded `hostNow()` reads.
- **GS Stage & Helper Threads (`ps2_gs_memory.{h,cpp}`, `gs_cpu_backend.{h,cpp}`, `gs_hw.cpp`):**
  - Whole-rect page-strided `GSMem::ReadRectRGBA` (`PS2X_HW_FAST_DECODE=0`), helper-thread VRAM snapshot decoding `makeDecodeEarly` (`PS2X_HW_EARLY_DECODE=0`, verified exact with `PS2X_HW_DECODE_VERIFY`), helper-thread PNG & stochastic surface classification (`PS2X_HW_EARLY_PNG=0`, `PS2X_HW_EARLY_STOCHASTIC=0`), 2-way `MeshSlot`/`TexSlot` + `PipeSlot` + target & fixed `ConstShadow` caches (`PS2X_HW_EXEC_CACHE=0`), redundant merged `MeshCreate` pruning (`PS2X_HW_MERGE_PRUNE=0`), and raised LRU caps (`maxTextures=6000`, `maxMeshes=32768`).
- **D3D12 / Vulkan RHI & Frame Overlaps (`rhi_d3d12.cpp`, `rhi_vulkan.cpp`, `ps2_runtime.cpp`):**
  - Placed D3D12 allocation for prebuilt mipmapped textures without `ALLOW_RENDER_TARGET` + `prewarm()` + `releaseBatch()` (`PS2X_D3D12_PLACED_TEXTURES=0`), direct-to-ring dynamic buffer writes (`PS2X_RHI_DIRECT_RING=0`), 256B-aligned CB slices (`PS2X_RHI_FULL_COPY=1` fallback), redundant state/CB/PSO dirty guards (`PS2X_D3D12_STATE_OPT=0`, `PS2X_VK_STATE_OPT=0`), guarded `Span` clocks, and overlapped pre-present tick (`PS2X_PRE_PRESENT_TICK=0`).
- **Measured `--opt lto` results:**
  - `bench_avenue.py` (4K, full population): **Vulkan `11.75 ms` (`85.1 fps`)**, `game 9.75 ms`, `host 8.63 ms`, `p99 24.1 ms`, `70` >25 ms, `4` >33 ms (`90` peds); **D3D12 `14.79 ms` (`67.6 fps`)**, `game 9.53 ms`, `host 14.05 ms`, `p99 46.1 ms`, `306` >25 ms, `195` >33 ms (`82` peds).
  - `repro_113_stutter.py` (100 fps cap, Fort Baxter -> Airport -> Washington Bridge): **D3D12 `92.6 fps`** (`p50 10.3`, `p99 18.3`, `max 37.7 ms`, `0` >50 ms, `131 tex/s`); **Vulkan `86.0 fps`** (`p50 10.8`, `p99 21.5`, `max 107.0 ms`); **D3D11 `83.9 fps`** (`p50 11.2`, `p99 25.4`, `max 145.6 ms`).
  - `havana_exact` (stationary Little Havana): `parked_vulkan_uncap 115.9 fps` (`8.63 ms`, `host 212.7 fps`), `parked_d3d12_uncap 102.1 fps` (`9.80 ms`, `host 185.0 fps`). `r3_profile` uncapped: `r3_prof_game 138.8 fps` (`game 5.75 ms`), `r3_prof_main_d3d12 138.4 fps`, `r3_prof_main_vk 133.0 fps`.
  - Parity verified (`0` differences in `rsl_skip_verify`, `rsl_items_verify`, `scenes compare` 8/8 `ok`).

### 50. Little Havana night `RenderWorker` / `GsStage` bottleneck & jump physics parity (`2026-11-27`)

Following commit `3b08fb1` (mission cutscene props `ch_jerr` / `lou_a1` and unlocked present rate), unlocked Little Havana night (`00:30`–`01:00`, `VCS_HD_RADIUS=3`, `VCS_CROWD_BANDS=1`, `VCS_VIEW_DISTANCE=100`, `VCS_DETAIL_DISTANCE=100`, `VCS_POPULATION_DISTANCE=100`, `VCS_VEHICLE_DENSITY=100`, `VCS_PEDESTRIAN_DENSITY=100`, `VCS_DISTANT_TRAFFIC=100`, `VCS_DISTANT_CROWDS=100`, `VCS_ASPECT=219`) still dropped into the low 60s (`60.5`–`62.8` fps) due to `RenderWorker` + `GsStage` saturation (`worker_ms = 14.5`–`15.8 ms`), and Vic's jump still surged on frame-step jitter / high FPS.

- **`vcs_hle_world.cpp` (`sendKicksBatched`, `PS2X_CLIP_BATCH=0`):** Coalesces consecutive C++-clipped triangle/fan packets (`PRIM=3`/`5`/`4` 3-vert) per draw into `GS_PRIM_TRIANGLE` (`TRILIST`) packets up to `32766` vertices without altering `vcsclip::clipWorld`, reducing ~62,000 tiny GIF packets/frame down to ~1,200 packed batches.
- **Lockstep SPSC upload & native mesh cache (`gs_upload_cache.h`, `vcs_rsl_world.cpp` `Op::directHash`, `ps2_vif1_interpreter.cpp`, `gs_frontend.cpp`; `PS2X_HW_UPLOAD_CACHE=0`, `PS2X_HW_NATIVE_CACHE=0`):** `8192`-slot GIF cache (`2048x4`) and `16384`-slot Native mesh cache (`4096x4`) between `RenderWorker` (`SenderCache`) and `GsStage` (`ReceiverCache`), eliminating `imagePacket` builds, ring `memcpy`s, and redundant `XXH3` hashes on 99.7%+ cache hits while pinning live GIF slots directly inside `PendingUpload` (`deferPinned 1,386,115 deferCopied 0` under `PS2X_HW_UPSTATS`).
- **`gs_hw.cpp` (`recordPacked`, `PendingDeque`, block metadata, lazy `NativeGroup::parts`):**
  - `recordPacked`: tracks `anyFar |= hv[i].z >= 0.99999f` and enables the packed 3D path on widescreen `fbw == 10u` when `!anyFar` (`PS2X_HW_PACKED_3D_WIDE=0`), writing pre-sized raw `HwVertex` pointers directly.
  - Replaced `std::deque<PendingUpload>` with circular `PendingDeque<PendingUpload>`, added flat `m_uploadAtFlat` (`kBlocks = 16384` + overflow map), `128`-entry `m_rectBlocksMemo`, `m_soleBlockWriter` fast path, and lazy `NativeGroup::parts` (`materializeGroupParts`, `onEvictPinnedNativeSlot`) skipping eager `g.bytes.assign`/strip copies on `m_meshLru` hits.
- **Vic jump distance & jitter surge fix (`vcs_physics_timing.{h,cpp}`, `vcs_overrides.cpp` `markFrameKick`, `VCS_JUMP_FIX=0`):** Fixes `kPlayerAirStuckPush` (`0x00233114`) re-checking `ped + 0x108` against `g_prevFrameStep` (preventing unscaled `3.0` mid-air surges on step jitter) and scales `kJumpTakeoffImpulse` (`0x002128C4`) from the second-to-first `ms_fTimeStep` moment ratio (`g_avgStep2 / g_avgStep1`) to match PS2 30 fps apex/airtime (`stand_jump` `2.80` -> `2.77–2.78 m`, `run_jump` `4.74` -> `4.69 m`, `sprint_jump` `6.10` -> `6.04–6.05 m`, `v9_curb_nojump` `0.00 m`).
- **Measured `--opt lto` ThinLTO results:**
  - `VSYNC=0`: `Verdi` **`119.3 fps`** (`frame_ms=8.4`, `worker_ms=6.9`, `gs_ms=7.9`), `LittleHavana_Hotel` **`87.4 fps`** (`frame_ms=11.4`, `worker_ms=11.0`), `LittleHavana_Ave` **`93.5 fps`** (`frame_ms=10.7`, `worker_ms=10.7`, `gs_ms=9.7`).
  - `VSYNC=1` (75 Hz): locked **`74.9 fps`** on all three (`Verdi wait_ms=4.9`, `Hotel wait_ms=4.6`, `Ave wait_ms=4.2`).
  - Parity verified on ThinLTO: `PS2X_HW_PACKED_VERIFY=1` (`320,000+` packed draws, `0 differ`), `PS2X_HW_CLUT_VERIFY=1` (`400,000+` CLUT checks, `0 differ`), `PS2X_HW_DECODE_VERIFY=1` (`0` diffs), `VCS_SELFTEST=1` (`[selftest] 0 failure(s)`), `scenes.py compare` `8/8 ok`, `cutscene_check.py` `PASS` (sky band black to `152`, max step `18`).

### 51. Little Havana dynamic draw distance, lazy native mesh cache & palm cutout alpha fix (`2026-11-28`)

Investigation of Little Havana (`-806.12, -714.98`, `00:17`, 2560x1080 D3D12, `world.hd_radius=3`, sliders `100/100/100/100/100`, `crowd_bands=1`) confirmed why performance dropped there compared to the rest of the map (`140+` fps) and why overlapping palm fronds (`-870.02, -368.67`, `17:05`) showed serrated cyan/black outlines:
- **Little Havana bottleneck (`GameThread` + `RenderWorker` + no occlusion):** Facing north down the avenue exposes downtown/Starfish buildings in frustum (PS2 RenderWare has no occlusion culling), multiplying draws to `4,750–7,029` (with `propFloor = 400 m` in `vcs_distance.cpp` keeping small clutter rendered across 400 m and `hd_radius=3` adding `~454` sectors). On `--opt lto` (`[phases]`), the `GameThread` spent `~10.3–10.6 ms` inside guest world/visibility/effects phases (`21ebcc:21eef0` `3.30–3.41 ms`, `21ece4:21dad8` `2.08–3.61 ms`, `3babd0:1933c0` `2.23–3.31 ms`, `21ebf4:21efb8` `1.98–2.14 ms`) while `RenderWorker` (`12.3 ms`) / `GsStage` (`11.5 ms`) saturated on `~3,840–3,989` native + `~920–1,098` packed draws (`GPU 5.4–5.8 ms` on RX 7700 XT; `VSYNC=1` doubled >16.67 ms frames to 33.3 ms -> `54 fps`). Setting PS2 distances/caps (`S5_all_ps2`) raises the same view to `127.8 fps` (`2,247` draws, `gl 2.23 ms`).
- **Sender-side native mesh skip (`gs_frontend.{h,cpp}`, `gs_backend.h`, `gs_hw.cpp`, `vcs_hle_world.cpp`; `VCS_HLE_LAZY_MESH=0` / `PS2X_HW_LAZY_MESH=0`):** Adds `GS::hasCachedNative(draw)` checking `ps2_upload_cache::senderCache().findNative(...)` before unpacking rigid `VcsLit` / unhinted `VcsWorld` vertices, passes `draw.vertices = nullptr` safely via `kCmdNativeCached` (while still resolving `vertexBytes` on the receiver), falls back cleanly via `gsDrain()`/`HasCachedMesh()`/`m_mergeParticipants`, and removes the `uvf` stack store-forwarding stall in `drawNativeLit`.
- **Staged Dynamic Draw Distance (`vcs_distance.cpp`, `vcs_world_hd.{h,cpp}`; `world.dynamic_distance`, `VCS_DYN_DIST=0`):** When `world.fps_target > 0` and `world.dynamic_distance != 0`, `g_distBudget` (`0..1`) smoothly trims: (Stage 1) `propFloor` (`400 -> 130 m`), `pedDraw` (`-> 130 m`), and `detail_distance`; (Stage 2) `propFloor` (`130 -> 70 m`), `pedDraw` (`130 -> 70 m`), `hd_radius` dynamic cap (`3 -> 2 -> 1` via `vcs::world_hd::setDynamicCap` with >=2 s hysteresis dwell, also governing `vcs_world_hd_coronas`), and `view_distance` down to `max(min(raw, 3.5), 0.55 * raw)`; (Stage 3) `propFloor` (`70 -> 40 m`) and `view_distance` down to `max(min(raw, 2.2), 0.25 * raw)`. Recovery checks `wallMs <= goal * 1.015` (so 60 Hz `VSYNC=1` at `16.67 ms` can recover cleanly once load passes).
- **Palm leaf black-matte fringe & Z-blocking halo fix (`gs_hw.cpp`, `gs_draw.hlsl`; `PS2X_HW_ALPHA_FIX=0`, `PS2X_HW_CUTOUT_TWOPASS=0`):**
  1. `dilateCutoutEdges()` lifts darkened/black-matted `0 < a < 96` fringe texels (e.g. `57b7e3ba`: `a=1..40` at `(0,0,0)`) to clean core leaf RGB while guarding against HUD/font opaque-black outlines (`coreBlk * 8 <= core` + neighbor check), and dilates valid RGB into `a == 0` texels; `buildMipChain()` uses alpha-weighted RGB and gentle cutout alpha preservation (`maxA >= 96 && minA <= 16 && outA >= 32`).
  2. World/foliage draws left at PS2 `ate=1, atst=5/6, aref < 112, afail=0, zwrite=ON, abe=1 (blend 0101)` (`texMinAlpha < 96`) wrote depth for `a = 8..111` translucent edges, blocking rear overlapping fronds and trapping cyan sky halos. Splitting them into Pass 1 (`a >= 112`, `zwrite=ON`) + Pass 2 (`origAref <= a < 112` via `filterDest.z`, `zwrite=OFF`) removes the neon sky haloing cleanly on ThinLTO.
- **Measured `--opt lto` (`2560x1080`, D3D12, Spot 1 `00:17` & `havana_downtown.txt` drive):**
  - `A1_opt_no_dyn` (`fps_target=0`): `76.6 fps` (`13.06 ms`, `p99 16.35`, `draws 4,847`).
  - `A3_opt_dyn90` (`fps_target=90`): **`88.7 fps`** (`11.27 ms`, `p99 14.24`, `max 16.26`, `draws 3,995`, `scale=5.886`, `hdcap=1`).
  - `A5_opt_dyn120` (`fps_target=120`): **`107.5 fps`** (`9.3 ms` PERF, `p95 9.9`, `p99 11.8`, `max 13.2`, `GPU 2.9 ms`, `game 6.7`, `worker 5.9`, `gs 7.6`, `draws 2,862`, `scale=2.500`, `hdcap=1`).
  - `D1_drive_no_dyn` -> `D2_drive_dyn90`: **`80.4 -> 92.6 fps`** (`12.43 -> 10.80 ms`, `p99 17.67 -> 14.42 ms`, `game 10.55 -> 8.66`, `worker 8.9 -> 6.7`, `gs 10.1 -> 7.5`, `draws 4,638 -> 3,638`, `scale=6.143`, `hdcap=1`).
  - Regressions & parity on ThinLTO: `VCS_SELFTEST=1` (`0 failure(s)`), `cutscene_check.py` `PASS` (sky band `151`, max step `17`), `distance_check.py` `PASS` (`23 -> 205 -> 23`), `scenes.py compare` `8/8 ok` (`loading 0.03`, `pause_map 0.01`), `hdworld_missions.py` `6/6 PASS`, `PS2X_HLE_VERIFY=1` (`23,446,145` verts / `453,749` world packets, `0` diffs).

## Next

- **The heavy views (~120 fps)**: the game thread's chain submission there (1.4-1.6 ms: the VIF1 chain copy, the walker
  and the RSL observer, the write-watch fold) and the render worker's first stage (6 ms: RSL replay copying recorded
  unpacks into VU memory - ~12% of its busy time while driving - and the native draws' setup). Step 5 of
  docs/FULLY_NATIVE.md (state and textures as item ops) takes the chain's share down; the replay's VU-memory round
  trip needs the native handlers to take their inputs from the recordings (as the world handler's mesh already does)
  - with care for the fields an UNPACK leaves alone, which later packets read.
- **Game thread** (guest code ~64-80% of it, flat: the top function 1.4%): deeper codegen (guest registers kept in host
  registers across calls). The kick's item resolve copies (~2% driving) and the write-watch fold (~2%) are the largest
  host-side items.
- GS stage: per-upload / per-CLUT-load bookkeeping; content-derived page generations (more texture-bind memo hits).
- **Stutter, what the cruise still shows** (section 21): the level swap's one ~40 ms game frame, half of it zlib's
  inflate of the new level (`src/game/vcs_inflate.cpp`, ~275 MB/s; a wider bit buffer would be faster, but must stop
  each call at the same symbol as zlib's loop, or the outer inflate's state differs per call); a texture burst's frame
  missing its 60 Hz slot (~33 ms) when the GS stage's decode (~3 ms for 140 textures) lands on an already full frame -
  the palette mapping could move to the helper threads with the creation, leaving only the texel fetch on the stage.
- **GPU at high resolutions** (`PS2X_GPU_TIMING=1`, 3x 16:9 MSAA 4x: ~8 ms a frame on a GTX 1080 Ti, so a GTX 1060 is
  near 16.7): the trails' blend back is two full-screen passes into the multisampled frame (1.2 ms), ~3 ms falls between
  the markers (resolves of the frame for the effects that read it, copies). Changes there change pixels: a scenes
  compare at 3x with MSAA for each.
- The script VM's dispatch (`FUN_002560D8`, 1.7%): natively it would be a guest tail call into the handler, but the
  original sign-extends the handler's byte result after `jalr` - the tail call skips that, so it needs a return through
  the original's tail (0x256164) or proof that every handler returns a clean byte.
- Playtest missions above 100 fps; sprint at 1/240 s (-11%).

---

## 2026-11-29 — GPU-Driven Milestone 2 (`WorldArena`, Bindless Set 1 & Streaming Dedup/Trim)

Hardware: AMD Radeon RX 7700 XT, `vcs.exe` ThinLTO (`6bd45e1`). See `NATIVE_RENDERER.md` ("GPU-Driven Milestone 2") and `docs/superpowers/plans/2026-11-28-gpu-driven-m2-world-arena-clipping.md` for architecture, flags, and RenderWare 3.7 / `Proper_Streaming` design notes.

### Measured numbers (`PS2X_HW_ARENA_STATS=1`, `PS2X_RHI_DEBUG=1`)

| Test | Backend | Key result |
|---|---|---|
| `VCS_SELFTEST=1` | D3D12 + Vulkan 1.4 | `0 failure(s)` (incl. `gpu world-arena` & `gpu world-arena-bindless`); `0` D3D12 debug warnings |
| Interior + Ocean Drive stress (`stress_flicker.py`) | D3D12 | `arenaDraws=360331`, `fallback=64(tr=64,rt/mesh/idx/tex/cap=0)` (**99.98%** in arena), `chunksResident=2706`, `texDedupHits=2017`, `host_fps=47`, `gs_ms=21.7`, `worker_ms=16.6`, `gl_ms=14.5`, `draws=3533` |
| Interior + Ocean Drive stress (`stress_flicker.py`) | Vulkan 1.4 | `arenaDraws=362685`, `fallback=91(tr=91,rt/mesh/idx/tex/cap=0)` (**99.97%** in arena), `chunksResident=2778`, `texDedupHits=1951`, `host_fps=53`, `gs_ms=15.8`, `worker_ms=12.6`, `gl_ms=2.1`, `draws=3636` |
| `missions.py --only 45,46,50,55,94 --seconds 30` | D3D12 | `5/5 ok`, `max_vu1_programs=0.0`, `dark_shots=0`, worst `frame_ms` `33.4–35.1` (`094_GON_C3`: `GPU 0.4–0.5 ms`, `HOST 60 fps`) |
| `scenes.py compare` (Ref `PS2X_GPU_DRIVEN=0 PS2X_HLE_CLIPPER_REF=1` vs M2) | D3D12 | `8/8 ok`; static `loading=0.08`, `pause_map=0.13`; cutscene `worker_ms 2.7->2.2` / `gl_ms 0.5->0.4`; flyover `worker_ms 3.5->3.0` / `gl_ms 0.7->0.6` |
| `cutscene_check.py` | D3D12 | `PASS`: sky band black to `151`, max step `18` (`<= 45`) |
| `tour.py --every 6 --limit 12 --settle 2.0` | D3D12 | `12/12`, `0` restarts (`8 ok`, `3 relocated`, `1 falling`, `0 dark/flicker/slow`), `frame_ms` median `33.3`, `GS-path mean 0.0` |
| Legacy fallback (`VCS_RHI=d3d11 PS2X_GPU_DRIVEN=0`) | D3D11 | Clean boot into world (`drawn 63 sectors`), `0` errors |

### Frame-time takeaway for Milestone 3–4

In heavy Ocean Drive streaming (`~3,530–3,640` draws/frame), GPU shader execution stays small while `worker_ms` (`12.6–16.6 ms`) and `gs_ms` (`15.8–21.7 ms`) cap `host_fps` at `47–53 fps` because CPU still records and submits individual draw calls. Moving `VcsWorld` into `WorldArena` + Set 1 bindless eliminates per-chunk VB allocation and per-draw texture/constant-buffer updates (`99.97%–99.98%` steady-state coverage) as the prerequisite for Milestone 3 compute frustum/occlusion culling + `ExecuteIndirect` / `vkCmdDrawIndexedIndirectCount`.

---

## 2026-11-29 — GPU-Driven Milestone 3 (Two-Pass Reversed-Z Hi-Z & Multi-Draw Indirect)

Hardware: AMD Radeon RX 7700 XT, `vcs.exe` ThinLTO (`941513b`). See `NATIVE_RENDERER.md` ("GPU-Driven Milestone 3") and `docs/superpowers/plans/2026-11-29-gpu-driven-m3-hiz-indirect.md` for architecture, compute bindings, RenderWare 3.7 correspondence, and flags (`PS2X_HW_INDIRECT=0`, `PS2X_GPU_CULL=0`, `PS2X_HIZ_FREEZE=1`, `hiz freeze|unfreeze`).

### Measured draw-call reduction & Exit Gate (`PS2X_HW_ARENA_STATS=1`, `PS2X_RHI_STATS=1`)

| Benchmark / Gate | Backend | M2 (`PS2X_HW_INDIRECT=0`) | M3 (Hi-Z + Indirect) | Notes |
|---|---|---|---|---|
| `bench.py --fps 0` `drive` (`VCS_VSYNC=0`) | D3D12 | `3,852` RHI draws/frame (`gs 8.0 ms`) | **`1,555` RHI draws/frame** (`-59.6%`) | **`2,293` `VcsWorld` subs -> `10.0` `ExecuteIndirect` calls/frame** (`4.0` batches, `0` fallback) |
| `bench.py --fps 0` `drive` (`VCS_VSYNC=0`) | Vulkan 1.4 | `3,809` RHI draws/frame (`gs 8.0 ms`) | **`1,768` RHI draws/frame** (`-53.6%`) | **`2,293` `VcsWorld` subs -> `10.0` `vkCmdDrawIndexedIndirectCount` calls/frame** (`4.0` batches, `0` fallback) |
| Standing Downtown `(575, 175)` (`1,753` world subs/frame) | D3D12 | `2,363` RHI draws/frame, `gl_ms 1.72` | **`633` RHI draws/frame** (`-73.2%`), **`gl_ms 1.60`** (`-7.0%`) | `14.0` indirect calls/frame (`6.0` batches) |
| Standing Downtown `(575, 175)` (`1,753` world subs/frame) | Vulkan 1.4 | `2,395` RHI draws/frame, `gl_ms 1.58` | **`616` RHI draws/frame** (`-74.3%`), **`gl_ms 1.46`** (`-7.6%`) | `14.04` indirect calls/frame (`6.02` batches) |
| `drive.py --spots 0,1 --seconds 12 --auto` (`PS2X_RHI_DEBUG=1`) | D3D12 & Vulkan | — | `~7.0` indirectCalls/frame (D3D12 `2,114/302`, Vulkan `2,100/301` for `213k–217k` subs) | `0` D3D12 debug errors/warnings (`vulkan-validationlayers` absent on Windows) |
| `VCS_SELFTEST=1 PS2X_RHI_DEBUG=1` | D3D12 & Vulkan 1.4 | — | **`0 failure(s)`** | Includes `gpu hiz` (odd `15x11` pyramid) & `gpu cull` (Pass 1 + Pass 2 disocclusion + near guard + Frame 1 promotion) |
| `scenes.py compare` (`PS2X_GPU_CULL=0 PS2X_HW_INDIRECT=0` vs M3) | D3D12 | Ref | **`8/8 ok`** (`loading=0.00`, `pause_map=0.00`, `flyover_base=0.00`, `cutscene_office=0.00`, `flyover_road=0.02`, `gameplay_hud=0.45`, `gameplay_resumed=0.98`) | Flyover steady-state: `1.98` indirectCalls/frame (`595/301` frames, `0` fallback) |
| `cutscene_check.py` | D3D12 | — | **`PASS`** | Sky band black to `151`, max step `17` (`<= 45`) |
| `missions.py --only 45,46,50,55,94 --seconds 30` | D3D12 | — | **`5/5 ok`** | `max_vu1_programs=0.0`, `dark_shots=0` across `30` shots, worst `frame_ms` `33.3–39.1` |
| `tour.py --every 6 --limit 12 --settle 2.0` | D3D12 | — | **`12/12`, `0` restarts** (`8 ok`, `3 relocated`, `1 falling`, `0 dark/flicker/slow`) | `frame_ms` median `33.4`, `GS-path mean 0.0` |
| Live `hiz freeze` -> sidestep `55 m` -> `hiz unfreeze` | D3D12 | — | **`PASS` (visual verified)** | Frozen foreground/occluded world chunks stayed culled cleanly (`hiz_2_frozen.png`) and restored immediately on unfreeze (`hiz_3_unfrozen.png`) |
| Legacy fallback (`VCS_RHI=d3d11 PS2X_GPU_DRIVEN=0`) | D3D11 | — | Clean drive spot (`frame_ms=33.3`, `black=0`, `dips=0`) | Non-arena path unaffected |

### Frame-time takeaway for Milestone 4

Milestone 3 collapses all `VcsWorld` API draw submissions by `>100x` (`~1,753–2,293` individual draws -> `10–14` indirect calls/frame, cutting total RHI draws by `54%–75%` and trimming `gl_ms` to `1.46–1.60 ms` on RX 7700 XT). On uncapped `drive` (`bench.py`), main-thread `gs_ms` (`8.0–8.1 ms`) and `worker_ms` (`6.5–6.8 ms`) stay nearly flat because CPU still rebuilds `~2,263` `GpuChunkMeta`/`GpuWorldConstants` structs per frame (`~1.2 MB/frame` via `prepareArenaBatch`) and the remaining `~1,545` RHI draws are individual `VcsLit`/`VcsSkinned`/`fx` draws. Eliminating per-frame CPU constant rebuilds + instancing/indirect batching `VcsLit` props in Milestone 4 targets the remaining `~1,500` draws/frame and CPU GS overhead directly.

---

## 2026-11-30 — Host Frame Pacing (`PS2X_FRAME_LEAD=0`) & `GameThread` Optimization Pass

Hardware: AMD Radeon RX 7700 XT, `vcs.exe` ThinLTO (`exp/native-cxx`). Addresses real-world Little Havana / `VSync` pacing drops and top `GameThread` host hotspots without visual/semantic regressions.

### Key changes
- **`PS2X_FRAME_LEAD` default changed to `0` (`ps2_runtime.cpp`):** `gsHwFrameBuildNs() ~ 3 ms` always satisfied the `<= 75%` slack check at `100 fps` (`10 ms`), waking `GameThread` early to overlap with `UploadFrame`/`RenderWorker` and adding `+0.88..+1.09 ms` CPU contention (`87.9 -> 95.7 fps` recovery; `=1`/`=2` remain opt-in).
- **RSL world & `resolveItems` zero-fill/TLS removal (`src/game/vcs_rsl_world.cpp`):** moved hot per-call vectors to single-thread globals; flattened `Piece` + `settleRegion`/`appendRegion` into POD offsets over persistent buffers (`settleRegion 1.7–2.5% + RtlSizeHeap 0.6–0.8% -> 1.0–1.2%`); replaced `table.arena.resize()` (`resolveItems`) and `out.resize()` (`gsVif`) with `reserve` + `insert` (`o_memset` dropped from `2.1%` out of `<0.4%`, driving Little Havana `game_ms 9.01 -> 8.77 ms`); coalesced contiguous `CNT`/`CALL` `addPages` + `insert` in `flattenBlock`.
- **Collision, RW transform, HD World, Anim, and VU0 fast paths:** shrunk `runProcessColNative` inline arrays (`32`/`64`/`128`, hoisted `Vu0RoundGuard`, fixed `hitSphBPtr[bi]`, `vcs_collision_native.cpp`); simplified `rwMatrixMulDirect` SSE range checks to a single `(2*v + 0x01000000) | zeroMask` `minSafe` accumulator (`vcs_overrides.cpp`); removed `lock xadd` atomics, duplicate `bufferUsed()`, and eager `fromBuiltList()` calls from `sectorHook`/`drawableNow` (`vcs_world_hd.cpp`); cached node frame pointers (`frames[128]`) in `statesApart` and eliminated double `R5900Context` copies on `slices == 1` (`vcs_anim.cpp`); replaced stack store-forwarding + post-`fused` `operand()` clamps in `boxClipCore` (`0x0CF8`) and `matrixTimes3Core` (`0x0E98`/`0x0EB8`) with `_mm_shuffle_ps` (`vcs_vu0_native.cpp`, `matrixTimes3Core 1.5% -> 0.7–0.9%`, `boxClipCore 1.0% -> 0.5–0.6%`).

### Measured ThinLTO results (post-final edit)

| Scenario | Backend | Before / Reference | Final ThinLTO | Notes |
|---|---|---|---|---|
| Little Havana drive (`3840x1620`, `VCS_FPS=100`, `VCS_VSYNC=2`) | Vulkan 1.4 | `94.2 fps` (`game=9.01 ms`, `p50=10.1`, `max=19.7`) | **`95.0 fps`** (`game=8.91 ms`, `p50=10.1`, `p95=12.6`, `max=17.4`, `>20ms=0`) | `w5_vk` measured `95.3 fps` (`game=8.77 ms`) |
| Little Havana drive (`3840x1620`, `VCS_FPS=100`, `VCS_VSYNC=2`) | D3D12 | — | **`90.9 fps`** (`game=9.54 ms`, `p50=10.7`, `p95=13.5`, `max=22.9`, `>20ms=1`, `>25ms=0`) | — |
| Little Havana drive (`VCS_VSYNC=1`, `VCS_FPS=100`) | Vulkan / D3D12 | `70.5–74.1 fps` (`14–79` `>20ms`) | **`95.0 fps`** Vk (`game=9.04`, **`0` `>20ms`**) / **`92.4 fps`** D3D12 (`game=9.36`, **`0` `>20ms`**) | Zero frames `>20 ms` under `VSync=1` |
| `bench_avenue.py` (`3840x2160`, unrestricted `101 peds`, `53 <200m`) | Vulkan | `14.16 ms` (`70.6 fps`, `>25ms 214`, `2026-11-27`) / `13.46 ms` (`74.3 fps`, `>25ms 23`, `2026-11-28`) | **`9.61 ms`** (**`104.1 fps`**, `game=8.26`, `host=1.53`, `p99=13.5`, **`>25ms=0`, `>33ms=0`**) | Across `11,006` frames |
| Standing spots (`havana` / `police` / `avenue`, `VCS_FPS=100`, `VCS_TIMING=1`) | Vulkan | — | **`99.9` / `99.9` / `99.6 fps`** (`game 7.24 / 6.24 / 8.39 ms`, `>20ms=0/1/0`) | Stable ~`100 fps` lock |
| Correctness gates (`VCS_SELFTEST=1 PS2X_RHI_DEBUG=1`, Hi-Z freeze, `scenes.py compare`, `cutscene_check.py`, `hdworld_missions.py`, `*_VERIFY=1`) | D3D12 + Vulkan 1.4 | — | **`0` selftest failures, `8/8` scenes, `6/6` missions, `PASS` cutscene/Hi-Z, `0` parity diffs (`col`/`rwframe`/`spheretest`/`vu0`/`rsl`)** | Isolated `VCS_NATIVE_RSL_RENDER_VERIFY=1` (`vcs_rsl_render_native.cpp` untouched): `760/2.88M` diffs |

---

## 2026-12-14 — Frente 2: Port de Arquitetura GS / Sync / Vulkan Cache / VU1 Untimed / `register_split` / FSR 1 (`Tasks 2.1`–`2.7`)

Hardware: AMD Radeon RX 7700 XT, `vcs.exe` ThinLTO (`exp/native-cxx`, commit `a95a72c`). Ports completos das Tasks `2.1`–`2.7` do Master Plan (`docs/superpowers/plans/2026-12-13-sa-improvements-master-plan.md`):
- **Task 2.1:** deduplicação de texturas independente de `tbp0` (`VCS_TEXKEY_ANYADDR`), preservação de origem `m_uploadAtOrigin` (`VCS_TEXKEY_ORIGIN`), AF somente em 3D (`VCS_ANISO_3D`) e mips `TEX1` em 3D (`VCS_TEX1_MIPS`).
- **Task 2.2:** contenção `RenderWorker ↔ GsStage` (`PS2X_GS_BATCH=32`, `PS2X_GS_HOLD=32`, cache lines 64B, `producerWaitingFrame`).
- **Task 2.3:** elimina fences síncronos em `sceGsSyncPath` (`addIoReadAtPc` para `VIF1_STAT`/`GIF_STAT`, fila postada `addIoStorePostedAtPc`, espaço rápido `PS2_FAST_RAM` de 128 MB em `ps2_memory`).
- **Task 2.4:** deduplicação de present (`ps2ShouldPresentHostTick` incluindo VSync, `VCS_PRESENT_DEDUP_MS=50`, `PS2X_PRESENT_REPEAT_MS=8`) e `VkPipelineCache` persistente (`vk_pipelines.bin`) + submit antecipado Vulkan.
- **Task 2.5:** compilação de programas VU1 untimed (`vcs_hle_untimed.cpp`, `ERLENG`/`ESADD` host, CFG MAC backward BFS, `MAX`/`MINI` raw-bit).
- **Task 2.6:** `[general].register_split = 10` em `game/vcs/{overrides,vcs}.toml` (10 partes `~1.20 MB` fora de unity + `PREPEND` no `ps2xRuntime`).
- **Task 2.7:** upscaling espacial FSR 1 (EASU 12-tap + RCAS 5-tap + `exposure^2`) em D3D11/D3D12/Vulkan e `display.render_pct` (`100/85/77/67/59/50`, `Off` / `100%` por padrão).

### Exit Gate ThinLTO (post-`a95a72c`)

| Medição (`vcs.exe --opt lto`) | Backend / Config | Resultado Observado | Notas |
|---|---|---|---|
| `tools/cruise.py run` (`8330 frames`, `138.9 s`) | D3D12, `60 fps` cap | **`60.0 fps`**, `p50 16.7`, `p99 17.0`, `p99.9 18.2`, `max 39.8 ms`, `hitches 3` | **`0/344` (`5+`)**, **`0/114` (`20+`)**, **`0/41` (`50+`)** frames `>20 ms` em rajadas de textura (`decode 0.0–0.3`, `create 0.0 ms`, `112.1 tex/s`) |
| `tools/bench.py` (`6` cenários) | D3D12, `60 fps` | **`60.0 fps`** em todos (`fortbaxter game 4.0`, `city_575_175 5.5` / `2204 draws`, `drive 7.5` / `3573 draws`) | `worker 1.1–6.3 ms`, `render 0.3–1.1 ms` |
| `tools/bench_avenue.py --rounds 2` (`4K`, card `user`, pop irrestrita) | Vulkan 1.4 | `frame 16.54 ms`, **`game 8.04 ms`**, `host 16.54 ms`, `p99 21.3 ms`, `>25ms 0`, `>33ms 0` | `84 peds` (`40 <200m`), `vcs.ini` `display.scale=0` (`3840x2160` nativo) |
| `bench_avenue.py` A/B (`VCS_FPS=0 VCS_VSYNC=0`, `4K`, 1 round) | Vulkan vs D3D12 | Vulkan `frame 16.53` (**`game 8.13`**, `>33ms 0`) / D3D12 `frame 16.81` (**`game 8.33`**, `>33ms 0`) | Host limitado pelo pass de pixel em `3840x2160` nativo |
| `bench_avenue.py` A/B FSR 1 (`4K`, `VCS_UPSCALE=1`, `VCS_RENDER_PCT=100,67`) | Vulkan 1.4 (`100%` bypass vs `67% -> 4K`) | `100%`: `frame 16.82 ms` (`59.5 fps`, `game 8.76`, `host 16.61`, `p99 22.3`, `>25ms 26`, `>33ms 7`) → **`67%` FSR 1: `frame 10.99 ms` (`91.0 fps`, `game 9.61`, `host 1.66`, `p99 15.8`, `>25ms 4`, `>33ms 1`)** | **`2573x1447 -> 3840x2160` (`+53%` fps / `-34.7%` frame time)** com `93 peds` (`47 <200m`) |
| Portões de corretude (`--opt lto`) | D3D11 + D3D12 + Vulkan + Null | **`0` falhas selftest (4 backends)**, **`8/8` scenes (Vulkan e D3D12)**, **`6/6` `hdworld_missions`**, **`96/96` `controls_check`**, **`40/40` `menu_check`**, `cutscene_check` `PASS`, `saves.py` `ok`, `check_upscale` `PASS` (3 backends + lock) | `recompile.py --check` current; `vu1_recomp.py --self-test` ok |

---

## 2026-12-23 - Who calls memcpy and memset; the PS2Recomp fixes measured

Ryzen 7 5800X, RX 7700 XT, ThinLTO, `bench_avenue.py` at 4K with FSR 67 %, the build before (`base`) and after (`new`)
alternated.

- **The profiler walks through the system's DLLs** (`src/debug/profiler.cpp`): `VCS_PROFILE_CALLERS=memset,memcpy` had no
  callers, because a frame in the C runtime ended the walk. What it showed:

  | Function | Share of the game thread | Called from |
  |---|---|---|
  | memset | 3.6 % | `vector::resize` clearing bytes the RSL items' copies then overwrite |
  | memcpy | 3.3 % | the same copies, at the kick (`observe`, `flattenBlock`) |
  | `ZwGetWriteWatch` | 2.9 % | the write watch's fold, once per kick |
  | shown as `strchr` | 1.2 % | `getenv("VCS_SFXMOD")` on every voice of every sound update |

- **Changed:** the items' bytes live in a buffer that does not clear (`ByteBuf`, `vcs_rsl_world.cpp`), and `VCS_SFXMOD` is
  read once. In the profile the memset and the `getenv` are gone, but memcpy went from 3.3 to 6.6 %: it now waits for the
  memory the clearing used to bring in. Net 3.6 + 3.3 + 1.2 = 8.1 % to 6.6 %: about 1.5 % of the game thread, 0.1 ms.
- **On the benchmark that is below the noise:** game ms, base 6.87; new 7.14 and 6.73. Two drives of the same build differ
  by 0.41 ms. The PS2Recomp fixes of the same day (PS2RECOMP_PATCHES.md) are in `new` too: no gain and no loss to see.
- **Measuring:** check that nothing else runs. A file comparison left in the background and another game under test had
  put the same `base` build anywhere from 6.87 to 9.75 ms.
- **Left as they are:** the list and entity guards (1.5 %), which are there for safety; the write watch's fold, whose place
  in the frame is what makes skipping a copy correct; the matrix functions, already SSE.
- Checked: `VCS_RSL_ITEMS_VERIFY=1` on the avenue, 4.6 million draws and ops and 815 thousand blocks, 0 differ; self-test 0
  failures on the four backends; `scenes.py compare` 8/8.

### PGO against ThinLTO on the same code (2026-12-23)

The profile trained again on this code (`--opt pgo --train`), and a second build with most of the game's functions taken
out of it: `llvm-profdata merge --no-function=...` dropped 9,665 of 21,143 entries. **889 of the game's functions were
still in it** (named `fn_...` or after a library function, all ending in `_0x<address>`; the filter looked for `FUN_`), so
the build below is not yet "our functions only", and that one was not measured. Avenue benchmark, game ms per drive (the
first two of ThinLTO are from the comparison above, an hour earlier):

| Build | Drives | Mean | Against ThinLTO | Frame |
|---|---|---|---|---|
| ThinLTO (what players get) | 7.14, 6.73, 7.09, 6.96 | 6.98 | | 8.19 ms |
| PGO, whole profile | 6.43, 6.62, 6.55 | 6.53 | -6.4 % | 7.69 ms |
| PGO, most game functions out | 6.63, 6.66, 6.83, 6.91 | 6.76 | -3.2 % | 7.88 ms |

- Three drives left out: ThinLTO 8.27 and PGO 10.15 (before the load was recorded, cause unknown) and ThinLTO 8.69 (a
  remote desktop session used 32 s of CPU during the drive).
  With them in, the means are 7.48 / 7.44 / 6.76 and the medians 7.12 / 6.59 / 6.75.
- The whole profile's drives are all faster than ThinLTO's; the other profile's overlap them. The 20-30 % noted in
  October and December came from `bench.py`'s spots and older code; it does not show on the avenue now. Why was not looked
  into (`bench.py` was not run again).
- ThinLTO stays the default. A profile that is to be shipped must first lose every name ending in `_0x<address>` too, and
  be measured again; it also has to be trained again as the code changes.

## 2026-12-26 - Ideas from PengVIn: threads, pipelines made ahead, 2 MB code pages

Studied in PengVIn (GPL-3.0; another architecture, the same card and driver) and written anew here. Ryzen 7 5800X, RX 7700 XT,
RADV; the picture hidden, uncapped (`VCS_FPS=0 VCS_TIMING=1 VCS_MIN_STEP=0.05`), standing at (575, 175) and (-655, 755). Two runs of
the game differ by more than these changes do (other traffic, other peds), so each was switched back and forth in one running game,
A B B A, 2.3 s each (control commands `threads`, `largecode`), and the medians compared.

- **Thread priorities** (`src/platform/thread_role.h`, on). The four threads a frame waits for - main, game, GS stage, render
  worker - at nice -5 (Windows: above normal), those nobody waits for - saving caches, pipelines made ahead, the log - at 10 (below
  normal). With 16 other busy processes: 70.9 -> 86.4 fps (+22 %) and 65.5 -> 75.4 (+15 %). On a quiet system: -0.9 % and +0.9 %,
  the noise. Linux lets a user raise a priority only as far as RLIMIT_NICE (CachyOS: enough); where it is refused the log says so
  once and nothing else changes.
- **Threads on cores of their own** (`VCS_PIN_THREADS=1`, off): 174.3 -> 164.9 fps (-5.4 %) and 166.7 -> 161.8 (-3.0 %).
- **Pipelines made ahead** (`src/rhi/vulkan/vk_used_pipelines.h`, on; Vulkan only). `VkPipelineCache` makes a known pipeline cheap
  (0.1 ms), but after a driver or game update each is compiled at its first draw. The device now keeps what its pipelines are made
  from (SPIR-V and state, 240 KB) and makes them on background threads while the game loads. A tour of three districts by day and
  night with the driver's caches cold: 54 made on the render thread, 134 ms in all, the longest 6.7 ms -> 8, 20 ms, 5.4 ms (what
  is left is made at start: compute). The first session ever still makes them as they come. A pipeline not used for 20 sessions
  leaves the list.
- **Code in 2 MB pages** (`src/platform/large_code.h`, `VCS_LARGE_CODE=1`, off; Linux). 48 of the 49 MB of code moved to 2 MB pages
  (the file's own cannot be: the disc is NTFS), but the game thread's time went from 4.21 to 4.18 ms on average over six pairs, and
  the frame rate by -1.7 % and +1.6 %: no gain, for 48 MB more memory.

**Frames in step with the display** (`src/platform/display_pace.h`, Display > Follow the display, on). The main loop's timer
runs at the rate SDL gives for the monitor; the monitor runs on its own clock. Each time the two drift past each other a frame is
replaced before it is shown and the one before it stays for two refreshes. With `VK_EXT_present_timing` the driver tells when each
frame's first pixel went out: the timer now keeps a whole number of refreshes between frames, at a fixed point between two, and
leaves a point that shows frames unevenly for another. Measured on an invisible KWin (`kwin_wayland --virtual`, 60 Hz) with the
timer 1 % off (`VCS_DISPLAY_HZ=60.6`), off and on by turns three times, 12 s each: 42 of 2184 frames uneven without it, 0 of 2160
with it. The price is delay: from the present to the screen 19.8 ms instead of 17.5 (+2.3 ms). A drift of 1 % is far more than a real monitor's; how often it happens there was not measured, as it needs a window on the desktop. Not used: at a cap that is
not a whole number of refreshes, on a variable refresh, with "allow tearing", on D3D11 / D3D12, and where the driver or desktop does
not tell. The self-test runs it against a made-up display (six compositor deadlines, four drifts, jitter).

**AMD Anti-Lag 2** (`VK_AMD_anti_lag`, Display > AMD Anti-Lag 2, off). The driver holds the main loop just before it reads the
input until the card can take the frame. It only helps where the card is the limit. 3840x2160 with FSR 4.1 Quality, uncapped,
83 fps: from input to the GPU being done 48.3 ms -> 42.3 ms once settled (-12 %), at the same 83 fps; off and on by turns three
times in one run, 9 s each, without the tick before the present in either (`PS2X_PRE_PRESENT_TICK=0`), so the gain is the
driver's. With it on, the tick before the present (`PS2X_PRE_PRESENT_TICK`) is skipped: it would read
the input before the wait. The brightness probe of the control channel waits for the GPU every frame and hides all of this:
measure with `PS2X_FRAME_STATS=0`.

**What malloc keeps** (`src/platform/malloc_limits.h`, Linux). A soak on the invisible KWin rose from 976 to 1267 MB in 45 minutes, in
steps of 17 MB, each at a switch between window and full screen. Not a leak in the game: with `MALLOC_ARENA_MAX=1` the same
switches cost 8 MB and then nothing. glibc raises the size from which a block is a mapping of its own up to 32 MB, so big freed
blocks stayed in the arena of each thread that had used one. With the threshold fixed at 2 MB: 24 switches +113 MB -> -10 MB, 32
more +1 MB, and the save starts at 430 MB instead of 494. Uncapped at four spots, side by side: 133.2 / 133.6, 102.9 / 100.9, 76.8 /
76.4, 119.1 / 119.8 fps, at most 4 page faults a frame. Windows' heap gives blocks of a megabyte and more a mapping of their own.

**What is left of the growth** (2026-12-26, Linux, on an invisible KWin at 1080p, FSR 4.1, the AI driving). Memory of the process's
own (RssAnon), with a new spot every 58 s for 110 minutes: 859 MB after 1 minute, 1052 after 30, 1070 after 60, 1080 after 80, 1093 at
the end - 0.8, 0.5 and 0.3 MB a minute over the three half hours from minute 20, in steps with flat stretches between. Its parts:

- The recordings (`VCS_RSL_RECORDINGS_MB`, 256): a spot every 20 s for 15 minutes ends at 988 MB with 256 and at 840 with 64, the
  recordings holding 243 and 53 MB. They fill as new streets are driven, then stay under the limit.
- Window and full screen: 695 switches in 50 minutes left nothing behind; the two states differ by about 15 MB.
- The disc image is mapped: the pages read of it count in the process's total (459 MB after 46 minutes) and are the system's to take
  back. They, not a leak, are why the total (VmRSS) goes on rising, to 1804 MB here.

Not found: what the last small steps are. Lists that double when they are full would look like them.
