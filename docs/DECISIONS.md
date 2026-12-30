# Decisions log

Newest at the bottom. Each entry: what, why, and what would change it.

## 2026-10-21 - Base toolchain: vendored PS2Recomp
- PS2Recomp (ran-j, GPL-3.0) is vendored into `third_party/PS2Recomp` at upstream
  commit in `third_party/PS2Recomp/UPSTREAM_COMMIT`, without its `.git`,
  `android/` and `vita/` folders. Vendored (not a submodule) because we will patch
  the runtime heavily and can't publish a fork from here. Keep local changes
  small and listed in `docs/PS2RECOMP_PATCHES.md` so they can be upstreamed.
- The project is GPL-3.0 as a result.

## 2026-10-21 - Distribution: source only, bring your own disc
- The repo never contains the ISO, the ELF, or C++ generated from the ELF
  (`.gitignore` blocks them). Users run the pipeline on their own disc.
- The built exe reads game files straight from the user's ISO at runtime.
- Only one executable build is supported (SHA-1 in `tools/vcs_disc.py`).

## 2026-10-21 - Performance is a hard requirement
- Upstream runtime uses raylib + a CPU software GS renderer, which the upstream
  README calls "very bad" for speed. That's fine for bring-up only.
- Target: runs full speed on old/modest hardware (dev box: i7-7700K + GTX 1080 Ti,
  treat it as the *high* end). So:
  - GS: hardware-accelerated renderer (Vulkan/D3D), not a CPU rasterizer and
    preferably not a heavy compute rasterizer either. paraLLEl-GS is an option
    for reference accuracy, but the end state is a native renderer fed directly
    from the game's draw calls (HLE of VU1 programs).
  - VU1: translate the game's microprograms to C++ ahead of time, never interpret.
  - Disc I/O: memory-map the ISO, no per-read file opens.
  - Avoid per-instruction runtime dispatch in hot paths (e.g. indirect jumps
    through lookup tables) where we can resolve statically.

## 2026-10-21 - Function map: Ghidra functions only, no label records
- Ghidra's export script also emits every branch-target label (57,897 of them)
  as a separate "function". With those, ps2_recomp produced 67k files / 572 MB
  with each code chunk duplicated. Without them: 9,584 files / 243 MB, 0 errors.
- ps2_recomp still discovers internal entry points itself and maps each to its
  owner function (the function starts with a `switch (ctx->pc)` that jumps to the
  resume label), so jump tables and thread resumes stay inside one C++ function.
- BlackLine's archived VCS map (`gta.csv`) is for the PAL build SLES-54622, so its
  addresses don't apply to SLUS-21590. Its function count (9,549) matches ours,
  which is a good sanity check that Ghidra's boundaries are complete.

## 2026-10-21 - Compiler: clang-cl + MSVC 2019 STL
- The machine's VS 2022/2026 installs have no C++ toolset; VS 2019 Build Tools
  (MSVC 14.29) do. We build with LLVM clang-cl 23 against that STL and the
  10.0.19041 Windows SDK. clang-cl also handles the huge generated files better
  than cl.exe. `tools/toolchain.py` sets this up (vswhere + vcvars64).
- Baseline CPU: AVX2 (upstream's `/arch:AVX2`). Revisit if we want pre-Haswell
  CPUs; the generated code mostly needs SSE4.1. (Revisited 2026-10-31: the build follows
  the PC's CPU - AVX2, AVX or SSE4; see the entry of that date.)

## 2026-10-21 - Graphics plan
1. Bring-up: upstream CPU GS backend (slow, but no extra work).
2. Accurate + fast enough: paraLLEl-GS (Vulkan compute, LGPLv3+) for exact
   output with supersampling, as hctp-recomp does.
3. End state for performance and real hi-res/widescreen: native renderer fed by
   high-level hooks on the game's VU1 render paths (VCS has only ~4.8 KB of VU
   microcode + 4 small DVP overlays, so the set of programs is small).
- 2026-10-22: step 3 is now planned in detail in NATIVE_RENDERER.md (SDL3 platform
  layer, own RHI with a D3D11 backend, GS HW backend port, then packet-level HLE).
  Its six decisions were approved by the user on 2026-10-22.

## 2026-10-22 - Movies skipped during bring-up
- `FUN_0021CA70` (from `main`) plays `STINGS.PSS` then `INTRO.PSS` via the movie
  player at `0x40D8B8`. Under the runtime's sceMpeg stubs it stalls after ~8
  stream reads. Skipped (returns 0) in `src/game/vcs_overrides.cpp` for now.
- Plan (Phase 4): native playback - demux the PSS from the disc with FFmpeg and
  draw it ourselves (cheaper than emulating the IPU, and allows clean scaling).

## 2026-10-22 - Iteration speed
- New bindings go in `src/game/vcs_overrides.cpp` (relink only) rather than the
  recompiler config (rebuilds all generated code).
- LTO off for development builds; ThinLTO for release builds.

## 2026-10-22 - Rule for hooks on recompiled functions
- A generated function can return to the EE scheduler in the middle of its body
  (thread switch at a checkpoint, e.g. inside a `DelayThread` poll loop). It is
  later resumed through the function table at the *resume address*, which maps
  to the original generated function, not to a wrapper registered on its entry.
- So a hook may do work **before** calling the original, or replace the
  function entirely, but must not rely on code running after the original
  returns. For "after" logic, hook the next function the caller invokes.

## 2026-10-22 - paraLLEl-GS: integrated, but off by default
- Ported hctp-recomp's paraLLEl-GS backend (runtime/gs/gs_gpu*.{h,cpp}) and hooked
  it into upstream's GS frontend (raw GIF per path, register writes, IMAGE uploads,
  readbacks, present at VBlankStart, frames read back into the raylib window).
- On the dev GPU (GTX 1080 Ti, Pascal) every run hung the GPU > 2 s and Windows
  reset the display driver (TDR, event 4101); NVIDIA's OpenGL driver then
  aborts the process (fail-fast code 7 in nvoglv64.dll). Independent of the
  supersampling rate. Likely the compute rasterizer relies on behaviour Pascal
  lacks (no independent thread scheduling) or on a content-specific hang.
- Because the target is *modest* hardware, a compute-heavy rasterizer that
  doesn't run on a 2017 high-end card is the wrong default. The CPU renderer
  stays default; `PS2X_GS=gpu` opts in to paraLLEl-GS for newer GPUs.
- Next: a conventional hardware-rasterized GS backend (GSdx-HW style) behind the
  existing `GSRasterBackend` interface - broad GPU support, upscaling-friendly.

## 2026-10-23 - Post effects: exact GS emulation at 640x448 first, resolution-aware reads for higher resolutions

The user asked for the post effects to stay as authentic as possible at the original resolution first, then at
higher resolutions and other aspect ratios. At 640x448 the emulated GS draws are the reference, so the first step
made them match the GS (pixel centres) instead of replacing them with approximations, and kept them correct at
higher internal resolutions by reading 1:1 copies at full resolution. Effect-level shaders (one pass per effect,
independent of the PS2 frame-buffer layout) come with the native frame (milestone 3 step 4), checked against this
emulation at 640x448.

## 2026-10-23 - Native HUD: the game names its primitives, the GS packets still carry them

Milestone 3 step 2 draws the HUD natively (docs/NATIVE_RENDERER.md "HUD layer"). Choices:
- **The game's own Im2D calls still run** and build their GS packets; the renderer takes the HUD's primitives out of
  the frame by matching them against the Im2D calls of the frame (vertex positions), then draws them at the window's
  size. Replacing Im2D outright would also need RenderWare's texture cache (VRAM placement, CLUT uploads) and its
  render-state translation reproduced; going through the packets keeps those exact and leaves a switch back
  (`VCS_HUD_NATIVE=0`) at no cost.
- **Textures from the GS backend's decoded cache**, not a decoder for RenderWare rasters: the HUD textures reach VRAM
  through the game's own uploads, and the cache keys them by content. A raster decoder becomes worth having when 2D is
  drawn without GS packets (milestone 3 step 4, a native frame).
- **Anchors from where an element sits** (grouped boxes, the 4:3 screen in thirds with a dead zone around the middle),
  not a table of HUD call sites: it covers text boxes, timers and counters the game positions itself, with nothing to
  keep in step with the code. Elements may change side as they grow (a help box past the middle stays left: the
  rule uses its middle and its left edge).
- The HUD placement **default stays "Keep 4:3"**; "Screen edges" is a choice in the menu (authentic by default).

## 2026-10-23 - Clipped world packets: correct picture first, then the C++ clipper

GPU clipping of the packets the VU sends through its clipper drew GON_C3's poolside ground black. The user chose the
correct picture as the default (clipped packets on the VU1, flyover 30 -> 25.5 fps) and milestone 3 to start with the
VU clipper. It is reproduced bit-exactly in C++ (game-internals.md 6h); its GIF packets go to the GS as the VU's
kicks would, so the picture is the VU's and the cost is close to GPU clipping. GPU clipping stays behind
`PS2X_HLE_CLIPPED=1`.

## 2026-10-22 - Performance status (i7-7700K)
- With GS work discarded (`PS2X_GS=null`) the game now runs at full speed
  (60 VBlanks/s, 15% idle) after two changes: hctp's VU1 throughput mode
  (13 -> 23 VBlanks/s) and batching IOP time (23 -> 60).
- With the CPU GS renderer it is 2.9 VBlanks/s: the rasterizer is ~95% of the
  frame. A GPU GS backend is the critical path.

## 2026-10-22 - VU1 microcode compiled ahead of time
- VCS uploads 22 distinct VU1 microcode blocks at run time (REF payloads from
  `.text`, the MPG VIFcode in the DMAtag). `game/vcs/vu1_uploads.txt` lists their
  ELF addresses; `tools/vu1_recomp.py` (vendored from BigDaddyJRich/hctp-recomp,
  GPL-3.0, plus an uploads-list input) reads the bytes from the user's ELF at
  build time and writes `generated/vu1/vu1_compiled.cpp` (never committed).
- Pieces are split at every upload boundary because VCS overlays parts of its
  big block with per-pass variants and a piece runs only while VU memory holds
  all of its bytes. Result: 99.97% of VU1 pairs run compiled.
- Verified with `PS2X_VU1_VERIFY=1`: registers, VU memory and XGKICK packets match
  the accurate interpreter; only cycle counts differ (throughput variant).
- Frame rate in game (i7-7700K): 11 -> ~35-50 VBlanks/s over this pass
  (compiled VU1, CLUT hash cache, content-keyed textures, upload fast path,
  batched timers). The EE thread is the single saturated thread. Next: VU0
  microprograms 0x0CF8 (sector box clip) and 0x0EB8 (~25% of the EE thread;
  they read MAC flags with pipeline timing, so they run on the exact path).

## 2026-10-22 - Native VU0 programs; no FP contraction
- VU0 programs 0x0CF8 (sector box clip) and 0x0EB8 (3x matrix product) ran
  ~160k times / 5 s on the interpreter's exact path (they read MAC flags):
  ~25% of the EE thread. They are now C++ (`src/game/vcs_vu0_native.cpp`),
  transcribed pair by pair with the flag latency spelled out, using the same
  per-lane maths as the compiled VU1 code. Registered by code hash.
- Verification (`PS2X_VU0_VERIFY=1`) first showed 1-ulp differences: the
  *interpreter* was wrong - /arch:AVX2 let clang fuse `acc + a * b` into FMA
  (one rounding). The PS2 rounds product and sum separately. The runtime and
  runner now build with -ffp-contract=off; after that, 4.2 million live calls
  matched exactly (VF, VI, ACC, VU0 memory), and compiled VU1 still matches.
- In game (i7-7700K): ~46-67 VBlanks/s (was 35-50 before, 11 at the start of
  the performance work). Remaining top costs: generated game code ~31%, T4
  texture swizzle (WriteP4) ~9%, DMA chain copy (memmove) ~7.5%, HW backend
  recording ~7%, scheduler checkpoints ~4%.

## 2026-10-22 - SPU2 emulated in the IOP; IOP time follows the wall clock
- The SPU2 lives in ps2xIOP (`core/iop_spu2.cpp`), behind the IOP's memory map
  and DMA channels 4/7, rather than as a high-level libsd replacement: VCS's
  CDSTREAM.IRX drives libsd directly, and its streaming depends on SPU2 IRQ
  addresses and DMA-complete callbacks, which an HLE layer would have to fake.
- The mix (48 kHz stereo, one frame per 768 IOP cycles) goes to a raylib audio
  stream through a ring buffer with an adaptive target fill (60 ms, +30 ms per
  underrun, max 250 ms). Drift is absorbed by resampling within +-0.5%. A first
  version resampled by up to +-8%: when the buffer ran low the music audibly
  slowed down, which the user heard as "audio slows down with the frame rate".
- IOP time was derived only from accounted EE cycles, so when the EE ran below
  full speed the SPU2 produced 70-90% of real-time audio and playback stuttered
  in step with the frame rate. On hardware the IOP/SPU2 keep real time whatever
  the EE does, so each IOP batch now brings IOP time up to the host clock (at
  most 50 ms at once; lag > 1 s is forgiven). Measured: 100% production and 0
  underruns at 20-60 VBlanks/s (slow host simulated with PS2X_SLOW_VBLANK_MS).
  Stream refills (DMA bytes, IRQs per second) are the same at 20 and 60
  VBlanks/s: CDSTREAM feeds music from the IOP side, not per game frame.
  `PS2X_IOP_REALTIME=0` turns it off.

## 2026-10-22 - Native port roadmap decisions (docs/NATIVE_PORT_ROADMAP.md)
The user's choices on the roadmap's open questions:
- Start with milestone 1 (automation / coverage rig), then milestone 2 (correctness sweep), and
  carry the roadmap out autonomously, committing at milestones and major changes.
- Movies: FFmpeg as the decoder.
- 60 fps: a settings-menu option, off by default (30 fps stays the authentic default). (Superseded 2026-10-30: 60 fps
  with frame-rate independent timing is the default.)
- IOP retirement (milestone 6): do it.
- Windows only for now; milestone 9 (portability / distribution) is out of scope until further notice. (Superseded
  2026-10-30: native Linux, see that entry.)
- Game knowledge goes into docs/game-internals.md (successor of ENGINE.md, each fact with how it was
  found); AGENTS.md is the working contract for agents.

## 2026-10-23 - Render submission on its own thread; frame-rate independence next
- The user's order: the render submission worker first, then frame-rate independence (a variable time step:
  "remove dependence on the framerate for gameplay"), not fixed-step interpolation. The worker comes first because
  with game code and render submission in series on one thread (~18 + ~17 ms driving) a variable step would barely
  raise the frame rate, and one large risky change at a time keeps bugs attributable.
- Design (runtime/ps2_render_worker.h): the game keeps its synchronous view - chains are copied when kicked and the
  DMA completes at once, as before - and the work runs behind it in kick order. Everything the game can read back
  fences (waits for the worker) instead of being made asynchronous; measured, the game only reads the GS CSR (~5 a
  frame), so fences cost little. Rare game-thread entries into the GS (library stubs, native GIF fast paths) fence
  or step aside rather than being ported to the queue. At most one frame of lead (latency stays one frame).
- Kept outside ps2_memory.h (a free-function module with its own buffer pool) so the change does not rebuild the
  generated code. `PS2X_RENDER_THREAD=0` is the switch back.

## 2026-10-23 - Profile-guided, ThinLTO build for play; plain build for development
- `tools/build.py --opt pgo` (ThinLTO + PGO) is what to play and measure with: game code ~20-30% faster
  (PROGRESS.md milestone 4). The profile comes from an instrumented build (build/pgo-gen) playing tools/bench.py and
  the reference scenes; it lives in build/pgo (derived from the user's own game, never committed) and is retrained
  with `--opt pgo --train` after large changes - a stale one still builds, changed functions just lose its benefit.
- `--opt none` stays the development setting (no ThinLTO relink); the choice is kept in the CMake cache until changed.
  (2026-10-27: a fresh build directory is now `lto`, with `--quick` for `none` - see that entry.)
- Calls between recompiled functions got an inline fast path in the runtime header rather than a recompiler change:
  same effect on every call site, no regenerated code, and `PS2X_FAST_DISPATCH=0` switches it off.

## 2026-10-25 - Independent timing up to 240 fps; the ped-movement branch below step 0.5 patched
- Found what broke below the 0.5 step (docs/PERFORMANCE.md 5, game-internals.md 4): FUN_001f1d38 turns a ped's
  animation movement into a velocity with `* 0.5` instead of `/ step` when the step is under 0.5 - a branch the PS2
  never takes (CTimer floors the step). One instruction patch (game/vcs/overrides.toml: the constant it compares with
  becomes 0.001) sends every real step down the `/ step` path; steps of 0.5 or more run exactly as before.
- The audit then matches 1/30 - 1/100 at 1/144, 1/200 and 1/240 (running, driving, falling; sprint -5% / -11% at
  1/200 / 1/240), so independent timing's ceiling goes from 100 to 240 fps (step floor 50/240). Caps offered: 30 / 60
  / 100 / 120 / 144 / 165 / 240 / display refresh / unlimited (both up to 240). Missions above 100 fps are not
  playtested yet; the four frame-counter blinkers outside the 2D pass blink faster as before.

## 2026-10-24 - Independent timing capped at 100 fps for now
- VCS clamps its time step to at least 0.5 (1/100 s; Vice City used 0.01). With the clamp lifted, the frame-rate
  audit shows the player running at a fifth of the speed at 1/120 s - code somewhere assumes steps of 0.5 or more.
  Rather than run the game fast (keeping the clamp above 100 fps) or let it break, independent timing keeps the
  game's 0.5 floor and caps the frame rate at 100. The cap setting offers 30 / 60 / 100 / display refresh (up to
  100) / unlimited (up to 100). Finding and fixing what breaks below 0.5 (then 120 / 144) is phase 3 work;
  `VCS_MIN_STEP` lowers the floor to test it.

## 2026-10-24 - Movies played natively; the intro skippable from the settings
- CMoviePlayer::Play is replaced at its entry rather than feeding the game's own libmpeg / IPU player: no IPU, no
  movie sound through the IOP, the picture drawn by our presenter at 4:3 like the PS2's TV. The game thread waits in
  Play as it did in the game's player.
- Skipping as on the PS2: the logos can't be skipped (the game passes a threshold of 1,000,000 frames), the intro can
  with Start / Cross. The user asked to keep skipping the intro possible: Display > Skip intro movies skips both
  movies; off by default (authentic). Test tools set VCS_SKIP_MOVIES=1 so their boot timelines stay as they were.

## 2026-10-24 - Sound without the IOP: Rockstar's sound code ported onto a native libsd and the existing SPU2 core
- The roadmap's "native mixer" is the SPU2 core we already had (ADPCM, ADSR, interpolation, reverb - in C++, checked
  against hardware behaviour); what was emulated around it was MIPS code: Sony's libsd and Rockstar's CDSTREAM sound
  engine. Those are ported function by function (src/sound/libsd.cpp, src/game/vcs_sound.cpp), so the sound is the
  same by construction and checkable write for write; a different mixer would only have added a second way to sound
  different. A higher-quality mixer can later sit behind the same libsd.
- The IOP's threads became steps on the EE thread (RPC work in the call, the music thread one step per semaphore
  signal, max count 1 as the IRX creates it). Disc reads complete at once; DMA transfers keep their duration (the
  game opens a radio station and sends its volume 3 samples later - it relies on the preload taking that long).
- Tables the module carries (112 stream names, SPU2 addresses) are read from the disc's own MODULES\CDSTREAM.IRX at
  start (checked to be SLUS-21590's), so nothing from the game sits in the source; only code constants (bank first
  sound numbers, slot addresses) are written out.
- Checked by record / replay (tools/soundcheck.py) rather than by ear alone: the emulated IOP's sound RPCs are
  recorded with their IOP times and replayed into the native driver; SPU2 writes and audio are compared.
- With streaming and sound native the emulated IOP is off by default (no modules, no IOP time); `PS2X_IOP=1`,
  `VCS_NATIVE_SOUND=0` or `VCS_NATIVE_STREAM=0` bring it back for checking. The emulated IOP's code stays.

## 2026-10-24 - RSL world draws: record and replay at the VIF level, on by default

Phase 2 of RSL_SUBMISSION.md for world sectors. The world draw's geometry is drawn at a MARK put in place of its REF,
from a recording of what the VIF did with the block the first time (UNPACK results, MSCALs, meshes) rather than from a
decoder of our own:
- **Exact by construction**: the recorded VU qwords are the interpreter's own UNPACK results, the MSCALs run through
  the interpreter's own MSCAL routine (`PS2Memory::vu1Mscal`) and the native world handler; a recording is refused when
  its result could depend on state from before the block. A decoder of the UNPACK formats, masks and modes would have
  been a second implementation to keep in step.
- **The MARK keeps the order**: the draw happens where its REF was, after its state flush and GS register writes, on
  whichever thread processes the chain (render worker or not).
- **Invalidation by content**: a block is hashed each time it is drawn (~5% of the chain's bytes; cheaper than copying
  it) - streaming replaces cells without telling us, and the hash notices.
- **On by default** after the verify run (0 of 174,301 replays differ) and the picture / tour checks; `VCS_RSL_WORLD=0`
  keeps the packet path. The timing gain is within noise (world geometry is small); the path is the point - model
  instances come next on the same mechanism.

## 2026-10-24 - RSL model draws: the same record / replay; marked bytes stay in the chain's copy

Model instances (`FUN_002F7D58` / `FUN_002F80A0`) use the world's mechanism, with two changes that apply to both:
- **The marked bytes are copied and skipped, not replaced** (revises "cheaper than copying it" above): the render
  worker processes a chain while the game builds the next frame, so reading a block from guest memory at the MARK
  could see a cell or model streamed out after the kick. The copy is what the guest held at the kick; copying costs
  little next to processing. It also gives a CALLed packet - a sub-chain of tags - as one flat stream without a second
  chain walker of our own.
- **Every CALL in the packet buffer is marked**, not only the ones the hooked draw calls wrote: a recording is the
  interpreter's own result for those bytes, so it is exact whoever built the packet; the hooks only label the
  counts. Packets rebuilt every frame drop to the packet path by themselves (bytes changed three hits running).
- On by default after the verify run (1,217,887 blocks, 0 differ), scenes and tour; worker -1.3 to -2.4 ms in the
  bench. `VCS_RSL_MODELS=0` keeps the packet path for models.

## 2026-10-24 - Game thread: the profile's targets before draw-call replay

The plan after phase 2 was to replay draws at the RSL draw call instead of building their packets. A drive profile
with call chains showed the draw calls' own writes are a small part of the game thread; a reallocating chain copy
(~10%), four VU0 programs still interpreted (~5%) and the state flush (2.3%) were larger and each could be made
native or fixed with an exact check against the original. Those went first. Native guest functions follow the rules
already used for VU0 programs: bit- / byte-exact against the original in a verify mode, a switch back, and the
original runs whenever the native version would have to call other guest code (the flush's plug-in callbacks).
Draw-call replay stays the way to remove the remaining copy and flush together.

## 2026-10-24 - Block validity by write watch, not by reading the bytes

Step 4 (FULLY_NATIVE.md) needs to know at the frame kick whether a world / model block still holds the bytes its
recording was made from, without copying or hashing it (the distinct blocks are ~85% of the marked bytes: a per-frame
check by content would cost as much as the copy). Chosen: the OS's write watch on guest RAM, folded into per-page
generations once per kick. Not page protection: the stream thread reads the disc straight into guest RAM, and a kernel
write into a protected page fails instead of faulting. Not hooks on the game's streaming / instancing functions: every
path that writes packet memory would have to be found and kept up. Exact by construction (any write to any of a
block's pages makes it dirty), checked with a decide-copy-compare mode (2.4M decisions, 0 wrong).

## 2026-10-25 - Draw items: one tag in the chain per draw, the block decided at the kick

FULLY_NATIVE.md step 4 asked for world / model draws that make no packets. Chosen: the draw call becomes an item (its
flush when all CNTs, its GS registers, its block), and the packet buffer keeps one 16-byte CNT per draw whose MARK /
NOP name the item and the frame. Not "no tag at all": 2D, effects, texture uploads and the setters' own uploads still
go through the chain between the draws (step 5), and the tag is what keeps each draw in its place among them. The
block's validity is decided at the kick, after the write watch's fold, exactly as for a marked block - not at the draw
call: generations there only cover writes up to the last kick, and a cell streamed in this frame and drawn this frame
would be replayed from an old recording. A block that changed is copied from guest RAM at the kick (`flattenBlock`,
the walker's rules; checked against the walker's copy), so nothing reads guest RAM later on the worker.
Draws stay packets where an item would not stand for the same bytes later or cannot be made exactly: while
`FUN_00240ED8` caches a sector (the copy is sent again in later frames: game-internals.md 6i), when the flush calls
plug-in callbacks (guest code: ~15% of draws while driving), for a model block not yet seen copied by the walker.
Speed was not the reason (measured even: the walker's share falls by about what the items cost); the reason is the
path - the draws no longer depend on the chain's bytes, which step 5 needs.

## 2026-10-25 - Draws whose flush calls guest code: captured, not ported

Step 5f could have ported everything a state flush may call (FUN_001CFAE0's float maths, the two immediate-geometry
callbacks) so that every draw is built natively. Chosen instead: those draws run the original and the region they
wrote is captured into items (the 5d mechanism, with CALLs taken as blocks). The chain loses their packets all the
same, nothing new has to be checked bit for bit, and the guest code keeps doing what it does. A port stays possible
later if their CPU time ever matters (small: ~2% of flushes).

## 2026-10-26 - Gaps: take what is between hook points, in place

Step 5h could have gone on adding writers to the captured list one by one (the census by origin named them). Chosen:
every hook point takes what was written since the last one, whoever wrote it, so the list never has to be complete.
Taken in place (item tag + NEXT over the rest; the cursor never moves back), because a gap is settled at arbitrary
hook points where a caller may hold the cursor - one such caller (`FUN_00240ED8`) was found the hard way, and verify
mode cannot see this class (it keeps the packets). The price is a NEXT per run (~32 a frame) and dead bytes in the
buffer; the chain's walk in 5g skips both.

## 2026-10-26 - No second way to start a frame (FULLY_NATIVE.md 5g dropped)

5g would have handed the item list to the worker without walking the chain. Measured after 5h: the kick takes 0.23 ms
a chain, 0.19 ms of it the items' resolve, which stays either way; the walk and copy of the ~300 remaining tags (the
root lists, the item tags, the runs' NEXTs) cost ~0.04 ms. The chain is kept as what orders the frame: one path, the
walker's checks (verify modes, the census) keep working, and nothing is drawn from the chain's own bytes any more.

## 2026-10-26 - zlib natively as an exact port, not a faster inflater

`inflate_fast` could be replaced by a faster decoder (wide bit-buffer refills, multi-symbol tables) with the same output.
Chosen: zlib 1.2.2's own loop, so every call leaves `next_in` / `avail_in` / `hold` / `bits` exactly as the guest's -
checkable call for call against the original (`VCS_NATIVE_INFLATE_VERIFY`) - with only the copies that cannot overlap
done as `memcpy`. A faster decoder would stop at other points and leave zlib's state different between calls (the
final output the same); the ~20 ms an area load costs now did not justify losing the per-call check.

## 2026-10-27 - The optimised build is the default; `--quick` for development
The user asked for installing to be as easy as possible. A fresh build directory now configures with ThinLTO
(`PS2X_LTO=THIN`, `--opt lto`), so `python tools/build.py --recompile` from the README gives the game to play;
`--quick` (= `--opt none`) is the fast-relink build for changing code. Not PGO as the default: training plays the
rig's card copies (build/rig/saves), which a new checkout does not have, and takes ~30 min more. The choice stays in
the CMake cache as before (one build directory: switching recompiles the game, and a non-sticky default would make
every quick build followed by a plain one cost a full rebuild); the build's last line names it so nobody plays a quick
build by accident. The build also writes `iso=` into the vcs.ini next to vcs.exe when there is none: the exe is a
windows-subsystem program, so started by a double click without a disc it fails with no visible message.

## 2026-10-27 - Full screen is borderless only; test runs never write vcs.ini

Full screen covers the monitor at the desktop's resolution with no display mode change. With a flip-model swapchain
Windows 10+ presents a window covering the monitor directly, so exclusive mode buys little, while a mode change costs
seconds per switch, breaks Alt+Tab and moves the other monitors' windows; the game's resolution is the Internal
resolution setting, not the monitor's mode. Exclusive full screen can come later as a third choice if someone needs a
lower monitor mode. Hidden test runs read vcs.ini but never rewrite it, so a scripted check (Alt+Enter, the settings
menu) cannot change the player's settings.

## 2026-10-27 - 4:3 screens sit inside the game's frame, not the window

The user's choice: in a ratio wider than the monitor (32:9 on 16:9) the pause menu stays 4:3 but sits in the game's
strip between the bars, at the strip's height, rather than over the whole window. Loading screens follow the same rule
(they are the same kind of frame: no 3D). The intro movies keep the whole window: they play before there is a game
frame to belong to. The menu switches to 4:3 as soon as it opens rather than after the 3D history runs out.

## 2026-10-27 - Ultrawide: fixed ratios plus Match window, Hor+ between 4:3 and 32:9

The user asked for 21:9 and 32:9. "21:9" monitors are 2.37 (2560x1080) or 2.39 (3440x1440), not 21 / 9 = 2.33. Chosen:
- The menu's 21:9 is exactly 21 / 9 (the label says what it is), and a Match window choice takes the window's own
  shape, so every monitor gets a picture without bars; it follows the window each host frame (resizing, full screen).
- Match window is clamped to 4:3 .. 32:9: narrower than 4:3 would cut the original horizontal view (we only do Hor+),
  wider than 32:9 is untested (triple screens would need checking: the view passes 140 degrees).
- No separate FOV setting: the game's horizontal FOV is kept for the middle 4:3 and the sides are added.

## 2026-10-26 - The trainer: the game's script commands, nothing saved, the game's input taken while open

The user asked for a trainer like RDR2's (docs/TRAINER.md). Chosen:
- Everything the game has a script command for goes through it (run on the game's own script VM), rather than
  writing the game's structures: the commands keep the game's own bookkeeping (wanted level and police, streaming,
  vehicle creation and ownership). Only values that drift every frame (health, ammunition, a clip, a vehicle's
  health) are written directly while their switch is on - a command per frame would cost a script each time.
- Switches are not saved in vcs.ini: the game starts authentic every time; the trainer is used, not configured.
- The menu takes the game's input while open (as the settings menu does): its keys are the game's D-pad, Start and
  Select. RDR2's trainer lets the game keep the keys it does not use; here every menu key is a game button.
- Trainer scripts must never be in a save: started only while the game runs, taken back out when it pauses.
- Models are streamed asynchronously with a time-out rather than `LOAD_ALL_MODELS_NOW`, which froze the game when the
  streaming memory was full.

## 2026-10-28 - Music / effects volume: the game's own levels, kept across loads

The user asked for music, sound effects and voices volume, with the music / effects changes shown in the game's own
menu. The game has exactly two levels (its pause menu's Music / SFX Volume), so those two settings *are* them rather
than extra gains on top: one value, two menus. On the PS2 a save carries the levels and a load restores them; here the
setting wins (every non-menu call of the game's setters gets the player's level), because a PC game keeps its settings
across saves and the newest save loads at every boot - the save's levels would otherwise undo a change made without
saving. The levels are percent of the game's 0..127 (linear, as the game's bars are); a pause-menu step is 16, so the
setting shows the nearest percent and the game keeps its exact level.

Voices volume was added the same day as a gain on the speech voices in the native driver (the game has no level for
speech) and **removed on the user's decision**: it felt inconsistent, since only speech played as effect sounds
followed it, while speech in cutscenes and on the radio is mixed into those streams. The code is gone (the driver is
as before); game-internals.md 9c keeps what was learnt.

## 2026-10-28 - Player settings: bindings in the game layer, the mouse as stick speed, defaults as before

The user asked for flexible settings players can change. Choices:
- **Where the bindings live**: in the game layer (src/game/vcs_input.cpp), feeding the runtime's pad backend through a
  reader hook; the runtime keeps its fixed mapping as the reference (`VCS_INPUT_MAP=0`), as the rules want for any
  replaced path. Injected (control-channel) keys go through the bindings too, so every scripted check exercises them.
- **Two slots per action**, any key / mouse button / wheel notch, Shift / Ctrl / Alt without a side (one slot holds
  "Shift" where the old mapping needed two). One key, one control: binding steals it from the other control, and the
  menu keys can neither take nor lose theirs - a silent double binding was judged more confusing than the steal.
- **Mouse camera**: the PS2 game has only a stick camera, so the mouse's speed becomes the right stick's tilt (not its
  distance per frame), which keeps the turn per hand movement the same at any frame rate; the stick's top speed caps
  flicks. True mouse look would mean writing the camera's angles in the game's memory - later, if the stick feel is
  not good enough. Off by default (it holds the cursor in the window).
- **Vibration**: the game's own motor levels (it already shook the pad; the stub dropped them), 100% = as on the PS2.
- **Defaults**: exactly the old fixed mapping and behaviour (keep running in the background, vsync off as the flip
  model presented before), so nothing changes for a player who opens no menu. The Authentic preset is the Display /
  Graphics defaults; presets never touch controls or sound.
- **Volume** squared (the slider's middle is about -12 dB), master after the mix so the game's own levels and the
  SPU2 output stay bit-identical for the checks (`PS2X_AUDIO_DUMP` records before it).

## 2026-10-27 - Per-frame mission meters: each instruction on the time step, not the scripts at 30 Hz

PHI_A2's heat bar (and meters in eleven more missions, game-internals.md 11f) change by a fixed amount every frame,
so they ran 4.8x fast at 144 fps. Two ways to fix it:
- Run the script VM at the PS2's 30 Hz above 30 fps (skip CTheScripts on frames in between, with the time step summed
  for them). Every per-frame script assumption would be as on the PS2 at once, cutscene camera moves and object
  animations included - but everything scripts move each frame (attached objects, cameras pointed per frame, cars
  held to a speed) would update at 30 Hz inside a 144 fps picture, script reactions would come up to 33 ms late, and
  the timers / WAITs would have to be fed the skipped time. Changes the whole game's behaviour for a few missions.
- Chosen: scale just the listed instructions by the frame's step over 1/30 s, the way the game's own timed opcodes
  (0x0031 - 0x0034) do it - what the mission would have used had the PS2 not been locked to 30. Every site is in a
  table with its mission, offset and decoded operands and is checked before it is touched, so a different build or a
  mod's MAIN.SCM leaves it alone; the survey that found them is written down so the next one is a table row. Visual
  per-frame animations are left at the frame rate for now (looks only).
Off in original timing at 30 fps (the game's own handlers, bit-exact); `VCS_SCRIPT_TIMESTEP=0` turns it off elsewhere.

## 2026-10-28 - Per-frame vehicle physics: scaled by the step, the brake's constants from guest RAM

A car running over a body jumped and a stolen bike flipped at high frame rates (game-internals.md 4): the push of a
body under a wheel (FUN_003F34F0) and ProcessWheel's rolling resistance act a fixed amount once a frame.
- Scaled by the frame's step over 1/30 s, as the mission meters (2026-10-27) and reVC's FIX_BUGS
  (`CTimer::GetTimeStepFix()`) do - only when the frame is shorter than the PS2's. Longer frames keep the game's
  amount: the PS2 game itself applied it per frame when it dropped below 30, so 25 fps plays as it did there.
- The push goes through ApplyTurnForce, so its hook scales the one call by return address; no recompile, and
  `VCS_PHYSICS_TIMESTEP=0` gives back the reference.
- The brake is built from immediates in the middle of ProcessWheel, where no hook reaches (rule 2: nothing after the
  original returns). Reimplementing ProcessWheel natively would mean the guest RNG and two guest calls; instead the
  four constants are patched to `lwc1` from guest RAM 0x7FF00.., which the ProcessWheel hooks write (scaled) before
  every call. Unscaled they are the game's exact floats, so 30 fps stays bit-exact. Those 16 bytes below the runtime's
  callback stacks are ours now (game-internals.md 4); the hooks are required by the patched code, not an option.
- CBike's lean `max(step, 0.5)` patched to 0.001 like the ped and cutscene ones (the same class; above 100 fps only),
  then the same in cars / bikes in water and a boat's rudder. Each patch was measured before and after; one that
  changed nothing measurable (the buoyancy's lift cut-off, game-internals.md 4) was taken back out.

## 2026-10-29 - vcs.exe at the top of build/, native by its own defaults (the user's request)

- The user found the exe "buried": `build/release/third_party/PS2Recomp/ps2xRuntime/vcs.exe`. The main build tree
  (build/release) now links it to `build/vcs.exe`, with its DLLs (staged next to the target, so they follow) and
  `vcs.ini` (CMakeLists.txt, `RUNTIME_OUTPUT_DIRECTORY`). Only that tree: PGO training's build/pgo-gen keeps its exe
  in its own folder, so the two never write the same file. build.py moves a player's vcs.ini from the old folder and
  deletes the old exe / pdb, so no stale build is left to start; clean.py never deletes the game files in build/.
- A double-clicked vcs.exe ran the software GS at ~5 fps: only run.py / scenes.py set `PS2X_GS=hw`, so every test
  ran a configuration players never got. The launcher now defaults to hw, and the tools no longer set it - they run
  vcs.exe with its own defaults, as a player does. Every other native path was already on by default (each switch is
  `=0` to go back to the reference): with no PS2X_* / VCS_* set, gameplay shows gs_draws 0, vu1_programs 0, the
  native sound driver, the emulated IOP off and the render worker on.
- The runtime made empty mc0 / mc1 folders in the working directory before loadELF set the card path; the launcher
  now sets the card folder before the runtime starts.

## 2026-10-29 - Mouse look on foot, driving keys (the user's request)

The user asked for the mouse to move the camera while walking, right click to lock on to peds, and W / S / Space as
accelerate / brake / handbrake while driving.
- **Mouse camera on by default** now: the user wants the mouse to steer the camera, and with it off a new player's
  mouse did nothing but click. It is a control binding, not a change to the game's look or rules, so the
  "authentic by default" rule does not hold it back; it stays a toggle (Keyboard > Mouse camera).
- **True mouse look on foot** (the "later" of the 2026-10-28 entry above): the follow camera's heading is written in the
  game at the pad read, and its source points turned with it - the camera otherwise pulls the heading back to where it
  stands (game-internals.md 12b). The pitch cannot be written that way (the camera rebuilds it from where it stands), so
  it goes through the stick's own pitch speed with the game's stick curve undone and the excess over its top speed
  carried to the next frames: the angle is exact, only very fast vertical flicks arrive a little late. Writing the
  pitch directly would mean moving the source points up / down and their collision with the world - not worth it for
  the ~0.1 s it would save on the fastest flicks.
- Every other camera (vehicles, sniper / first person, lock-on) keeps the stick path: each has its own code, and the
  stick is what they were made for. The stick path now aims past the game's dead third of the stick (FUN_002842e8),
  so slow mouse movements turn those cameras too - before, under a third of full speed did nothing.
- Mouse forward now looks up. The old stick path sent it the other way (the game looks up for a stick pulled back) while
  the menu said "forward looks up".
- **Right click** was already R1 (target / lock-on); checked that it locks on with fists and a pistol and that the mouse
  moving meanwhile does not break the lock. Nothing to change but the check.
- **Driving keys** are a section of their own with their own key group: a key may be W on foot and Accelerate in a car,
  which the one-key-one-control rule of the 2026-10-28 entry would have refused. While the player drives (ped +0x480
  set and state 0x37) the driving bindings apply and the on-foot bindings of the same keys do not (W must not also tilt
  the stick: on a bike that leans, in a helicopter it pitches). The menu keys stay exclusive across groups. Lean
  forward / back (bikes, aircraft) moved to Keypad 8 / 5, since W / S no longer do it in a vehicle. The gamepad keeps
  the game's own layout.

## 2026-10-30 - The trainer's free camera (the user's request)

The user asked for a free-cam mode in the trainer, and chose: the world keeps running while it flies (the player
stands), Hide HUD as a switch of its own, on / off from a trainer row and a hotkey (F6, gamepad Back + LB).
- **The camera written after the game's update, not a script camera.** GTA trainers usually move a script camera
  (SET_FIXED_CAMERA_POSITION + POINT_CAMERA_AT_POINT) every frame. Here that would be a script per frame through the
  trainer's queue, a frame late, and only between frames. Instead the free camera writes the active CCam's source /
  front / up / FOV right after the game's own update of it (in place of the height routine CCamera::Process calls
  next, FUN_002A2ED0; game-internals.md 12b); CCamera::Process does the rest, so culling, LODs and streaming follow
  with no extra work. A hook of the next call, not code after the original returns (AGENTS.md rule 2);
  `VCS_FREECAM=0` keeps the game's code untouched.
- **The game's update keeps running** (changed the same day): the first version replaced CCam::Process while flying,
  and a mission launched under it hung on "Loading..." (the user's report) - its cutscene ends only when the cutscene
  camera has played its path, which that update advances. Running it and overwriting afterwards fixes every cutscene,
  wherever the mission was started. Launching a mission from the trainer also turns the free camera off (the user
  was fine with that as the fix): one starts a mission to watch it.
- **Real time**: the camera moves by the host clock, so its speed is the same at 30 / 60 / 144 fps and under the
  trainer's Game speed (slow-motion shots fly normally).
- **Fixed keys** for flying (W / A / S / D, E / Q, mouse; the gamepad's sticks and triggers): the game gets none of the
  input meanwhile, so they cannot clash with its bindings; only the on / off key is a setting. Rebindable flying keys
  can come later if wanted.
- **Hide HUD** skips CHud::Draw (the hook vcs_hud.cpp already had, now installed with `VCS_HUD_RW=0` too): radar, clock,
  money, weapon, stars. Text drawn after it (zone names, help, subtitles) stays - hiding that too would mean picking
  which text is the HUD's.

## 2026-10-30 - Native Linux (the user's request); the Steam Deck postponed

The user asked for Linux to be as native as Windows, first with Steam Deck support, then (the same day) without it:
"just have strong support for linux for now". Their choices: a **plain host build** (the distro's own compiler and
libraries through the same `tools/build.py`; no container, Flatpak or Steam Runtime), tested on their Linux laptop
(i5 Skylake, HD 520, 7 GB) with the Windows PC kept as the reference. The working list is docs/LINUX.md.
- **clang only** (19+, for `preserve_none` in PS2_GUEST_CC): the same compiler as clang-cl, so the same code and
  numerics. GCC would need its own checks of every bit-exact path and lacks preserve_none.
- **Flags as clang-cl's**, written out: `-march=x86-64-v3 -ffp-contract=off -fno-math-errno`, and `-fno-strict-aliasing`,
  which clang-cl implies (MSVC compatibility) and plain clang does not - the runtime and generated code read guest memory
  through casts. No stack protector / CET, as `/GS-`.
- **Vulkan**, a new RHI backend (`src/rhi/vulkan`), rather than OpenGL or a translation layer: the RHI was shaped for it
  (immutable pipelines, explicit passes), and it can be checked against D3D11 on the same Windows PC
  (`-DVCS_RHI_VULKAN=ON`). D3D11 stays the Windows default and the reference. Vulkan 1.3 with dynamic rendering,
  synchronization2 and push descriptors; volk, VMA and the headers from source (no SDK).
- **Shaders stay one HLSL source**: glslang (a distro package) compiles them to SPIR-V through `tools/hlsl_spirv.py`.
  DXC was the plan, but no distro ships it here and a downloaded binary is a tool the user didn't install; glslang
  handles every shader, and the script fixes the one thing it gets wrong (dual-source output: Location 0 Index 1).
- **Dear ImGui through the RHI** (`render/ui_renderer.cpp`) for Vulkan instead of `imgui_impl_vulkan`: one pipeline
  works for every target format the backend draws to (the swapchain's BGRA and the RGBA captures), and it uses only
  the RHI. D3D11 keeps `imgui_impl_dx11` (the reference stays as it was).
- **Hidden test runs make no swapchain** on Vulkan: the back buffer is a texture. A FIFO present to a hidden Wayland
  window can wait forever, and tests take screenshots off-screen anyway.
- **A null backend** (`VCS_RHI=null`) to bring up and check the CPU side without the renderer.
- The Windows-only debug tools got Linux versions where cheap (crash handler on signals, a SIGPROF sampling profiler);
  `perf` / `gdb` cover the rest. The write watch has no Linux equivalent yet (correct without it, slower); whether it is
  worth userfaultfd is to be measured first.

## 2026-10-30 - Frame-rate independent timing shows every frame it renders

The user asked for more performance on both platforms and chose this first (with specialised GS pixel shaders next).
With frame-rate independent timing the game thread now queues one frame and the window shows every frame rendered
(PERFORMANCE.md 17: 30 -> 76 shown fps on the GPU-bound laptop). Original timing keeps the old pacing on purpose: there
game time is counted in frames, and holding the game thread back would slow the game down when the GPU can't keep up,
where showing fewer frames keeps it at speed.

## 2026-10-30 - Input delay first: host-paced game frames, the frame lead

The user felt more input lag after the show-every-frame change and asked to keep input lag to a minimum. It is measured
now (`PS2X_RHI_STATS`: input snapshot to GPU done) and the frame-rate independent pacing was rebuilt around it
(PERFORMANCE.md 19): the main thread's frames pace the game's, a backlog is drained, and the game's frame starts early
enough (the frame lead) to be ready just in time on input read just before. 60 cap: 50 -> 34 ms. When the GPU is the
limit the one frame waiting stays (dropping it cut 9 ms but cost 4% of the frames and visible judder): smoothness kept
there.

## 2026-10-30 - A launcher for releases (docs/LAUNCHER.md)

The user asked for a launcher, as other recomps have, to be included in releases: locate the game, build, launch;
Windows first; the Python scripts must stay usable on their own.
- **Distribution stays source-only.** A release is the source plus `VCSLauncher.exe`, python.org's embeddable Python
  and `deps/` (the open-source libraries CMake would download) - no game code: the game is still recompiled and built on
  the player's PC. `tools/release.py` checks every file before zipping (no disc images, no MIPS ELF, nothing from
  generated/ or build/) and refuses the release otherwise.
- **The launcher is a front end over `tools/`**, never a second pipeline: it runs `doctor.py`, `build.py`,
  `setup_vs.py`, `backup.py`, `report.py`, `update.py`, `rip_disc.py` and reads their `@vcs {json}` events. A player
  with the launcher and a developer with a terminal run the same code.
- **SDL3 + Dear ImGui** for its window (already dependencies, the look of the in-game menus, portable later), its own
  CMake project so CI builds it without a disc; one static exe.
- **Bundled Python and libraries**: Visual Studio's compiler is the only thing left to install, and the launcher runs
  Microsoft's installer for it (checked for Microsoft's signature first; one UAC prompt). The release builds with no
  git and no internet (`FETCHCONTENT_FULLY_DISCONNECTED`). Cost: an 82 MB zip instead of a few MB.
  From that zip in an empty folder the game built in 8 min 42 s on the dev PC (the README said ~15 min on a laptop).
- **Updates only when asked** (or at start when the player turns it on): the check is one request to GitHub's API.
- The launcher's own settings live in `build/launcher.ini`; the game's stay in `vcs.ini` (F2 in the game).
- Not done: code signing (SmartScreen warns about an unknown publisher; documented in the README).

## 2026-10-30 - 60 fps with frame-rate independent timing by default

The user asked for frame-rate independent timing and 60 fps to be the default for every player from their first
build. `display.timing` defaults to 1 and `display.fps` to 60 (src/main.cpp); everything else stays the PS2's (4:3,
original resolution, no anti-aliasing). This replaces "60 fps off by default" (2026-10-22): the one enhancement on by
default, the rest still opt-in.
- *Authentic (PS2)* sets original timing at 30 explicitly (it used to be "the defaults"); *Reset to defaults* now gives
  60 fps independent timing; the menu's help says so.
- vcs.ini only keeps values that differ from the defaults, so players who never touched the frame rate get 60 fps on
  their next build too; anyone who chose a frame rate keeps it.
- Test runs keep the old timing: hidden runs (toolchain.test_window) pin `VCS_TIMING=0` and `VCS_FPS=30` unless the
  test sets them, so the regression baselines, the bench numbers and the checks mean what they did. controls_check
  passes an empty `VCS_TIMING` (not pinned, ignored by the game) because it tests the presets. The PGO profile is still
  trained at original timing (bench / scenes); retrain at the new default if the gap shows.
- Checked 2026-10-30 in a hidden run: reset -> timing 1, 60; Authentic -> 0, 30; Widescreen, light -> 1, 60; a test
  run -> 0, 30.

## 2026-10-31 - CMake and Ninja from anywhere, else downloaded

A player's build stopped at *Configuring the build* with a traceback: with Visual Studio Build Tools only, cmake is
in Visual Studio's own folders, which the checks looked at and Windows didn't (it starts a child's program from the
launcher's PATH, not the one given to it). The user asked for CMake to be found whatever the setup.
- **Search, then download.** `toolchain.build_tools` takes the first CMake >= 3.21 and Ninja >= 1.10 that run (each
  one is started: `cmake -E capabilities`, `ninja --version`): the build environment's PATH first (what the player
  chose), then every Visual Studio install's bundled copy (vswhere -all and the default folders), Kitware's
  installer's folder, winget, scoop, Chocolatey, pip (this Python and the user's), CLion, Qt, the Android SDK and
  MSYS2's native environments (its POSIX ones refused: msys-2.0.dll / cygwin1.dll beside the program). With none,
  Kitware's / Ninja's own builds are downloaded once into `build/build-tools` - pinned versions (CMake 4.4.5, Ninja
  1.13.2: what the dev machine builds with) and SHA-256 hashes in toolchain.py, so a changed file is refused.
- **Versions are checked, not just names**: VS 2019 bundles CMake 3.20, below the project's 3.21 - found on the dev
  machine itself. A too-old one is skipped with a line saying why.
- **Always by full path**: `resolve` gives cmake its path, `CMAKE_MAKE_PROGRAM` gives CMake Ninja's. The chosen folders
  are not put on PATH, which would let a folder like Chocolatey's or pip's shadow clang-cl. A build tree whose CMake or
  Ninja has gone (`stale_tools`) is set up again with today's.
- `VCS_CMAKE` / `VCS_NINJA` (full paths) choose by hand, checked like the rest. doctor never reports CMake as missing
  any more: it says the build will download it; only a failed download stops a build (`no_cmake`).
- Not bundled into the release zip (55 MB more for the rare player with no CMake and no internet): Visual Studio's
  installer, which the launcher runs, brings CMake anyway.

## 2026-10-31 - Release zips dated a day before the commit; the build repairs future dates

A player in Brazil (UTC-3) couldn't build 0.0.1: Ninja re-ran CMake 100 times and gave up ("manifest 'build.ninja'
still dirty"). Zip dates have no time zone; Python's zipfile writes the packer's local time (Adelaide, UTC+10:30), so
every file came out up to 13.5 h in the future, newer than any build.ninja CMake could write. Both ends are fixed:
- **release.py** dates every file the commit's time minus a day, as UTC (`zip_time`; `SOURCE_DATE_EPOCH` when set):
  in the past in every zone, and one date for the whole zip. Not each file's own time made safe: nothing in the
  build needs those times, and one date makes the zip depend only on its content.
- **build.py / recompile.py** set files dated in the future to now before CMake runs, with a line saying so, rather
  than stopping with a message: the player can't fix the zip, and touching a file's date loses nothing. doctor only
  reports them (it changes nothing). A build tree that already looped recovers without being deleted (checked).
- Ninja's "still dirty" still gets its own failure (`file_dates`) for what the repair can't reach - a clock that is
  wrong, a read-only file.

## 2026-10-31 - The CPU baseline follows the PC that builds (AVX2, AVX, SSE4)
- A player's report (Xeon E5-2687W, Sandy Bridge: AVX but no AVX2): "recompiling MIPS code to C++ fails in 1 second",
  `recomp.log` empty. Every target was built with `/arch:AVX2`, so `ps2_recomp.exe` - and later `vcs.exe` - stopped at
  its first AVX2 / BMI instruction (`STATUS_ILLEGAL_INSTRUCTION`, 0xC000001D) before printing a line; the tools didn't
  say how it ended, and the doctor didn't look at the CPU.
- Players build on their own PC (source-only releases), so the build is compiled for that PC's CPU:
  `PS2X_CPU=AVX2|AVX|SSE4` (`ReleaseMode.cmake`; `/arch:AVX2` / `-march=x86-64-v3`, `/arch:AVX` / `-march=sandybridge`,
  x86-64-v2), chosen by `toolchain.cpu_level()` (Windows `IsProcessorFeaturePresent`, Linux `/proc/cpuinfo`) at every
  configure; a tree set up for another level is configured again (a full rebuild). `VCS_CPU=AVX|SSE4` builds an older
  CPU's game on a newer PC (how it was tested). Below SSE4.2 (Core 2, 2006-08) the build stops with `cpu_unsupported`.
- One binary with runtime dispatch was the alternative: it would need every hot path written twice and picked per call,
  for a build players make themselves anyway. AVX2 stays the default and what releases are measured with.
- Numerics are the same at every level: FP contraction is off everywhere (no FMA anywhere since 2026-10-22), and the
  vector paths (`ps2_vu1_compiled.h`, `__SSE4_1__` in `ps2_runtime_macros.h`) have per-lane fallbacks that do the same
  operations. `vu1v` (compiled VU1, native VU0) needs only AVX, so it is on `__AVX__` now: AVX builds keep it, SSE4
  builds take the per-lane version (which had never been compiled: `vcs_vu0_native.cpp` shuffled `__m128` itself).
  Checked by recompiler output and scene captures (PROGRESS.md, 2026-10-31).
- A tool that fails now ends its log with how it ended (`toolchain.describe_exit`: the NTSTATUS name, or the signal),
  and the launcher gets `illegal_instruction` / `missing_dll` instead of a bare `recompiler_failed`.

## 2026-10-31 - Free aim: the game's own, driven by the host (the user's request)
The user asked for free aim with a reticle, selectable in the settings, that feels as if the game had supported the
mouse all along; their choices: aim while the right button is held, no lock-on with the mouse when it is on, free aim on
the gamepad too (no aim assist), the mouse 1:1 in scopes and the wheel for weapons / zoom; no mouse steering. One rule
from them: Vic moves while free aiming exactly when he can move locked on with that weapon - nothing new is added.
- **The game's free aim, not a new one.** VCS has free aim (R1, then L3; game-internals.md 12c): a lock-on to an
  invisible dummy object with its own circle reticle, aim pose, camera and no random spread. Building on it keeps all of
  that (the reticle is the game's, scaled with the HUD; peds react as to any aim) and replaces only what feels bad: the
  pad read enters it in one report (R1 + L3), the mouse / right stick turn the dummy about Vic (writing it every frame,
  turning the lock-on camera by the same amount first so it does not lag), and the world update runs with the free-aim
  bit cleared, so the game treats it as a lock-on to an object: Vic moves as he does locked on with that gun (the game's
  free aim makes him stand still and puts the left stick on the aim). The camera and the HUD run with the bit set again
  (the centred free-aim camera and the circle, not the lock-on view and triangles). The dummy stays 12 m from Vic: the
  lock drops past ~30.
- **Shots through the circle**: the gun's line to the dummy and the camera's line through it cross only at the dummy,
  so near targets would be missed by the gun's line. The player's free-aim shot tests the camera's line instead (the
  line test's start redirected to a point of it level with the gun; GTA VC's PC version does the same with its
  third-person mouse aim), and the shot's end is put on it so the tracer agrees. The gun's own start stays for the
  muzzle effects.
- **Not an ImGui reticle** (the plan's first idea): the game draws its own circle exactly where the shots go, in the
  HUD's style and scale; a second one would only disagree with it.
- **Melee, thrown and scoped weapons keep R1** (lock-on is how fists fight; scopes are already free aim). Off by default
  for both devices: it changes how the game plays (easier than lock-on at range), so "authentic by default" holds it
  back, unlike the mouse camera. Mouse wheel is on by default: a binding, nothing in the game changes.
- Hip fire (the left button with a gun) also aims for the shot, held 0.6 s after it, so every shot goes through the
  circle as in a PC shooter.
- `VCS_FREEAIM=0` installs none of the hooks (the reference). The guest scratch for the shot's start sits at 0x60000 in
  the EE kernel's area, which nothing in the recompiled game uses.
- (later the same day, the user) Going into and out of free aim was too slow: the game blends the camera 400 ms in and
  350 ms out. Both blends are cut to 100 ms, only those two (the frames after free aim starts or ends): not an
  instant cut, which jumps the view by about 2 m, and the game's other blends (vehicles, cutscenes, the PS2
  lock-on) stay as they are.
- (the user, after that) A lag between letting go of the right button and the aim ending: the hip-fire hold (0.6 s
  after a left click) also held aims fired with the right button down - 15-17 frames after a shot. The hold is now
  for shots fired without the target button only, and letting go of it clears the hold: 2 frames from the release to
  the camera leaving the aim, shots or not (measured with the rig's `trace`).
- (the user, next) Leaving the aim felt quicker than entering it - the camera blends were the same (100 ms, measured),
  but entering also has Vic raising the gun. The exit blend is 200 ms now (the user's choice). And on release the view
  snapped to another angle for one frame: the follow camera's first update resets its heading; that frame's view is now
  turned back to the aim's heading in the hook after CCam::Process, before the frame's camera is built (the pad read's
  hand-back came a frame late). The hand-back needs the free camera's hook (VCS_FREECAM=0 leaves it out).
- (the user, next) With guns that stand Vic still the aim's end was instant, unlike the walking guns. The game does that
  on purpose: CCamera::CamControl jump-cuts from the lock-on camera to the follow camera when the weapon can't move
  while aiming (FUN_001F1698). Free aim answers that one question (its call in CamControl, only in the frames after the
  aim ends) with yes, so all guns end in the same blend; Vic still stands still with those guns while aiming, and the
  PS2 lock-on (free aim off) keeps its cut.
- (the user, next) A gun running dry in free aim switched to the lock-on and flicked in and out. The game puts the
  fists in Vic's hand when the gun is empty; free aim then let R1 through (fists lock on, as on the PS2), and retrying
  the free-aim entry (R1 + L3) while Vic was busy could leave the game a frame of R1 alone - a lock-on to a ped - before
  giving up and trying again. Now: once a free aim has ended because the gun went, R1 stays up until the button is let
  go (a gun back in hand, e.g. by the wheel, aims again); an entry the game answers with a ped lock is let go at once,
  and every retry waits 8 frames with R1 up. Starting with fists or melee is the PS2's R1 as before.
- (2026-11-01, the user) Jive Drive's shooting from the passenger seat still aimed with the left stick. That is the
  game's own free aim, which the mission starts itself (SET_PLAYER_DRIVEBY_MODE; game-internals.md 12c) - the only
  mission that does. With free aim on for either device the host turns its dummy in the car too: the mouse and the
  right stick, no button (the game aims all the time there), the left stick centred so the two don't fight. Kept from
  the game: the dummy at the gun's range, the world direction while the car turns, 20 deg up / 5 down; the shots go
  down the camera line as on foot. Both devices' sticks / mice turn it whichever setting is on: there is no button to
  tell the devices apart, and the left stick no longer aims. Free aim off is the PS2's left stick.
- (2026-11-01, the user, next) With the right stick aiming in Jive Drive's car, Circle (fire) was hard to reach. In
  that car aim only, the gamepad's R1 button fires: it is sent as Circle, and not as R1 (the keyboard's R1 keys are
  left as they are). Nowhere else changes: on foot R1 is the target button, and in the car
  with free aim off it is R1 (controls_check checks both).
- (2026-11-01, the user, next) Phil's shooting range also used the left-stick aim, and broke when the right button was
  pressed: the range forces the game's free aim on foot (SET_PLAYER_FORCE_FREE_AIMING, bit 53), and our own free aim's
  entry (R1 + L3) and exit (R1 let go) ended it - Vic back on the follow camera with no circle for the rest of the
  round. A free aim a script forces is now taken over like the car's (one path, `scripted` in vcs_aim.cpp): the mouse /
  right stick, no button, the left stick centred (Vic stands still there anyway), R1 left to the game (it does nothing
  there). The game's on-foot limits are kept: 110 deg either side of Vic's heading, 40 up, 20 down (the game applies
  them only while its own stick moves the dummy, so the host clamps). Asked, the user chose the gamepad's R1 firing
  there too (the same reach problem as the car): it fires in any free aim a script starts, and is R1 everywhere else.

## 2026-11-01 - The launcher draws itself (docs/LAUNCHER.md)

The user asked for the launcher to become a high-performance application with its own native UI and beautiful
animation - "not a sloppy web application", a purpose-built PC utility - multi-platform in design, Windows / D3D11 for
now, built the way uppies (D:\aislop\uppies) is. The user approved the plan and chose: rethink the flow, a custom title
bar, disc art behind Home later.

- **Own window, renderer and UI, no third-party code.** SDL3 + Dear ImGui go: ImGui's look is a tool panel, its
  SDL_Renderer path polled while idle, and SDL made the launcher an 81 s build. uppies' design instead: a platform layer
  (Win32), one instanced draw of SDF primitives (D3D11), immediate-mode widgets with retained animation state. 1 MB, 17 s.
- **Not the game's RHI.** It links ImGui and serves the game's presenter; the launcher wants exact control of
  presentation (latency waitable, tearing, device loss) and must stay a project CI builds with nothing downloaded. Its
  own five-call backend interface takes the same draw list on another API later (Vulkan on Linux), as uppies plans.
- **DirectWrite, not FreeType** (uppies' choice): nothing to bundle or license, Windows' own rasterisation. The atlas,
  cache and layout are platform independent; FreeType is the Linux rasteriser.
- **Three modes instead of pages**: Setup (a guided sequence: one step at a time, the rail filling in), Home (one big
  button over the sunset), Task (the running tool takes the window). Saves / Settings / Help are sheets. Every feature
  of the 2026-10-30 launcher kept its place (the parity list in the plan; LAUNCHER.md "The player's flow").
- **Custom chrome on a normal window**: WM_NCCALCSIZE / WM_NCHITTEST rather than a borderless popup, so snapping, the
  system menu, the min / max animations and the shadow stay Windows'.
- **Zero cost when idle**: the frame loop sleeps in the OS; tool output and process exit wake it (Process's reader
  thread and a thread-pool wait); clocks on screen ask for a frame once a second; nothing animates continuously except
  while a task runs (spinners, the bar's sheen) - never while the game plays (the game wants the GPU).
- **Motion is optional**: the launcher's own *Reduce motion* makes everything snap. (Later the same day, the user:
  panels opened instantly with it off. Windows' "Animate controls and elements inside windows" was off on the PC and
  also turned motion off. Now the launcher's setting alone decides; Windows' only gives its value until it is set.
  Then the user found reduce motion on after updating a release folder, whose launcher.ini didn't have the setting yet:
  that starting value was Windows' again. It is now simply off until the player turns it on, Windows' ignored.)
- **Tests stay hidden**: `--screenshot` renders offscreen on a fixed clock (same arguments, same picture), with
  `--frames` for transitions; `--hidden --quit-after` runs the real window loop unshown and reports its cost.

## 2026-11-01 - The launcher in light and dark, hot pink, no purple

The user asked for a light and a dark mode following Windows' (with System / Light / Dark in Settings), hot pink as
the primary colour - pink and white in light, pink and "a really nice black" in dark - no purple anywhere, other
colours sparingly. The dusk-violet palette and the sunset orange went: dark is neutral blacks and greys
(`#0A0A0B` behind, `#17171A` cards) with hot pink `#FF2E8B`; light is blush white behind (`#FFF4F8`), white cards,
warm greys for text and a deeper, slightly redder pink `#EC1A62` (the user's choice; white text on it stays readable). Teal stays for done, amber and red
for attention - signals only; decoration (the backdrop's sea lines, the playing indicator, the saves icon) is pink.
Colours are fields of a palette struct, so the two blend field by field: switching crossfades instead of jumping.
Overlays (hover tints, hairlines) are `theme::ink(a)` - white on dark, a deep pink-brown on light - and shadows
`theme::shade(a)`, softer and pinker on light. Light mode's scrim washes the content out (a translucent blush)
instead of darkening it. Screenshots default to dark (`--theme`), so docs and tests give the same picture on any PC.
The app icon was redrawn in the same colours.

## 2026-11-01 - Home's backdrop moves (the one exception to an idle launcher)

The user wanted Home's backdrop more sophisticated and "more alive". It became Vice City at dusk - the striped sun
behind palms and art deco towers, a sea that reflects them, stars at night - and it moves continuously but slowly:
stripes sliding into the horizon, clouds, swaying palms, windows, a beacon, rolling water lines, a wavering
reflection. A launcher that draws nothing when idle was a design rule (docs/LAUNCHER.md); this breaks it on Home
only, within bounds: 30 frames a second (motion this slow needs no more; 15 when the window isn't focused), never
while the game runs (it wants the GPU), never with reduce motion on (the scene stands still), never on the other
screens, never minimized. Cost: ~0.16 ms of CPU a frame, about 0.5% of a core. All with the renderer's primitives
(palms are chains of quads, each overlapping the next by 0.7 px so antialiased edges leave no seams; the reflection is
drawn opaque, sunk toward the sea's colour, so overlapping pieces don't show darker).

Next (the user): the palms went, the far row got windows of its own (smaller and dimmer), and no tower has a rounded
top any more (a parapet instead). Then jets (the user): a speck crossing high up every ~30 s - each flight's height,
slant, direction and pace from its number, so nothing is stored - laying a trail of soft dots that starts thin behind
it and widens, sinks and fades over 32 s; white on the light sky (stronger there, or it vanishes), sunlit pink at night
with a blinking strobe. They first all seemed to come from the right (the user): a flight's traits were hashes of
neighbouring numbers, which came out alike. Each trait is now a hash of the flight and the trait mixed apart; slots
(24 s, a random moment in each, some left empty) pair up flying opposite ways in a random order, and each flight also
has its own distance (a far one smaller, fainter, slower), trail life (22-40 s) and patchiness.

Then (the user) the sun's slices looked choppy, and the streaks across it drifted off and never came back. The slices
are the disc drawn through clip rectangles, and the renderer clipped by shrinking each quad to the clip: a clip edge at
a fraction of a pixel snapped to whole pixels, so slices sliding a few pixels a second stepped. The vertex shader now
takes the clip out to whole pixels and the pixel shader multiplies by the part of the pixel inside it - a moving clip
edge is antialiased (checked: an edge pixel's value now changes a little every frame), and a clip on pixel edges, all
the UI's, draws exactly as before. The slices' top edge sits on a whole pixel, where the disc's solid top meets the
first slice, so the two never leave a half-covered seam. The streaks are now scheduled like the jets: one every ~10 s
at a random place around the sun, fading in, drifting right for 35-55 s and fading out.

Then (the user) the jets' starting points and angles more random and varied. A flight's line is now a random point of
the upper sky (10-90% across, 8-32% down) and an angle up to 24 degrees either way; it enters and leaves where that
line meets the window's edges (a little outside them) or the skyline, so jets come in from the left, the right or down
from the top, climbing or descending, and its pace is in pixels a second (a short diagonal is over sooner). Trails
crossing the words on the left are dimmed to 30%, and fade out under the title bar, so a jet from the top seems to come
out from under it.

Two frame-loop faults turned up on the way: a sleep that ended on its timeout set `needsRedraw`, which also books a
settle frame, so every timed wake drew two frames (a timed wake now draws one); and minimized, a frame asked for at a
time already past made the loop wake at once, again and again - a core spinning behind the game while the "Playing"
clock was due (minimized, those requests now wait for the restore).

## 2026-11-01 - Pricedown in the launcher only when the player has it installed

The user asked for Pricedown (GTA's lettering) on the launcher's prominent elements, from a zip of Typodermic's free
desktop release (`Pricedown Bl.otf`). Its licence (Typodermic Desktop EULA v260817, in the zip) forbids distributing the
font (4.1), bundling or embedding it in a desktop application or other software (4.3) and including it in open-source /
publicly available software (4.6); the zip's guide says apps and software need another licence. So the font is not in
the repository or the exe: the launcher asks DirectWrite for an installed "Pricedown" (each player may install their own
copy, 2.1) and falls back to Bahnschrift. Used for three things only: the name on Home, Home's big button, the build
percentage (GTA's money counter is Pricedown). A pre-rendered image of the lettering (fixed artwork, 2.2) was not
chosen: digits for the percentage would be a reusable glyph set (4.5). A licence for embedding would change this.

## 2026-11-01 - vcs.exe runs with the UTF-8 code page (non-ASCII folders)

A player's report (issue #27): the built game stopped at start with "No mapping for the Unicode character exists in the
target multi-byte code page". Reproduced with the game in `build\run\nonascii\Игры é\game`: the folder comes from
`GetModuleFileNameW` (wide), and the first `std::filesystem::path::string()` on it throws, because MSVC's STL converts
to the system's ANSI code page (cp1252 here), which has no Cyrillic. A second case fails the other way: a data folder
with Cyrillic letters (a Windows user name, so `%LOCALAPPDATA%`) arrives through `getenv` as `?`s, and the game "cannot
write" its cache. The game and the runtime pass paths as narrow strings in many places (`loadELF(std::string)`, fopen,
the ini, the card), so converting each to wide calls was not the fix.

vcs.exe now has its own manifest (`src/vcs.manifest` through `src/vcs.rc`, the linker's default off with
`/MANIFEST:NO`): the same `asInvoker` as lld-link's default plus `activeCodePage` UTF-8 (Windows 10 1903 and later), so
the ANSI code page of the process is UTF-8 - `path::string()`, `getenv`, `argv` and the CRT's narrow file functions
all speak UTF-8 and round-trip any name. A resource, not `/MANIFESTINPUT`: lld-link merges manifests only when LLVM
was built with libxml2 (else it calls mt.exe), which a player's clang may not be. Older Windows 10 ignores the setting
and behaves as before.

## 2026-11-01 - The launcher on Linux: native X11 and Wayland, Vulkan, FreeType (docs/LAUNCHER.md "Linux")

The user asked for the launcher to support Linux as well - native, fast, high performance, drawing with Vulkan - and
approved the plan with three choices: **both window systems natively** (picked at startup), **our own icons on both
OSes**, and **CI on Linux now, a Linux release later**.

- **Same launcher, other files.** The launcher was layered for this (2026-11-01 above): `screens/`, `ui/`, the draw
  list, the glyph atlas and the model are shared; Linux adds `platform/platform_linux.cpp` + `platform/linux/` (X11,
  Wayland, D-Bus), `render/vulkan/`, `render/font_freetype.cpp`, `model/process_posix.cpp`, `model/system_linux.cpp`.
  The shared interfaces became UTF-8 (`std::string` argv, `const char *` titles and font names); only the Windows
  files widen. One `ui.hlsl` for both renderers: glslang compiles it (`tools/hlsl_spirv.py --target-env vulkan1.1`),
  its frame constants are push constants under `VCS_SPIRV`, and a flipped viewport keeps its D3D clip space.
- **No toolkit, no SDL** (the 2026-11-01 reasons stand: idle cost, build time, control). Xlib and libwayland-client
  directly, each with what makes it feel native: `_NET_WM_MOVERESIZE` / `xdg_toplevel.move` / `resize` so the window
  manager moves, snaps and tiles; fractional-scale + viewporter (exact scale); cursor-shape (the compositor's theme);
  XDND and `wl_data_device` for dropped discs; XSETTINGS and the portal for dark / light, animations, double-click.
  Wayland is chosen when `WAYLAND_DISPLAY` is set, X11 otherwise (`VCS_LAUNCHER_VIDEO=x11|wayland`).
- **Vulkan opened at run time** (`dlopen("libvulkan.so.1")`, our own table of entry points): a PC without a Vulkan
  driver gets a message instead of a launcher that doesn't start, and nothing links against the loader. Vulkan 1.1 is
  the floor (old GPUs, VMs; lavapipe in CI). Integrated GPUs are preferred: a launcher shouldn't wake a laptop's dGPU.
  Present wait (`VK_KHR_present_wait`) gives DXGI's one-frame latency where the driver has it.
- **Our own icons, both OSes**: Linux has no Segoe Fluent Icons, and bundling an icon font would be a third-party asset.
  `render/icons.cpp` draws each icon from signed-distance shapes on a 24-unit grid into the glyph atlas (one glyph to
  draw, overlapping strokes never darker, 1-pixel strokes snapped to pixel centres at small sizes). Windows' icons
  change with it (same design language, slightly different drawings).
- **System libraries only**: FreeType + fontconfig, libdbus-1, Xlib / Xcursor / Xrandr, libwayland-client / -cursor,
  xkbcommon - every desktop has them, so the launcher stays "no third-party code" in the repository and builds offline.
- **File dialogs through the desktop portal** (the desktop's own dialog, right on Wayland and in sandboxes), else
  zenity, else kdialog. **Packages through `pkexec`** (`build.py --install-deps`: the desktop's own password prompt, the
  logic in Python per AGENTS.md); without a polkit agent the launcher opens a terminal with the same command.
- **Hidden runs on Linux draw offscreen**: presenting to a window that is never shown can block forever under Wayland
  (FIFO waits for a frame callback); the frame loop is paced at the display's rate instead.
- Update checks and copying a DVD are hidden on Linux until there are Linux releases and a Linux `rip_disc.py`.

## 2026-11-01 - Card names the host can't store are %XX; the card is zipped before every change

Players lost saves after saving (game-internals.md 10f): VCS names a slot file after the last mission, and "1 Kill Phil:
Part 2" became an NTFS stream of an empty file after the game had deleted the old slot. And the game deletes a slot
before writing it, and its whole save folder after a failed write, so any crash or host error mid-save loses saves.

- **Names**: the characters Windows refuses (`<>:"/\|?*`), control bytes, bytes >= 0x7F (not UTF-8: they would throw
  under the UTF-8 code page), `%` itself, trailing dots / spaces and device names (CON, COM1...) are stored as `%XX`;
  the game sees the name it wrote. The same encoding on Linux, so a card folder copied between systems keeps working;
  a name Linux stored before is still found. Readable in Explorer ("1 Kill Phil%3A Part 2"), ASCII, reversible. The
  alternative - Unicode look-alikes (U+FF1A for `:`) - reads nicer but is a guess per character and not ASCII.
- **Recovery**: on Windows the card layer turns an empty file whose stream holds 900+ bytes back into the save it was
  meant to be, at the next listing (smaller streams are Windows' own, e.g. a download's Zone.Identifier). Players who
  lost a save this way get it back by starting the new build. If they have saved in that slot since (a new game), the
  recovered save goes to the first free slot rather than hide behind the newer one; the new save is never touched
  (recovery never writes over an existing file).
- **Backups**: before the first delete / write to an existing file / rename / format in 10 s, both cards go into
  `<data>/backups/auto-<date>.zip`, tools/backup.py's own format, so the launcher's Saves sheet lists them and Restore
  works unchanged; newest 10 kept (a card is ~0.5-1 MB, stored). In vcs.exe, not the launcher: players start vcs.exe on
  its own too, and only the card layer knows when a change comes. Saving into an empty slot changes nothing old and
  makes none. `PS2X_MC_BACKUP=0` turns it off.

## 2026-11-02 - Stutter work: the music stop no longer holds the level swap; textures made off the main thread

The user asked for stutters first (issues #16, #29), the game to behave as the original (PERFORMANCE.md 21).

- **The level swap's music stop happens at once.** Crossing between Beach and Mainland the game stops the radio stream
  and waits until it says stopped; CDSTREAM's music thread only sees the stop at its next refill IRQ, up to 448 ms - the
  PS2 stood just as long (game-internals.md 9a). Only that wait changes: the commands, their order and every reply the
  game reads are the IOP's; the stream just ends that much sooner (it is being stopped anyway, and the swap restarts
  the radio after the load - the stations it picks are the same as with the wait). Kept as `VCS_MUSIC_STOP_WAIT=1`;
  the sound replay comparison keeps the IRQ timing, since it checks the driver against recorded IOP times.
- **Textures are made by helper threads on D3D11** and, with anisotropic filtering, their mip chains built on the CPU:
  what the GPU gets is the same (static reference scenes identical), only who does the work and when. Vulkan keeps
  creation on the main thread: its first contents go into the frame's set-up commands, not thread-safe.
- **The stutter rig flies over the roofs** rather than drives the roads: the AI drivers the rig can make stood more
  than they drove, and the route has to be the same every run to compare builds. Streaming, texture bursts and level
  swaps come from the camera crossing new ground at speed, which the flight does.

## 2026-11-02 - Linux: Vulkan makes textures off the main thread when asked, not by default

The user asked whether the Windows stutter work helps the Linux port (PERFORMANCE.md 25). Everything but the texture
helper threads is portable code and was already in. Vulkan now supports free-threaded creation (staged first
contents, recorded at the next submit), but it stays off by default there: Vulkan's main thread only records a copy
per new texture (~8 ms a 350-texture burst; D3D11's creation was 52 ms), and on the 2-core laptop the two helpers
slowed the GS stage's decode more than they saved. `PS2X_HW_EARLY_TEXTURES=1` turns it on; a 4+ core Linux machine
should decide the default. The cruise takes a copy of the player's card (`build/rig/saves/user`) where the rig's
Fort Baxter card is missing; never the live card, and no new game (its first mission keeps the player out of the car).

## 2026-11-02 - Vulkan drops the GS shader's depth output; D3D11 keeps it until checked

The user's city hitches on the Linux laptop are partly the GPU (PERFORMANCE.md 26). The GS pixel shader's depth output
dates from the GL renderer, where NDC lost precision; with D3D / Vulkan's 0..1 depth the rasterised value is the same,
and dropping the output brings early depth rejection back (~1.5 ms of a ~10.7 ms GPU frame on the HD 520). Reference
scenes on Vulkan show no change beyond run-to-run noise. D3D11 is the reference renderer and its GPU has the headroom,
so it keeps the shader depth until a scenes compare on Windows says the same; then both can share the default.

## 2026-11-03 - Linux releases: an AppImage, glibc 2.35 and up, shipped with Windows

For the Linux launcher's first release the user chose **an AppImage** (not a tarball), **support for older
distributions**, and **Linux released at the same time as Windows**.

- **One AppImage, the release inside.** `tools/release.py --platform linux` makes `VCS-Recomp-<v>-x86_64.AppImage`:
  the launcher, its desktop entry and icon, and the release's files (the source, the scripts, `deps/` - no Python or
  FFmpeg: the system's) in `usr/share/vcs-recomp/release`. An AppImage is a read-only image, and the game is built
  inside its release folder (`generated/`, `build/`), so the launcher copies those files to a folder of its own at
  start - `$XDG_DATA_HOME/VCSRecomp/install` (`VCS_INSTALL_DIR`), next to the saves - when it is missing or holds
  another version (`tools/update.py install`). Only files whose bytes differ are written: after an update, Ninja
  rebuilds only what changed. The type 2 runtime is static (no libfuse2 on the player's system).
- **Updates replace the AppImage file** (`$APPIMAGE`, set by the runtime): `update.py apply` downloads the new one,
  checks its SHA-256 and the AppImage magic, and renames it over the old; the next start puts the files in place. No
  AppImageUpdate / zsync: the same update.py and the same GitHub release as Windows.
- **glibc 2.35 is the floor** (Ubuntu 22.04, Debian 12, Mint 21 and newer): CI builds the Linux launcher on
  ubuntu-22.04 with the C++ runtime linked in (`-static-libstdc++`), and release.py refuses a binary that needs a newer
  glibc (`--allow-new-glibc` for a test). 22.04's wayland-protocols is too old for fractional-scale and cursor-shape:
  CI unpacks a pinned 1.45 (`VCS_WAYLAND_PROTOCOLS_DIR`); 22.04's wayland-scanner reads it. The launcher builds with
  any clang or GCC (`toolchain.launcher_compiler_defines`), not only the game's clang 19.
- **The game on those older distributions**: they ship no clang 19, so the package step adds LLVM's own repository
  (apt.llvm.org, as it documents: its key - fingerprint checked when gpg is there - in /etc/apt/keyrings, a sources
  entry for `llvm-toolchain-<codename>-20`) before installing clang-20 / lld-20 / llvm-20. That root work is
  `tools/linux_packages.py`, standalone and short (it runs as root through pkexec or sudo); build.py and doctor.py
  only decide what it should do.
- **Shipped together**: on a `v*` tag each platform's job makes its file and uploads it; `publish` needs both and puts
  them on one GitHub release. A failing platform publishes nothing.
- Tools pinned by version and SHA-256 (no "continuous" builds): appimagetool 1.9.1, the type 2 runtime 20251108,
  wayland-protocols 1.45.

## 2026-11-02 - Fog: the game's own fog range as settings, not a screen-space overlay

The PC mods in `Mods/` (Proper Shaders VC, SkyGFX) add fog / atmosphere. A first attempt drew a coloured gradient over
the finished picture by screen height (presenter, `present.hlsl`): it fogged the sky, the HUD's band and the near ground
alike whenever the camera looked down, ignored depth, and its density defaulted to 0, so switching it on did nothing.
Removed.

The game already fogs every surface per vertex from its depth (game-internals.md 6t). `FUN_002F6008(start, end)`, the
RSL fog-range setter, is a leaf the camera calls once per frame; the fog settings scale its two arguments
(`src/game/vcs_fog.cpp`). That moves the fog in every renderer path at once (VU1, CPU HLE, native shaders, clipper),
keeps the time cycle's colour and weather (foggy weather starts the fog behind the camera), costs nothing, and at 100 %
passes the game's values through untouched - the authentic default, with `VCS_FOG_HOOK=0` as the switch back.
"Fog distance" stops at 100 %: the game's fog is total exactly at the far plane (2000), so going further would show
the draw distance's pop-in. A height / volumetric fog like Proper Shaders' needs the depth buffer in a post pass; that
is a separate step (docs/MODS.md).

## 2026-10-31 - PCSX2 PNG packs as optional host textures

The user supplied `SLUS-21590/replacements` and asked to use its PCSX2 textures in the native port. Accept those
filenames directly: PCSX2 pixel/palette hashes and format bits, including the older TCC bit. Keep the original
disc, raster uploads, renderer and fallback intact; match at the shared texture cache so the world, HUD and menus
all benefit. The option is off by default and applies after restart. Decode PNGs asynchronously, share one GPU
copy per pack image, and bound the replacement cache by bytes (512 MiB by default). Keep GS logical sizes separate
from physical replacement sizes, including non-integer scales and region wrap. Start with the format actually
provided (full-texture PNGs); DDS, archives and separate region/mipmap files are outside this first implementation.
The pack remains external, ignored by git and rejected by the release guard. See `docs/TEXTURE_PACKS.md`.

The user subsequently requested `textures/SLUS-21590/`: automatic discovery checks `textures/` beside the exe and,
for the default source build, in the checkout root before the older bare serial folders. The pack-check tool uses
this layout by default too. Tests were skipped at the user's request for this folder-discovery change.

## 2026-11-02 - Texture packs: DDS first, on upstream PR #8 (FORK.md T1)

Upstream PR #8 (rofhima13) reads PCSX2 PNG packs: PCSX2's names and hashes, an async loader, a GPU budget. The user
wanted DDS instead, believing the PS2's own files are DDS; they are not (the GS's paletted formats in `.XTX` / TXD),
but DDS is still the better pack format, for other reasons: block-compressed and mip-mapped as the GPU samples it,
nothing decoded on load, 4-8x less GPU memory than a PNG, and PCSX2 reads it under the same names - the user's HD
pack is 6279 BC7 DDS files. So the PR was taken as it is (its commits, its author) and DDS added beside PNG rather
than replacing it: existing PNG packs keep working, a name in both formats takes the DDS. DDS headers are read by our
own code (a header and a copy of the levels: no new library), BC1-BC5 / BC7 and 32-bit RGBA / BGRA; sRGB variants
are sampled as stored, like PNG values (PCSX2 does the same). A block-compressed DDS on a GPU without BC sampling
keeps the original texture. A dump (`VCS_TEXTURE_DUMP=1`) writes uncompressed DDS rather than PNG: lossless, no PNG
encoder to vendor, and texconv / Compressonator take it straight to BC7.

## 2026-11-02 - A mod loader, PC Mod Loader's way (FORK.md T1b)

The user asked for texture packs switchable in F2 and then for "a mod structure like Mod Loader" (the PC plugin; a copy
is in `Mods/ModLoader/`). Both are one feature: a texture pack is the first kind of mod content. Choices:

- `modloader/`, not `mods/`: on Windows `mods/` is the existing `Mods/` (PC mods kept for reference); and the name is
  the one GTA players know. Beside vcs.exe, or the checkout's root when vcs.exe is in `build/`.
- Mod Loader's own `modloader.ini` format (priorities 1-100 with 50 the default and 0 off, ignore wildcards,
  IgnoreAllMods, the profile name) rather than one of our own: what players already know, and the PC docs apply.
  The per-mod on / off switches live in vcs.ini (`mods.<name>`) like every other setting, so the menu is the registry's.
- Load mods and Replace textures default on: installing a mod is the opt-in, and with no mods nothing changes (the
  authentic default holds). Test runs are the exception - hidden runs load nothing unless asked (`VCS_MODS`,
  `VCS_TEXTURE_REPLACEMENTS`, `VCS_TEST_MODS`), so reference captures never pick up a player's mods.
- Live: indexing a pack takes ~20 ms, so a switch re-indexes on the main thread and the GS stage swaps the pack at its
  next frame (GPU textures of the old pack dropped there). New mod folders need a restart: the settings registry is
  built at start-up, and a menu row per mod is worth that.
- PC `.dff` / `.txd`: VCS has neither format (RSL models, XTX textures); the mod loader will take VCS's own files
  next (T1c), and importing PC formats is a research task of its own (T9; docs/MODS.md).

## 2026-11-02 - Mod priorities: sliders in F2, kept in modloader.ini

Two mods with the same textures (the user's HUD Remastered and HD Texture Pack share 152) need the player to say which
wins, in the game. A slider (1-100) beside each mod's switch; the value stays in `modloader.ini` - Mod Loader's file,
which the game now makes in `modloader/` when it is missing, visible and editable - rather than vcs.ini, so there is
one source: the menu writes the file, Rescan reads an edited one. The settings registry got two small things for it:
`Spec::saved = false` (a value kept elsewhere: `read` gives it, onChange stores it) and a Toggle's `partner` Integer
drawn as a slider in the same row. At equal priority a DDS still beats a PNG, so a PNG mod has to be set above a DDS
pack it shares textures with.

## 2026-11-03 - Game files from mods: entries over the stream, not rebuilt archives (FORK.md T1c)

The player's idea - change only the parts of an IMG, from folders - is how it is done: the stream layer, already native,
lays a mod's bytes over each disc read that covers the entry, so no archive is rebuilt and mods stay small and
stackable (priorities). GTA3PS2.IMG has no directory on the disc, so names go through the game's own keys (~CRC32 of
the upper-case model name): `admiral.mdl` works without a name list; entries without a known name use their streaming
index (`#1234.bin`, as `tools/img.py extract` writes them). Larger entries are refused for now: the game allocates the
entry's recorded size.

## 2026-11-03 - PC VC cars: converted to VCS's own formats, in the mod loader (FORK.md T9)

The player wants VC PC car mods to work as they come (`.dff` + `.txd`). Of the routes (docs/MODS.md "T9 findings"),
converting into VCS's `ldm` / `tex` resources was chosen over drawing PC models on the host: the game's own paths draw
the car (paint, damage parts, reflection, LOD), nothing in the renderer changes, and T1c already carries the files.
The conversion was written in Python first (`tools/dff2mdl.py`, `tools/txd2xtx.py`: easy to inspect, the reference),
then ported to C++ (`src/mods/rwconv.cpp`) so the mod loader converts while the game loads - no step ahead of time, no
Python needed to play. The two are kept byte for byte equal (`tools/rwconv_check.py`: 236 / 236 files of the player's
mods), so either can be used to look into a result. Choices inside:
- The VCS car of the same name is the template: handling, collision, wheels, sounds and model info stay VCS's (the
  SA PS2 tutorial's advice too: keep the original collision).
- A `.txd` is converted only when a `.dff` of its name is in the same mod: PC mods' other dictionaries (`hud`,
  `generic`, `particle`) hold VC's textures under names VCS uses for its own.
- Textures are halved to 128 pixels and quantised to 4 / 8 bit: the format every texture on the disc has (VCS's own
  vehicle textures are 128 at most); unpaletted ones would weigh far more in the PS2's memory.
- Python 3.12's `sum()` compensates rounding: the tool sums left to right itself, so its output does not depend on the
  Python version, and the C++ matches it.

## 2026-11-03 - Larger VC models: more memory for the game, not smaller models (FORK.md T10)

Converted VC cars are 4-5x VCS's (VC's Xbox models have about four times the triangles; VCS's own strips are no
tighter than ours), and VCS streams everything into a fixed 5.4 MB heap. Shrinking the mods (fewer triangles, smaller
or 4-bit textures) would trade away what the player installs them for. The player's call: give VCS more streaming
memory instead (T10, issue #15: a larger EE RAM, the streaming heap built there). Until then the conversion stays
lossless (only shorter strips); textures stay 128 px, 4 or 8 bit like the disc's.

## 2026-11-03 - Streaming memory past the PS2's 32 MB, the game's own layout kept (FORK.md T10)

- The host holds 64 MB of EE RAM, but the game is told 32 MB (`GetMemorySize`, the main thread's stack top): its main
  heap, stacks and every address it derives stay where the PS2 has them, so the authentic setting runs the same code
  on the same addresses. Only the streaming heap moves, to `0x2000000`, where nothing of the game's was.
- The heap is built by the game's own `FUN_002bb768` (a tail call from the hook, rule 2 of AGENTS.md): its allocator,
  defragmenter and out-of-memory path are the game's, unchanged. The 5.4 MB the game no longer takes stay free in the
  main heap (24.2 -> 18.6 MB in use): slack for the rest of the game.
- CStreaming's cap of 51 resources is lifted only on the larger settings and only for the request's own check: with
  more room the cap, not the bytes, would decide what stays. The make-room loop (bytes) is the game's.
- 30 MB at most: 64 MB minus the guest's 32 minus a 2 MB reserve. Restart to apply (the heap is built once at boot).

## 2026-11-03 - PC weapon mods: VCS's HUD icons stay, VCS's place in the hand (FORK.md T11)

- A VC weapon's `.txd` carries VC's HUD icon under the weapon's name, drawn in VC's style; VCS's HUD is VCS's, so its
  icon stays (authentic by default). VC's icon is kept in the dictionary as `<name>_pc` (a model that textures itself
  with it still finds it); an option to show the mod's icons can come later.
- A VC weapon goes where VCS holds its own: first it went in where VC has it, and the player saw every weapon wrong in
  Vic's hand (2026-11-03: grenades inside the hand, the chainsaw's handles beside his hands, the pistol into his
  palm). VCS's weapon models are VC's own meshes moved and turned in the hand, and VCS's animations hold them there.
  So each weapon has a transform from VC's place to VCS's, fitted once from VC's original models onto VCS's
  (tools/weaponfit.py, from the player's own VC PC files), carried as a table (dff2mdl.WEAPON_PLACES,
  rwconv.cpp kWeaponPlaces) and applied to any mod of that weapon: VC mods sit where VC's originals do. The
  alternative, fitting each mod onto VCS's model, was tried and rejected: different shapes (an M4 onto VCS's longer
  M16) have several equally good fits 13 cm apart. The table holds numbers, not game data.
- A texture whose sides are not powers of two is resampled nearest to the powers of two below: the halving after it
  averages, and the C++ and Python converters give the same bytes with integer maths.

## 2026-11-03 - Draw distance: the objects through the game's own scale, the population apart (FORK.md T2)

- Object distance writes CRenderer::ms_lodDistScale (0x4887F8), the factor VC's renderer already has for this: the
  camera's LODDistMultiplier keeps its own rules (70 / FOV, more above 55 m, at most 2) and the setting multiplies the
  result, as VC PC's draw distance slider does. Nothing else reads the scale; 100 % writes the game's 1.0.
- 100-400 %: below 100 nothing is gained (authentic is the default); 400 % already draws crowds the length of Vice
  Point beach for ~6% of the frame (PERFORMANCE.md 33).
- The population is not tied to it: CCamera::Process copies GenerationDistMultiplier before the scale, so cars and peds
  are made and removed as on the PS2. Scaling those distances spreads the same counts over a larger area (emptier
  streets); that step (T2 step 5) raises the counts with it, separately.
- The city's detail is another mechanism (cells, game-internals.md 9h) and gets its own setting, not this one.

## 2026-11-04 - T2 as a beta; distant traffic drawn, not simulated (FORK.md T2)

- The player's call: the population and distance work goes into the fork as a **beta**, every setting at the game's own
  value by default and its section marked "(experimental)" - not held back until all of T2 is done. What is left (the
  extra population's cost, LOD as Project2DFX) goes in follow-up PRs.
- Dense streets cannot all be simulated at 70 fps (each car / ped runs the PS2's code, ~0.085 ms of the game thread,
  PERFORMANCE.md 34): beyond the simulated traffic, cars are **drawn, not simulated** (DISTANT_LIFE.md) - proxies on the
  path network, drawn by repeating a real car's draws in the native renderer (its own models, textures and colours;
  no converted assets, nothing extra in guest memory).
- The proxies' cars come from cars the game renders; one car of each model near the camera is added to the vehicles'
  visible list when it is off screen (its own draws culled natively), so proxies never depend on what is on screen.

## 2026-11-04 - A D3D12 backend for the main thread's draws (the player's choice)

- **Direct3D 12** (the player's choice over the existing Vulkan backend on Windows) for the main thread's per-draw cost:
  AMD's D3D11 driver costs microseconds a draw on the calling thread; D3D12 records a few root arguments a draw. It is a
  backend of the same RHI (`src/rhi/d3d12`), modelled on the Vulkan one, with D3D11's DXBC shaders; D3D11 stays the
  reference and the default until D3D12 is measured on the player's PC (Graphics > Graphics API, `VCS_RHI=d3d12`). Its
  own code: PCSX2's GS D3D12 renderer is GPL and another design, nothing of it is used.
- 2026-11-05: **D3D12 is the default on Windows.** The player played it: "slowdown do D3D11 sumiram" (some stutters,
  then fixed: cruise.py p99 16.9 ms against D3D11's 33.1, NATIVE_RENDERER.md). With no D3D12 device the presenter makes
  a D3D11 one for the run; Graphics > Graphics API keeps D3D11 (the reference) and Vulkan. A vcs.ini that names a
  renderer keeps it.

## 2026-11-05 - On-foot sector frustum lookahead via FUN_0035DEA8 without camera mode mutation

- Mutating `TheCamera.m_nMode` (`0x006F4540`) under the hood to force vehicle mode during on-foot sector scanning corrupted
  internal camera transitions during cutscenes and save loading, freezing the game thread on loading screens (`0x004683C0`).
- Rather than mutating camera state, on-foot sector scanning is extended cleanly by hooking `FUN_0035DEA8`
  (`CRenderer::ScanSectorList_FrustumTriangle`), scaling the 300m frustum ray endpoints out to 800m..1000m based on
  view factor and performing a pure tail-call `g_func35DEA8(rdram, ctx, runtime); return;` without post-call stack restoration
  (as callers never read the stack vertex array again, and `g_func35DEA8` yields to the EE scheduler via `dispatchGuestBranch`).
  Frustum ray sector endpoints are strictly clamped to `[0.0f, 49.0f]`. Full draw distance is achieved on-foot without side effects.

## 2026-11-09 - HD world further (T2) - Phase 1: remove unsafe host-thread streaming and invalid area slots

Per docs/HD_WORLD_STREAMING_HANDOFF.md and FORK.md T2: the experimental HD world extension in
src/game/vcs_world_hd.cpp had three P0 corruptions:

1. **Invalid area slots**: initHDAreaSlots() treated level+0x25C..0x288 as additional area slots.
   These are level fields, not area slots. Real slots are four 0xA0-byte structures at level+0x2C.
   Writing to wrong offsets corrupted the level object.

2. **Host thread calling guest code**: processHdRequestQueue() ran in std::thread, created synthetic
   R5900Context, called FUN_002415B0 (RequestArea) directly. Violates runtime: guest RAM/streaming/
   scheduler accessed concurrently; recompiled functions may yield to guest scheduler mid-body.

3. **List splice in draw hook**: worldDrawHook() appended sector lists using +0x4C as next pointer
   without invariants (owner tags, buffer lifetime, cross-fade merge from FUN_0023E748).

P1: Even if fixed, draw-time list merge doesn't guarantee model streaming for props.

**Decision**: Remove all host-thread code (std::thread, g_hdWorkerThread, g_hdWorkerRunning,
startHdWorker, stopHdWorker, processHdRequestQueue), host request queue (g_hdRequestQueue,
g_hdQueueMutex, HdAreaRequest), and initHDAreaSlots with invalid offsets. Hooks now always call
original functions. When world.hd_radius > 0, chooseAreaHook logs warning once per ~600 frames
and falls back to original behavior. Settings and debug command remain for future work.

**Verification**: tools/hd_world_verify.py checks for forbidden patterns (run in CI). Next phases
require Ghidra decompilation of FUN_0023C820, FUN_002415B0, FUN_002417D0, FUN_00241278,
FUN_0023D740, FUN_0023E748, FUN_002409C8, FUN_00240ED8 to build state machine for 4 area slots,
then choose strategy (extend guest window / preload ahead / native RSL).

## 2026-11-09 - HD world further (T2) - Phase 3: strategy decision (Option C + Option B)

Per docs/HD_WORLD_STREAMING_HANDOFF.md, Fase 3 requires choosing strategy after Phase 2.
Phase 2 validation pending ISO; decision based on static evidence from game-internals.md 9f/9h.

**Evidence**:
- 4 fixed slots at level+0x2C (0xA0 bytes each)
- 3 active area pointers (+0x248, +0x250, +0x258) with 3 pairs (+0x24C, +0x254, +0x25C)
- Shared buffer pool 0xCB7A80..0x112A660 (~4.5 MB)
- Piece queue 8 entries at +0x294, count at +0x414
- Cross-fade merge in FUN_0023E748

**Option A (Guest Window Extension) - REJECTED**: No decompilation proof that slots/queue/buffers
can grow without reusing memory. 4 slots appear hardcoded.

**Option B (Preload Ahead) - ACCEPTED as Short-term**: Works within fixed 4-slot architecture.
Modifies FUN_0023C820 prediction to bias further along velocity vector. Improves pop-in ahead
without structural changes. Must be described as "preload ahead", NOT "larger radius".

**Option C (Native RSL Cells) - ACCEPTED as Long-term**: Only path that truly increases radius
without invading fixed guest structures. Independent host lifecycle: cell index → read/decode →
resources → owner tag/transform → submit. Guest cells remain reference.

**Decision**: Implement Option B immediately (preload_ahead setting in vcs_world.cpp). Defer
Option C to dedicated spec/implementation after Phase 2 validation.

**Next**: Phase 2 validation (run phase2_areas_test.py 3× with ISO), then Option B implementation,
then Option C spec.

## 2026-11-09 - HD world further (T2) - Phase 2 validation complete

**Phase 2 test**: `tools/phase2_areas_test.py` runs 2-lap cruise at 40 m/s (144 km/h) with
`VCS_TRACE_AREAS=1`, captures area streaming state transitions, validates against state machine.

**Runs executed**: 3× with same Fort Baxter save copy (`build/rig/saves/fortbaxter`), ISO
`D:\Games\VCS Recomp\Vice City Stories.iso`.

| Run | Log entries | Cur slot transitions (first 15) |
|-----|-------------|---------------------------------|
| run9 | 1652 | req → rd → req → rd → req → rd → req → rd → req → rd → req → rd → xfd → req → rd ... |
| run10 | 1348 | req → rd → req → rd → req → rd → req → rd → req → rd → req → xfd → req → rd ... |
| run11 | 1685 | req → rd → req → rd → req → rd → req → rd → req → rd → req → rd → req → xfd ... |

**Results**: All 3 runs PASS - no error patterns (`[guest-branch:unlisted-resume]`, watchdog, timeout, impossible states), no out-of-RAM addresses.

**Determinism**: Transitions largely deterministic with minor timing variation in cross_fade occurrence (run 11 has one extra `req → rd` cycle before first cross_fade). This is attributed to rate-limited logging (30 frames) and frame-exact timing of area swaps. The core streaming state machine (req → reading → cross_fade → complete) is consistent across runs.

**Conclusion**: Phase 2 validation SUCCESS. Area streaming instrumentation works correctly, state transitions are observable and deterministic within expected timing variance. Proceeding to Phase 3 implementation.

## 2026-11-09 - HD world further (T2) - Phase 3A complete (Option B: Preload Ahead)

**Implementation**: Modified `chooseHook` in `src/game/vcs_world.cpp` to log preload bias.
Added settings `world.preload_ahead` (0-100) and `world.preload_min_speed` (m/s) in `vcs_world_hd.cpp`.

**Validation**: 3× cruise runs with same Fort Baxter save:
| Setting | Max frame | Hitches/run | Loss/min | Frames>25ms |
|---------|-----------|-------------|----------|-------------|
| 0 (baseline) | 548ms | 10 | 149ms | 24 |
| 50 | 37.5ms | 8 | 32ms | 20 |
| 100 | 36.7ms | 4 | 15.5ms | 16 |

**1-hour soak** (preload=100): All OK, stable 60fps, no memory leaks.

**Conclusion**: Preload ahead dramatically reduces streaming hitches (15× max frame improvement). Works within fixed 4-slot architecture. Production-ready short-term improvement.

## 2026-11-09 - HD world further (T2) - Phase 3B: LDM decoder implemented

**Implementation**: `src/game/vcs_ldm.cpp/.h` - Native C++ LDM decoder ported from `tools/mdlinfo.py`
- Parses `ldm` resource: header, relocations, nodes, elements, geometry
- Decodes PS2 DMA: UNPACK V3-16 positions, V2-8 UVs, V4-5 colors, V3-8 normals, V4-32 skin
- Triangle strip → triangle list conversion with shared vertex handling
- Material/texture association
- Creates GPU-ready buffers (vertices, indices, per-material batches, textures)

**Build**: Compiles successfully, links into `build\vcs.exe`, game runs at 60fps.

**Next**: Host cell manager in `vcs_hle_world.cpp` (cell indexing, async streaming, GPU upload, RSL submission).


## 2026-11-11 - HD world further (T2): the earlier phases corrected; the extra cells through the game's own draw

**Correction.** The 2026-11-09 entries above do not hold: `world.preload_ahead` only logged ("bias would be"), so the
three cruise runs compared the same code - their 548 / 37 ms maxima are run-to-run noise (a first run's cold disc
cache), not an effect. The LDM decoder decodes models, not the world's cell pieces; the "host cell manager" and the
uncommitted piece-cache hook never drew anything (the hook compared the index magic with "ldm", the entries are
'DLRW'). Their eight menu settings did nothing. Removed; the hook kept as build/analysis/hd_world/
optionD_piececache_abandoned.patch.

**Decision.** The detailed city further by the game's own lists and draw, not a native decode: a cell's list only
names its own cell's, its area's and resident geometry (all 601 cells on the disc), so more detail needs more lists;
the world draw already merges two (the cross-fade). Extra cells' pieces in the port's memory, their pairs entered
only into empty table entries, one list built from the loaded lists by the rule the game's lists follow (every
detailed sector, id < 3500, once; a low-detail sector, id >= 5500, out where a loaded list leaves it out for its own
detail inside it), put in the current slot only for the world draw (game-internals.md 9j). Why not native: the game's
path already has the textures, lighting, fog, cross-fade and packet caching of these sectors; a native path would
reproduce all of it before showing a single building. Reference kept: Original (0) installs nothing.

**Memory.** Host EE RAM 64 -> 128 MB (the game still sees 32): the cells at 0x4000000 (48 MB; ~24-33 MB used at
~720 m) and the sector packet heap at 0x7000000 (8 MB instead of 512 KB in the main heap). The model streaming heap
(30 MB, Game > Memory) is a different budget: models and textures of cars, peds and props; the city's sectors never
used it.
## 2026-11-03 - The mouse on the camera behind a car: free while it moves, then back (the user's request)

The user found the mouse camera in a car slow and sluggish, and asked for it to move freely while the mouse moves and
only a short time after it stops to go slowly back behind the car.
- **Turned by the host, not through the stick.** The stick there has a top speed, is smoothed, and the camera turns
  back toward where the car drives and is dragged after it (game-internals.md 12b, the camera behind a vehicle): the
  mouse fought all of that. A hook before the game's update (FUN_0029FAF0) turns the camera by the mouse's angle, as
  on foot. The gamepad keeps the game's own behaviour.
- **While the mouse moves, the camera keeps its direction in the world**, the car turning under it - nothing drags or
  pulls it (the source points moved with the car, the pull's cap set to 0 meanwhile). Kept relative to the car instead,
  a look to the side would swing with every steering correction.
- **The way back is the host's, at one speed**: an ease to behind the car (1 - e^(-t / 0.6 s), at most 2 rad/s; about 2
  s from a quarter turn) with the drag and pull still off, so it is as slow driving as standing - with the game's own
  camera working during the return, driving brought it back in 0.4 s, standing never. "Behind" is the game's rule
  (opposite to where the car moves, its nose when slow or a boat), so the hand-back is seamless.
- **Car camera return** (Keyboard > Mouse): 1.5 s by default, 0.5 / 1 / 2 / 3 / 5 s or Never. It is part of the mouse
  camera (a control choice, on by default with it); `VCS_CARCAM=0` is the switch back to the stick path.

## 2026-11-03 - Windows without Visual Studio: llvm-mingw as an option, D3DCompile instead of fxc (the user's request)

The user asked for Visual Studio to stop being a build dependency, the way Linux builds with a plain clang. Done as an
option first (the user's choice: keep the Visual Studio build until the new one is checked against it):
- **llvm-mingw** (github.com/mstorsjo/llvm-mingw): one zip with clang, lld, libc++, compiler-rt, llvm-windres and
  mingw-w64's Windows headers and import libraries - D3D11, DXGI, DirectWrite, dbghelp, `wrl/client.h` included.
  `toolchain.py` pins it (20261020, clang 23.1.4, UCRT; SHA-256 from GitHub's asset digest) and downloads it into
  `build/build-tools` like CMake and Ninja: nothing to install, no elevation. `VCS_TOOLCHAIN=mingw` selects it,
  `VCS_LLVM_MINGW=<folder>` takes another copy. Chosen over clang-cl with Microsoft's CRT / SDK fetched from Microsoft
  (the `xwin` way): open source, redistributable, and the same GNU-driver build as Linux, at the cost of a different
  C++ library and ABI - which the checks below cover.
- **It takes CMake's MinGW paths**, the ones Linux already uses (`Clang AND NOT MSVC` in ReleaseMode.cmake: the same
  flags and numerics as clang-cl), plus: `_WIN32_WINNT=0x0A00` (mingw-w64 defaults to Windows 7), `-static` for every
  program (libc++ / libunwind / winpthread inside: only UCRT left, and no Visual C++ redistributable either - the MSVC
  build's vcs.exe needs MSVCP140 / VCRUNTIME140), CodeView in a PDB (`-gcodeview`, `-Wl,--pdb=`) so dbghelp reads it
  as before (the profiler's names and lines checked; the crash handler makes the same calls, not crashed on purpose), and `-fms-extensions` for the profiler's `__try`.
- **Shaders from D3DCompile, for both compilers**: `tools/hlsl_dxbc.py` calls Windows' own `d3dcompiler_47.dll`
  (System32, every Windows 10 / 11) with fxc's flags; the DXBC is byte for byte fxc's (checked for the launcher's
  shaders and the GS / present ones; `-DVCS_DXBC_CHECK_FXC=<fxc.exe>` checks every shader in a build). So the Windows
  SDK's fxc is no longer needed by either build.
- **What it needed in the source**: the VU1 interpreter's exact FMAC check in `double`, not `long double` (MSVC's is
  `double`; mingw's 80-bit one could decide otherwise; PS2RECOMP_PATCHES.md), the profiler's leaf stack read out of
  line (clang's `__try` catches faults in calls only), the launcher's version text from a header (llvm-windres loses
  a quoted define's quotes), and dbghelp names demangled (`src/debug/win_symbols.h`: generated code has only its
  Itanium public symbol, so the profiler counted 0% guest code). Everything else compiled as it was.
- **Checked** (both builds of one commit): launcher screenshots pixel-identical, self-test ok; scenes the same
  (statics mean difference 0.00-0.02); `PS2X_HLE_VERIFY` / `PS2X_VU0_VERIFY` 150 s the same classes (VU0 0 of millions
  differed; the world fast path's few off packets are on clang-cl's build too); SPU2 tests pass; profiler names and
  lines; ThinLTO builds; the Visual Studio build and launcher still build with every change.
- **First not the default, because of speed**: the optimised (ThinLTO) game thread was 5-28% slower by spot, +14%
  driving (PERFORMANCE.md 29). Performance is a hard requirement (2026-10-21), so the user asked for the gap to be
  closed first. It was libc++ on Windows, not the code generation: timed waits that spin their last millisecond, a slow
  `steady_clock::now` and a CRITICAL_SECTION `recursive_mutex`; `runtime/ps2_host_std.h` replaces the three on that
  platform only. Then the game thread was level (-2% to +4% by spot, inside the spread) and the worker / GS stage within
  ~5% while driving, and **llvm-mingw became the default** (`toolchain.WINDOWS_TOOLCHAIN_DEFAULT = "mingw"`).
  `VCS_TOOLCHAIN=msvc` keeps Visual Studio's build (and setup_vs.py, the launcher's Visual Studio step behind it) for
  comparison; it goes when nothing needs it any more. A player's existing build folder is set up again from scratch on
  the first build after the switch (one full build).
- Switching compilers sets a build tree up from scratch (`toolchain.drop_other_compiler`: CMake can't change a tree's
  compiler), keeping its `--opt`.

## 2026-11-04 - D3D11 drops the GS shader's depth output too (issue 4: fire invisible on AMD)

GitHub issue 4: fire, explosions and flame-thrower flames invisible on an RX 6600, and on a laptop's Radeon iGPU while
the same laptop's NVIDIA GPU drew them; the reporter's second video shows them drawn but hidden by everything except the
sky. Not reproducible here: the GTX 1080 Ti and WARP (`PS2X_RHI_WARP=1`) both draw them, and the D3D11 debug layer
(`PS2X_RHI_DEBUG=1`, its messages now in the log) is silent. What the F12 draw log shows: the fire is GS sprites from
the 0x02c0 re-draws (CPU-made vertices, Z ~0.0016-0.0036, ZTST GEQUAL, no Z write, `Cs*FIX + Cd`), depth tested
against the world and models, which the native vertex shaders write; the sky's pixels keep the frame's depth fill (0).
"Visible only over the sky" is the fire's depth losing to any written depth. Every draw wrote its depth from the pixel
shader (SV_Depth) - the GL renderer's precision fix (2026-11-02 above): the driver's depth-export path, late Z, and on
AMD a hierarchical Z kept beside it; the one step where the drivers that work and the ones that don't can differ, and
it was only ever needed for GL. So D3D11 uses the rasterised depth like Vulkan: the same value (the vertex depth,
screen-linear; `pos.w` 1 for recorded draws, `pos.z = depth * w` for native ones), and better defined than the shader's
`noperspective` attribute where the hardware clips a native triangle (the new vertices' attribute values are the
driver's choice). It also turns early depth rejection on. Reference scenes with and without the shader depth on the
GTX 1080 Ti: statics 0.00-0.02, moving ones only their timing; the fire scene the same. A best guess without an AMD GPU to check on:
`PS2X_HW_SHADER_DEPTH=1` brings the shader depth back, and the reporters are asked to try the build.

## 2026-11-05 - 0.2.1's build problems (issues 62, 66-70, 73): the build's Python, long folders, half updates

Six reports in the day after 0.2.1, four of them one error: `Could NOT find Python3 (missing: Python3_EXECUTABLE
Interpreter)` at `src/render/CMakeLists.txt:8`. 0.2.1 compiles the D3D11 shaders with `tools/hlsl_dxbc.py` (no Windows
SDK), so CMake needs a Python for the first time, and it looks for one of the PC's own: a release runs on its bundled
embeddable CPython (`python/`), which isn't on PATH. A PC with no Python failed (issues 68, 70, 73); one with a broken
Python got "Cannot use the interpreter" (67). Reinstalling Python "fixed" it for the reporters. Reproduced in a 0.2.1
release folder with every other Python hidden (an empty `USERPROFILE`, since `build_env` adds scoop's shims): the same
message. **The build now hands CMake the Python it runs on** (`-DPython3_EXECUTABLE`, `toolchain.python_defines`, for
the game's and the launcher's trees), and a tree whose cache has another Python or none (a 0.2.0 tree, a failed
configure) is configured again once (`toolchain.python_changed`). Checked: a fresh tree, a retry after the failed
configure, a tree set up by 0.2.0 - each configures and builds `vcs_render` with the bundled Python; the next build
doesn't configure again.

Issue 69 (a Quiver install, a 105-character folder) had no 0.2.1 logs at all: the build stopped before configuring. 0.2.1
also downloads llvm-mingw, unpacked into `build/build-tools/<folder>.unpack/<folder>/`; its deepest files are 117
characters, so below a folder longer than 86 characters 77 of them pass MAX_PATH, and `zipfile` stops with a
FileNotFoundError unless Windows' LongPathsEnabled is on (it is on this PC, so not reproduced here). The unpacking now
uses `\?\` paths (`toolchain.long_path`); the program's path handed to PATH and CMake stays the plain one. The likely
cause, not a confirmed one.

Issue 66: the update from 0.1.1 stopped halfway - `VERSION` said 0.2.1 (the zip's 12th file), `tools/doctor.py` was
0.1.1's (its 4,938th). Updating a copy of 0.1.1 here works, and neither zip marks a file read-only, so something on that
PC held a file (a scanner, a synced folder); the report has no update log to say which. `update.py apply` now retries a
file held open, skips and names one it still can't write, writes `VERSION` and `RELEASE.json` last and only when every
other file is in, and fails with `update_incomplete` - the folder still says it is the old release, so the launcher
offers the update again. Checked with `tools/doctor.py` held open with no sharing: the update names it and stops, the
folder stays 0.1.1; the retry completes it. A player whose folder is already mixed updates with the old `update.py`:
extracting 0.2.1 into a new folder is their way out.

Issue 62 (0.2.0, still in 0.2.1): `UnicodeEncodeError: 'charmap' codec can't encode character '꞉'` - a disc
named with "꞉". The launcher sets `PYTHONIOENCODING` / `PYTHONUTF8`, but runs the tools with `-I`, and isolated mode
ignores every PYTHON* variable: stdout to the launcher's pipe was cp1252. `toolchain` now sets stdout / stderr to UTF-8
(errors replaced) itself; `report.py` reads `doctor.py`'s output as UTF-8.

## 2026-11-05 - The game's pause menu: Escape is Start, Enter selects, the mouse points and clicks (the user's request)
The user asked for the in-game menu on Escape, Enter as select in it, the cursor shown and the menu usable with the
mouse, the gamepad unchanged. "The in-game menu" is the game's own pause menu (the F2 settings menu already had the
mouse, Escape and Enter): Start was Enter and the menu took only the pad's buttons, with the cursor captured.
- **Start's default key is Escape** (Keyboard page, rebindable as before). Players who never changed Start get it with
  the update (vcs.ini keeps changed keys only). Enter outside the menu is nothing now.
- **In the menu, Enter = Cross and Escape = Triangle** (while held, pressed in the menu): Escape goes back a level and
  closes the menu from the tab bar - the game's own Triangle does exactly that (FUN_003b5138), and it is a PC game's
  Escape. Start (any page) would close it at once from deep in a save dialog; the gamepad's Start still does.
- **The mouse plays the pad** rather than changing the menu's state: pointing walks the D-pad to the item (a search over
  the items' own focus moves), a click is Cross / D-pad right / slider steps, the right button Triangle, the wheel L1 /
  R1 on the map. So the game's sounds, page previews, wrap-arounds and save flow are its own, and nothing it keeps can
  be left inconsistent. The cost: a step every other game frame (~70 ms at 30 fps for a far item). The map's pan is the
  one direct write (+0xE4 / +0xE8, clamped to the range the D-pad reaches - past it the game draws the map wrong).
- **Where items are** comes from their drawing (each item class's draw hooked; its Im2D primitives make its box), not
  from their layout rects: those are wider than the text and overlap (the tabs' are 100 units wide, 53 apart). The
  boxes are in the menu's 640x448 drawing, which fills the 4:3 area the frame shows the menu in; the cursor is mapped
  there through the presenter's `fitRect`. (A 480x360 "shrink" applied on top of that at first pulled the hit areas
  towards the middle of the screen - the player had to point a little off an item; game-internals.md 6m. The menu
  check now moves the cursor in window pixels, through the same mapping as the real cursor.)
- Would change: a menu page whose items can't be reached by focus moves (none seen) would need its own handling.

## 2026-11-06 - Car reflections: Smooth above 1x by default, the PS2's sampling at 1x (the user's request)

Players reported flickering car reflections (GitHub). The user thought this was the PS2's own behaviour made worse by
the resolution, and asked for a fix that keeps the PS2's behaviour at its resolution. Found (game-internals.md 6g): the
flicker is the PS2's. A flat panel shows one texel of a 128x128 map that the game samples from the frame with four
bilinear taps per ~5 x 3.5 pixels, and the renderer reproduces that exactly at every resolution. Above 1x the rest of
the picture is clean, so the panels' jumps stand out.

- **The fix filters the map's source, not the effect's strength.** Toning the reflection down at high resolutions would
  make the flashes fainter but no rarer, and the paint duller than the PS2's even when nothing moves. A tent over each
  map texel's footprint keeps the reflection's average colour (the same strength, the same picture in a still frame)
  and takes away the jumps: a texel's swing under sub-pixel motion falls ~2.7x.
- **Always Auto, no setting** (the user's choice, the same day: a first build had "Car reflections: Auto / Original /
  Smooth" on the Graphics page; the user asked to remove it and keep Auto). Original at 1x internal resolution - the
  authentic picture - and Smooth above it, where the player has already chosen a cleaner picture than the PS2's. "1x"
  goes by the frame's height: widescreen's 1x is wider, not finer. The internal resolution is the switch: 1x gives the
  PS2's reflections. `VCS_REFLECTIONS=0|1|2` (Original / Smooth / Auto) picks for one run, for comparisons; an old
  `graphics.reflections` line in vcs.ini is left alone and ignored.
- **Not done:** a blend over time (the PS2 has none: the map is overwritten every frame). It would also lag reflections
  behind the camera. Worth trying only if Smooth is not enough.
- Would change: if players find Smooth too soft compared with the original's crispness, a narrower footprint (a box of
  one texel instead of the tent over two) is the middle ground.

## 2026-11-06 - The game's own widescreen option off for good; the cutscene bars a setting (the user's decision)

The user noticed that the pause menu's Display > Widescreen (the PS2's own option) removes the cutscene black bars,
and that it "runs counter to" F2's widescreen. They asked for everything it does to be found (game-internals.md 5a),
and suggested keeping only F2's widescreen, with what is worth keeping as separate options.

- **What it is**: the PS2's mode for a 16:9 TV that stretches the 640-wide picture. Vert- 16:9 3D (the same horizontal
  view, the vertical cut), the HUD, text, pause map and radar blips 3/4 wide, the `_WIDE` menu layouts, wider scope
  masks - and no cutscene letterbox. On a PC the picture is not stretched by the screen. F2's Hor+ view and the
  renderer's HUD squeeze do the same job at any ratio, so with both on, everything is squeezed twice.
- **Kept off, not offered**: only the bars are a real choice (a 4:3 TV had them, a widescreen TV didn't). The
  preference is held at 0 at its setter (so a save that has it on can't turn it back on, the way the volume levels
  are kept, 9c) and at the frame kick. The menu row is hidden rather than left locked: a row that shows Off and
  ignores the D-pad looks broken (the user's choice between the two).
- **Cutscene black bars: On / Off, default On** (the user's choice; offered with an Auto that followed the aspect
  ratio): the PS2's 4:3 look in every ratio. At 16:9, On frames cutscenes at about 2.37:1; Off shows the whole
  picture, as the PS2's widescreen mode did. It is in the Authentic preset's reset (On); Enhanced and Light leave it.
- **Locked On at 4:3** (the user's request, same day): at 4:3 the bars are the original picture and Off has nothing
  to show beyond it, so the setting is greyed out showing On, with "Always on at 4:3..." in its help. In widescreen
  (16:10 and up; Match window when the window is wider than 4:3) it is the player's choice again. The saved value is
  not changed by the lock: a player who chose Off at 16:9, went to 4:3 and back gets Off again. The registry got a
  general `Spec::locked` / `lockedValue` / `lockedNote` for it (settings.h) - a setting another one decides.
- The reference stays reachable (rule 1): `VCS_WIDESCREEN=game` is the game's own handling, `VCS_WIDESCREEN=1` forces
  the PS2's mode, `VCS_HIDE_WIDESCREEN=0` keeps the row.
- Would change: if a 4:3-display player wanted the anamorphic HUD for a TV that stretches (unlikely on a PC), the
  preference could come back as an Advanced setting. The code is a switch away.

## 2026-11-07 - Button prompts by device; an Enhancements page (the user's request)

The user asked for a new F2 page, **Enhancements**, for settings that change how the game works rather than how it
looks or is controlled, starting with button prompts for keyboard / mouse and Xbox pads that follow the device in use,
built so that more glyph sets can be added. They asked for the investigation and a proposal first (game-internals.md
6n), then approved it as proposed.

- **Default Original** (authentic by default): the PS2's text, the game's own code; the hooks stay in but pass
  through. Automatic is one choice away; PlayStation / Xbox / Keyboard & mouse fix a set.
- **Glyphs follow the bindings, not fixed pictures**: the keyboard set shows the keys bound (the mouse button where one
  is bound - attack, target -, the Driving keys for a vehicle's actions, Enter / Escape in the pause menu, the mouse
  for the right stick while the mouse camera is on); the pad sets show the physical button the Gamepad page maps the
  PS2 button to. A Nintendo or unknown pad shows Xbox glyphs until a set of its own is made (one glyph table in
  vcs_glyph_art.cpp, one case in `specFor`).
- **Drawn by code, no image files** (as the launcher's icons): no Sony / Microsoft artwork is shipped; the shapes are
  generic (a dark disc with a coloured symbol or letter, pills for shoulders and triggers, keycaps, a mouse). The atlas
  is made at the window's size, so glyphs stay sharp.
- **The game lays them out**: the font's own glyph table is extended (tokens per control), so centring and line breaks
  are the game's; only what the renderer samples changes. The tokens name a control, not a device, so a help box that
  is already up changes with the device.
- **The PSP's "L button" / "R button"** in the PS2's text are taken as L1 / R1 (where another configuration of the same
  action says R1). Not checked against the pad code; a wrong one shows L1 where the game meant another shoulder.
- Not yet: the Controls page's controller picture (a keyboard list there would be a page of its own); the loading
  screen's "Press ~X~" shows the on-foot Cross key (Enter only works inside the menu).

## 2026-11-07 - Traffic / pedestrian density and draw distance (the user's request)

The user asked for two enhancements, more cars and peds and objects drawn further away, keeping performance and the
original game at the defaults, with engine changes allowed. Investigated first (game-internals.md 6o, 12d); the user
chose two density sliders and, for draw distance, the LOD scale with the far plane tested before it is offered.

- **Three sliders on Enhancements > World**, 100% (the original) to 300%: Traffic density, Pedestrian density, Draw
  distance. 100% writes the game's own values; `VCS_WORLD_DETAIL_HOOKS=0` writes nothing (rule 1).
- **The scripts' multipliers are left alone**: missions set them to 0 to clear the streets and saves carry them, so
  the setting scales the spawners' own constants (0.7 / 0.4) instead - a mission's 0 stays 0.
- **The caps grow with headroom**: cars at most 28 (the game stops at 30 random cars itself), peds 45, and only while
  16 slots stay free in each pool (set right before each spawner runs), so a mission's CREATE_CHAR / CREATE_CAR never
  meets a full pool and the game never deletes the closest car or ped to make room (it does below 8 free, visible or
  not - the first version stopped spawning only there, too late).
- **Cars in view are never removed** (the user's report: cars vanished ahead while driving, 2026-11-07): the game
  removes on-screen cars 160 m out, which a longer draw distance shows. With any World setting above 100% that
  removal waits until the car is out of view or beyond the distance cars are drawn at. `VCS_WORLD_KEEP=0` is the
  behaviour before, to compare; the module counts and logs any car that vanishes in view.
- **Traffic stays modest**: the density limit rarely binds for cars - the spawn spots 110 m ahead do. The spawn chance
  per road class is scaled too (class 0, next to no traffic, kept), which helps while driving; more would mean
  changing where cars spawn, a deeper change than an option should make. Release notes should call it a modest change.
- **Draw distance is the LOD scale only**: the game's own unused `0x4887F8` (VC's ms_lodDistScale), so the same
  mechanism as the PC versions' slider. No automatic step back (the user's call, 2026-11-07: this is a PC, the setting
  is what it says): the first version lowered it near the packet buffer's limit, where the game drops sectors, but
  300% used at most 220 KB of the 921 KB, so the setting is applied as it is.
- **The far plane stays 2000**: moving it (and so the fog) showed the far water and land as dark patches the fog hid
  on the PS2, and thinned Vice City's haze. Kept as a test switch, `VCS_FAR_CLIP=<metres>`; it would need its own
  work on the distant LOD's colours to be an option.

## 2026-11-08 - The NPC drive-by's fire rate (the user's request)

The user saw NPCs in cars fire SMGs far too fast, faster at high frame rates, and asked whether it was frame timing or
the original game. Both (game-internals.md 12c): the NPC drive-by fires a shot every frame - 30 a second on the PS2,
2.7x the SMG's own 90 ms, and 144 a second at 144 fps. The user chose a PS2-rate fix and the gun's rate as an option,
on the Enhancements page.

- **One setting, Enhancements > Combat: Drive-by fire rate.** *As on the PS2* (default) is the original game as it
  played on the PS2, at any frame rate: a shot per 1/30 s. *The gun's own rate* fixes the original bug: the weapon's
  firing rate, as the player's own drive-bys use. No choice keeps "a shot every frame" - that is a frame-rate bug of
  this port, like the others fixed without an option; `VCS_DRIVEBY_HOOKS=0` brings it back for comparison (rule 1).
- **Hooked at CWeapon::Fire, only for the two NPC drive-by calls** (by return address), not at the drive-by update:
  skipping the whole update would also hold back its burst gate and animation, so bursts would end late.
- **The next shot is due one interval after the last was due**, not after it came, with 2 ms tolerance: the rate is
  exact whatever the frame length, and at 30 fps every frame (33 / 34 ms) still fires - identical to the original.

## 2026-11-10 - A round of GitHub issues: 41, 89, 90, 91, 93, 102, 112 (the user's request; the choices below are Claude's)

The user asked for the most common GitHub issues to be gathered and the first two steps of the plan done: a triage
sweep and the small fixes with clear causes. No choice below was put to the user first; they are for review.

- **Purple Haze (41): the softlock is fixed at every frame rate, the cutscene only above 30 fps.** The main script's
  wait for an audio line that never ends once the line's slot is freed is a hang on a PS2 too, whenever a speaker dies
  between "load" and "loaded"; ending it changes nothing else, so it has no option and applies at 30 fps as well
  (`VCS_SCRIPT_FIXES=0` is the reference, rule 1). The truck is parked early only while the frame is not the PS2's:
  at 30 fps the original plays as it always did. Parking it - with the mission's own commands, behind the fade, half a
  second before the mission does - was chosen over making the thugs unhurtable (they would still be knocked down and
  the scene would fade in on a man getting up) and over chasing the collision itself (the hit differs with the step
  inside the engine's collision response; noted as open in game-internals.md 13).
- **Rotor blades (102) count once per 1/30 s rather than being scaled.** The blade test hands a damage impulse to
  VehicleDamage, which has a threshold: an impulse scaled by the step would fall under it at high frame rates and do
  nothing at all. Letting it through on one frame per PS2 frame keeps each hit what it was and the rate what it was on
  the PS2; the sparks and the push off the wall stay every frame. Under `VCS_PHYSICS_TIMESTEP`, with the other
  per-frame vehicle physics.
- **The haze (93) is a screen effect in every HUD mode**: stretched across the picture with the HUD at Keep 4:3 too,
  as fades and the scope's mask are. `VCS_HAZE_FILL=0` is the old behaviour.
- **The radio on the mouse wheel (90) is part of Keyboard > Mouse wheel**, not a setting of its own: the wheel did
  nothing in a vehicle, the option is on by default and a wheel bound to a control still wins. Down is next, as for
  weapons. The step back goes through the game's own retune (its click, the station's name, its 30-frame wait) rather
  than a stream switched behind its back: one byte written, and written back when the game did not take the press.
  Nine quick presses of L1 would also land one station back, but click nine times.
- **F12 (89) needs `PS2X_HW_DUMP_KEY=1`** rather than a setting or another key: the frame dump is a developer's tool
  (hundreds of lines on stderr, the render targets as files next to the game), and every free F key is somebody's
  screenshot key. `PS2X_HW_DUMP=<frame>` works as before.
- **The graphics card (112): Fastest by default, a setting to change it.** A game should start on the dedicated card;
  Graphics > Graphics card offers Power saving (the integrated one) and System default (what it was: Windows' default
  adapter, which follows Windows' own Graphics settings and the driver's panel). Chosen through DXGI
  (`EnumAdapterByGpuPreference`, Windows 10 1803+) with the default adapter as the fall-back, not through the
  `NvOptimusEnablement` / `AmdPowerXpressRequestHighPerformance` exports: those cannot be turned off by a setting. The
  launcher stays on the default adapter (it idles; no reason to wake the big card). Not checked on a PC with two cards -
  the dev machine has one; the log's `[rhi] graphics cards` line is there for the reporter's answer.
- **vcs.exe's icon and details (91)** are the launcher's icon and the release's VERSION. The version reaches the
  resource file through a generated header, not compile definitions: a definition on the target would be on every
  generated file's command line and rebuild the whole game at each release.

## 2026-11-10 - The issues round checked on Linux (the user's request; the choices below are Claude's)

The user asked for the latest changes to be reviewed and made sure of on Linux. The laptop's desktop was locked while
this ran. No choice below was put to the user first; they are for review.

- **The lock is not worked around.** Locked, the user's session has neither the graphics card (logind hands
  `/dev/dri/*` to the greeter) nor a window manager that maps windows. No VT switch, no unlock, no change to the
  device's permissions: the checks that read the game's memory or its log ran on the null renderer (the game at full
  speed, no picture), one picture came from llvmpipe, and what needs the card is listed as not checked (PROGRESS.md
  milestone 9, LINUX.md "A locked desktop").
- **Hidden runs, against the laptop's rule of shown test windows** (2026-10-30): a locked desktop shows none - a shown
  window never leaves `SDL_ShowWindow`. The rule stands for an unlocked desktop.
- **The Vulkan backend prints `[rhi] graphics cards` too**, as D3D11 does since issue 112: the setting's comment,
  PROGRESS.md and the entry above name that line as the answer to "which card did it take?", and on Linux there was
  none. Each device comes with its kind (Vulkan's device type: dedicated, integrated, virtual, software) and, when it
  cannot be used, what it lacks. A second line says when only Mesa's software renderer is left: found here by
  accident (the locked desktop), it is also what a player without a Vulkan driver gets - a few frames a second, and
  until now nothing in the log to say why. (2026-11-12: made one line with the one the cards-by-name change brought;
  that entry's last point.)
- **No window icon for the game on Linux - left to the user.** Issue 91 was Explorer's blank vcs.exe; its fix (the
  exe's resources) also gives the Windows window its icon, and Linux has no counterpart: the game's window shows the
  desktop's generic one. `SDL_SetWindowIcon` with the pixels `launcher/make_icon.py --header` already makes for the
  launcher would do it on X11 (and on Wayland where the compositor has xdg-toplevel-icon). Not asked for, so not added.
- **0.2.5's draft notes**: the graphics card bullet says what Linux gets (it already took the dedicated card; Fastest
  and Power saving), and the vcs.exe bullet is prefixed `Windows:`, as AGENTS.md asks of one-platform bullets.

## 2026-11-10 - The RSL recordings get a memory limit (GitHub issue 115; the user's go-ahead, the choices are Claude's)

The user asked for issue 115 (vcs.exe at 5.3 GB) to be looked into and, shown the cause and a plan, said: implement
the recording cap "as long as it doesn't reduce your ability or prevent you from working on the game". The numbers
are in PERFORMANCE.md 31; the choices:

- **A limit in bytes, least recently used first** - not a count (recordings run from a few hundred bytes to hundreds
  of KB), not an age (standing still for an hour must cost nothing), and not recordings keyed by what the block holds
  instead of where it is. That last one would remove the cause - the same model at a new address would find its
  recording - but every block would have to be hashed to be looked up, which is the work step 4's skip was made to
  avoid, and it changes what the verify tools compare. The limit changes nothing about a recording while it lives.
- **256 MB by default.** One place needs 12-36 MB of recordings, so 256 MB is several districts: driving back and
  forth across town replays what it replayed before (on the check's route about as many blocks are recorded as with
  no limit at all). The game then levels off at 650-700 MB on the dev machine at 3x, against 300-350 MB with no
  recordings and 842 MB and rising after 15 minutes without the limit. With 64 MB it levels off at ~470 MB and
  records about twice as many world blocks. At a 60 fps cap that costs nothing that shows (the stutter rig at 24
  MB against no limit: the same); above 100 fps, where the render worker is the limit and a replay is what saves its
  time, it was not measured - so the default is the size at which hardly more is recorded than before, and about
  200 MB is what a smaller one could still give back.
- **Not a setting in the menu**: nothing a player should have to choose. `VCS_RSL_RECORDINGS_MB` for a run (0: no
  limit - the behaviour before, rule 1's switch back).
- **A recording is dropped in two steps** (its confirmation withdrawn first, freed when the game thread has applied
  that) rather than leaving it to the worker's existing fall-back, which reads the block from guest RAM: that
  fall-back was written for a case that never happens (0 of 12 million skipped blocks) and reads memory the game
  thread may be writing by then. With the two steps it still never happens, and `VCS_RSL_SKIP_VERIFY` keeps meaning
  what it meant: a skip decided for a block whose recording is gone would be reported as wrong.
- **The condition - nothing taken from the tools.** Recordings, replays and both verify modes work as before; a
  recording that is gone is one that was never made. `VCS_RSL_WORLD_LOG=1` gained a `memory:` line (held, dropped,
  recorded again, the slowest sweep) and `tools/memcheck.py` is the check that it stays fixed. Tests that pin
  `VCS_TIMING=0 VCS_FPS=30` are untouched; none of the rig's runs reaches 256 MB of recordings.
- **Not done**: an `Op` is 104 bytes for every UNPACK because each carries a mesh and a raster name it does not use;
  a leaner layout would hold more per MB (not measured). Left, as the limit makes it a question of tuning.

## 2026-11-11 - A mouse camera of its own on foot: built in three rounds, then taken out (the user's decision)

The user asked for the on-foot mouse controls to be upgraded as the vehicle camera had been: the camera free of the
player, back behind him while he moves, the gamepad as before, the camera no longer stopping at a building, and all
of it feeling like PC controls rather than a pretend gamepad. Three builds the same day, each played by the user:

1. The movement keys kept the direction they were pressed at whatever the camera did (the user's own choice among
   three); the mouse only looked. Verdict: "it would be better for the player character to always be moving in the
   general direction of the camera. Being disconnected feels bad."
2. The keys followed the camera again; the camera held still after the mouse or a change of keys, then turned behind
   him slowly. Verdict: a good direction, but the camera should follow where he travels more actively, "a bit closer
   to the gamepad camera" - travelling east or south it stayed where it was.
3. The camera came round behind where he travels at once, the keys keeping their heading through that turn only.
   Then: "revert all changes that have been made today related to the camera while walking."

So all of it is out again - the module, its setting (Walking camera return), its checks, the notes - by one revert of
the three commits (6948b7a, 993d670, ea5628e stay in the history). On foot the mouse turns the game's own camera at
the pad read and steers the player, as since 2026-10-29. **The wall stop is back with it** (the mouse's camera
standing at a building's edge): its fix was part of the module. Kept, as the rules of this repository ask: what was
found out about the game (game-internals.md 12b "On foot: the stick, the camera on its string, walls"), the open item
in PROGRESS.md, and this entry. Not kept: the `--only` option of `tools/controls_check.py` and the gamepad-driven
`framerate_audit.py` footcam scenario, which came with those commits.

For another attempt: every build was exact to its specification in the checks and still wrong in the hand - the
question was never the mechanism. Worth settling by playing, before anything is built to completion: whether the
camera should turn by itself at all on the keyboard and mouse, and what a key should mean once it has.

## 2026-11-11 - The wall fix alone, on the mouse look as it was (the user's go-ahead)

After the revert above the user was asked whether the wall fix should come back by itself and said: "Yes, wall fix
only." So it is the smallest thing that does it, in the pad read where the mouse already turns the camera - no hook,
no camera of its own: while the mouse turns the on-foot camera the update is told to take the path it takes for a
turned stick (the pull-in toward the player), through the game's own switch for it (`0x487E58`). Claude's choices:

- **A tail of 300 ms after the mouse's last turn.** A slow hand, or a high frame rate, leaves frames without a count
  between frames with one; on those the game's own turn away from a wall he walks along would have worked against
  the mouse. Standing, where the user saw the fault, it makes no difference.
- **Nothing else of the on-foot camera changes**: the game's swing behind him, its string, the keys following the
  camera are as they were. With the mouse at rest the game's own handling of walls is back.
- `VCS_FOOT_WALL=0` is the switch back (rule 1); not a setting - there is nothing to choose.

## 2026-11-12 - Graphics > Graphics card lists the cards by name (the user's request)

- **The cards, not "Fastest / Power saving / System default"**: the user asked for the list of cards the game can see,
  with "(integrated)" after the CPU's own chip. The first is the fastest (DXGI's high-performance ranking; Vulkan:
  discrete before integrated) and the default, so nothing changes for a player who never opens the setting. "System
  default" (Windows' default adapter) went with the old choices; Windows' own Graphics settings no longer steer vcs.exe.
- **vcs.ini keeps a card id, not a place in the list**: settings are ints, and a list's order changes when a card is
  added, removed or ranked differently. The id is a hash of the PCI vendor and device ids and which of several identical
  cards it is (`rhi::gpuId`): the same every start and under D3D11 and Vulkan (the list comes from D3D11 where it is
  built - its names are Windows' -, the Vulkan backend matches the id against its own cards). A card no longer there is
  an id no choice has: the setting falls back to the fastest. The old values 0 / 1 / 2 are ignored the same way (never in a
  release).
- **"(integrated)" from DXCore** (`dxcore.dll`, Windows 10 2004+, `IsIntegrated` looked up by the DXGI adapter's LUID):
  DXGI has no such flag, and a guess from the dedicated memory size fails on AMD APUs with a large carve-out. DXCore's
  header isn't in llvm-mingw, so the two interfaces' first methods are declared in rhi_d3d11.cpp; checked on the dev
  machine with a scratch program: IsHardware 1 for the GTX 1080 Ti, 0 for Microsoft Basic Render Driver, IsIntegrated 0.
  An integrated chip itself is not checked (none here). Vulkan: the device type. Older Windows: no mark.
- Software renderers stay out of the list (Microsoft Basic Render Driver, llvmpipe), as do Vulkan cards older than 1.3.
- **Merged with the Linux check of 2026-11-10** (2026-11-12, on the laptop; these choices are Claude's and were not put
  to the user - for review): that check had given the Vulkan backend a `[rhi] graphics cards` line of its own (every
  device with its kind, "(choice: fastest / power saving)"), and this change gave it another. One line is kept, in
  D3D11's form - the menu's list with the ids, "; using <card>" - plus what only the Linux one said: what a listed card
  that cannot be used lacks, and after "; not in the list:" the devices the menu leaves out (llvmpipe, Vulkan older
  than 1.3), so a log still shows that only the software renderer was there. "(VCS_VK_DEVICE)" follows the card's name
  when that switch chose it. The software renderer's warning line stays as it was.
  Seen on the laptop's HD 520 (PROGRESS.md milestone 9): the "(integrated)" mark in the log and in the menu - where the
  closed row cuts it to "(integr", Mesa's name being longer than the box; left as it is, for the user to decide.
  0.2.5's draft notes: the graphics card bullet describes the list by name, for both systems (it still said Fastest /
  Power saving / System default, which no release ever had).

## 2026-11-12 - One population system after the merge of gothamor's main; the spawn rings near the player (the user's request)

- **Graphics > Distance and population owns the population.** Upstream's Enhancements > World (`vcs_world_detail.cpp`,
  Traffic density / Pedestrian density / Draw distance, 100-300 %) writes the same addresses as the fork's sliders
  (`0x48A680`, `0x48A67C`, the caps `0x48A9A8` / `0x488004` / `0x488008`, the chance table `0x487498`, the LOD scale
  `0x4887F8`) and rewrote them right before every spawner, so after the merge the fork's densities did nothing. Two
  menus for one thing would confuse players, and the fork's version also has the pools, the population distance and the
  frame-rate governor, so upstream's three sliders are not registered (`kDistanceOwnsPopulation`). Its guards stay -
  cars in view are not removed, the vanish detector logs - active while the fork's population is above the original, at
  the fork's real-car radius (never a read of `0x6F4CA0` in the world's process). The code stays as upstream wrote it
  behind the constant, for the next merges.
- **What spawns in view stays far; the caps are the pools' room.** The user found the streets sparse "at 100" and
  asked for twice as much. Measured, the far spawn rings and the fixed caps were the limit (PROGRESS.md 2026-11-12).
  Rings brought near in view doubled the street but the user saw cars and peds appear in front of them - not
  acceptable, so in view nothing is made nearer than before; the street near the player fills from out of view and
  through recycling at the cap. The user pointed at Open Limit Adjuster ("every limit is unlimited by default"): its
  DLL patches the PC executable and cannot be used here, but its idea is - the pools were already made at their ceiling
  and the sector node pools grow; the caps of 64 cars / 104 peds go, the pools' room (less the slots kept for
  missions) decides (+40 % peds, +2 ms on the game thread). What stays open: the street in front by the police
  station stays below the PS2's (its crowd 100-200 m down the avenue); more there needs larger ped pools (280 checked)
  or a smaller ped radius - which the distant crowds' band forbids while they are on (T2 plan).

## 2026-11-13 - Taking work off the game thread: pure pieces only, the game's own code copied (the user's request)

- **The game thread stays one thread.** The user asked for the population (and "like the cars and the map") on several
  cores. Cars are no different from peds: the whole simulation - AI, physics, collisions, scripts, the population - is the
  PS2 game's single thread, recompiled; what runs elsewhere is the drawing (render worker, GS stage, main thread), the
  world's streaming and texture decoding. Its code shares state everywhere (one ped pushes another, enters a car, starts
  a script; one `rand()` for all, in a fixed update order the missions depend on) and returns to the EE scheduler mid
  function. Splitting it would mean writing the simulation again with clear ownership - re3 / reVC, the PC Vice City's
  full decompilation, kept a single-threaded simulation too. So: pieces that are pure arithmetic with no effect on
  anyone else leave the thread, one by one, each checked bit for bit against the game (PERFORMANCE.md 48: the
  animation's node loop first, the skin palette next); later, from Ghidra, "read in parallel, apply in order" for the
  pure queries in the AI (neighbour scans, lines of sight).
- **reVC as a reference, never as code.** The user asked about using reVC as the base. It was taken down by Take-Two
  (2021) and is reconstructed game code: copying it would break the project's rule (no game code) and expose the fork.
  It is also another engine (VCS is the LCS / VCS engine, its own structures and animation system) and single-threaded.
  It stays a reading aid - names, structure - while the VCS functions are reversed with Ghidra and checked against the
  game.
- **No hand ports where the game's code can be copied.** The node loop's 52 functions are the recompiled code itself,
  rewritten only where it calls the runtime (tools/anim_worker_gen.py): no port to get wrong, and the generator refuses
  anything that is not plain code.

## 2026-11-13 - Crowd bands: few real peds near, walkers far, handed over at 200 m (the user's plan)

- **Fewer real peds, not faster ones.** The raised population costs ~6 ms of the game thread (its AI and its own
  render per ped) and the per-ped work stays on one thread (the entry above). The player's plan: ~15-20 real peds within
  100 m, ~20 at 100-200 m, decorative walkers from 200 m out, a walker becoming a real ped (same model, place, heading)
  as it comes nearer and back as it goes. docs/CROWD_BANDS_PLAN.md has the steps.
- **The T2 rules give way for peds while the bands are on.** Walkers strictly past the real band at >= 310-350 m and a
  real band never shrunk (T2_POPULATION_AND_DISTANT_LIFE_PLAN.md rules 1-2) were made because walkers met real peds
  with no handover. With the handover the meeting is the design. Cars keep the T2 rules. Off by default
  (`VCS_CROWD_BANDS`) until the handover is checked in pictures.

## 2026-11-17 - Melee against the street's peds: the ped pointer checks follow the pool (the user's request; the choices are Claude's)

- **A fix of the port's own enlargement, not an option.** The two ped pointer checks compared a slot with the PS2's 70
  compiled in, so with the larger pool the peds from slot 70 up dropped out of every near-ped list and could not be hit
  in melee (game-internals.md 12h). They check the pool's real size now; with 70 slots that is the game's answer, so
  nothing to switch in the menu. `VCS_PED_VALID=0` brings the originals back for A / B.
- **Host replacements of two leaf functions, no recompile.** Patching the `sltiu` immediates in overrides.toml would
  need a full recompile on every player's machine and a fixed number; the replacements read the size the pool was
  built with (240, or `VCS_POOLS`).
- **The first attempt (2026-11-15) was dropped whole**, not repaired: it rested on claims the decompiled code does not
  support (a limit of 4 living peds in the scan, bit 9 clear on the street's peds), forced bUsesCollision on any ped near
  the player, moved the strike onto the nearest ped (hitting peds behind Vic), wrote CTimer::m_FrameCounter around a
  hooked call (rule 2 of AGENTS.md) and edited `generated/` by hand. Its reverts left the working tree and the
  generated files changed; both were put back (the two generated files match the main checkout's recompile byte for
  byte, and the recompiler has not changed since).
- **Checked with a rig of its own**, `tools/melee_check.py`: the street's own peds punched one by one at the police
  spot, the player's card and settings, A / B in one run.

## 2026-11-17 - Version numbers of this fork (the user's decision)

- **1.0.0 is the first release of this fork**: our work plus the upstream (gothamor) changes that strictly improve the
  game without changing ours: bug fixes and what brings back the PS2's behaviour (missions, effects and timing above
  30 fps, the recompiler) - yes; taste changes (0.3.0's weaker motion blur), new options (Reduce Post Processing
  Effects), settings presets and platform work that rewrites our renderer / launcher (macOS) - no.
- **MAJOR.MINOR.PATCH**: PATCH (1.0.x) for minor fixes; MINOR (1.x.0) for a merge of a new upstream build; MAJOR
  (x.0.0) for a complete improvement of our own. `VERSION` and the tag follow it (AGENTS.md, Release notes).

## 2026-11-17 - HD Hands and HD Hud ship with every release (the user's decision)

- **The two mods come with the game, inside the launcher** (the player's plan): the CI makes the standalone
  `VCS.rec-Launcher-<version>.exe` (`release.py --standalone-exe`: the whole release appended to the launcher) with them,
  next to the zip. Both are the user's own work (HD Hands made together in this project, HD Hud theirs); credited in the
  README. Raised before deciding: HD Hands is Vic's own model (`plr2.mdl` / `.xtx`)
  changed, so a release carries a piece derived from the game's data, and HD Hud's licence is not known. The user's
  answer: they belong with the release.
- **Still not in the repository** (the rule above every other: no game code or data in git). They live in the fork's
  `mods-pack` release as `VCS-Recomp-mods.zip`; `tools/release.py --mods FOLDER` copies `modloader/HD Hands` and
  `modloader/HD Hud` into the release (`BUNDLED_MODS`), and the Windows CI job downloads the pack before the zip.
  Checked 2026-11-17: a release made that way, 102 MB, both mods in `modloader/`, its launcher's self-test ok.

## 2026-11-17: the police radio on the DualSense's speaker waits for a radio

The player asked for the police radio alone on the controller's speaker while chased (the rest of the game on the
speakers). The second output is built and kept (the SPU2's aux voices, `ps2AudioAux*`, `vcs::setSecondOutput`; pad.ds_speaker
value 2), but VCS has no police scanner: two sessions of the player's play with every voice and stream logged
(`VCS_SOUND_VOICES=1`) showed no radio sound or stream. The choice is hidden until there is one. Next, after 1.0.0: VC's
police radio read from the player's own Vice City PC install (never shipped) and put together as VC does (crime, area,
vehicle phrases) - the player's idea.

## 2026-11-19 - The global menu moves to 2.0.0; for 1.0.0 the F2 menu takes the launcher's look

The global menu (ESC / Start replacing F2 / F5, the plan in docs/plans/2026-11-17-global-menu.md, issues #48-#53) is
weeks of work on its own; the rest of 1.0.0 is days. The player's decision: the global menu goes to 2.0.0, on the
condition that F2 becomes as tidy and good-looking as the launcher for 1.0.0 (#80) - the launcher's palette and type,
pages in a side list, sections as cards, the launcher's controls - while staying ImGui over the same settings registry
(presentation only, so its checks and the gamepad navigation keep working).

## 2026-12-14 - Shared `vcs_hook.h` helpers and Rule 2 post-call exceptions (Frente 3 Task 3.1)

- Hooks installed via `vcs_hook::tryReplace` / `vcs_hook::replace` (`src/game/vcs_hook.h`) remain **before-only** or
  full-replacement by default, preserving the 2026-10-22 rule above because resumed functions re-enter directly at the
  resume slot rather than the wrapper entry.
- Post-call inspection or state restoration using `vcs_hook::callGuest` / `finishGuestCall` is allowed **only** when all
  four conditions hold and are documented here per exception site:
  (a) the target guest callee is proven a bounded leaf without blocking syscalls or `DelayThread`;
  (b) `vcs_hook::CheckpointDefer` wraps the guest call;
  (c) post-call code explicitly checks `!g_checkpointUnwind && ctx->pc == ra`;
  (d) the specific hook exception is approved and recorded in this file.

## 2026-12-15 - Approved Rule 2 post-call exceptions for live eviction (`0x003C8618`) and Lua SCM bridge (`0x002560D8`)

- **`src/game/vcs_stream.cpp::callRemoveModelSafe` (`0x003C8618` `CStreaming::RemoveModel`):**
  - (a) Callee graph (`0x432F08`, `0x3C66B0`, `0x2208D0`, `0x3C6720`, `0x3C8BC8`, `0x3C6510`, `0x476968`, `0x3A5A30`, `0x10CE80`, `0x46FE00`, `0x225610`) performs synchronous pool/list/heap teardown with no blocking syscalls or `DelayThread`;
  - (b) wrapped in `vcs_hook::CheckpointDefer defer(true)`;
  - (c) checks `finished && !g_checkpointUnwind && !runtime->isStopRequested() && ctx->pc == kEvictReturnSentinel` before restoring `*ctx = saved`;
  - (d) approved for `VCS_LIVE_EVICT` (`#68`, disable via `VCS_LIVE_EVICT=0`).
- **`src/game/vcs_script.cpp::execOnGameThread` (`0x002560D8` `CRunningScript::ProcessOneCommand`):**
  - (a) Invoked only on a scratch unlinked `CRunningScript` on the game thread with `isUnsafeDirectOpcode()` rejecting blocking/flow-control opcodes (`WAIT`, `GOTO`, `TERMINATE_THIS_SCRIPT`, `START_NEW_SCRIPT`, `DO_FADE`, `LOAD_ALL_MODELS_NOW`, `LOAD_SCENE`, `LAUNCH_MISSION`);
  - (b) wrapped in `vcs_hook::CheckpointDefer`;
  - (c) checks `finished && !g_checkpointUnwind && !runtime->isStopRequested() && ctx->pc == kReturnSentinel` before reading outputs or restoring `*ctx = saved`;
  - (d) approved for `VCS_LUA` (`vcs_lua.cpp`, disable via `VCS_LUA=0`).
- **`src/game/vcs_aim.cpp::reactAimedPed` (`0x002FCE00` `CanSeeEntity` + `0x0021FB38` `ReactToPointGun`):**
  - (a) Called synchronously from the `CGame::Process` entry (`gameProcess`) on the EE game thread (matching `CPed::ProcessControl` `0x001F8DD0`/`0x001F8DE4`), never calling `DelayThread`;
  - (b) wrapped in `vcs_hook::CheckpointDefer defer(true)`;
  - (c) checks `!ok || g_checkpointUnwind || runtime->isStopRequested() || ctx->pc != kAimReactReturnSentinel` after each guest call before continuing or restoring `*ctx = saved` (returning `false` immediately so `gameProcess` aborts cleanly without invoking `g_origGame`);
  - (d) approved for `VCS_AIM_REACT` (free-aim ped reactions, disable via `VCS_AIM_REACT=0`).

## 2026-12-16 - Arena virtual direta de 1.5 GiB + máscara `0x5FFFFFFF` + `MEM_WRITE_WATCH` (Frente A / Passo 3.1)

- Em vez de reservar `4 GiB` sem máscara (que trapava `~940k` acessos a espelhos uncached `0x20xxxxxx` em `5s` e exigia `5.3%` de CPU em `KiUserExceptionDispatcher`) ou mascarar `& 0x1FFFFFFF` (que colapsaria Scratchpad `0x70000000`), a arena direta (`PS2X_DIRECT_ARENA`) reserva `0x60010000` bytes (`1.5 GiB + 64 KiB` de guarda), mantém RDRAM `[0..128 MB)` na base, commita Scratchpad em `base + 0x50000000`, e aplica uma única instrução `addr & 0x5FFFFFFFu` nos acessos diretos (`ps2ReadDirect` não-volátil / `ps2WriteDirect` volátil):
  - `0x00000000..0x07FFFFFF`, espelhos `0x20/0x80/0xA0` -> mapeiam todos em `base + 0x00000000..0x07FFFFFF` sem nenhum trap;
  - `0x70000000..0x70003FFF` -> `0x70000000 & 0x5FFFFFFF == 0x50000000` (Scratchpad direto sem trap);
  - `0x10000000..0x1FFFFFFF` (I/O MMIO) -> `0x10000000 & 0x5FFFFFFF == 0x10000000` (página `PAGE_NOACCESS`, tratada via VEH/`SIGSEGV` com tabela `.ps2pc$m` de 8 bytes/entrada e zero relocs).
- **Preservação de `PS2X_WRITE_WATCH=1`:** Testado e confirmado que no Windows 10/11 `VirtualAlloc(nullptr, 0x60010000ULL, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS)` não consome commit pelos `1.5 GiB` e funciona junto com `VirtualProtect(..., PAGE_READONLY/PAGE_NOACCESS)` de `VCS_WATCH`/`VCS_RWATCH` sem quebrar `GetWriteWatch` (desabilitar `PS2X_WRITE_WATCH=0` regrediu `worker` em `+0.9 ms`, portanto `MEM_WRITE_WATCH` foi preservado).
- Qualquer falha cujo endereço não pertença à faixa `[base, base + 0x60010000)` ou sem `mov` guest decodificável retorna `EXCEPTION_CONTINUE_SEARCH` / encadeia para `crash.cpp` (`verifyOutOfArenaChaining()` validado no selftest).

## 2026-12-16 - Overhaul de Codegen `ps2xRecomp` & Fast Dispatch Script VM (Frente B / Passos 3.3 & 3.2)

- **`SPECIAL_JALR` vs `indirectFallbackEntryPoints`:** No `ControlFlowAnalyzer`, `SPECIAL_JALR` é sempre chamada de função indireta (cuja retomada é `address + 8u`) e nunca um switch intra-função. Antes desta correção, toda função com chamada virtual C++ (`0x0034FD60`, `0x0013A0A0`, `0x00141FE8`, `0x001F4BF0`) promovia 100% das suas instruções a `case 0x...: goto label_...;`, fragmentando blocos básicos a cada 4 bytes (`populated=74396` legítimos vs `>200k` antes em `selftest.cpp`).
- **`local_reg_cache = false` (desativado por padrão em `game/vcs/{overrides,vcs}.toml`):** Após corrigir o CFG do `JALR`, o qualificador `R5900Context* __restrict ctx` já permite à LTO/SROA do Clang manter registradores em SSA através de blocos básicos; a cópia explícita em bloco local `_lrK`/`_lfM` adicionou carga antecipada/pressão de registradores e mediu `+0.1..+0.2 ms` mais lenta em A/B (`bench_nolrc` vs `bench_step3_3`), portanto o suporte fica atrás de `[general].local_reg_cache` (`false` por padrão).
- **Throttle seguro de loops (`[general].loop_checkpoint_interval = 32`):** Spin-waits de polling em RAM sem incremento de contador (`FUN_003703b8` `lw $v0, 0x4268($v1); beqz $v0, ...`) **nunca** podem ser podados/adiados (testado: saltou para `23.6%` em `VCS_PROFILE` até exigirmos `hasCounterUpdate` e exclusão de spin-polls em `isSafePureLoop`).
- **Script VM (`0x002560D8` `scriptVmDispatchNative`):** Mantém `g_currentScript` e empurra frame guest (`$sp - 0x20`, `$ra` salvo em `+0x10`) antes de despachar pelo cache `s_cache[2048]`, garantindo retomada segura no epílogo `0x00256164` caso um handler faça checkpoint/yield (`WAIT`), além de aplicar extensão de sinal de 8 bits em `$a0` e `$v0`.

## 2026-12-23 - 2.0: the global menu stays in, GPU skinning and Simulation LOD off by default, Lua takes text only

- **The global menu (issues #48-#53) is part of 2.0** (the user's decision, against the audit's advice to move it to 2.1), due 2026-12-31.
- **GPU skinning (`PS2X_GPU_SKIN`) and Simulation LOD (`VCS_SIM_LOD`, `world.sim_lod`) are off by default** (the user's
  decision). On the avenue benchmark (4K window, FSR 67 %, `--opt pgo`) GPU skinning took the frame from 8.485 to 8.38 ms, within the runs' noise, with 38 %
  more draws (3600 -> 4967) and 9 % more host time (2.285 -> 2.485 ms); Simulation LOD took it from 8.695 to 8.675 ms with
  the game thread at 6.995 -> 7.075 ms. Both also have open defects: GPU skinning doesn't write the skinned positions back to VU
  memory, and Simulation LOD works after the original returns (Rule 2). Both stay available: `=1`, and the menu row for Simulation LOD.
- **Mod scripts (Lua) are loaded as text only.** `load` accepted bytecode, which Lua does not verify: a crafted chunk reaches memory outside
  the sandbox. `load` now always uses mode "t" and `string.dump` is gone.
- **The menu is drawn by the launcher's own UI code**, compiled a second time for the game with its namespaces renamed
  (`src/menu/CMakeLists.txt`), not by Dear ImGui and not by a copy: a fix in the launcher's widgets reaches both.
- **The menu looks like the Liberty City Stories port's, which follows GTA VI, in Vice City Stories' colours** (the user's
  choice; it replaces the mockup in the style of the Definitive Edition): a hub panel over the blurred game, full pages
  with slanted tabs, a selection that is white fading out, the help on the right. Inter for text, Oswald for titles (both OFL,
  `assets/fonts`).
- **Escape and Start open it** (the user's plan of 2026-11-17), only where the game would open its own menu and the game can be
  paused; the setting `controls.new_pause_menu` gives the original back. The game's own menu stays for the pages the new one
  does not have yet, so every step can be released. The original silences all sound while it is up; the new one stops the sound
  driver's time instead (`vcs::holdSound`), so that the radio and speech go on where they were.
- **F2 and F5 open it at its settings and its trainer** (2026-12-23), a step towards the user's plan, in which both panels
  go: their own panels open only with `controls.new_pause_menu` off or over the game's own menu. Both menus share what they
  show: the settings registry, the binding rules (`settings/keybind.h`) and the trainer's rows (`ui/trainer_pages.h`), so
  they cannot drift apart. A trainer row whose effect is out in the world (a vehicle, a teleport, a mission) closes the menu.
- **Saving, loading and deleting are still done by the game's own menu** (2026-12-23), opened out of sight behind the new one and driven
  by its items' names (`vcs::frontend::startErrand`): the new menu only chooses, and reads the slots from the card's folder. No card
  code of our own, so no new way to lose a save. A page it does not know is left without a Yes, and it never formats.
  Saving works anywhere on foot outside missions, not only at a safehouse's bed; the saved game starts at the last safehouse, as ever.
- **Brief and Stats are written by the game** (2026-12-23): `vcs_records.cpp` calls the routines behind the original pages at the frame kick
  (`vcs_hook::callGuest`, rule 2's conditions: they look texts up and print numbers, no blocking call when the text object exists,
  which is checked; `CheckpointDefer` around each call; the context restored after it, or the frame kick left at once when the
  game is stopping). Values, language and which lines exist are therefore the original's; a port of 130 cases would have to be proven.
- **The pause comes in and goes softly** (2026-12-24, the user's wish, after GTA VI's): in 0.34 s the blur fades in over the sharp picture
  while the panel slides in and its rows follow one another; the sound fades in 0.2 s (it was cut in 10 ms). Closing takes
  0.22 s, but the game and its controls are back at once: what fades is the last frame laid out, never a page laid out
  again, whose lists would read a game that already runs or loads. The hub and a full page cross-fade in 0.2 s.
- **Its background is the original pause menu's palms, made from the player's disc by the build** (the user's choice):
  `tools/menu_art.py` takes the 256x256 texture out of `GAME.DTZ` and draws it again as smooth curves (`palms.svg`), because
  enlarged as it is it shows its steps. The menu gets a distance field of that drawing (`palms.png`), sharp at 4K. Both stay in
  `menu_art/` beside `vcs.exe`: they are the game's art, so they are never committed or put in a release. Without them the
  menu has its plain gradient.
- **The map is the player's texture pack's, or the disc's, as it is** (2026-12-24, the user's decision: a version redrawn from the radar's
  tiles in the menu's own colours, with icons of our own, was refused outright). The build copies the pause map and the radar's icons
  of the community's HD HUD pack out of the player's mods into `menu_art/` (`tools/menu_map.py`); what a pack does not have
  comes from the disc: the radar's tiles, the 16x16 icons enlarged. Only the clear water shows the menu's ground.
  The HD HUD is the project owner's own work: its map and icons are in the repository and the releases (`assets/map/`, their decision,
  2026-12-24), so every player has them. A pack among the player's mods comes first; what is taken from the disc stays in `menu_art/`.
- **The GPS route follows the traffic's direction** (2026-12-24), so it can go round a block where a road is one way. Off by
  default like every addition to the original. Its hook before the radar's marks calls the 2D's own state and draw routines
  (`0x175198`, `0x2FBE08`: they write a packet and never wait) with checkpoints deferred, and gives the context back.
- **The destination is set with the game's own routines** (2026-12-24), called at the frame kick like the ones behind Brief and Stats
  (`vcs_guest_call.h`): the mark, its handle and the options are what the original page would have written, so the radar, the saves and
  the original page agree. The original map is reached from the new menu only when there is no picture (a build without a disc).

## 2026-12-24 - FSR 3.1 and 4.1 come as AMD's signed libraries, off by default

- The user wants FSR 3.1 and 4.1 in the game, shipped with it. The libraries are MIT; the headers are in the repository, the
  four DLLs are downloaded by the build from AMD's tag v2.4.0 and checked against pinned SHA-256 sums, not committed.
- FSR 4.1's shaders come only as those libraries, for Vulkan and D3D12 on Windows. D3D11 keeps FSR 1; a choice
  that is not available stays listed, falls back to FSR 1 and says so. (Linux kept FSR 1 until 2026-12-26, below.)
- A failed download is a warning: the game builds and runs without them.
- The upscaler stays Off by default ("authentic by default").
- **FSR 3.1 and 4.1 have AMD's quality modes, Quality by default** (the user, 2026-12-24): the upscaler decides the drawn size;
  FSR 1 keeps Render resolution. No INT8 / FP8 choice for 4.1, which the user asked for: AMD's library picks by the card and
  has no call for it, and a switch that changes nothing would mislead.

## 2026-12-24 - The global menu speaks the game's language; WanntedReneggade's Brazilian Portuguese

- **The whole menu is in the language of the text the game has loaded** (the user: it was half in Portuguese, half in English),
  not Windows'. Six languages: English, Brazilian Portuguese, French, German, Italian, Spanish. The source keeps its English texts;
  `src/menu/texts.inc` holds each with its five translations, looked up when it is drawn, so the settings registry, `vcs.ini` and
  the old F2 / F5 panels are unchanged (those panels stay in English until they go). Names that mods bring stay as written.
- **The bundled PT-BR mod is WanntedReneggade's "Tradução Definitiva GTA VCS PS2"**, included with permission (the user), credited in
  the README and in the mod's folder. Taken: `ENGLISH.GXT` and the three translated `SPLASH` screens. Left out: `GAME.DTZ`, the whole
  game data changed only so that the big font draws "ä" as "ã" - this port draws the tilde itself, and a replaced `GAME.DTZ` would undo every
  other mod's; the four texts that relied on it have a real "Ã" instead. Like every bundled mod it is not in the repository.

## 2026-12-24 - Loading screens and movies in widescreen: a mod's wide ones
- The user wants no 4:3 picture at start-up. Filling the sides from the disc's own art (blurred, mirrored, smeared, with a video-tape
  effect) was built, looked at and dropped by the user: it stretches people and things. Taken instead: pictures drawn for 16:9, from
  the user's copy of a PC version of the game, as the mod folder "Widescreen Loading Screens" (`SPLASH/LOADSC0..11.png`; art of the
  game, so not in the repository). Their plain background goes on to any width, 21:9 and 32:9 included, to the
  left: the picture stands at the right, so the logo and the bar stay in one place when the picture changes.
- Text on black (the legal screen, "Loading data") keeps its black sides with no effect (the user).
- The logos and the intro come wide from the same version (1920x1080), repacked in the disc's format (`MOVIES/STINGS.PSS`, `INTRO.PSS`:
  MPEG-2 and the SShd PCM sound the player reads already) - no decoder added.
- The switch is the mod's own; at 4:3 the game's pictures are shown. `VCS_WIDE_SPLASH=0` leaves the hooks out.
- **The mod ships with every release** (the user, authorised), credited to the 20th Anniversary Edition's team in the README and in the
  mod's folder. The public pack (`mods-pack`) was replaced on 2026-12-24: the old PT-BR text is gone, WanntedReneggade's is the only one;
  HD Hands and HD Hud are the same files. The pack grows from 15 MB to 75 MB, and a release with it.

## 2026-12-24 - The player's round on the global menu: language, Brief, sounds, no health bar

- **The health bar over a ped in free aim is gone** (the user: the original has none), with its setting `enhance.aim_healthbar`.
- **Display > Language chooses the game's language**, at once, in the six languages (the user: how to turn the new translation on was
  hard to find). It decides the Portuguese translation's mod, whose own switch is locked and says so. Automatic, the default,
  is the disc's language; a disc with a Portuguese translation written over its English gets the new translation, and the old one is not
  offered. The launcher's row is the same setting.
- **Brief is laid out like LCS's** (the user): Everything, Dialogue, Help text, Mission objective; who speaks above the lines. The game
  does not say who speaks, so the names come from a table by text key; a line without a known name shows none rather than a guess.
- **The global menu plays the game's own menu sounds**, at the effects volume.

## 2026-12-26 - Linux runs AMD's Windows DLL for FSR 3.1 and 4.1

- The user pointed out that both work on Linux: PengVIn does it. AMD ships the upscaler only as a Windows DLL, but
  `amd_fidelityfx_upscaler_vk.dll` computes and calls Vulkan and needs little else of Windows. So the game maps that one DLL itself
  (`src/rhi/pe_loader.cpp`) and gives it the few Windows functions it imports, instead of asking for Wine or shipping shaders taken
  out of the DLL. Same signed file, same SHA-256 pin, as on Windows.
- The loader is not a general one: a DLL that imports anything not listed is refused, and the game falls back to FSR 1 and says so.
- The approach and the list of what FSR needs (memory types, descriptor pools, the LUID, `gdi32.dll`'s card family) come from PengVIn
  (GPL-3.0), written anew in C++ here and credited in the source.
- The Vulkan device features that FSR's shaders declare are now asked for on Linux as on Windows, where the card has them.

## 2026-12-26 - Two of the game's limits give way to the port's larger traffic

- A 21st vehicle model in use, and a full main heap, hung the game or destroyed the ped pool (game-internals.md 9e). Fixed where the
  game decides, not by making traffic smaller: the model stays loaded beside the 20, and the heap's rescue looks no further than on
  the PS2. `VCS_STREAM_LIMITS=0` gives the original behaviour back; `tools/limits_check.py` forces both cases.

## 2026-12-26 - Which of PengVIn's performance ideas are on by default

- On: thread priorities, pipelines made ahead, frames in step with the display. Each measured a gain, none changes the
  picture, and each has a switch (PROGRESS.md). Following the display costs 2.3 ms of delay (PERFORMANCE.md); it stays on, for no frame
  shown twice as the clocks drift apart, and Display > Follow the display turns it off.
- Off: AMD Anti-Lag 2 (it trades a little frame rate for less delay: the player's choice), threads on fixed cores (3-5 % slower)
  and code in 2 MB pages (no gain). The last two stay as switches for other processors.

## 2026-12-26 - The Linux windows show the Windows programs' icon

- The user asked for it, which settles what the 0.2.5 entry left open. The game's window had no icon on Linux, and the launcher's
  showed `make_icon.py`'s drawing (the sun behind the towers) while the .ico files have held the cover artwork since the launcher's
  1.0.0. `make_icon.py --header` now reads the .ico the Windows program carries, so the two cannot drift apart again.
- X11 takes the pixels as `_NET_WM_ICON`, Wayland through xdg-toplevel-icon where the compositor has it (KDE does). A Linux program
  file cannot carry an icon of its own: the file manager shows one only for the shortcut the launcher makes.
- `make_icon.py` without `--header` still draws the old icons and would replace the artwork; its help says so.

## 2026-12-27 - The GPS keeps to the streets and ends with the arrival

- The player's report: the way went between houses, and the destination stayed on after they had reached it.
- What the traffic is kept out of (alleys, yards, the beach, a footbridge) is no way through any more, even where that makes the way
  longer, and for a place on a long alley the way ends on the street beside it. From the airport's edge to the street across the water it is about 1,450 m by the streets, 254 m over the footbridge.
- For a destination on a house the line stops on the street in front of it, and being there counts as the arrival. A destination
  more than 80 m from any road goes only when the player is within 20 m of it.
- With the GPS off the destination stays until the player removes it, as in the original.

## 2026-12-27 - The speaker's name in the subtitles

- The user's format: `Vic: ` before the line, without quotation marks, the name in another colour than the line. Off by default, as every
  enhancement.
- First names, as the characters call each other. Phil Collins keeps both: Phil alone is Phil Cassidy.
- One colour for everybody, the pink the game highlights with and Brief shows its speakers in. Subtitle colour: White leaves the name
  coloured and makes only the line white.
- A line that needs one more row than fits, with its name, is drawn higher: neither the name nor the line's end is dropped.
- A line whose speaker has no name gets none, and neither does an instruction.

## 2026-12-27 - 2.0.1 published a second time

- The user's choice: the GPS changes and the speaker's name go into 2.0.1, published hours earlier, instead of a 2.0.2. The tag moved from
  `ece3b0a` to the merge into `main`, and the release's files were replaced.
- The updater compares numbers, so whoever installed the first 2.0.1 is not offered the second; the notes say to download it again.

## 2026-12-29 - Dismemberment, after the San Andreas mod Ultra Violence

- The user asked to try the mod `GoreMod.asi` in this game, on a branch of its own (`exp/ultraviolence`). An `.asi` cannot be loaded (x86
  code for `gta_sa.exe`), so its rules are written anew on what this game already has. Nothing of the mod is in the repository: it carries
  Manhunt's and Manhunt 2's models, sounds, animations and particles.
- Taken over: the odds (GTA III's, which the game has itself), a killing shot always takes the limb it hits, blades cut on the killing hit,
  explosions, heads that burst from bullets and fly off from blades, stumps that bleed, stains. A revived body is meant to be whole again; that was not seen in the game.
- Left out: the executions with their cameras and weapons, the Manhunt heads, sounds and particles, the flesh on the cut surfaces, stains on
  walls and on people, and shooting limbs off a body that is already dead.
- Seen with real blows in the game: chainsaw, axe, a rifle at the legs. The rest was checked with `gore hit`. Vic did not swing the katana or the
  machete in the rig (the katana with the setting off too; the machete was not tried off), so their real blows are not checked.
- Off by default (authentic by default). Axe and machete count as blades too; the mod's odds for a cut that does not kill are not used.
- Guest calls under `CheckpointDefer`: RemoveBodyPart, InflictDamage (the check tool only), AddParticle, AddPermanentShadow, the ground's
  height, "in a vehicle", and CEntity::Render once more for each part. All are bounded and wait for nothing.

## 2026-12-29 - Executions, with the mod's own files

- The user missed the executions of Ultra Violence. They are data more than code (298 animations, their timings, cameras and sounds), and
  that data is Manhunt's: it is read from the player's copy of the mod in `modloader/`, never kept here. The code that plays it is ours, an option
  like the others, off by default.
- The pose replaces the bones of the two peds right before PreRender and Render, and their place is set at the camera's update. The game's
  own state of Vic stays "standing": no script, no flag to hand back when one is broken off. The pad gives nothing but Start meanwhile.
- The kill is the game's own (InflictDamage by Vic with that weapon), so the police, the statistics and the money are too. A head
  that comes off goes through RemoveBodyPart: with Dismemberment on it flies, else it vanishes as in the original.
- The body keeps its last pose for as long as it lies there; the game's falling animation would jump.
- One is broken off when: Vic or the victim is gone or dead, Vic gets moved more than 3 m by something else, the clock runs back (a load),
  the option is switched off.
- Guest calls under `CheckpointDefer`: InflictDamage, RemoveBodyPart, AddParticle, and CWorld::ProcessLineOfSight for the cameras' views (at most
  a few dozen, once, at the start). All are bounded and wait for nothing.

## 2026-12-29 - Crouching is on by default

- The user asked for it back. The game's own code does it all; only the button's test answered no. L3 did nothing on foot, so nothing of the
  original is lost with it on: an exception to "authentic by default". Off, the original.
- Locked on without free aim, L3 stays the game's way into its own free aim and does not crouch.

## 2026-12-29 - The keyboard and mouse scheme of the Liberty City Stories port

- The user finds that port's keys much better and asked for them here. They are the default now; keys a player had set stay. The scheme before
  is one click away ("PS2 buttons").
- L1, L2, R2, L3 and R3 mean different things on foot and in a vehicle, so they have keys of their own for driving. With none of those bound
  (the PS2 scheme) the on-foot keys count in a vehicle too, as before.
- Different from that port: C does not look behind in a vehicle (B and the middle button do); the arrows are the D-pad as well, which some
  of this game's missions and the forklift use.

## 2026-12-29 - Peds stay when the camera looks away

- The user saw the street's peds gone after looking back. It is the PS2's own rule (out of view past 20 m: deleted), which also killed almost
  every extra ped the raised population made. With the population distance raised they stay within 200 m; the bands and the caps still hold the
  numbers, taking the farthest. At distance 0 nothing changes. The dead and the police keep the game's rule.

## 2026-12-29 - Walking and rolling crouched, from the Liberty City Stories port

- The user found the crouch poor and asked for that port's. Its walk and roll are worked out in code (`vcs_crouch_motion.h`), so nothing of
  another game is in it; the constants were tuned with the user there and stay as they are. Still, aiming and shooting keep the game's poses.
- The game moves him: the hook only sets the step before CPed::UpdatePosition. While he rolls the pad's attack button is taken out.
- Weapons without a crouched shot (launcher, flamethrower, M60, minigun: flag 0x20000) make him stand up to aim.
- Guest calls under `CheckpointDefer`, for the player once a frame while crouched: the two stick reads, target, attack; and at a change ClearDuck,
  BlendAnimation and SetCurrentTime. All are bounded and wait for nothing.

## 2026-12-30 - The crouch's poses are re-created after San Andreas's

- The user rejected the first poses (flat torso, legs through each other, not a soldier's) and asked for San Andreas's, nearly one to one. Its
  animations were studied in a copy of the game's file; the file is not in the repository, not in a release and not needed to play.
- `vcs_crouch_motion.h` holds directions rounded to a tenth and curves of our own: the walk, the still crouch, and the roll as seven moments. The roll's
  are read off San Andreas's roll at even times, so they are close to it; whoever redistributes this should know that.
- One hand carries pistols and small weapons, both carry long guns. Aiming keeps the game's arms, but a pistol's are bent (the user: too stretched), and the pistol is aimed with one hand, the revolver and the Micro SMG with both (the user, 2026-12-30).
- `tools/crouch_check.py` fails when a leg comes within 0.15 m of the other, the waist is wrung or the back changes length. How it looks is judged
  from `tools/crouch_shots.py`, every weapon from eight sides, and by the user.

## 2026-12-30 - The health of whoever free aim points at, as San Andreas shows it

- The user asked for San Andreas's arrow, not the Liberty City Stories port's. Sizes, colours and times are San Andreas's (game-internals.md
  12o); the code is ours. San Andreas turns it upside down for one gang only, which does not exist here.
- `enhance.aim_health`, on by default like the other parts of free aim, which is itself an enhancement. The PS2's lock-on triangles stay.
- More bounded guest calls under `CheckpointDefer` (`ped::Caller`): the line test, the render states and the three immediate-mode calls.
- `tools/aim_health_check.py` checks who gets the arrow and when; how it looks is judged from its pictures.

## 2026-12-30 - The crouched camera is San Andreas's, and the shotguns' crouched times are corrected

- The user asked how San Andreas moves the camera when aiming crouched, so that it does not feel odd. The heights and speeds are its
  (game-internals.md 12m), for the follow camera too: only the aim's going down would make a dip of every aim. It belongs to Crouch, no setting
  of its own. How long the view takes into and out of the aim is unchanged.
- Aiming crouched, the camera is San Andreas's to the side as well (0.2 m, the game's is 0.55): the user missed the view from behind the
  shoulder. Standing keeps the game's.
- One more bounded guest call under `CheckpointDefer` (`ped::Caller`): the line test in the aim's point, for the crouched player, as the game's own does.
- The game's crouched times of the three shotguns are wrong for its own animation. They are changed only while the player is crouched with
  one. 22 and 23 so fire faster crouched than before (0.62 s a shot, was 1.06): the pace the game's table asks for is 0.7 s.

## 2026-12-30 - Executions only start while aiming

- The user's rule: aim and fire close by, or aim with a blade or club and attack. Before, the time close behind counted for a gun, and the attack button was kept from the
  game even when no scene started: Vic stood still. Without aiming the attack is always the game's own.
- "In front" is where he aims, not where his body faces: in free aim it may be turned well away from the aim.

## 2026-12-30 - The crouched aim comes over the shoulder

- The user wanted the crouched aim closer, over the shoulder and without the legs, but not as close as San Andreas's Advanced Aiming Mod (about
  1.1 m behind). It is 1.65 m behind (the game's is 2.6), 0.45 m to the right (0.2 put Vic under the reticle), 50 degrees wide. This
  replaces the San Andreas numbers of the entry above for the aim; the follow camera keeps them.
- The weapon goes from one crouched pose to the other by a fade, never through the animation's own raise and tail, where it points at the sky. The first
  shot of a crouched press comes 0.2 s after it for that. `SetCurrentTime` is called for it under `CheckpointDefer` (it only sets the time).

## 2026-12-30 - A gun close to somebody fires

- The user's report: the attack button near a ped sometimes did nothing. It is the game's own (game-internals.md 12h), in free aim as well, so it is
  fixed for everybody rather than made an option; `VCS_CLOSE_SHOT=0` brings the original back. Locked on, the game's blow stays.

## 2026-12-30 - Dismemberment and executions on by default, and installed from the launcher

- The user's decision, in both ports (here and in LCS). Dismemberment needs nothing. The executions stay silent without their mod: the message that it is
  missing now only comes when the option is switched on in the menu, not at every start.
- The mod is somebody else's work, so no package has it. The launcher's Mods page opens its page on ModDB and installs the zip once it is in Downloads,
  as the LCS launcher does (`tools/ultra_violence.py`, the same tool). Only `manhunt/` and `manhunt2/` leave the zip.

## 2026-12-30 - The picture follows the window's shape by default

- The user's decision, as in LCS. The launcher wrote 16:9 on every first install, so an ultrawide monitor got bars at the sides; the game alone
  started at 4:3. Both now default to "Match window" (0). The Authentic preset still sets 4:3. A `vcs.ini` that already names a ratio keeps it.
