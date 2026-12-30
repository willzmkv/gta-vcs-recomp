# Game internals - GTA: Vice City Stories (PS2, SLUS-21590)

Everything known about how the game works inside, gathered while recompiling it. Addresses are EE
RAM addresses in SLUS_215.90 (identical to ELF virtual addresses; see [DISC.md](DISC.md)). Names in
`CamelCase::Like()` are our labels, modelled on the GTA III-era naming (re3 / reVC) where the code is
clearly the same lineage; they are guesses until marked **confirmed**.

Each fact says how it was established, so it can be re-checked. Tools: `tools/eedis.py` (EE
disassembly with names from `game/vcs/functions.csv`), `tools/vudis.py` (VU microcode), Ghidra
(`ghidra/`), the runtime's traces (`PS2X_*`, `VCS_*` switches in PROGRESS.md), the control channel
(`tools/gamectl.py`) and frame dumps (`PS2X_HW_DUMP`). Listings derived from game code go to
`build/analysis/` and are never committed.

**When you learn something about the game, add it here in the same change.**

---

## 1. Background (outside sources)

- Rockstar Leeds engine, shared with the PSP original (2006). The PS2 port (2007) reuses PSP-side
  data formats (`.PSP` frontend files).
- Descends from the GTA III / VC codebase but renders through Leeds' own "RenderWare Stories"-style
  layer (RSL), not stock RenderWare.
- Runs at 30 fps with a frame limiter. GTA III-era code scales movement by `CTimer::ms_fTimeStep`
  (1.0 = 1/50 s), so 60 fps mostly works, but earlier games had known 60 fps bugs (physics, some
  animations, script timers, water cannon). The PSP recomp (OverkillLabs3) and ThirteenAG's PPSSPP
  fix both patch these for 60 fps - references for milestone 4 of NATIVE_PORT_ROADMAP.md.

## 2. Code map

- 9,550 functions (Ghidra 12.1.4 + EE extension) plus 833 indirectly referenced ones Ghidra missed
  (`tools/find_missing_functions.py`). 8,521 below `0x443000` are game code; 1,029 from `0x443000`
  up are Sony SDK / libc / libgcc.
- SDK libraries, identified by ps2_analyzer's SCE symbol DB (`game/vcs/vcs.toml`):
  - `0x4431F8..` libgcc (`__divdi3`, `__muldi3`, soft-double `dpadd`...)
  - `0x447670..` libgraph (`sceGsResetGraph`, `sceGsSwapDBuff`, `sceGsSyncV`)
  - `0x448688..` libdma (`sceDmaSend`...)
  - `0x448D98..` libpad (`scePadRead`... - libpad, not libpad2)
  - `0x44E5F8..` libcdvd incl. **streaming** `sceCdStInit/StStart/StRead/StStop`
  - `0x44F668..` libmc (`sceMcOpen/Read/Write/GetDir`...; stubs: `0x450120` = `sceMcGetDir`,
    `0x44fe80` = `sceMcSync`)
  - `0x452320..` libmpeg (`sceMpegCreate`, `sceMpegDemuxPssRing`) + libipu
  - `0x45C1D8..` libsdr (`sceSdRemoteInit`, `sceSdRemote`) - audio goes over SIF RPC to SDRDRV.IRX
  - `0x467xxx` kernel syscall wrappers, `0x469E00..` libsif / RPC, `0x46B980..` libfileio
  - `0x46EA98..` Deci2 (dev-kit debug channel; dead on retail)
- `fiprintf` at `0x1A9EF0` lives inside game code (newlib linked early). `FUN_0045f378` = `sprintf`
  (seen building memory card paths).
- Largest game functions (state machines / script interpreter candidates): `0x141FE8` (41.7 KB),
  `0x13A0A0` (25 KB), `0x337208` (25 KB), `0x33F010` (20 KB).
- The analyzer found only 2 jump tables; the recompiler reports ~1,150 unresolved `jr` sites (switch
  tables) and falls back to dispatch through the function table. The memory card state machine
  `FUN_002788e0` is one (`jr` through the table at `0x4B0400`, indexed by the state at `0x487730`).

- Small hot leaf functions seen in game-thread profiles (2026-10-25): **FUN_003F9E50** = 4x4 identity matrix at $a0
  (zeroes 16 words in a loop, then 1.0 at +0, +0x14, +0x28, +0x3C; native since 2026-10-25); **FUN_00408058** = rand()
  (Park-Miller: seed at 0x48A5B8, q 127773, a 16807, r 2836; `div` then two `mult`, + 0x7FFFFFFF when <= 0);
  **FUN_002560D8** = the script VM's command dispatch (reads the 16-bit opcode at the script's ip, bit 15 = negate the
  result, handler table at 0x4BEAF0, 8 bytes per entry).

## 3. Boot

- Entry `0x001DD6A0` is standard crt0: zero GPRs / FPRs, clear .bss (`0x4CD100..0x74DF54`), set
  gp / sp, SDK init, `main`.
- `sceSifInitRpc`, then IOP modules from the disc in this order: `SIO2MAN, LIBSD, SDRDRV, CDVDSTM,
  CDSTREAM, PADMAN, SIO2MAN (again), MCMAN, MCSERV`. All nine run as real IRX code on the emulated IOP
  (SDRDRV prints "SDR driver version 4.0.1"); `SDRDRV`, `CDVDSTM`, `MCMAN`, `MCSERV` stay resident.
- `_lf_bind` (`0x46CD10`) polls for the ROM LOADFILE server - absent in the recomp, stubbed.
- **Disc indexing**: `FUN_002209F0(path)` walks `cdrom0:` recursively with
  `sceDopen/sceDread/sceDclose`, and for each file (`st_mode & 0xF000 == 0x2000`) calls the
  `sceCdSearchFile`-like `0x44E480` and appends (name ptr, lsn, size) to a table at `0x5038A8`
  (count at `0x486E8C`, string pool cursor at `0x486E88`). Every file is resolved to an LSN up
  front; reads are by sector afterwards.
- **Movies** (milestone 5, 2026-10-24): `FUN_0021CA70` (from `main`) initialises the player (FUN_0040D7D8), calls
  **CMoviePlayer::Play(path, 0, n) at 0x40D8B8** for `cdrom0:\MOVIES\STINGS.PSS;1` (0x4AC5F8, the Rockstar logos,
  n = 1,000,000) and `cdrom0:\MOVIES\INTRO.PSS;1` (0x4AC618, n = 10), shuts it down (FUN_0040D898) and clears
  the scratchpad. Play -> FUN_0040D930 (libmpeg + IPU, sound through the IOP) compares a frame count with n before
  it reads the pad: the logos can't be skipped, the intro can after 10 frames. `INTROP` / `STINGSP` are the PAL
  versions (unused by the USA game).
- **PSS layout** (read from the files): an MPEG-2 program stream; video in stream 0xE0 (MPEG-2, 512x448, 29.97 fps,
  shown across a 4:3 TV; STINGS 10.6 s, INTRO 84 s); sound in private stream 1 (0xBD), sub-stream 0xFF, each
  packet's payload behind a 4-byte header (`ff a0 00 00`) and split at odd byte counts. The joined bytes are a Sony
  "SShd" header (u32 size 0x18, type 1 = **16-bit little-endian PCM**, 48000 Hz, 2 channels, interleave 512 bytes),
  "SSbd" + u32 data size, then blocks of 256 left samples, then 256 right (byte order and interleave told apart by
  how smooth the samples are). First PTS: sound 0.043 s, video 0.110 s. FFmpeg's demuxer finds the video only.
- **Played natively** (`src/game/vcs_movie.cpp`): Play is replaced; the file read from the disc, demuxed, the video
  decoded with FFmpeg and shown by the presenter at 4:3 (`ps2ShowMovieFrame`), the sound mixed into the audio
  output (`ps2AudioMoviePush`), whose played-sample count is the clock (the host clock without audio output, and
  after the sound ends - the last pictures are due 30 ms after it). Start / Cross skip once the game's count
  allows. Display > Skip intro movies skips both. The game thread waits in Play, as in the game's player.

## 4. Frame and timing

- The game updates and draws at 30 fps on the 60 Hz VBlank: in a frame dump the 3D is in every
  other VBlank's GS frame; the in-between VBlanks carry no draws (found when `PS2X_HW_DUMP` kept
  landing on empty frames, 2026-10-22; the dump now waits for a frame with draws).
- **Main loop** (2026-10-23, from the guest-stack return addresses of the 2D work and the callers in the generated
  code): `entry` (0x1dd6a0) -> FUN_0021c928 -> FUN_0021c5e8 (start-up: init calls, then the loop) -> per frame
  FUN_0021ed88: CTimer / game updates (FUN_002f4858 / FUN_002f4960 / FUN_0021e720 ...), FUN_0021e950 (render: 3D,
  then the 2D pass FUN_0021f348, the frontend FUN_0021f7d8), then the frame's end.
- **VBlank**: FUN_00370480 creates a semaphore (id at 0x488E9C) and installs **FUN_00370300** as the INTC handler for
  VBlank start (cause 2) and end (3), through FUN_002f46f8 (AddIntcHandler + EnableIntc with a use count). On
  VBlank start it sets a flag (0x6F4268 = 1), counts VBlanks (0x488EA0) and calls up to 8 callbacks registered with
  FUN_003703f0(fn, arg) (table 0x6F4248, args 0x7490B0); on VBlank end it clears the flag. FUN_003703a8 returns the
  count, **FUN_003703b8 = WaitVBlank** (spins on the flag, clears it).
- **Frame limiter**: the graphics object at 0x520F90 counts VBlanks at +0x4 (callback FUN_00317aa8 ->
  FUN_00317ac8: +1, registered by FUN_00317788). At the frame's end **FUN_003179a0** (from FUN_0018f450) waits for
  the previous frame's work, kicks the next display list (FUN_00272268), then `do { WaitVBlank(); } while (vblanks
  < 2);` (0x317a48..0x317a58) and resets the count: **30 fps**, two VBlanks a frame.
- **CTimer** (read from the generated code of Update and Initialise, 2026-10-23; names as in reVC, whose
  CTimer::Update has the same shape): FUN_002f4858 = Initialise (registers VBlank callback 0x2f4840, which only
  counts VBlanks at 0x488290; step = 1.0, time scale 0x4CD168 = 1.0, pauses / times / frame counter = 0).
  **FUN_002f4960 = Update**:
  - Ticks: **FUN_00451C00(timer id 0x488288)** = a kernel timer's 64-bit count at the bus clock (147.456 MHz),
    only ever called from here; previous count at 0x488298, this frame's ticks at 0x4CD564. FUN_002f47c0 creates
    the timer when missing (called twice per Update); FUN_0030c984 = `cvt.w.s` (float -> int, truncating).
  - Clocks: 0x488280 (ms, also while paused) += ticks / 147456; `m_snPreviousTimeInMilliseconds` 0x4CD16C;
    **`m_snTimeInMilliseconds` 0x4CD104** and 0x4CD448 += (int)(ticks * scale / 147456) - truncated per frame.
  - Paused (`m_UserPause` 0x4CD2AC or `m_CodePause` 0x4CD11C): the step goes to 0x4CD174 (pause-mode step) and the
    frame's ticks are zeroed, so the game clocks stand still.
  - **`ms_fTimeStep` 0x4CD110** = ticks * scale * 50 / 147456000 (1.0 = 1/50 s; 0x34B60B61 = 3.3908e-7), then
    **at least 0.5** (1/100 s; VC had 0.01) unless paused or a chase recording (0x481CF8) is on;
    `ms_fTimeStepNonClipped` 0x4CD300 = that; then unless replaying (0x4CD444 == 2) **at most 3.333** (1/15 s) and
    the ms clock at most +60 per frame. Chase recording mode (0x4CD138 == 1): step 1.0, clock +16 ms.
  - **`m_FrameCounter` 0x4CD124** += 1.
  - (The earlier note "time step at 0x4CD174" was wrong: that is the pause-mode step.)
- **Frame-rate dependence found in CTimer itself**: the ms clock adds each frame's milliseconds truncated, losing up to
  1 ms a frame - game time (script waits, timers, the in-game clock) ran 1.5% slow at 30 fps and ~4% at 80 fps
  (measured: game clock vs wall clock, `m_snTimeInMilliseconds`). And the 0.5 minimum step makes the game run fast
  above 100 fps. Independent timing feeds whole milliseconds of ticks and lifts the minimum (below).
- **Frames under 1 ms stop the clock (found 2026-12-26)**: `divu ticks, 147456` at 0x2F49D0 and the scaled conversion both
  give 0 below 147456 ticks, and the previous count (0x488298) moves on regardless. While a new game loads, the main loop
  runs without the limiter: with original timing and `Population distance` at 18% or less it reached ~1100 fps
  (~131000 ticks a frame), `m_snTimeInMilliseconds` stood at ~0.2 s and the first mission's script (`ch_jerr`, IP 0x3D894)
  waited forever behind a full loading bar. 25% and up made the frames long enough. Seen on Linux; the arithmetic is the
  same on Windows, not tested there. `timerUpdate` (`vcs_framerate.cpp`) gives such a frame's ticks (0x4CD564) back to
  the count before the next Update; frames of 1 ms and more are counted as before. Check: `tools/distance_check.py`
  (it starts a new game at 0%).
- **Display flip FUN_003706c8** (right after the limiter's wait): toggles the buffer index (+0x44 of the struct at
  *0x488E88), reads CSR, writes PMODE, SMODE2, DISPLAY1/2, DISPFB1/2. The limiter's first loop waits VBlanks until
  the previous display list is done (+0xC of 0x520F90 back to -1; set by the DMA end); with our DMA completing at
  once it does not loop. In gameplay the limiter is the only caller of WaitVBlank (counted by return address).
- **Independent timing** (`src/game/vcs_framerate.cpp`, Display > Game timing): FUN_00451C00 returns the host clock
  in whole milliseconds of bus ticks (`VCS_TIMESTEP=<fps>`: exactly 1/N s per frame, unpaced); the second
  FUN_002f47c0 call (ra 0x2F4C04) puts back a step the 0.5 minimum raised (floor 0.05); the limiter's WaitVBlank
  (ra 0x317A50) presents the frame, paces to the cap on the host clock, brings the EE clock up to real time on the
  VBlank chain (`EeScheduler::syncToRealTime`) and sets the VBlank count to 2. Measured: game clock = wall clock
  (x1.001) at 30 and 144; steps 1.65-1.70 at 30, 0.55-0.60 at ~85 fps. The cap also paces the host's main loop
  (`applyPresentRate`); "Display refresh" reads the window's display, and vcs.ini is applied before SDL starts (no
  display: 60), so the limiter re-applies the pace whenever the cap it sees changes (GitHub issue 64: 60 fps after every
  start until the setting was touched).
- **Steps below 0.5 break the game** (frame-rate audit `tools/framerate_audit.py`, 2026-10-24): with the minimum lifted
  the player runs at 4.7 m/s up to 1/100 s steps, then 1.4 m/s at 1/110, 1.0 at 1/120, 0.5 at 1/240 (per-frame
  movement shrinks with the step squared); with the game's own 0.5 floor at 1/110 he runs 5.15 m/s (= 4.7 x 0.5 /
  0.4545, the step just too long). Code was written for steps >= 0.5 (VC's minimum was 0.01; VCS raised it) - not
  found yet. Independent timing therefore kept the 0.5 floor and capped at 100 fps until 2026-10-25 (below).
- **Found (2026-10-25): FUN_001f1d38 (ped animation movement)** turns the frame's animation root displacement into the
  ped's target velocity at +0x794 / +0x798 (FUN_001f25f0 then eases the move speed +0x140 towards it):
  `if (ms_fTimeStep < 0.5) v *= 0.5; else v *= 1.0 / ms_fTimeStep;` (0x1f2154 - 0x1f21c0, the 0.5 loaded once by
  `lui $at, 0x3F00` at 0x1f2158). The `< 0.5` branch never runs on the PS2 and is wrong - `* 0.5` where `/ step` is
  2 or more - so below the floor the ped got ~a quarter of its velocity. At 1/110 s (`VCS_TIMESTEP` feeds 9 / 10 ms
  frames, steps 0.45 / 0.5) the speed alternated 0.021 / 0.083 units - found with a write watch on the player's move
  speed (`VCS_WATCH`, writers by return address), then on +0x794. Patched (game/vcs/overrides.toml: the constant
  becomes 0.001, so every real step takes the `/ step` path); steps >= 0.5 are unchanged. Audit afterwards: run /
  drive / fall at 1/144 - 1/240 as at 1/30 - 1/100, sprint -5% / -11% at 1/200 / 1/240. Independent timing's ceiling
  is now 240 fps (step floor 50/240, `vcs_framerate.cpp` kMaxFps).
- **Found (2026-10-25): FUN_0031ae38 = CCutsceneObject::ProcessControl** (as in reVC) has the same dead branch:
  `if (ms_fTimeStep < 0.5) speed *= 2 (add.s x, x, x); else speed *= 1 / ms_fTimeStep;` (0x31b19c - 0x31b234, the
  0.5 from `lui $at, 0x3F00` at 0x31b19c, used only for the compare), then the object's offset +0x210 += step * speed
  and its position = +0x200 + +0x210. Below the floor each frame kept only 2 * step of the animation's root movement,
  so cutscene characters drifted off their animation: at 144 fps (step 0.35) Vic floated over the trailer and Marty
  sat sunk in his truck in MAR_A1 "Shakedown"'s opening cutscene (user report). Found by checking that the cutscene was
  right with original timing and with `VCS_MIN_STEP=0.5` at 144 fps, then scanning the generated code for
  `lwc1 -0x2EF0(...)` (the step) next to a `lui 0x3F00` and a compare. Patched like the ped one
  (game/vcs/overrides.toml: 0.001). The scan's other hits are not this pattern: FUN_001f4bf0 / FUN_0033bb2c use
  `max(step, 0.5)` (below), FUN_00348128 compares `step * 0.5` with 0.05, FUN_002f4960 is CTimer itself.
- **Audit results in the supported range** (`tools/framerate_audit.py`, steps 1/15 .. 1/100, per simulated second,
  2026-10-24): game clock exact (1/15 gets 60 ms a frame: the +60 ms cap, below ~17 fps the game slows, as on the
  PS2); car acceleration the same within 3% (speed at 2 / 3 / 4 s, distance in 4 s); running / sprinting the same
  from 1/30 up (1/15 runs ~10% faster); **falling and jumping depend on the frame rate**: 15 m of fall takes 0.90 /
  1.11 / 1.19 / 1.20 s at 1/15 / 30 / 60 / 100, a jump rises 0.73 / 0.81 / 0.86 / 0.88 m. **This is the
  engine's integration, not a per-frame bug**: the jump heights follow explicit Euler's error exactly - a peak
  v0^2/2g - v0*dt/2 with a continuous peak of 0.893 m predicts 0.726 / 0.81 / 0.85 / 0.868 (measured 0.725 / 0.814 /
  0.864 / 0.884) - and the ped's vertical speed agrees within 1-3% between 1/30 and 1/60 through a whole fall,
  quadratic air drag included (traced at ped+0x148). Shorter frames are closer to the continuous motion, as on the
  PC GTAs; matching 1/30 exactly would need a correction term in the integration (not done: <= 6%).
- **A `max(step, 0.5)` in the bike's lean**: FUN_00337208 is **CBike::ProcessControl** (not ped code, as first noted:
  it calls ProcessWheel FUN_003E7618, the springs FUN_0034E0E8 / FUN_0034E1D8 / FUN_0034E348, and keeps the bike
  fields of reVC's CBike - lean +0x680 / +0x684, wheel ratios +0x540..). At 0x33bb2c it divides the frame's sideways
  change of speed by `max(ms_fTimeStep, 0.5) * 0.008` (GRAVITY; VC: max(step, 0.01)) for the lean angle (+0x684,
  radians; the physics matrix stays upright, the lean is drawn and steers the wheels). Above 100 fps the bike leant
  less: a gentle turn peaked at 22 degrees at 144 fps against 30 at 30 (yaw rate the same; hard turns hit the lean
  limit, ~42 degrees, at both). **Patched 2026-10-28** like the ped one (0.5 -> 0.001, `lui $at` at 0x33BB10; the
  0.5 is only the max.s operand).
- **The same `max(step, 0.5)` elsewhere** (scan for `lwc1 -0x2EF0` then max.s / c.lt.s with a `lui 0x3F00` nearby,
  2026-10-28). **Patched 2026-10-28** (0.5 -> 0.001 as the others, game/vcs/overrides.toml; above 100 fps only):
  - FUN_00138b68 (cars in water; the 0.5 loaded on two paths, 0x138c48 / 0x138c6c, max.s at 0x138c88) and FUN_00336cb8
    (bikes in water, 0x336d60 / 0x336d78) divide the buoyancy impulse's z by `mass * max(step, 0.5) * GRAVITY` for the
    share under water, which sets the water's drag (`pow(1 - share * 0.05, step)`) and the sinking thresholds. Measured
    (a vehicle dropped from 8 m into the sea at (-675, -75), water at z ~5.9, with 15 m/s forwards): a Sentinel kept
    1.6 m/s one second into the water at 144 fps, 0.6 at 30; a PCJ-600 sank to the bottom (z 1.2 on average over 3-8 s)
    where it settles at 3.2. After: 0.75 / 0.69 / 0.76 m/s and depth 2.75 / 2.9 / 2.95 m at 1/30 / 60 / 144
    (`framerate_audit.py` carwater, bikewater).
  - FUN_0019fda0 (CBoat::ProcessControl, 0x1a2468 / 0x1a2480) multiplies one rudder turn force by `max(step, 0.5)` where
    the others use the step. A Speeder steered for 1.5 s: turn rate the same (42 degrees/s), speed after the turn 19.7
    m/s at 144 fps against 21.4 at 30, 21.1 after the patch - within the waves' noise, patched on the code.
  - Left: FUN_001f4bf0 (CPed::ProcessControl, 0x1f7378 / 0x1f7474 / 0x1f7bac).
- **The buoyancy's lift cut-off is per frame on paper, but no effect measured**: FUN_00369950 (from FUN_00369450, the
  buoyancy for cars, bikes and boats) makes the lift impulse `share * buoyancy * step` and drops it to
  `max(lift - momentum, 0)` when the vehicle rises with more than 4 times that impulse (`lui $at, 0x4080` at
  0x369994) - 4 frames of lift. Patched to scale the 4 with the step and measured: a Sentinel floats at z 6.02 on
  average at 30 fps and 5.96 at 144 with or without it (bobbing +-0.3 m). Not kept.
- **Vehicle physics that acts once a frame without the step** (found 2026-10-28 from a user report: a car running
  over a body jumped, a stolen bike flipped forward, both at high frame rates only). Fixed in
  `src/game/vcs_physics_timing.cpp` (scaled by step / (50/30) when the frame is shorter than the PS2's;
  `VCS_PHYSICS_TIMESTEP=0` off):
  - **FUN_003F34F0, the bump of a body under a wheel**: called after each wheel's ProcessWheel, for cars from
    FUN_00152E18 (a pair of wheels, from CAutomobile::ProcessControl FUN_0013A0A0 at 0x13e478 / 0x13e4cc) and for bikes
    from CBike::ProcessControl. If the vehicle has a driver (+0x384), the player drives (FUN_0020C310), its type
    (+0x354; 0 cars, 6 / 8 bikes) isn't 1 / 2, up.z >= 0.1 and it moves (|v|^2 >= 0.0001), it walks the driver's
    nearby peds (driver +0x6F8, count +0x77A): one that is dead (state +0x8C4 == 0x3A) or knocked down (FUN_002192E0)
    within 1 m horizontally of the wheel's contact point gets the vehicle `ApplyTurnForce((0, 0, mass * 0.01, * 1.5
    for cars), contact point)` - per frame. Measured (`tools/framerate_audit.py` scenarios runover / bikebody; a dead
    ped 14 m ahead of a Sentinel at full throttle): the car's front wheels on the body pitched it at 0.042 rad / 0.02 s
    at 30 fps but 0.072 at 144; its rear bumper then hit the ground (CPhysical::ProcessCollisionSectorList FUN_0034FD60
    -> ApplyCollisionAlt FUN_0034D670 against the road) and threw the car up at 3.3 m/s (1.4 at 30 fps; rise 0.55 m
    against 0.17). A PCJ-600 rolling slowly past a body at its rear wheel ended on its nose (forward vector z -0.995)
    at 144 fps; at 30 it pitches to -0.29 and settles. Found with the rig's `trace` (per-frame vehicle state) and write
    watches on the car's move speed z (+0x148) and turn speed x (+0x70), summing each writer's changes (return address
    and the callers on the stack): at 144 fps most of the extra pitch came from ApplyTurnForce called at 0x3F36CC.
  - **ProcessWheel's rolling resistance** (FUN_003E6C18 cars, FUN_003E7618 bikes; CVehicle::ProcessWheel, args f12
    thrust, f13 brake, f14 adhesion (multiplied by the step inside), a0 vehicle): with brake 0, thrust 0 and the gas
    pedal (+0x25C) under 0.01, the brake becomes 0.9 / handling mass (handling +0xBC; 0.09 under 500 kg, 0.18 for the
    RC Bandit (model 0xFC51), 0.54 / (mass + 200) for vehicle types 6 / 8, 0 for type 5; the bike version has 0.18
    under 500 kg) and clamps the wheel's forward correction - per frame, never times the step (reVC fixes the same line
    with `brake *= CTimer::GetTimeStepFix()` under FIX_BUGS). Coasting from 10 m/s a Sentinel slowed at 3.4 m/s^2 at
    30 fps and 16 at 144; a PCJ-600 at 2.4 and 11, which pitched it forward. Patched (game/vcs/overrides.toml): the
    four constants load from guest RAM 0x7FF00 / 04 / 08 / 0C (0.54, 0.09, 0.9, 0.18), which the ProcessWheel hooks
    fill before every call - unscaled at 30 fps and below, so the PS2's values bit for bit. **Guest RAM 0x7FF00..0x7FF0F
    is ours**: below the runtime's async callback stacks (0x80000..0x100000); a write watch on it through eight runs
    (run-overs and coasting at 30 / 60 / 144 fps) saw no game write.
  - **Audit** (`tools/framerate_audit.py --only coast,runover,bikebody,bikecoast,bikelean --steps 30,60,144`,
    2026-10-28; in brackets 144 fps with `VCS_PHYSICS_TIMESTEP=0`, the lean from the build before the patch):

    | | 1/30 | 1/60 | 1/144 |
    |---|---|---|---|
    | car coasting, m/s^2 | 3.44 | 3.45 | 3.45 (16.2) |
    | run-over: rise m / thrown up m/s / pitch rate | 0.13 / 1.37 / 0.042 | 0.10 / 0.97 / 0.043 | 0.09 / 0.70 / 0.041 (0.59 / 3.9 / 0.072) |
    | bike past a body: forward z at most / up z at the end | 0.53 / 1.0 | 0.39 / 1.0 | 0.31 / 1.0 (1.0 / 0.42: on its side) |
    | bike coasting, m/s^2 | 2.38 | 2.38 | 2.37 (11) |
    | bike lean per g of sideways acceleration | 0.56 | 0.60 | 0.64 (0.49) |

    The bumps are smaller at higher frame rates: a car's collision with a body or the road is sampled in finer steps
    (at 30 fps and 16 m/s a frame moves the car 0.55 m into it). The per-frame part is what made them grow.
  - **Still per frame** (read in ProcessWheel, not measured or fixed): a burst tyre's wobble - a random sideways amount
    added every frame when the wheel status (last argument) is 1.
  - **CBike's brake wobble** (found 2026-11-04 from GitHub issue 64: at 240 fps a bike braked from speed threw its
    rider; the user saw it too). CBike::ProcessControl FUN_00337208 at 0x33BD18..0x33BE54: while `brake - gas > 0.9`
    (+0x260 / +0x25C), the speed along the bike is over 0.02 and a wheel touches (suspension +0x540 / +0x544 < 1), a
    phase +0x5FC grows by `random(0.5..1) * 0.2 * step` (FUN_004080B8), and the bike gets `ApplyTurnForce(min(speed,
    0.2) * FUN_0044A2D0(phase) * turn mass (+0xD4) * k * right vector, a contact point)`, k = 0.03 with a rear wheel
    down (+0x548 / +0x54C < 1), else 0.007 (`lui 0x3CF5` / `0x3BE5` at 0x33BDDC / 0x33BE00) - once a frame, the step
    only in the phase (reVC's m_fBrakeDestabilization). So the shove came 4.8 times as often per second at 144 fps. Found
    with `VCS_TURN_LOG=212` (every ApplyTurnForce on the PCJ-600: caller, its change to the yaw and pitch rates) summed
    by caller over the first 0.15 s of braking: ra 0x33BE5C turned the bike at -0.32 yaw units/s at 144 fps against
    -0.086 at 30; the other callers (the wheels 0x3E7E34 / 0x3E7E9C, the springs 0x34E330 / dampers 0x34E750) were the
    same per second or reacted to it. Fixed in `src/game/vcs_physics_timing.cpp` like the body push (force * step /
    (50/30), return address 0x33BE5C). The way there, for the next one: the sideways speed at the wheels (`VCS_WHEEL_LOG=1`)
    grew at the same rate per second at both rates; at 144 the wheel's grip per frame (adhesion * step) is a fifth of
    30's, so the full-cancel sideways demand tipped a wheel into skidding (state 2) within 10 frames and it lost its
    traction (handling +0x6C). Scaling that sideways demand by the step instead was tried and made it worse (the bike
    spun 180 degrees at 240): the slip was the symptom, the wobble the cause.
  - **A rotor blade against the world** (found 2026-11-10 from GitHub issue 102: helicopters explode much faster at
    high frame rates when their blades touch something). **`FUN_003EE308` is CVehicle's blade test** (reVC's
    DoBladeCollision; radius f12, damage multiplier f13, the vehicle a0, the rotor's matrix a1; decompiled): for every
    collision point of the rotor's sphere it makes sparks (FUN_001E9040), once pushes the vehicle off (ApplyTurnForce,
    the rotor's speed +0x700 cut to 0.15) and sets the vehicle's **damage impulse +0x10C** to `max(the contact's impulse
    (FUN_0034AC70), *0x48A1C0 * mass / 3000) * multiplier` when that is more than it holds (+0x132 the damaged piece 0,
    +0x150 the entity hit, +0x120.. the normal). CAutomobile::ProcessControl's `VehicleDamage(0, 0)` (FUN_00136C10,
    the virtual call at 0x13C3C0: impulse 0 = "take +0x10C / +0x132") turns it into health the same frame, and
    CPhysical::ProcessControl clears +0x10C (0x348A4C). So a blade in a wall costs the same health every frame: a
    Maverick (model 213) standing in an alley narrower than its rotor lost **12.75 a frame** - 375 a second at 30
    fps, 1840 at 144 (`framerate_audit.py --only rotor` with `VCS_PHYSICS_TIMESTEP=0`): on fire in under a second.
    **The health VehicleDamage takes from is the vehicle's +0x27C**; +0x278, which section 12 calls the health and
    the trainer / F3 panel read, stayed 1000 while the helicopter burned and blew up - what +0x278 is, is open.
    VehicleDamage has a threshold and several factors, so the impulse cannot simply be scaled by the step; the fix
    (vcs_physics_timing.cpp, 4.) makes the blades count on one frame per 1/30 s, as on the PS2: a per-vehicle sum of
    the frames' steps lets the multiplier f13 through when it reaches a PS2 frame (within 10%; the rest is carried)
    and zeroes it otherwise - sparks and push stay every frame. After: 375 / 391 / 377 / 389 / 395 a second at 1/30 /
    60 / 100 / 144 / 240. Found with a diff of the vehicle's floats over time (the one that fell), a write watch on it
    with `VCS_WATCH_STACK=1` (pc 0x137918, the caller at VehicleDamage's saved ra, sp + 0xB8), then the stores to
    +0x10C in the generated code (23 functions; the one in CVehicle's range) and `tools/eedecomp.py`. A rig `watch` on
    +0x10C itself only showed the clears.
  - **The fire truck's water cannon** (found 2026-11-14 from GitHub issue 144: in Hose the Hoes the water never put
    the brothel's fires out at 100 fps; issue 54 too, and players who capped at 60 got through only sometimes).
    reVC's CWaterCannon, read in the decompile: **CWaterCannons::aCannons, 3 at `0x4E3A60`, 0x250 bytes each**: +0
    the vehicle (the id; 0 = free), +4 s16 the newest point, +8 the time it was set up (ms), +0x10 16 positions and
    +0x110 16 velocities (16 bytes each), +0x210 16 "in use" words. The fire truck's control (`FUN_001879D0`, from the
    player's truck only, while Circle is held: turret yaw / pitch at +0x7DC / +0x7E0 turned by the step) calls
    **UpdateOne `FUN_001877D0`** (find the cannon by vehicle, else Init `FUN_001869E8` a free one: setup time = now,
    newest = 0) -> **Update_NewInput `FUN_00186CB8`** (newest point = the nozzle, velocity = the turret's unit
    direction, i.e. 50 m/s; in use). Once a frame CGame's process (`FUN_003BA8D8`) calls **CWaterCannons::Update
    `FUN_001878F0`** -> **Update_OncePerFrame `FUN_00186AA8`(cannon, index)**: if setup + 150 ms < now the newest moves
    on one place (mod 16) and that place is freed; every point in use falls (vz -= 0.009 x step) and moves (v x step);
    the first point in use within 4 m of a fire calls **CFireManager::ExtinguishPointWithWater `FUN_002BEAB8`**(radius
    4, manager 0x51D7D0, point): the first burning fire within the radius loses 0.012 x step of +0x38 (+= 0.002 x step
    while burning, at most 1; out below 0) and makes 3 steam puffs; on `(frame + index) & 3 == 0` **PushPeds
    `FUN_00187250`** (peds within sqrt 5 of a point: speed averaged with 0.6 x the water's, capped 0.2, knocked down for
    2 s, a lift of 2 x step); a cannon with no point in use is freed. Render: `FUN_00186D30` via `FUN_00187960`. So
    the water lived 16 frames: **26.8 m of reach at 30 fps, 14.3 at 60, 7.0 at 144** (`framerate_audit.py --only
    hose` with `VCS_PHYSICS_TIMESTEP=0`: a fire 18 m ahead went out in 2.4 s at 30 and never at 60 / 144). Fires are
    0x40-byte records from 0x51D7E0 (40): +0 burning, +1 a script fire, +0x10 position, +0x20 the entity on fire,
    +0x34 size, +0x38 strength; IS_SCRIPT_FIRE_EXTINGUISHED (opcode 0x01BD, `FUN_00182B90` -> `FUN_002BF020`) reads +0
    of the handle's low 16 bits' record. **Fixed** (`vcs_physics_timing.cpp` 5.): the trail moves on once per 1/30 s of
    game time (per cannon, the steps summed as the rotor blades' above) - between those frames the hook writes the
    setup time (+8) as now, so the game's own 150 ms test holds it; on the others the real time, so the first 150 ms
    still hold. The points still move every frame on the step, and putting out was already on the step (0.012 x step
    every frame it hits). After: 26.8 m at 1/30 / 60 / 100 / 144 / 240, the fire out in 2.34 - 2.5 s at each. The 3 steam puffs a frame are
    throttled with the other emitters (vcs_particle_timing.cpp: return addresses 0x2BEC8C / 0x2BECCC / 0x2BED80).
    Left per frame: PushPeds on every 4th frame (pushes 4.8 times as often at 144, each lift step-sized, so the lift
    per second is the same; the knock-down and the speed it sets are not) - not gated, since gating it would weaken
    the lift.
    **Where the water hits vs where it looks to hit** (2026-11-14, a player's report in Hose the Hoes): the ribbon
    `FUN_00186D30` draws is the 16 simulated points themselves (from the newest back, half-width 0.05 x n, alpha 1 -
    n^2/256, sideways across the camera's forward `TheCamera + 0x10`) - checked by projecting the points read from
    memory onto a screenshot: they sit on the drawn stream. What differs is the game's hit rule: a fire goes out when
    it is within **4 m** of any point (reVC's Vice City: 2 m), its point being the base of the flames; the points go
    through walls and the ground (no collision); one fire a frame, the first point in array order (not along the
    stream) and the first fire in the list. A fire 3.5 m beside the stream's path went out in 2.5 s, as one hit dead
    on. The turret's aim: with the camera behind the vehicle (mode 18, `Cams[active]` at `0x6F4540 + 0x270 n`, n the
    byte at `0x6F4520`) it turns toward the camera's Front (+0x10) seen from the truck, pitched **15 degrees above** it
    (`0x48612C`), at most 0.05 / 0.02 rad a step (143 / 57 degrees a second, `0x486130` / `0x486134`), pitch clamped
    to -3.4 .. 17.2 degrees (`0x486128` / `0x486124`); in other camera modes the right stick turns it (FUN_00285600 /
    FUN_00286B20, x 1/128). So the stream runs parallel to the view from the nozzle, above the middle of the screen,
    and lags a quick turn. **The mouse's car camera** (`vcs_carcam.cpp`) eases the camera back behind the vehicle
    **Car camera return** after the mouse stops (1.5 s by default), and the turret follows it: aimed 86 degrees aside
    with the mouse while spraying from a standing truck, the water swung back to straight ahead 1.5 - 3.5 s later. The
    right stick's turn stays (73 degrees for 5 s): the game's own camera doesn't return while the vehicle stands.
    Fixed: vcs_carcam.cpp holds the camera (no return, a return under way stopped) while a water cannon's +0 is the
    followed vehicle - the 0.5 s after the button is let go included, so the delay counts from when the water stops.
    The same test: 85.9 degrees held for 5 s of spraying, the return starting 2.0 s after Circle was let go.
  - **Braking audit** (`framerate_audit.py --only bikebrake,brake`, the airport runway: RUNWAY_SPOT, a PCJ-600 from 36
    m/s, a Sentinel from 24; before = `VCS_PHYSICS_TIMESTEP=0`):

    | | 1/30 | 1/60 | 1/144 | 1/240 |
    |---|---|---|---|---|
    | bike: heading swing, degrees (before) | 4.3 (11) | 3.3 (5.3) | 1.3 (58) | 0.5 (180: spun round) |
    | bike: lean drawn, degrees (before) | 4.8 (6.7) | 9.7 (11) | 5.7 (37) | 2.4 (33) |
    | bike: up z at the end (before) | 1.0 (1.0) | 1.0 (1.0) | 1.0 (1.0) | 1.0 (-0.55: on its side) |
    | bike: time to stop / distance | 1.63 s / 30 m | 1.37 s / 26 m | 1.22 s / 23 m | 1.12 s / 21 m |
    | car: time to stop | 1.13 s | 1.08 s | 1.09 s | 1.10 s |

    (At 1/30 the fix scales by 1: before and after are the same code there, 4.3 and 11 degrees are two runs of the
    wobble's random phase.)

    **Left: the bike still stops sooner at high frame rates.** With both wheels down it brakes at ~30 m/s^2 at any rate
    (brake and grip per wheel are per second the same: `VCS_WHEEL_LOG`), but at 30 fps it pitches further forward
    (forward z -0.26 against -0.13 at 240) and in some runs its rear wheel leaves the ground for ~0.5 s, braking at
    half that. The pitch torques per second by caller (springs, dampers, the front brake) match between 30 and 144, and
    the stopping time moves smoothly with the step: explicit integration of a stiff suspension at the PS2's 1/30 s, like
    the jump heights above - not a per-frame term. Not corrected.
  - **Pushing vehicles on foot** (`gothamor#205`; `CPhysical::ApplyCollision` `FUN_0034B128`, `0x34CD5C..0x34D60C`): found via
    `watch` on a pushed car's `+0x140..+0x14C` (sole push writer `ApplyMoveForce` `FUN_00347D20`, `ra=0x34D5E0`) and reading
    the decompile alongside `FramerateVigilante.VC`. Normal collisions return early at `0x34C504` / `0x34CD54`; when `obj1`
    lacks flag bit `0x2000` (`ped+0x48` carries `0x2000`, `veh+0x48` has `& 0xE == 4` without `0x2000`), `0x34C8F8` falls
    through to `0x34CD5C..0x34D60C` (`0.3` / `0.8` * `0x4CD2D1` push impulse) and calls `ApplyMoveForce` / `ApplyTurnForce`
    (`0x0034D4A8` / `0x0034D4C8` for `obj2`, `0x0034D5E0` / `0x0034D604` for `obj1`) once per frame without `ms_fTimeStep`.
    At 120 fps Vic shoved a parked Sentinel **17.15 m** in 5 s (`max 3.95 m/s`) against **0.014-0.047 m** at 30 fps. **Fixed**
    (`vcs_physics_timing.cpp` 6.): hooks on `ApplyMoveForce` (`0x00347D20`) and `ApplyTurnForce` (`0x00347E78`) scale those
    four return sites by `frameScale` (after: **0.001-0.032 m** across `60..240 fps`; `probe_crash` confirmed real
    car-vs-car crashes use `0x34E310`/`0x34E70C`, unaffected, `target_peak_m_s` `9.5-10.7 m/s` at `30..240 fps`).
  - **Skimmer / boat planing lift `dt^2` bug** (`gothamor#205`; `CBoat::ProcessControl` `FUN_0019FDA0`, `0x1A1260..0x1A1358`):
    found via per-caller `m_vecMoveSpeed` tracing on a Skimmer (model `278` = `0x116`, `vtable 0x48FCD8`, on water at
    `SEA_SPOT (-675, -75)`): while buoyancy (`0x1A0F38`), thrust (`0x3EB638`), and drag (`0x1A3A8C`) scaled with `dt`, the
    planing lift call `ApplyMoveForce` at `0x001A1358` (`ra=0x001A1360`) delivered `+0.000174` / frame at 120 fps vs
    `+0.003586` at 30 fps (20.6x weaker/frame, 5.15x/s). Decompilation showed `FUN_0036A090` (`0x1A06DC`) writes buoyancy
    already multiplied by `CTimer::ms_fTimeStep` into `0x28($sp)`, and `0x1A127C..0x1A12AC` reads `0x28($sp)` and
    multiplies by `ms_fTimeStep` (`0x4CD110`) a second time. Without early lift the Skimmer remained deep (`+0x48C ~ 0.08`)
    under quadratic drag at `5.4-6.4 m/s` (`takeoff_s = null`); normal boats (`model 258`) also lost ~6.5 m/s top speed
    (`35.0` vs `41.7 m/s`). **Fixed** (`vcs_physics_timing.cpp` 7.): `applyMoveForce` divides calls from `0x001A1360` by
    `frameScale` (`> 1e-4f`). After (`30 / 120 / 144 / 240 fps`): level Skimmer reaches `46.6-49.8 m/s` and lifts off
    in `4.8-6.3 s`; stick-back Skimmer lifts off in `4.1-4.3 s` and climbs `+61.2..+66.5 m` (`pitch ~89 deg`); boat `258`
    reaches `40.9-41.7 m/s` at every frame rate (`VCS_PHYSICS_TIMESTEP=0` reproduces the original `6.37 m/s` stall).
  - **Angular air damping, burnout steer pivot, bike uprighting, airborne free-wheel spin, and bike braking/suspension
    compliance** (2026-11-25, `FramerateVigilante` SA/VC audit in `src/game/vcs_physics_timing.cpp` 8-10 + follow-up;
    all behind `VCS_PHYSICS_TIMESTEP=0`):
    - *Angular air resistance* (`CPhysical::ApplyAirResistance` `0x00348628`): on the `airRes <= 0.1f` branch (`0x348740`),
      `m_vecTurnSpeed` (`+0x70..+0x78`) was multiplied by literal `0.99f` per frame (`powf(0.99f, step / ps2step)` now).
    - *Unscaled `ApplyTurnForce` (`0x00347E78`) sites*: `0x00152FF8` (`FUN_00152E18` burnout steer pivot when
      `*(s16*)(veh+0x714) != 0`), `0x0033CDA0` (`CBike::ProcessControl` fallen bike uprighting `-0.1`), and
      `0x0033CE34` (`CBike::ProcessControl` dismounted bike roll torque `-0.15`), scaled by `frameScale`.
    - *Airborne free-wheel spin*: `CAutomobile` (`FUN_00152E18`, `+0x6FC..+0x708`: `*0.95` / `-0.1` / `+0.05` when
      wheel contact `veh+0x690+4*w <= 0` and not `modelInfo+0xD0 & 0x2000000`) and `CBike` (`FUN_00337208`, `+0x598 *= 0.95`
      / `+0x59C += +0.1 / -0.2` and unscaled wheel rotation integration `+0x590/+0x594`), using `powf(0.95f, scale)` and
      `frameScale` (skipped on bikes for `STATUS_SIMPLE` or when `ProcessWheel` `$t3` wrote `+0x598/+0x59C`). Note:
      `CBike::PreRender` (`FUN_0033F010`, `0x341244..0x3413FC`) overwrites `+0x598/+0x59C` whenever `bike+0x560..+0x56C > 0`.
    - *Bike suspension symplectic spring->damper cross-term* (`0x00348128` `CPhysical::ApplyGravity`, `0x0034E1D8`
      `CPhysical::ApplySpring`, `0x0034E348` `CVehicle::ApplySuspensionDamper`): accumulating spring impulse (`+0x140`,
      `+0x70`) and adding `(1 / frameScale - 1) * dV` on bikes during `suspDamper` preserves the `1/30 s` suspension
      compliance and nose-dive under braking.
    - *`CVehicle::ProcessWheel` bike lateral demand* (`FUN_003E7618`, `0x3E77E8`): `$f25 = -dot(v_contact, right) / n` is
      not scaled by `timeStep` while `adh` (`$f24`) and `brake` (`$f23 <= adh`) scale by `timeStep`, causing high-FPS
      braking turns to trip `state = 2` (`0.7x` lateral skid + yaw wobble spinout). Scaling the lateral component of
      `*speed` orthogonal to `fwd` by `frameScale` strictly when `ctx->f[13] <= adh` (leaving `brake > adh`, e.g.
      handbrake `20000.0` where `$f26 = -v_fwd / n` is also unscaled and normalized jointly onto `adh`, untouched) aligns
      `S` braking, `S + D` counter-steering, and `Space` handbrake turns across `30 / 60 / 144 fps`.
    - *Ped jump apex & airborne anti-stuck jitter boost* (`src/game/vcs_physics_timing.cpp`, `VCS_JUMP_FIX=0`):
      - `kPlayerAirStuckPush` (`0x00233114` in `FUN_00232de8`): compares `*(ped + 0x108)` (displacement integrated over
        `g_prevFrameStep`) against `0.02f * currStep`; frame-step jitter (a short frame followed by a longer one)
        tripped the unscaled `(0, 3.0, 0.05)` mid-air surge boost, flinging Vic extra meters forward. Re-checking
        `distMoved >= 0.02f * prevStep` and scaling by `frameScale` eliminates the mid-air surge.
      - `kJumpTakeoffImpulse` (`0x002128C4` in `CTaskSimpleJump`): `ApplyGravity` subtracts `0.008 * step` before
        integrating `z += vz * step`, raising high-FPS jump apex/airtime relative to `1/30 s`. Scaling the takeoff
        impulse from the second-to-first `ms_fTimeStep` moment ratio (`g_avgStep2 / g_avgStep1` updated per frame in
        `onPhysicsFrame`) matches PS2 30 fps apex and airtime (`560 ms` vs `561 ms`).
- **Moving platforms: `1 / max(step, 1.0)`** (found 2026-10-31 from GitHub issue 10: Vic fell out of the ferris wheel
  at 60 fps, not at 30). Objects that the game places itself each frame get the move speed `(new position - old) * 1 /
  max(ms_fTimeStep, 1.0)`, so that a ped standing on them moves with them. On the PS2 the step is 1.67 and the 1.0 never
  matters; above 50 fps (step < 1) the speed came out step times too small. Patched (game/vcs/overrides.toml: the max.s
  becomes max(step, 0.001) through the two nops behind it, as the 1.0 register is also the division's numerator; steps
  >= 1 unchanged):
  - **FUN_00175620, the ferris wheel** (Funland; no reVC counterpart). Globals: 0x486020 the hub object (its matrix
    turns), 0x486024 the angular speed (0.05; * step * 0.02 a frame = 0.05 rad/s, ~1.15 m/s at the carriages), 0x486028
    the angle, 0x48602C the angle left to a stop, 0x486030 the state (0 starting: speed += step * 0.0002 up to 0.05; 1
    running; 2 stopping, when 0x486031 is set; 3 stopped), 0x48603C the radius (23.0), 0x486040 / 0x486044 the swing's
    spring and damping (0.1 / 0.95), 0x486034 / 0x486038 the swing's push while starting / stopping (0.001). The 12
    carriages (model 7069, created within 275 m of the camera by FUN_001763E0, removed past 300 m by FUN_00176680) are
    at 0x72D258; each is put at angle + i * 30 degrees in the plane x = 342.19 around (y -243.2, z 37.1), its move speed
    set (FUN_003562C0 at 0x1760A8) and its matrix tilted by its own swing (angle 0x72D228, speed 0x72D1F8: `w = (w + push
    - angle * 0.1) * 0.95; angle += w * step` - per frame, but the wheel runs steadily, the angles read 0 and the push
    only settles them at 0.01 rad; left as it is). Measured (rig, a ped dropped into the lowest carriage): at 1/30 he
    keeps his place in it (offset within 0.01 m for 15 s) and his move speed equals the carriage's (0.023 units = 1.15
    m/s); at 1/144 the carriage's speed read 0.0079 (0.40 m/s), he took that, slid 0.75 m/s towards its edge and fell
    out after 1.8 s. Found with the object pool (below), a write watch on a carriage's move speed +0x140 (writer FUN_003562C0,
    ra 0x1760B0) and the function's decompile.
  - **FUN_002469A0, the escalators** (CEscalator::Update as in reVC: N step objects moved along three segments on a
    16.384 s cycle of the game clock, `m_snTimeInMilliseconds & 0x3FFF`; created within 25 m of the camera). Same
    division at 0x246EB4 - riders slid against the steps the same way. Found by scanning the generated code for a
    max.s of the step against 1.0 followed by a div.s (`framerate_audit.py` covers the wheel only: `ferris`). The list:
    count 0x4CD2E8, records from `*(0x4CD2EC)`, 0x150 bytes each: path points +0x00 / +0x10 / +0x20 / +0x30, a matrix
    +0x40, active +0x90, reversed +0x94, step count +0x98 (31), segment ends +0x9C / +0xA0 (0.113 / 0.85), centre +0xB0,
    radius +0xC0, step objects from +0xC4. All 8 are in the mall interior around (406-422, 1052-1200, -198). After the
    patch a step's move speed at 1/144 is 1/30's (0, 0.0147, -0.0095 against 0, 0.0148, -0.0095).
  - **The follow cameras** (patched 2026-10-31, the same way; 12b): FUN_0029DAB0 (mode 4, on foot) and FUN_0029FAF0
    (mode 18 behind a vehicle, 22 behind a boat; CCam::Process's cases 3 / 0x11 / 0x15) turn beta toward where they
    want it by a per-frame amount (a share `min(speed x rate x step, 1)` of the gap, capped at rate x step), make that a
    speed with `/ max(step, 1.0)` (0x29EA50 / 0x2A0790), ease the heading speed +0x140 toward it (pow(k, step)) and add
    speed x step to beta. Above 50 fps the automatic turn ran step times too slow; the stick's term is added after the
    division and was right. Measured (`framerate_audit.py` carcam: the car's lag behind it after a left turn halving;
    footcam: the camera's turn rate while the player runs to its right): before 0.47 / 0.58 / 1.86 s and 96 / 82 / 35
    degrees a second at 1/30 / 60 / 144, after 0.50 / 0.48 / 0.48 s and 97 / 99 / 100. $f3 (the 1.0) is read again by
    the `min.s` two instructions on, so the 0.001 goes to $f5. On foot the controls follow the camera: after a turn the
    player lines up with it, so its own turn shows mainly while he runs sideways.
- **Physics read for the audit**: ped -> its vehicle at ped+0x450 (also +0x480 / +0x484; found by scanning the ped for
  the address of the car it was warped into); **CPhysical move speed (x, y, z) at +0x140** (units per 1/50 s, x 50 =
  m/s; z found at +0x148 mid-fall, y at +0x144 in a car driving north); written through a vector setter
  FUN_00356288 / FUN_003562c0 (write watch on +0x148: callers FUN_001f93b0, 00232de8, 001f25f0 (peds),
  00348128 / 00348538 / 00348628); FUN_00348098 = ApplyMoveSpeed (position += move speed * step). Terminal fall
  speed ~1.0 units (50 m/s) after 3.5 s. A new car (`CREATE_CAR`) faces north; its matrix can be poked (right
  +0x00, forward +0x10, up +0x20, position +0x30).
- **Frame counter readers** (`m_FrameCounter` 0x4CD124; the generated code has constant addresses folded, so a text
  search of generated/ee lists them - 52 functions; the time step 0x4CD110 has 93, the ms clock 0x4CD104 198):
  - work spread over frames, `(entity seed (+0x48 >> 54) + frame) & mask` or `frame & mask` with masks 1-0xFF:
    FUN_0011c958, 00138b68, 00140b28, 00186aa8, 001effb0, 0020db30, 00203240, 00238bb0, 00243730, 0025bba8,
    00267928, 00268048, 002c3e48, 0033d5a0, 00378dd8, 00421320 ... - run more often per second at higher rates;
    harmless where the work itself scales by the step;
  - blinking, `frame & 8 / 4 / 2` toggles: FUN_0031e3f8, 0031fce8, 00321500 (& 8), 003209d0, 00320f28 (& 4) -
    right after CHud::Draw (0x31c628), reVC's CHud flashing (a flashed item on `& 8`, health under 10 on `& 4`);
    001419d0, 0033dca0, 003f29d8 (& 2), 002af6e0 (& 8) elsewhere. They flashed twice as fast at 60 fps. **Fixed**
    for the 2D pass (radar, HUD, text: FUN_0021f348): above 30 fps it runs on a counter whose low 6 bits advance
    30 times a game second (from the game clock), put back as CTimer::Update starts (`vcs_framerate.cpp`
    twoDPass / timerUpdate) - the value stays within 63 of the real counter for anything else reading it then.
    The four outside the 2D pass are not covered yet;
  - timestamps (stored, compared with frame - 1: "seen last frame"): FUN_00383028 .. 003868c0, 003ac9c8 - harmless.
  - The four outside the 2D pass (identified 2026-11-14, below): FUN_001419d0 / 0033dca0 gate wheel spray / sand
    particles, 003f29d8 a hull splash, 002af6e0 the HUD bar flash's countdown.
  - **Emergency lights / siren horn-tap history** (2026-11-24, `gothamor#209`): `CPad::Update` (`0x002843D8`, single
    caller `CPad::UpdatePads` `0x00284390`) advances `m_nCurrentHornHistory` (`CPad+0xA2`, `0..7`) and stores
    `GetHorn` (`0x00285E08`) into `m_bHornHistory[8]` (`CPad+0x9A..0xA1`) once per frame (`CPad 0 = 0x005147A8`). Both
    `CAutomobile::ProcessControl` (`0x0013A0A0` at `0x13E5EC`) and `CBike::ProcessControl` (`0x00337208` at `0x33BF9C`)
    check `CVehicle::UsesSiren` (`0x003E9768`) and inspect three ring slots (`cur`, `(cur + 7) & 7`, `(cur + 1) & 7`):
    releasing within `< 7` frames (`hist[cur] == 0 && prev != 0 && old == 0`, ~233 ms at 30 fps) toggles bit `0x200000` at
    `veh+0x268` (`m_bSirenOrAlarm`), while holding `>= 7` frames (`cur != 0 && prev != 0 && old != 0`) sets `veh+0x2B4 = 1`
    for the continuous horn. Above 30 fps (e.g. 48.6 ms at 144 fps), quick taps exceeded 7 frames and failed to toggle
    the lights. `src/game/vcs_siren_timing.cpp` hooks `0x002843D8` and `CPad::Clear` (`0x00283788` at `ra == 0x002843BC`
    after `CPad::Update(pad0, 0)`) to pace `pad0+0x9A..0xA2` on `CTimer`'s unscaled ms clock (`0x00488280`, ~230 ms hold
    threshold; `VCS_SIREN_TIMING=0` = before).
- **Effects that run per frame** (survey 2026-11-14, after the motion blur's trails were found to be per frame (6g);
  `tools/eedecomp.py` of the readers of the frame counter, the step and the particle entry, decompiles in
  `build/analysis/decomp/particle_*.c` / `fx_*.c`; static unless said. x4.8 = 144 fps against the PS2's 30):
  - **Particles.** `FUN_001E9078` = CParticle::AddParticle (type a0, pos a1, dir a2, entity a3, size f12, colour t0,
    rot speed t1, rot t2, frame t3, lifespan on the stack; `FUN_001E9040` the overload without a colour; matches reVC
    line for line). Systems: pointer at `0x70F318`, 0x84 bytes each, 90 types in GAME.DAT's default order (SPARK 0 ...
    EXHAUST_FUMES 65, RUBBER_SMOKE 66 ... FLOOR_HIT 89). Pool: 750 x 0x50 at `0x4EFC30`, free list head `0x4CD318`,
    linked through **+0x48** (checked in the running game); a full pool makes AddParticle return 0. **CParticle::Update
    `FUN_001E9C90`** moves, drags and times them by the step / ms clock, but changes per frame: size += expansion (+0x30,
    0x1EA590), fade to black (+0x2C, 0x1EAC1C), **alpha -= fade (+0x2D, freed at 0: 0x1EAC64; read in the
    decompile)**, the animation frame counter (+0x3C) and rotation (+0x40 += +0x3E). So every type whose alpha runs out
    before its ms lifetime lives 1/4.8 as long (exhaust ~8 frames, rubber smoke 12, engine smoke ~18, car splash 20,
    flames 25-40). Most continuous emitters also spawn once a frame without the step: exhaust and tyre smoke / rim
    sparks / rain on the body (CAutomobile::PreRender `FUN_00141FE8`, bikes `FUN_0033F010` / `0033DCA0` / `0033D5A0`),
    wheel dirt and spray (`FUN_001419D0`, `frame & 1` / `& 2` gates), engine smoke (`FUN_00140B28`, health +0x27C <
    650), car fire (`FUN_0013A0A0`, < 250), rotor dust (`FUN_003EF3B8`), bow splashes (`FUN_003F29D8`), propeller
    (`FUN_0019FDA0`), screen rain (CWeather::AddRain `FUN_003E47B8`), insects (`FUN_003E5B20`, `frame % 10`), blood
    from a severed limb and rain on peds (CPed::PreRender `FUN_00200660`), swimming wake (`FUN_001F3390`), particle
    objects - fountains, hydrants, steam (`FUN_002294A8`, a skip counter in frames), explosions (CExplosion::Update
    `FUN_002E23A0`: bursts by a per-frame iteration counter, jets on a per-frame chance). Per-frame spawn with per-frame
    fade gives the same number on screen (measured: ~68 live at 30 and 144 fps next to a parked car) but trails and
    plumes 1/4.8 as long; **CFire::ProcessFire `FUN_002BDDC8` spawns on ms timers** (80 / 200 / 400 ms), so with the
    per-frame fade fires show ~1/4.8 as many flames. Shots, hits and crashes spawn per event: unchanged. Steam after
    rain counts 800 frames (`0x48A120`): 26.7 s becomes 5.6 s. **Fixed 2026-11-14** (`src/game/vcs_particle_timing.cpp`;
    PROGRESS.md has the numbers): before each Update the per-particle rates are scaled by step / (50/30), and the
    continuous emitters' calls pass at the PS2's rate. Measured with `VCS_PARTICLE_LOG=1` (calls per second by return
    address at 30 / 144 fps, then lifetimes by type), which also sorted the call sites: those that scaled with the frame
    rate are per frame; e.g. the rain-on-the-body site 0x143D94 (1070 / 4270 a second), CFire's 0x2BE65C / 0x2BE728 not
    (24 / 25-30: ms timers), CPed's splash-up 0x1FA5B8 not. AddParticle's callers that read the particle back (and so
    must not get 0 from a skipped call): 0x229BBC (CParticleObject stores it) and 0x33D9B8; the rest overwrite $v0 or
    call on before reading it (checked in the listing after each jal, build/analysis/particle_sites_v0.txt).
    **CExplosion::Update** (`FUN_002E23A0`; records of 0x50 bytes from `0x51E510`, the byte at +0x34 (`0x51E544`) both
    "active" and a step count, +1 a frame): a car explosion (type 1) bursts `(int)(steps x 0.55) x 30` flames a frame
    for steps 1-9, then 4 CARFLAME_SMOKE a frame (0x2E2EC8, throttled); burning cars (3-5) jet (AddJetExplosion
    `FUN_001EBD28`, 1 in 16 a frame, 0x2E2734, throttled) and smoke on odd steps (0x2E25FC / 0x2E268C, throttled).
    The burst by steps is left: the step count also gates coronas, lights and damage calls in the same function.
  - **Weather and sky** (CWeather::Update `FUN_003E3720`): a lightning burst starts on `(u16)rand() < 200` and ends on
    `(u8)rand() < 0x20`, both per frame (the flash toggle itself is on a 50 ms timer; `0x4CD2E0`, FUN_001A6310 lights the
    scene with it): bursts 4.8x as often and 1/4.8 as long. Sun glare `0x4CD434 *= 1 - (rand & 31) * 0.007` per frame.
    CClouds::Update `FUN_0018CD88`: the cloud rotation `0x4CD2B0` gets a per-frame wind term and `0x4CD2B4` a constant 18
    a frame besides its step term - clouds spin ~4.8x as fast. CRubbish::Update `FUN_0036AFD0` spawns newspapers on
    `frame & mask` (mask by wind): up to 4.8x as many.
  - **Camera shake** (CCamera::Process `FUN_00378DD8`, 0x37ACC0..0x37AD50): strength decays on the ms clock, but a new
    random offset every frame - the same amplitude, 4.8x the frequency (a buzz).
  - **2D / special FX** (CSpecialFX::Render2DFXs `FUN_001676C8`, in the 2D pass): the photo snapshot's counter
    `0x481CF4` +1 a frame (white fade frames 1-9, time scale `0x4CD168` held at 0 until frame 21: 69 ms / 0.15 s
    instead of 333 ms / 0.7 s); the video-cam overlay (`0x481CD4`) toggles its scanline offset `0x481D64` and re-rolls
    200 noise dashes every frame. The HUD bars' flash (`FUN_002AF6E0` state 4, set with count 40 by FUN_0031F3F0 for
    items 10 / 11) counts down on frames with `(frame & 8) == 0`: the 2D pass's 30 Hz counter keeps the blink's phase,
    not the countdown (~1 blink instead of 5 over 2.7 s).
  - **Peds fading out** (bFadeOut, 0x1F4CFC): alpha -= 8 a frame (0x1F4D10): 0.22 s instead of 1.07. **Melee swing
    streaks** (CMotionBlurStreaks::Update `FUN_00169F88`, from CSpecialFX::AddWeaponStreak `FUN_00166CE0`): a 4-slot
    position history shifted every frame - 1/4.8 as long.
  - **Fixed 2026-11-14** (weather, sky, shake, 2D FX, HUD bar, ped fade, streaks, rubbish, steam:
    `src/game/vcs_effects_timing.cpp`, PROGRESS.md has the numbers). A "PS2 frame tick" on the real-time clock
    **`0x488280`** (CTimer's unscaled ms, also running in slow motion and while the photo stops time - as the PS2's frames
    did) decides when what is stepped or re-rolled per frame takes effect; smooth motion is scaled by the frame's share.
    Found on the way:
    - **rand = `FUN_00408058`**: Park-Miller (seed `0x48A5B8` x 16807 mod 2^31 - 1, Schrage's method: q 127773, r 2836),
      a leaf; replaced by the same computation, which holds or vetoes values for chosen return addresses: lightning end
      0x3E3924 (`(u8) < 0x20`), start 0x3E39DC (`(u16) < 200`), sun glare 0x3E3F40, camera shake 0x37ACC8, the video
      overlay's dashes 0x167970 / 0x16798C, the rubbish pick 0x36B54C. (The lightning flash's toggle 0x3E39BC is on a
      50 ms timer.)
    - **Lightning state**: `0x4CD638` a burst is on, `0x4CD63C` the frame counter at its start, `0x4CD644` the last
      toggle (ms), `0x4CD640` the burst's length in frames (min 20), `0x4CD634` when the thunder plays (end + (20 - n) x
      150 ms; then FUN_002FA458 and the pad's rumble FUN_00283908 scale with n), `0x4CD2E0` the flash.
    - **CPed alpha**: FUN_0036ED68 = `lw $v0, 0x14($a0)` (the clump's alpha); CPed::ProcessControl reads it at 0x1F4CF4
      for the fade (+0x1C8's sign: out, -8 a frame, removed below 0 through vtable +0x54; else in, +16 to 255).
    - **Rubbish**: 32 sheets at `0x746D00`, 0x48 bytes each, +0x1C the state (1 lying ready, 2 blowing); visibility
      `0x4CD5B4` (0..255), `0x4CD5B0` set = fading out. **Video cam**: flag `0x481CD4` (u32), scanline phase `0x481D64`
      (byte; flipped once a frame in all: once, then 112 times in the loop). **Photo**: flag `0x481CF8`, counter
      `0x481CF4` (u32 each). **Steam after rain**: CWeather::AddRain counts `0x48A120` down from 800 after each
      FUN_003E4270 call while `0x48A0F0` is set.
  - **Phase 3, fixed 2026-11-14** (`vcs_effects_timing.cpp` 11-12):
    - **CExplosion::Update** (`FUN_002E23A0`, from FUN_002C0D88 = CExplosion::Update then CProjectileInfo::Update
      `FUN_00181208` then FUN_003C1348; 48 records of 0x50 from `0x51E510`: +0x00 type, +0x10 position, +0x20 radius
      (+= step x +0x24), +0x28 creator, +0x2C the vehicle (burning cars), +0x30 end (ms), +0x34 a byte that is both
      "active" and the step count (+1 a frame, 0 at the end), +0x3C a start delay (ms; TriggerExplosion `FUN_00192760`
      at 0x2E249C when it passes), +0x40 power, +0x44 the ground z). The molotov (type 1) calls FUN_00196B38 /
      00196EC8 / 00197068 every frame (reVC's SetPedsOnFire / SetCarsOnFire / SetWorldOnFire: idempotent), bursts FLAME
      `(int)(step x 0.55) x 30` a frame for steps 1-9 (0x2E2D98), 9 more and a second TriggerExplosion at step 7
      (0x2E2FEC, 0x2E3018); types 10 / 11 burst EXPLOSION_LARGE for steps 1-4 (0x2E332C); coronas (FUN_0027DD80) and a
      point light (FUN_0040E1D0) alternate on `frame & 1`. **The step byte wrapped**: at 144 fps a 1.5 s explosion
      counted 157 steps on average and the ones past 255 ended there - measured 1.1 s against 1.55 s at 30 fps.
    - **The banknote spray**: `FUN_0032FD78` animates up to 50 notes (0x90 bytes each; their age counts the step, but
      speed x 0.714, -0.03 z, position and spin a frame, a 1-in-60 flutter rolled a frame) of the "dollar" effect at
      `0x488784` (created by FUN_0032F528, freed by FUN_0032F568), thrown by the script command handler `FUN_0011D488`;
      run from CSpecialFX::Update `FUN_00167610` (then FUN_00169CC0, 00168F70, 00169140). Not triggered in a run.
    - **Harmless**: `FUN_002ED8E8` (from CPlayerPed::ProcessControl) rebuilds the player's lists of nearby peds /
      vehicles / objects (radii 40 / 80 / 20 m, `FUN_002EC8F8`) one a frame on `frame % 6 == 0` - fresher lists above
      30 fps. `FUN_002CB7C0` is the hit-scan shot (light, bullet trace, then FUN_002CFEA8 on `frame & 3 == 0`): per
      shot. CAutomobile::PreRender's `frame & 1` reads alternate exhaust puffs between the pipes (spawns throttled).
      The functions that read the frame counter and register coronas or lights are only these three and the explosion:
      no neon / traffic light counts frames (both are on the ms clock), and no separate explosion screen flash was found
      - the flash is the explosion's coronas and light.
  - **Rain** (2026-11-14; `build/analysis/decomp/rain.c`, `fx_weather.c`; checked in the running game with
    `build/analysis/rain_probe.py`):
    - **The amount**: CWeather::Rain `0x4CD144` is set by CWeather::Update (`FUN_003E3720`) with no ramp: 0.5 while the
      new weather `0x4CD2A0` is rainy (2) or hurricane (5), else 0 (old weather `0x4CD29E`, interpolation `0x4CD2F0`;
      the `(ms >> 14) & 1` terms there are all raised to 0.5 - measured: 0.5 for the whole of a rainy run).
    - **CWeather::AddRain** `FUN_003E47B8` (from Update): steam after rain, RAINDROP_2D (85) drops on the screen
      (`(int)(Rain x 5)` x 3 a frame), skipped while paused (`FUN_0040D478` / `0040D490`: bit 3 of `0x4CD680` /
      `0x4CD684`); when a check through the camera (`FUN_00377468(0x6F44D0)`, `FUN_0024A2D0`, `FUN_003EA5D0`; not
      read further) says no, it clears type 85 instead (`FUN_001EBC98`).
    - **CWeather::RenderRainStreaks** `FUN_003E52C8` (the falling rain; `FUN_003E4BD0` adds one streak's 5 vertices
      / 12 indices to the Im3D buffer at `0x709650` / `0x70C650`, counts `0x70CE54` / `0x70CE50`, then
      RwIm3DTransform `FUN_002FBFA8` + RenderIndexedPrimitive(3, ...) `FUN_002FC2E8`, raster `*0x4FE7B8`). Skipped while
      paused (as AddRain, and m_CodePause `0x4CD11C`), with the time cycle's (`*0x486838`) `+0x3378` > 0, or camera
      `0x6F4DEC` > 1.75 (0 in the open; both 0 in a rainy run). 35 slots
      of 0x1C at `0x711740` (position, direction, start ms as a u32 at +0x18; 0 = free). A free slot starts on
      `(rand & 0xF00) == 0` (rand's return 0x3E577C) at camera position (`0x6F4500`) + 6 x camera forward (`0x6F44E0`)
      + 8 m up, direction (0, 0, -12) per 1024 ms, led by FindPlayerSpeed (`FUN_0024A238`: the player's or his
      vehicle's +0x140, per step) x 54 - in a cutscene (`*0x48F820` +0x1C) by the camera's move since `0x6F4CE0` x 20
      instead (per frame: 1/4.8 the lead at 144 fps; left), +-5 m random in x and y. A streak then stays where it started in the
      world and falls; age = (ms - start) / 1024: fades in to 0.3, out from 3.7, freed at 4. Brightness `(int)(Rain x
      255) / 64 x (64 - time cycle +0x336C)` / 4, x 3.5 as alpha. Each streak is a **diamond-shaped sheet facing the
      camera**: centre, +-11 m along the fall direction tilted 0.1 toward the camera, +-9 m sideways (perpendicular to
      camera -> streak in the ground plane), so one fills the view from 6 m; its texture repeats 10 x 18 times across it,
      halved between 8 and 16 m away. UV offsets `0x711710` / `14` / `18` are only zeroed while paused (no other
      writer found). So it is world-fixed rain on a screen-filling billboard: it turns with the camera, its texture
      rescales as the camera nears or leaves it, and turning the camera away leaves the slots in use behind it until
      they expire - all the PS2's own. A sheet is at the camera's height for ~1.5 s of its 4 s (8 m up, -12 m/s),
      then under the ground.
    - **Pulsing / disappearing rain streaks (`willzmkv#100`, fixed 2026-11-25)**: confirmed against the reporter's
      1080p60 clip (`~61-69 fps`, Fort Baxter, v1.0.06) and Ghidra decompilation (`FUN_003E52C8`, `FUN_003E4BD0`,
      `FUN_001EAD88`, `FUN_003E47B8`):
      - **No UV scroll instruction:** raster `*0x4FE7B8` is used only in `FUN_003E52C8` -> `FUN_003E4BD0` (static
        billboard quad UVs `[0..scaleX, 0..scaleY]`; `0x711710/14/18` only ever written `0.0`), and `*0x4FE7BC`
        (`RAINDROP_2D`) only in `CParticle::Render` (`FUN_001EAD88`, static screen sprites).
      - **Root cause:** `FUN_003E52C8` sets additive blending `(8, 2), (9, 2)` and steps 35 slots for `4096 ms`
        (`vz = -12`, ~1.5 s near camera then ~2.6 s underground). Even with `kRainSpawn` (`0x3E577C`) gated to 30 Hz PS2
        ticks, `p = 1/16` per tick (`~0.5 s` mean delay) fills nearly all 35 empty slots in a tight ~1 s wave whenever
        rain starts or resumes after a >4 s pause/interior/cutscene. All ~34 streaks plunge past the camera together
        as a bright additive white sheet, vanish underground (`near = 0..2`) for ~2.5 s, and repeat with a ~4.5 s period
        for >30 s even at 30 Hz (`STEP 30`: `0..34`, `sd=10.2`; `STEP 100`: `0..34`, `sd=10.6`, `le2=13/66`).
      - **Fix:** `vcs_effects_timing.cpp` 13 hooks `kRenderRainStreaks` (`0x003E52C8u`, `renderRainStreaks`, disabled via
        `VCS_RAIN_STAGGER=0` or `VCS_EFFECTS_TIMING=0`) to balance newly spawned and synchronized excess slots across
        eight `512 ms` phase bins over the `4096 ms` cycle (`startMs != 0`). Measured across `30 / 100 / 144` steps/s,
        dry->rain recovery, and Hurricane (Vulkan): `mean ~12` near-camera streaks, `sd 1.3-1.9`, `min 7-10`,
        `max 15-17`, `le2 = 0`, `ge25 = 0`.
    - **HUD flash & radio logo counters** (`gothamor#180`, fixed 2026-11-24, `vcs_effects_timing.cpp` 13):
      - `FUN_0018BBE0` (called from `0x21F730`, followed unconditionally by `FUN_00104AF8` at `0x21F74C`) ticks 1-per-frame byte/word counters: `0x486162` (settle `10->0`), `obj+0x5F0` (delay `1->0`), `0x486161` (fade `5->0`), and `0x486160` (show `60->0`), resetting to `(0, 5, 10)` whenever `FUN_0031C310(*(0x48F374))` (`uiObj+0x2A78 != 0`, e.g. a help box) is active. Held off 30 Hz PS2 ticks (`!c.tick`), skipping restore if `uiObj+0x2A78 != 0`.
      - `FUN_0031E3F8` (followed unconditionally by `FUN_0031FDF0` at `0x31C7A4`) decrements `0x488640` (`50->0`, breath/armour flash) and `FUN_0031FFF0` (followed unconditionally by `FUN_00320710` at `0x31C7C8`) decrements `0x488654` (`100->0`, HUD value-change flash). Both held off 30 Hz PS2 ticks (`!c.tick`).
    - **Cutscene end fade-out & high-FPS step floor** (`gothamor#180`, 2026-11-24): `CutsceneMgr::Update` (`FUN_00428470` at `0x428914`) calls `FUN_0030C984` (`cvt.w.s` -> truncating `ps2FpuCvtWS`) on `ms_fTimeStep * 20.0f` when `mgr+0x34 == 2 && mgr+0x9C != 0`, subtracting the truncated int from `mgr+0x98` (1000 ms fade-out). `vcs_effects_timing.cpp` carries any fractional remainder when `step < 50/30`; `vcs_framerate.cpp`'s `timerEnsure` lowers the step floor from `50/240` (`0.208333f`) to `0.001f` (matching `overrides.toml`; `VCS_EXACT_STEP=0` restores `50/240`) so cutscenes above 240 fps advance at exact real time instead of clamping.
  - **Fine** (time-based): the Purple Haze drift (`0x481CE0` / `E4` are sin / cos of the ms clock, FUN_001676C8),
    coronas (CCoronas::Update `FUN_0027C308`, CRegisteredCorona::Update `FUN_0027BFF8`: step-scaled; only a 3-frame
    snap after the look direction changes), the sun and moon, camera and music fades (`FUN_0037B620` / `0037B778`), bullet
    traces, wind gusts, the rainbow, the time-cycle recompute every 16 frames. **Unused in VCS**: CMBlur's screen FX
    (OverlayRenderFx `FUN_001AC1F8`: its list is filled only by `FUN_001AD2F8`, which nothing calls - no heat haze or
    screen drops) and the drunk blur (+0x10 has no writer found). The renderer's own effects (bloom, the 512-wide smear -
    its warp is the same every frame, checked in the vertex log -, the reflection map) carry nothing from frame to frame.
  - **Open**: the rocket trail (AddParticlesAlongLine: spacing or one a frame), which vehicles `FUN_003621F8` /
    `00399FA0` are, the exhaust threshold `0x481A44`. (Lights, explosion flashes, `FUN_002ED8E8` and `FUN_0032FD78`:
    phase 3, above.)
- **Mission scripts that count per frame**: a meter changed by a fixed amount each `WAIT 0` pass (PHI_A2's heat bar,
  eleven more missions) moved with the frame rate - section 11f.
- **Emulated time and the VBlank chain** (found when independent timing first ran at 5 fps): VBlank events are chained
  in EE cycles (+1/60 s each) and each is also held to its host-clock moment. An EE clock moved past the chain makes
  every following VBlank due at once by cycles, and the EE is held at each until its real-time moment - the game
  crawls. Topping the clock up must therefore aim at the chain's real-time position, not at elapsed host time.
- **60 fps, original timing** (`src/game/vcs_framerate.cpp`): the VBlank-counting callback adds 2 instead of 1, so the limiter lets a
  frame through after one VBlank. Measured outside the barracks (2026-10-23, i7-7700K): 31-37 fps - a gameplay
  frame costs ~27 ms on the game thread (game code 19-24 ms, render submission ~8 ms), more than 1/60 s; the
  emulated VBlank keeps real-time pace only while the game thread keeps up (events need both the EE cycle and the
  host deadline). A steady 60 needs ~40% less game-thread time per frame (milestone 7).
- **What the game watches of the GS / VIF1** (counted by the render worker's fences, `PS2X_RENDER_THREAD_LOG=1`,
  2026-10-23): in gameplay the GS privileged CSR / SIGLBLID ~5 reads a frame (300/s at 60 fps); GIF and VIF1
  registers only a few times at boot; never VU1 memory or the VIF1 / GIF FIFOs. The work it hands over is ~3 items a
  frame: the frame's VIF1 display list (one chain, FUN_00272268 above), one or two GIF chains (texture uploads), then
  the VBlank. It never enables the VU1 D / T stop bits (FBRST). So the GS and VU1 can run behind the game thread
  as long as the CSR reads see the finished work (runtime/ps2_render_worker.h).

## 5. Camera, projection and widescreen

Found in the widescreen spike (SETTINGS_MENU_WIDESCREEN.md), by forcing the preference and logging
the globals each frame:

| What | Where | Notes |
|---|---|---|
| FOV global | `0x487484` (float, degrees) | written by `FUN_002653e0` (a `CDraw::SetFOV`); 45 in the frontend, 120 in the flyover, 70 in game |
| Aspect global | `0x487488` (float) | written only by `FUN_002653f0` (`CDraw::CalculateAspectRatio`) |
| Aspect choice | `FUN_002653f0` | widescreen preference on: 16/9, or 5/3 when `[0x6f4d14]` is set; off: 4/3, or 1.25 when set (re3's `CDraw::CalculateAspectRatio`). `[0x6f4d14]` = `TheCamera (0x6F44D0) + 0x844`, m_WideScreenOn: set by cutscenes and SWITCH_WIDESCREEN (5a), not a PAL flag. An earlier note here, "0 in the frontend and 1 in game", was read during the opening cutscene |
| Widescreen preference | `*(int *)(*(0x48F3D0) + 0x30)` | getter `FUN_002af658` (`lw v0, 0x30(a0)`), setter `FUN_002af660` (`sw a1, 0x30(a0)`); the object at `[0x48F3D0]` (the menu's prefs) is created by `FUN_00470fa8`. Everything it changes: 5a |
| View window | `FUN_001ab9e0(camera a0, raster rect a1, tan f12, aspect f13)` | x = tan(FOV/2), y = x / aspect, raster 640x448 (null rect), then `FUN_0018f2d8` = RwCameraSetViewWindow. Called each frame at `0x21cdd4` with the aspect global. The call at `0x21f9c8` with a fixed 16/9 is in `FUN_0021f950` (AppEventHandler, case 0 of the table at 0x4AC7A0 = rsCAMERASIZE, from RenderWare's event dispatcher `FUN_002d78e0`): a resize-time default the per-frame call replaces, not a cutscene camera |

- The game's own widescreen is **Vert-**: same horizontal view, vertical view cut, for a TV that
  stretches the anamorphic picture. The HUD does not change with it (the radar keeps its shape); the
  preference's 106 readers are mostly 3D-projected sprites (e.g. `0x1147e0`: a size without the 4/3
  factor).
- RenderWare derives the frustum (EE culling) and the VU matrices from the view window, so widening
  it (our Hor+, `vcs_display.cpp`) widens 3D, sector culling and both renderers at once.
- **Entity culling does not follow the view window** (found 2026-10-27, the user's "models at the screen edges are
  culled as if the screen were 4:3"). `CCamera::IsSphereVisible` = `FUN_003816F8(cam, centre, camera matrix, radius)`
  transforms the centre to camera space (x right, y forward, z up) and tests it against near / far (`0x4CD130` /
  `0x4CD12C`) and four camera-space plane normals in the camera object: right `cam+0xB60` = (cos h, -sin h, 0),
  left `+0xB70` = (-cos h, -sin h, 0), bottom `+0xB80` / top `+0xB90` = (0, -sin v, -+cos v); culled when
  dot > radius. They are built in `FUN_0037b2c8` (called from `FUN_00378dd8`, the camera update) from the FOV global
  alone: h = FOV x pi / 360 (`0x3C0EF921`), v = 0.7 x h (`0x3F333333`) - never from the aspect or the view window.
  Found by grepping the generated code for stores to `0xB60(` (one writer) and loads of the FOV global `0x487484`
  (13 readers; the others are a FOV < 60 branch in the sector draw `0x240ff4`, LOD / sprite scales 70 / FOV). With
  the view window widened the planes still cut at the 4:3 edge (tan h = 0.700 vs 0.934 at 16:9): buildings, peds and
  cars in the outer eighths of a 16:9 picture were not drawn, and the car / ped spawners (which also ask
  IsSphereVisible) treated those parts as off screen. Fix: `vcs_display.cpp` wraps FUN_003816F8 and, before it runs,
  widens side planes the game has rebuilt to the Hor+ edge (normal (a, r b) normalised); the vertical planes stay
  (Hor+ keeps the vertical view). No other reader of those planes (the writes are only in FUN_0037b2c8, the reads
  only in FUN_003816F8). Regression check: `tools/regress.py` step "widecull" (the planes' edge equals the view
  window's x at `0x742AC0`, which holds (tan(FOV / 2) x r, aspect x r, near 0.3, far 2000)).
- The sector test (6b) builds its clip planes in `FUN_002F7620` from that `0x742AC0` view window, so it was already
  wide: its side planes at 16:9 are (-+0.73095, -0.68243), the same 43.0 degrees as the widened entity planes.
- `FUN_0039fc48` (3D point to screen for sprites: coronas, light glows) only rejects by near / far; it sizes the
  sprite with the aspect global (`0x39fd2c`: 448 / z x 1.4286 / aspect), which Hor+ leaves at the game's 4:3 value.

### 5a. The game's own widescreen option, all of it (2026-11-06)

Reported by the user: with the pause menu's Display > Widescreen on, cutscenes lose their black bars. Found by reading
every call of the getter `FUN_002af658` in the generated code (`jal func_2AF658`, encoding `0x0C0ABD96`: ~100 calls in
35 functions; each one's a0 checked to be the prefs object, loaded with `lw a0, -0xC30(lui 0x49)` = `0x48F3D0`) and the
setter's callers. Coordinates are the 2D pass's 480x272 units. With the preference on (1):

| Effect | Where | Detail |
|---|---|---|
| 3D aspect | `FUN_002653f0` | 16/9 instead of 4/3 (5/3 instead of 1.25 while m_WideScreenOn): Vert-, the FOV global unchanged |
| **No cutscene letterbox** | `FUN_002804c8(cutscene manager)` | from the 2D pass `FUN_0021f348` at 0x21f404 only. While the manager `*0x48F820` +0x34 != 0 (1 at load `0x427120`, 2 when loaded `0x427600` - HAS_CUTSCENE_LOADED tests 2 -, 0 at CLEAR_CUTSCENE `0x427a8c`) **and the preference is 0** it fills two black rects (`FUN_002bf1d8` rect, `FUN_003287d8` colour 0,0,0,255, `FUN_003e0b10` fill): 0..34 and 238..272 (12.5% each: a 16:9 picture on a 4:3 screen). Fixed size, nothing else drawn |
| HUD squeezed for a stretching TV | `FUN_0031db20` health, `FUN_0031e3f8` armour, `FUN_0031e168` / `FUN_002af7c8` meters, `FUN_0031eb18` money, `FUN_0031ed10` clock, `FUN_0031ef08` digit glyphs, `FUN_0031fdf0` stars, `FUN_0031f478` weapon icon, `FUN_0031f270` radar width, `FUN_003209d0` / `FUN_00320c08` / `FUN_00320f28` counters and timer, `FUN_00321cf8` help box, `FUN_00322c08` pager, `FUN_00323018` scope / binocular / camera overlays, `FUN_00319058` free-aim circle | widths x0.75 (radar 64 -> 48, help box 220 -> 165, pager 128 -> 96, the overlays about x 240) or about x0.8 (bars 0.85 -> 0.68 of their length, glyphs 11 -> 9 with advance 9 -> 7, stars 13.5 -> 11, weapon icon 54 -> 45.5); the right-side HUD moved 10-15 units right (health / armour 360 -> 375, money / clock 373 -> 386), the weapon icon's right edge 470 -> 465. Heights never change, nothing is hidden |
| Text | `FUN_00262580` | the font's horizontal scale 0.75 (else 1.0), used by glyph placement `FUN_00261600` and the string widths `FUN_002625f0` / `FUN_00262818`: all text 3/4 wide |
| Pause map and radar blips | `FUN_00114758` / `FUN_00114978` (map <-> screen, x factor 1 instead of 4/3), `FUN_0026ba60` (map background), `FUN_00118360` (26 calls: the map's markers, offsets 3/4), `FUN_00115788` (blips, also on the HUD radar) | 3/4 wide |
| Menu layouts | `FUN_003b58d8` (index + 6), `FUN_003b5a48` (name + `"_WIDE"`, string 0x4BC970), `FUN_003b85f8` (the page's layout through `FUN_003b7898`) | the `*W.PSP` / `_WIDE` page layouts (CONTROLS_PAGE_WIDE) |
| Scope / camera mask | `FUN_0021f348` (0x21f69c) | with the HUD's +0x2C28 (SET_BINOCULARS_MODE 0x049C) or a sniper / camera weapon: side bars 70 units instead of 30 (top / bottom 0..40, 232..272 either way) |
| Saved | `FUN_003ac9c8` (save, block +0x80; +0x84 music, +0x88 effects, +0x6D subtitles) / `FUN_003acef0` (load: setter at 0x3ad0f8) | a save carries it; boot sets 0 (`FUN_0021c980`, 0x21ca34, with subtitles +0xC) |
| Dead reads | `FUN_0029c280` / `FUN_0029dab0` / `FUN_0029faf0` (camera modes), `FUN_00371a98` | the result is overwritten at once (re3's `ViewPlaneWidth` with the test compiled away) |

- The pause menu's option is **id 14**: `FUN_002ae958` (value -> text, table 0x4B1FF0) and `FUN_002aef38` (set; table
  0x4B2040, case 14 at 0x2af068: the setter with value != 0, then `FUN_00471400` -> `FUN_003b85a0` -> `FUN_003b85f8`
  to lay the page out again), from the menu widgets `FUN_004109d8` (set) / `FUN_00410a40` (get), option id at widget
  +0x2C. The row is `wide_scr_MI` on DISPLAY_PAGE (6m).
- **SWITCH_WIDESCREEN is opcode 0x01AE** in VCS (handler `FUN_001e2f88`, table 0x4BEAF0): non-zero -> SetWideScreenOn
  `FUN_0037c7b8` (`TheCamera+0x844` = 1, the HUD's +0x242C = 0); 0 -> `TheCamera+0xB05` = 1 and SetWideScreenOff
  `FUN_0037c800` (+0x8BC = +0x844, the HUD's +0x242C = 1). StartCutscene `FUN_00428170` calls SetWideScreenOn, the
  cutscene's delete `FUN_00427820` SetWideScreenOff (0x427a78). SET_DISPLAY_WIDESCREEN_MODE (0x049D) only sets the
  HUD's +0x2C30.
- **The camera's own borders are dead**: DrawBordersForWideScreen `FUN_00376ca0` (from 0x21f3e0 when +0x844 is set)
  draws 0..pct x 1.36 and 272 - pct x 1.36..272 with pct = `TheCamera+0x824`, but ProcessWideScreenOn `FUN_0037bef0`
  (camera update, 0x378f08) only ever stores 0 there and nothing else writes it. So scripted SWITCH_WIDESCREEN outside a
  `.CUT` cutscene shows no bars; the cutscene bars are `FUN_002804c8`'s alone. (Read from the code; in mission 50's
  opening cutscene, skipping `FUN_002804c8` leaves no black at the top or bottom, so no other bars are drawn there.)
- Cutscene subtitles (`FUN_0031ca80`, y 217 in 24..456) do not read the preference.

Handling (`src/game/vcs_display.cpp`, the user's decision 2026-11-06, DECISIONS.md): the preference is the PS2's
answer to a TV that stretches the picture; on a PC each of its effects but the bars fights the Hor+ view and the
renderer's HUD squeeze, so it is **kept at 0** - the setter is hooked (a save's 1 is dropped: `[display] the game sets
its widescreen preference 1 (ra=0x3ad100): kept at 0`), the frame kick puts 0 back after a direct write, and the
pause menu's row is hidden (6m). The bars are the setting Display > **Cutscene black bars** (default On; always on
at 4:3, where they are the original picture): off, the whole of `FUN_002804c8` is skipped. `VCS_WIDESCREEN=1` forces the PS2's mode, `=game` leaves the preference to the game
(both show the row again). Regression check: `tools/regress.py` step "widepref".

## 6. Renderer

### 6a. Frame structure

- One VIF1 DMA chain per frame, kicked at `0x27245C` (D1_CHCR = 0x145, chain + TTE); TADR alternates
  between static root lists `0x480D20` / `0x480DE0`. The kick: the flip `FUN_003706c8` -> `FUN_002721f8` (the chain
  pointer at `0x510438`, cleared after) -> `FUN_002723E8(channel, tadr, chcr regs)`, the DMA library's start (clears
  the channel's D_STAT bit, writes TADR / QWC, then CHCR). There is no wait for VIF1 to finish before the next frame
  rewrites what the chain reads: `FUN_00272480(channel, timeout)` (the DMA sync) is called only from `FUN_003177e0`,
  `FUN_00317930`, `FUN_00317b50`. (2026-10-25, from the recompiled code's disassembly comments: the callers of
  `func_2723E8` / `func_272480`; Ghidra was not available.) Full frames are 7-14k tags (CALL / RET per
  model) - more than the runtime's original 4096-tag guard.
- Models are prebuilt packets in the model heap, entered with CALL tags and ended by RET; CALL tags
  are written by the RSL draw functions (6i; `FUN_003298D8`, named here before, builds texture uploads). VU1 microcode sits inside
  `.text` and is uploaded each frame by REF tags with `MPG` VIFcodes (`0x2AC130`, `0x2F13D0`,
  `0x368730`, ...).
- VIF1 payloads come from packet buffers (`0x500000-0x6FFFFF`) and the model heap
  (`0x1200000-0x17FFFFF`). DMA packet buffer `0x520F90`: two halves of 0xE6670 bytes;
  `FUN_00476770` returns the bytes used; draw code skips work when < 0x12C00 are left (peak ~400 KB).
- Z buffer: Z24 640x448 at ZBP 280, cleared each frame by 40 column strips (640x224 CT32 in total)
  drawn at FBP 280, whose own Z write goes to ZBP 350 (the second half).
- Display: PMODE 0x8027 = both circuits on the same buffer one line apart, blended (anti-flicker);
  DISPFB FBP 0, FBW 10 (640), DBY 2 / 1; 640x445 shown.
- **The flip (FUN_003706c8) reads GS CSR** at `0x370714` (`ld $v1, 0($a0)`, $a0 = 0x12001000) and keeps only the
  FIELD bit: `dsrl $v1, 13` then `andi $s4, $v1, 1` in the next branch's delay slot; $v1 is overwritten right after.
  It is the game's only CSR read per frame (2026-10-25, a game-thread profile with call stacks: the runtime's CSR
  fence - waiting for the render worker to finish all queued GS work, for SIGNAL / FINISH - was ~25% of the game
  thread uncapped). FIELD is set at VBlank by the EE scheduler, so that read skips the fence
  (`PS2Runtime::addCsrReadWithoutFence`, src/game/vcs_display.cpp; `VCS_CSR_FENCE=1` = as before).
- **No per-frame `VIF1_STAT` / `GIF_STAT` RW poll loop (`PS2X_IO_FENCE_LOG=1`, `2026-12-14`)**: unlike SA's
  `rwDmaQueue`, VCS's `FUN_002723e8` starts channel D1 (`0x10009000`) directly without polling `VIF1_STAT` / `GIF_STAT`
  per frame (`PS2X_RENDER_THREAD_LOG=1` measured `0` gameplay `gif-reg`/`vif1-reg` fences over `5545` cruise frames in
  Little Havana). The only `VIF1_STAT`/`GIF_STAT`/`GIF_CTRL` accesses in `SLUS-21590` sit in `sceGsResetPath`
  (`FUN_00447548`: writes `VIF1_FBRST` `0x10003C10` at `0x00447558`, `VIF1_ERR` `0x10003C20` at `0x00447564`, and
  `GIF_CTRL` `0x10003000` at `0x004475DC`, called with `ra=0x0040D800` / `0x003705A4`) and `sceGsSyncPath` (`FUN_004475e8`:
  reads `VIF1_STAT` `0x10003C00` at `0x00447620` & `3` and `GIF_STAT` `0x10003020` at `0x0044764C` & `0xC00`, called from
  `FUN_003e2ce8` at `0x003E2E78`/`0x003E2F40`/`0x003E2F58` (`ra=0x003E2E80`/`0x003E2F48`/`0x003E2F60`) and `FUN_003e3318`). `src/game/vcs_overrides.cpp` registers
  `addIoReadAtPc` for `0x00447620` and `0x0044764C` returning `0u` (`VCS_DMA_POLL_FENCE=1` restores original fences;
  `sceGsResetPath` writes remain synchronous).
- **Scratchpad**: the per-frame render state lives at `0x70002020+` (e.g. FUN_002b8ed0, the busiest draw function,
  stores ~10 words there per call through `$s0 = 0x70002020`). The recompiler resolves those addresses as constants;
  the runtime's Load / Store for them are inline since 2026-10-25 (they were out-of-line calls taking a mutex).

### 6b. World and culling

- World sectors: `FUN_0023E748(level, pass)` (3 passes per frame; takes a lock, scrolls water UVs at
  level+0x5D0/0x5D4) walks the sector slots at level+0x248.., and per entry calls `FUN_00240ED8`,
  which culls with `FUN_002F7528` = unit box transformed by the sector matrix, tested by a VU0
  microprogram (CMSAR0 0x19F, VI15 = 0xDC) via `FUN_0030C8D4`; 0 = culled, 1 = inside, 2 = partly.
  Visible sectors go to `FUN_002409C8`.
- Entities: `CCamera::IsSphereVisible` = `FUN_003816F8` (VU0 macro transform of the centre by the
  camera matrix, near / far at `0x4CD130` / `0x4CD12C`, planes at cam+0xB60).
- Level object `0x750340` (pointer at `0x48F4F8`). The world is a hex grid of cells (125 x 108.25
  units, odd rows offset by half a cell; origin = ((x + 0.5 - (y & 1) / 2) * 125 - 2400,
  (y + 0.5) * 108.25 - 2000), `FUN_00241F00`). Cell slots at `0x75036C` (+0xA0 each): grid x / y at
  +8 / +0xC, loaded flag +0x18, draw lists via +0x20. `level+0x248` = current cell, `+0x250` = next;
  `FUN_0023C820` (per frame) follows TheCamera (`0x6F44D0`, position at +0x30) and `FUN_0023D740`
  swaps them. Each cell streams ~0.3-0.5 MB of MAINLA.IMG in 6 pieces into `0xCB7A80..0x112A660`.
  Fort Baxter is around cells (5..7, 16..18).
- In-world draws are mostly MODULATE + alpha test GREATER 8, fogged, vertex colours from V4-5
  unpacks.
- **Levels**: the world is three levels, each a `WRLD` image (`.LVZ`) plus an archive (`.IMG`): 1 = BEACH (east
  island), 2 = MAINLA (mainland: Little Havana, Little Haiti, Downtown, the airport, Fort Baxter), 3 = MALL. The
  executable names them with the developers' paths (`cdrom0:/RUNDATA/BEACH.LVZ`... table at `0x4ADAE0`, resolved
  through the disc index). Only one level's WRLD is in memory. `FUN_0023baf0(level, newLevel, ...)` switches;
  `FUN_0023c188(level, camera position)` (per frame) calls it when the wanted level - global `0x4CD118`, set from
  the player's zone - differs from the loaded one (`level + 0x18`). Teleporting across islands switches levels by
  itself within half a second (rig `level_test`, 2026-10-23).
- The cell the streaming focuses on is computed from the camera position in `FUN_0023c188` with float maths and
  `cvt.w.s` (float -> int). The EE FPU's `cvt.w.s` truncates; the runtime rounded to nearest, so at places the
  game picked a neighbouring hex cell 100+ units away (camera (-675, 1172) -> cell (14, 30), centre
  (-587.5, 1301.6), instead of (13/14, 29)) and streamed that cell's geometry and collision: nothing drawn or solid
  under the player, who fell through the world (the user's falling-through report; `VCS_TRACE_CELL=1` shows the
  focus).

### 6c. VU microcode

- `.vutext` holds four small VIF `MPG` packets (DVP overlays: `0x48055C` -> VU 0x000, 245 pairs;
  `0x4810EC` -> 0x400, 4; `0x48146C` -> 0x000, 24; `0x48176C` -> 0x200, 20). They are **VU0**
  helpers: program 0 (0x000..0x7A8; identical in VU0 code memory during play) holds **0x020 = segment vs
  triangle** and **0x3A0 = sphere vs triangle** (with the nearest-point-on-segment subroutine at 0x228, called with
  `BAL vi15`); they were ~22% of the EE thread interpreted (2026-10-23, `PS2X_TRACE_VU0`) and are native now
  (`src/game/vcs_vu0_native.cpp`, checked bit-exact with `PS2X_VU0_VERIFY=1` over 4.7M runs while driving). Inputs:
  vf17 (12.4 / 7-bit fixed point: normal or segment), vf14..16 the triangle (7-bit fixed point), vf12 / vf13 the
  sphere or segment; out vi1 = hit, vf1 contact point, vf2 / vf3 direction and depth. Program 0 has E-bit exits at 0x000 / 0x010, converts fixed point with `ITOF0` /
  `MULi 1/128`, builds edge vectors and runs `CLIP` / `FMAND` / `FCAND` / `DIV` - most likely
  collision (line / sphere vs triangle). Found by disassembling with hctp-recomp's `vu1dis.py`.
- **The other VU0 programs while driving** (2026-10-24, `PS2X_TRACE_VU0=1` per 5 s; code dumped with
  `PS2X_VU0_DUMP=0c10`, disassembled with `tools/vudis.py`; all native now, `PS2X_VU0_VERIFY=1` 0 differ): 0x0CF8
  sector box vs three plane sets (~240k calls), 0x0EB8 three 4x4 matrix products (~220k), 0x03A0 / 0x0020 above,
  **0x0C10 sphere vs three plane sets** (19k calls, 190 ms interpreted - 10 us a call: vf1 = centre + radius in w,
  matrices at vi15+24, vf31 = (1,1,1,1); vi1 / vi2 = per set the MAC sign flags of radius - distance /
  distance + radius, read by FMAND 4 pairs after the FMAC), **0x0068** = the segment-vs-triangle program entered after
  its fixed-point conversion (5.8k, 60 ms), **0x0E98** = the 0x0EB8 loop on the matrices at vi15 into vi15+12 (2.9k,
  25 ms), **0x0E30** = vf1..vf12 stored to vi15+0..11, the last in the E bit's delay slot (2.9k, 8 ms). Together the
  four were ~5% of the game thread while driving. 0x0CF8 / 0x0C10 are called through `FUN_0030C8D4` / `FUN_0030C8A8`,
  the matrix programs through `FUN_0030C940` / `FUN_0030C900` (e.g. `FUN_002F7620`, which builds the camera's plane
  matrices from `0x742AC0` into `0x520AD0` / `0x5208A0` / `0x520860`).
- The **VU1** rendering microcode is not a static MPG packet: it is uploaded from `.text` each frame
  (6a). `game/vcs/vu1_uploads.txt` lists the uploads seen; `tools/vu1_recomp.py` compiles them.
- Setup programs that never XGKICK (normal): 0x0148 (clear state), 0x0418 (lighting dispatch via
  JALR table at VU mem 34..37), 0x0478 (matrices), 0x2B50 (matrix copy).

### 6d. VU1 pipeline (found with PS2X_HLE_SURVEY, NATIVE_RENDERER.md stage 4)

Program **0x0030** produces ~95% of all GS vertices (3.0-3.5M/s) and ~88% of VU1 time. 0x02c0
(V4-32 x4 per call: sprites / particles / text) ~3%. Disassemble samples with
`python tools/vudis.py <vucode.bin> --start 0x30 --to-ebit` (`PS2X_HLE_SURVEY_DUMP=2
PS2X_HLE_SURVEY_DUMP_EVERY=40000`).

**0x0030 is a dispatcher**: `JR` to instruction `[38].x` inside itself, then a chain of `JALR vi15`
calls whose targets / `vi01` parameters come from VU data qwords 38-41 (set per batch by the setup
programs). Stage tables (instruction indices):

| entry | stages (vi01) | used by |
|---|---|---|
| 0x19 | 0x0da, 0x4e0 (0x9c), 0x2b6 | prelit world: V3-16 pos @1, V2-8 uv @0x48, V4-5 colour @0x8f (+ V4-32 matrix @0x2c x3 in some) |
| 0x19 + 0x4ff | 0x0da, 0x4ff (0x9c), 0x2b6 | rigid lit models (vehicles, props): int8 normals V3-8 at `[47].y` |
| 0x16 | 0x5a5 (0xa8), 0x0da, 0x4ff (0x9c), 0x2b6 | lit, skinned models (peds): V3-16 pos, V2-8 uv @0x55, V3-8 normal @0x2b, V4-32 weights @0x7f |
| 0x13 | 0x0da, 0x4ff (0x9c), 0x2b6, 0x5b1 (0xa8), 0x2b2 | rigid lit models with an **environment map** (vehicles): native since 2026-10-23 |

Code at 0x2700.. (instr 0x4e0..) is swapped by per-pass MPG uploads, so programs are keyed by the
code at the start PC *and* 0x2700-0x2fff.

VU data layout of the world pipeline (qwords; "top" = XTOP double buffer):
- 28-31: combined world -> GS window matrix (rows; includes the viewport scale / 2048 offset).
  24-27: the clip matrix.
- 42: position scale (1/32768 for int16), 43: position offset (folded into the matrix).
- 44-46: 3x3 matrix for the V2-8 texture coordinates, applied with I = 1/255.
- 47: input offsets: .x positions (1), .y normals, .z uv (0x48), .w colours (0x8f).
- 48: .z = mask applied to TOP, .w = output buffer offset (0xd6).
- 49 / 50: GIF tags for the kick (PACKED, NREG 3: ST, RGBAQ, XYZF2; PRIM strip with IIP TME FGE ABE);
  NLOOP = vertex count from `[pos-1].w`. 51: default RGBA (255,255,255,128) / material colour.
- 52: .x transform routine (0x0e9 normal / 0x0da first call), .y flags (bit 1 fog, bit 0 extra pass
  at 0x1440), .z kick variant (698 / 711). 53: fog (.z bias 255.6, .w scale -0.128 per unit of w).
- 0x9c-0x9e (vi01 of stage 0x4e0): colour scale (time-of-day tint), offset, clamp (255).

Routines (byte addresses): 0x0748 normal path (`BAL 0x0c38` clip test; all inside -> 0x06f0 fast
path; some outside -> clipper 0x11f8 + 0x13d8); 0x07f0 transform (`p = M * (itof(pos) * scale +
offset)`, `Q = 1/p.w`, XYZ = FTOI4(p.xyz * Q), STQ = (uvMatrix * itof(uv) / 255) * Q); 0x1048 fog
(F = clamp(53.z + 53.w * w, 0, 255)); 0x2700 prelit colour (RGBA = MINI(itof(c) * [0x9c] + [0x9d],
[0x9e])); 0x15b0 GIF tag + `XGKICK`. Lit models: 0x2d28 (stage 0x5a5) 4-bone skinning (weights'
low bits are bone indices, bones 4 qwords each from 0xa9, result written back over the position /
normal slots); 0x27f8 (stage 0x4ff) 4 directional lights + ambient, scaled by `[51]` * 1/510, RGB
only. All reproduced bit-exact in `src/game/vcs_hle_world.cpp` (`PS2X_HLE_VERIFY=1`), except the
STQ.w lane and its fog in the lit pass, which the runtime's VU1 core leaves inconsistent.

**Environment map (stage table 0x13, 2026-10-23).** The rigid lit pass (0x0da, 0x4ff with 0x9c, kick 0x2b6 = tag 49)
followed by **0x5b1** (vi01 = 41.y = 0xa8) and kick **0x2b2** (tag 50). 0x5b1 first XGKICKs the GIF packet at vi01
(seen: one A+D write of TEXFLUSH), then for every vertex (at least 6): ST = (rows vi01+5..7, x / y lanes times
I = 1/256) . normal + 0.5, times the vertex's Q from the output, written over the output's S and T. Kick 0x2b2 sends
the same output (colours, XYZF2, Q unchanged) again with tag 50: PRIM 0x25c - strip, Gouraud, textured, blended,
no fog, **context 2** (the environment texture set by the game's own GS packets). The kick tag's x lane is the
packet header's .w via ILW + MFIR - sign-extended (0xffff80nn). Reproduced (`envKicks` in vcs_hle_world.cpp) and
checked against the VU's three kicks: 27,243 packets over the reference scenes, all exact; native drawing: all
three as the reproduction's kicks (PATH1). Until 2026-11-06 pass 1 was a rigid lit model on the GPU
(`PS2X_HLE_ENV_PASS1=native`): its own transform put vertices a Z unit or 1/16 pixel away from pass 2's, and pass
2 (GEQUAL) failed in bands - stripes on car paint (6g). Clipped table-0x13 packets go through the C++ clipper, both
passes as kicks.

**Code images.** The code below 0x2700 is not fixed either: VCS uploads different variants of the transform
(0x07f0) and clip test (0x0c38) per pass - every reproduction is tied to a hash of the exact code it was read from.
Seen so far:
- the prelit world image (integer positions folded with 42 / 43, integer UVs through the texture matrix 44-46 / 255,
  prelit colour stage at 0x2700);
- the **float images**: positions are floats, the matrices 24-27 / 28-31 are used as stored (no fold), RGBA is
  qword 51 from the transform, the fog stage FTOI4s into XYZF.w. Two flavours: the one 0x02c0 runs with (UVs as
  floats, used as they are) and the "variant C" prelit one (UVs ITOF0'd through the texture matrix, a colour stage
  at 0x2700 that copies the colour qwords - layout V4-32 @001 / @049 / @091 x72; a second copy differs only in
  padding after a JR). Variant C's transform epilogue leaves the *next* vertex's w in STQ.w for vertices N-4..N-2
  (N = max(count, 7) processed): a MOVE.w waits for the MULw right before it - and the fog reads w there.
- Clip tests run over at least 5 / 6 vertices, so stale data past the count reaches CLIP: the VU treats exponent-255
  bit patterns as huge finite numbers (no NaN / Inf), so such a vertex can flag the packet for the clipper -
  reproduced with the VU's operand / result clamping (vcs_vu_math.h, from the runtime's vu1fast helpers).

**0x02c0 - instanced re-draws** (setup slot 0xc8, entry 0x1c): copies the packet's object matrix (4 qwords at TOP)
to 0-3, 0x04d8 builds clip (view 16-19 x object) and window (viewport 12-15 x clip) matrices into 24-27 / 28-31,
0xc8 the camera in object space (33 = R^T (32 - T)), then transform 0x0da + kick only, over a mesh resident at
absolute addresses (48.z mask 0). **Entry 0x0d** draws a resident mesh twice: setup slot 35 = 0x4e0 normalises the
object's rotation rows (ERLENG) into a 3x2 environment matrix (P+5..7, P = 0x9c); 0x4ff / 0x509 write an A+D TEX0_1
/ TEX0_2 qword at P+1 from P+2 / P+3 and kick the packet at P; pass 1 = the float transform + tag 49; 0x546 sets
RGBA = Q.xyz (Q = 0xa4) with alpha = FTOI0(clamp(Q+1.x * w + Q+1.y)); 0x513 kicks P again and writes the
environment ST ((P+5..7 x / y * 0.5) . normal + 0.5) * Q; pass 2 = tag 50 (context 2). A shine over a texture.

**Shine through the clipper / culled (2026-10-24).** The kick routines load their tag into vf01 and jump through
52.z: 0x15b0 (stage 0x2b6) loads tag 49, **0x1590 (stage 0x2b2) tag 50**; 52.z is 698 (0x15d0, plain kick) or 711
(0x1638, the per-triangle clipper, which builds its fan tags from vf01 - 0x1650 / 0x1660). So a shine object that
crosses the guard band is clipped twice: pass 1 with tag 49, then 0x509 / 0x546 / 0x513 run as usual over the
clip test's output (ST undivided with w in .w, the clip position + fog) and pass 2 is the same clipper with tag 50.
A culled packet (all vertices outside one plane) leaves the stage table at once: 0x0748 -> `B 0x0178` = XGKICK of
qword 58 (the empty tag) and the program's end - only the TEX0_1 kick of 0x4ff was sent. Both reproduced
(`shineKicks`, `vcsclip::clipFromOutput(..., tagQword)`); PHI_A1 in verify mode: 421,694 0x02c0 packets exact,
among them 9,629 clipped and 26,518 culled shines.

**Setup programs** (VU1 starts other than 0x0030 / 0x02c0, no primitives; `PS2X_TRACE_VU1=1`, code dumps in
`build/analysis/vu1setup`; one flyover sample each, so other code images may differ):
- 0x01e0 (and 0x02c8, a copy): object matrix at TOP -> 0-3, 0x04d8 (vi01..04 = 0, 16, 12, 24: clip = view 16-19 x
  object into 24-27, window = viewport 12-15 x clip into 28-31), then the slot routines in qwords 34-37 (routine in
  .x, vi01 = .y: 0xc8 camera into object space, 0x3a nothing, 0x4e0 env matrix), then `B 0x0178` (kick qword 58, end).
- 0x0250: the slot part of 0x01e0 alone, then the kick. 0x03a8: the slots from the .w lanes, then the kick.
- 0x0418: the .w slots, then falls into 0x0478 and ends without a kick. 0x0478: 0x04d8 (4, 8, 12, 16), then
  0x04d8 (0, 16, 12, 24).
- 0x0000 (same image): 42 / 43 (position scale / offset) from TOP, then the end kick. 0x0148: qword 58 = the empty
  tag (0x8000, 0, 0, 0). 0x2b50 (lit image): a block copy - the header at TOP to header.z, then 4 x header.x qwords
  after it (the bone matrices), four loads then four stores per step.
- Slot routines of the lit image (code at 0x2700+, so per image): **0x4e0** (byte 0x2700, vi01 = P = 0x9c) the light
  directions P+0..2 into object space: rows 0-2 normalised (ERLENG, MUL.xyz), P+9+i = L0 r.x + L1 r.y + L2 r.z (all
  lanes); **0x57e** (byte 0x2bf0, vi01 = A = 0xa8) the env matrix: A+5+i .xy = rows A+2..4 . normalised row i, stored
  as whole qwords - A+7.z is the last ERLENG, the other z / w lanes are stale registers (the env pass reads x / y).
- **The Z-clear image** (a second low image, different code before 0x0178; about 2 runs a frame each, reproduced
  2026-10-24 in `zclearProgram`): **0x0200** kicks two 4-qword GIF packets at qwords 0 and 4 in turn, the strips' x
  edges stepped by I = 32 (FTOI4 into the x lanes of qwords 2 / 3 of the other buffer), [0].w pairs of kicks (10:
  20 strips over 640) - the Z clear into FBP 280 that the renderer turns into depth fills; **0x0000** the same with
  6-qword packets at 0 / 6, x lanes of 2-5 stepped by the floats in 4 / 5 (read once; the floats carry 2^23 so the
  sum's low bits are the coordinate) - an SQ paired with an ADD of the same register stores the value from before the
  ADD; **0x0400** XGKICKs the packet at qword 128. Their kicks go to the GS front end (depth fills, register packets).
- **Slot routines are found by their code**, not their number: the light and env routines are position independent
  and 0xf8 bytes long, and the lit images put them at 0x2700 or 0x2bf0 - in one image slot 0x4e0 is the env routine
  (that 0x0250 fell back until slots were named by the hash at their address).
- Table-0x13 packets through the clipper (reproduced 2026-10-24, `envClipKicks`): the clip test / fog write the output
  buffer as for the prelit world (ST undivided + clip w, qword 51, clip position + fog), the lighting stage 0x4ff
  writes RGBA over it, kick 0x2b6 = clipper with tag 49; 0x5b1 kicks the packet at 41.y and writes the env ST (lane z
  of the output as Q) over x / y; kick 0x2b2 = clipper with tag 50. Reference scenes in verify: 216 exact.
With these, **no VU1 program runs in a normal frame** (reference scenes, tour subset: `vu1_programs` 0).
About 330 runs a frame in the flyover and cutscenes before (`PS2X_TRACE_VU1=1`: 0x01e0 30k, 0x03a8 12.6k, 0x0478
9.3k, 0x0250 5.3k, 0x0418 1.5k per 5 s). **Reproduced (2026-10-24)**, each routine tied to a hash of its code
(`CodeCheck` in vcs_hle_world.cpp), checked with `PS2X_HLE_VERIFY=1` against the whole VU memory after the VU's run
(stale lanes excepted): reference scenes 434,692, PHI_A1 217,489, a city spot 80,557 - all exact. The matrix and
camera routines need the VU's float edge cases (0x0478 / 0x0418 reach denormal or huge inputs: `vuMul` / `vuMadd` /
`vuAdd` / `vuSub`). Left on the VU1: 3-4 programs a frame (the second low image). `PS2X_HLE_SETUP=0` = VU1.

**A second world image** (2026-10-26, found by the mission smoke test: MAR_A1 was the only mission with GS-path draws,
0.6 a frame, all from 0x0030 on the VU1). `PS2X_HLE_STATS=1` showed its packets passed over with `code 0` - the
handlers' hash of the 0x0030 image (bytes 0x30-0x118, 0x6d0-0x7e0, 0x7f0-0xc20, 0xc38-0x1030, 0x1048-0x11f8,
0x1360-0x13d8, 0x15b0-0x1638, 0x2700-0x28a8) did not match. `PS2X_HLE_DUMP_CODE=1` (writes the VU1 code memory the first
times the check passes / fails) showed MAR_A1 loading other code at bytes 0x7f8-0xbcf, 0xc58-0xfe7, 0x1460-0x156f (and
0x28b0-0x2f6f, outside the hash); the dispatcher and the routines its packets call (stage table entry 0x19: 0x6d0,
0x748, 0x15b0, the light slot at 0x2700) are unchanged. Hash 0xdffe680d06eb60d0, accepted after `PS2X_HLE_VERIFY=1` over
the mission: 1.55M fast-path packets, 133k C++-clipped, 264k setup programs, all exact. The clipper's own check
(0x13d8-0x15b0) fails under this image, so clipped packets would still go to the VU1 there; none did in the run.

**0x02c0 code images.** Three images with the shine / re-draw stage routines are seen (PS2X_HLE_DUMP_IMAGES=1 writes
the first shine packet of each: build/analysis/shine): hash (0x30..0x2b20) 1a8edffd (the one reproduced first),
da70874b (differs only at 0x1030 - dead code after a JR's delay slot) and 97eecb5d (also in 0x0a88-0x0c10 and
0x0ef0-0x1020, alternative transform / clip-test routines the stage table never calls: the shine and re-draw enter
through 52.x = 0xde / 0xe9 only). The second and third were seen in the city (e.g. (-675, -75)) and fell back to the
VU1 until accepted; verify there: 85,413 re-draws exact.

All of these are reproduced in `vcs_hle_world.cpp` (floatKicks / shineKicks) with the VU memory they write, and
checked against the VU's kicks and memory (174,110 packets over the reference scenes, MAR_A1 / GON_C3 / a drive
~50k / 51k / 120k - all exact). With them native, **nothing of the 3D runs on the VU1** in the reference scenes
except clipped environment-pass packets (63 in two minutes); clipped 0x02c0 / variant-C packets go through the C++
clipper read back from VU memory (`vcsclip::clipFromOutput`).

- **Frente 2 VU1 survey & `@untimed` (`2026-12-14`, `PS2X_HLE_SURVEY=1` + `PS2X_HLE_STATS=1`)**: boot/flyover
  (`t25_survey.log`) and Downtown rain (`t25_rain.log`, `weather 2` at `-748, 88`) already run **100% native** (`0` VU1
  calls/s; `0.0` `GS-path` draws vs `514..516` native draws + `56..146` packed draws — rain renders via `hle:0x0030` /
  `path2`). In `fire_check.py`, the only residual VU1 caller (`3` calls/s, `0.7k` verts/s, `0.54 ms/s`, `0.1 GS-path`)
  is `pc 0x0030` hash `0xd0629d8e`, identified against `SLUS_215.90` as base image `0x2ac130..0x2ae130`
  (`0x0000..0x2700`) + `0x2f13d0` (`0x2700..0x2bf0`, 158 pairs) + `0x2d08f0` (`0x2bf0..0x2f70`, 112 pairs; compiled as
  `@untimed_segs vcs_0030_d0629d8e`), alongside `@untimed vcs_setup_2b50` (`0x3abaa0` + `0x3ac2a0`, `0x2b50..0x3720`,
  378 pairs). `0x2700` / `0x2bf0` normalise light/env vectors with EFU `ERLENG` (`0x73`, latency 24) + `WAITP` (`0x7B`)
  + `MFP` (`0x64`) + `FMAND` (`0x1A`), so `Vu1Untimed::lower` implements `ERLENG` (`0x73`) and `residentEntry` gates on
  `c.startPc` falling inside `[vuAddress, vuAddress + bytes)` so setup calls (`0x0148`) never enter a sub-block
  anchored at `0x2b50`.

### 6e. GS usage (VCS_GS_STATS, title / intro)

- ~95% triangle strips; also triangles, fans, sprites, points. CT32 colour (some CT16 for effects);
  Z24 (some Z32), test GEQUAL.
- Blend: 84% `(Cs-Cd)*As+Cd`; also `(Cs-Cd)*FIX+Cd`, `Cs*FIX+Cd` (FIX up to 255), `Cs*FIX`,
  `Cd-Cs*FIX`. Alpha test GREATER (+KEEP) and GEQUAL with AFAIL=FB_ONLY; no DATE.
- Textures: 83% PSMT4 + CT32 CLUT (world), CT32, T8, CT16; modulate / decal; repeat / clamp /
  region clamp; bilinear. Fog on most world geometry. CT32 / CT16 textures inside render targets
  = post effects. COLCLAMP on, no dithering, no FBA, no PABE.

### 6f. 2D: HUD, text, radar, menus, effects

- **The render-target reads' packets** (2026-10-26, `PS2X_HW_FRONT_DRAW_LOG`): the reflection map's copies into FBP 420
  (0x1A4) and FBP 452 (0x1C4) and the self-copy into FBP 140 (0x8C) sample target 140 (TBP 0x1180) through PATH2 A+D
  packets: one tag (NLOOP 0x36 or 0x10, A+D) of UV / RGBAQ / XYZ2 writes - a triangle strip whose PRIM (0x31C:
  TRISTRIP, IIP, TME, FST, context 2) came in an earlier state packet - or, for the sky's copy, XYOFFSET_2 (0x19),
  TEST_2 (0x48), SCISSOR_2 (0x41), then PRIM, then the strip. The flyover also draws one Im2D packet a frame with
  PRIM LINESTRIP (two vertices).

Found from frame dumps (`PS2X_HW_DUMP`, draw lists with depth) during the widescreen work:
- RenderWare keeps **ZTE on for 2D** (ZTE=0 is prohibited on the GS) and uses ZTST ALWAYS or GEQUAL.
- The HUD, text (font texture 256x256), radar and menus (RwIm2D) are all drawn at the **largest Z**
  (0xFFFFFF; 0.99999994 after scaling by 2^-24, never exactly 1.0).
- 3D-projected sprites - clouds (64x64 textures at z ~0.0006), coronas, the mission marker glow -
  take the same RwIm2D path but at their real depth.
- The sky is a full-width gradient at z = 1 (n=18 strip, x -0..852); a horizon band full width too.
- **The sky's fill and the fade share their corners** (2026-11-18, the intro's palms shot - the "dark sky" of a
  cutscene's first frames). When the camera looks up, the 2D pass ends the sky with a lone full-screen quad of the top
  colour (6 vertices on (0,0)-(640,448), `72 ac dd`, z 0xFFFFFE) - otherwise that colour is part of the 24-vertex
  gradient draw. A fade-in is a full-screen black quad in the HUD context at the same corners and the same z. The
  native HUD layer's classifier goes by vertex positions only, so while a fade was on screen it took the sky's quad for
  the fade and moved it into the HUD layer: the picture showed the gradient's dark grey top (`20 20 20`) until the fade
  ended, then jumped to cyan (frame dumps 185 / 200 / 215 from boot, `PS2X_HW_DUMP=<n>`; GS commands identical but
  the split; `PS2X_GS=cpu` and `VCS_HUD_NATIVE=0` show the cyan sky fading in). Not the timecycle, not streaming: the
  extra colours seen at the cutscene's start (game-internals 5a plan notes) were a red herring. Fix: full-width Im2D
  drawn outside the HUD context note their positions, which are no anchors in that frame (`src/game/vcs_hud.cpp`
  `g_otherKeys`; `VCS_HUD_SKY=0` = before); check `tools/cutscene_check.py`.
- The colour filter / trails effect is drawn as **strips that sample the frame** itself (textures
  inside render targets, `texIsRt`), plus an alpha-only quad (FBMSK 0xFFFFFF) over x 80..560 at
  z = 0.
- The radar is drawn straight onto the screen (corrected 2026-10-24 from a frame dump at Fort Baxter: there is no
  off-screen radar target - the 128x128 at FBP 420 is the reflection map, 6g): the round outline is a fan at far Z
  (GEQUAL, Z write on) and the map tiles (128x128 T4 textures, far Z, GEQUAL) are clipped by the **scissor** to the
  radar's rectangle (37,336 - 120,412 at 4:3). Menu labels are scissored too - to their own text (2026-11-06, F12 draw log of the pause menu at 4:3): "stats" has the scissor 413..545 and its first glyph's quad starts at GS x 412.5 (the Im2D half-pixel bias), its shadow 414 / 414.5. On the GS that loses nothing (pixel 413 is the first the quad covers); a renderer above 640x448 must put the scissor's edge at 412.5 too, or the letter's edge is cut (PS2RECOMP_PATCHES.md, the scissor fix).
- Pause menus have no depth-tested geometry below the far plane (that is how "3D frame" vs "2D
  frame" is told apart for the widescreen presentation).

**At the RenderWare level (2026-10-23, `src/game/vcs_hud.cpp`).** Found from the HUD's format strings (`$%08d` at
0x4b73a0, `%02d:%02d` at 0x4b73a8, used at 0x31ec08 in the money / clock routine FUN_0031eb18) and a trace of the
calls (`VCS_TRACE_IM2D=<n>`, `VCS_TRACE_IM2D_MARKERS=5`):
- **Im2D**: FUN_002fbe08(prim, vertices, count) = RwIm2DRenderPrimitive, FUN_002fbe68(prim, vertices, count, indices,
  indexCount) = the indexed one. **RwRenderStateSet** = FUN_00175198(state, value) (a switch over states 1..12; 6 =
  ZTESTENABLE). Font setters around 0x3f4000-0x3f4050 write the font state at 0x711f30.
- **Vertex** (16 bytes; the PSP-style packed form): u, v as u16 fractions | RGBA bytes | x, y as s16 pixels in
  640x448 | z (u32; the HUD's is 0xfffffe).
- **The 2D pass** (FUN_0021f348, after the 3D): sky gradient (0x3e0c6c) and horizon band (0x3e0d4c), the radar map into
  its off-screen target (indexed, 0x39fec4), clouds (0x3a1260), then **CHud::Draw = FUN_0031c628**: text glyphs
  (0x3dffc0, quads), the weapon icon (0x3a07a8: a sprite routine, z 0x4dcc3, depth test off), ammo digits (0x3dfe24),
  the radar on screen (0x3e0018, 0x3e0094, 0x3dff64); then FUN_001676c8, FUN_00396670, FUN_003aee80, FUN_002a9708,
  FUN_0025cd98 (messages / text when shown); the frame's display list goes out after (FUN_002723e8).
- The radar map is masked to its circle by **depth**: its HUD draws are depth-tested and their z matters.

**Weapon icon and ammo count** (2026-10-29, FUN_0031f478, called from CHud::Draw; decompiled, Im2D vertices with
`VCS_TRACE_IM2D`). The layout is the PSP's, in 480x272 units scaled by 4/3 x 1.647: the icon is a 72x72 quad
(FUN_003a03a8: centre in f12/f13, half sizes in f15/f16) over the rect 416..470 x 16..60 (465 with FUN_002af658), at
x 554..626. The ammo is text in rects: a single number centred in 411..462; "total-clip" as the total right-aligned in
414..438 (justify 0x14), the separator centred in 438..444 (0x12; "." with x - 4 for weapon types 0x22 / 0x23) and the
clip left-aligned from 444 (0x11). The icon texture's dark box is not centred in its quad: it covers about u 0.06..0.70
(centre ~436.5 PSP units, where the single number is centred), so the separator sits at ~63% of the box's width and a
short total ("95-29") looks right of centre. **The PS2 original does the same** (a PS2 capture on Grand Theft Wiki's
HUD page, "9993-6": separator at ~65%); not a port bug.

The **16:9 weapon-icon bug** (the icon at the right edge, away from its ammo count): the renderer's widescreen placement
treats far-plane 2D as HUD, and the icon is not at the far plane. Fixed at the source: from CHud::Draw to the frame's
end, Im2D primitives drawn with the depth test off get the HUD's z (`VCS_HUD_RW=0` = off).

**From Im2D to the screen (2026-10-23, F12 draw dumps at 16:9, `PS2X_HW_DUMP`; `VCS_TRACE_HUDKEY=<n>`).**
- The GS sees an Im2D vertex at (x - 0.5, y - 0.5) (the 2D code's pixel-centre bias) for most HUD draws, within 1/16 of
  (x, y) for others (the zone name, fades): a vertex's whole-pixel position finds it again with either rounding.
- The game draws the frame into the buffer at FBP 140 and copies it into the displayed one (FBP 0, DISPFB DBY = 2)
  with a plain full-screen copy in 40 strips (decal, no blending) at the start of the **next** frame. So what is shown
  is the previous frame's FBP 140, HUD included.
- Just before the HUD, a full-screen draw writes Z = 0 everywhere (FBMSK 0xffffffff: Z only). HUD draws use ZTST
  ALWAYS (most) or GEQUAL with Z writes at z = 1.0 (help text, zone name): later depth-tested HUD draws do not overlap
  earlier ones. Blending is (Cs - Cd) * As + Cd or additive; no draw seen uses the destination alpha.
- (Corrected 2026-10-24: the 128x128 drawn into FBP 420 is the reflection map, not the radar's map - the radar's tiles
  are drawn onto the screen directly.)
- Indoors the radar is the ring alone. Help text hides the rest of the HUD while it is up; on leaving the barracks
  the radar flashes for a while (a tutorial).
- **Radar on screen** (dump outside the barracks door, 16:9): first an untextured, colourless draw (blend
  (0 - 0) * As + Cd, Z write) of 24 triangles fills the radar box's corners outside the circle with Z 0xFFFFFE; then
  the map as four 128x128 tiles (large quads around the box) at Z 0xFFFFFD with ZTST GEQUAL, scissored to the box:
  they fail in the corners. Then the ring (64x64), the north / blip icons (16x16), all with bilinear filtering.
- **Menus** (2026-10-23; `VCS_TRACE_IM2D_STACK=1` lists the return addresses on the guest stack at each 2D call):
  FUN_0021f7d8 is the frontend's draw, called every frame; it returns early unless a menu is up, else calls
  FUN_00471400, then **FUN_003b53f8 (the menu / pause-menu draw)** (through 0x3b568c / 0x3b56d8 and 0x3cdfbc to the
  page drawing), then FUN_003e0b10 (a full-screen overlay). In the pause menu no 3D is drawn and CHud::Draw is not
  called: the frame is the copy of FBP 140 into FBP 0, then 2D only into FBP 140 (backdrop, map, icons, text, the
  overlay). The map's player arrow blinks. Both the pause menu (`FUN_003B53F8`) and the loading screen (`FUN_0021E170`) set `frame.menu = true`; by contrast, gameplay/mission fades (e.g., `'Vigilante'` start blackout ~1.27 s / 76+ `!had3d` frames) clear 3D with `frame.menu = false`, so `decideShape` (`gs_hw.cpp`) must keep `m_showing3d = true` once `m_everHad3d` is set whenever `!frame.menu` instead of dropping to `4:3` on a frame or `1.0 s` timer.
- **HUD textures**: the clock and money digits (orange and green, with outlines) and the wanted star are one
  128x64 atlas with 16-texel cells side by side; the ammo count and text use a 256x256 font atlas. All HUD textures
  are bilinear-filtered (TEX1 MMAG / MMIN linear) and drawn smaller than their texels (a clock digit: 15 x 21.5
  texels into about 5 x 9 pixels).

Milestone 3 step 2 builds on this (docs/NATIVE_RENDERER.md "HUD layer"): `vcs_hud.cpp` collects the HUD context's Im2D
primitives each frame, groups them into elements (boxes closer than 12 px across / 3 px down: a line of text, the
radar and its blips, the clock / weapon / money cluster) and gives each an anchor from where it sits on the 4:3
screen: left edge when its middle is left of 280 and it starts before 160, right edge when its middle is right of 360
and it ends after 480, the middle otherwise; full-width draws (fades, letterbox bars) stretch. At the frame kick the
whole-pixel positions of its vertices go to the renderer, which finds each GS primitive's element by them. The radar
and centred text are not grouped by position but known by who draws them (below).

**Radar and text** (2026-11-01, user report: with the HUD at the screen edges, subtitles / stunt texts at the bottom
jumped between left, middle and right, and the radar sometimes left its corner; `VCS_TRACE_IM2D_STACK=1` and
`tools/eedecomp.py`):
- **The radar** is `FUN_00321500` (called from CHud::Draw): the map through `FUN_00110eb0` (tiles from `FUN_001178f8`,
  Im2D returns 0x117620 / 0x1178a8), then the ring and blips (0x3e0018, 0x3e0094, 0x3dff64, 0x3e0ba0). The map tiles
  are **huge quads** scissored to the radar (x -210..410, y 141..716 at 4:3 for a radar at 37..122 x 336..415). That was
  the bug: text near the bottom left merged with the radar's element, and the pair's box - changing as the map turns
  and scrolls and with the text's length - flipped between "left edge" and "middle". CHud::Draw's next call after the
  radar is `FUN_00113d50`, `FUN_00321758` or `FUN_002dfe10` (whichever path it takes), so "the radar is drawing" =
  from `FUN_00321500`'s entry to one of theirs.
- **Text**: the font setters (`FUN_003f4000` style = 0x48a1dc, `FUN_003f4020` colour = 0x711f30, `FUN_003f4050`
  rect = 0x711f38, `FUN_003f41e0` justify = 0x48a1ec, `FUN_003f3c30` reset) and `FUN_003f3d10` print(string, x, y) ->
  `FUN_003f3d88`, which copies the state into the style's font object (`*(0x48a1d8 + style * 4)`) and calls
  **`FUN_00261be8` = render(font, string, x, y, colour, rect, ?, shadow)** twice (drop shadow with a copy of the rect,
  then the text with the global one). The glyphs go out synchronously, one Im2D batch per line from `FUN_003dfdd8`
  (return address **0x3dfe24**, nothing else draws through it). **Justify** = font + 0x28: bit 1 left, 2 centred, 4
  right in the rect, 8 / 0x10 / 0x20 top / middle / bottom; none = at (x, y). The **rect** is (left, bottom, right,
  top) floats in the PSP's 480-wide units (x 640 / 480 on screen) and the glyphs are scissored to it. Seen: subtitles
  and mission text 0xa in 24..456; the stunt results ("Distance: ... Height: ...", "INSANE STUNT BONUS") 0xa in
  **116..456** - centred right of the middle (x 381 of 640), clear of the 4:3 radar; help text 0x9 in 28..248; zone /
  vehicle names 0x14 in 0..456; the ammo count 0x14 / 0x12 / 0x11 in 414..438 / 438..444 / 444..462.
- So `vcs_hud.cpp` tags the radar's primitives (left edge, never grouped) and lines centred in a rect at least 240
  units wide (the middle, never grouped). At the screen edges a centred line's rect is moved to the middle before the
  game lays it out (the stunt results: the radar they avoided is at the edge now), the rect rather than the glyphs
  because of the scissor. `VCS_TRACE_HUDANCHOR=<frames>` logs the elements and the text lines; `tools/hud_check.py`
  checks it.

**What reaches the GS as PATH2** (2026-10-24, `PS2X_TRACE_PATH2_TAGS=1`, decompiled with `tools/eedecomp.py`):
- **Im2D's packet** (`FUN_002FB690`, called through `FUN_002FB9D0`): `CNT` (3n + 1 qwords) with `DIRECT 3n + 1`, one
  PACKED GIFtag - NLOOP n, EOP, PRE with the RenderWare primitive as PRIM (`0x5D` fan / `0x5B` triangles / `0x4D`
  untextured fan / `0x25C` context-2 strip ...), NREG 3, REGS `0x512` = ST, RGBAQ, XYZ2 - then per vertex ST (u, v
  from the u16 fractions, Q 1.0), RGBAQ (the bytes, halved when `*0x488370`) and XYZ2 (x + 0x6C0 / y + 0x720 in
  1/16 pixel, minus 8: the half-pixel bias; z 32-bit). Every PATH2 packet that draws in normal play has this shape
  except a few effect strips.
- **Effect strips** in A+D packets: `PRIM`, then per vertex `UV` / `RGBAQ` / `XYZ2` register writes (the full-screen
  flat quads, 20 strips of 6 vertices; the reflection map's copies of FBP 140 into FBP 420, context 2, `PRIM 0x31C` (corrected 2026-11-06 from
  `FUN_002f39d8`, 6g; `0x35C` is the offset passes of the blur in `FUN_001ed220`)
  with UV). Packets that set other registers before their `PRIM` (TEX0, ALPHA, TEST, ...) are state.
- The rest of PATH2 is A+D register setting and texture uploads (IMAGE).

**Frames outside gameplay** (2026-10-24): `FUN_0021ED88` is the main loop around `FUN_0021E950`, the per-frame
function (`FUN_0021CE80` begins the 3D frame - camera, clear, sky via `FUN_0018DDC0`; then the world, the 2D pass
`FUN_0021F348`, the menu `FUN_0021F7D8` -> `FUN_003B53F8`, and `FUN_0021DAD8(1)` ends the frame). **`FUN_0021E170`
is `LoadingScreen`**: its own frame - `FUN_0021CD20` begins it (clear), the splash full-screen through the sprite
routine `FUN_003DFF20` (raster from `FUN_0021DBF0`), the loading texts (`*0x486E64` 1..3), the progress bar
(`FUN_0021DFB0`, steps of 1/18 or 1/11) - and `FUN_0021DAD8(0)` ends it (kicked through `FUN_002723E8` like every
frame). It is called from many load paths (`0x346BAC`, `0x3C817C`, `0x45F3E4`, `0x46FE98`, `FUN_0021E950` when a game
is being loaded). **There is no title menu**: with an empty card the game goes from the loading screens straight into
the opening sequence (the reference scenes' "flyover"), where Start does nothing; the frontend menu is the pause menu.

**Loading screens in widescreen** (2026-12-24, `src/game/vcs_splash.cpp`; read from the generated code): `FUN_0021E170(a0 =
message, 0: no progress bar; a2 = the picture's name, "loadsc7", 0: the last one)`. Its one call of the sprite routine
`0x3DFF20` returns to `0x21E300`; the bar `0x21DFB0(f12 = 0..1)` is drawn in 480x272 units over the 4:3 picture: 32,246 ..
147,254, white under (237,130,180), a black edge one unit out, a shadow (alpha 204) at 34,248 .. 151,258. The disc's pictures
(`SPLASH/LOADSC0..11.XTX`, 512x512) are 4:3 with heads at the top edge and the logo in the corner: they can be neither cut
nor stretched to a wide screen. With a mod's `SPLASH/LOADSC<n>.png` the window shows that one through the movies' path
(`ps2ShowMovieFrame`) with the bar drawn on it, and the hooks leave out the game's splash and bar, so the frames beneath
are black. It ends at the first frame kicked that is not a loading screen's.
A message "MULTI GAME" (`0x4AC680`) has the function draw the bar without the picture - the PSP's multiplayer; of the calls
whose arguments could be read in the ELF none passes it, and the hook leaves that screen to the game.

**Scope mask** (2026-11-06, the user's request to check the sniper scope at 16:9): the 2D pass `FUN_0021F348` draws a
black mask before `CHud::Draw` (0x21f768) when the HUD's +0x2C28 is set (SET_BINOCULARS_MODE) or the weapon is 0x12,
0x1E, 0x1F or 0x27 in camera mode 7, 8, 0x27, 0x28, 0x2E or 0x2F (5a's table). Each bar is a rect built by
`FUN_002BF1D8` (+0 left, +4 bottom, +8 right, +0xC top - stored from f12, f15, f14, f13) and filled by `FUN_003E0B10(rect,
colour, 1)` (one Im2D call). Top / bottom: 0..40 and 232..272 for the camera (0x27) or binoculars, off screen otherwise.
Sides: rect(0, 240 - s1) and rect(240 + s1, 480), s1 210 (170 with 5a's preference) - the fills returning to 0x21f6f0 /
0x21f728. The scope itself (`FUN_00323018` - `0x323FE8`, called only from `CHud::Draw` at `0x31C6B4`/`0x31C844`/`0x31C870`) draws textured quadrant quads, sprites (`FUN_003DFF80` `ra=0x3DFFC0` caller `[sp+8]`, `FUN_003A03A8` `ra=0x3A07A8` caller `[sp+0x98]`), and crosshair/frame fills (`FUN_003E0B10`) around `(240, 136)` (e.g. sniper/laser quadrants `-53..693`, camera rounded frame `2..637`, binoculars `-1..641`). Previously `resolveAnchors` saw these non-full-width overlays as `Part::Other`, merged them with the corner HUD elements (clock, weapon, ammo, armor, cash, help box) via Union-Find, and snapped the whole merged HUD back to `GSHwAnchorCentre` (4:3) whenever aiming (`gothamor#156`). `vcs_hud.cpp` now tags draws inside `[0x00323018, 0x00323FE8)` as `Part::Scope` (excluded from Union-Find by `apart(p)` and anchored `GSHwAnchorCentre` unless `full(p)` fills the width; `VCS_SCOPE_HUD=0` = before) so scopes/viewfinders stay centred and circular while corner HUD elements stay at 16:9 screen edges. `vcs_hud.cpp` also widens the two side bars to the screen edges and draws them unsqueezed (anchor Stretch): left 0 .. 240 + (right - 240) s, right 240 + (left - 240) s .. 480, s the HUD squeeze - the inner edge stays where the squeezed bar's was. 4:3 and HUD Stretch (s = 1) are untouched; `VCS_SCOPE_FILL=0` = before. Regression check: `tools/regress.py` step "scopemask" (fails with `VCS_SCOPE_FILL=0`).

**Tunnel vision** (2026-11-10, GitHub issue 93: GON_C3 "Purple Haze"'s haze left the sides of a 16:9 picture clear):
`SET_TUNNEL_VISION_INTENSITY` (0x0488, one int, 0 off .. 255; the mission's values are in `$G15B2[12]`) turns on a dark
haze that closes in from the edges. It is drawn by **`FUN_00323FE8(hud)`**, the first call of CHud::Draw (return
0x31C6D4; decompiled): the sprite at hud + 0x2BFC as **eight quarter-screen quads**, two layers of four - rects
(0, 136, 240, 0), (240, 136, 480, 0), (0, 272, 240, 136), (240, 272, 480, 136) in 480x272 units from `FUN_002BF1D8` -
through the sprite routine `FUN_003DFF80` (rect, colour and four UV pairs; its Im2D call returns to 0x3DFFC0, its own
return address is at sp + 8 there), colour (255, 255, 255, 200), the texture mirrored per quarter and shifted by
`0x481CE0` / `0x481CE4` x 1/3 (the second layer 0.05 further): the slow drift of the haze. Seen in the draw list as
6-vertex textured draws in the HUD layer. Quarter screens are not full-width draws, so the HUD's widescreen grouping
(resolveAnchors) merged them - and every HUD element they touch, i.e. all but the radar - into one element as wide as
the screen and kept it at 4:3 in the middle: the haze covered the middle 720 of 960 pixels and the clock / weapon
cluster moved in from the right edge with it (`[hud-anchor] x 0..640 ... prims 31 -> centre`). `vcs_hud.cpp` names the
Im2D calls whose sprite routine was called from FUN_00323FE8 (the saved return address) as a screen effect
(`Part::Screen`): never grouped, anchor Stretch. `VCS_HAZE_FILL=0` = before. Found with `VCS_TRACE_HUDANCHOR`,
`VCS_TRACE_IM2D` + `VCS_TRACE_IM2D_STACK`, then `tools/eedecomp.py 0x324100`. Check: `tools/haze_check.py`.

**Mission titles / subtitles during transitions** (2026-11-24, GitHub issue 99: a mission's bottom-right title snapped from
16:9 to 4:3 on fade-out and the first cutscene frames while 3D stayed 16:9): `FUN_0021f900` (called by `FUN_0021e950` at
0x21ecd0 and `FUN_0021d9e0` at 0x21dab4) calls `CHud::DrawAfterFade` (`FUN_0031ca80` at 0x21f930, `a0 = *(0x48F374)`) to draw
subtitles and buffered HUD / mission-title text after the screen fade quad (`FUN_0021d068`). On fade-out and cutscene-entry
frames, `FUN_0021e950` skips `FUN_0021f348` and `FUN_0021d9e0` omits `CHud::Draw` (`0x31c628`) completely, so `vcs_hud.cpp`
never saw `g_inHud = true` on those frames; `recordPrimitive` in `gs_hw.cpp` fell back to `GSHwAnchorCentre` (`pivot = 320`),
shifting `[362..616]` inward to `[708..1077]` instead of `[867..1237]` at 1280x720. Hooking `0x0031ca80` in `src/game/vcs_hud.cpp`
sets `g_inHud = true` and `g_inRadar = false` when `!g_inMenu && !g_inLoading` (`VCS_HUD_AFTER_FADE=0` = before).

### 6g. How a frame is put together (draw-list dumps, 2026-10-23)

From `PS2X_HW_DUMP` / F12 with `PS2X_HW_DUMP_BATCHES=4` at the hospital (-884, -470), noon and 20:00; the draw
log names the render target each copy reads (`src rt fbp=...`). The game draws a frame in one VBlank and nothing in
the next (30 fps). In order:

1. Opaque full-screen copy of buffer **140 -> 0** (240 vertices: strips) - the previous picture kept in FBP 0.
2. Sky gradient (24 vertices, `Cs*FIX`, z = far), cloud sprites (64x64, additive), horizon band (full width).
3. Alpha-only full-screen quad into 140 (FBMSK 0xFFFFFF), then the **native 3D** (~900-1300 world / lit draws,
   all into FBP 140).
4. Opaque full-screen **self-copy 140 -> 140** (120 vertices) - a shifted / filtered copy of the scene onto itself.
5. The reflection map: a 128x128 sample of 140 into FBP 420 plus sun glow sprites (not the radar - corrected
   2026-10-24); more 3D (particles, peds' second pass) into 140, the vehicles sampling 420.
6. Bloom: 256x256 ping-pong between FBP 420 and 452 (4 passes: clear `Cs*FIX` black, add the other at FIX 128 with
   tint 0x13), then added into 140 (`Cs*FIX + Cd`, FIX ~100).
7. Trails / colour: 512x512 downsample 140 -> FBP 384 (opaque), blended back into 140 at FIX 8 (`(Cs-Cd)*FIX+Cd`,
   624 vertices of strips) and added with a tint (0x10, 0x03, 0x09 at noon; 0x10, 0x01, 0x04 at 20:00).
8. Blend with the previous picture: FBP 0 -> 140 at FIX 16 (motion blur), alpha-only clear.
9. HUD / text at the far plane; the cinematic bars (zero height when closed) and text boxes (alpha 0x40).

**The post effects' exact draws** (2026-10-23, noon outside the barracks, 640x448 4:3, `PS2X_HW_DUMP_ALLVERTS=1`;
UV mapping per primitive fitted from the vertices, u = du/dx * x + offset in texels, x the GS position):
- Copy 140 -> 0 (frame start) and motion blur 0 -> 140 (`(Cs-Cd)*16/128 + Cd`): bilinear, **u = x + 0.5,
  v = y + 0.5** - on the GS (which samples pixel X at X) exactly texel X's centre: a plain copy.
- **The motion blur is the "light trails" at night, and it is per frame** (2026-11-13; a user report: an emulator
  shows trails behind lights at night while the camera moves, the port at 144 fps does not. `tools/eedecomp.py` of the
  frame, then a night draw log, `PS2X_HW_POSTFX=0`, 23:00 downtown). The per-frame function `FUN_0021E950` calls
  `FUN_0037BF10(&TheCamera)` (VC's `CCamera::RenderMotionBlur`) -> `FUN_001ACE40(TheCamera + 0xBD8, RwCamera
  TheCamera + 0x7F4)` -> `FUN_001ABB10` (VC's `CMBlur::OverlayRender`: the colour from `FUN_001AD618`, a switch on
  the blur type with VC's security-cam / intro colours; drunkness x 175 at +0x10; then `FUN_001AC1F8`, VC's
  `OverlayRenderFx`). Its blend draws run only while the byte **`0x48653C`** is 1 (VC's `CMBlur::BlurOn`; 1 on the
  Fort Baxter card - presumably the Display page's Trails, not checked). At 23:00 the blend is the same as at noon:
  the shown picture (FBP 0, last frame's result) into 140 at **FIX 16, colour 0x7f, every frame**; the 384 chain
  before it is the current frame (an opaque downsample, back at FIX 7, tint add 0x10 0x0f 0x00). So the trail is
  feedback: frame n = 0.875 x scene n + 0.125 x frame n-1 - on the PS2 one ghost 33 ms behind at 12.5% (and 1.6% at
  66 ms), visible where bright lights move over dark. Nothing in it depends on the resolution (a 1:1 copy, read at
  full resolution). It depends on the frame rate: at 144 fps the ghost is 7 ms behind and the trail ~4.8x shorter on
  screen, so it is lost in the object's own edge - why the port showed none at the user's 144 fps cap. Fixed the same
  day: the blend reads the picture finished a PS2 frame earlier (NATIVE_RENDERER.md "Motion blur by time").
- Self-copy 140 -> 140 after the 3D: point sampling, REGION_CLAMP, colour 0x7f, alpha 0, ZTST GEQUAL at z = 0 (only
  where nothing was drawn: the sky); strips with u = x + 0.94..1.88, v = 1.004 y + 0.94 - the sky shifted by about
  a pixel.
- Bloom: 640x448 -> 256x256 at FBP 420 (bilinear, 2.5 x 1.75 texels per pixel, +0.5), threshold `Cd - 255 * 35/128`,
  four blur passes (420 <-> 452: clear, then 35 quads at FIX 128 with colour 0x13 = a ~15% weight each, point
  sampling, tap offsets of a texel), added into 140 at FIX 100 (bilinear upsample, 0.4 x 0.57 texels per pixel).
- Trails: 640x448 -> 512x512 at FBP 384 (bilinear, 1.25 x 0.875), blended back at FIX 7 from 103 strips with offsets
  of up to 11 texels (a smear), then added at FIX 128 with a tint colour (0x10 0x03 0x09 at noon).
- A 128x128 sample of the picture (5 x 3.5 texels per pixel, no offset) goes into the corner of FBP 420, plus an
  additive sun / glow sprite (64x64); right after, 3D draws (vehicles, z ~0.001) are textured from that 128x128
  corner - a reflection map refreshed every frame. After the bloom (which overwrites FBP 420) the sample is drawn
  again for the next frame.
- **The reflection map, corrected 2026-11-06** (user reports of flickering car reflections; F12 draw log of a parked
  car at Fort Baxter, 12:00, and the game's code). The map is built by `FUN_002f39d8`: FRAME / TEX0 for a 2^n x 2^n
  target (here 128x128) reading the frame, then one A+D packet - XYOFFSET_2, TEST_2 0x30003, SCISSOR_2 0..w / 0..h,
  **PRIM 0x31C** (strip, Gouraud, textured, UV, context 2, **no ABE**) - and `FUN_002f3bf8` writes the vertices: one
  quad, 640x448 onto 128x128, bilinear. It is **not** a running average, as 6g said before: blending is off, so the
  map is overwritten every frame. The ALPHA_2 the draw log shows on it (`(Cs-Cd)*FIX+Cd`, FIX 6-19) is left over from
  the trails pass and has no effect. The map is therefore a 4-tap bilinear sample of every ~5 x 3.5 block of the frame,
  with no prefilter. The vehicles' second pass (stage table 0x13, 6d) blends the map in **decal**, ALPHA
  `(Cs-Cd)*FIX+Cd` with FIX 19 (~15%) or 0 (no reflection) per draw. Its ST comes from the view-space normal, so a flat
  panel has a nearly constant ST: a whole panel shows **one map texel** (seen: s/q 0.0426..0.0430 over a door), i.e.
  the frame's colour at one fixed spot on screen. When the camera moves, what is under that spot changes (sky, wire,
  a pole) and the whole panel's colour jumps. That is the flicker, and the PS2 has it too. The renderer reproduces it
  at every internal resolution: render targets that are not read 1:1 are read one target pixel per PS2 texel
  (`fetchTexel` in gs_draw.hlsl), so the window-scaled map (`gsHwSetTargetRole(420, 2, ..., true)`) is read only at
  its 128x128 PS2 texel centres. Match window with and without `PS2X_HW_REFLECTION_SCALE=0`: car paint differs by a
  mean 0.13 / 255 (frame-to-frame noise 0.04). What higher resolutions change is how visible it is: the rest of the
  picture stops shimmering, and the panels' jumps stand out.
- **Car reflections: Smooth** (2026-11-06; always Auto, no setting: Smooth when the frame is above 1x by its height, so
  1x 16:9 (853x448) stays Original; `VCS_REFLECTIONS=0|1|2` = Original / Smooth / Auto for one run). The game's copy
  into FBP 420 / FBW 2 (`gsHwSetTargetFilter`) is marked as a filtered copy (`markFiltered`: axis-aligned, more than
  1.5 source texels per target pixel). With Smooth, the shader (`sampleRtFiltered`) gives each map texel a tent over
  its whole footprint and its neighbours' (±5 x ±3.5 frame pixels, up to 16 taps per axis at the frame's resolution),
  instead of four bilinear taps. The other pixels of a map drawn above 1x keep the four taps: the paint never reads
  them. Measured:
  - A map texel's swing under sub-pixel camera motion, simulated on three frames at 1.5x: Original 4.7-6.8, Smooth
    2.0-2.5 (out of 255).
  - Spatial roughness of in-frame maps while circling the barracks at 3x: 7.4 -> 4.5. In Original, poles break into
    dashes and the fence into moiré, which crawl when the camera moves; in Smooth they are whole.
  - GPU: ~0.2 ms per copy at 4x3 on the GTX 1080 Ti (Original 0.04). Filtering every map pixel had cost 1.1 ms.

  The reflection's strength (FIX 19), the sun glow and what is reflected are unchanged. Checked: Auto at 1x 16:9 never
  filters (no `[gs-hw] filtered copy` line in the log); Smooth forced at 1x does (footprint 5.00 x 3.50).
- **Stripes and moiré on car paint: a port bug, fixed 2026-11-06** (a player's screenshot: diagonal hatching and
  lines over a pickup's hood and door, crawling with the camera). The reflection is a second pass over the paint
  (stage table 0x13, 6d) with ZTST GEQUAL. On the PS2 both passes are the same VU output, so pass 2's depth equals pass
  1's everywhere. The port drew pass 1 natively (the GPU's own transform, FTOI4 imitated in float) and pass 2 from the
  reproduction's VU-exact kick. Some vertices came out a Z unit or 1/16 pixel apart, and pass 2 failed its depth test
  in bands. Pass 1 now goes out as the reproduction's kick too (`drawNativeEnv`; `PS2X_HLE_ENV_PASS1=native` = the old
  way). Seen at 1080p Match window, a parked car's door and fender: native pass 1 hatched, 34% of paint pixels more
  than 4 off from all-VU drawing (`PS2X_HLE_ENV=0`); now no hatching, 17.5% - the rest edges, where the car had
  settled a fraction of a pixel elsewhere in the other run (two shots of one run: 8.9%). It was there at every
  resolution and with either reflections setting.

**Pixel centres** (found from the copies above, fixed 2026-10-23): the GS samples a pixel at its integer position,
D3D at +0.5. Our renderer had drawn without the offset, so the copies (u = x + 0.5) read halfway between two texels:
the shown picture and the motion-blur feedback were averaged with their neighbours every frame - visibly softer than
the PS2 (barbed wire and fences smeared at 640x448). NATIVE_RENDERER.md "Post effects".

**Evening black frames (fixed 2026-10-23)**: between about 20:00 and 22:15 most frames came out black -
everything but the last text - with normal draw counts, native and VU path alike. Found by dumping the render target
after every full-screen draw (`PS2X_HW_DUMP_STEPS`): the scene in FBP 140 was fine until the bloom was added back
(step 6) and then 0 - the GPU copy of FBP 140 had been thrown away mid-frame. Cause, in our HW renderer, not the
game:
- In the evening the game uploads a 512x512 8-bit texture to block 8960 (page 280 = the Z-buffer area; Z is no
  longer needed by then). It also uploads a 16x16 CLUT at block 13588 (page 424, inside the bloom buffer FBP 420)
  and streams textures into the VRAM around 420 all the time (~6000 small uploads a second). VCS reuses VRAM freely.
- The renderer drops a render target (forgets its GPU copy) when an upload touches its pages. FBP 140 was tracked
  24 page rows tall (pages 140-380) instead of 14 (140-280), because the sky gradient's vertices reach y 738 and
  the height was taken from vertices, not from what the scissor (0..447) lets the GS write. So the Z-area texture
  "hit" the picture and dropped it. FBP 0 likewise stayed 32 rows tall after the boot-time clear of all VRAM.
- Fix (gs_hw.cpp `noteTarget`, `shrinkTargets`): a target's height is the last scissored line it can be drawn to;
  heights shrink back to what was drawn in the last 300 frames. Now 19:30-22:45 show a picture with the night
  bloom, and no target is dropped by the Z-area texture. A regression check (`tools/regress.py`, step "evening")
  keeps it fixed.
- Still dropped (as before): the bloom buffers FBP 420 / 384 when textures are uploaded around them, and the Z-clear
  view FBP 280. Copying uploads into targets block by block (`PS2X_HW_PATCH_TARGETS=1`) is exact but costs ~200 ms
  a frame with VCS's upload rate; it needs lazy patching (resolve only when the target is read) - milestone 3.

### 6h. The VU1 clipper and native drawing (GON_C3, 2026-10-23)

Found by the full mission smoke test: in mission 94 (`GON_C3`) the poolside cutscene showed the ground as black /
fog-blue on the native path, dim brown on the VU1 path (`PS2X_HLE=0`). `PS2X_HLE_VERIFY=1` was clean (26.5M
fast-path vertices exact, every cull decision right), and drawing only the *clipper* packets on the VU1
(`PS2X_HLE_CLIPPED`, now the default) reproduced the reference - so the difference is the GPU clipping that native
drawing used for packets the VU sends through its clipper. Not the cause (each tried and reverted): the GIF tag
(the kick's tag 49 is right - tag 50 is the second lit pass's, routine 0x2b2 = byte 0x1590, PRIM 0x20c: context 2,
untextured; stage table 0x19 always ends with 0x2b6 = 0x15b0, tag 49), perspective-correct ST, perspective-correct
depth, and the near / far clip planes.

The VU's clipper path, read from vu1_code_full.txt and reproduced bit-exactly in `src/game/vcs_vu_clipper.cpp`
(milestone 3, 2026-10-23):
- **Clip test 0x0c38** (all vertices, at least 6) writes per vertex three qwords to the output buffer: ST from the
  texture matrix *not* divided by w, with the clip-space w in lane w; the default colour (qword 51); the clip-space
  position (folded matrix 24-27). The 12 clip flags (plain in bits 0-5, guard band x 65 in bits 6-11) go into the
  input position's .w.
- **0x11f8** fog (when 52.y bit 1): F = clamp(53.w * w + 53.z, 0, 255) into the position's .w (w stays in the ST
  qword). **0x13d8** runs the backface pass 0x1440 when 52.y bit 0 (not reproduced: such packets stay on the VU1;
  none seen). The prelit colour stage then writes integer RGBA as on the fast path.
- **Kick 0x2b6 -> 52.z = 711 = 0x1638**, the per-triangle clipper. Tag 49's **w lane holds a second upper half with
  PRIM 0x7d** (triangle fan, IIP TME FGE ABE); the clipper builds its tags from it (y lane = 49.w). Qword 58 is an
  empty GIF tag (NLOOP 0, EOP) it kicks before every triangle - a sync, draws nothing.
- Per strip triangle (i, i+1, i+2): skip when the third vertex has ADC (0x8000) or all three share a plain flag;
  when no vertex crosses the guard band (flags & 0xfc0 = 0), emit the three as they are (0x23c0); otherwise copy
  them (colour as float) into a ping-pong buffer (66+1 / 111+1, four qwords per vertex) and clip:
  - planes (a x + b y + c w + d, from qwords 64..59): w > 0.3 (near, flag 32, routine 0x1b10), w < 2000 (far, flag
    16), y = -w, y = w, x = -w, x = w (flags 8, 4, 2, 1; 45-degree planes, routine 0x1f68) - each only when the
    polygon's OR of flags has its bit; inside / outside by the flag bit, intersection t = d0 / (d0 - d1), every
    lane of ST+w, colour and position lerped (a * (1 - t) + b * t, the inside vertex first), flags recomputed;
  - after the near plane, colours are multiplied by w (perspective-correct interpolation) and divided again when
    emitted (0x2608; after the near plane alone 0x2520 emits them undivided);
  - rejected when the AND of the output flags is non-zero; emitted as soon as no guard-band bit of a later plane is
    set (masks 1984, 960, 448, 192, 64, 0) - the GS scissor handles the rest.
- Emit: viewport matrix 12-15 applied to (x, y, z, w), / w, FTOI4 with the fog in F; STQ = ST / w; colours FTOI0
  after + 0.001. One GIF packet per polygon (fan, NLOOP = vertex count, EOP).

Checked with `PS2X_HLE_VERIFY=1` against the VU1's own XGKICKs (`runtime/ps2_vu1_tap.h`): GON_C3 98,906 clipped
packets / 1,199,117 GIF packets, the reference scenes 143,963 / 2,837,560 - all exact (ST, Q, RGBA, XYZF2; STQ.w is
not read by the GS). Native drawing hands those packets to the GS as PATH1 (`PS2X_HLE_CLIPPER=0` = the VU1; the
GPU clipping that drew the ground black is `PS2X_HLE_CLIPPED=1`). Cost over the reference scenes, means per
section: flyover render 14.6 ms (GPU clipping 14.1, VU1 17.7), cutscene 11.8 (11.3, 14.5), gameplay 5.9 (5.6, 7.6);
frame time at the 30 fps cap again. The intro office, which the stage-5 notes called black on the VU clipper, draws
correctly on it.

### 6i. RSL submission: how a frame's packets are built (2026-10-24, docs/RSL_SUBMISSION.md phase 0)

Found by decompiling the candidates (`tools/eedecomp.py`, headless Ghidra on the analysed EE project; output in
`build/analysis/decomp/`), a scan of the code for the packet buffer object, and two runtime measurements:
`VCS_TRACE_RSL=1` (before-hooks on every function that moves the cursor; bytes per function per frame,
`src/debug/rsl_trace.cpp`) and `PS2X_CHAIN_CENSUS=1` (every VIF1 chain tag by where it sits, its id and where its data
comes from).

**The packet buffer** is an object at `0x520F90`: +0x14 the half in use (two halves of 0xE6670 bytes from +0x20),
+0x18 the DMA cursor growing up from the half's start, +0x1C a data pointer growing down from its end.
`FUN_00476770` = bytes used (both ends), `FUN_00478628` = bytes free (checked before each write). About 33 functions
write it (the scan: `0x2F0360..0x2FB690`, `0x1CEF18`, `0x266868`, `0x2A92C0`, `0x2ABF68`, `0x32CD60..0x32D880`,
`0x40C430`, `0x40F6C8`).

**State, then draw.** RSL keeps render state in memory and writes it into the buffer only when a draw needs it:
- Matrices: blocks at `0x520860..0x520B8C` (view / projection / object, with dirty flags); `FUN_002F7620` computes the
  camera's. `FUN_002F8710` is the **state flush**: every dirty block as CNT + UNPACK into VU1 memory. Small setters
  upload single constants directly: `FUN_002F7090` (3 qwords at VU 0x2c = 44-46, the texture matrix),
  `FUN_002F9FA0` (one vector), `FUN_001CEF18` (3 qwords at VU 0).
- GS registers: queued as A+D pairs at `0x729510`, count at `0x488308`; each draw (and `FUN_002F7B30` on its own)
  sends the queue as one DIRECT GIF packet (CNT, `0x51` DIRECT, tag `0x1000000000008000 | n`).
- Textures: the texture bind `FUN_00408F30` -> `FUN_00317FB8` (material) -> `FUN_002F62B8` / `FUN_002F6A78` queue
  TEX0 / CLUT state and, when the raster is not resident, its upload: `FUN_003298D8` keeps a binary tree of transfer
  headers (nodes of 0x70 bytes from `0x6EE3F0`, pool at `*0x488760`, used / max `0x4CD58C` / `0x4CD588`: a cached
  BITBLTBUF / TRXPOS / TRXREG / TRXDIR packet per destination) and writes two REF tags - the header packet and the
  image - both sent as VIF DIRECT (PATH2).
- **Texture streaming** (2026-10-24, `FUN_002F62B8` decompiled; `PS2X_HW_UPSTATS=1`): `FUN_002F62B8(slot, psm,
  log2 w, log2 h, mip count, ..., source address, flags)` uploads a raster into a fixed VRAM slot - base
  `*(0x742B30 + slot * 8)`, each further mip at the next 64-block boundary - and skips everything only when the slot's
  key `0x742B50[slot]` (psm, sizes, mips, source) is unchanged. Flag bit 0 per mip: T8 uploaded as CT32 (and T4 as CT16)
  at half width / height - the RAM data is laid out for that. It then queues TEX0 (with the CLUT) / TEX1 / MIPTBP1 /
  MIPTBP2 for the draw. The texture's CLUT is uploaded with it, so while driving every bind uploads texture + CLUT
  (~390k uploads / 5 s, nearly all the same slots again). The header packet ends with the IMAGE GIFtag; the pixels
  follow in the next DIRECT: a REF straight to the raster in RAM whose VIFcodes are `NOP; DIRECTHL n` with n = its
  qwc (how docs/FULLY_NATIVE.md step 3d names textures by raster). T4 textures (the radar tiles among them) are sent
  as CT16, and their CLUT goes into the same GS page right after (other blocks).
- **Draws**, each starting with the state flush and the GS-register queue:
  - `FUN_002F7D58(packet)`: a **model instance** - CALL to the model's prebuilt packet in the model heap (444 calls a
    frame while driving); `FUN_002F80A0(packet)` the same shape (a variant);
  - `FUN_002F7EB0(addr, qwc)`: **world geometry** - REF to a sector's prebuilt packet in the streamed cells (called by
    the sector draw `FUN_002409C8`, whose texture / material setup is itself cached: the first frame copies the
    setup packet into a block on the heap at `0x6F3DB8`, later frames CALL it);
  - `FUN_002F8250(...)`: REF with its own UNPACK / MSCAL (immediate geometry);
  - `FUN_002FB9D0` -> `FUN_002FB690`: **Im2D** (the 2D primitives of 6f: CNT + DIRECT, vertices converted from the
    16-byte Im2D format; 515 calls a frame while driving).

**Measured** (one bench run, i7-7700K, 60 fps cap; per frame):

| | standing in the city | driving (AI car) |
|---|---|---|
| bytes built in the packet buffer | 90-150 KB | ~470 KB |
| VIF1 chain | 720-1,300 tags, ~33-48k payload qwords | ~9,600 tags, ~294k qwords (~4.7 MB) |

Driving, by function (bytes are charged to the hooked function entered last, so a draw's own CALL / REF lands on
`FUN_002F8710`, which every draw enters first): `2F8710` 848 calls / 135 KB, `2FB690` 515 / 125 KB (2D),
`2F62B8` 326 / 64 KB (textures), `2F7090` 304 / 33 KB, `2F7908` 238 / 23 KB, the rest < 20 KB each. The chain while
driving: REFs from cell packets to data in the `0x6EDC70..0xCB7A80` range 78k qwords, the per-frame REFs into the
model heap 55k, cell geometry 34k, CALLed model packets 31k, per-frame CNT data (2,250 tags) 16k, VU1 code (REFs to
`.text`) 8k. **About 10% of what VIF1 receives is built each frame; the rest is prebuilt** (cells, model heap,
cached blocks).

Game thread while driving (`VCS_PROFILE=5`, `VCS_PROFILE_GUEST_FILE`, the two drive windows: 70% guest code, no
waiting): the RSL range `0x2F0000..0x2FD000` 12.5% of samples (the packet emitters 10.1%), the world sector walk 1.5%,
plus `memmove` 3.8% (the runtime flattening the ~4.7 MB chain when it is kicked) - **about 17% of the game thread,
~3 ms of a ~19 ms frame**, goes into building and handing over packets. The rest is spread thin (no other function
above 2.3%).

**Coverage of the draw functions** (docs/RSL_SUBMISSION.md phase 1a, `VCS_RSL_SHADOW=1`, `src/debug/rsl_shadow.cpp`):
before-hooks record every call of the draw functions with its argument and the cursor at entry; as the runtime copies
the frame's chain (`runtime/ps2_chain_observer.h`) each packet-buffer tag is placed in the record whose range holds
it. Every draw wrote exactly its own tag - a model instance a CALL to its packet, a world draw a REF to its geometry
(address and qwc): city spot (1325, -325) 394 model / 42-47 world draws a frame, driving 495 / 79 plus 19.5 immediate
(`FUN_002F8250`) - **all matched**. The only VU1-bound tags outside a draw's range (7 a frame standing, 14 driving)
are state: at the frame's start `FUN_002F53D8` and `FUN_002F9FA0` CALL the camera object's packet (`0x16E7B90`,
object at `*0x4882DC` + 0x10), the sector draw `FUN_002409C8` CALLs its cached setup blocks, one CALL follows a
`FUN_001CEF18` upload. The blocks allocated from the top of the half (+0x1C) hold only RET tags (the ends of CALLed
per-frame blocks). All 32 functions that store the cursor (a scan of the code following register copies) are hooked.

**What a draw carries in state** (`FUN_002F8710`, the flush every draw runs first; dirty bits in `0x4882A0`):
bit 0 CALL the current object's packet (object `*0x4882A4` + 0x10) and its plug-ins' callbacks (object + 0x114 list,
+0x48); bit 1 CALL `*0x4882A8`; bit 2 three qwords from `FUN_001CFAE0(object + 0x134, ...)`; bits 0 / 4 with 0x200 /
0x400 MSCAL 0x4A / 0x75 (the setup programs 0x0250 / 0x03A8, 6d); bit 0x2000 CALLs from the table at `0x742AB0`;
bit 8 UNPACK 5 qwords to VU 49-53 (the GIF tags, colour, flags, fog) from `0x742AE0`; bit 0x1000 UNPACK the viewport
(VU 12-15) from `0x520920`, MSCAL 0x8F (setup 0x0478), the guard band (VU 65) from `0x520AC0`.

**Where a draw program's VU state comes from** (phase 1b, `VCS_RSL_SHADOW=1`: each MSCAL of 0x0030 / 0x02C0 is tied to
the draw whose stream started it by its offset in the copied chain, and the VU memory it starts with is compared with
the draw's RSL state snapshotted at the draw call; the map below found from `VCS_RSL_SHADOW_DUMP` samples):

| VU qwords | what | RSL source | same as the RSL source |
|---|---|---|---|
| 0-3 | object matrix | `0x520860` | 85-97%; the rest whole matrices the chain itself uploads (object packets, cell data) |
| 4-11 | camera matrices | `0x5208A0`, `0x5208E0` | 100% |
| 12-15 | viewport | `0x520920` | 63-98%; the rest a depth range (rows 14-15) some model packets upload, which stays for the draws after them |
| 32 | camera position | `0x520990` | 100% |
| 34-37 | setup slot table | render context (`*0x4882A4`) + 0x60 | 100% |
| 49-51, 53 | GIF tags, colour, fog | `0x742AE0` | 100% |
| 52.y | flags | `0x742AE0` + 0x34 | 100% (52.x / .z are written per packet / by the programs) |
| 59-64 | clip planes | `0x5209A0` | 100% |
| 65 | guard band | `0x520AC0` | 100% |
| 16-31 | view, clip and window matrices | computed by the setup programs (6d) from the rows above | - |

Every differing value is accounted for (bench run: city spots and the drive, 0.000% unexplained): uploaded by the
draw's own stream (its state flush, setters, its packet), carried over from an earlier draw (VU memory persists), or a
whole block uploaded earlier in the chain. World draws match the RSL state completely; model draws add their packets'
own state. The "render context" (`*0x4882A4`) is not a per-instance object: a few values recur (`0x16EEEC0`,
`0x16EF040`, `0x16EF1C0`); the per-instance matrix is the block at `0x520860`.

**Sectors cache their own packets** (2026-10-25, `FUN_00240ED8` read from its decompile; found when packet-buffer
tags turned up in the chain of later frames). `FUN_00240ED8(level, sector entry)` draws a sector through
`FUN_002409C8(level, sector, pass)`, and the first time a sector is drawn in the caching branch (the frustum test
`FUN_002F7528` not 2, `*0x487484 >= 60.0`, the entry's cache word `entry + 4` still 0) it notes the cursor, lets
`FUN_002409C8` write the sector's packets (its material setup, the GS registers and every world draw's flush, GS packet
and REF), puts a RET after them, copies the whole range into a block allocated from the pool at `0x6F3DB8`
(`FUN_002BC730`, copied by `FUN_0045CE10`), stores the block in `entry + 4` and draws it with `FUN_002F7D58(block)` -
a model draw of the copy. Later frames only make that model draw: the sector's packets as written on the first frame
are sent again for as long as the block lives. The caching call of `FUN_002409C8` returns to `0x241060`. (When the
pool has no room the sector is drawn a second time by a plain call and the first copy's packets stay in the buffer.)
`FUN_002409C8` itself caches each material's setup the same way (texture bind, `FUN_002F7B30`'s GS packet) into a
block at `entry + 4` of the material and CALLs it on later frames: the cursor noted, `FUN_00408F30` called from
`0x240D14` (returns to `0x240D1C`), `FUN_002F7B30` from `0x240D1C` (returns to `0x240D24`), the range copied by
`FUN_0045CE10` at `0x240D9C`. Code that writes something frame-specific into
the packet buffer while a sector is cached therefore has it sent again in later frames - the draw items of
docs/FULLY_NATIVE.md step 4c stay packets there.

**A world block** (the REF payload of `FUN_002F7EB0`, sector geometry in the streamed cells; listed from a RAM dump,
2026-10-24) is one shape throughout: per packet `UNPACK V4-32 x1 -> TOP+0` (the header: count, nloop), `STMASK`,
`STROW`, `UNPACK V3-16 x n -> TOP+1` (positions, masked: w from ROW), `STMASK`, `STROW`, `UNPACK V2-8 usn x n -> TOP+0x48`
(UVs, masked), `UNPACK V4-5 x n -> TOP+0x8F` (colours), `MSCAL 6` (program 0x0030) - no constants; everything else the
world program reads is VU-resident state from the draw's flush (6d table 0x19). Sizes seen: 208-2,340 qwords, packets
of up to 70 vertices. Phase 2 draws these from recordings (docs/RSL_SUBMISSION.md).

**A model packet** (the CALL of `FUN_002F7D58` / `FUN_002F80A0`; decompiled with `tools/eedecomp.py`, packets listed
from a RAM dump and checked by the phase 2 recorder, 2026-10-24):
- Both functions run the state flush, write the queued GS registers (`0x729510`, count `0x488308`) as a
  `CNT` + `DIRECTHL`, then `CALL a0` with qwc 0 and VIFcodes 0 (`a0 << 32 | 0x50000000`). `FUN_002F80A0` first CALLs
  the packet at `*0x48830C` when bit 31 of the dirty word `0x4882A0` is set (and clears it) - a state packet shared
  by the draws after it.
- The CALLed packet is a sub-chain, not one block: up to ~64 tags (`CNT` with inline data, `REF`s into the model
  heap - e.g. 6-qword constant blocks shared between packets - and a closing `RET`); single-packet models are one
  `RET` with its payload. VIFcodes seen: FLUSHE, UNPACK V4-32 (constants: matrices, the depth range of 6i's VU table
  rows 14-15), DIRECTHL (GS registers), STMASK / STROW, UNPACK V3-16 / V2-8 / V4-5 / V3-8, STCYCL, MSCAL 0x0030
  (most), 0x0478 (setup) and 0x02C0 (re-draw).
- **Fields an UNPACK leaves alone**: an unmasked V3 / V2 UNPACK writes only x y z (x y) - w keeps what VU memory held
  (the runtime's VIF interpreter; not checked against hardware) - and masked UNPACKs leave write-protected
  fields (mask 3). Skinned packets rely on it: two recordings of the same packet bytes differed only in such a w
  (`0x802A` / `0x801A`), left by the packet drawn before.
- **Other CALLs** in the packet buffer: packets at `0x1FDA020`-`0x1FDA120` (320-1,088 bytes) are rebuilt every frame or
  every other frame; a few state packets in the `0x16EExxx`-`0x16EFxxx` render-context blocks (6i above) use VIF BASE.
- Volume at city spot (-700, -500), per 10 s: 248k `FUN_002F7D58` CALLs, 106k `FUN_002F80A0` CALLs, 89k other CALLs,
  61k world REFs; ~1.29M draw program MSCALs among them.

**Texture uploads** (2026-10-25, from the decompiles of `FUN_003298D8`, `FUN_002F62B8`, `FUN_002F6A78`; native as
reference ops since FULLY_NATIVE.md step 5b):
- `FUN_003298D8(slot, psm, log2 w, log2 h, bytes, source, dest)` writes **two REFs into a 32-byte slot its caller
  reserved**: one to the destination's transfer header (qwc 6, VIFcodes FLUSHE, DIRECTHL 6) and one to the pixels
  (qwc `bytes / 16`, VIFcodes NOP, DIRECTHL `bytes / 16`). The header is a 0x70-byte node of a binary tree rooted at
  `0x6EE3F0`: key at +0x60 = `(dest >> 6) << 48 | (psm & 0xFFFF) << 32 | (h & 0xFFFF) << 16 | (w & 0xFFFF)` (compared
  unsigned; smaller keys left at +0x68, larger right at +0x6C), the packet at +0x00: GIFtag `0x1000000000000004` A+D,
  BITBLTBUF (0x50), TRXPOS (0x51), TRXREG (0x52) from the sizes, TRXDIR (0x53) and the IMAGE GIFtag
  (`bytes >> 4 | 1 << 59`). A missing node is made from the pool at `*0x488760` (used / max `0x4CD58C` / `0x4CD588`);
  with the pool full both REFs are written empty (qwc 0).
  On the found path (2026-11-02, from the recompiled code's disassembly) it writes exactly: +0 the header REF
  (`0x30000006`, node), +8 `0x10000000` (FLUSHE), +0xC `0x51000006`, +0x10 the pixel REF (`bytes >> 4 | 0x30000000`,
  source), +0x1C `bytes >> 4 | 0x51000000`; +0x18 is left alone. Besides the slot only its own stack frame (the key at
  sp - 0x20, the search direction at sp - 0x18, `$s0` saved at sp - 0x10); no calls; it leaves `$v0` = the pixel REF
  dword, `$v1` = `0x51000000`. The recompiled tree search can leave for the EE scheduler at its loop's back edge and be
  resumed later (a check right after the call saw a few hundred of 3.2 M calls unfinished). While driving it runs
  40-70k times a second, nearly all of them while a material cache is filled (the RSL item path's "a cache being
  filled", so the step 5b hook calls the original). Doing those natively was byte-exact (3.2 M calls compared) but made
  the cruise hitch more (PERFORMANCE.md 28) - not kept.
- `FUN_002F62B8` (the bind into a VRAM slot) reserves 32 bytes per mip level and calls it for each (128 bytes and
  `FUN_00266608` instead when `*0x488318 == 0` - not seen), then writes a CNT 5 with DIRECTHL 5 (A+D: TEXFLUSH, MIPTBP1,
  MIPTBP2 for the slot, register 0x42, TEXFLUSH) at the cursor, and queues TEX0 into `0x4882E0 + slot * 8` with the
  dirty bits. `FUN_002F6A78` (the CLUT) reserves 32 bytes for one call (CT32 16x16 or 8x2 by the palette size) and may
  write a CNT 2 (A+D: register 0x42, TEXFLUSH).

**Im2D's packet writer** `FUN_002FB690(prim, n, vertices, indices, context, screen)` (2026-10-25, from the recompiled
code's disassembly; its only caller is `FUN_002FB9D0`, which does not touch the packet after it): nothing while
`*0x488398` is set; else one CNT of 3n + 1 qwords whose VIFcodes are NOP, DIRECT 3n + 1. The GIFtag: NLOOP n, EOP,
PRE, PRIM = prim | IIP | TME (when the context's texture entry `0x6EDCBC + context * 4` is set) | ABE | CTXT (context << 9), NREG 3, REGS
`0x512` (ST, RGBAQ, XYZ2). Per vertex (16-byte Im2D vertices, through the index list when there is one): ST = the
16-bit u / v * 2^-15 with Q 1.0 (kept from the vertex before when untextured), RGBA from bytes 4-7 with alpha halved
(every channel halved while `*0x488370` is set), XYZ2 = ((x + 0x6C0) << 4) - 8, ((y + 0x720) << 4) - 8 from the
16-bit coordinates (or x << 4, y << 4 when `screen` is set) and Z = the 32-bit word at +0xC through int -> float ->
int. The HUD layer draws these (NATIVE_RENDERER.md "HUD layer"); since FULLY_NATIVE.md step 5c they reach it as ops.

**The frame's fixed structure** (2026-10-25, `PS2X_DUMP_CHAIN=<n>` - every tag of one kick - read with the census).
The chain starts in the static root list (`0x480D20` / `0x480DE0`, 6a): CALLs to fixed packets in `.data` around
`0x480EA0`-`0x481760` that send GS setup (CNT + DIRECT), VU1 setup (CNT STCYCL + UNPACK, NEXT, CNT MPG - VU1
microcode - and RET with an MSCAL) and finally a NEXT into the packet buffer's half. **Render-context packets**
(CALLed by the state flush, bits 0x1 / 0x2 / 0x2000; in the model heap and the heap) open with a REF whose VIFcodes
are **BASE / OFFSET** (VU1's double buffer), then CALL a block of **MPG REFs into `.text`** (the draw programs: e.g.
five of 128 / 112 qwords from `0x2AC130`, one of 27 from `0x25E890`, three from `0x368730`) and end with a REF of the
context's matrices (STCYCL, UNPACK) and an MSCAL. Every frame re-sends the same microcode (the runtime copies it only
when it differs). The Z clear (6a: 40 column strips) is a VU1 program in the chain, run natively (`zclearProgram`,
`src/game/vcs_hle_world.cpp`).

**The other packet writers** (2026-10-25, step 5d of FULLY_NATIVE.md; callers from the recompiled code's `jal`s, shapes
from decompiles and the census of what each writes): `FUN_002F8250` is **Im3D's submit** (called by `FUN_002FC2E8` /
`FUN_002FC838`, `FUN_002FC210` writing the vertices): it runs the state flush, then REFs the vertices with an UNPACK
and an MSCAL. `FUN_0040F6C8(vu, src)` (called by `FUN_0040F798`) writes one CNT with a 9-qword UNPACK and returns 9;
`FUN_002A92C0(program, block)` (called by `FUN_002A9538`) writes a CNT UNPACK, a REF to the block's data with an UNPACK
and an empty REF carrying an MSCAL - immediate geometry with its own program. `FUN_0040C430` and `FUN_00266868` have
no direct callers (reached through function pointers - plug-in or pipeline callbacks). `FUN_002F0360` and
`FUN_0032D880` (which calls `FUN_0032D480` / `FUN_0032D7C8`) are called from `FUN_001ACE40`; `FUN_002F39D8` from
`FUN_0035C9E0`, `FUN_002F3DD0` from `FUN_002F4080`, `FUN_002F5520` from `FUN_0018F1C8` / `FUN_0018F450`, `FUN_002ABF68`
from `FUN_002AC048`. None of them patches its packets after returning (checked: every captured region is unchanged
at the kick).

**The state setters** (2026-10-25, decompiled before / read from the recompiled code's disassembly comments; native as
state ops since FULLY_NATIVE.md step 5a):
- `FUN_002F7908` and `FUN_002F7B30` are the same code: queue FOG (6) / FOGCOL (7) / registers 0x14 / 0x15 by the
  dirty bits 0x80 / 0x100 / 0x20 / 0x40 (values at `0x4882E0` / `E8` / `F0` / `F8`), clear bits 0x1E0, and when the
  queue is not empty send it as the draws do (CNT n + 1, FLUSHE, DIRECTHL n + 1, GIFtag `0x1000000000008000 | n`, the
  pairs) and empty it.
- `FUN_002F7090(m)`: CNT 3, FLUSHE, UNPACK V4-32 x3 -> VU 0x2C, the three qwords at `m` (the texture matrix, VU
  44-46; with too little room it writes them through a null pointer).
- `FUN_001CEF18(vu, m)`: CNT 3, FLUSHE, UNPACK V4-32 x3 -> VU `vu` (the code word `vu | 0x6C030000`), the three
  qwords at `m`; returns 3. No room check.
- `FUN_002F9CE8()`: CNT 0 with NOP, FLUSHA.
- `FUN_002F9FA0(x, y, z)` runs the flush, then an UNPACK of a vector computed with float divides (`/ 65535.0`,
  `* -32768.0`); `FUN_002F53D8(...)` the frame's camera packet: CNT 0 (STCYCL 1 1, FLUSHA), CALL `*0x4882DC + 0x10`,
  dirty word `0x3E1F`.

**The state flush** `FUN_002F8710` (decompiled with `tools/eedecomp.py`, 2026-10-24; native in
`src/game/vcs_rsl_native.cpp`, byte-exact against the original). The dirty word `0x4882A0`, in the order written:
- 0x1 render context `*0x4882A4` changed: `CALL context+0x10`, then each plug-in on the context's list (head
  `context+0x114`, end `context+0xB0`, next `+0x64`) with a callback at `+0x48` is called (args at `+0x54` / `+0x58`);
  0x2: `CALL *0x4882A8`; 0x4: `FUN_001CFAE0` -> UNPACK of 3 qwords; then the plug-ins' `+0x4C` callbacks (bit 0x1) or
  `+0x50` (bit 0x10 alone); 0x11 unless 0x600 are both set: MSCAL 0x75 / 0x4A (the ones bits 0x400 / 0x200 do not
  send themselves).
- 0x2000: three CALLs from the table `0x742AB0[*0x4CD57C]`; 0x8: UNPACK V4-32 x5 -> VU 0x31 from `0x742AE0`;
  0x1000: viewport `0x520920` -> 0x0C (4 qw, MSCAL 0x8F) and `0x520AC0` -> 0x41; 0x800: `0x5208E0` -> 0x08 (MSCAL
  0x8F) and lights `0x5209A0` -> 0x3B (6 qw); 0x400: `0x520990` -> 0x20 and `0x5208A0` -> 0x04 (MSCAL 0x83); 0x200
  (when `*0x4882B0 == 0`): the instance matrix `0x520860` -> 0x00 (MSCAL 0x3C), or a REF to `*0x4882B8` instead.
- GS registers to the queue `0x729510` (`{value, register}` pairs, count `0x488308`; the draw sends them as a
  `CNT` + `DIRECTHL` right after the flush): 0x80 FOG (6) `0x4882E0`, 0x100 FOGCOL (7) `0x4882E8`, 0x20 register
  0x14 `0x4882F0`, 0x40 register 0x15 `0x4882F8`. The word is left with bit 31 only.
- **The plug-in callbacks** (2026-10-25, `VCS_RSL_PLUGIN_LOG=1`: which callbacks the flushes would call, while
  driving; the callers' code read from the recompiled functions): only `+0x50` callbacks (bit 0x10 without 0x1) occur,
  called as `cb(node[+0x34], node[+0x54], node[+0x58])` in the list's order, after the CALLs of bits 0x1 / 0x2 and before
  the MSCALs; their return values are not used. Four functions: `0x1CEF90` = `FUN_001CEF18(vu, src)` (CNT 3: 3 qwords
  -> VU `vu`), `0x40F798` = `FUN_0040F6C8(vu, src)` when the word at `src + 0x90` is set (CNT 9: 9 qwords, and the word
  cleared), `0x2A9538` -> `FUN_002A92C0` and `0x2F4080` -> `FUN_002F3DD0` (immediate geometry with REFs and their own
  program). The first two are ~85% of the callback flushes; the native flush writes them since FULLY_NATIVE.md 5f.
- **Inside a draw, by return address** (2026-10-25): a hook cannot tell "inside a draw" from "after it" by the guest
  stack pointer alone - a draw's caller often calls a helper next, whose own draws run deeper on the stack than the
  first draw did. What runs inside a draw is called from the draw function itself (`FUN_002F7EB0` 0x2F7EB0-0x2F8024,
  `FUN_002F7D58` 0x2F7D58-0x2F7EAC, `FUN_002F80A0` 0x2F80A0-0x2F8250), its flush (`FUN_002F8710` 0x2F8710-0x2F937C),
  the callback wrappers (`0x2A9538`, `0x2F4080`, `0x40F798`, `0x1CEF90`) or `FUN_001CFAE0`: a hook is inside a draw
  when it is deeper on the stack *and* its `$ra` lies in one of those (bounds from `game/vcs/functions.csv`). With
  stack depth alone every later draw of the caller's helper counted as "inside" (items fell from ~31k to ~12k per 10 s
  while driving).
- **Emitters draw models** (2026-10-25): some captured emitters call the RSL draw functions inside them (the draws run
  the original there: their packets belong to the emitter's region). The draws' tags then sit inside the emitter's
  region, in the order the draws were made. A region that takes such a tag into an item must also drop the draw from
  the frame's draw list - the walker matches the list against the chain's tags in order, and one missing tag puts it
  out of step for the rest of the frame: no model packet is ever learned (`not known`), and standing at Fort Baxter no
  model draw became an item at all.
- **The texture binds' own packet** (2026-10-26, `VCS_RSL_CENSUS=2` and a dump of the payloads): after its uploads
  (`FUN_003298D8`, called at 0x2F660C), `FUN_002F62B8` writes a `CNT 5` + `DIRECTHL 5` itself (0x2F66A4 on: reserves
  0x50 bytes after `FUN_00478628`'s free-space check) - an A+D GIF tag with TEXA (0x3B), MIPTBP1_1 (0x34), TEX2_1 (0x36,
  the CLUT load) and TEXFLUSH (0x3F); values from the bind's locals and the table at 0x742B30. ~80 a frame while
  driving. The binds reserve their upload slots first and fill them through `FUN_003298D8`: a capture must never read
  the buffer between the two (half-filled slots).
- **Callers hold the cursor across calls** (2026-10-26): `FUN_00240ED8` keeps the start of the range it copies into a
  sector's cache across its call of `FUN_002409C8`; moving the cursor back at a hook point inside that call shifted the
  copied range (the frame lost its alpha pass, effects, HUD and post passes). Packets may be taken at any hook point,
  but the cursor may only move back where no caller can hold it - in practice: only for an emitter / draw region
  settled at its own stack level, never for a gap (FULLY_NATIVE.md 5h).
- **The material cache's last packet** (2026-10-26): `FUN_002409C8` calls `FUN_002F7B30` at 0x240D1C+8 (return
  0x240D24) to write the material's GS packet, and copies the material's packets (bind and that GS packet) into its
  cache after it returns - the window covers that packet, so it ends at the next hook point, not at the call.
- The buffer's free space is `0xE6670 - FUN_00476770(0x520F90)` (`FUN_00478628`); with too little the flush writes
  through a null pointer (never seen). While driving ~9% of flushes have plug-in callbacks (skinned / effect
  plug-ins) and ~1% bit 0x4; those still run the original.

### 6j. The helicopter's dust: the heaviest fill in the game (2026-10-30)

Found from a user report (frame time spiking at 3x internal resolution while a helicopter flew low): a 4-star wanted
level brings the police helicopter, and while it hovers near the ground the game draws its rotor dust as **one GS-path
draw a frame of ~1,040 large triangles** (~3,100 vertices, quads as triangle pairs; texture 32x32, bilinear, REPEAT;
blend `Cs*FIX + Cd` with FIX 128 - additive - colour 0x03-0x13; ZTST GEQUAL, no Z write). Measured from an F12 draw log
with every vertex (`PS2X_HW_DUMP_ALLVERTS=1`, triangles clipped to the screen): **60-66 full screens of overdraw**,
~18 Mpixels at 640x448 - on the PS2's GS (~1.2 Gpixel/s textured) about 15 ms, so the effect is heavy on the console
too. A few smaller draws with other 32x32 textures (the same blend, up to ~6 screens) go with it. At 3x internal
resolution in 16:9 (2560x1344) it is ~206 Mpixels a frame through the GS-emulating pixel shader: that, not the CPU, was
the spike (NATIVE_RENDERER.md "The GS bilinear by Gather", PERFORMANCE.md section 15).

How it was found: the perf line showed the render worker and the GS stage mostly waiting (sampling profiles of both
threads: ~85% in a wait), the main thread too (~90% in `ZwWaitForSingleObject`: on the GPU); the overlay's "GPU" figure
is the main thread's submit time, not GPU time. `PS2X_GPU_TIMING=1` (timestamp queries per draw) then put 46 of 61 ms
of a presented frame on `gs draw fbp 140 tex blend`, and per texture key on this one 32x32 texture.

Seen on the way (not the helicopter's doing - the same before it arrives, every frame): the GPU targets of the effect
buffers FBP 420 and 384 are re-created ~4 times a frame. A 16x16 CLUT upload at block 13588 (page 424, inside both
buffers' pages) drops both targets every frame (`PS2X_HW_LOG_DROPS=1`); FBP 420 is then made at the window scale for
the reflection map's 128-wide draws (role windowScale, 4.0 x 3.0 at 3x 16:9), regrown at 3x for the bloom's write-back
(fbw 4), and back again - each a new texture plus a rescaling blit (`PS2X_RHI_LOG_CREATES=1` lists them). The CLUT is only
the first of many: with patching on (`PS2X_HW_PATCH_TARGETS=1`, every upload kept in the target) ~75 uploads a frame
land in the pages of FBP 420 / 384 - the game streams textures into its effect buffers' memory, which is why patching
them all costs so much and why they are dropped. Fixed 2026-10-30 without changing what a target holds (PERFORMANCE.md section 15): one scale per FBP (any
windowScale role there), a dropped or outgrown target's texture reused by the next target of its size (cleared as a new
one), a dropped target re-made at the size it had. The drop itself stays (the reflection map starts from cleared each
frame, as before).

### 6k. Plane trails and RenderWare's Im3D line clipper (2026-10-30)

Found from a user report: long thin white lines across the picture in the morning, starting at the white trails that
planes leave in the sky (seen outside the Little Havana Empire site, 08:28, 16:9 - and at 4:3 too).

- **The trails** (VC's `CPlaneTrails`): six of them at `0x50B5D0`, 0x140 bytes each - 16 points (`CVector` + pad, 16
  bytes) then 16 times (`u32` ms, at +0x100). Drawn by `FUN_00245A28`, which calls **`FUN_00245768` = `CPlaneTrail::
  Render(this, visibility)`**: `CCamera::IsSphereVisible(TheCamera 0x6F44D0, point 0, 1000)`, alpha = visibility * 110,
  a point older than 30 s (`now - time >= 30001`, the clock at `0x4CD104`) gets time 0 and is skipped, the rest go to
  a vertex buffer at `0x709650` (stride 0x18, white, alpha fading over the last 10 s), then `RwIm3DTransform`
  (`FUN_002FBFA8`) and `RwIm3DRenderIndexedPrimitive(2, 0x4873B0, 2 * (n - 1))` (`FUN_002FC2E8`; the static
  indices 0,1,1,2,...). The points are 500-600 units up and sane (read with the rig while the lines showed).
- **Lines go through the EE, not the VU1**: `FUN_002FC2E8` with type 2 loops over the index pairs and calls
  **`FUN_002F95E0`, the line clipper**: each end to clip space (`FUN_001AAA38`, the VU0-macro matrix multiply with
  the camera's matrix at `0x520A80`), clip flags from **`FUN_0032E508`** (`ctc2 $zero, vi18; vclipw.xyz vf1, vf1w;
  cfc2 $v0, vi18`), trivial reject on a shared outside bit, otherwise a cut per plane by bit (`FUN_002F97F0`, plane
  table `0x5209A0`, 16 bytes a plane), then emitted as a PATH2 GIF packet (ST / RGBAQ / XYZ2, `FUN_002F9AA0`).
  `FUN_0032E508` is the only VCLIP in the EE code.
- **The bug was the recompiler's VCLIP**: it set bit 0 for x < -w and bit 1 for x > +w (swapped; the VU sets bit 0
  for x > +|w|, bit 1 for x < -|w|, then y, z) and compared with w, not |w|. A trail segment leaving the view on the
  right was cut at the left plane; the side planes meet at the eye, so the cut point landed next to the camera (w
  0.11 - 0.12, Q ~8.9 in the F12 log) and its projection, far outside the GS's 16-bit coordinate range, wrapped to
  anywhere on screen: a line from the trail across the picture. Fixed in `ps2xRecomp/src/lib/vu_translator.cpp`
  (the VU1 interpreter's CLIP, `ps2_vu1_upper.cpp`, was right); `VCS_SELFTEST=1` checks the flags.
- How it was found: F12 with `PS2X_HW_DUMP_ALLVERTS=1` showed one line draw with one vertex at Q 8.9 and the same in
  every path (compiled / interpreted VU1, `PS2X_HLE=0`, the GS front end), so the game itself sent it; a trace of the
  kicks showed PATH2 and no ADC; `VCS_TRACE_IMMEDIATE=1` (callers of the Im2D / Im3D entries, `vcs_overrides.cpp`)
  named `0x245904` in the trail renderer.

### 6t. Distance fog: where its range and colour come from (2026-11-02)

Found while giving the fog settings (`src/game/vcs_fog.cpp`) a home: read from the recompiled code's disassembly
comments, then measured live with the rig (`fogstate`, `peekf 0x742B28 2`) and `VCS_TRACE_FOG=1`.

- The fog itself is the GS's (6d): per vertex `F = clamp(53.z + 53.w * w, 0, 255)` from the camera-space depth w,
  blended per pixel with FOGCOL. 53.z / 53.w live at **`0x742B28` / `0x742B2C`** (VU 49-53 are uploaded from
  `0x742AE0`, so qword n is at `0x742AE0 + (n - 49) * 16`).
- **`FUN_002F6008(start f12, end f13)`** - the RSL fog-range setter, a leaf: `d = end - start`, 53.w = `-255 / d`,
  53.z = `(start / d + 1) * 255`, i.e. `F = 255 (end - w) / (end - start)`; sets dirty bit 0x8 when either changed.
  Its only caller is the camera's begin-update **`FUN_0018EE48(camera)`**, which also stores the camera at
  `0x486450`, clamps its near plane (+0x78) to >= 0.1, builds the projection (`FUN_0018F4D0`), queues FOGCOL
  (`{colour, 0x3D}` into the GS register queue `0x729510`) from the word at **`0x4E1B30`** through `FUN_002F5FB8`
  (bytes 0 and 2 swapped on the way), then calls `FUN_002F6008(camera +0x80 (fog plane, `FUN_0018F4B8`),
  camera +0x7C (far plane))`.
- The other setters next to it, all on the 0x742AE0 block and dirty bit 0x8: `FUN_002F5D90(on)` 52.y bit 0 (the
  extra pass), `FUN_002F5F10(on)` 52.y bit 1 (**fog on / off**; it also calls `FUN_002F6268(.., 0x20, on)`),
  `FUN_002F5EA0(rgba)` qword 51 (the default colour, one byte a lane, cached at `0x4882B4`), `FUN_002F5E00(f)`
  52.w, `FUN_002F5E30(flag)` 52.x = the transform routine as a VU1 address, `(0x2AC878 or 0x2AC820 - 0x2AC130) / 8`
  = 0x0E9 / 0x0DE (the microprogram's image starts at `0x2AC130`).
- Measured (Vice Point, the user's card): the far plane is 2000 in every weather and hour tried, so the fog is total
  exactly where the draw distance ends. The start is the time cycle's: ~55 at noon (it drifts by ~0.14 a second as
  the hours blend), 22 at 22:00, **-28.6 in foggy weather** (fog already at the camera). Indoors (the Viceport
  safehouse) 53 read 100 .. 1000. One camera calls it (no second range in the trace).
- So scaling the setter's two arguments moves the fog in every renderer path at once (VU1, CPU HLE, the native
  vertex shaders' `nativeFog`, the clipper), with the time cycle's colour; at 100 % the game's own values go in.

### 6u. Fire: GS sprites lost to the pixel shader's depth on D3D11 (2026-11-03)

Reported by the player: no flames at all - the flame-thrower's, molotovs', explosions', burning cars'; their smoke was
there. Reproduced by `tools/fire_check.py` (a car set to health 200, the flame-thrower fired, a molotov thrown; fire
pixels counted) and found with F12 draw logs, a read-back of the depth buffer just before the flame draw, and switches.

- **The fire is GS-path sprites** drawn after the native 3D: the flame texture (64x64, `key 48cd3e4b597ff6e`, the
  decode correct: orange, alpha 0x80) as additive quads - `Cs*FIX + Cd` with FIX 128 (vertex colour ~0x1F, dozens of
  quads adding up) and `Cs*As + Cd` (colour 0xFF, alpha 0x78) - with ZTST GEQUAL, no Z write. The explosion is the same
  kind of sprite.
- **Their Z** is the game's: `FUN_0039FBF0(z) = FUN_002F9F58(z) >> 4` (as a float), and `FUN_002F9F58(z) =
  (A z + B) / (C z)` with A, C, B the GS window matrix's z terms at `0x520A68`, `0x520A6C`, `0x520A78` (the matrix at
  `0x520A40`: x / y scale 426.54 / -426.54, centre 320 / 224, A 166,850, C 1, B 1,849,800 at 4:3 in game) - the same
  mapping as the world's (a flame 3-9 m from the camera: 0.0014-0.0027 of Z24; the ground behind it 0.0016-0.0021,
  the player at ~2 m 0.0034-0.0044). CDraw's near / far (`0x4CD130` / `0x4CD12C`: 0.1125 / 2000) are the camera's.
  So the sprites' depth is right, and on a PS2 they pass in front of what is behind them.
- **Why they vanished**: the D3D11 GS pixel shader wrote its depth (SV_Depth = the interpolated vertex depth, a
  leftover of the GL renderer's precision fix, PERFORMANCE.md 26). With it, these draws failed wherever the shader
  took a bilinear path - the four loads, Gather, the anisotropic hardware sampler - and showed with the nearest and the
  full shader (`PS2X_HW_SPECIALISE=0`), all writing the same SV_Depth from the same interpolant; drawn opaque without
  depth they come out textured. Neither the depth values (forced 0.5 nearer: still gone) nor the post effects
  (`PS2X_HW_POSTFX=0`), MSAA, anisotropy, fog or the aspect changed it; `PS2X_HW_SHADER_DEPTH=0` (the rasterised
  depth, what Vulkan already used) drew the fire everywhere. Why only the bilinear variants lose it with SV_Depth is
  not understood (most likely the driver: an AMD Radeon RX 7700 XT here); the fix does not depend on it.
- **Fixed**: the rasterised depth on D3D11 too (`gs_hw.cpp` `shaderDepth`, PS2RECOMP_PATCHES.md) - the same value with
  a 0..1 depth range, and early depth rejection back on. `fire_check.py` passes: fire pixels in the best frame from
  0-12 to hundreds (flame-thrower) and thousands (molotov).

### 6v. Render lists, small props, and foliage: The 30m GS fillrate clamp (2026-11-06)

Reported by the player: bushes, road signs, rooftop antennas, and building storefront signs still popped in very
close (~20m–30m) even with View Distance extended to 350%–1000%. Reverse-engineering `ScanSectorList` (`FUN_0035fae8`),
`ScanBigBuildingList` (`FUN_0035fed0`), and `SetupEntityVisibility` (`FUN_0035efd8`) uncovered the root cause:

- **The 4 Render Lists**:
  1. `0x742B80`: Transparent List (count at `0x4CD598`, capacity 2000 entities)
  2. `0x744AC0`: Opaque List (count at `0x4CD59C`, capacity 2000 entities)
  3. `0x746C80`: Glass / Reflective List (count at `0x4CD5A0`)
  4. `0x746A00`: List 4 — Fading & Small Clutter List (count at `0x4CD5A4`, capacity **149 entities**)

- **The Return Values of `SetupEntityVisibility`**:
  - `Return 1`: Entity is visible and fully opaque or transparent. `ScanSectorList` routes it to `label_35fc24` (List 1 or 2). There is **no distance clamp** applied.
  - `Return 2`: Entity has alpha-fade delay, alpha foliage, or small clutter flags. `ScanSectorList` branches to `label_35fdd8` (`ScanBigBuildingList` branches to `label_360200`).
  - `Return 0`: Model atomic not found or distance exceeded. If model has clutter/breakable flags (`flags & 0x6000`), `ScanSectorList` also branches directly to `label_35fdd8`.

- **The 30m Discard Trap (`label_35fdd8` / `label_360200`)**:
  ```mips
  // 0x35fdf0: lui $at, 0xC1F0 (-30.0f)
  // 0x35fe18: lui $at, 0x41F0 (+30.0f)
  if (abs(cam.x - ent.x) < 30.0f && abs(cam.y - ent.y) < 30.0f) {
      if (List4.count < 149) List4.append(ent);
  } else {
      goto label_35fe88; // DISCARD COMPLETELY! Never rendered!
  }
  ```
  On the original PS2, Rockstar designed List 4 to protect the GS fillrate: any object requiring alpha blending or small detail clutter was strictly culled if farther than 30 meters from the camera. If an entity entered this branch and was beyond 30m, it was discarded completely from the frame.

- **Why all four reported categories were trapped**:
  1. **Alpha Foliage and Shrubs**: All bushes and foliage models have bit 6 (`0x40` DRAW_LAST) set in `modelInfo->m_nFlags` (+0x3A). At `0x35F728`, `SetupEntityVisibility` checks `flags & 0x40`, calls `SetClumpAlpha`, and immediately returns 2.
  2. **Rooftop Antennas, Satellite Dishes, and Storefront Signs**: Have `flags & 0x2000` (attached clutter) or `flags & 0x4000` (breakables), or entity bit 36 (`bDistanceFade`, bit 4 of `ent + 0x4C`), or model alpha byte (`mi + 0x39`) < 255. `SetupEntityVisibility` returns 2 (or 0 if unstreamed), trapping them at 30m.

- **The Native Fix (`src/game/vcs_distance.cpp` & `src/game/vcs_distant.cpp`)**:
  - In `setupEntityVisibility` (`0x0035EFD8`):
    - When `viewFactor > 1.0f` and `SetupEntityVisibility` returns `$v0 == 2` (fading entity), overrides return code `$v0 = 1` (`SET_GPR_U32(ctx, 2, 1u)`) and clears bit 36 (`bDistanceFade`, bit 4 of `ent + 0x4C`).
    - This routes entities directly to the 2,000-capacity primary opaque and transparent lists (`0x744AC0` / `0x742B80`), completely bypassing the 30m / 65m discard trap in `ScanSectorList` (`FUN_0035fae8`), `ScanBigBuildingList` (`FUN_0035fed0`), and `ScanSectorList_FrustumTriangle` (`FUN_003602f8`).
  - In `atomicFromDistance` (`0x003A52F8`) and `func3A53E0` (`0x003A53E0`), when `viewFactor > 1.0f`:
    1. Enforce `propFloor = std::clamp(180.0f * viewFactor, 180.0f, 400.0f)` for any model with `baseLod <= 80.0f` or `flags & 0x6040u`.
    2. Set model alpha to 255 (`wr8(mi + 0x39u, 0xFFu)`), preventing the 16-frame fade delay that was returning 2.
    3. Clear bit 6 (`0x40`) from `modelInfo->m_nFlags`, preventing `SetupEntityVisibility` from returning 2.
    4. Clear entity bit 36 (`bDistanceFade`, bit 4 of `ent + 0x4C`), preventing return 2.
    5. Fall back to `rd32(atomics)` if the indexed atomic pointer is null.
  - In `largestLodDistance` (`0x003A5380`), add velocity-aware prefetch bonus `std::max(60.0f, speed * 3.5f) * (viewFactor - 1.0f)` so CStreaming loads props and foliage in the camera direction well in advance without flooding the queue.
  - In `process2dEffects` (`0x003C35A8`):
    - Require `rd32(veh + 0x384u) != 0` (valid driver) so parked cars never process 2DFX light coronas. (Earlier notes also hooked `0x002E1140` / `0x002E23A0` as `storeCarLightShadow` / `renderHeadLightBeams`, which are actually `CExplosion::AddExplosion` / `CExplosion::Update` in `0x0051E510`; suppressing them dropped driverless car-explosion audio in `#113`, so `0x003C35A8` alone handles parked-car coronas unless `VCS_LEGACY_EXPLOSION_SUPPRESSION=1` is set.)
  - **Never hook `FUN_0035E590`**: in `FUN_0035E590`, `$f12` is the Z coordinate of the seabed ground plane (`-100.0f`), not a distance. Tampering with it projects rays 20km away and explodes sector scanning to all 2,500 sectors, crippling the CPU and flooding CStreaming.
  - Authenticity: when `viewFactor == 1.0f` (0 on slider, 100% default), zero flags are modified and authentic PS2 culling is strictly preserved.
### 6l. Fire and explosions (2026-11-04, GitHub issue 4)

- Found with the rig (Fort Baxter card, `prime`, teleport to 575,175, ADD_EXPLOSION 0x013C type 1 next to the player)
  and F12 / `PS2X_HW_DUMP_ALLVERTS=1` a second after the blast. The flames are GS **sprites** (6 vertices each in the
  HW renderer, Q 1, the Z of the second vertex) from the 0x02c0 re-draws, made on the CPU (`vcs_hle_world.cpp`): texture
  `48cd3e4b597ff6e` 64x64, ALPHA `0221` (Cs * FIX + Cd, FIX 128: additive), ZTE on, **ZTST GEQUAL, ZMSK 1** (tested,
  never written), Z ~0.0016-0.0036 of the Z24 range a few metres from the camera. The blast's first frame adds a
  fireball (`49584e5615607949` 32x32, also additive, triangles reaching ~2.4 screens past the left edge) and the smoke
  is `6d7b8c6d9cc1201e` (`0101`, alpha blend, dual-source in the renderer). The ground they sort against is the native
  world (vs_world) and the models (vs_lit), whose depth the GPU computes; the sky's pixels keep the frame's depth fill
  (Z 0), so fire that loses to every written depth still shows over the sky - the AMD symptom of issue 4
  (DECISIONS.md 2026-11-04).

### 6m. The pause menu ("frontend"): pages, items, input (2026-11-05)

Found for the menu's keyboard / mouse (`src/game/vcs_frontend.cpp`, CONTROLS.md): RAM reads of the running menu
through the rig (`peek`, the item lists below dumped page by page) and `tools/eedecomp.py` of the routines named here.
- **The manager** at `0x729480` (`FUN_00471400` returns it, built once by `FUN_003b45e8`; `0x4CD7B0` its "made" flag):
  +0 the tab bar's page "MASTER" (items Map_t, Brief_t, Game_t, Stats_t, Controls_t, Audio_t, Display_t), +4 / +8 a
  vector of 29 pages (MAP_PAGE, BRIEF_PAGE, LOAD_PAGE (the Game tab), STATS_PAGE, CONTROLS_PAGE, AUDIO_PAGE,
  DISPLAY_PAGE, CONTROLS_PAGE_WIDE, the load / save / delete slot pages, the Yes / No pages, the result / "...ing" /
  no-card pages), +0x14 / +0x18 the help bars (popups), +0x24 the page shown (s8; -1 none), +0x25 the help bar shown,
  **+0x28 non-zero while the tab bar has the focus** (0: the page has it; `FUN_003b5ba8` = the page with the focus),
  **+0x40 non-zero while the menu is up** (`FUN_003b5130`), +0x4C the draw state (0 on the tab bar: the page shown,
  the tab bar, a help bar; 3 in a page: the page and a help bar - the tab bar is hidden).
- **A page**: +0 its name, +0x1C the name of the item focused when it opens, +0x2C / +0x30 a vector of items, **+0x3C
  the focused item**, +0x18 the input latch, +0x40 the last up / down.
- **An item** (0xF0+ bytes): +0 its name, **+0x10 x, y, w, h** (ints, in the PSP's 480x272 units; w / h are a layout
  box, not the text: the tabs are 100 wide 53 apart), +0x24 visible (byte), **+0x28 the class** (vtable: +0xC is-a,
  +0x14 draw, +0x18 update, +0x2C draw focused, +0x3C input(dir) = `FUN_00411e70`, which runs the direction's
  actions). **+0x6C + d x 0x10, d = 0..6: a vector of actions** for left, right, up, down, select (Cross), back
  (Triangle), getting the focus. An action: +0 type, +4 / +8 a string (begin, end) and more after. Types seen: **0
  focus the item named** (the D-pad's moves between items, all of them - the tabs wrap around: Map left = Stats),
  1 / 2 turn the item named up / down (slider or choice), 3 open a page, 5 open the tab's page (the tabs' select), 6
  back, 7 (scroll lists' focus), 9 / 10 / 14 / 15 / 16 / 20 / 21 / 22 / 23 the game's new / delete / save / load
  steps. The tabs' focus actions (d = 6) are type 3: moving along the tab bar shows each page.
- **Classes**: `0x490A58` text item (tabs, menu lines, choices: +0xEC the number of choices, +0xED the one shown),
  `0x490680` slider (**+0xDC the value 0..1, +0xE8 its steps**: Music / SFX volume 8), `0x4905E8` the map (below),
  `0x48F9A8` scroll list (Brief, Stats), `0x48F4B0` save slot, `0x4905A0` the screen-position frame, `0x48FE10` a
  page's backdrop (0, 0, 480, 272), `0x491F68` the pad picture, `0x48FDC8` radio icons, `0x48F3D8` / `0x48F420` /
  `0x48F468` animated icons.
- **Input**, once a frame: `FUN_003cdff8(page)` asks `FUN_003b5758` for a direction - the left stick past 16 / 26 or the
  D-pad's press (0 left, 1 right, 2 up, 3 down), **Cross's press 4, Triangle's release 5** - and, if none was given
  the frame before (the latch +0x18), runs the focused item's input with it. So a held D-pad moves once: the pad must
  be let go a frame between steps. `FUN_003b5138` (the menu's update): **Start's press opens and closes the menu from
  any page; Triangle's release closes it while the tab bar has the focus** (CPad 0 at `0x5147A8`: +0x22 / +0x52 Start
  new / old, +0x28 / +0x58 Triangle, +0x2A / +0x5A Cross).
- **Drawing**: `FUN_0021f7d8` (each frame) -> `FUN_003b53f8` (the menu) -> `FUN_003cdf20(page)` for each page drawn,
  which calls each visible item's draw (+0x2C for the focused one of the page with the focus); then `FUN_003e0b10` (a
  full-screen overlay, the brightness). Items draw through Im2D in the full 640x448 (x 4/3, y 1.647 of the units), and **that
  drawing is the picture**: the menu's 640x448 coordinates map 1:1 onto the 4:3 area the frame shows it in (the
  presenter's `fitRect(4:3, game aspect)`; in a wide frame the HUD squeeze puts it in the middle 4:3). An earlier note
  here said the picture shows it shrunk to 480x360 (80 + 0.75x, 44 + 0.804y): that was a hidden run's 16:9 letterbox
  inside its 4:3 window (120 / 66 of 960 x 672) read as the game's - and screenshots of a hidden run are 960x672 while
  its window is 640x448. Checked by drawing `menustate`'s boxes over a screenshot (they sit on the text) and by
  `tools/menu_check.py`'s window check. The Save menu a safehouse
  opens (`ACTIVATE_SAVE_MENU`) is this menu on SURE_SAVE_GAME_PAGE, the same layout and no 3D behind.
- **DISPLAY_PAGE** (2026-11-06, the page's items dumped through the rig; built once at boot, the same addresses each
  time the menu opens): Background, the title `UnNamed Asset4` (20, 10), then the rows at x ~248, h 40: `Brightness_MI`
  y 40 (slider, 8 steps), `Subtitles_MI` 65, `wide_scr_MI` 89 (option 14, the game's widescreen, 5a), `RADAR_MODE_MI`
  116, `HUD_MODE_MI` 141, `Trails_MI` 166, `screen_pos_MI` 191 (full width; its select focuses `screen_pos_MA`, the
  screen-position frame at 186, 238). Up / down are type-0 actions naming the row above / below, Screen position's down
  wrapping to Brightness; the page opens on Brightness_MI (+0x1C). An action is 0x24 bytes: +0 the type, +4 a std::string
  (begin, end, 0, capacity end), +0x14 a second one (empty for focus moves). `vcs_frontend.cpp` hides `wide_scr_MI`
  (visible byte 0, the two actions that name it trade strings with its own, the four rows below up by 27) - a swap, so
  each string buffer keeps its one owner.
- **The map item** (`FUN_0026be00`, its update): +0xE4 / +0xE8 the map's offset in units, +0xF0 the zoom (100..580,
  +0x104 / +0x108; it opens at 400), +0x100 the zoom's step a frame (8; L1 out, R1 in while held), +0xF4 / +0xF8 the
  D-pad's scroll. **The D-pad scrolls the offset only while |offset - (240, 114)| <= zoom - 100** (measured at the
  smallest zoom, 392 and 576: x -236.6..715.9 and y -362.6..589.9 at 576); written past that, the map's tiles are drawn
  wrong (the 3D world shows through). Cross toggles the legend, Square the target (the crosshair).

**What opening it does, and when Start may (2026-12-23, decompiled: `FUN_003b5138`, `FUN_003b4b30`, `FUN_003b4fd8`).** Start is
taken when `0x6F4D14` is 0 or `0x487424` is not, manager +0x68 is 0, `0x487A60` is 0 and CPad 0's +0x96 has bit 0x200 clear; the
open routine then wants +0x3C = +0x54 = 0, or +0x54 and +0x60 both set. It plays sound 0xAA, puts the music manager in mode 0
(`FUN_002FA908(0x520D60, 0)`) and quiets the sound engine: measured, the output is exactly 0 while the menu is up. Closing gives
the mode kept at +0x7C back. The pause flag `0x4CD2AC` alone does none of that: the clock stops, radio and ambience go on. The
global menu therefore holds the native sound driver's own time (`vcs::holdSound`), after a 0.2 s fade.

**The card's pages, driven from outside (2026-12-23, `vcs::frontend::startErrand`; every page's items read from RAM).** Game_t ->
LOAD_PAGE (`LoadGame_MI`, `NewGame_MI`, `DeleteGame_MI`) -> LOAD_ / DELETE_GAME_SLOT_PAGE (`SaveSlot1`..`8`, `Cancel`) ->
YESNO_LOAD_ / YESNO_DELETE_GAME_PAGE or SURE_NEW_GAME_PAGE (`Yes`, `No`) -> DELETE_SUCCESS (`OK`); a script's
ACTIVATE_SAVE_MENU -> SURE_SAVE_GAME_PAGE -> SAVE_GAME_SLOT_PAGE -> YESNO_SAVE_GAME_PAGE -> SAVE_RESULT (`OK`, for success and
failure alike). Failures: DELETE_FAILED, SAVE_ / DELETE_ / LOAD_NOCARD (`OK`), FAIL_LOAD_GAME_PAGE (`Ok`); also
YESNO_FORMAT_GAME_PAGE and SAVE_CHEAT_WARN (`OK`); the ..._PROCESS pages have no items to press.
**The slot these actions work on is the byte `0x4818AC` (0..7), and the focused slot's draw writes it** (`FUN_00107810`, item +0xDC - 1;
2026-12-29): a slot page that is not drawn leaves it at 0xFF. Load then opens a file without a name (FAIL_LOAD_GAME_PAGE) and
Save writes "256 <mission>". 2.0.3 hides these pages while an errand runs, so `errandStep` writes the byte itself. The slots' names
are UTF-16 at `0x70F0B8` + slot * 0x3C, the path a load opens at `0x70F298`; `tools/gmenu_check.py --only saves` is the check.

**What Brief and Stats list (2026-12-23, `src/game/vcs_records.cpp`; `eedecomp.py` of each).** Both are the scroll list class: +0xE0 what
it lists (1 the statistics' names, 2 their values, 3 the previous briefs), +0xF4 how many lines, `FUN_001574e0(item, line)` one line's text.
- `FUN_0028b2c0(line)` writes a statistic's name to `0x4FF3C8` and its value to `0x4FF5C8` (UTF-16, 256 each); past the last line
  it returns their number. About 50 lines are always there (days, kills, distances: `0x4CD104`-`0x4CD4B8`), the others only
  once there is something in them (races `0x741A70`.. with lap times `0x741AA0`.., best times `0x4CD210`.. in seconds, 0x7FFFFFFF: none).
  A heading has no value; the best stunt's name and value are two lines; what belongs to a heading starts with spaces.
- The previous briefs: 20 of 8 words at `0x72CB70`, **the newest first** (`FUN_003af768` adds, `FUN_003af980` empties), a null text
  ends them: text, six numbers for its `~1~`s (-1: none), a string for its `~a~`. The list's line 0 is the oldest.
- **What a brief is, and who says it (2026-12-24, `vcs_records.cpp`, `vcs_speakers.cpp`).** A brief keeps no kind and no speaker. The
  caller of `FUN_003af768` tells: `$ra` 0x31C1E8 is the help box; the others are the message queue (0x3AF21C and 0x3AF5EC when a message
  is put up, 0x3B03A0 a countdown's every frame, 0x3B0970), which holds speech and objectives alike. Speech comes into the queue
  (`FUN_003af160`) from the mission audio's subtitle, `$ra` 0x1C6F14 and 0x1C6EBC; a cutscene's lines do not, so the text's key decides: the
  key is found again by the text's address in the tables (main, then the mission's), and `src/game/speakers.inc` has the keys that are spoken
  with their speaker (2194 keys, 272 without a name; made from the disc's texts and scripts, no text in it).
- The criminal rating: `FUN_0028b0d0` the number, `FUN_0028a6b0` the text key for it (`RATNG1`..`57`, 8 bytes each at `0x4B0DC0`).
- `FUN_003fb1a8(object, key)` finds a text (`0x48A2A0` the object; these routines make one when it is null - not to be left to them).

**The pause menu's pictures (2026-12-23).** They are one texture dictionary (`xet`, the format `tools/txd2xtx.py` reads), stored
compressed inside the already compressed image: `PS2/GAME.DTZ` is a zlib stream (6,591,952 bytes inflated), and at 0x581330 of
that image a second zlib stream inflates to the dictionary's 0x97BCC bytes. The game inflates it each time the menu opens
(to 0x00CB7A80), so its textures are in RAM only while the menu is up. Among its
textures: `frontend_background` (256x256, 8 bit, 19 colours: dark palms on purple, the bottom 44 rows black behind the tab
bar), `gta3_pause_map` (512x512, 4 bit), `radio_1` - `radio_9`, `topstrip`, `fe_controller_new` and the control layouts'
arrows. A stream at 0x57BE4C holds a smaller dictionary without them. Found by reading the open menu's texture in RAM and
searching the disc for its texels; the bytes from the disc and from RAM are identical. `tools/menu_art.py --dump DIR` writes them
all as PNG.

**Changing the language in play (2026-12-24, `src/game/vcs_text_language.cpp`).** `0x4CD17C` says which file the text is read from (0
ENGLISH, 1 FRENCH, 2 GERMAN, 3 ITALIAN, 4 SPANISH). `FUN_003fa960(text)` reads MAIN, `FUN_003fadb0(text, name)` a mission's table.
`FUN_002af4e8(menu, language)` is the pause menu's own change: it reads both again, also in a mission; of the menu object it only needs the byte
+0x4C (the language shown). The disc also has `AMERICAN.GXT`, never read by the game: English with 25 texts fewer than `ENGLISH.GXT`. When
`ENGLISH.GXT` holds a translation (a patched disc), it is where English comes from; those 25 stay in the disc's language.
**A text's address is kept** by whoever asked for it (the message on screen, Brief): text put in place by a mod must stay where it is.

### 6n. Button prompts: control tokens, the font's button glyphs, the menu's button pictures (2026-11-07)

Found for button prompts by input device (keyboard / Xbox glyphs): `tools/eedecomp.py` of the routines named here, a
search of the generated code for a function comparing with both `~` (0x7E) and `k` (0x6B), the GXT text, and RAM read
through the rig (font objects, the menu's help-bar items, and every `C<n><ACTION>` text out of the running game's table:
`vcs.exe`'s `prompts text <KEY>` command). **`build/analysis/text/american.txt` is not the PS2's text**: 26 of the 244
control texts differ from the game's table in RAM (C*VEWE2 is "~S~ + ~X~" there and "R1 button" in the game, C*DOARM
"L1 and R1" / "L2 and R2", C*FLUP "left analog stick up" / "up directional button" ...) - read text from the game.

**The game's language (2026-12-24).** The preferences object (`FUN_004769A0()`) holds it at +4: 0 .. 4, the text loader
`FUN_003FA960`'s jump table at 0x4C2E50 (again at 0x3FADB0 and 0x3FAEF0) being ENGLISH, FRENCH, GERMAN, ITALIAN and SPANISH.GXT;
`AMERICAN.GXT` is on the disc and never loaded. 0x2AF57C writes it (the menu layouts' `HOOK_LANGUAGE_MODE`, FEL_ENG ..). A
translation sits over one of those files, so the number says nothing about the language shown: `src/game/vcs_text_language.cpp`
reads it from two words of the loaded text (`*0x48A2A0`: {entries, count}, an entry {text, key[8]}, sorted), `FEM_YES`
(Yes / Sim / Oui / Ja / Sì / Sí) and `FEB_MAP` (Map / Mapa / Carte / Karte / Mappa / Mapa). Checked with each of the disc's six texts
served as `ENGLISH.GXT` and with two Portuguese ones.

**A script prints a big text** with 0x0055 (key, ms, style) or 0x011D (key, number, ms, style); a key is the type byte 0x0A and a
zero-ended string (read from `MAIN.SCM`: `55 00 0A "M_FAIL" 00 08 E8 03 07 01`).

**Translated text (2026-11-17).** The English the game shows is the disc's `ENGLISH.GXT` (its control texts agree with
the official French, German, Italian and Spanish ones on every key read: C0FLUP the d-pad's up in all five);
`AMERICAN.GXT` is the other text above. A disc with a fan translation written over `ENGLISH.GXT` (the user's: Portuguese,
`TABL` / MAIN at 1052 / `TKEY` 12-byte entries {u32 offset, key[8]} / `TDAT` UTF-16, Latin-1 accents) names the controls
in its own words and not always the same controls: C0FLUP "analógico direito para cima" (right stick, for the d-pad's
up), C0VEWE2 "botão R1" (for ~S~ + ~X~), C3DOARM "L2 e R2" (for L1 and R1). So the expander takes the controls from the
key's text in the disc's ENGLISH.GXT, or its FRENCH.GXT when the English is translated (`[prompts] 244 control names
from the disc's FRENCH.GXT` in the log; a French phrase table beside the English one), and from the language shown only
the words joining them: and / or as e / ou, et / ou, und / oder, e / o, y / o. `prompts unknown` lists the
configuration's keys the table leaves words in (none in all four configurations). A prompt reaches the screen by one of
three paths:

**1. Text: `~k~ ~ACTION~` -> the controller configuration's text.** GXT strings name a control by action, never by
button: `Press~h~ ~k~ ~TGSUB~ ~w~to ...` (149 uses). **`FUN_003aff20`** (re3's InsertPlayerControlKeysInString; a
256-character UTF-16 buffer rewritten in place) finds each `~k~`, and **`FUN_003afd78`** reads the action's name up to
the next `~` and looks up the GXT key **`C<n><ACTION>`** with n = **CPad 0 +0x92** (`FUN_002852a8(0)` = 0x5147A8 + pad x
0xD4; the Controls page's configuration, 0..3). 61 actions x 4 configurations (C0..C3); the text is either one face
button token (`~X~`, `~O~`, `~S~`, `~T~`; never two) or words ("R1 button", "L2 and R2 buttons", "L2 button + R2
button", "left analog stick", "up directional button", "SELECT button", "left analog stick, or directional buttons" -
about 45 phrases). "left button" / "right button" / "up button" / "down button" are the D-pad's (C0AMLEF "left button",
C1AMLEF "analog stick left"). PSP leftovers remain: "L button" (C*ANS, C*PDLO1, C*SNSLO) and "R button" (C2 / C3VEHB,
where C0 / C1 say "R1 button" - so taken as L1 / R1), and the Memory Stick texts. The full list, per configuration, as
the game has it: `prompts text C0<ACTION>` (2026-11-07 dump in the change that added the button prompts). Strings with a face button token of
their own: `LDWAIT` "Press ~X~ to continue.", `MAP_OMM` "Hold ~X~ to display the map options.", the PSP-only SS_* and
MP_*. Callers of the expander:
- `FUN_0031c180` (CHud's set-help-message): **once**, into the HUD's own buffer (+0x2470) - the help box keeps the
  expanded text while it is up.
- `FUN_003aee80` (big / small messages, from the 2D pass): **every frame**, into a stack buffer.
- `FUN_001574e0` (the Brief page's list): when the line is built (0x4FF5C8).

**2. The font: `~c~` tokens and the button glyphs.** Text is drawn by `FUN_00261be8` (render, 6f). `FUN_00262370`
returns c for a `~c~` (three UTF-16 units; any 16-bit value) and the renderer switches on it: `Y b g h l p r t w y` are
colours (`FUN_00262398`: h and t cyan 1E,FF,FF, w white, y / Y pink-ish ED,82,B4, r red AE,0,0 or the y colour when
`*0x487480`, g green, b blue, p purple, l black), `n` a new line; **any other c is looked up in the font's button-glyph
table** (`FUN_003e5e58`) and, when found, drawn by `FUN_00261af8` in white with the text's alpha, scale **1.33**
(`0x3FAA3D71`) for X / O / T / S and 1.0 for others, through the same glyph routine as letters (`FUN_00261600` ->
`FUN_003b8ea0` -> an Im2D quad, `FUN_003dfce8`). The string width (`FUN_002625f0`, `FUN_00262818`, used for centring and
wrapping) looks the glyph up the same way, so a glyph's width in the table is its width in the layout.
- **Font object** (`*(*0x48A1D8 + style x 4)`): +0 u16 letters, **+2 u16 button glyphs**, +4 / +6 u16 line heights,
  +8 the letters' table, **+0xC the button glyphs' table**, +0x10 u8 encoding, +0x18 / +0x1A u16 the atlas size, +0x2C
  the name. A table entry is 14 bytes: s16 left, s16 width, s16 right, u16 height, **u16 the character**, u16 u, u16 v
  (texels; the quad samples (u + 0.5 .. u - 0.5 + (left + width + right) / scale) / atlas width).
- Read at Fort Baxter: style 0 "Fanc" (144 letters), **style 1 "Game" - the only font with button glyphs: 4, all 29 x
  23 texels in its 256 x 256 atlas: T at (213, 207), S (0, 230), X (22, 230), O (44, 230)**, style 2 "BigT" (74), style
  3 "Page" (173). So L1 / R1 / sticks have no glyph: the text says them in words.

**3. The pause menu's help bars: pictures.** The help-bar pages (manager +0x14 / +0x18, 6m: MASTER_BUTTONS,
UPDOWN_BUTTONS(_WIDE), SELECT_BUTTONS, MAP_BUTTONS, AUDIOCTRL_BUTTONS(_WIDE)) hold image items (class `0x48FE10`, the
same as a page's backdrop; 12 x 12 units) named ButtonCross, ButtonTriangle, ButtonSquare, ButtonUp / Down / Left /
Right, ButtonL1, ButtonR1, beside text items ("back", "select", "move", "Zoom", "Legend"). An image item's **+0xDC is
its RwTexture** (name at +0x10) and +0xE0 the dictionary's name, `frontend1`: textures **btn_cross_psp,
btn_triangle_psp, btn_square_psp, btn_up_psp, btn_down_psp, btn_left_psp, btn_right_psp, btn_l_psp, btn_r_psp**.
- The Controls page's controller picture (class `0x491F68`, with labels such as FEC_EXV "Exit vehicle") is a fourth,
  not yet read.

**What the button prompts do with it** (`src/game/vcs_prompts.cpp`, 2026-11-07; checked by `tools/prompts_check.py`):
- `FUN_003afd78` replaced: the same GXT text, each phrase turned into a token per control - `~` U+E000 + context x
  0x40 + control `~` (context: on foot, in a vehicle - actions VE*, FL*, HE*, TAXJU, CVEIW, FIREH -, the menu). The font
  takes any 16-bit character for a token (`FUN_00262370`) and looks it up in the glyph table as a 16-bit compare
  (`FUN_003e5e58`); `FUN_00261af8` tests only the low byte for X / O / T / S (a 1.33 texel scale - harmless here).
- The glyph table moved: font +0xC pointed at a copy in the EE kernel's area (0x61000; free aim uses 0x60000) with the
  four originals and 99 token entries (height 23, u = 2 x index, v = 255 - no glyph of the 256x256 atlas starts in that
  row), font +2 its count. Widths are written per glyph set at the frame kick; the game lays out with them.
- **A glyph in the font's batch** (`FUN_003dfce8` appends 4 vertices and 6 indices a glyph to 0x709650 / 0x70C650,
  `FUN_003dfdd8` draws them with `FUN_002fbe68(3, ...)` at the end of each render call, return 0x3DFE24): the vertex u /
  v are `(int)(f x 32768 + 0.5)` (`FUN_003e0888`: 1.0 = 32768), u starting half a texel in (`(u + 0.5) / 256`), v not
  (`v / 256`). So the quad's smallest u / 128 - 0.5 and v / 128 name its table entry.
- **The drop shadow** (`FUN_003f3d88` renders twice, the shadow first with t3 = 1) draws button glyphs in white too, the
  same as the text's own pass (`FUN_00261be8` gives them colour 255,255,255 with the text's alpha).

### 6n2. The subtitles' font (2026-11-17, Enhancements > Subtitles: Oswald)

Read with `tools/eedecomp.py` and the rig (`prompts subtitles` counts the switches and letters drawn):
- **The message** at the bottom (cutscene lines, mission text) is CHud's text at its +0x1C (UTF-16), drawn by one of
  two functions chosen by its +0x21C byte: `FUN_0031CA80` (1) and `FUN_003219E0` (0; the one Shakedown's opening
  cutscene uses), each with a widescreen branch for cutscenes. Both start `FUN_003F4000(1)` (the style: stores
  `0x48A1DC`), `FUN_003F3C30` (the font state's reset), `FUN_003F41E0` (justify, `0x48A1EC`), `FUN_003F40B0` (the
  scale, `0x48A1E4` - 0.61 in `FUN_003219E0`), `FUN_003F4050` (the wrap rect, `0x711F38`) and `FUN_003F3D10` (print).
- **The fonts**: `*0x48A1D8` -> four pointers (styles 0 "Fanc", 1 "Game", 2 "BigT", 3 "Page"), objects 0x50 bytes
  apart: +0 u16 letters, +2 u16 button glyphs, +4 / +6 u16 line heights, +8 the letter table, +0xC the button glyph
  table, +0x20 float the scale (`FUN_00262570(font, scale)` writes it for each text, `FUN_00262578` reads it).
  "Game": 195 letters, 23 high, a 256 x 256 atlas.
- **A letter** (14 bytes: left, width, right, height, char, u, v): the pen advances by `width` x scale
  (`FUN_002625F0` measures so); the quad spans from x - left x scale to x + (width + right) x scale, y to y + height
  x scale (`FUN_00261600`). left / right are room beyond the advance.
- The Oswald letters (`src/game/vcs_prompts.cpp`, "the subtitles' font"): a fifth style - the font list copied to
  0x64000 with a copy of "Game" at 0x64040 whose letters hold Oswald's advances and texture coordinates on row 253,
  all its measures 4 x (the scale over 4 in the `FUN_00262570` hook: advances rounded to a quarter unit), its letters
  28 units high (the line's 23: room for an accented capital), its advances over 0.81 (a unit across is 0.81 of one
  down on the screen: 480 x 272 units on the 640 x 448 picture - drawn square, the letters keep their shape);
  `FUN_003F4000(1)` from inside either message function
  becomes 4. The renderer knows a letter by its texture coordinates (the letters touch: their corners are shared, so
  positions, as the button glyphs use, could not tell them apart) and draws it from the glyph atlas in the text's
  colour.
- **Sub-pixel letters** (2026-11-18, #43): `FUN_003E0888(vertices a0, rect a1, corner u / v f12..f19)` makes a glyph's
  four Im2D vertices - x = cvt.w.s(rect x * `*0x48A0D8`), truncated; u / v = cvt(f * 32768 + 0.5). Oswald's letters
  (v exactly row 253: a multiple of 128 in 1.15) get the lost sixteenths of x0 / x1 into v's low bits (0x40 the mark)
  before the original; the classifier puts them back as the vertices' dx. Even gaps at 4K; `VCS_SUBTITLE_SUBPIXEL=0`
  = before.
- **The help box too** (2026-11-18): `FUN_00321CF8` sets style 1 at 0x322048 / 0x322050 before its text; its range is
  among the subtitle functions'. Its box is `lines (FUN_003F4308) x CFont::GetHeight (FUN_003F4138: the font's +6 via
  FUN_003F4110 -> FUN_003E5D90, times the global scale 0x48A1E4) + 20` - the global scale, not the font's own +0x20 that
  the text uses, so the copy's kSubGrid x height made the box four times as tall: `FUN_003E5D90` (a leaf) is replaced
  and gives the copy's height over kSubGrid when called from GetHeight (return 0x3F4128). The button glyphs among the
  Oswald letters come from the copy's button table, refreshed every frame from the prompts' `kTable` - both in guest
  scratch below the prompts' `inRam` floor (0x100000), which had made the prompts find no font (every help box with
  the PS2's buttons while Oswald was on) and the copy keep empty button records (blank gaps).
- **Side-mission HUD, floating messages, banners and Mission Failed sub-caption** (2026-11-25, `VCS_HUD_OSWALD`):
  outside `FUN_0031CA80`/`FUN_003219E0`/`FUN_00321CF8`, four other `Style 1` `"Game"` callers render in-world HUD text:
  - `FUN_0031F368` (`0x0031F368..0x0031F3A8`, `0x31F370` `style=1, scale 0.6f, justify 20`): called by `FUN_003209D0` (`0x320AD8`, onscreen timers `Tempo`), `FUN_00320C08` (`0x320CCC`, counters `Nível`, `Mortes`, `Viajens`), `FUN_00320F28` (`0x32100C`/`0x3213B4`, progress bars / dual counters), `FUN_002A9708` (`0x2A9908`), and `FUN_002A9BB0` (`0x2A9C30`/`0x2A9CA8`).
  - `FUN_00322668` (`0x00322668..0x0032275C`, `0x3226BC` `style=1, justify 2`, pink `(237, 130, 180, 180)`): `CHud + 0x101E` centered Mission Failed sub-caption below Pricedown `"FALHA NA MISSÃO!"`.
  - `FUN_00321758` (`0x00321758..0x003219DC`, `0x3217C8` `lbu 0x18($s0)`): onscreen floating messages `0x50D010` (`bit 5 == 1`), counterpart to `[0x0031CE00, 0x0031D8A8)` in `FUN_0031CA80` (`bit 5 == 0` / buffered `+0x81E`/`+0xA1E`/`+0xC1E`); and `FUN_0025CD98` (`0x0025CD98..0x0025CF90`, `0x25CDF8` `style=1`) centered 2D banners (`after5`).
  - `subModeForRa(ra)` classifies them as `SubMode::HudText` (while `[0x0031CA80, 0x0031CE00)` and `FUN_003219E0` are `SubMode::Subtitle`, and `FUN_00321CF8` is `SubMode::HelpBox`). `kSubLineMark` (`0x10u`) in the `v` top-corner offset tag plus `y0 > 224.0f` gates `Subtitle size`, `Subtitle shadow = Off`, `Subtitle background`, and `Subtitle colour = White` strictly to `SubMode::Subtitle`, leaving side-mission HUD/fail text with its own scale, outline shadow, game colours, and no background box.
- **The message queue and the speaker's name** (2026-12-27, #45, `src/game/vcs_subtitle_names.cpp`; read in the generated code's
  disassembly, checked with `tools/subnames_check.py`): `0x741210` holds messages of 0x30 bytes, the first one on the screen: +0 the
  text's address in the text table, +4 u16 flags, +8 how long (ms), +0xC when it began (`0x4CD104`'s clock), +0x10..+0x24 the six
  numbers for `~1~` (-1: none), +0x28 the string for `~a~`, +0x2C u8 the kind that CHud keeps at +0x21C. `FUN_003AF160` puts one
  first, `FUN_003B0130` behind the others. Every frame `FUN_003B10C8` (or `FUN_003AEE80`, for the kind 0) writes the numbers, the string
  and the controls into a copy on the stack, and **`FUN_0031D8A8(CHud, text, kind)`** copies that to CHud +0x1C, at most 256 units.
  Those two are its only callers, both with the queue's first message, so the queue still says which text it is.
  With the names on, that leaf is replaced: `~y~Vic: ~w~` before the line, by the key's speaker (`vcs_speakers.cpp`). The table's
  addresses are left alone (Brief finds the text by them). `~y~` is the game's pink (ED,82,B4); a subtitle's own colour is white
  (`FUN_003F3C30`). The message starts at its rect's top (justify 0xA: centred, from the top) and in play three rows of 15 units fit above
  its bottom, 267; a fourth is cut. The name could push a line into that row (137 letters did), so the render call of a line with a
  name gets a rect that starts higher (`beforeText`; the rows counted as `FUN_00262818` breaks them: each letter's advance is
  ceil(width x scale), a row ends before the word that would pass the edge). No spoken line shares its text with another key in any of the disc's six files.
- **Subtitles on or off** is the game's own option: `*(0x48F3D0) + 0xC` (`FUN_002AF0F8`), 0 on a new card. Off, a cutscene's lines are
  still copied to CHud +0x1C but not drawn.

### 6o. Draw distance: the LOD scale and the two far planes (2026-11-07, Enhancements > World)

Found reading the generated code's disassembly for the far plane's setters and readers and the camera update's LOD
maths, then checked in the game (`tools/world_check.py`, the free camera).

- **RwCamera**: +0x78 near, +0x7C far, +0x80 fog distance; setters `FUN_0018F3B0` / `FUN_0018F400` (far) /
  `FUN_0018F4A8` (fog), getters `FUN_0018F448` / `FUN_0018F3F8` / `FUN_0018F4B8`. `Scene.camera` = `*0x51E490`
  (TheCamera keeps it at +0x7F4). Init `FUN_003B99F8` (far 2000, near 0.9); indoors (`currArea` not 0 / 4)
  `FUN_0029DAB0` sets near 0.3, far 1000.
- **Far plane, every frame**: `FUN_0021E950` sets 2000 at `0x21EBA4` (`RwCameraSetFarClipPlane`, returns to
  0x21EBB8), then the fog distance from the timecycle's fog start (`*(*0x486838 + 0x3310)`). `CCamera::Process`
  (`FUN_00378DD8`, `0x37B044` / `0x37B058`) copies near / far into `0x4CD130` / `0x4CD12C`, which
  `CCamera::IsSphereVisible` and the sprite projection `FUN_0039FC48` read - so world sectors (6b) and entities are
  cut at the RwCamera's far.
- **The VU projection's far is a second, separate 2000**: `RwCameraBeginUpdate` (`FUN_0018EE48`) calls
  `FUN_002F57A0(tan f12, aspect f13, near f14 = cam+0x78, far f15 = the constant 2000)` at 0x18F088, which writes
  `0x742AC0` (the view window of 5) and the clip-plane qwords 59-64 (the VU clipper's w < 2000, 6h). The fog end is
  the RwCamera's far: `FUN_002F6008(fog start, cam+0x7C)` at 0x18F0E8 sets VU qword 53 (fog = clamp(53.w * w + 53.z)).
- **The timecycle's far clip** (`*0x486838 + 0x330C`, interpolated per hour by `FUN_001CCF20` as VC does) is
  computed and never read: VCS's far plane does not change with the hour or the weather, only the fog start does.
- **LOD scale**: `CCamera::Process` computes LODDistMultiplier (`TheCamera+0x7DC` = `0x6F4CAC`): 70 / FOV
  (0x37AEE4), times 1 + (z - 55) / 60 above z 55, at most 2.0 (0x37B01C); copies it to GenerationDistMultiplier
  (+0x7D0, which the spawners use: cars appear at 110 x it, 12d) at 0x37B068; then **multiplies it by `0x4887F8`**
  (0x37B06C). `0x4887F8` is 1.0 in the executable, read there only and written nowhere - the counterpart of VC's
  `CRenderer::ms_lodDistScale`. Every model's LOD distances (CSimpleModelInfo +0x2C, three floats; `FUN_003A52F8`
  GetAtomicFromDistance, `FUN_003A5380`, `FUN_003A53E0`) and the entity visibility test (`FUN_0035EFD8`, VC's
  SetupEntityVisibility, constants 330 / 300 / 30 / 20 / 50) scale with LODDistMultiplier.
- **In the game** (world_check, Little Haiti street at noon, 30 fps): scale 3 doubles the frame's draws (530 -> about
  1,000: peds, cars and props further down the street), game thread +1 ms, render worker +1.5 ms, GS stage +0.7 ms;
  the packet buffer stayed at 70-220 KB of 921 KB driving (VCS_TRACE_PACKETS agrees), far from the 0x12BFF-free limit
  where the game drops sectors. Seen from 250 m up the scale changes little: the height factor already raised it.
- **Moving the far plane** (`VCS_FAR_CLIP`, a test: both 2000s replaced, so the fog end moves too): more of the
  distant city and a bridge show through thinner haze, but the far water and land the PS2 kept in the fog are drawn
  as dark brown-black patches, and the hazy look of the city goes. Not offered in the menu (DECISIONS.md 2026-11-07).
- `vcs_world_detail.cpp` writes `0x4887F8` (Enhancements > Draw distance) as set, nothing held back. It reports the
  packet use at the frame kick = (cursor `+0x18` - (half start - 0x10)) + (half end - data `+0x1C`), as
  `FUN_00476770` computes it (`worlddetail`: packets / peak).
- **Cars drawn further than the game keeps them**: PossiblyRemoveVehicle (12d) removes a car on screen beyond 160 m x
  GenerationDistMultiplier. On the PS2 that is past where cars are drawn; with the LOD scale up they are drawn beyond
  it, and cars about 175 m ahead vanished while driving (16:9, Draw distance 300%, even at 100% traffic: 6 in 3 min).
  The module skips that removal for a car in view within 160 m x GenerationDistMultiplier x the draw distance.

### 6p. World textures and Shader Stochastic (2026-11-25, Graphics > Effects: Stochastic texturing)

Found by inspecting `GTA3PS2.IMG` (`823` TXDs, `2,748` textures), inflated `MAINLA.LVZ` (`DLRW`, `5,567,320` bytes), dumped GPU textures across Leaf Links / Ocean Beach / Fort Baxter, SkyGfx's compiled shader blobs (`res_0xc9/ca/cb.asm`), and `PS2X_HW_STOCHASTIC_LOG=1` draw logs.

- **World textures carry no string names in streamed sectors:** `BEACH`/`MAINLA`/`MALL.LVZ` world dictionaries strip texture names at compile/pack time (unlike vehicle/weapon `.XTX` entries in `GTA3PS2.IMG`, only `8` of whose `2,748` textures matched SkyGfx's `306`-entry `texdb.txt`). Consequently `gs_hw.cpp` cannot key ground materials by name and classifies decoded RGBA texels directly in `isStochasticSurface` (`>= 32x32`, aspect `<= 2:1`, `minA >= 110`, wrap-seamless U/V edges, uniform `8x8` macro-block statistics without text/window spikes or periodic row/column projections), propagating decisions to PNG/DDS replacement packs via `m_replacementStochastic`.
- **RenderWare PS2 world draw state (`VcsWorld`, `s.mode == 3`):** On `GSNativeDraw::VcsWorld`, RenderWare PS2 keeps `ABE = 1` with `(A=0 Cs, B=1 Cd, D=1 Cd)` standard source-alpha/FIX blending (where `alpha = 128` produces an opaque surface) and `ATE = 1, ATST = 5 (GEQUAL), AREF = 8` active globally across terrain draws (`PS2X_HW_STOCHASTIC_LOG=1`). Therefore `executeDraw` checks `s.mode == 3u && s.tme && s.linear && (!s.abe || (s.ba == 0u && s.bb == 1u && s.bd == 1u)) && !s.texIsRt && !plainTexture && tex && s.wms == 0u && s.wmt == 0u && s.tw >= 32u && s.th >= 32u && (!s.ate || s.atst <= 1u || s.atst == 5u || s.atst == 6u) && texStochastic` before selecting `c.linearIipFgeAte[0] = 5` (`SAMPLE_MODE 7`).
- **Deliot & Heitz shader (`gs_draw.hlsl` `sampleStochastic`):** Uses an equilateral simplex triangle grid (`3.464101615 = 2 * sqrt(3)` cells per texture repeat), 2D vertex hash (`sin(dot(...)) * 43758.5453`), quadratic barycentric weight sharpening (`w = w * w; w /= (w.x + w.y + w.z);`), and pre-offset screen derivatives (`ddx`/`ddy` fed into `tex.SampleGrad`) with either `m_anisoSampler[1][1]` (mipmapped) or `m_linearRepeat` (`m_anisotropy == 0`). Guarded by `graphics.stochastic` (`Default 0` Off / `Original (PS2)`) and `VCS_STOCHASTIC=0` / `PS2X_HW_STOCHASTIC=0`.

### 6p2. The pause menu's map (2026-12-24, `src/game/vcs_map.cpp`, `tools/menu_map.py`)

Read from the decompiled `FUN_00113418` (paints the marks), `FUN_00112498` (their names), `FUN_00118360` (empires),
`FUN_00114C98` / `FUN_00114758` (world to map), then compared in the running game with the original page: the same marks in free
roam, in an interior, on a mission and with a destination.

- **Objects:** radar `*(0x48F548)` (r), the page's options `*(0x48F3D0)` (o), empires `*(0x48F050)` (e), HUD `*(0x48F374)`
  (+0x242C: shown), zones `*(0x488C60)`.
- **Marks:** 75 of 0x30 bytes at r+0x280: +0 colour (below 8 an index, else RGBA), +4 type (1 vehicle, 2 ped, 3 object, 4 place,
  5 contact: not shown on a mission, `FUN_00255DA8`), +8 entity handle, +0x10 position, +0x20 flags (bit 0 hidden, 1 bright, 2 in
  use, 3 short range, 4 not moved to an interior's door, 5-7 where shown: 2 or 3 on the map), +0x29 sprite, +0x2A use counter.
  A mark's handle is its index | the counter << 16. Places with sprite 7 are never drawn. Byte `0x4CD121` or `0x6F4D14` == 1
  hides all of them.
- **Sprites:** 2 the centre, 3 north, 4 and 5 gun, 6 save, 7 property, 8 spray, 9 phone, 10 bomb, 11 clothes, 12 power-up, 13-20
  multiplayer, 16 also the destination (painted red), 21-28 the player's arrow (up, then clockwise), 29 empire, 30 damaged, 31 being built,
  32-34 attack waves, 35 F, 36 G, 37 L, 38 Lw, 39 Mw, 40 P, 41 R, 42 D, 43 stripes, 44 M, 45 U, 46 plane, 47 flag, 48 unique jump,
  49 rampage, 50 balloon. Names: text `LG_nn` (the sprite; one less from 35 to 47). The pictures: `radar_*` and others in GAME.DTZ, 16x16.
- **Interiors:** r+0x1AF0 the door outside (zero: not in one), r+0x1B00 the interior's origin (zero: the player's position). What
  is shown is position + door - origin.
- **Destination:** o+0x1C set, o+0x24 the mark's handle, o+0x44 x, y. `FUN_00115030`(r, position) adds the mark, -1 when all 75 are
  used; `FUN_001153B0`(r, handle) removes it.
- **Collectables:** o+0x6C the kind shown (-1 none, 0-2), o+0x54 per kind {text key, sprite}; r+0x1090 + kind * 800: up to 100 (x, y) as
  floats, FLT_MAX ends them. A script command (`0x185350`) fills them; empty until then.
- **Empires:** o+0x6D shown, only when `*(0x488060)` is not 0; count e+0xC, `*(e+0x10)` of 0x50 bytes: +0 owner, +4 business, +8 size, +0xC health
  (of size + 1), +0x10 state (3 attacked, 5 being built), +0x1C damaged, +0x30 position; owner's colour e+0x120, gang e+0x144.
- **Where the picture lies:** the 64 radar tiles are exactly the world from -2000 to 2000. The pause map's picture (`gta3_pause_map`) is not:
  `u = x * 0.00027482 + 0.61511`, `v = 0.46507 - y * 0.00027482` (0..1), fitted on the roads of the two; fitted again on each quarter of the
  city alone it does not move.

### 6p3. A frame's depth and what a draw says about motion (2026-12-24, FSR 3.1 / 4.1, `gs_temporal.h`)

- The depth buffer holds `a + b / distance` (metres along the view): a = 0.00062, b = 0.00689 in the city, b = 0.01838 in a
  room (another near plane). Larger is nearer; the sky is cleared to 0, less than a. Read from the window matrices of
  the native draws (their z row against their w row).
- **The depth is gone at the frame's end.** After the 3D and the motion blur's blend the game draws a rectangle over the
  whole buffer with FBMSK = FFFFFFFF and ZTST ALWAYS, ZMSK 0: the depth is cleared for the screen effects and the HUD
  (seen in the draw list, `PS2X_HW_DUMP`). Whoever wants the scene's depth takes it before that draw.
- The world's meshes are stored squeezed, each axis by its own factor, and so are the cached lit ones: only a matrix of a
  model skinned on the CPU is rigid, and gives the view's angle (55.4 degrees high on foot, up to 58.7 at speed in a car).
- A model's texture coordinates never change with its animation: texture, vertex count and coordinates find the same part again
  in the next frame.
- Car paint is drawn by the emulated VU1, twice: the paint and, over it with GEQUAL, the reflection, whose texture is a
  128x128 render target. Both must land on the same depth to the bit: move one by a fraction of a pixel and not the other
  and the reflection comes and goes.

## 7. Textures: `.XTX`

**Host replacement identity (2026-10-31).** PCSX2 packs match the GS texture as it is sampled, rather than the RAM
raster pointer or the upload format. Tested against the user's SLUS-21590 pack: the pixel-block XXH3 hash plus the
expanded current-CLUT hash and TEX0 PSM/TW/TH identify 25 pack files over Fort Baxter and four city spots. This
includes the game's T4 data sent as CT16 by `FUN_002F62B8` / `FUN_003298D8` (section 6i): hashing the transfer's
linear bytes would not identify the sampled texture. The host implementation materializes queued uploads on a
candidate cache miss, then hashes the same GS blocks PCSX2 hashes; the CLUT is read from the CPU backend's loaded
palette. For nearest/bilinear sampling, the original GS dimensions and region limits still govern wrapping while
the host samples replacement pixels at their own resolution. See `docs/TEXTURE_PACKS.md`.

**Automation readiness (2026-10-31).** During the title flyover `CGame::currArea` (`0x489F7C`) is already 0 and
frames advance; that alone is not evidence of a playable game. Found when the first texture-pack city captures
showed the flyover without a HUD and no matching HUD/radar textures. `rig.Game.new_game()` now also requires the
`player` control command to return a non-null player ped (`CWorld::Players[0].m_pPed`, `0x4E4910`, as already read by
`src/debug/rig.cpp`) before reporting success, and keeps pressing Cross while
waiting. Earlier empty-card benchmarks using only the area check may have measured the title camera.

Confirmed from `LOADSC*.XTX` (263,372 bytes each, 512x512 8-bit):
- `0x00` magic `"xet\0"`; `0x08` file size; `0x0C` / `0x10` offset of the trailing relocation table
  (0x404B0); `0x60` name (`"loadsc0"`).
- Pixels at **0xB0**: 512x512 linear PSMT8 indices (no swizzle). CLUT at **0x400B0**: 256 x RGBA8888,
  alpha 0x80 = opaque, already in **CSM1 order** (index bits 3 and 4 swapped).
- The game uploads both unchanged: CLUT to CBP 13584 (16x16 CT32), pixels to TBP 8960 (TBW 8, T8),
  through a VIF1 DIRECT (BITBLTBUF / TRXPOS / TRXREG / TRXDIR + IMAGE GIF tag) and a REF tag whose
  upper half is `NOP; DIRECTHL n` (this split exposed the upstream VIF bug in PS2RECOMP_PATCHES.md).
- The legal screen (copyright text + logo) is also a 512x512 T8 upload.

## 8. Data loaded at boot

- `PS2/GAME.DTZ` = zlib -> 6.6 MB `GTAG` v1 memory image (header: size, then table offsets), loaded
  at `0x016FE800` and relocated by `FUN_00324A50`; main copies ~50 global pointers out of it.
- `MAINLA.LVZ` / `BEACH.LVZ` / `MALL.LVZ` are zlib streams of a `WRLD` image (header `"DLRW"`);
  MAINLA inflates to 0x54F358 bytes at `0x756680` (read into `0xA8FE00`, inflated by
  `FUN_0021FA38`, relocated by `FUN_00324A50`). Sectors then stream from the matching `.IMG`
  through CDSTREAM.
- **zlib 1.2.2** (version string at file offset 0x3A6250; message strings "invalid distance too far back" ...),
  built with the EE's 64-bit `long`: `z_stream` = next_in 0, avail_in 4, total_in 8 (8 bytes), next_out 0x10,
  avail_out 0x14, total_out 0x18, msg 0x20, state 0x24; `inflate_state` = mode 0, ..., wsize 0x2C, whave 0x30,
  write 0x34, window 0x38, hold 0x40 (8 bytes), bits 0x48, lencode 0x58, distcode 0x5C, lenbits 0x60, distbits
  0x64 (mode BAD = 27). **FUN_00184428 = inflate_fast** (OFF = 1, pre-increment pointers) - read from its loads,
  2026-10-25. It is the busiest guest function while streaming: ~12% of guest time in a standing profile window.
  Native since 2026-10-26 (PERFORMANCE.md 14). The game's whole-file inflates (GAME.DTZ, the LVZ images) pass
  `avail_in` ~16 MB - "enough" - so the input buffer is not known by its length; one stream decodes ~8 KB chunks
  into a ring at 0x4D3E80 / 0x4D6080 / 0x4D8280 and relocates pointers in each chunk in place right after.
  With the native inflate the boot's loading screen shows 0.7-1.2 s (1.2-1.6 s before; `tools/scenes.py` shoots it
  at 1.0).

## 9. Streaming and sound (CDSTREAM.IRX)

- CDSTREAM.IRX is Rockstar's IOP driver for **both** disc streaming and sound. Three SIF RPC servers
  (IOP threads):
  - `0x65686577` - stream reads. EE client `0x505B48`: fn 1 = read `{channel, EE dest, LSN, -bytes}`
    (size negated), fn 2 = poll (`0xFA` busy, `0` done). The first request is GAME.DTZ (0x217E70 bytes).
    EE side (2026-10-24): **FUN_00221818(channel, dest, lsn, size)** - size in sectors or -bytes - flushes the
    cache over the buffer, calls fn 1 (reply 1 = accepted), then **FUN_00221678(error word)** shows the disc error
    screens (codes 0xFB-0xFF, jump table 0x4ACFA0); **FUN_002218f0(channel)** = fn 2; **FUN_00221968()** = fn 5
    (no arguments, always 0 seen); fn 0 = init `{6}` from FUN_002215a0. Channel 5 carries most reads. Counted in
    boot + 35 s of play: fn 5 x3011, fn 2 x577, fn 1 x336. **Native since milestone 6 step 1**
    (`src/game/vcs_stream.cpp`): the three EE functions replaced, reads copied from the disc image by a host
    thread, a poll waits up to 20 ms for its read (the game polls at once and would otherwise lose a frame per
    read). 14 MB take ~5 ms; boot and LOAD_SCENE teleports as fast as through the IOP (game-bound).
  - `0x65686578` - EE client `0x4CE2C0`, bound by `FUN_0010DCE8`.
  - `0x65686579` - EE client `0x4D3D40`, bound by `FUN_0010E918`. Commands go through
    `FUN_0010E970(cmd, arg)`: buffer `0x4CE300`, the reply's first word is the result. Seen:
    `0xA0000` (count, 0x6D8 = 1752 sounds), `0xA0B00` / `0xA0C00` per-sound queries, `0xA0D00` load
    bank, `0xB0100` bank-load status (1 = loaded).
- `FUN_0010D868` = sound init (skipped if `*(0x481900) != 0`), called from `FUN_002A6330`, which then
  loads a bank and loops `while (FUN_0010DE78() != 1) DelayThread(1000)`.
- On the IOP the load handler (`0x22DC0`) builds `\AUDIO\SET%s_PS.SDT;1` with sysclib `sprintf` and
  spins `while (!sceCdSearchFile()) WaitVblankStart()`. Banks: `AUDIO/SETn/SFXnn_PS.RAW` (ADPCM) +
  `.SDT` (table).
- CDSTREAM's audio thread (entry `0x1FCE8`) waits on a semaphore signalled by libsd
  transfer-complete and SPU2 IRQ handlers (`sceSdSetTransCallback`, `sceSdSetIRQCallback`).
- The bank-load RPC handler (fn `0xA0D00`) signals the reader thread and then polls for completion
  *inside the RPC call* (the runtime's nested-RPC model needed `yieldFromCall` for this).
- Bank load: ~1.7 MB of ADPCM by IOP DMA channel 4/7 into SPU2 RAM; music and dialogue stream
  through voice loops refilled on SPU2 IRQ-address interrupts.
- `DelayThread` (`0x468318`) = `SetTimerAlarm` (EE T0, handler `0x451038`) + `WaitSema`; a fresh
  semaphore per call. libsd `sceSdInit` waits for `STATX & 0x7FF == 0` after reset; STATX bit 7
  (DMA busy) only while `ATTR & 0x30`.
- SPU2 features in use (measured 2026-10-23 with `PS2X_TRACE_SPU2=1` at Fort Baxter, on foot): no pitch
  modulation (PMON 0), no noise (NON 0). Reverb is configured *off* the way libsd does it: both cores route every
  voice to the wet path (VMIXEL/ER `0xFFFFFF`, MMIX `0x0FF0` / `0x0FFC` with the wet gates set), but the work area
  is an 8-halfword dummy at the top of sound RAM (core 0 ESA `0xEFFF8`..EEA `0xEFFFF`, core 1 `0xFFFF8`..`0xFFFFF`),
  ATTR bit 7 (effects enable) is clear (`0xC000` / `0xC041`), EVOL and vIIR are 0. Main volumes `0x3FFF` (direct).
  Gameplay peaks at Fort Baxter are low (~400-1700 of 32767); AutoDMA input is idle on foot.

- **CDSTREAM.IRX's structure** (48,540 bytes, ~6,400 MIPS I instructions; `tools/irxdis.py`, 2026-10-24): the three
  servers are registered with handlers at module offsets 0xDF4 (0x65686577, streaming), 0x36DC (0x65686578) and
  0x57C0 (0x65686579, sound effects); the sound code is ~4,800 instructions (module 0x0F00-0x5A00). It drives the
  SPU2 only through libsd - no direct SPU2 register access: SetParam x36, VoiceTrans x7 + VoiceTransStatus x8
  (bank / stream data into SPU2 RAM), SetSwitch x7 (key on / off), SetCoreAttr x6, SetAddr x5, GetParam x1 (ENVX),
  Set{Trans,IRQ}Callback, Init; cdvdman (Read / Sync / SearchFile / GetError / DiskReady / Break ...) for its own
  reads; 7 threads, 8 semaphores. libsd's import ordinals (LIBSD.IRX's order, 4 = sceSdInit) were told apart by the
  call arguments (GetParam(core | voice << 1 | 0x500 = ENVX), 36 SetParam sites).
- **What the EE asks of the IOP** (`PS2X_TRACE_RPC`, boot + 35 s of play including driving, 2026-10-24): only
  CDSTREAM's three servers. 0x65686579 (sound effects) 23,901 calls in 46 functions: `0xA0A00`-`0xA0A2B` (0xA0A07,
  0xA0A09, 0xA0A2B ~950 each), `0xA0B00` / `0xA0C00` x7722 each (per-sound queries), `0xB0000` x3016, `0xB0100`
  x1908 (bank status), `0xA0D00` x3 (bank loads), `0xA0000` once. 0x65686578: 6,595 calls - `0xB00` x3022,
  `0x80E00` x3207, `0xC00` x224, `0x80700` x120, `0x80000`-`0x80221`, `0x90000`-`0x90400` a few. No PADMAN /
  MCSERV RPCs in play (pads and the card don't go through RPC here). All nine IRX modules run as IOP code.

### 9a. The sound engine, read from CDSTREAM.IRX (native since milestone 6 step 2, 2026-10-24)

How it was read: `tools/irxdis.py --decompile` (headless Ghidra on the module as a raw MIPS image, import stubs and
exports named, `tools/ghidra/DecompileAll.java`) for the logic, the plain listing for register-level detail, and the
SPU2 write traces of the emulated IOP (`PS2X_SPU2_TRACE`) as the final word. **Ghidra drops stores to hardware
registers it thinks are dead** (a write followed by another to the same address, e.g. libsd's `ATTR &= ~0x30` before
the voice reset) and reorders stores (SPDIF: the IRX writes 0x7C8, 0x7C0, 0x7C6) - the traces caught both. Offsets
below are module offsets (CDSTREAM loads at IOP 0x1D600 on the emulated IOP); "data" is module data.

- **Replies**: both servers answer with a pointer to one result word (0x8160 effects, 0x7FD0 music); the EE asks for
  64 bytes (1444 for `0xB0000`) and only the first word means anything. Commands that return nothing leave the old
  word in place (`0xA0F00`, `0xB0000`, `0xA0200`; music `0xB00`, `0xC00`, `0xD00`, `0x100`, `0x90400`, `0x90500`).
  The request's first word is the argument; `cmd & 0xFF` is a second one.
- **Effects server 0x65686579** (handler 0x57C0): `0xA0000` init(extra sounds) -> 1; `0xA0200` shutdown (key off
  all); `0xA0A00+v` voice v playing (ENVX != 0); `0xA0B00` / `0xA0C00` a sound's length in samples (bytes x 7 / 4) /
  sample rate; `0xA0D00` request bank (arg >> 8 = bank, arg & 0xFF = 0xFF to load); `0xA0F00` effects volume
  (signed byte, 0x7F); `0xB0000` the voice block; `0xB0100` bank status (1 loaded, 2 loading); `0xB0200` / `0xB0300`
  is a special sound ready / load one (arg >> 8 = sound, & 0xFF = slot type).
- **The game decides by `0xA0A00+v`** whether an effect voice is still sounding (ENVX != 0, ~150 queries a second
  while driving): an engine loop it believes stopped is keyed on again. A native port that read the wrong voice's
  envelope (`index | core << 1` for libsd's `core | index << 1`) made the bike's engine restart every frame (a short
  sample looping fast, sometimes silence at speed) and cars play rev samples while slowing (found 2026-10-24 by the
  user; 676 key-ons vs the IOP's 156 over the same ride, 91 back-to-back restarts vs 0).
- **Vehicle skid sounds: `FUN_001BA600`** (cAudioManager::ProcessVehicleSkidding; found 2026-10-24 through the float
  constants 13000.0 / 35000.0 of the pitch formula; a1 = cVehicleParams: +0 type, +8 squared distance, +0xC vehicle,
  +0x10 transmission, +0x18 speed along the vehicle's forward axis). Vehicle types 0 / 9 have four wheels (count of
  wheels on the ground +0x7FC, gas pedal +0x800, wheel states +0x804), 6 / 8 (bikes) two (+0x668 / +0x66C / +0x670);
  wheel states 0 normal, 1 spinning, 2 skidding, 3 locked. Per wheel: drive type (transmission +0x5C, 'F' / 'R' /
  '4') picks `FUN_001BA9A8` for driven wheels (spinning: (gas - 0.4) x 1.667; locked / skidding: max of that and
  |speed| / max velocity (transmission +0x50)) or `FUN_001BAB18` for the others (skidding only), both raised to
  |turn speed z| x 20 (vehicle +0x78), capped at 1. The largest x 55 is the volume before distance (40 m). Sound by
  the surface under the vehicle (+0x137 - 2, jump table 0x4A7EA0): grass / hedge sound 239 (a hiss) at
  35000 + 13000 x skid, 1/4 volume; gravel / sand sound 175 at 5000 + 3000 x skid; everything else (tarmac) **sound
  260, the screech, at 11000 + 5000 x skid, +2000 for bikes**. A bike at 120 km/h held on R1 and turned: front wheel
  skidding, rear locked, screech at volume ~36 (gas held) / ~25 (gas off), pitch 16,000-18,000, as long as the skid
  lasts (`VCS_SKID_LOG=1` logs the inputs for the player's vehicle).
- **Voices and cores**: the effect voices 0-23 are core 0, 24-43 core 1 voices 0-19 (music: core 1 voices 22 / 23); the
  game hands out voices in turn (a machine-gun burst walks 12/13, 14/15, ... - a left / right pair per shot). Core 0
  reaches the output only through core 1's external input, scaled by core 1's AVOL, which sceSdInit sets to 0x7FFF
  (BVOL, the AutoDMA input, 0). An SPU2 emulation that gets AVOL wrong silences ~half the game's sound effects at
  random (fixed 2026-10-26, PROGRESS.md).
- **Init** (0x3B10): `sceSdInit(0)`, SPDIF mode 0x800, main volumes 0 then 0x3FFF, a 128 KB IOP buffer, then every
  bank's `\AUDIO\SET<b/10>\SFX<b>_PS.SDT` read into one sound table: **12 bytes per sound** - offset in the bank's
  .RAW, bytes, sample rate - indexed from bank b's first sound (68 constants written by 0x3B10 to data 0x9FC0; last
  bank sized by the init argument: 1). ADSR of all 48 voices 0x0F0F / 0x1FC7.
- **The voice block** (`0xB0000`, 1444 bytes, sent every frame): words 3-4 key-on mask per core, 5-6 key-off mask
  per core, then eight arrays of 44 words from word 9: sound, bank, -, -, rate (Hz), pan (0-127), volume, -. Voices
  0-23 = core 0, 24-43 = core 1 voices 0-19 (core 1 voices 22 / 23 are the music). Applied by the thread 0x4B8C:
  key off; per voice: start address = sound offset + the bank's SPU2 address + 0x30 (past the VAG header) - a voice
  whose bank is not loaded is not keyed on -, pitch = rate x 4096 / 48000, volume L / R = min(2 x vol x (127 - pan) /
  127, vol) / min(2 x vol x pan / 127, vol), times the effects volume; then key on (KOFF + KON of the same mask).
- **Banks** (68; SPU2 address table in data 0x8000): 0-1 at 0x79810, 2 = specials at 0x21810, 3-0x27 "level" banks
  sharing 0xD010 (loading one unloads the others), 0x28-0x3C "building" banks in two slots at 0x21810 (the quieter
  slot is replaced; the loader prints "BUILDING BANKS NOT USED"), 0x3D-0x42 one area at 0x6F010, 0x43 specials.
  Loading (thread 0x50DC): the .RAW through the 128 KB buffer, `sceSdVoiceTrans` on core 0 in 128 KB pieces.
- **Special sounds** (speech, mission audio): sounds 0x125-0x16BA come out of bank 2's .RAW, sounds above 0x1750 out
  of bank 0x43's, one at a time, into a slot by type: 0-4 fixed (0x3A810, 0x45010, 0x4F810, 0x5A010, 0x64810), 5-7
  at 0x74010, 0xFF a ring of 5 at 0x21810 + n x 0x5000 (voices find a ring sound among the last two loaded).
- **Music server 0x65686578** (handler 0x36DC, thread 0x26E8): `0x80000` init (finds the 112 streams - names at
  data 0x6410, 40 bytes apart: radio stations, ambience, news, cutscene audio; SLES builds swap in WAVE_EU.VB) ->
  the thread id; `0x80200+n` open stream n at arg ms; `0x80700` stop; `0x80E00` state; `0x90000` a stream's length in
  ms (bytes x 7 / 256); `0x90100` position in ms; `0x90200+n` preload n held (cutscenes) / `0x90300` start it;
  `0x90400` mono; `0x90500` loop; `0xB00` volume at the next step; `0xC00` volume now (left voice gets the high
  half, right voice the low half); `0xD00+core` a core's main volume.
- **Streams** (.VB): stereo ADPCM at 32 kHz, interleaved in 8 KB chunks (L R L R ...). Two 256 KB IOP buffers read
  from disc; two 16 KB SPU2 rings at 0x5010 (left) / 0x9010 (right) played by core 1 voices 22 / 23 as loops. The
  IOP marks the ADPCM block flags in each 8 KB chunk before sending it (first block 6 = loop start or 2, last block
  of the ring 3 = jump back). The IRQ address sits at the start of the half that just started playing: the IRQ
  (every 448 ms) refills the other half - left, then right on its DMA completion, then the IRQ moves. A start
  position in ms maps to a 16 KB-aligned offset piecewise over eighths of the file (0x1524).
- **The music thread** is a state machine driven by one semaphore (max count 1) signalled by commands, DMA
  completions (`sceSdSetTransCallback`) and the SPU2 IRQ (`sceSdSetIRQCallback`): 0x80200 open -> fill both disc
  buffers -> 0x1000 / 0x7000 / 0x2000 / 0x8000 send the four ring halves -> 0x3000 IRQ armed -> 0x4000 preloaded ->
  0x5000 playing (keys on, volume, IRQ enable) -> 0x6000 stop. A stop request takes effect at the next step.
- **Where a station resumes** (2026-11-14, GitHub issue 117; Ghidra on the functions below, then the records read in the
  running game with `rig.peek` and the opens logged by `VCS_MUSIC_LOG=1`): the EE's music manager (0x4E41E0) keeps a
  12-byte record per stream from **+0x18**: the stream's length (+0x18), the position it stopped at (+0x1C, taken
  from cSampleManager FUN_0010E6F0 when the manager stops the stream: getting out of a car, the level swap in
  FUN_001891A0 mode 2) and a **count** (+0x20, zeroed at the same time). +0x575 is the station wanted and +0x576 the
  one playing (0x71 none; 0x0A the on-foot stream, 0x21 the announcement). **FUN_0018B668** adds 1 to the count of all
  0x35 streams; the manager's service (FUN_00189AD0) calls it on every path out, once per frame, and FUN_001896A0
  calls it while a cutscene stream holds the music. Tuning in (**FUN_0018B6A8**) opens the stream at +0x1C + count x
  1500 + 100 (no count for streams 0x15 - 0x1C; 0 for those above 8 outside that range), modulo the length unless the
  stream is 0x17. A count is a 1/30 s frame (on the PS2 a station kept going in real time while it wasn't heard). At
  60 fps the counts ran at 59.5 a second instead of 30, so the time out of a car counted double. The native port
  scales that function by step / (50/30) (`src/game/vcs_music_timing.cpp`; PROGRESS.md has the numbers).
- **Timing the game relies on**: after opening a radio station the EE sends the station's volume 3 samples later;
  on the IOP the preload's four 8 KB DMAs take ~22 samples, so the volume is in before key-on. A preload done
  instantly started the radio at the old volume (0) for one refill period (found by the replay comparison).
- **The level swap waits for the music to stop** (found 2026-11-02 with `tools/cruise.py`: the longest hitches of a
  drive across the bay, 150-410 ms, all game-thread idle; `PS2X_WAIT_LOG`, then `VCS_TRACE_DELAY=1`, which also logs
  the music manager's mode changes now). **FUN_003C6D08** swaps the level when the one wanted (`*0x488C60`) differs from
  the current (`0x4CD118`, CGame::currLevel: Beach / Mainland): FUN_002FA908(0x520D60, 2) - the music manager
  FUN_001891A0(0x4E41E0, mode); mode 2 stops the stream (0x80700) and then loops `while (state poll 0x80E00 != 0)
  DelayThread(1000)` (return address 0x1892B0) -, the level's sound banks, **FUN_0023BAF0** (the level loader, .LVZ),
  then mode 1 (music back on). The IRX's stop handler (0x200C) only sets the request flag; the music thread sees it at
  its next step, which for a playing stream is the next refill IRQ - up to 448 ms. So the whole game stood until then,
  on the IOP as well (and each `DelayThread(1000)` took 3-6 ms of host time here, so ~100 calls per stop). The native
  driver now runs that step at once for a stop while playing (`VCS_MUSIC_STOP_WAIT=1` = at the IRQ; the sound replay
  comparison keeps the IRQ timing): the swap went from 150-410 ms to the load's own ~40 ms game frame. Other
  FUN_002FA908 callers: cutscenes and menus (modes 1 / 3; mode 2 at 0x3C6DA8 is the level swap).
- **libsd** (LIBSD.IRX, `src/sound/libsd.cpp`): entries are `core | voice << 1 | param << 8` (+0x80 for per-core
  volumes, core stride 0x28 instead of 0x400); the register table is data 0x4CA0. `sceSdSetCoreAttr` 2 / 4 / 6 =
  ATTR bit 7 / 6 / 14, 8 = noise clock, 10 = SPDIF. VoiceTrans mode 0 = TSA, ATTR DMA-write mode (0x20), DMA; the
  DMA interrupt clears ATTR & 0x30 and calls the channel's callback. The SPU2 IRQ handler clears the IRQ-enable bit
  of the core that hit, then calls the IRQ callback. `sceSdInit(0)` resets the hardware, writes a silent looping
  block at 0x5000 through the data port, points every voice at it, keys all on and off.

### 9b. Running without the IOP (milestone 6 step 3, 2026-10-24)

- With streaming and sound native the EE's only remaining IOP call is the stream server's fn 0 at boot (CDSTREAM
  0x0000: read queues + CD thread; the IOP's own sound code reads through its channels 2 and 3, so with the emulated
  IOP on this call must still reach it). `retireIop` (`src/game/vcs_stream.cpp`) answers it natively and switches
  the emulated IOP off: no IRX module is loaded or run (loads report success), no IOP time is emulated.
- Pads and the memory card never went through the IOP here (EE-side HLE in the runtime), nor did the EE's own
  `cdrom0:` file access. IOPRP300.IMG is never needed.
- Boot to gameplay from the rig card: 4.9-6.1 s with the IOP off, on with the native paths, or fully emulated (the
  game is the limit). IOP time per frame: 0.2 ms off, 0.3-0.4 ms emulated.

### 9c. The game's music / effects levels (2026-10-28)

How it was found: RAM dumps (rig `dump`) before and after steps of the pause menu's sliders (Audio page: Music
Volume, SFX Volume - 8 bars each; no dialogue level; then Speaker Setup and Radio Station), then a write watch
(`VCS_WATCH=4cda0c,4cda0e`, `VCS_WATCH_STACK=1`) from boot through a save load and the sliders, then the generated C++
of every writer and caller.
- **cSampleManager at 0x4CDA08**: +4 effects level, +5 music level (u8, 0..127; +6 / +7 / +8 = 0x7F, likely the fade
  levels). Its constructor FUN_0010D718 sets 0x70 / 0x50 (the defaults: 7 and 5 bars). The setters are one store each:
  FUN_0010E2B8 (+4) / FUN_0010E2C0 (+5), reached through DMAudio (0x514A90) FUN_002A6C10 / FUN_002A6C38. The sound
  code reads them (0x1C7110 effects, 0x189B54 / 0x2AE9B8 music); the menu draws its bars from them (FUN_002AE958).
  A slider step is 16; up from 112 the setter's signed-byte test turns 128 into 127.
- **The menu's prefs**: an object at `*0x48F3D0` (heap, 0x1FB5800 in the rig run) with +0x38 effects, +0x3C music (u32),
  getters FUN_002AF320 / FUN_002AF310, setters FUN_002AF328 / FUN_002AF318. Saves carry these.
- **The menu's setters FUN_002FA538 (effects) / FUN_002FA5B0 (music)** (a0 = 0x520D60, a1 = level; a negative byte
  becomes 0x7F) call DMAudio's setter, then the prefs setter. Callers: the Audio page (FUN_002AEF38: return addresses
  0x2AEF84 music, 0x2AEF9C effects), the save load FUN_003ADAE0 at its end (0x3ADD88 / 0x3ADDB0, the prefs' values
  just read from the save by FUN_003ACEF0; at boot too), and FUN_003163D8 (from FUN_003157E0), which sets the defaults
  0x50 / 0x70. The effects RPC 0xA0F00 is not used for this (no call in play): the levels act on the EE side.
- `src/game/vcs_volume.cpp` makes them the settings Audio > Music / Sound effects volume: writes both places at the
  frame kick, takes the Audio page's changes back, and gives every other setter call the player's level (a save load
  logs `[volume] the game sets the music level 80 (ra=0x3add90): the player's 32 instead`).
- **Speech** has no level of its own: it plays on effect voices from banks 2 and 0x43 (9a, special sounds) under the
  effects level, while speech in cutscenes and on the radio is part of their streams. The voice block sends a voice's
  volume only when it changes, so a new sound can start on a voice with its old volume. People near an explosion
  scream (speech sounds). A Voices volume that scaled those voices in the native driver was tried on 2026-10-28 and
  removed (DECISIONS.md).

**The pause menu's sounds (2026-12-24, measured with `VCS_SOUND_VOICES=1` in the game's own menu).** `FUN_002fa808(0x520D60, event)`
plays them: event 0xAA open and close = samples 0xB6 (pan 0) and 0xB7 (pan 127) of bank 0; 0xC5 move and change of page = 0x16BE; 0xC6
confirm and change of a value = 0x16C2; 0xC4 back = 0x16BB (bank 3, pan 63). All at volume 84, 25000 Hz. The global menu plays the same
samples (`playMenuSound`, `src/game/vcs_sound.cpp`), decoded from the disc's banks and mixed on the host: the game stands still behind it.

### 9d. GTA3PS2.IMG: the model archive and its directory (2026-11-03)

Found for the mod loader's game files (docs/MODS.md "Game files"), with the rig reading the tables in a running game
(`tools/img.py table`) and the disc image's own file list (`tools/vcs_disc.py ls`).

- **The disc's file table** (built at boot, section 3): `0x5038A8`, 16 bytes a file - `{name ptr, 0, LSN, bytes}` -
  count at `0x486E8C` (341 files). GTA3PS2.IMG is at LSN 870012, 54,030,336 bytes (26,382 sectors); BEACH / MAINLA /
  MALL.IMG (the world, streamed by the level code, 6b) and MOCAPPS2.IMG (with its MOCAPPS2.DIR) are other files.
- **No directory on the disc**: GTA3PS2.IMG's is CStreaming's info, from GAME.DTZ - `*(*(0x489FF8) + 200)`, **0x18
  bytes a resource**, indexed like the model ids (`+0xC` byte: the load state, 1 = loaded; `+0x10` the offset and
  `+0x14` the size **in sectors inside GTA3PS2.IMG**, `0xFFFFFFFF` = no data; links and `0xAAAA` fill elsewhere).
  8482 records (the array ends there), 1580 with data. The game streams an entry with `FUN_00221818` at
  `LSN = 870012 + offset`, `size` sectors - one read per entry, into a buffer of the entry's size.
- **Names are keys**: a model info (`*(0x486518)[id]`) holds at **+0x8 the key of its name = ~CRC32 of the upper-case
  name** (CKeyGen; `ADMIRAL` -> `0xAB691458`). The names themselves are not kept; a vehicle's text key (+0x158) is its
  model name when the keys match - 75 vehicles named that way (`admiral` 171: offset 7242, 37 sectors; `cheetah` 172:
  7284, 30).
- **Entries are relocatable**: the CHEETAH's entry served as the ADMIRAL's (smaller: the rest of the buffer zeros)
  loads and draws a Cheetah under the name Admiral, no crash (`tools/gamefiles_check.py`) - a model resource carries
  what the game needs to place it anywhere in the streaming memory.
- **GTA3PS2.IMG is read as an open file**: `FUN_00220EC8(file, ?, bytes)` reads from the open-file records at
  `0x5058A8` (0x14 bytes: {?, LSN, bytes, position, ?}) at `LSN + position / 2048` and moves the position on, held to
  the file's size - so an entry's offset past the archive's end is cut back to it (found when a larger mod entry,
  moved past the disc, was never read: 2026-11-03). Raising the archive's size there (and in the file table) lets
  the game read it.
- **Loose files go through the same stream**: `AMERICAN.GXT` / `ENGLISH.GXT` (and `MAIN.SCM`) are read by
  `FUN_00221818` at their file-table LSN, `bytes` long - a mod's copy laid over those sectors is what the game loads
  (a GXT with "Admiral" written "ADMIRAL" made the game's text for the key ADMIRAL read "ADMIRAL", 2026-11-03).

- **A vehicle's entry** (`admiral.mdl`, 75,776 bytes): a relocatable resource - magic `ldm\0` ("mdl" reversed), then
  sizes and the relocation table's offset (`0x12095`, `0x1182c`, `0x11880`, 0x1e2 ...: the LCS / VCS resource header,
  to be mapped). Its strings are **the frame names of a PC VC `.dff`**: `chassis_dummy`, `chassis_hi`, `chassis_vlo`,
  `wheel_lf/rf/lb/rb_dummy`, `door_lf/rf/lr/rr_dummy`, `bonnet_dummy`, `boot_dummy`, `bump_front/rear_dummy`,
  `windscreen_dummy`, `wing_lf/rf_dummy`, `car_parts`; and its textures' names: `admiral868bit_sl` (the body),
  `xv_vehiclegeneric_sl`, `xv_vehiclegrunge_sl`, `xv_scratch_sl`, `xv_vcs_licenseplates_cs`, `xv_vc_crackedglassa_sl`,
  `xv_vehiclesteering_sl` (found 2026-11-03 with `tools/img.py extract admiral` and a strings pass).
- **The `ldm` / `tex` resource layout** (2026-11-03, `tools/mdlinfo.py`, `tools/dff2mdl.py`, `tools/txd2xtx.py`;
  aap's storiesconv as a reference): a 0x20 header `{ident, shrink, fileSize, dataSize, relocTab, numRelocs,
  globalTab, u16 classes, u16 functions}`; pointers are file offsets, each listed in the relocation table. The game
  keeps `[0, dataSize)`; what follows is the global table, the relocation table and - **after the relocation table** -
  strings read once at load: the materials' texture names (`admiral868bit_sl` at 0x12084 of 0x12095). A rewritten file
  has to move that tail as a whole and every pointer into it.
- **A vehicle `ldm`**: at 0x20 `{element group, extras count, extras, paint}`: the **first-colour paint list** at 0x2C
  (30 material pointers, null-ended when fewer) and the **second-colour list** at 0xA4 (25); the game colours those
  materials with the car's colours (the ADMIRAL lists 14 materials, all first colour; the COMET 15 + 2). Paint
  materials use `xv_vehiclegrunge_sl` / `xv_scratch_sl` (the dirt and scratches over the colour) or the car's own
  texture. Node `RslNode`: modelling matrix +0x10, child +0x90, next +0x94, name +0xA8 (size 0xB0); element: node +4,
  geometry +0x14, group link +0x1C; an intact and a damaged element per `X_dummy`. Geometry: a 32-byte RslGeometry
  (materials list +0x0C, count +0x10), the 0x40 PS2 header, 0x30-byte meshes, the DMA data (section 6d's batches).
  Material (16 bytes): `{texture name, RGBA, 2, matfx}` - a null name is drawn in its colour; matfx points at the
  effect data (paint's reflection).
- **A vehicle's elements, more** (2026-11-03, the player's review of converted VC cars): an `X_dummy` holds its
  intact element(s) - **object flags (+2) bit 4 set** - and its damaged one (bit clear, component id +0x2A one higher),
  in either order in the group's list; a van's door dummy holds two intact pieces (door, window) and one damaged.
  Extras are a list of their own at 0x28 (count 0x24), elements whose nodes hang free (no parent: root-relative), not in
  the group. At load `FUN_00394438` gives each element a render callback by its node's name: `moving_rotor` ->
  `0x36e100`, `moving_rotor2` -> `0x36e1f8` (drawn translucent, sorted by distance), `extra*` and the rest by whether a
  material has alpha. A helicopter's `moving_rotor` is a blur disc (texture `rotor` or `black64a`, in the vehicle's own
  dictionary) faded in with the rotor's speed, `static_rotor` the blades. The 0x30-byte mesh header ends with the
  mesh's **int16 bounding box** in the geometry's quantised space (min xyz, max xyz, two units out), the geometry header
  (+0x1C) with the union; mesh +0x18 is an int the storiesconv notes tie to the raster (0 in 169 of the game's meshes).
  Every vehicle's TXD has the vehicle's name; `boxvil`, `enforce`, `fbiran`, `policem`, `sabretb`, `washin` are VC's
  `boxville`, `enforcer`, `fbiranch`, `police`, `sabretur`, `washing`. The wheel models `wheel_rim` .. `wheel_smallcar`
  (320-329, VC's names) have no streaming data: resident, from GAME.DTZ.
- **Texture dictionaries** are archive entries too (ident `tex\0`, 823 of them): **TXD slot `i` is streaming entry
  `*(*(0x489FF8) + 8) + i`** (7534 on this disc; then `+0xC` 8365, `+0x10` 8392, `+0x14` 8482 the total). A model
  info's TXD slot is the halfword at +0x1E (ADMIRAL 167 -> entry 7701, COMET 262 -> 7796). The TXD store's pool is
  `*(0x489ECC)` = `{items, flags, size 2000, ...}` with 0x1C-byte items `{RslTexList *, refs, name[20]}` - a vehicle's
  TXD carries the vehicle's name (found in a RAM dump: the pool header holds the name "TexList"). The resource: at
  0x20 the RslTexList `{object (type 6), texturesInDict {next, prev}, lInInstance}`; per texture `{raster, dict,
  lInDictionary {next, prev}, name[32], mask[32]}`; the raster `{0, upload word, texels, flags}` with flags = log2 w |
  log2 h << 6 | depth << 12 | levels << 20 | swizzle << 24 and the upload word `0x450000 | row bytes` (4 bit) or
  `0x250000 | row bytes` (8 bit). The texels are linear, the palette after them (RGBA, alpha 0..0x80; 8 bit in CSM1
  order: index bits 3 and 4 swapped). **Every texture on the disc is 4 or 8 bit, one level, unswizzled, 8..256
  pixels** (a survey of all 823 dictionaries).

### 9e. Memory: the main heap and the streaming heap (2026-11-03)

Found when VC car mods (4-5x the size of VCS's cars) made `LOAD_ALL_MODELS_NOW` spin after five of them (11e: the
game's own cars do that after 28); read with headless Ghidra (`tools/eedecomp.py`) and a RAM dump taken in game.

- **One heap type** (`FUN_002bb768(heap, base, size, granularity)` builds it): `+0x0` size, `+0x4` the
  out-of-memory callback (called by the large-block allocator `FUN_002bc7e8` when the free list `+0x8` has no fit),
  `+0xC` first block, `+0x10` end, `+0x14` bytes in use, `+0x24..` 64 pools for blocks up to 256 bytes
  (`FUN_002bc730(heap, size)`: pools, else `FUN_002bc7e8`). Blocks are `{size, flags}` headers (flags < 0: free);
  `FUN_002bc268` prints a "HEAP DUMP" (size / in use / free / wastage / pools) - debug code, never called.
- **The main heap** `0x51D6A0` (`FUN_002bb658` returns it, built once by `FUN_002bb6a0` ->
  `FUN_002bb6f8(0x74DF54, 0x18920AC)`, granularity 0x80000): everything from the end of the executable's data
  (`0x74DF54`) to `0x1FE0000` - 24.57 MB. In game (Vice Point, after a load) **23.03 MB in use**: about 1.5 MB slack.
  Out of memory it calls `FUN_0021c468`, which removes vehicles and peds the player does not see and retries.
- **The streaming heap** `0x51F420`: `FUN_002e5688(heap)` takes **0x567000 bytes (5.4 MB)** from the main heap
  (`FUN_002bd178`, kept at `heap + 0x130`) and builds the heap in it - base `0x1180B78` in the dump, its blocks
  between it and `0x16E77F8`. **Every streamed resource lives here**: `FUN_003c7ed8` (CStreaming's request) makes room
  (`FUN_003cb760(streaming, bytes)`), then `FUN_003c6478` allocates the entry's size from `0x51F420`
  (`FUN_002bc730`) and the read goes straight into it (`FUN_002213d0`). Out of memory it calls `FUN_0021c300`:
  CStreaming removes what it can (`FUN_0021c270` -> `FUN_003cba50(0)`), the heap is **defragmented**
  (`FUN_002bcfc0(0x51F420)`: resources are relocatable, 9d), and the allocation is tried again. In the dump: 89 blocks,
  4.33 MB in use, 1.07 MB free.
- So VCS keeps about 5.4 MB of models and textures in memory at once (a VCS car with its textures: 30-120 KB, median
  76 KB). Larger resources mean fewer at once; when a script forces loads the game cannot meet it spins
  (`LOAD_ALL_MODELS_NOW`). Within the PS2's 32 MB there is no room to grow the streaming heap by much (the main heap
  has 1.5 MB slack): the plan is more EE memory for the port (FORK.md T10).
- **CStreaming's cap of 51** (read in `FUN_003c7ed8`): before a request it counts the resources on its loaded list
  (`streaming + 0xD8`); at `0x33` or more it calls `FUN_003c9de8(streaming, 0x83)` (call at `0x3C8030`, return
  `0x3C8038`), which removes the least used one even when the heap has room. The other caller is `FUN_003c9f10`
  (return `0x3CA0AC`), the make-room loop: that one is about bytes and stays.
- **In the port (T10, 2026-11-03).** The host holds 64 MB of EE RAM (`PS2_RAM_SIZE`); the game still sees 32 MB
  (`GetMemorySize`, the default thread stack top: `PS2_GUEST_RAM_SIZE`), so its own layout is the PS2's. Game >
  Memory > Streaming memory (`memory.streaming`, `VCS_STREAMING_MB`; src/game/vcs_memory.cpp) replaces `FUN_002e5688`:
  the streaming heap is built at `0x2000000` (past the PS2's RAM) with 12 / 20 / 30 MB - heap `+0x130` = that base,
  `+0x12C` = 1 as the original leaves them, then a tail call to `FUN_002bb768` - and the cap of 51 is skipped for the
  request's caller only (`FUN_003c9de8` with `$ra` = `0x3C8038` returns 0). PS2 (5.4 MB) leaves both alone.
  Measured with `rig.py memstate` (Vice Point, 30 MB): the main heap's use drops from 24.2 to 18.6 MB (the 5.4 MB it
  no longer gives), the streaming heap holds ~6 MB (5.5 MB at the PS2's size); the game only keeps what it asks for, so
  more room shows as more car models in traffic (fewer repeats), not as more world detail - that is the areas (9f).
- **The 20 vehicle models (2026-12-26).** CStreaming lists the loaded vehicle models in 20 slots: `streaming + 0x20` (-1:
  free), the count at `+0x18`, how many it wants at `+0x1C` (12 in game), the next slot at `+0x70`. `FUN_003c8cd8(streaming,
  id)` adds a model that has just been read: with the wanted number reached it first unloads one that no car uses
  (`modelInfo + 0x1C` = 0) and no script keeps (entry flags `+0xD & 0x83`), else takes a free slot, else returns 0. Then
  `FUN_003c7048` unloads the model and requests it again: inside `LOAD_ALL_MODELS_NOW` / `LOAD_SCENE` for ever (the "after 28
  cars" above, 11e), otherwise every frame. Each turn also leaves the model's four wheels (`FUN_00395948`, 0x40-byte elements
  with the callback `0x36DB80`) in the main heap, since `FUN_003c8618` frees them only for a model marked as loaded: a
  soak's dump had ~9,500 of them and a full heap. The port has 140 cars, so 20 models in use happen. Now such a model
  goes on the list of all other loaded models (`streaming + 0xCC`, where `FUN_003c9f10` unloads it when unused)
  (`vehicleModelLoaded`, src/game/vcs_memory.cpp).
- **The main heap's rescue frees the ped pool (2026-12-26).** `FUN_0021c468` calls `FUN_00471788(pool, i)` (peds, return
  `0x21C4D8`) and `FUN_004717d0(pool, i)` (cars, return `0x21C548`) with its counter `i` where a handle (slot << 8 | flag byte)
  belongs: only slot 0 can match, when its flag byte is `i`. A free slot's byte has bit 7. The PS2's 70 peds and 40 cars never
  count to 128, the port's 240 and 140 do: the dead ped of slot 0 was deleted again, and its destructor (by then the base
  class's, vtable `0x491680`) gave the pool's own address back to the heap. The crash comes later, as a call through 0 (`$ra`
  `0x1935C8`, `0x124754`). In the port both return 0 there for a counter from 128 on. The log says `[memory] the main heap is
  full` (8 times at most). Check: `tools/limits_check.py`.

### 9f. The world's streamed areas (2026-11-03)

Read with `tools/eedecomp.py` (`FUN_0023c820`, `FUN_002415b0`, `FUN_002417d0`, `FUN_0023d740`) and RAM in game, for
the pop-in while driving (FORK.md T2).

- The level object (`*(0x48F4F8)` = `0x750340`) streams the high-detail geometry of **areas of 3 x 3 hex cells**
  (cells 125 x 108.25 units) into **four slots** of 0xA0 bytes at `level + 0x2C`, their buffers in
  `0xCB7A80..0x112A660` (~4.5 MB, inside the main heap: not the streaming heap). `+0x248` is the area being drawn,
  `+0x250` the next, `+0x258` another (the words after each, `+0x24C` / `+0x254` / `+0x25C`, their pairs).
- `FUN_0023c820` every frame picks the next area from a predicted point: camera + front x 50 + velocity x 150.
  `FUN_0023c188` chooses the area for a position.
- `FUN_002415b0(level, cell x, cell y)` requests an area; `FUN_002417d0(level, piece)` reads one of its pieces
  asynchronously (`FUN_002213d0`, priority 500), whose callback `FUN_00241440` -> `FUN_00241278` takes the piece and
  starts the next (`level + 0x270` = 4 while reading). `FUN_00242078` says whether an area is in; `FUN_0023d740`
  swaps the next area in once the camera is nearer it than the current one.
- The sectors' draw (`FUN_00240ed8` / `FUN_002409c8`) has no distance LOD: what is in the slots is drawn, the rest of
  the city is the level's low-detail image. The "70 / FOV" scale in `FUN_003fb610` is the sprites', not a LOD.
- `VCS_TRACE_AREAS=1` (src/game/vcs_world.cpp) logs every request, piece read / done and swap with its time.
  Measured on the cruise route (144 km/h over the roofs, the player's mods, 30 MB streaming memory;
  `build/cruise/t10_areas/game.log`): the request names a new cell every ~2.7 s (one cell per 108 m), and is repeated
  every frame until the area is in; 107 cell changes, an area in **~20 ms** after its request (p50; p90 200 ms: behind
  the models' reads), a piece 7 ms (p90 12 ms); the swap comes 1.1 s (p50, p90 2.2 s) after the request - by design,
  when the camera is nearer the new area. So reading is not what makes the pop-in: the detailed city reaches as far
  as the areas in the slots cover, the rest is the low-detail image. Further detail needs more slots (their buffers,
  the chooser) or another source of detail (FORK.md T2). The trace's own logging costs frames (~160 lines a second):
  not for timing runs.

### 9g. Weapon models and dictionaries (2026-11-03)

Read from the extracted entries (`tools/mdlinfo.py`, `tools/txd2xtx.py info`) for PC weapon mods (FORK.md T11).

- **Weapon model infos** are type 4 (byte `+0x10`; vehicles 6), models 330-369 (339 machete, 341 chnsaw, 343 teargas,
  344 molotov, 346 beretta, 347 python, 348 ak47, 349 chromegun, 350 shotgspa, 351 buddyshot, 352 m16, 353 skorpion,
  354 uzi, 355 ingramsl, 356 mplng, 357 sniper, 358 laser, 359 rocketla, 360 flame, 361 m249, 362 minigun). The
  trainer gives them as weapon types (src/game/vcs_trainer.cpp; type 25 holds model 354 `uzi`, 24 model 353).
- **The minigun is two models**: 362 `minigun` (the body) and 366 `minigun2` (the barrels, in their own space,
  `x` -0.46..0.02: the game places and turns them while firing), as in VC; SA keeps both as parts of one `.dff`.
- **The model** (`ldm`): at 0x20 one element (object type 1, flags `0x0004AA01`), not a vehicle's element group (type
  2); its node has no name, parent or child. One geometry, 140-593 triangles, one or two materials (`gun_uzi3`,
  `iz_gun_beretta`). Its file's tail is not a vehicle's order: the relocation table comes right after the data, the
  global table (one entry) after it, strings on both sides (`molotov`: `xv_chromenv` before the relocation table,
  `iz_gun_molotov` after the global table); the header's `globalTab` > `relocTab`.
- **The dictionary** (the TXD of the model's name) holds the weapon's textures and its **HUD icon**, the texture named
  like the model (`uzi`: `uzi` 64 x 64 4-bit + `gun_uzi3` 32 x 32): the HUD finds the icon by the model's name in its
  dictionary, as VC does - with VC's `.txd` converted as it came, VC's icon (and its look) replaced VCS's. Shown by
  the conversion: VC's texture renamed (`uzi_pc`) and VCS's kept, the HUD draws VCS's icon.
- **VCS holds its weapons elsewhere than VC** (found when the player saw VC mods misplaced in Vic's hand). VCS's
  weapon models are VC's own meshes (VC's `gun_uzi2` / `gun_chainsaw2` textures are VCS's `gun_uzi3` /
  `iz_gun_chainsaw2`; VC's originals fitted onto VCS's leave 2-6 mm), each moved in the hand's space and turned:
  4-14 cm along the barrel (+x) and up to 16 cm along z, 2-10 degrees for guns, 15-30 for melee weapons, the
  chainsaw and the minigun. VCS's animations hold the moved models, so a VC model (or a VC mod, made to sit where
  VC's own does) is drawn into Vic's palm, a chainsaw's handles miss his hands. `tools/weaponfit.py` fits VC's
  originals (read from a VC PC's `models/gta3.img`) onto VCS's models into the converters' table
  (dff2mdl.WEAPON_PLACES; San Andreas holds its weapons as VC does - the table places SA mods too, MODS.md): by their
  outlines (side, top and front silhouettes, intersection over union), not nearest
  points - where VCS's model is another mesh (VC's M4 onto VCS's M16, VC's rocket launcher with its rocket) a
  nearest-point fit (ICP) slid along the barrels and left the grips 10 cm apart, or turned the launcher over. Some are
  other meshes: ak47 (VC's ruger), m16 (m4), m249 (m60), rocketla, minigun - fitted by grip and magazine.

### 9h. Draw distances: the city's detail, entities, population (2026-11-03)

Read for FORK.md T2 with `tools/eedecomp.py` (the world draw `FUN_0023e748`, the area chooser `FUN_0023c188` /
`FUN_0023c820` / `FUN_0023d740`, the piece reader `FUN_002415b0` / `FUN_002417d0` / `FUN_00241278`, CRenderer's
`FUN_0035efd8`, CCamera::Process `FUN_00378dd8`), then measured in game with the rig (`peek` of the level object and
its lists; `pokef` of the scale below with screenshots).

- **The city is two images.** The level's sector list for the current cell (9f: slot `+0x248`, its list `*(slot +
  0x20)`: `+0` (id, geometry) pairs, `+4` their count (u16), `+8..+0x2C` ten bucket pointers; 9 buckets of 0x50-byte
  sector records, sorted by sector id) holds **the whole map**: at Vice Point 585 sectors with centres from -1135 to
  +1173, downtown 367, Little Havana 633. Buckets 0 / 1 / 2 / 6 are the **low-detail city** (ids above ~5500, 0.3 -
  2.6 km away, radii 40 - 400), whose geometry is resident at `0x700000..0xC00000` (loaded with the level); buckets
  3 / 4 / 7 (and some of 6) are the **detailed city** (ids below ~5000), only within **~260 m of the camera** (p90
  235 m, at most 290-360 m), its geometry in the cell's piece and its 3 x 3 area's piece (owner tags in the table:
  `0x40000000 | y << 16 | x` the cell's, `0x80000000 | ...` the area's). A low-detail sector that a detailed one
  replaces near the cell carries bit 0x8000 (hidden) in that cell's list. So the pop-in while driving is the cell
  change: the detailed band ~250 m around the camera moves with it (the cross-fade below softens it).
- **Sector record** (0x50): `+0` u16 id | 0x8000 hidden (bit 0: a second pass), `+2` u16 index into the level's
  geometry table `**(level + 0x1C)` (0xC entries: geometry, its cached DMA packet, owner tag), `+4/+6/+8/+A` half
  floats: centre (world) and radius (the frustum test `FUN_003816f8`), `+0xC` a matrix pointer or 0, `+0x10..+0x4F`
  the matrix - relative to its own cell's centre (`FUN_00241f00(cell x, y)`); the draw moves the world origin there
  (`FUN_0018ed28`, `0x6FE980..0x6FE98C`). Ids below 0x20 are the moving sectors, placed every frame from
  `level + 0x5E0 + id * 0xD0`. The draw skips sectors (all of them, also in `FUN_00240ed8`) while the packet buffer
  `0x520F90` has less than 0x12C00 free of 0xE6670.
- **Cross-fade**: after a swap (`FUN_0023d740`) `level + 0x264` = 0x1DF counts down (`FUN_0023c820`, by the time step
  times `0x487018`); while it is above 0, `FUN_0023e748` merges the current and the previous cell's lists by id
  (one draw for a sector in both, `FUN_0023e548` with the fade alpha for one only in either), the previous cell's
  with the world origin at its centre.
- **Cell pieces** (the level's piece index `*(level + 0x1C) + 4 + y * 8`: base, first x; 36 rows of 14-19 cells, x
  starting at 2 / 3 alternately - the hex grid): 0x20 bytes each, `+0` 'DLRW', `+8` bytes read, `+0xC` bytes
  kept, `+0x18` offset in the level's image; 110-220 KB apart in the image. `FUN_002417d0` reads a piece into the
  slot's buffer cursor (`level + 0x280`, file `level + 0x278`, async `FUN_002213d0`, priority 500) and appends it to
  the slot's lists; `FUN_00241278` relocates it (`FUN_00324ac0`) and starts the next queued piece (`level + 0x414` of
  them at `level + 0x294`). The area pieces (`+0x24C/+0x254/+0x25C`, keyed by cell / 3) register their geometry in the
  same table through `FUN_0023c018` (owner `0x80000000 | area`). The slot buffers share `0xCB7A80..0x112A660`.
- **Seen**: with the camera 150 m ahead of where the cell was chosen (the streaming frozen, the free camera moved back)
  the band reaches further along the view and the camera's own surroundings stay detailed; 250 m ahead the buildings
  at the camera are low detail - the cell's list stops ~1.5 cells out.
- **Entities** (objects, crowds; not the city) are VC's CRenderer: the sector lists of the world's entity grid
  (`FUN_0035fae8` / `FUN_0035fed0` / `FUN_003602f8`, as VC's ScanSectorList) call **SetupEntityVisibility
  `FUN_0035efd8`** (0 invisible, 1 visible, 2 offscreen but near, 3 request the model) and fill the visible lists
  `0x742B80` (count `0x4CD598`), `0x744AC0` (`0x4CD59C`: vehicles, peds), `0x746C80` (`0x4CD5A0`), `0x746A00`
  (`0x4CD5A4`, at most 0x95, within 30 / 65 m). The camera position for it is `0x6F3C00`. Model info: `+0x10` type,
  `+0x28` atomics, `+0x2C` LOD distances, `+0x38` count, `+0x39` fade alpha, `+0x3A` flags. GetAtomicFromDistance
  `FUN_003a52f8`: the first atomic with `distance < lod[i] * LODDistMultiplier`; GetLargestLodDistance `FUN_003a5380`;
  past it a 20 m fade, the model streamed within +50 m (+30 without fade), beyond 330 m the distance is clamped to
  the largest LOD distance. VC's IDE distances in VCS's data (e.g. model 0x1D1E and 0x18F5 forced to 300).
- **Sector grid frustum scanning (vehicle vs. on-foot)** (found 2026-11-05 for T2 prop popping):
  In `CRenderer::ConstructRenderList` (`FUN_0035e620`) and `ConstructRenderList_FadingEntities` (`FUN_003606c8`),
  Rockstar switches on camera mode (`0x006F4540 + activeCam * 0x270`):
  In vehicle modes (1 and 37), it calls `FUN_0035e590` to project ray planes and calculate a full 2D sector bounding
  box (extended to 600m..1000m with 350m corner turning radius).
  In all on-foot camera modes, it branches to `FUN_0035dea8` (`CRenderer::ScanSectorList_FrustumTriangle`), which
  rasterizes a 3-point sector triangle (apex at camera, two endpoints at hardcoded 300m ray depth `0x43960000`).
  Sector contents (props, building attachments) beyond 300m were completely omitted from scan lists until the player
  walked closer. Intercepting `FUN_0035dea8` to scale the ray endpoints to 800m..1000m extends sector scanning across
  the whole map on foot without touching camera state.
- **Rendering the lists, vehicles' classes, the draws' origin** (found 2026-11-04 for DISTANT_LIFE.md A2):
  `FUN_0035c4b8` walks the four visible lists (entity pointers, 4 bytes each) calling each entry's vtable `+0x40`
  (PreRender), then the moving list at `0x6F40D0`; the render functions that read the lists are `FUN_0035cd98` /
  `FUN_0035d308`; `FUN_0035c2c8` empties them. The vtable is at entity `+0x5C`, Render at slot `+0x44`. Vehicle
  classes by vtable (the pool in a street and a car made by the rig): `0x48F8C0` cars (Sentinel 211, 184, 236, 243,
  259...; Render `0x14C308`), `0x490F10` (models 191, 212; `0x343F30`), `0x4901C8` the ambient planes (model 280,
  1-3 km away, no clump; `0x22CF80`), `0x491680` (238, no clump). Every Render ends in **CEntity::Render
  `FUN_003c3e58`**: entity `+0x50` the RW object (type byte 1 an atomic: its callback `+0x24`; else the clump's
  render `FUN_0039ec18`). Hooking the class Render (`0x343F30`) saw nothing for the cars - CEntity::Render is where an
  entity's draws begin. **The draws' world origin**: the renderer keeps positions relative to a cell's centre;
  `0x6FE980` holds minus that centre (775, 1188.12, 0 with the camera in cell (13, 7)) and the VU1 object matrices are
  the entity's world matrix plus it (a car at -766, -1208.7 drew with its matrix at 8, -21.1). The VU1 object matrix
  carries the vertices' dequantisation scale in its rows (2, 4, 1 or 2, 8, 2 seen for car parts).
- **Vehicle status, ped paths, skinned draws** (2026-11-05, DISTANT_LIFE.md "Distant crowds"): a vehicle's status is
  entity `+0x48` bits 4-8 (CAutomobile's ProcessControl `FUN_0013a0a0` switches on it: 2 on rails - `FUN_00428c48` /
  `FUN_00433918` and back -, 3 physics, 4 parked / abandoned, 5 wrecked); with every slider at the most the traffic is
  almost all 2 or 4, 1-5 cars in physics. Car classes' vtable slots: +0x30 ProcessControl (cars 0x13A0A0, 0x490F10's
  0x337208), +0x34 ProcessCollision (0x348D40, CPhysical's, peds too), +0x44 Render, +0x48 UpdateAnim (0x3C50A8). The path
  object `*(0x487490)`: +0x0C all nodes (8387), +0x10 car nodes (3079), +0x14 ped nodes (5308, after the car nodes in
  the same array and links table). A skinned ped's draw: the VU1 object matrix (0-3) is the identity, the bone matrices
  (0xA9..) and so the skinned positions are in the draws' space (world + `0x6FE980`). CWorld::Process `FUN_001933c0`:
  pass 1 UpdateAnim (+0x48) for the moving list `*0x4E4AA0`, pass 2 ProcessControl (+0x30, after +0x58 / +0x18 checks),
  pass 3 ProcessCollision (+0x34) between `FUN_00193248` (before) and `FUN_003c3208` (after), then the shift passes.
- **The multipliers** (CCamera::Process `FUN_00378dd8`, `0x37AF4C..0x37B078`): `LODDistMultiplier` (camera
  `0x6F44D0 + 0x7DC` = **`0x6F4CAC`**) = 70 / FOV first, times `1 + max(0, (z - 55) / 60)` when the camera is above
  55 m (the near plane grows the same way, `FUN_0018f3b0`), at most 2.0; copied to `GenerationDistMultiplier`
  (`+0x7D0` = **`0x6F4CA0`**), then times **CRenderer::ms_lodDistScale `0x4887F8`** (1.0; nothing writes it, only
  this reads it). Measured: 1.0 / 1.0 at street level at 70 degrees. Writing 2 / 4 into `0x4887F8`: the visible
  entity list at Vice Point beach went 1 -> 10 -> 20 (crowds far down the beach drawn), downtown 2 -> 10 -> 15; the
  city did not change. Graphics > Draw distance > Object distance (src/game/vcs_distance.cpp) writes it before every
  CCamera::Process.
- **Population** reads `GenerationDistMultiplier` (gen): **`FUN_00430290`** (as VC's CCarCtrl::GenerateOneRandomCar:
  a path node within 110 x gen, the car placed 100 x .. 160 x gen from the player (x 1.5 for some), never within 82.5 x
  gen of the camera), **`FUN_00433378`** (a car's removal: beyond 160 x gen, 60 for some, 70 with the camera looking
  down), **`FUN_002afe80`** (as CPopulation::Update: peds added 35 x .. 60 x gen times `FUN_002b44c8` by
  `FUN_002b17a8`, as AddToPopulation), and `FUN_00219898`, `FUN_002b0200`, `FUN_0036ebf8`, `FUN_003da070`,
  `FUN_003f29d8` (not read yet). It is copied before the scale, so Object distance leaves the population alone.
- **Pools** (`CPools::Initialise FUN_00288100`): peds 70 (`FUN_00478f28`, 0xD20 bytes each), vehicles 40
  (`FUN_00478fc0`, 0x8C0), then 0x1DB, 0x14 and 0xC0 for the other pools; each constructor allocates its own entries
  and flags from the main heap. CPool::New for peds `FUN_004767b0` searches up from the last index (`+0xC`) and wraps,
  Delete `FUN_00476850` lowers it; GetHandle `FUN_004701b8` = index << 8 | flags, GetAt `FUN_00471788`. Enlarged
  through the constructors' size (2026-11-04, `VCS_POOLS=peds,vehicles` for a test). **More than 128 peds broke loads**:
  with a save loaded, 130+ froze within seconds (RpClumpRender `FUN_002c0270` looping on a broken atomic list, the main
  heap's bytes-in-use negative, an anim block's unload `FUN_00225610` -> `FUN_001cf848` over a garbage count), while a new
  game ran clean with 280. The cause is the game's own: the world clear before a load / restart (**`FUN_0018f5d0`**)
  deletes the peds with `for (i = 0; i < pool size; i++) if ((ped = GetAt(pool, i))) delete` - GetAt takes a *handle*, so
  i is slot 0 with flag byte i. Below 128 that only matches slot 0's 7-bit id in use (the PS2 deletes that ped; the
  flags are reset after, `FUN_004740b0`); from 128 up it matches slot 0's byte when the slot is **free** (bit 7) and a ped
  that is not there gets "deleted". Found by elimination: not the heap (7 MB free), not slot use (a host CPool::New that
  never hands out slots >= 128 still froze), not the size readers (VCS_RWATCH on the pool's size: 23 sites); a new game
  never clears. The port gives that call (return `0x18F870`) an invalid handle for i >= 128 and builds 280 peds / 200
  vehicles. No vehicle-size reader calls GetAt with an index. Two checks of the index elsewhere: `FUN_0020c3c8` (< 71,
  CPed::IsPedPointerValid_NotInWorld) and `FUN_0020c400` (< 70, CPed::IsPedPointerValid) answered false for higher
  slots - which made the peds there intangible to melee (12h); both check against the pool's own size since 2026-11-17.
- **Sector entries** (found by an Open Limit Adjuster style audit, `build/analysis/t2_agents/limits.md`): two CPools
  from the game image (GAME.DTZ, handed out by `FUN_003321f0`), not CPools::Initialise - **EntryInfoNode `*0x487A90`**
  (5200 x 0x14 {list, ptr node, sector, prev, next}, chained at an entity's +0xE4; New `FUN_00478bf0`, Delete
  `FUN_00478c88`) and **PtrNode `*0x487A8C`** (40000 x 0xC, New `FUN_004716a8`). The world grid is 50 x 50 cells of 80 m
  (records of 0x38 at `*0x486464`); CWorld::Add `FUN_00347348`, Move `FUN_00347740`, Remove `FUN_00347660`; nobody checks a
  full pool. Measured: the city takes ~4810 entries, the crowds at the maximums 5020 (PtrNodes 24.5 k). The port adds an
  overflow pool of 8000 entries (vcs_distance.cpp).
- **Peds** (`FUN_002afe80` CPopulation::Update): AddToPopulation **`FUN_002b17a8`(nearest, farthest in view, nearest,
  farthest out of view)** places a ped (CPopulation::AddPed `FUN_002b2908`, the only creator of random peds; spot finder
  `FUN_00268048`) - in view 35-60 x GenerationDistMultiplier x a factor (`FUN_002b44c8`), out of view factor x 20 - 10 ..
  factor x 20 (a fixed 10-20 m). After a camera cut Update counts down `0x4CD3BA` and then `FUN_002b0070` calls it 100
  times with 10 .. factor x 60 for both. UpdateAnim (`FUN_003c50a8`, CEntity's, vtable +0x48 for every moving entity)
  always asks peds for the full animation update (`FUN_00154d10(step x 0.02, clump, 1)`); vehicles and objects out of
  view get the root-only one (`$a1` = 0, `FUN_001552f8`). Vtables (+0x30 ProcessControl / +0x34 ProcessCollision /
  +0x48 UpdateAnim): random ped `0x490840` (`FUN_002d8788`), player `0x4902a8` (`FUN_00230640`), vehicles `0x4901c8`,
  `0x490f10`, object `0x48f848`; ProcessCollision `FUN_00348d40` and UpdateAnim shared by all.
- **The ped spot finder** `FUN_00268048`(nearest in view, farthest in view, nearest out, farthest out, paths, centre,
  ..., out position, out nodes, out t, camera) (decompiled 2026-11-13, `build/analysis/decomp/pedspot.c`; AddToPopulation
  calls it at 0x2B1E34 with $f12 = its in-view nearest $f21 - its argument or, on one path, 35 x the factor
  `FUN_002B44C8`, + 30-60 m on each retry - $f13 its farthest, $f14 / $f15 its out-of-view pair as passed). Every 64th
  frame it rebuilds its node list (`FUN_00269228`: 160 m, up to 240 nodes, kept at paths +0x7DAC); otherwise it walks up
  to 150 of them from a rotating index, and for each link of a node that passes the road-class chance (`rand & 15` against
  `0x487498`) asks **`FUN_00267E98`(farthest in view, a, b, centre, &t0, &t1)** for the part of the link inside the circle
  of that radius - **for both rings**: then 15 random points on that part, each tested against the camera
  (`FUN_003816F8`, a 2 m sphere) and kept when strictly between the in-view pair (visible) or the out-of-view pair; its
  ground height from `FUN_001967F8` (more than 3 m off: no spot). So a farthest-in-view of 0 finds nothing out of view
  either: the port's in-view cap that closed the ring as (1e6, 0) starved the whole crowd (PERFORMANCE.md 46). A ring is
  closed by nearest = farthest, the farthest in view kept at least the out-of-view reach (vcs_distance.cpp `bandRings`).
- **Who removes a ped on foot** (`FUN_002B0200`, ManagePopulation, every frame, decompiled 2026-12-29): past 65 x gen x the factor
  from the player, or 51 x with +0x1D0 bit 2 clear; else past 20 x the factor when he is **not on screen** (`FUN_003C4318`) and the
  timer +0x4EC (ms) has run out. Within 20 m the timer is set 4 s ahead (10 s for police); a new ped's has run out already. Out of view he is deleted at once
  (`FUN_002B33A0`: CWorld::Remove, not seen by `VCS_TRACE_PED_REMOVE`), in view he fades. So every ped the port made out of view
  at 25 - 155 m died the next frame (police station, density 100: 0 - 5 of 40 near), and turning the camera away emptied the
  street (8 of 8, 5 of 5). `keepOutOfView` (vcs_distance.cpp) keeps the timer running within 200 m while the population distance is raised;
  `VCS_PED_KEEP=0` the game's rule. `tools/pedkeep_check.py`.
- **How AddToPopulation makes the ped** (decompiled 2026-11-13, `build/analysis/decomp/pedspot.c`, `wander.c`): the model
  from `FUN_002B35B0`(the zone's ped group) - or cops `FUN_002B3590`, gangs `FUN_002B3B90` / `FUN_002B3C80` - its ped
  type the model info's +0x34 (`CModelInfo::ms_modelInfoPtrs` at `*0x486518`, `0x4CD10C` entries); the spot from the
  finder, spread across the pavement by `FUN_0026B510`(node a, node b, rand, &x, &y); CPopulation::AddPed
  **`FUN_002B2908`(type, model, &position, 0, 1)** (called at 0x2B2560); then, the usual way, **`FUN_00206568`(ped,
  rand & 7)** = SetWanderPath (called at 0x2B275C): **+0x78A the wander direction**, 0 north (+y), 1 north-east ... 7
  north-west, clockwise (the next node by it: `FUN_00218E90` -> `FUN_00267308`, which also writes the direction back from
  the chosen link). A ped's **rotation +0x8E0 (now) / +0x8E4 (wanted)**, radians, forward = (-sin h, cos h) (read from
  31 walking peds against their matrices' forward, 2026-11-13); walking random peds are in state +0x8C4 = 5. The other
  branch (a few hours and zones: sitting about) sets +0x8E0 / +0x8E4 at random and does not set a path.
- **CVisibilityPlugins** (VCS's, `FUN_0036ebf8(RwCamera)`, at each render from the frame function): squared
  distances its render callbacks compare with - `0x4CD5C0` vehicle components culled past 20 m x LODDistMultiplier
  (1e6 in camera modes 1 / 0x25), `0x4CD5D8` = `0x4CD5CC` peds drawn up to 70 m x LODDistMultiplier (the ped atomic
  callback `FUN_0036eb70`), vehicles' LOD / fade 60, 70, 90, 100, 150 m x GenerationDistMultiplier (`0x4CD5C8`,
  `0x4CD5BC`, `0x4CD5D0`, `0x4CD5D4`, `0x4CD5C4`). The camera's position for them: `*(*(camera + 4)) + 0x40` at `0x488E0C`.
  Peds and vehicles have no other draw distance (SetupEntityVisibility gives them the frustum only).
- **The frame** (`FUN_0021e950`: CGame::Process `FUN_003ba8d8`, then the render steps `FUN_0021eef0` (render list,
  pre-render), `FUN_0021efb8` (the entities, the world `FUN_0023e748`, effects), `FUN_0021dad8` (twice)). Timed by
  call site (`VCS_PHASES=1`, `phases` command) in Downtown with every population slider at 50 (106 peds, 39 vehicles,
  15.7 ms): CWorld::Process 6.7 ms, `FUN_0021efb8` 3.1, `FUN_0021eef0` 2.2, `FUN_0021dad8` 1.3, the script VM
  (`FUN_002559c8`) 0.4, CPopulation::Update 0.3, the car generator 0.3; with 42 peds 2.9 / 1.2 / 1.8 / 0.8 ms.
- **Random traffic** (`FUN_00430148` six tries a frame -> GenerateOneRandomCar **`FUN_00430290`**; measured with entry
  counters, 2026-11-04). Wanted = the zone's car density x a per-player factor (the product kept at `0x4E4A54`, s16; 18
  at the Little Haiti street) x the scripts' `0x48A968` x `0x48A680`; then the cap `0x48A9A8` against the sum of the
  counts `0x48A96C` (random) .. `0x48A984` (`0x48A97C` not in it), main heap >= 0x19000 free, a loaded model
  (`FUN_00432888`), a node near the spot (`FUN_00268880`), a spot (**`FUN_00267928`**): the point exactly `distance` from
  the player on a road link crossing that circle, inside the cone along the direction (`cos > c`: 110 x gen ahead, 3
  frames in 4) or outside it (40 m, the 4th: an offscreen spawn), from a node list it rebuilds every 64 frames
  (**`FUN_00269228`**: up to 250 nodes in a square of +-310 m around the player, in grid order). Then a road chance:
  `rand & 15 <= class value` (table **`0x487498`** = 0, 4, 7, 15 by the link's density class) - of ~950 spots found per
  10 s only ~80 passed; a 10 m clearance (`FUN_00195380`); the car is built; then deleted again unless: out of view
  (`FUN_003c4318`, the bounding sphere against the frustum: near `0x4CD130` 0.3, far `0x4CD12C` 1000) within **60 m**
  (90 with extended range) or in view 100-160 x gen from the player and >= 82.5 x gen from the camera, then 20 m of room
  and moving towards the player. Removal **`FUN_00433378`** (as VC's PossiblyRemoveVehicle): out of view past **60 m**
  (70 with the camera looking down, x 1.5 extended), in view past 160 x gen. Standing still, 86 % of the new cars went
  at once; driving about half (the offscreen ones behind).
- **The police come out of the same tries, after the traffic's gates** (2026-11-18, decompiled `FUN_00430290`,
  `build/analysis/decomp/gen_random_cars.c`): it returns at once when the random cars `0x48A96C` reach the zone's
  wanted number (`0x4E4A54` x `0x48A968` x `0x48A680`) or the counts reach the cap `0x48A9A8` - and only then chooses a
  police car: wanted level > 1, the cop cars `0x48A970` below the level's `ped+0x91A` and `ped+0x918 < ped+0x919`; at 3
  stars and more every such try, at 2 one in two (`rand % 31 > 15`); the model from `FUN_00432BE8` by the level (0xBF:
  class 0x18). With the population distance and density up the traffic sat at its number, nearly every try returned
  before the police, and a 3-4 star chase brought one or two cars, no Cheetahs or Enforcers (the parked vans on the
  avenues are the road blocks, another system). `src/game/vcs_distance.cpp` `policeRoom()` raises the number and the
  cap just past the counts for the tries while the police want a car.
- **Standing traffic gates in `GenerateOneRandomCar`** (2026-11-19, decompiled `FUN_00430290` + Little Havana
  forensics, #35): after `clear10` (`0x430B98`, 10 m around the spot before allocating) and building the car,
  `FUN_00430290` runs three discard checks before `0x432134`:
  1. `clear20A` (`0x432010..0x432070`, `FUN_00195380` with `radius = 20.0f + colModel->boundRadius`, vehicles+dummies,
     gated by `0x24C($sp) != 0`). `0x430640..0x430798` calls `FUN_0024A2D0` (`FindPlayerVehicle`) and sets
     `0x24C($sp) = 1` **only** when the player is on foot (`0x430798`) or in a stationary vehicle (`speed <= 0.1`,
     `0x43076C`), and `0` whenever driving (`speed > 0.1`, `0x4306B4` / `0x43071C`). When standing still in Little
     Havana, `clear20A` rejected 56-99% of built cars (729-804 at `Pop=0, Dens=100`; 3232-3359 at `Pop=100, Dens=100`),
     with stopped-car blockers 77-100% in the `same_lane` on the adjacent `share_node` link at mean `19.2-22.8 m`
     (queueing behind lights), while `clear20B` (`0x4320BC`, `boundRadius` against vehicles+peds+objects) had 0 fails.
  2. `not_toward` (`0x4320CC..0x4320F4`): keeps only if `dot(0x80/0x84($sp), 0x90/0x94($sp)) < 0`, where `0x80/0x84($sp)`
     (`relVel = newCarVel - playerVel`, written at `0x431CE8/0x431CEC` and never read after `0x4320F4`) and
     `0x90/0x94($sp)` (`spotPos - playerPos`, `0x431D20/0x431D24`). At `Pop=100` (`gen = 3.0`), `nodeList` shifts
     220 m ahead to reach 330 m spots, where 71-75% of built in-view cars face away and 55-72% of `not_toward` rejects
     are on one-way links; `not_toward` killed 97-99% of `clear20A` survivors (829/662/1119/1130), leaving 13-18 kept
     over ~50 s and burning 0.20-0.44 ms/frame building discarded cars.
  - `src/game/vcs_distance.cpp` `csClear` (`0x00195380`) removes the extra `20.0f` on `clear20A` (`ra == 0x43206C`)
    when `Population distance` or `Vehicle density` > 0 (`VCS_CAR_CLEAR20A_EXTRA=20` restores it) and relaxes
    `not_toward` (`ra == 0x4320C4`, flipping `0x80/0x84($sp)`) in `(160 * base, 0.80 * 160 * base * carDistance()]`
    when `carDistance() > 1.0f` (`VCS_CAR_NT_MODE=orig|unbounded`, `VCS_CAR_NT_MAX_PCT=0.80`), leaving `Pop=0, Dens=0`
    100% original. At `Pop=100` standing in Little Havana, `random` cars rose from 17-22 to 31-39 (`300+` from 8.8-11.1
    to 29.7-30.7) and discarded-build cost fell from 0.20-0.44 to 0.000-0.009 ms/frame.
- **Where the population is made decides what the player sees** (2026-11-12, the player: "few people and few cars at
  100", then "they spawn in front of me"). With every slider at 100 the spawn rings follow the population distance:
  new peds in view at 175-300 m (CPopulation::Update's 35 x gen x the factor of 5 as the ped spot finder's nearest),
  out of view at 22-44 m; new cars in view at 300-480 m (the spawner's 110 x gen try, frames with `0x4CD124 & 3` per
  the decompile; the other try is out of view at a fixed 40 m). Counted in the camera's cone (+-40 degrees, the
  `popview` command), noon, the player at the reference spots (tools/spots.py; the rig's save puts him back at the save
  house seconds after a teleport - `spots.check`): in view within 50 m **1.1-1.4 peds against the PS2's 10-11**. The
  fixed caps (64 cars, 104 peds) were reached with ~76 peds 100-200 m out and none could be made near; births halved
  (21 a minute against 41). Car births stay ~20 a minute whatever the density (the spots set the number).
  Rings brought near in view (peds 55-105 m, cars from 100 m) filled the street - but new peds then stand up in plain
  sight: a pool slot whose flag byte changed with the entity in view (`worlddetail` popin=, `VCS_POPIN_LOG=1`) counted
  7-10 a minute within 100 m. So in view they stay far; now (vcs_distance.cpp): out of view at the game's 10-20 m, the
  crowd at its cap fades its farthest ped (bFadeOut, +0x1CC bit 31) out of view beyond 40 m or anywhere beyond 250 m,
  the camera-cut fill (`FUN_002B0070`) within 1.5 x the game's, the caps the pools' room. 0 appearing a minute;
  police station 138 peds, in view within 100 m 4.8 (the PS2 13); Little Havana 11 (the PS2 8-12). The car counters at
  `0x48A96C`: `+0xC` held 10 throughout (parked cars?).

- **A policeman without a model hung the game (2026-12-26, a soak's freeze after 15 minutes).** CPopulation::AddPed
  (FUN_002B2908) switches on the ped type (table at 0x4B2270) and gives its second argument to the class it makes: a
  model for civilians and gangs, but for type 6 the cop type, 0..6. CCopPed's constructor (FUN_00324D08, vtable 0x490CE0)
  sets the model from it by a table of 7 (0x4B7700): 0 model 8, 1 model 10, 2 and 3 model 9, 4 model 11, 5 model 0x75 or
  0x76 (its third argument below 4 or not), 6 model 0x77; the cop type is kept at ped + 0x928. The crowd bands' handover
  gave AddPed the walker's model for every type, so a policeman who had walked out into the distant crowd came back as cop
  type 8: no case, model -1 (ped + 0x56), no clump. AddToPopulation deletes most such peds again at once; one that stays
  and touches water never lets go: the buoyancy (FUN_00369450; its state at 0x6F3F20) takes the collision box of model
  -1 - what lies before the model table, zeros - and sweeps it in steps of half its size (FUN_00369DB0: min + 0xB0, max
  + 0xA0, steps + 0xC8 / + 0xCC), a step of 0 that never passes the end. How it was found: the hung game's guest stack read
  through the control channel (`peek` does not need the game thread), saved return addresses 0x1936D0 (CWorld::Process),
  0x1F34C8 (CPed's buoyancy), 0x369598, 0x369E34. Fixed four times over: only peds of the crowd's own class (vtable
  0x490840, the one walkers are drawn on) go out as walkers; the handover gives AddPed a policeman's cop type and leaves
  types it cannot make to the game (`VCS_HANDOVER_TYPES=0`: neither); the constructor turns a cop type past 6 into one
  that exists (`VCS_SPAWNGUARD=0`: not); the buoyancy leaves out a box of no size (`VCS_BUOYANCY_GUARD=0`: swept).
  Check: `tools/limits_check.py --only police` and `--only sea`, each fails with its switches off.

### 9i. HD world further - streaming issues and Phase 1 fix (2026-11-09)

Per docs/HD_WORLD_STREAMING_HANDOFF.md and FORK.md T2: the attempt to extend the detailed city radius beyond
the native 3x3 cell window (~260 m) had three P0 corruptions in src/game/vcs_world_hd.cpp:

1. **P0 - Invalid area slots**: initHDAreaSlots() treated level+0x25C..0x288 as twelve additional
   area slots. These are NOT area slots - they are level fields (+0x248/+0x250/+0x258 are active area
   pointers, +0x24C/+0x254/+0x25C their pairs, +0x260 cross-fade timer, +0x264..+0x290 streaming state).
   The real area slots are four 0xA0-byte structures at level+0x2C. Writing to the wrong offsets
   corrupted the level object.

2. **P0 - Host thread calling guest code**: processHdRequestQueue() ran in a std::thread, created a
   synthetic R5900Context, and called FUN_002415B0 (RequestArea) directly. This violates the runtime:
   guest RAM, streaming queue, and scheduler were accessed concurrently by game thread and worker;
   recompiled functions may yield to the guest scheduler mid-body, so a direct host call does not
   mean "run to completion". Consequence: corruption, races, intermittent hangs/crashes.

3. **P0 - List splice in draw hook**: worldDrawHook() appended sector lists using +0x4C as next
   pointer, without proving the list structure, deduplicating by id, limiting traversal against
   cycles, or restoring lists after modifying nodes belonging to other areas. The merge logic from
   FUN_0023E748 (cross-fade) was not reproduced.

**P1 - Insufficient for props**: Even if the above were fixed, draw-time list merge does not
guarantee model streaming for props. The model streaming path (ScanSectorList ->
CStreaming::RequestModelFlags) must be observed explicitly; a high-detail atomic is only
selectable if its model is resident.

**Phase 1 fix (this commit)**: Removed all host-thread code (std::thread, g_hdWorkerThread,
g_hdWorkerRunning, startHdWorker, stopHdWorker, processHdRequestQueue), the host request queue
(g_hdRequestQueue, g_hdQueueMutex, HdAreaRequest), and initHDAreaSlots with invalid offsets.
The hooks (chooseAreaHook, swapAreaHook, worldDrawHook) now always call the original functions.
When world.hd_radius > 0, chooseAreaHook logs a warning once per ~600 frames and falls back to
original behavior. The settings (world.hd_radius, world.hd_focus_ahead, world.hd_focus_velocity)
and debug command (hdworld) remain for future work.

**Next steps (Phase 2+)**: Requires Ghidra decompilation of FUN_0023C820, FUN_002415B0,
FUN_002417D0, FUN_00241278, FUN_0023D740, FUN_0023E748, FUN_002409C8, FUN_00240ED8 to build a
complete state machine for the four area slots (free -> requested -> reading piece N -> complete
-> current/next -> cross-fade -> reusable). Then choose strategy: (A) extend guest window if
slots/buffers/queue can grow safely, (B) preload ahead within fixed 4 slots, or (C) extra cells
via native RSL submission with independent host lifecycle. Verification via
tools/hd_world_verify.py (run in CI).

### 9j. The cell slots, the geometry table and the detailed city further (2026-11-11)

Read from the decompiled `FUN_0023C188` / `FUN_0023C820` / `FUN_002415B0` / `FUN_002417D0` / `FUN_00241278` /
`FUN_0023D600` / `FUN_0023D740` / `FUN_0023CED0` / `FUN_0023E748` / `FUN_00240ED8` / `FUN_00324AC0`
(build/analysis/decomp in the main checkout), a RAM probe at the police spot and an offline pass over every cell piece
on the disc (`build/analysis/hd_world`). Corrects 9f: the four 0xA0 "slots" are three cell slots and three area slots.

- **Slots.** Cell slots at `level + 0x2C / 0xCC / 0x16C` (0xA0 each), pointed to by `+0x248` (current), `+0x250`
  (previous / next), `+0x258` (being loaded); the pointers rotate. A cell slot: `+0` in use, `+4` 3 while drawn, `+8 / +0xC`
  cell x / y, `+0x10` its buffer, `+0x14` the z its records are shifted by, `+0x18` complete, `+0x1C` piece count,
  `+0x20..` the pieces: the first is the cell's piece (its sector list), the others its conditional pieces (police cell
  14,25: 11 pieces). Area slots (0x14 each at `level + 0x20C`, pointed to by `+0x24C / 0x254 / 0x25C`): `+0` loaded,
  `+8 / +0xC` area x / y (cell / 3), `+0x10` buffer.
- **Pieces.** Index entry (`*(info + 4) + i * 0x20`; per row `info + 4 + y * 8` = {first entry, first x}): `+0` 'DLRW'
  (`0x57524C44`), `+8` bytes read, `+0xC` bytes kept (the cursor's advance; the relocation table is in the tail), `+0x10`
  relocation table, `+0x14` its count, `+0x18` file offset in the level's image (`level + 0x278` = CdStream file, its first
  sector at `0x5058A8 + file * 0x14 + 4`). Relocation (`FUN_00324AC0`): base = piece - 0x20, every listed word += base.
  The cell piece's header: `+0` pairs, `+4` pair count (u16), `+8..+0x28` nine bucket pointers (eight buckets of 0x50-byte
  records, contiguous), `+0x2C` conditional pieces (u16) at `+0x30`: {kind, value, piece index} - kind 0xFF always, bit 7
  clear: `level + 0x418 + kind * 4` == value, else the hour in [value, kind & 0x7F) (`FUN_002287E8`, hour `0x4CD148`).
  Area pieces (`info + 0x2D4`, `info + 0x2D0` of them, 0x10 each: u16 x, u16 y, `+4` file offset, `+8` size): the piece's
  own first 0x20 bytes are its header (base = the piece), then class fixups (`0x6EE048`) and globals (`0x6EE0C8`); pairs
  at `+0x20` {count, pointer}, u16 gids.
- **The geometry table** `**(level + 0x1C)`, 0xC per gid: geometry, cached DMA packet (built on the first draw into the
  heap `0x6F3DB8`, 512 KB, 345 KB in use at the police spot), owner. The swap enters the current slot's pairs (owner
  `0x40000000 | y << 16 | x`) and its area's (`FUN_0023C018`, `0x80000000 | ...`), and marks each record of the new list
  hidden (`0x8000`) when its entry has no geometry (and the switch table `info + 0x2BC`, count `+0x2B8`, decides some);
  `FUN_0023CED0` clears the previous slot's entries that still hold its geometry. Packets are freed through a ring
  (`FUN_0023B830`: `level + 0x5AC` base, `+0x5BC` index, `+0x5C0` size 8192).
- **A cell's list names only its own cell's, its own area's and the resident low-detail geometry.** Offline over all 601
  cells (`cellsrc.py`): police cell 14,25 = 47 records with the cell's geometry, 53 with the area's, 386 resident; Little
  Havana 11,13 = 28 / 78 / 556; no record of any cell's list uses another cell's pieces. Loading more pieces therefore
  shows nothing by itself; the detailed band is the current list's (and, during the cross-fade, the previous one's).
- **Sector ids are the world's**: over all 601 lists each of the 3939 ids has one centre and radius, whichever list
  names it. Detailed sectors are ids below 3500 (median radius 3-61 m), low-detail ones from 5500 (median 75-88 m; none
  between) - whatever piece holds their geometry: cell pieces carry low-detail sectors too (ids 5578 r 412 m, 5737
  r 494 m in cells 3-7 cells away), for what the cell sees far off. A cell's geometry (a gid) is in 1-5+ cell pieces
  (each cell piece carries what its list needs). Two lists never name one place with two detailed sectors; they differ
  in which low-detail sectors they keep: a list leaves out those its own detailed sectors lie inside.
- **Who reads the list pointer** (`VCS_RWATCH` on the current slot's `+0x20`, two spots): only `FUN_00241278`,
  `FUN_0023D600`, `FUN_0023D740`, `FUN_0023CED0` and the world draw `FUN_0023E748`.
- **The draw's z shift**: at its start `FUN_0023E748` compares slot `+0x14` with minus the origin's z (`0x6FE988`) and
  adds the difference to every record's `+0x48` (matrix z), then stores it: records hold `z_disc - slot[+0x14]`.
- **The detailed city further** (src/game/vcs_world_hd.cpp, Graphics > Detailed city distance): extra cells' pieces in
  the port's memory at `0x4000000` (host EE RAM 128 MB), pairs entered only into empty entries; the current (and, while
  cross-fading, the previous) slot's first piece pointed to a list built from the game's records and the extra cells'
  (moved from their cell's centre to the slot's): every detailed sector once, a low-detail one left out (hidden in the
  game's records) where a loaded list leaves it out and has detailed sectors inside it; the game's pointer put back at
  the entry of the chooser, `FUN_0023C188`, the swap, `FUN_0023CED0` and `FUN_002418F0`. Two wrong rules came first
  (pictures in build/analysis/hd_world/shots): treating every sector with streamed geometry as detail drew the
  neighbours' far low-detail sectors over the near city ("near buildings in low quality", the user); dropping any
  sector with finer ones inside cut the large detailed ground sectors (dark holes).
- **What broke drawing more lists, and why** (found 2026-11-11 from the player's reports - full-screen textures, the
  world unloading, under 10 fps - with `[VU1 reserved lower]` in the log as the measure: 216k lines in the player's
  session; every hidden cruise at ~720 m had some, none at Original):
  1. **The translucent list** (buckets 6-7 and the cross-fade): `FUN_0023E548` appends {distance², record, flags}
     (12 bytes) at `level + 0x32B8`, reset to `level + 0x32B4` at pass 0 and sorted / drawn at the end of the world
     draw - an array **inside the level object** (`level + 0x3300`), never bounds-checked: ~40 entries at the avenue
     spot. Hundreds of extra sectors ran over the level object's following fields. Moved to a buffer of 8192 entries
     while the setting is on (`level + 0x32B4` pointed there at pass 0). Found by bisecting: cells read and entered
     without drawing - clean; the game's own records through our list - clean; plus the extra detailed ones - garbage.
  2. **Stale entries**: the game never clears an area's table entries (geometry and textures) when it unloads it, and
     reads the next area into that buffer; a sector's meshes name their textures by gid. Entries are good only when
     they hold our copy or what the game's current / next slots hold (their pieces' pairs); stale ones are taken back
     with our copy, checked again whenever the slots change. The slot being read into (`level + 0x258` / `0x25C`) does
     not count: its piece pointers are set before the asynchronous read lands.
  3. **Orphaned cached packets**: the cross-fade swap clears the previous cell's entries and fills them again without
     freeing the cached packet - one built from our copy then outlives it. Released pieces are swept: every table
     entry whose cached packet's DMA tags point into them loses it (the game builds it again).
  4. **Packets that CALL other entries' packets** (the last one; the 720 m route clean in four runs after it): a
     sector's cached packet (`FUN_00240ED8` records what `FUN_002409C8` wrote into the frame buffer and copies it into
     the heap) holds DMA CALLs to the cached packets of **other table entries** - its textures' (measured: gid 433 ->
     435's, 2794 -> 2796's). The game frees an entry's packet through the ring when its area / cell goes
     (`FUN_0023C018` at `0x23C07C`, `0x23C140`, the swap at `0x23DA70`) - for its own sectors their callers go with
     it; a sector of ours (or one whose stale texture entry we took back) kept CALLing the freed block, whose first
     words are then the heap's links: the VIF read floats as VIFcodes, MSCALs landed in the middle of data - the VU1
     "garbage", full-screen textures. Every packet put on the ring (the game's, hooked at `FUN_0023B830`, and ours) is
     collected; before the next world draw every cached packet that CALLs one of them goes too (and those that CALL
     those). Found with `PS2X_VIF_CHECK=1` (the walker's VIFcode parser: a bad VIFcode with the tags before it - a CALL
     into `0x0707xxxx` whose "tag" was `07063e38 07070178`) and `VCS_HD_PKTDEBUG=1` (each CALL target checked before a
     sector is drawn, with who put it on the ring).
  The ring (`FUN_0023B830` writes `level + 0x5AC`[`+0x5BC`]) is freed by `FUN_0023C5B0` once a frame: the entries
  between `+0x5B0` and `+0x5B4` (the indices two frames back) go to `FUN_002BC9F8(0x6F3DB8, block)`, then
  `+0x5B0 = +0x5B4`, `+0x5B4 = +0x5B8`, `+0x5B8 = +0x5BC`; nothing while `level + 0x264` is set. The level load
  (`FUN_0023BAF0`, return `0x23BBFC`) frees every entry's packet directly before it clears the table.
  5. **Geometry table bounds across level swaps & non-heap packet guard (`#207` 60 FPS `DIA_C3` freeze)**:
     `FUN_0023baf0` and `FUN_0023b8e8` iterate the geometry table (`table = *(g_info + 0x0)`) using its exact entry count at **`*(g_info + 0x12C)`**. Previously `vcs_world_hd.cpp` bounded lookups only by `kMaxGid` (`0x8000`) and `g_maxGid`, and did not reset `g_maxGid` when switching levels/loading saves (`Beach` -> `Mainland`). On Mainland (`tableCount < 5370`), `sweepPackets()` could scan past the end of `table` (`gid = 5370` -> adjacent `u16` data containing `0x00521c61`, an unaligned address inside the frame DMA buffer), mistake bytes there for references into `g_freed`, zero `e + 4`, and call `freePacket(0x00521c61, 3)`. Two frames later `FUN_0023C5B0` passed `0x00521c61` to `FUN_002BC9F8(0x006F3DB8, ...)`, freeing `0xaa000001 & 0x07FFFFFF = 0x02000001` into packet heap `0x006F3DB8` so the next `FUN_00240ED8` allocated over `'splash'` TXD (`0x02000038`/`0x02000040`). Fixed in `vcs_world_hd.cpp` via `tableCount()` (`*(g_info + 0x12Cu)`), resetting `g_maxGid = 0` on level change, and `inPacketHeap()` (requiring 16-byte alignment and membership in `0x006F3DB8`'s live heap range `[*(heap + 0xC), *(heap + 0xC) + *(heap + 0))` / `kPacketHeapBase..+kPacketHeapSize`), with fallback `VCS_HD_SWEEP_BOUNDS=0`.
- **Fades** (2026-11-11, the player's wish: no popping on the horizon). The game's own cross-fade (`FUN_0023E748`,
  `level + 0x264` the alpha) puts the incoming list's records on the translucent list (`FUN_0023E548(level, record,
  bucket, alpha, list)`: entry `+8` high nibble the bucket, `+9` the alpha, `+0xA` which list's matrices) and draws them
  sorted far to near with `FUN_001CEDF8(alpha)` per entry. An extra cell's added sectors use the same way: the sector
  draw called from the plain walk (return `0x23F4BC`; `0x24068C` is the translucent list's own call) becomes a tail
  call to `FUN_0023E548` with the bucket and the fade's alpha; the low-detail sectors they replace are left out only a
  fade later; a cell out of reach fades out before it is dropped. ~4 % of the frame on the cruise route.
  Only the opaque buckets fade: translucent entries (buckets 6-7, leaves and bushes) given a lower alpha made the
  game's own foliage near the camera flicker a frame at a time while anything faded (a fixed camera, 90-frame bursts
  through the control channel's `burst`: 86 flickering pixels with, 0 without). Only sectors beyond 250 m fade.
  (Leaving out every extra sector within 200 m of the camera was tried and reverted: what an extra cell's list showed
  from afar vanished on the way in and came back only once the game's own list had it.)
- **Packets reading a buffer being loaded** (the player's purple blocks and flickering leaves, 2026-11-11): a cached
  sector packet holds REFs (qwc 4) straight into the texture data its meshes used when it was built - for a sector of
  ours too, the game's copy in a slot buffer. When the game starts reading the next cell / area into that buffer
  (`level + 0x258` / `0x25C`), those REFs read the new data as it lands: noise textures for some frames. Every packet
  pointing into a buffer that has just started a read is now freed (rebuilt from the entries as they are). Found with
  `VCS_HD_DRAWCHECK=1` (each drawn sector's packet and the packets it CALLs walked: 21 such REFs in a 7-minute drive,
  0 after) and a RAM dump of the live game (`dump`), checked offline (build/analysis/hd_world/ramcheck.py, pktcheck.py).
- **A sector is several records** (the player's crane, 2026-11-12): one sector id can have a record per gid in the same
  list - the parts of a model (the Little Havana crane's mast and jib: id 1033, gids 1516 and 1522; the low-detail ones
  too, 5997 gids 4842 / 4844). The build took an id at its first record and left the other parts of every multi-part
  sector out (170 records more at the crane's view once fixed: a tower beside it came back). An id is now taken from
  one list - the game's, or the nearest extra cell naming it - with all of that list's records.
- **Low-detail sectors are not twins of detailed ones**: of 138 replaced in a view, 19 had a detailed record at the very
  same centre and radius (`VCS_HD_TWINS=1`); the rest are covered by several smaller detailed sectors. And a few hold
  parts no detailed sector has: the crane's jib exists only in low-detail sector 5997, which the lists of the cells
  around it hide (flag 0x8000) or do not name - the original loses the jib near the crane too (radius 0, the player in
  that area: the mast alone). `kAlwaysKeepLod` keeps those (shown even where the game's list hides them). Tools:
  `VCS_HD_PROBE=x,y,r` (what each build does with every record near a point, per list and why), the `keeplod` command
  and `build/analysis/hd_world/bisect_lod.py` (which replaced low-detail sector holds a part: kept in halves, the part's
  box measured in the picture).
- **A mission's other version of a building sits in the low-detail ids** (the player's report, 2026-11-13: Phil's
  warehouse gone near it in Boomshine Blowout): detailed sector 3167 and sector 6285 share the centre (-1210,-267, the
  same x / y / z halves) and nearly the radius (29.05 / 29.02); free roam shows 3167 and hides 6285 (flag 0x8000), the
  mission the other way round. The build took 6285 for low detail covered by 3167's detail and hid it: neither drew.
  Now a low-detail-id sector on the sphere of a detailed one of the slot's list (same x / y / z halves, radius within
  2 %) is never replaced: the game's flags decide. (Its true low detail, 5829, sits lower: z and radius differ.) The
  first rule only covered a hidden detailed twin; the mission's **cutscene** shows both - 3167 the shell, 6285 the
  building with its inside, the camera inside it - and with 6285 replaced the warehouse was gone around the camera (the
  player's report, 2026-11-14, reproduced in a visible run the player drove: `[hdprobe]` during the cutscene, 3167
  drawn, 6285 "HIDDEN (replaced)"). Measured at the police, Little Havana, avenue and warehouse spots
  (`VCS_HD_TWINS=1`, which lists each sector the rule keeps and its twin): 3-5 kept per view, every one hidden by the
  game itself (flag 0x8000) - nothing drawn twice. Found with `VCS_HD_PROBE` (it prints each record's raw halves).
- **Other mission-switched buildings in WRLD and entity swaps** (#61, `hdpairs` command and `tools/hdworld_missions.py`):
  ONLY opcodes `0x0482` (`FUN_0023D3A0`, used by `MAIN.SCM`) and `0x03DA` (`FUN_0021AFF8`) write `level + 0x418 + kind * 4`
  (`FUN_0023D4D0` resets it on load). Two mechanisms switch buildings: (1) **`WRLD` non-hour conditional pieces (`kind < 0x80`, `FUN_0023D600`)**:
  - `kind=1` (`M047: PHI_A2`): `MAINLA` `-1210.0,-267.0,14.7`, `val=0` -> `3167` (`gid 3659`), `val=1` -> `6285` (`gids 5436, 5447`).
  - `kind=3` (`M069: UMB_B4`): `MAINLA` `-974.5,59.5,11.1`, `val=0` -> `3329` (`gids 3854, 3859`), `val=1` -> `6286, 6287` (`gids 5448, 5450`).
  - `kind=9` (`M077: MEN_C6`): `MAINLA` `val=0` -> `2762` (`gids 3207, 3210` at `-1065.0,-921.5`), `2801` (`gid 3214` at `-1019.0,-970.5,25.5`), `5924` (`gid 4737`, `flag=1`); `val=1` -> `6296, 6297` (`gids 5569, 5570` at `-1056.0,-963.5,28.8 r 91.19`), `6298` (`gid 5571` at `-1019.0,-970.5,26.1 r 85.00`), `6299` (`gid 5572` at `-1017.5,-970.0,26.1 r 86.12`, coarse LOD in far cells). `BEACH`: `val=0` -> `3540` (`gid 3767`), `val=1` -> `7135` (`gid 5453`).
  - `kind=11`: `MAINLA` `-1028.0,-348.5,16.6`, `val=0` -> `277` (`gid 510`), `val=1` -> `6301` (`gid 5592`).
  - `kind=12`: `BEACH` `-254.0,-1681.5`, `val=0` -> `1052` (`gid 1819`), `val=1` -> `7137` (`gid 5475`); `MAINLA` `val=1` -> `6302` (`gid 5593`).
  - `kind=32` (Downtown): `MAINLA` `val=0` -> `766` (`gids 1086, 1088` at `-926.0,1336.0,77.4 r 28.84`), `val=1` -> `6326, 6327` (`gid 5967` at `-547.0,1073.0,189.6 r 347.50`).
  - `MALL` (`level 3`): 0 switch entries, 0 non-hour conditional pieces, 0 same-sphere pairs.
  Some switched sectors differ in centre or radius from their detailed version (`6296/6297/6299` at `kind=9`, `6326/6327` at
  `kind=32`), so `twin()` alone mistook them for ordinary coarse LODs and hid them (`HIDDEN (replaced)` / `coarser, replaced`).
  Active non-hour conditional pieces (`!(kind & 0x80u)`) now contribute `condGids` (from extra cells and the slot's matching
  pieces): in the game's slot they are never replaced; in extra cells they are replaced only when the slot already draws
  a conditional sector inside their sphere (`slotCondHd`, keeping far `6299` covered behind close `6298` at `MEN_C6`).
  `condMask` is 256 bits (`conds < 0x100u`, previously capped at 64) and `update()` refreshes immediately whenever
  `level + 0x418..+0x4B8` changes. (2) **`*(info + 0x2B4)` entity swaps (180 entries, `flags & 1 != 0`, `kind=4..8, 10, 13..31, 33..38`)**:
  `FUN_0032E660` swaps `CEntity` model index directly (`entity+0x56/0x58`), unaffected by HD world (`VCS_HD_RADIUS=3` matches `0`).
- **Conditional pieces follow the clock** (the player's downtown tower, 2026-11-12: lit from one spot, dark 130 m
  further): a cell list's conditional pieces (FUN_0023D600's {kind, value, piece} at +0x30) hold, among others, the
  buildings' lit windows at night (hour windows). They were chosen when an extra cell was read: a cell read in the
  afternoon kept its dark towers all night. Reproduced with the cells read at 12:00 and the clock moved to 03:30; each
  cell's conditions are now checked once a second and a cell whose mask changed is read again.
- **Lit low-detail models** (the player, 2026-11-12: downtown buildings losing their lights when they change model):
  a building's low-detail model can carry its night lights brighter than its detailed one. Downtown at 23:00 from
  cell 14,25, office block 869 / low-detail 6078 (same centre, -842,892): the game's list draws 6078 with a bright
  green neon along the roof edge; the detailed 869 (cell 13,25's list, added by the far city) has it faint. The
  original does the same from cell 13,26 (where its own list draws 869): the neon faint. So this is the game's data;
  the detailed city drawn far moves that change from ~260 m to the reach. Found with the `skipextra` command (sector
  ids the extra cells do not add) and `build/analysis/hd_world/bisect_cmd.py` (a generic bisection: a pose, a box of the
  picture, a command over a list of ids).
- **A neighbour's low-detail twin drawn over the detail** (the player's "deformed, flickering textures" on pavements and
  walls, 2026-11-17, at night most visibly): a low-detail sector with the very sphere of a detailed one (the twins of
  the Boomshine Blowout fix below: kept, never replaced) came from a neighbour cell's list too - and an extra list's
  records are drawn shown (`hide = 0`), whatever the record's own flag (5976, flag 1, over 2519 at -1217,-1154; 5952 over
  2800 at -986,-1153; `VCS_HD_TWINS=1`). Its coarse triangles lay over the building: light triangles on the walls,
  the doors cut, shifting with the camera. Found by bisecting with `VCS_HD_DRAWMODE` (1 and 2 clean, 3 not) at the
  player's spot (-1188,-1214, 00:30). A neighbour's twin is now never drawn: the slot's own records pick the version
  (the twin rule stays for the game's own list). The same spot then matches radius 0; the cruise route's checks 0.
  `VCS_HD_DUPES=1` (every 10 s) counts detailed sectors drawn twice under two ids (`(game: N, extra: M)`, skipping
  records hidden via `0x8000`): 0 along the cruise route (`tools/cruise.py`), 1-2 in the game's own slot list at the
  south/airport spots (`2562 gid 3151 / 2527 gid 3088` at `-1435,-826,44 r 103.0 / 102.6`, and `55 / 3193 gid 71` at
  `-1217,-340,16 r 46.2 / 46.2`, both `flag 0` in the game list - kept untouched as in radius 0, while duplicate
  extra-cell records are suppressed by `sameSphere()` when same `gid` or `r >= 20`). `[hdprobe]` logs
  `SKIPPED (twin)` / `SKIPPED (dupe)` / `SKIPPED (skipextra)` before `continue`.
- **Same-id multi-bucket sectors at `r >= 20`** (`(-975, 475)` Downtown construction building, #36): a detailed sector
  with the same `id` can have records in more than one bucket (opaque `bkt4` + translucent blue glass `bkt7`: `914`
  `gids 1282, 1283` at `-794,478 r 31` and `915` `gids 1284, 1285` at `-795,528 r 23` in extra cell `12,23`). Because
  `detailed` recorded the sector's sphere on `bkt4` (`k = 4`) and `r >= 20`, `sameSphere()` treated the `bkt7` glass
  records under the same `id` as duplicate detailed sectors and dropped them (`VCS_HD_DRAWMODE=1` and `2` showed the
  glass; `3` replaced low-detail `6039, 6040, 6041` while `914/915` `bkt7` was dropped - `[hdprobe]` still printed
  `"added"` before the check; `VCS_WATCH` confirmed 0 guest writes to `b.buffers`, and `FUN_0023D740` only flips
  `0x8000` inside `kSwapArea`/`kChooseArea`/`kAreaForPosition`/`kDropPrevious`/`kFlush`/`kLevelLoad`, not `FUN_00241278`).
  `sameSphere()` now returns `false` when `it->second.id == id` (fallback switch `VCS_HD_SAME_ID_DUPES=1`) and
  `detailed` filters hidden slot records via `0x8000` (`isHidden(rec)`). Verified across noon (`12:00`), afternoon
  (`16:00`), and night (`22:00`) `R=3` vs `R=0` plus `VCS_HD_SAME_ID_DUPES=1` fallback, `tools/hdworld_missions.py`
  (6/6 PASS), and `tools/cruise.py` (`VU1 reserved: 0`, `list record: 0`, `hdworld-draw: 0`, `hddupe extra: 0`).
- **Extra-cell hidden (`0x8000`) records and same-frame switch sync** (Fort Baxter blurry ground slab at `(-1640, -150)` at `07:01`, #90): an extra cell's sector list can carry records with bit 15 (`0x8000`, `flag 1`: hidden by that cell in disc data — notably low-detail Fort Baxter ground sectors `5889` gid `4705` at `-1700,-194 r 162` and `5890` gid `4706` at `-1687,-78 r 127` in nearby `cell 7,16` / `cell 6,15`). Previously `build()` overrode `if (hide < 0) hide = 0;` for every extra-cell record whose `switched(id) < 0`; whenever `replaced(id, r, true)` returned `false` (for example during the `07:00` / `20:00` `hourWindow(20, 7)` reload wave when `condMask` unloads extra cells, or when switching `world.hd_radius`), those coarse `flag 1` slabs were un-hidden and drawn over the detailed courtyard roads, burying characters' boots up to the ankles. `build()` now keeps `(rd16(r) & 0x8000u)` hidden (`hide = 1`, skipped by `added`/fades and `detailed`, while claiming `taken` so farther extra cells cannot re-introduce them) unless `switched(id) == 0` or `keepLod` overrides it (`VCS_HD_SHOW_HIDDEN_EXTRA=1` restores the override for A/B comparison). `syncCondCells()` is also shared between `update()` and `install()` so script switches toggled after `chooseHook` (`MEN_C6` `kind=9`) unload stale conditional extra cells before `drawHook` on the same frame.
- **Entries emptied by a slot drop** (the player's "buildings switching between high and low quality", 2026-11-12):
  dropping a slot, the game clears the table entries that still hold that slot's copy (`FUN_0023CED0`) - gids our
  extra cells hold too. Until our next re-entry those sectors were left out of the built list, then back: models
  flipping at every change of the game's cell (VCS_HD_OSC=1 logs sectors whose state flips four times within 10 s:
  347 flips in a 5-minute drive, 315 of them an empty entry). An empty entry is now taken with our copy right at the
  build: 0 flips near the camera; the ones left are cells entering / leaving the reach at 315-1090 m (with their fade).
  VCS_HD_LATE=1 checks the other half of the report (a building appearing only close): a detailed sector first drawn
  within 150 m of the moving camera. After the fix, 13 minutes of AI driving (Little Havana, the mainland) gave 4, all
  sectors the game's own list carried hidden (record flag 0x8000) until its cell changed - the game's behaviour.
- **Two copies of a gid**: a gid can be in pieces of the current and the next slot at two addresses, either one in the
  entry - every copy counts as the game's (`[hdworld] built-list record ... bad` for 4 records per route before).
- **The sector packet heap** `0x6F3DB8` (built by `FUN_002BB768` at boot, called from `0x369384`; 0x7CFC8 bytes at
  `0xD93AC0` in the main heap): the cached packets of the sectors' geometry. With Streaming memory above the PS2's it is
  built at `0x7000000` with 8 MB (src/game/vcs_memory.cpp). **The frame's packet buffer** `0x520F90` (two halves of
  0xE6670 bytes filled from both ends, `+0x14` which, `+0x18` / `+0x1C` the cursors; `FUN_00476770` its use): the
  sector draw returns at once with less than 0x12C00 free. Measured at the avenue spot: 57 KB used at the peak, 89 KB
  with the detailed city at ~720 m - far from it.

### 9k. Street-lamp coronas (2026-11-11)

Found by a helper agent reading the decompiled code (its findings are also the header of src/game/vcs_world_hd_coronas.cpp):

- Every instance of the map rests in the **dummy pool** (`CPools::ms_pDummyPool` `0x487AAC`: {entries, flags, size}, 3407
  `CDummy` of 0x60 bytes in the game image - matrix at +0, position +0x30, model index +0x56; flag bit 7 = free).
- Within ~80 m of the player a dummy whose model has 2D effects becomes an object (pool `0x487AA4`, CBuilding vtable
  `0x48F848`) and the dummy is destroyed. `CEntity::PreRender` (`FUN_003C35A8`) of that object calls
  `ProcessLightsForEntity` (`FUN_0027E430`), which registers a corona (`CCoronas::RegisterCorona` `FUN_0027DD80`) per night
  light within the effect's show distance (2dfx +0x18, 100 m for lamps) into the **corona table** `0x512560` (56 slots
  of 0x90: +0x10 position, +0x20 id, +0x28 the texture pointer's address, +0x2C size, +0x34 far clip, +0x38 depth bias,
  +0x43 registered alpha, +0x44 current alpha, +0x45 registered this frame).
- 2D effects: the model info (`0x486518`[model], count `0x4CD10C`) +0x11 count, +0x18 first index into `0x4E5CA8`
  (0x40 each): +0 offset, +0x10 colour, +0x14 kind (0 light), +0x18 show distance, +0x20 corona size, +0x28 type (1 on
  from 19:00 to 06:59, 3 the same with rain), +0x2C flags (bit 3 a switch), +0x30 texture. The hour is at `0x4CD148`.
- `CCoronas::Render` (`FUN_0027C418`) draws each slot as a sprite: `FUN_003A03A8` -> `RwIm2DRenderPrimitive`
  (`FUN_002FBE08`, a 4-vertex fan; the sprite routine's jal at `0x3A07A0`, return `0x3A07A8`), sized 448 / depth per metre
  (`CSprite::CalcScreenCoords` `FUN_0039FC48`: the screen matrix `0x520A00`, origin `0x6FE980`, near / far `0x4CD130` /
  `0x4CD12C`, Z terms at `0x520A68`), fading from half the show distance to all of it. The texture is set through
  `RwRenderStateSet(1, tex)` (`FUN_00175198`). Im2D vertices: 16 bytes - u, v (1.15), r g b a, x y (pixels of 640 x 448),
  z.
- So the lamps' coronas end ~80 m from the player while the detailed city further draws the posts hundreds of metres
  away. With `world.hd_radius` > 0 at night, src/game/vcs_world_hd_coronas.cpp projects the lamp dummies within the
  setting's reach as the sprite routine does and draws them through the game's own corona pass: one corona slot is kept
  as a size-0 corona with the lamps' texture (so the pass makes an Im2D call with their texture, blend and depth test
  every frame), and that call's vertices are replaced by a triangle list of every far lamp's quad (in guest memory at
  `0x7C00000`); a lamp the game draws itself gets the complement of its alpha.
- Which sprite routine: `CCoronas::Render` draws a corona with the default texture (`*0x487778`: the cars' lights) and
  the flares through `FUN_003A03A8` (Im2D return `0x3A07A8`), and any other texture - the lamps' - through
  `FUN_003A0D08` (return `0x3A1260`; `FUN_003A12B0`, return `0x3A18A0`, when slot +0 is set), depth tested. The far lamps
  ride the lamps' call, so they are depth tested like the game's own. Im2D vertex alpha 0 is dropped by the renderer: the
  first version wrote 0 and rode the flares' call - nothing far was ever seen (found with the F12 draw log,
  `PS2X_HW_DUMP_ALLVERTS=1`: the injected vertices at alpha 0 in a `ztst=1` draw). A far lamp keeps at least 3 px of half
  height (of 448), its true size being ~1 px at 600 m. Pictures at the avenue spot at 23:00: every lamp down the avenue
  lit at ~720 m, the two nearest at Original; from above, every street's lamps. Switches: `VCS_HD_CORONAS=0`,
  `VCS_HD_CORONADEBUG=1` (projections logged; `=2` the quads six times larger, to find them in a picture); command
  `farcoronas`.
- **Light types** (2dfx +0x28, ProcessLightsForEntity's switch at `0x27E638`, as in VC): 0 always on, 1 at night
  (19:00-06:59), 2 flicker, 3 flicker at night (or with rain `0x4CD13C` > 0.5) - the neon signs -, 4 / 6 / 8 flash on
  `(clock + index * 0x80 / 0x100 / 0x200) & 0x200 / 0x400 / 0x800` (5 / 7 / 9 the same at night), 10 / 11 flicker by the
  entity's own bits (11 at night), 12 none here (the traffic lights, below). Flicker: on unless both `((seed ^ clock) &
  0x60)` and `((seed ^ clock >> 11) & 3)` are zero, seed = the entity's 64-bit word at +0x48 >> 54 (type 10/11: `seed &
  0xFF` > 0x10 always on, else `((clock ^ seed << 3) & 0x60)` for the first term); off registers a black corona (a fade).
  Clock = `0x4CD104` (ms).
- **Traffic lights**: `CEntity::PreRender` calls `FUN_00313480` (CTrafficLights::DisplayActualLight) for the special
  model ids at `*0x48A040` + 2 / 4 / 6 / 8. The light's group by its heading (`FUN_003155C0`: atan2(+0x14, +0x10) in
  60-150 or 240-330 degrees -> 1, else 2); the phase `FUN_003132B0` (group 1) / `FUN_00313318` (group 2) from `t =
  (clock & 0x7FFF) >> 1`: group 1 green < 5000, amber < 6000, red; group 2 red < 6000, green < 11000, amber < 12000, red;
  all green while `0x4883C0` != 0; `0x4CD2A4` > 1.1 (a storm) flashes amber on `clock & 0x400`. The lamp is placed from
  the box of the model's six lights (green at its bottom, amber the middle, red the top; the face whose y is the box's
  max when the camera looks against the light's forward, else the min), registered through `FUN_0027DD10` with the
  default texture, size 1.75, far clip 50 m, colour {0,255,0} / {255,128,0} / {255,0,0} x 0.7 x `*(0x486838) + 0x3300`.
  `FUN_001E0B38` / `FUN_001E0E08` (models +0x4E / +0x50) are rotating pickups, not lights.
- **Far coronas, second version** (the player's report, 2026-11-12: shimmering, shrinking, neon pulsing, too big, no
  traffic lights): every light type is taken and switched as above, so a far neon sign flickers as the near one does
  (the first version drew type 3 steady and took the complement of the game's slot alpha, which followed the game's
  flicker - the two pulsed against each other); a light the game draws itself fades by the render's fixed fade (half
  the show distance to all of it), not the slot's alpha; traffic lights from their dummies with the phase above. Sizes
  as Project2DFX's distant lights do it (`source/LODLights.ixx`: no screen-size floor, the world size growing with
  distance): at most 1.25 m, x1 at 100 m to x2 at 1000 m; dimmer with distance (50 % at the reach) and fading over its
  last 100 m - a row of lamps far down a street seen from its pavement summed into one blob at full brightness. The
  nearest 1000 lights when more.
- **Lamp posts are objects 80-320 m around the player** (measured with `VCS_HD_CORONADEBUG=5` on a night cruise): a map
  instance with 2D effects in the player's streaming area leaves the dummy pool for the object pool (`*0x487AA4`, 0x220
  each), and the game draws an object's corona within its show distance (100 m) only - so the far coronas, taken from
  the dummies alone, went out 100-320 m away and came back (the player: "coronas almost go out and come back at full
  intensity"). They are taken from both pools now; a light the game draws gets the complement of its slot's live alpha
  (the fade-in when the game takes it over) unless it flickers (types 2 / 3 / 10 / 11: the game turns their colour
  black, not their alpha). The corona table is at most 53 of 56 used while driving: it does not overflow.
- **Sub-pixel far coronas** (the player: lamps "moving up and down, side to side"): Im2D vertices hold whole PS2 pixels
  (s16), and a far sprite a few pixels across stepped one PS2 pixel - 3 to 6 screen pixels - at a time. Measured with
  marker colours in an F12 dump (`VCS_HD_CORONADEBUG=4`): vertex colours reach the GS halved (0x41 -> 0x20, alpha 0xFE
  -> 0x7F) and u, v arrive as float STQ (q 1). So each far corona vertex carries its fraction (1/16 pixel) in the low 4
  bits of u and v (1.15) with bit 4 set and alpha 0xFE as the mark, and the renderer (gs_hw.cpp `recordPrimitive`,
  PATH2 only) adds it back. Traffic lights far: half the lamps' reach, colour x 0.5 (the player: seen as far as the
  lamps they looked unreal).
- **Coronas small far away, huge up close** (the player, 2026-12-27, at 21:9). Measured on one avenue lamp (its 2dfx: size
  4 m, shown to 300 m; the ordinary posts': 2 m, 100 m) with `VCS_TRACE_CORONA=1` (what the game's sprite routines get)
  and `VCS_HD_CORONADEBUG=6` (the far quads). Two causes:
  - *Width.* `CalcScreenCoors` divides its width by the aspect global `0x487488`, which stays 4:3 under Hor+: every
    corona and flare was `aspectWidening()` times too wide (1.33 at 16:9, 1.78 at 21:9). The half width (`$f15`) is now
    corrected on entry to the sprite routines, by `CCoronas::Render`'s return addresses (`0x27C9D4` / `0x27CC90` in
    `0x3A03A8`, `0x27CA98` in `0x3A12B0`, `0x27CB44` in `0x3A0D08`; `vcs_display.cpp`, `VCS_CORONA_ASPECT=0`), and the
    far quads take the same factor. Unchanged at 4:3.
  - *Hand-over.* The far quad was capped (3.5 of 448 pixels of half height at 290 m) while the game's own faded in at
    9.3: 2.6 times beyond perspective between 300 and 150 m (1.6 for the ordinary posts). A steady lamp (types 0 / 1)
    now has the game's size up to its show distance and eases to the capped size at the reach (`farSize`,
    `VCS_HD_CORONA_EASE=0`); signs and traffic lights stay capped. Both then measure the same from 290 to 160 m.
  - The registered size is the 2dfx size times the time cycle's SpriteSize (`+0x32FC`), which differs by weather: at
    about 2:00, 1.2 (type 6), 1.5 (0, 1, 3, 5), 2.1 (2), 2.6 (4, 7). So an avenue lamp's glow is 6 m in one weather
    and 10.6 m in another. That is the game's own data, left as it is.
- **Coronas and what hides them** (the player's report of 2026-12-27, a lamp's glow in front of the building that hides
  it: not reproduced). The depth test is per slot: `CCoronas::Render` sets render state 4 from bit 0 of the slot's +0x48
  (`FUN_00175198` case 4 writes the GS's TEST: `0x50000`, ZTST GEQUAL, or `0x30000`, ALWAYS, when the bit is set). No slot
  had bit 0 at 49 points over both islands at 1:00, and the draw log (F12) shows the lamps', the far lamps' and the cars'
  lights with `ztst=2` (the cars' were noted here as untested before: wrong). Bit 3, the cars' lights, adds a line of
  sight test (`FUN_0018FC88`) repeated every 2000 ms, its result in bit 4. With `VCS_HD_CORONADEBUG=3` the lamps behind
  walls show, without it none did, in the six views tried with buildings in front of lamps (3440x1440, FSR 4.1). Nor does
  FSR leave a trail: 18 poses downtown, each at the end of a run-up at 12 to 25 m/s and again standing still, have the
  same glows with `VCS_UPSCALE=4` and `=0`. What looks like it: a lamp whose dark post is lost against a building far
  behind it (seen from (-1028, -297), the post at (-1013, -274)). Levels 3 to 5 draw in front of everything: no evidence
  for a depth bug.

### 9l. Parked cars: the car generators (2026-11-12)

- `FUN_0040A9E0` (CCarGenerators::Process, as the previous agents named it) walks the generators in 16 slices a frame
  (300 per slice table; count at `0x4CD674`, 10-byte entries at `*0x487490`: x, y as int16 * 0.125, z as a signed byte,
  +6 the node). A generator whose position comes within **160 m** of the player (`25600.0` squared, an immediate at
  `0x40AB10`) is flagged in the byte array `0x74D340` and, with the density's chance, spawns its car (`FUN_0040A418` ->
  `FUN_0040B348`); leaving the range clears the flag. A queued one (16 at `0x7166F0`, 0x30 each) is handled within
  **170 m** (`28900.0` at `0x40ACA8`).
- The removal (`FUN_00433378`, PossiblyRemoveVehicle) takes a parked car away out of view past `160 m x
  GenerationDistMultiplier` (`0x6F4CA0`), which Population distance scales (src/game/vcs_distance.cpp).
- So with the detailed city drawn far, parked cars (the hospital's ambulance, cars at a Pay 'n' Spray) appeared 160 m
  ahead, in view. The two immediates are patched (game/vcs/overrides.toml, and game/vcs/vcs.toml - the committed config
  the recompiler uses when the analysis exports are absent: `tools/make_config.py` is not run by `build.py
  --recompile`) to read guest RAM `0x7FF4C` / `0x7FF50`, written before every call with the game's values times the
  population distance squared. Measured: 25 - 35 generators in range at the maximum (480 m) against 7 at the game's own,
  16 vehicles at the avenue spot against 7.

## 10. Memory card and saves

libmc calls are HLE (`Kernel/Stubs/MemoryCard.cpp`); files live in `%LOCALAPPDATA%/VCSRecomp/mc0`
(`src/main.cpp`), one host folder per card folder.

### 10a. Card manager

- Card manager object `0x510480`, one 0x4C0-byte block per port. Status word `+0x54` reads 27 (0x1B)
  when idle / the last operation was fine, 14 (0xE) after "no entry", 1 after "no format".
- `FUN_00275068(mgr, port)` / `FUN_002760d8(mgr, port)` list the current folder:
  `sceMcGetDir(port, 0, "*", 0, 15, mgr + port*0x4C0 + 0x100)` (path string at `0x4B0148`), then
  `sceMcSync(0, ...)` - **synchronous**, waits for the result. The 15-entry table (64 bytes per
  entry, name at +0x20, attributes at +0x14, size at +0x10) is what everything else reads.
- `FUN_002788e0` is the save / load state machine (states 0..5 at `0x487730`, error at `0x487744`,
  open fd at `0x487748`); it builds paths with `sprintf` (formats at `0x4B03D8` / `0x4B03E8`) and calls
  `sceMcGetDir` with 1 or 20 entries for single files.

### 10b. Save folder and slot files

- `FUN_002778a8(mgr, slot)` (from the save menu's "save to slot", `FUN_00108128`, slot byte at
  `0x4818AC`) creates `BASLUS-21590GTA40001/` with `icon.sys` and `vcsicon.ico` if missing, then
  writes the slot file and the `BASLUS-21590GTA40001` data file (179,350 bytes). Order of creation
  on a fresh card (host creation times): `icon.sys`, `vcsicon.ico`, `BASLUS-21590GTA40001`, then the
  slot file.
- Slot files are named `"<slot> <mission name>"` (e.g. `1 In the beginning`, `1 Soldier`), 98,304
  bytes; the data starts with the block magic `"SIMP"`. Saving over an existing slot (checked 2026-10-23 with
  `VCS_TEST_SAVE` on a copy of the user's card): the game lists the folder, reads both slot-1 headers, issues two
  `sceMcDelete`s (both succeed), then opens `1 Soldier` with flags 0x203 (create | write | truncate), writes
  98,300 + 4 bytes and rewrites `icon.sys`. No new file appears; a stray older `1 ...` file (made before the
  directory-order fix) is left alone.
- `FUN_00277688(mgr, slot)` checks the card and free space (0 ok, 2 not enough space, 3 error); the
  game calls it at boot.

### 10c. How the game finds its saves - card directory order matters

`FUN_00276bf0` (loop at `0x276da0..0x2772dc`) scans the listing for **8 slots**: for slot s (1..8)
it walks **table entries 5 to 14**, and takes an entry when its name is non-empty, its attributes
have bit 0x80 (closed) set, its size is > 0x17FFF, and its first character equals `sprintf("%d", s)`
(format at `0x4B00A8`). Then it reads each slot file's first 268 bytes; with two files for slot 1
on the user's card it read both headers and then loaded the newer one (`1 Soldier`) in full.

It **skips entries 0-4**, assuming they are `.`, `..` and the three files created with the folder.
That is only true in a real card's **directory-table order** (creation order; a deleted entry's slot
is reused by the next file created). Our first `sceMcGetDir` sorted names alphabetically, which put
`1 ...` at index 2 - so saves were written but never found: no load at boot, an empty Load Game
list, and a new save to slot 1 created a second `1 ...` file next to the old one (found 2026-10-22
from the user's card: `1 In the beginning` and `1 Soldier` side by side). Fix: each host card folder
keeps its order in a hidden `.ps2x-order` file (PS2RECOMP_PATCHES.md).

### 10d. Loading

- At boot the game reads `icon.sys` (964 bytes), lists the folder, reads every slot file's header
  and then the newest slot file in full (98,300 + 4 bytes), showing "Loading data..." and "Load
  Successful." before the world loads at the save point.
- `FUN_003adae0()` (generic load) runs from world init `FUN_00255308` when a load was requested; it
  reads through `FUN_002759e8` (`sceMcRead`).
- A save carries the menu's prefs (`FUN_003ac9c8` writes them, `FUN_003acef0` reads them back): +0x6D subtitles, +0x80
  the widescreen preference (5a: kept off, the setter hooked), +0x84 music, +0x88 effects (9c).
- `VCS_TEST_SAVE=<s>` (`src/game/vcs_overrides.cpp`) runs the save sequence as guest tail calls from
  `scePadRead`. A direct host call of a guest function is not safe: a scheduler checkpoint inside it
  unwinds the call and the rest of the routine never runs.

### 10e. The save / load / delete menus (driven 2026-10-23, `tools/saves.py`)

- **Save Game** is opened by scripts with `ACTIVATE_SAVE_MENU` (opcode 0x0260, no arguments; handler entry at
  `0x4BFDF0` in the opcode table) - the rig can open it anywhere. "Save the current game?" -> Save Game -> the
  8-slot list ("1 Soldier  22 Oct 2026 23:31:27", "Save File 2 Not Present" ...) with the cursor on **Cancel**;
  an empty slot asks "Are you sure you want to save this game?", an used one "Proceed with overwriting this saved
  game?" (both default to **No**), then "Save Successful. Select OK to continue."
- Saving advances the clock (12:02 -> 22:00 at Fort Baxter). Loading that save then starts the story's next
  mission intro (script `ch_jerr`, "Take Sgt. Martinez's bike") - game flow, not a load problem; the original
  Fort Baxter save loads straight into the barracks.
- **Load Game / New Game / Delete Game** are on the pause menu's *Game* tab (Map, Brief, Game, Stats, Controls,
  Audio, Display). Load lists the slots with their dates, asks "All unsaved progress in your current game will be
  lost. Proceed with loading?", and reads the slot file in full (98,300 + 4 bytes). Delete asks "Proceed with
  deleting this saved game?" and ends with "Delete Successful"; the file and its `.ps2x-order` entry go.
- With two files for slot 1 on the card (the stray `1 In the beginning` from before the directory-order fix) the
  menus show only the newer one.
- At boot the newest slot (by the header date) is loaded automatically; with slots 1 and 2 present it took slot 2.

### 10f. Save names, a failed save, and saves lost on the host (2026-11-01)

Players' reports after 0.1.0: "it crashed and destroyed my savegame", "the game closes and deletes the save file when I
save at Phil's safehouse". Found by reading the mission names out of `TEXT\AMERICAN.GXT` and saving under each odd one
with the rig (`REGISTER_MISSION_PASSED` 0x01EB with a text-label argument: type byte 0x0A, the key, a NUL - e.g.
`EB 01 0A "REN_C05" 00`, then `ACTIVATE_SAVE_MENU`).

- **The slot file's name is `"<slot> <name of the last mission passed>"`**, the GXT text of the key the last
  `REGISTER_MISSION_PASSED` gave (the game's text table, 12-byte entries, MAIN's `TKEY` / `TDAT`). The Load / Save /
  Delete lists show that name back from the file name. Mission names with characters a Windows file name cannot hold:
  `REN_C05` "Kill Phil: Part 2" (a colon), `MAR_A05` "Got Protection?", `MAR_A04` "O, Brothel, Where Art Thou?";
  `LOU_A03` "D.I.V.O.R.C.E." ends in a dot (Windows drops trailing dots). The game itself drops the `?`
  ("1 Got Protection" on the card); the colon and the dot it keeps.
- **"Kill Phil: Part 2" on NTFS**: the card layer's `fopen("...\1 Kill Phil: Part 2")` made an empty file `1 Kill Phil`
  with the 98,304 bytes in an alternate data stream ` Part 2`. The game wrote, closed and said "Save Successful" - but
  it had already deleted the old slot file (10b), and the listing now showed `1 Kill Phil`, 0 bytes, which the slot scan
  skips (10c): the save was gone. Fixed in the card layer: card names are stored with such characters as `%XX`
  (`1 Kill Phil%3A Part 2`) and listed back decoded; files lost to a stream this way are recovered at the next listing
  (PS2RECOMP_PATCHES.md, DECISIONS.md 2026-11-01). Checked: the save is whole, listed and loaded at boot ("2 Kill Phil:
  Part 2" in the Load list); a card made by the old code is put right at boot and that save loaded.
- **The slot comes from the file name alone**: `1 Soldier` renamed `4 Soldier` is listed as slot 4 and loads from it.
  With two files for one slot the menus show only the newer (by the header date). A player who lost a save and then
  saved again in that slot (a new game, say) would get the recovered save back hidden behind the new one, so recovery
  moves it to the first free slot ("slot 1 holds a newer save: the recovered one goes to slot 2" in the log); both
  listed, the newer loaded at boot, the recovered one from its slot. With all 8 slots used it stays in its own slot,
  on disk and in the backups.
- **A failed save deletes the whole save folder.** With the slot file's open failing (reproduced: a read-only file in
  the way; anything that fails the open or a write does it), the game shows "Save failed! Check the memory card (8MB)
  (for PlayStation 2) in MEMORY CARD slot 1 and please try again." - and before that deletes every file in
  `BASLUS-21590GTA40001` (every slot, the data file, `icon.sys`, the icon; `sceMcDelete` x6) and tries to remove the
  folder. On a PS2 that clears a half-written save; here a host error took every save with it. Together with the delete
  before the write, any crash or error in a save loses saves, so the card layer now zips both cards into
  `<data>/backups/auto-<date>.zip` before the first delete / overwrite / rename / format of a burst (tools/backup.py's
  format: the launcher's Saves sheet lists and restores them; newest 10 kept). Checked: the folder wiped by a failed
  save, then `backup.py restore auto-...` put every file back byte for byte.
- Not found: a crash in the save itself. Neither the stream case nor the failed open crashed the game (both hidden and
  quit cleanly); the one crash log from a player (issue #34) is a lost D3D11 device on Intel graphics. A crash at any
  point in a save is still covered by the backups.
- **The date in a save's header** (2026-12-23): 32-bit words from +0xF0: a flag, seconds, minutes, hour, day, month, year. The hour is
  of 12: files written at 15:01, 20:37 and 21:17 hold 3, 8 and 9 with the flag at 1. That the flag is 0 before noon is
  assumed; no save made in the morning was at hand.
- **Saving away from a safehouse** (2026-12-23): `ACTIVATE_SAVE_MENU` works anywhere, and the save starts at the last safehouse. But within
  half a second of the menu closing a script of the game's puts the player at that safehouse's door, asking for the ground's
  height there - which is loaded only near the player: from across the map they land at z = 1 and fall through the world
  (z = -177 six seconds later). The trainer's `keepPlace` brings them back to where they saved when that is over 60 m away.
- Check: `tools/gmenu_check.py` (its "saves" run) and `tools/saves.py` (recover, save as "Kill Phil: Part 2", load, delete, backup).

## 11. Scripts: MAIN.SCM and the script VM

Found 2026-10-22 for the automation rig (`src/debug/rig.cpp`, `tools/rig.py`) from a RAM dump at the Fort Baxter
save (`rig.py` `dump`), a read watch on the script (`VCS_RWATCH`), and disassembly. Opcode *names* come from the
Sanny Builder Library's VCS database (`vcs.json`); every number we use was checked against the handler table
below (e.g. 0x0023 terminates, 0x0289 loads a mission, 0x0238 names a script).

### 11a. MAIN.SCM layout

`MAIN.SCM` (root of the disc, 1,876,562 bytes):
- Header: u32 main-section size (0x3CAE3), u32 largest mission size (0x96A9).
- From file offset 8 the script itself; segments are separated by `GOTO` (opcode 0x0002, int32 target):
  globals (file 0x0F..0x63F4) -> segment 2: u8 0, u32 count 1092, 1092 x u16 (a model-id table; searched by
  `FUN_00255188`) -> segment 3: u8 0, u16 0x14E2, u16 0x0419, u32 0x96A9, u32 **101 missions**, 101 x u32 mission
  start IPs -> main code from file 0x7814 (`SCRIPT_NAME "MAIN"`).
- Missions follow the main section in the file; mission n is IP `table[n]`..`table[n+1]` (file offset = IP + 8),
  loaded on demand. Names (their `SCRIPT_NAME`): 0-5 `INITPU INITCG INITGA INITOB INITPLA INITGEN` (the main
  script launches these six at start), side activities (`PARAMED VIG FIRETRK CHOPLIF TAXI` races, trials...) and the
  story chains `JER_A* PHI_A* MAR_A* LOU_A*/B* LAN_B*/C* UMB_B* BRY_B* MEN_C* REN_C* GON_C* DIA_C*` (45..100).
- **Mission names for people** (the trainer, 2026-10-26): almost every mission opens with `LOAD_MISSION_TEXT
  "<name>"` (opcode 0x033A; its own `SCRIPT_NAME` 0x0238 is missing in some, e.g. 44 `JER_A2`, 77 `MEN_C6`, 80
  `REN_C3`, 88 `LAN_C6`, and differs in others: 11 `RENC7` / `REN_C7`, 96 `TEMP1` / `DIA_C1`). The title is the main
  text table's key of that name with a two-digit number: `JER_A01` "Soldier", `REN_C07` "In The Air Tonight". 59
  story missions; 7 `JER_A1` opens the story and 11 `REN_C7` ends it, the rest run 44..100 in story order. Mission 6
  is a 24-byte stub. Side jobs: 14 `PARAMED`, 15 `VIG`, 16 `FIRETRK`, 17 `CHOPLIF` (Air Rescue), 19 `TAXI` - launched
  on foot each says "You have 39 seconds to return to your vehicle". 0x045C (VC's FAIL_CURRENT_MISSION) is something
  else in VCS (one parameter, `FUN_00266350`); no command fails a mission.
- `INITPLA` creates the player: `CREATE_PLAYER 0` at (-1710.7, -306.7, 14.86) into **global 0x2A5**, then
  `SET_CHAR_HEADING` on that same global - VCS uses one handle for the player and the player's char.

### 11b. In memory

| What | Where |
|---|---|
| ScriptSpace | `*(0x48741C)` = `0x1DE0800` = MAIN.SCM file offset 8; an IP is an offset from it |
| Model table / mission table (segments 2, 3) | `*(0x487420)` (count `0x4CD3CC`); mission IPs copied to `0x7404D0[101]` by `FUN_0025b420` |
| Mission count / largest mission size | u16 `0x4CD3EE` (101) / u32 `0x4CD3E8` |
| Mission space offset | `*(0x4CD3D8)` (where `LOAD_AND_LAUNCH_MISSION_INTERNAL` reads the mission to) |
| A mission is running | u8 `0x4CD3E7` |
| MAIN.SCM file handle | `*(0x487418)` (kept open; missions are read from the disc) |
| Script id counter | `0x48742C` |
| Active / idle script lists | `0x4CD3C4` / `0x4CD3C8` (doubly linked: +0 next, +4 prev; insert at head) |
| Script parameters (CollectParameters output) | `0x50DEF8` |
| Opcode table | `0x4BEAF0`: 8-byte GCC pointer-to-member entries {s16 delta, u16 valid, u32 handler}, 1381 opcodes, 1338 with handlers |

`CRunningScript` (0x218 bytes, pool around `0x738948`): +0 next, +4 prev, +8 id, +0x10 IP, +0x14 16-word stack
(gosub), +0x54 0x6A-word local variables (timers at locals 0x68 / 0x69), +0x1FC local frame base, +0x200 wake
time, +0x208 active, +0x20A "mission script" (but set on ambient scripts too: `ambtaxi`, `rampage`, `usj`, `carpark` ... in
free roam with no mission running; seen 2026-10-31 in the F3 game-state panel), +0x20C NOT flag of the current condition, +0x20D, +0x20F name (8
chars; `Init` writes `"id%02i"`), +0x217 "is the mission" (cleared by terminate; with Shakedown launched only its
cutscene script `ch_jerr` has it - the F3 panel's `mission` line uses it). **The stack** (read from a running
mission's slot, 2026-10-29): a GOSUB pushes its return IP as it is, a CALL a packed word (not a plain IP: the caller's
frame goes with it, e.g. 0x0884077D); **+0x204 (u16) is the depth**, and a CALL adds its frame offset to +0x1FC.
Setting IP, depth 1, frame 0 and local 0 between frames (rig `pause on`, `poke`) puts a mission back at its state
dispatch in another state - how `tools/finale_check.py` skips Last Stand to its roof (11g). **A CALL from rig
bytecode does not come back**: the return IP of code in a slot's locals lies outside ScriptSpace (11d: it works by
32-bit wrap-around) and does not survive the packing - the subroutine's RETURN went on at 0x17CFFE, garbage, and the
game loop stopped answering. To run a main-script subroutine the host starts a script at it with a GOSUB stack of one
entry, a TERMINATE_THIS_SCRIPT of the main script (`vcs::rig::startScriptAt`).

`FUN_00255188(id)` returns the index of `id` in that model-id table (count at 0x4CD3CC, table at *0x487420) or -1, by a
linear scan; `FUN_0025A348` calls it for each entry of a list every 30 s of game time (millions of iterations: a
frame held ~14 ms by the EE clock's charge for them until it ran natively, PERFORMANCE.md 14).

Functions: `FUN_002551d0` Init, `FUN_00255950(ip)` StartNewScript (idle -> active, id, Init, IP, +0x208 = 1),
`FUN_002558f0` / `FUN_00255928` list remove / add, `FUN_002560d8` ProcessOneCommand (u16 opcode at IP, bit 15 =
NOT, dispatch through the table), `FUN_00254b90(script, &ip, n, out)` CollectParameters, `FUN_00254ff8` variable
address, `FUN_003b2208` LOAD_AND_LAUNCH_MISSION_INTERNAL (seek MAIN.SCM to `table[n] + 8`, read into the mission
space, StartNewScript, mark it the mission, clear the mission locals), `FUN_003b1d68` TERMINATE_THIS_SCRIPT.

58 scripts run at the Fort Baxter save: `storysc` (story), `pager`, `rampage`, `usj` (unique jumps), the
vehicle-mission monitors (`paramon`, `vigmon`, `firemon`, `taximon`...), `ga_*` (gang), `safehou`...

### 11c. Bytecode encoding

- Opcode: u16 little-endian; bit 15 = NOT for conditions.
- Argument = type byte + data (`FUN_00254b90`, jump table `0x4AE120`): 0 end of a variable argument list,
  1 / 2 zero (int / float), 3 / 4 / 5 float with only its top 1 / 2 / 3 bytes stored, 6 int32, 7 int8, 8 int16,
  9 float32, 10 NUL-terminated string. A byte >= 0x0B is a variable (`FUN_00254ff8`): 0x0B / 0x0C the two timers,
  0x0D-0x6C local variable (byte - 0x0D + frame base), 0x6D-0xCC local arrays, 0xCD-0xE5 global
  ((byte - 0xCD) << 8 | next byte; address ScriptSpace + 4 * index), >= 0xE6 global arrays.
- **CollectParameters runs natively** (2026-11-02, `collectParamsNative` in src/game/vcs_overrides.cpp, PERFORMANCE.md
  23): these rules, the same `*ip` and return value (a type-0 byte returns the count left - 1); `VCS_NATIVE_PARAMS=0`.
  Its callers often write a command's results back into the parameter block (word 0, sometimes more) before the next
  call - which is why the verifier compares words 1.. only.
- **Arrays** (read from FUN_00254ff8, 2026-10-27): a global array is 4 bytes - (byte - 0xE6) << 8 | next byte = the
  base global, then the number of the *local* holding the index, then the array's size; address ScriptSpace + 4 *
  (base + index). A local array is 3 bytes - byte - 0x6D = the base local, the index local, the size; address script +
  0x54 + 4 * (frame + base + index). An index < 0 or >= size points at a dummy word (0x50C140). A local is script +
  0x54 + 4 * (frame (+0x1FC) + byte - 0x0D); the timers (0x0B / 0x0C) are locals 0x68 / 0x69 without the frame.
- **CALL (0x037B) / CALL_NOT (0x037A)**: three raw bytes (in count, out count, the callee's local frame offset), the
  label (typed int; negative = mission-relative), then the in arguments. Labels in a mission are negative offsets from
  the mission's start; positive ones are main-script IPs (the missions call shared main-script subroutines).
  START_NEW_SCRIPT and the other "arguments" opcodes end their variable list with a type-0 byte.
- **Disassembler** (scratch, analysis only): with those rules, Sanny's VCS parameter counts and the argument types above,
  all of MAIN.SCM (main + 101 missions, ~252,000 instructions) decodes without a desync; listings under
  `build/analysis/scm/dis/` (not committed: game code).
- Example (the rig's teleport): `EA 02 01` SET_AREA_VISIBLE 0, `53 02 09 x 09 y 09 z` LOAD_SCENE,
  `44 00 CF A5 09 x 09 y 09 z` SET_CHAR_COORDINATES $PLAYER (z <= -100 finds the ground), `23 00` terminate.

### 11d. Running our own scripts (the rig's `scm` command)

A host-side copy of StartNewScript at the frame kick (between frames, never during script processing) takes an
idle script, initialises it, puts our bytecode in its own locals 0x30.. (`+0x114`, 176 bytes; locals 0..0x2F
stay free for outputs) and sets the IP to that address minus ScriptSpace (the interpreter adds them with 32-bit
wrap-around, so code outside the script space works). The game's interpreter then runs it like any script; it ends
with `TERMINATE_THIS_SCRIPT` and the rig answers when +0x208 drops to 0. Missions start the same way, with the
game's own `LOAD_AND_LAUNCH_MISSION_INTERNAL` (refuse while `0x4CD3E7` is set).

**A slot address is ours only while its IP is in the slot's own code** (2026-10-28, the Load Game hang). Once our
script has terminated its slot is at the head of the idle list, so the game's next StartNewScript takes exactly that
slot; and a save load runs `CTheScripts::Init` inside world init `FUN_00255308` (disassembly at 0x255368..0x25539C:
both list heads cleared, every pool slot `Init`ed and added to the idle list in array order), then starts the
save's scripts from the top of the pool downwards - into the slots the rig and the trainer last used. The trainer
kept its tick script's slot (god mode and the other held toggles) and, on any frame the game's clock stood still,
took a still-active script in it back out of the active list (`cancelCodeScript`, so a paused game never saves
one of ours). During "Loading..." the clock stands still, so it unlinked the script the load had just started in
that slot (`id151`, IP 0x2ADF7, at slot 0x73C1D0 in the reproduction): the load then never finished - "Loading..."
for ~45 s and the game thread returned to 0x4548435F ("_CHE", text) from ProcessOneCommand's dispatch (ra
0x256164). It needed play that left the trainer's last slot among the ones the load fills (the city after the
Fort Baxter barracks: fewer scripts run there than the save restores). `vcs::rig::scriptActive` now also checks that
the IP (+ ScriptSpace) is inside the slot's code area `+0x114..+0x1C4` and logs `[rig] script slot ... holds the
game's '<name>'` when it is not; in plain play the same mix-up stopped the trainer's tick (and cancelled a game
script on the pause menu) whenever the game reused the slot. `tools/saves.py` loads with god mode on.

### 11e. Script commands checked in the game (the trainer, 2026-10-26)

Opcode numbers from the Sanny Builder Library's VCS list (`build/analysis/vcs_sanny.json`), each run from the rig
and its effect read back: 0x024B STORE_CAR_CHAR_IS_IN_NO_SAVE gives the player's vehicle handle - **0x007B
STORE_CAR_CHAR_IS_IN answers -1 for a car made by CREATE_CAR** (MAIN.SCM uses it on cars the player took); a
vehicle command on handle -1 never ends its script. 0x004D GET_CAR_COORDINATES, 0x00D0 / 0x00D1 GET / SET_CAR_HEADING
(SET rebuilds the matrix upright: a flip), 0x03B9 SET_CAR_ROTATION, 0x02E9 SET_CAR_FORWARD_SPEED, 0x01CA
GET_CAR_SPEED, 0x027F / 0x02EE GET_OFFSET_FROM_CAR / CHAR_IN_WORLD_COORDS, 0x00CE GET_CHAR_HEADING, 0x0216
WARP_CHAR_FROM_CAR_TO_COORD, 0x0110 STORE_WANTED_LEVEL, 0x0096 STORE_SCORE, 0x005A GET_TIME_OF_DAY, 0x013C
ADD_EXPLOSION, 0x02F9 SET_CHAR_DROWNS_IN_WATER, 0x03FA SET_PLAYER_CURRENT_WEAPON_AMMO_IN_CLIP (one parameter: the
current weapon's clip). `SET_CHAR_COORDINATES` on the player while he drives moves the vehicle with him.
GIVE_WEAPON_TO_CHAR takes weapon types 0..39; 40 and up hang the script.
- **LOAD_ALL_MODELS_NOW (0x0228) can hang the game**: it loads the requested models inside the frame and does not
  return while the streaming memory cannot take them - after 28 different vehicle models were spawned in one street
  the game thread spun in it (watchdog: PCs all over the game, no frame kicks). The trainer requests and polls instead.
- **HAS_MODEL_LOADED** (0x0161, handler `FUN_0012be70`) -> `FUN_003c6738`: the model's streaming info is
  `*(*(0x489FF8) + 200) + model * 0x18`, its byte +0xC is the load state (1 = loaded). A condition's result lands in
  the script at **+0x209** (with +0x20C the NOT flag and +0x206 the AND / OR count).
- The rig's `scm` answers `ok <slot>`: the finished script's outputs (locals) are at slot + 0x54 until the game starts
  another script in that slot (reading the head of the idle list instead raced with the trainer's own scripts).

### 11f. Mission meters that count per frame (2026-10-27)

The user's report: in PHI_A2 "Boomshine Blowout" the heat bar fills much faster at 144 fps (independent timing). Every
script runs once a frame and a `WAIT 0` loop does one pass a frame, so anything a script adds a fixed amount to per pass
moves with the frame rate. On the PS2 a frame is always 1/30 s; the game's own time-based tools are the timers TIMERA /
TIMERB, GET_GAME_TIMER and the **timed opcodes 0x0031 - 0x0034** (ADD / SUB_TIMED_VAL / FLOAT_VAR: value * ms_fTimeStep),
which REN_C7, SRANGE, MAR_A5, LAN_C5 and DIA_C3 use for their meters. Some missions used the plain ones instead.

- **PHI_A2's heat** (mission 47, the subroutine at file IP 0xCACCD = mission +0x2026, called once per pass from the
  forklift-state loops at 0xCC655 / 0xCC771, both `WAIT 0`): `$G15AB += 0.015` (the heat's floor: it always rises,
  0.45 a second at 30 fps - 100, the explosion, after 222 s), `$G15AA += $G15AC` (the heat; $G15AC = 0 without a crate,
  +1 with the crate in a fire (PHI2_H5 "Keep the boomshine out of the fire!", 0xCAC5E), -1 otherwise),
  `$G15AA = max($G15AA, $G15AB)`, at 100 `$G159E = 7` (fail); the bar is `$G15A2 = (int)$G15AA`
  (DISPLAY_ONSCREEN_COUNTER_WITH_STRING "PHI2_TE"). Measured (`VCS_TIMESTEP`, per game second): floor 0.450 at 1/30,
  2.162 at 1/144 - 4.8x; heat at +1: 29 / 144 a second.
- **How the others were found**: every on-screen counter (024D / 0311) traced back to the variables that feed it
  (CSET_VAR_INT_TO_VAR_FLOAT, copies) and their arithmetic; every non-timed float add / subtract of a constant under 1
  (per-frame rates); every variable-rate float accumulator on a global; every int counter compared with 20 or more.
  Each hit read in context: who calls the subroutine (a call-graph over CALL / GOSUB labels) and whether that loop
  waits 0, whether the change is per frame or per event (a hit, a pickup), and whether it is gameplay or looks.
- **Per frame, gameplay** (scaled by `src/game/vcs_script_timing.cpp`, its table has each instruction):
  - 59 LOU_B1 "Hose the Hoes": the girls' bar `$G1513` -0.04 / -0.03 / -0.01 a frame with 0-1 / 2-4 / 5+ of the nine
    fires out (`$G14F0` counts the fires out; an explosion of type 3 in one of the three rooms - the parked cars -
    lights that room's fires again and takes them off the count) (+0x6E2..). Also (found 2026-11-14, GitHub issue 144)
    `$G14F1 += TIMERA` every frame from when the truck comes within 120 m (`$G1506`, TIMERA reset; +0x172B): at
    1,500,000 / 3,000,000 the two parked burning cars' health is set to 1 (`$G1504` / `$G1505`) - 10.0 / 14.1 s on
    the PS2 (the sum is 15,000 t^2 at 30 fps), 4.6 / 6.5 s at 144; and the fire truck help's `$G14F4 += TIMERB`
    (+0x165F, the next help after 140,000: 3 s, 1.4 at 144). Both scaled like the meters (opcode 0x0029
    ADD_INT_VAR_TO_INT_VAR, handler 0x3B1248 as 0007; timers as operands: 0x0B / 0x0C). `tools/hose_check.py`: 1.20 a
    second, 10.00 / 14.15 s at 1/144 (5.76, 4.58 / 6.48 before). The same `+= TIMERA / TIMERB` a frame (found by grepping
    the listings for 0029 / 0007 / 0008 / 002A with a timer) is in 64 and 80, below - no other mission has it;
  - 64 LAN_B5 "Snitch Hitch" (2026-11-14): `$G1524 += TIMERB` (+0x1AF1; TIMERB reset when the blip goes on, counted
    while Lance and Vic are both in a car) - Lance's line LANB5BA at 300,000: 4.5 s on the PS2, 2.0 at 144; and
    `3L += TIMERB` (+0x379E) while the player is over 50 m from the jet (-1746, -401; "You are getting too far away
    from the jet", TIMERB reset when he leaves, `3L` reset when he comes back) - at 100,000 the mission fails
    (`$G14F4 = 3`, `$G14F5 = 9`): 2.6 s of grace on the PS2, 1.2 at 144;
  - 80 REN_C3 "Kill Phil" (2026-11-14): `$G152C += TIMERA` (+0x160E) from the limo's blip ("Pick up the bulletproof
    limo", `$G152B = 1`, TIMERA reset) - the line RENC3AB at 300,000 (`$G1529` 2 -> 3); and `16L += TIMERB` (+0x33BE)
    while the player is over 80 from the limo (`$G1539`, "You are getting too far away from the limo") - at 100,000
    the mission fails (`15L = 4`, `4L = 10`): 2.6 s of grace, 1.2 at 144. Measured (the line, from the blip, game
    time): 4.47 / 4.46 s at 1/30 / 1/144, 2.03 with `VCS_SCRIPT_TIMESTEP=0` at 1/144. The two fails come late in their
    missions and were not driven by the rig; `--sites --only 64,80` finds all four;
  - 67 UMB_B2 "Balls": havoc `$G14E9` +0.005 a frame per living Cholo (+0x24CF), the mission fails at 100;
  - 97 DIA_C2 "The Exchange": the snipers' TIME bar `$G154C` -0.04 a frame from 100 (+0x1E3F; 83 s at 30 fps);
  - 80 REN_C3 "Kill Phil": the Phil bar `$G152E` -0.25 a pass in the thugs state, a pass = two `WAIT 0`s (+0x27EC);
  - 68 UMB_B3 "Papi Don't Screech": stress `$G15B3 += max(rate, damage this frame)`; the rates (-0.2 calm, 0.25 out of
    the car, 0.5 airborne / over 30 / upside down, 2) are set into local 0 at +0xE8A..0xF12 - those sets are scaled,
    the damage (an event) is not;
  - 35 FIREHEL: the bucket's water `$G1700` -1 a frame while dropping (+0x15E3; a fire inside the bucket's box goes out
    at once, so the drain alone is how much a bucket does), the helicopter's health -5 a frame per fire it touches
    (+0x1B73);
  - 77 MEN_C6 "Burning Bridges": pressure `$G1656` +1 a frame while the player is over 70 from the depot (+0x13BE;
    the +3s are per explosion, timed with GET_GAME_TIMER);
  - 18 (the driving range) and 93 GON_C2 "Home's on the Range": the aim `$G14F1` / `$G150E` +-0.2 a frame on the stick,
    back to the centre at 0.05 a frame (the power bar is timed with GET_GAME_TIMER);
  - 99 DIA_C4 "Over the Top": the searchlight targets (model -19, beams by COMMAND_0478 from the towers) step 0.3 /
    0.15 a frame along their routes (x3 alerted): `7L *= $G1587[i]` (+0x53B7) and `8L = $G1587[i]` (+0x5478);
  - 60 LOU_B2 "Robbing the Cradle": the distances the Welfare Man may get away (`$G1513..15`) shrink by 0.1 a frame
    towards 300 / 150 / 600 (+0x1353..).
- **Checked and fine**: TOUR's "Fun" (scored every 2.5 s of TIMERB), REN_C6 / LAN_C7 bars (TIMERA, GET_GAME_TIMER),
  REN_C7 cable damage (timed opcodes) and rig stress (+25 a hit), LAN_B4 cash, DIA_C3 signal, the counters of kills /
  pickups, health-derived bars (LAN_B6 / C3 / C8 Lance, damage bars), TAXI's fare timers (the tip bar `$G1532` IS per-frame: see below), E_RO cruise speed (set from the car's
  speed), position offsets (set, then +-c), the golf power bar.
- **19 TAXI** (2026-11-24, `gothamor#208`): while the fare countdowns (`$G14F6` / `TIMERA`, `$G14F7` onscreen timer) use the game clock, the passenger tip bar float `$G1532` (shown as `0..100` integer `$G14FD`, `TAXI_T2`) drains per frame inside the mission's per-frame `GOSUB`s `0x156D` (called at `+0x402F`, `+0x4245`, `+0x4799`) and `0x16A4` (`+0x4C50`, "follow that car"): `0x000A` `SUB_VAL_FROM_FLOAT_VAR` `$G1532, 0.4f` at `+0x15B7` (`$G1500 == 1`) and `+0x1646` (`$G1500 == 0`), and `2.0f` at `+0x16EE` (`$G1518 == 1` when closer than 25 m). `TAXI` sets `0x4CD3E7 = 1` (`kMissionStart = 0x3CAE3`), draining `$G1532` at `12.00 / s` at 30 fps vs `57.70 / s` at 144 fps; all 3 sites added to `vcs_script_timing.cpp` `kSites[]`.
- **Full MAIN + 101-mission audit (2026-11-25)**: read all 91 MAIN threads and all 101 missions; added 5 remaining
  gameplay sites to `vcs_script_timing.cpp` (`kSites[]`): `M061` (`LAN_B1` `+0x3F43`, `0x000A L(8), F(0.5f)` with
  `unscaleTime = true` to divide out `CTimer::ms_fTimeScale` `0x004CD168` under slow-mo), `M081` (`REN_C4` `+0x1968`,
  `0x000A G(0x1625), F(1.0f)`), `M092` (`LAN_C10` `+0x41A2`, `0x002A G(0x173B), G(0x173C)`), and `M098` (`DIA_C3` `+0x2DB1`
  / `+0x2E36`, `0x000A`/`0x0008 G(0x1576), F(4.0f)`). Ruled out as safe/non-gameplay: `PAGER`/`WARPSPO` (WAIT debounce),
  dev tools (`SRANGEH`/`EXPORTB`/`MARKCAM`/`DBG*`/`THREAD_3A3F4`), `AMMUNAT`/`JANDW`/`EMMON`, and loop indices/one-shots
  (`GAMHELP`/`REWMON`/`FERRIS`/`USJ`/`RAMPAGE`/`AMBTAXI`/`99RED`). Also hooked `CRunningScript::CollectParameters`
  (`0x00254B90`, chained after `collectParamsNative` in `vcs_overrides.cpp`) so `0x020B ROTATE_OBJECT` (`ra = 0x0030DB54`,
  `ScriptParams[2]`) and `0x020C SLIDE_OBJECT` (`ra = 0x0030E348`, `ScriptParams[4..6]`) scale speeds by `step / ps2step`
  when `step < ps2step` (covers `SHOPMON` in MAIN + 14 slide / 3 rotate mission calls).
- **Per frame but looks only** (not changed): text grow / scroll animations (CRASH, SRANGE),
  camera smoothing in LAN_B6, particle bursts, the shared camera-shake helper (0.63 / 0.7 /
  0.67 in many missions), debug tools in the main script (near clip, animation viewer). Minor: LAN_C3 counts frames
  while a spawn point is blocked (its fallback comes sooner).
- **The fix** (vcs_script_timing.cpp): the handlers of 0004/0005/0035/0036 (copy, 0x3B11D8), 0007 (0x3B1248), 0008/002A
  (0x3B12C0), 0009/002B (0x3B1338), 000A/002C (0x3B13B0), 000C/002E (0x3B14A0) are wrapped; ProcessOneCommand
  (FUN_002560d8) has moved the IP past the opcode and calls them through the table with the script in a0. At a listed
  instruction (mission offset = IP - 2 - `*(0x4CD3D8)`, checked against its decoded opcode and operands) the wrapper
  does the instruction with the operand scaled by ms_fTimeStep / (50/30), clamped to 0..2 (integers keep the fraction
  for the next pass), moves the IP on and returns 0, as the handler would. Only when the frame is not the PS2's
  (independent timing, or original timing at 60); original timing at 30 runs the game's handlers. Measured at 1/144:
  floor 0.4496 a second, heat 29.5. `tools/framerate_audit.py` scenario `heat` and `--sites` (every listed instruction
  found in its mission as the game decodes it).
- The mission is read to ScriptSpace + `*(0x4CD3D8)` (an IP; 0x3CAE3, right after the main section) by
  LOAD_AND_LAUNCH_MISSION_INTERNAL (0x3B2208), which starts it there; mission-relative labels resolve against it.

### 11g. The end: Last Stand and the credits (2026-10-29)

The user's report: in Last Stand, once Vic reaches the roof and the final cutscene has played, the game goes to a loading
screen and never comes out. Read from the disassembly (IPs below are MAIN.SCM IPs as the disassembler prints them; a
mission's runtime IP is 0x3CAE3 + (IP - its start)) and reproduced with the rig.

- **Last Stand** is mission 100, `DIA_C5` (text `DIA_C05`; starts at IP 0x1C291E). Local 0 is its state, 1..12, run by
  a dispatch at 0x1C6202 (one GOSUB per state): 11 (0x1C945C) the roof scene with Martinez and Mendez (`SDAC5EA`..`EK`,
  scripted, camera by `SET_FIXED_CAMERA_POSITION`), 12 (0x1C9DF1) the fight, which ends 2.5 s after both `$G16CA` /
  `$G16CB` are dead with state 0 -> the pass at 0x1CA12A: pickups removed, both deleted, `CALL 0x24137 (55)` - the main
  script's mission-cutscene helper, whose table entry 55 is cutscene `DIA_C5` (audio `\AUDIO\CUTSCENE\DIAC5B.VB`, Lance
  arriving on the roof, `MDAC501`..`522`, about 95 s) - then the mission-passed subroutine `0x2FB30 ("DIA_C05", 5000)`
  and the cleanup. The helper waits in **0x22F5E..0x22F97** (`HAS_CUTSCENE_LOADED`, `START_CUTSCENE`,
  `HAS_CUTSCENE_FINISHED`, `CLEAR_CUTSCENE`); only the pass path calls it. The cutscene ends with the screen faded out.
- **The credits** are the main-script subroutine **0x24DC3** (CALLed; locals 0..22, its callees' frames up to local
  42): `$G2AC` (on a mission) = 1, the clock to 21:00, the player hidden and frozen at (269.5, -1158.7, 10.9),
  widescreen, no HUD, ped and car density x10, `WAIT 2000`, `PLAY_END_OF_GAME_TUNE`, `START_CREDITS`, a loop of
  camera GOSUBs over traffic until `ARE_CREDITS_FINISHED` (several minutes), then everything back, the player at
  (-948.0, 1336.7, 10.1) below the Mendez building, `DO_FADE 1000 1` - the only fade in after the cutscene.
- **Who calls them**: after every mission `storysc` (0x2FC69) runs `0x2F9C9`, the story's chapter step: chapter `$G82`
  0 / 1 advance when their flags are set, and for chapter 2 with `$G296` (credits seen) 0 and the chapter flags `$G1B
  $G16 $G1A $G1D $G19` all 1 it waits 5 s (`WAIT 5000`), CALLs the credits, then sets `$G296` and `$G104` and calls
  four more story subroutines. The flags are set only by the story's own progression (0x2AA16..0x2AA52,
  0x39A70..0x39C9F). Nothing else references 0x24DC3 (a search of MAIN.SCM's bytes for the label found that one CALL).
- **The "loading screen"**: with Last Stand played out of story order - the trainer's mission launcher, the user's
  newest save being `LOU_A3` - the check fails, nothing fades in, and the game keeps running behind the faded screen
  (clock, scripts, the world: `storysc` back in its idle loop at 0x2FCD2). Each frame it draws only the copy of FBP
  140 into FBP 0, a black full-screen quad and the text **"Loading..."** (key `LOADIN2`, the frontend's string next to
  `WRONGCD` / `NOCD` / `CDERROR`) at the top right - an F12 dump of the stuck frame; the LoadingScreen function
  (FUN_0021E170) and the menu draw are not called. So it is the game's own picture, which the original would show the
  same way. With the flags set (rig `poke` of the globals) the same run rolls the credits and ends at the building.
- The fix is in the trainer (docs/TRAINER.md): a Last Stand it launched that passes (its script seen in 0x22F5E..
  0x22F97) and ends without the story's condition gets the credits 5.5 s after the end: a script `credits` started at
  0x24DC3 whose RETURN lands on the main script's TERMINATE_THIS_SCRIPT at 0x16E90 (11b); story globals are left as
  they are. `tools/finale_check.py` plays the end both ways (`--story`).
- How it was found: the mission's state from its slot (rig `peek`; the scripts list showed it waiting in 0x22F8E for
  the cutscene's 95 s), the frames still advancing and `CTimer`'s ms moving (not a hang), the active scripts after the
  end (no credits script), the main script's references to `START_CREDITS`, the raw label search, the LoadingScreen /
  menu hooks traced (not called), and the F12 draw log.

### 11h. Purple Haze stuck on "Loading..." above 30 fps (2026-11-10, GitHub issue 41)

The report: in GON_C3 "Purple Haze" (mission 94) the game stays on "Loading..." after the van reaches the meeting place
and the cutscene starts - at 60 fps, not at 30. Reproduced with the rig (`tools/haze_check.py`): every run with original
timing at 60 fps; independent timing at 60 / 144 fps got through, by luck (below).

- **The mission**: its state is `$G1504`, one GOSUB per state from the loop at 0x19D199 (IPs as the disassembler prints
  them; mission start 0x199CF6): 10 set-up, 15 go to the lock-up (`$G159D $G15A0 $G15A3`, the garage opens under a fixed
  camera), 20 get into the van `$G1513`, 40 drive it to the meeting place (`$G159B $G159E $G15A1`), **50 the cutscene
  there** (0x19DBF0), 60 on foot to the phone (`$G159C $G159F $G15A2`; Vic has come to in the haze), 70 the call, 74 /
  78 / 80 the bikers, 90 the van back to the lock-up, 300 the end, 320 failed, 330 over. All its cutscenes are
  scripted (fixed cameras, `CALL 35033 / 35064 <ms>` = fade out / in and wait - main script 0x88D9 / 0x88F8 -,
  `CALL 35126 <ms>` = wait, true when skipped).
- **State 50**: fade out, models; the truck `$G151E` (model 216) is created 60 m up the street, the van put on the
  marker, fade in; `SET_CAR_FORWARD_SPEED truck 25`, `SET_CAR_RAM_CAR truck van`, 0.8 s, two camera cuts, a line
  (`CALL -7834 50`); **fade out 500 ms** (0x19DE87); the two thugs `$G1602` / `$G1603` (model 22) are created at
  (301.8, -652.9) and (304.1, -653.2) (0x19DE98, +0x41A2); `WAIT 500`; only then (0x19DF14 .. 0x19DF57, +0x4229) the truck
  is parked - ground height, `SET_CAR_COORDINATES truck $G15AB $G15AC $G15AD` (296.2, -673.6), heading 177.7, status 3,
  no mission, speed 0, frozen - and the van put at (302.4, -657.5); Vic is warped out and lies on the ground; `CALL
  -7479 402` loads the next lines; `WAIT 600`; fade in; the thugs talk and drive off.
- **What differs with the frame's length** (rig `trace` of both vehicles every frame; time from the truck's start):
  at 2.74 s the truck (14.9 m/s) hits the van. **At 30 fps** one frame takes the truck to 8.7 m/s and the van to 8.9,
  the van's heading turns 9 degrees one way over the next 0.7 s, and the two slow down together to a stop by 3.5 s,
  the truck at (308.0, -643.9) behind the van. **At 60 fps** (either timing) the hit takes two frames (14.9 -> 11.0 ->
  9.1; the van 6.5 -> 8.0), the van turns 18 degrees *the other way* and stops within 0.4 s, and the truck, its heading
  knocked 9 degrees aside, rolls on past the van at 8 - 9 m/s: at 3.5 s, when the thugs are created, it is 8 m from the
  first thug and heading for him, and 0.4 s later its nose is on him. With original timing at 60 he died every time
  (health 0, state 0x39 / 0x3A); with independent timing at 60 he was knocked down (health 64, state 0x2D) and got up.
  The contact itself differs with how far the truck gets into the van in one step (0.5 m at 30 fps, 0.25 m at 60) -
  the engine's collision response, not a constant to patch; **open** (section 13).
- **Why a dead thug stops the mission**: mission audio goes through five slots of the main script, `$G606[5]` (1 free,
  2 loading, 4 loaded, 8 playing, +32 locked, +64 cancel; the line's name in `$G60B[]`, its text in `$G610[]`, the
  speaker's handle in `$G615[]`), kept by the script **AUDIMON** (0xAF7F; its loop 0xAF9C .. 0xB0A6): loading ->
  loaded when `HAS_MISSION_AUDIO_LOADED`, playing -> loaded / free when finished, and **any slot whose speaker
  `IS_CHAR_DEAD` -> free** (0xB065 .. 0xB08F). A mission asks for a line with 0xAA14 (43540) and, when it wants to wait,
  calls **0xA9E1 (43489): find the line's slot, then `while (NOT IS_ANY_BIT_SET 4 $G606[slot]) WAIT 0`** (0xA9F9 ..
  0xAA0B) - the slot is looked up once. `CALL -7479 402` loads the thugs' lines this way with the first thug as the
  speaker; he is dead, AUDIMON frees the slot, and the loop waits for "loaded" on a free slot for ever. The screen was
  faded out before the thugs were created, and a faded-out screen is the game's "Loading..." (11g). The same loop held
  MAR_A1 "Shakedown" when its shopkeeper was deleted (section 12).
- **Fixed** (`src/game/vcs_script_fixes.cpp`, `VCS_SCRIPT_FIXES=0` off), two hooks on script handlers (opcode table
  0x4BEAF0: 0x048F IS_ANY_BIT_SET -> **0x100908**, 0x003E CREATE_CHAR -> **0x4120D8**; read with rig `peek`):
  - the wait loop's mask becomes 5 (the byte at IP 0xA9FC, patched when the handler meets the instruction: loaded, or
    free again). Checked in a stuck game by poking that byte: the mission went on to state 60 in 8 s - the script then
    plays the scene without the dead man's lines, as it does when a speaker dies after his line has loaded (the play /
    wait helpers 0xAAC4 / 0xAC65 find no slot and return). At every frame rate: it changes nothing unless a slot is
    freed under a waiting script, which on a PS2 is this hang.
  - Purple Haze's truck is parked before the thugs are created: when the mission reaches the first CREATE_CHAR
    (+0x41A2, its bytes and the park block's checked), a script of our own (rig `startCodeScript`, from the next frame)
    runs the park block's commands - with `SET_CAR_COORDINATES x y -100` (the command finds the ground) in place of
    `GET_GROUND_Z_FOR_3D_COORD`, which writes the height into `$G15AD`: run twice, the mission's own block found the
    next surface down and parked the truck under the street (z 1.7 for 10.7; seen in the first try). The screen is
    black then and the mission parks the truck again 0.5 s later, so nothing else changes. Only while the frame is not
    the PS2's (independent timing, or a cap other than 30): at 30 fps the truck stands behind the van by then.
- Checked: `tools/haze_check.py` (original timing, 60 fps, 16:9): state 60 reached, both thugs at health 100, the truck
  at (296.2, -673.6, 10.7) from their creation on; the same at independent 60 and 144 fps and at original 30 (no
  truck fix there); with `VCS_SCRIPT_FIXES=0` it sticks as before. The whole mission then passes (state 330, +$1000) at
  60 and 144 fps.
- How it was found: the mission's state and the scripts' IPs polled from the rig (stuck at 0xAA0B: the audio wait),
  the slots read (all free), the thugs' peds from their handles (one dead), a poll of both vehicles and both thugs
  through the cutscene at 30 and 60 fps, then the per-frame trace; MAIN.SCM's listings for the mission and AUDIMON.

## 12. Player, areas and the world

- **Player ped**: `*(0x4E4910)` = `CWorld::Players[0].m_pPed` (`FUN_00237fb0(ped)` returns `&Players[0]` for the
  player's ped). The ped object starts with its matrix: right (+0), forward (+0x10), up (+0x20), position (+0x30),
  each row with a word after it. Found by searching RAM for vectors near the camera that moved when the player
  walked (`findvec`), then the pointers to the object (`findu32`).
- **TheCamera** `0x6F44D0`: +0x30 is the camera's own position (its matrix; a few metres behind the player in normal
  play - read as "the point it follows" until the free camera showed it equal to the camera, 2026-10-30); it also holds pointers to the player ped
  (+0xE0, +0x350, +0x7F8). Its active CCam is at +0x70 (12b).
  - **+0x7F8 = pTargetEntity** (what the camera should follow: the player's vehicle while he drives, else the ped)
    and **+0xE0 = the active camera's target** (what it does follow). Getting into a car on foot moves both to the
    car. **Warped from one vehicle straight into another** (`WARP_CHAR_FROM_CAR_TO_COORD` + `WARP_CHAR_INTO_CAR` in
    one script frame: the trainer's spawn while driving) +0x7F8 moves to the new vehicle but **+0xE0 stays on the old
    one**, and the camera keeps showing the old car while the player drives off (the user's report, 2026-10-28).
    `SET_CAMERA_BEHIND_PLAYER` (0x0221) does not fix it; `RESTORE_CAMERA_JUMPCUT` (0x01CF, handler `0x287BD8` ->
    `FUN_0037C0E8(&TheCamera)` = RestoreWithJumpCut) does: it resets the script camera flags, sets +0x60 / +0x820 /
    +0x888 to 1 and +0x7F8 from the player's state, and the next frame +0xE0 follows. Found by listing TheCamera's
    words equal to the ped / vehicle pointers after each spawn (rig, `trainer spawn`).
  - **+0x888 = m_bLookingAtPlayer**: 1 in normal play on foot and driving, 0 under a script camera
    (`SET_FIXED_CAMERA_POSITION` + `POINT_CAMERA_AT_POINT`, `POINT_CAMERA_AT_CHAR`), 1 again after `RESTORE_CAMERA`
    (0x00B6). +0x840 is 1 while a script points the camera; +0x60 / +0x820 are one-frame requests (read back 0).
- **Current area** (interior): `CGame::currArea` = `0x489F7C`, set by `SET_AREA_VISIBLE` (opcode 0x02EA, handler
  `0x1e31a8`, then `FUN_003cc0d0`). 0 = outdoors. The Fort Baxter save loads with **area 2** (the barracks), so a
  teleport outside must set area 0 first (the user's guess, confirmed by reading the global). VCS has no
  SET_CHAR_AREA_VISIBLE in the opcode database.
- Teleports are clamped to the map: about x -2178..1564, y ..1926.
- **Ped teleport**: `FUN_0020b3d8(ped, CVector *pos)` (remove from the world via `FUN_0018fa50(ped, 2)`, set the
  position `FUN_00472688`, clear movement state +0x1c8 / +0x814..+0x81c / +0x150, add back `FUN_0018f8f8`); reached
  through a vtable, every caller seen goes through `0x4127d0`. `VCS_TRACE_TELEPORT=1` logs each call.
- **The safehouse script moves the player back once**: after loading the Fort Baxter save (inside the barracks
  safehouse, area 2) and teleporting away, the *next* teleport far from Fort Baxter is followed by two teleports
  done by the script `safehou` (IP 0x20E86, then 0x20EA4): to (-1648.87, -262.50, 15.94) and (-1648.87, -261.00,
  14.50) - the barracks door. Once, whatever the destination; later teleports land. Found with a write watch on the
  ped's x (`VCS_WATCH`, pc `0x47268c` inside the teleport), then `VCS_TRACE_TELEPORT`, which hooks the interpreter's
  ProcessOneCommand to name the script that was running. First mistaken for entrance markers. The rig's
  `Game.prime()` triggers it on purpose before working. The world tour's other "relocated" points are the map-edge
  clamp.
- While the ped sits in a vehicle its own matrix is not its world position (it read (-0.4, 0.0, 21.6) in a car
  parked at (-596, 600)); use the vehicle's.
- `CREATE_CAR` (0x0048, handler `0x3d03b0`): 4 parameters (model, x, y, z; z = -100 finds the ground) plus the
  handle output (e.g. 0x1201 = vehicle pool slot 0x12). Vehicle model ids used by MAIN.SCM: 171..276 (211 most).
- `SET_CHAR_COORDINATES` with z = -100 puts the player on the ground (or a roof: (-1400, 1250) landed at z 84).
- **Pools** (`CPool`: +0 entries, +4 flag bytes (bit 0x80 = free, low 7 bits = the handle's generation), +8 size;
  lookup `FUN_00471788(pool, handle)`: slot = handle >> 8, the low byte must equal the flag byte): peds `*(0x487A94)`
  (70 entries of 0xD20 bytes from 0x1D3FF80 in a game started from the Fort Baxter card), vehicles `*(0x487A98)`
  (entries 0x8C0). A script char handle 0x1006 = ped slot 0x10, generation 6. **Objects** `*(0x487AA4)`: 475 entries of
  0x220 bytes (found 2026-10-31: object positions near the ferris wheel 0x220 apart, then the pool header with 475);
  the matrix at +0, model at +0x56, move speed at +0x140 as other CPhysicals. The pointers around it: 0x487A8C (40000
  entries), 0x487A90 (5200), 0x487A9C (6858), 0x487AA8 (20), 0x487AAC (3407), 0x487AB0 (192) - not identified.
- **Ped fields for the trainer** (found 2026-10-26 by setting each value with a script command and searching the ped
  for it): +0x4E4 health (float), +0x4E8 armour (float), +0x480 the vehicle it is in (0 on foot; +0x450 / +0x484 hold
  it too), **+0x8C4 state** (1 on foot, 0x37 driving, 0x10 attacking, 0x3F going to a car's door and 0x3D getting in -
  the vehicle at +0x480 already set in both, cleared again if the entry fails; read per frame while Triangle took Vic
  into a car, 2026-11-12; +0x8A4 read 0 in these runs), +0x578 weapon slots: 10 x 0x1C
  bytes {type, state, ammo in clip, ammo total (the clip included), ...}, slot 0 unarmed, 1 melee, 2 thrown, 3
  pistols, 4 shotguns, 5 SMGs, 6 rifles, 7 heavy, 8 snipers, 9 special (camera...). Entities: +0x56 model index.
- **Vehicle** (pool entry 0x8C0 bytes): +0x30 position, +0x20 up vector (z < 0 upside down), +0x278 health (float,
  1000 new; +0x27C holds 1000 too).
- **Clock and timers**: `0x4CD148` / `0x4CD149` the clock's hours / minutes (bytes; found by setting 13:37 then 7:11
  and diffing RAM); `0x4CD104` CTimer's milliseconds - it stands still while the game is paused (the pause menu, the
  save screen; found by diffing RAM in play and in the pause menu), so it tells running frames from paused ones.
  The player's money: `0x4E49CC` (in CPlayerInfo).
- **Names**: the text (GXT) table is `*(0x48A2A0)` = {entries, count, data, size} (2553 entries); an entry is 12
  bytes {UTF-16 text pointer (absolute), char key[8]}, sorted by key (corrected 2026-11-03: one dereference, not two).
  **`CText` lookup functions** (found 2026-12-15 from `generated/ee/FUN_003fb1a8.cpp` / `FUN_003fa310.cpp` / `FUN_003fb340.cpp`):
  `FUN_003FB1A8` (`uint16_t *CText::Get(CText *this, const char *key)`) searches `this->mainKeyTable` (`$a0`) via
  `FUN_003FA310` (`CKeyArray::Search(table, key, &found)`) and, if not found and `this->bHasMissionText (+0x21)` &
  `this->bMissionTextLoaded (+0x22)` are non-zero, searches `this->missionKeyTable ($a0 + 0x10)`, returning the guest
  pointer to a NUL-terminated UTF-16LE string in `$v0`; `FUN_003FB340` is `CText::CText()`. Hooked by `src/mods/vcs_textmod.cpp`
  (Rule 2 before-only override, its texts in guest scratch `0x00070000..0x00073FFF`). Vehicle models are ids 171..280 in `CModelInfo::ms_modelInfoPtrs`
  (`*(0x486518)`); a vehicle model info's game name (its text key, e.g. `SENTINL`) is at +0x158. Zones: 56-byte
  records {name[8], min xyz, max xyz, ...} around `0x1a6e3e0`; the main districts' names are text keys (`A_PORT`
  Escobar International, `ARMYB`, `BEACH1..3`, `DOCKS`, `DTOWN`, `GOLFC`, `HAITI`, `HAVANA`, `PORNI`, `STARI`, `JUNKY`).
- **Ped fields** used below: +0x48 entity flags (64-bit; bits 4..8 = status, bit 32 = bRemoveFromWorld), +0x56 model
  index, +0x1C8 ped flags (64-bit; **bit 63 = bFadeOut**), +0x6F8 near peds (10) with the count at +0x77A, +0x8A4 /
  +0x8C4 ped state (0x37 driving, 0x39 / 0x3A dying / dead), +0x8F4 created by (1 random, 2 mission).
- **Frame functions** (found tracing ped removal, 2026-10-25): FUN_003ba8d8 = CGame::Process (scripts, then the world,
  population and cars); FUN_001933c0 = CWorld::Process (each entity's ProcessControl through its vtable; entities with
  bRemoveFromWorld go to FUN_00198408, which removes and deletes them); FUN_00210780 =
  CPed::FlagToDestroyWhenNextProcessed (sets bRemoveFromWorld, gets the ped out of a vehicle); FUN_001f4bf0 =
  CPed::ProcessControl (at 0x1f4cfc: if bFadeOut, alpha -= 8 and FlagToDestroy below 0); FUN_00430148 =
  the random-car step (CCarCtrl::GenerateRandomCars; FUN_00430290 adds one car - not peds, as this line said until
  2026-11-07; peds: FUN_002B17A8, 12d); FUN_00433008 / FUN_00433378 = CCarCtrl::RemoveDistantCars /
  PossiblyRemoveVehicle (a removed car deletes its occupants); FUN_0014ca80 = CAutomobile::ProcessControlInputs (with
  the player's controls disabled it brakes and calls FUN_00237c30, which destroys the player's off-screen random near
  peds and makes the others flee). The script command at 0x2b0b9c (FUN_002b0200) sets bFadeOut on many peds at once
  (an area clear).
- **Mission audio slots** (main script, `AUDIMON` at 0xaf7f and the subroutines 0xa81a - 0xac40 its users CALL): 5
  slots in globals 0x606 (state bits: 1 free, 2 load requested, 4 loaded, 8 playing, 0x20 locked, 0x40 play once
  loaded), 0x60B (the line's name, a script-space string offset, e.g. "MARA1CA"), 0x610, 0x615 (the speaking char's
  handle, -99 none). 0xaa14 requests a line (opcode 0x0413 / 0x0257), 0xa9b6 finds the slot of a name and waits
  (`WAIT 0`) until bit 4 is set. AUDIMON, per slot: requested and loaded (opcode 0x0258) -> 4; **if the speaker is
  "dead" (opcode 0x009F IS_CHAR_DEAD: no ped for the handle, or state 0x39 / 0x3A) the slot is freed (1)** - and a
  mission already waiting in 0xa9b6 on that slot waits forever. Opcode 0x048F tests `(a & b) != 0`, 0x048D ORs.
- **Shakedown's shop "Loading..." hang (MAR_A1, 2026-10-25)** was that wait: entering the shop (the mission's own
  interior at (-1735, 634, 150), area 2) the mission creates the shopkeeper (model 152) and two extras, requests his
  line with him as the speaker - and he had already been deleted, by his own ProcessControl taking the bFadeOut path.
  bFadeOut was clear; bit 31 of the same 64-bit word was set, and the recompiler tested the low word in `bgez`
  (docs/PS2RECOMP_PATCHES.md). Found by: the mission script sitting in 0xa9f9 - 0xaa0b (the `scripts` / `peek` rig
  commands and a rough disassembler with parameter counts taken from each opcode handler's CollectParameters /
  StoreParameters / GetPointerToScriptVariable calls), a write watch on the slot globals (2 -> 0x42 -> 4 -> 1 in one
  AUDIMON pass), the speaker's handle (G615) and its free pool slot, `VCS_TRACE_PED_REMOVE` (who flags and deletes
  peds), a watch on every ped's +0x1C8 armed at the door (`VCS_WATCH_STRIDE`, rig `watch`: no store ever set bit 63)
  and the flag word logged at the removal (bit 63 clear, bit 31 set). It hung at every frame rate and timing mode.

### 12a. The pad and its vibration (2026-10-28)

- The game reads port 0 slot 0 once per frame (`scePadRead` at 0x449488, called from FUN_002843d8 = the pad update,
  0x2848a8) in analog mode: buttons active low, then rx, ry, lx, ly. The runtime's stub asks its pad backend for the
  report; our bindings fill it (`PSPadBackend::setReader`, src/game/vcs_input.cpp).
- **Vibration** (found reading FUN_002843d8 in the generated C++): at start-up it asks for the motors
  (`scePadInfoAct(port, 0, -1)`, 0x28470c; the stub answers 2), then aligns them with `scePadSetActAlign` (0x284770)
  from a 6-byte table at 0x514958 = {0, 1, 0xFF, 0xFF, 0xFF, 0xFF} - act 0 the small motor, act 1 the large one, the
  DualShock 2's usual layout. While the pad's shake timer (`pad + 0x94`, s16, counted down each frame) runs it calls
  `scePadSetActDirect(port, 0, 0x514950)` (0x284898) with byte 0 = 0 (the small motor is never used) and byte 1 =
  `pad + 0x99` (the large motor's level 0..255); when it reaches 0, once more with both 0 (0x284870). A second caller
  is FUN_00285258 (0x285294). A grenade's explosion 2 m from Vic gives level 128 (`tools/controls_check.py`).
  The host maps the large motor to the gamepad's low-frequency rumble and the small one to the high-frequency one,
  scaled by Gamepad > Vibration.
- **The pad's stick curve** (2026-10-29, FUN_002842e8, called for the four stick bytes in FUN_002843d8; decompiled):
  v = byte - 128; |v| <= 42 is 0, past that (|v| - 42) * 127 / 85 (integer, truncated), sign kept - **a third of the
  stick's travel is dead** on top of any gamepad deadzone. The results are CPad 0 (`0x5147A8`, 0xD4 bytes per pad,
  FUN_002852a8(n)) +2 / +4 left x / y, +6 / +8 right x / y (s16); **+0x96 = DisablePlayerControls** (the right-stick
  getters FUN_00286af0 / FUN_00286b20 return 0 while it is set; FUN_00286b20 negates y when the game's own invert flag
  `0x487A58` is set). Found when mouse pitch below about half a tilt came out a third short.
- **Left-stick square deadzone on diagonal Walk & analog pad** (`willzmkv/gta-vcs-recomp#93`, `VCS_DIAG_WALK=0` disables):
  `FUN_002842e8` zeroes each axis independently when `|byte - 128| <= 42`, so radially scaling diagonal `Walk`
  (default `0.45`) or partial/shallow analog gamepad tilts sent bytes inside `±42` and froze or snapped
  `PlayerControlZelda` (`FUN_00232de8`). `vcs_input.cpp` (`stickTarget`) now maps diagonal `Walk` (`lx != 0 && ly != 0`)
  and non-key gamepad left-stick axes (`!walk`) through `rawFor`, preserving cardinal `Walk` bytes while moving
  cleanly across all diagonals.
- **scePadRead runs three times per game frame** (366 reads in 122 frames, counted with the `reads=` of `padstate`).
  vcs_input.cpp works the mouse out once per `m_FrameCounter` 0x4CD124 and repeats that report for the frame's other
  reads, so whichever read the game keeps carries it (not measured which one that is).
- **Driving buttons**, measured with a car on a straight street (575, 175): Cross accelerates (forward speed 0.28 after
  2 s), R1 is the handbrake (0.12 to 0 in 0.7 s; coasting 0.28 to 0.20), Square brakes, then reverses. Vehicle +0x140
  is its velocity (units per 1/50 s), +0x10 its forward vector.
- **The radio** (2026-11-10, GitHub issue 90; the injected gamepad, `VCS_MUSIC_LOG=1` for the streams the game opens,
  and a diff of the vehicle's bytes around a station change): **L1 is the only station button** - the game's own help
  says so ("You can change the radio station you're tuned in to with L1") - and it only steps forwards; the D-pad does
  nothing in a car. The station is the vehicle's **+0x2BA** (u8): 0..8 the nine stations (music streams 0..8), 9 off
  (stream 9, the one that plays on foot), then 0 again. Each L1 clicks and is counted (`0x48613C` in `FUN_00189AD0`, gated by vehicle check `FUN_0018BA10` / `FUN_0018BAB8`, setting countdown timer `0x4E4810 = 0x19` = 25 frames; applied by `FUN_0018B8D8`); **30 frames after the last
  press** the count is added to the vehicle's station and the radio retunes (the name, then the stream within 2 s; the
  byte still read the old station right after the press and the new one 0.7 s later). Writing the byte alone changes
  nothing that is heard (8 kept playing with 7 written) until the next retune, which starts from the written value:
  7 -> 5 written, then L1, gave 6. While stream 0x21 plays (an announcement about 15 s after getting into a car in the
  test save, 20 - 25 s long) L1 is ignored and the presses are dropped; afterwards the vehicle's station resumes.
  `vcs_input.cpp` puts the mouse wheel on this while driving: a notch down is L1, a notch up writes the station two
  back and presses L1 (one forward from there); when the station is still where it was put 40 frames after the last
  press the presses were not taken and the old station is written back.

### 12b. The camera and the mouse (2026-10-29)

- **TheCamera `0x6F44D0` + 0x70 is the active CCam** (Cams[0]; Cams[1] / [2] at +0x2E0 / +0x550, 0x270 apart; still
  [0] after a lock-on and after getting out of a car). Fields (relative to the CCam): **+0 mode** (4 follow ped on
  foot, 11 locked on with R1 - with fists too -, 18 behind a vehicle; VC's numbering), +0x10 front, **+0x78 alpha
  (pitch; negative looks down, about -1.48 .. 0.79)**, **+0x7C beta (heading, 0..2 pi; the stick to the right makes it
  fall; it is the angle from +x of the target-to-camera direction: 270 deg behind a car heading north, where GTA's
  heading - 0 = +y, counter-clockwise - reads 0; the F3 panel shows the heading from Front instead)**, +0x130 / +0x140
  pitch / heading speeds, +0x134 FOV (70), +0x1A0 the target point, **+0x220 / +0x230 the
  source points** (where the camera stands). Found by diffing TheCamera while the right stick turned it, poking each
  candidate, then a write watch on alpha / beta (`watch`): the writer is **FUN_0029dab0 = the follow-ped camera**
  (decompiled with `tools/eedecomp.py`).
- How FUN_0029dab0 turns (k = pow(0.8, step), 0.8 from the table at `0x487B30` + 0x3C per outdoor / interior): the
  heading's speed = k x the last speed + (1 - k) x (the stick's term |x| x 4.9e-5 x 0.000893 x FOV + a pull toward
  where the camera stands + the swing behind a walking player), capped at 0.1 a step; beta += speed x step. The source
  points are put back around the target from beta and the pitch at the end of each update. Pitch: the speed = k x the
  stick's term (|y| x 4.9e-5 x 0.000536 x FOV, y > 0 looks up) + (1 - k) x the last one, and it **moves the source
  points**, and alpha only
  eases toward the pitch the camera stands at (limits from the table: 0.785 up, 1.4835 down). So a heading written
  alone is pulled back (by ~0.1 a frame for many frames) unless the source points turn with it, and an alpha written
  alone is undone in a few frames; the stick's pitch speed integrates exactly (the smoothing sums to 1). The stick's
  top speeds: heading 0.05, pitch 0.03 radians a step (2.5 / 1.5 rad/s). The pull and the swing are a per-frame turn
  divided by `max(step, 1.0)`, too slow above 50 fps until patched (2026-10-31, section 4: the follow cameras).
- The follow camera ignores the stick while `0x488EB4` is set (FUN_002a2e30) and while CPad +0x96 is set; under a
  script camera TheCamera + 0x888 is 0 (section 12).
- **Mouse look** (src/game/vcs_input.cpp, Keyboard > Mouse camera): on foot (mode 4, no script camera, controls on, not
  paused: the pause menu leaves the mode at 4, `m_UserPause` 0x4CD2AC / `m_CodePause` 0x4CD11C are bytes) the
  pad read adds the mouse's turn to beta and turns +0x220 / +0x230 about the player by the same angle (exact: 300
  counts in 30 moves -> -0.750 rad, 400 counts a radian), and does the same for the pitch: alpha += the tilt, and
  +0x220 / +0x230 turned up / down by it about the target point +0x1A0 (90 counts -> +0.225 rad; 120 counts -> +0.3
  two frames later, and it stays). The camera behind a vehicle is turned directly too (below); other cameras (the
  other vehicle cameras, lock-on) get the mouse's speed as the right stick,
  past the dead third. Checked by `tools/controls_check.py` (the `mouse dx dy` control command moves the mouse in
  hidden runs).
- **Why up / down was slower than left / right** (2026-10-31, FUN_0029dab0 decompiled again; until then the mouse's
  pitch went through the stick): the stick's pitch speed (+0x130 = 0.8^step x the stick's term + the rest x the last
  one: hardly smoothed) does not move alpha. It moves the pitch the source points are placed at (the camera's stand
  pitch = asin(Front.z) from +0x220 minus 0.15, table +8, plus the zoom's offset), and alpha eases toward that stand
  pitch, clamped to the limits: `alpha += clamp((1 - 0.8^step) x (stand - alpha), +-0.1 x step)` (table +0x14 / +0x18;
  indoors 0.9: twice as slow). The heading's speed (+0x140) is smoothed instead (0.8^step x the last), then added to
  beta directly. So on the pad the pitch is 0.6 x the heading's top speed (0.000536 / 0.000893: the game's own design,
  kept) with one ~90 ms lag on each axis; the mouse's pitch through the stick was capped at 1.5 rad/s and eased (the
  heading had neither). The follow camera's table at `0x487B30` (outdoors; +0x3C indoors, picked by `0x489F7C` being
  neither 0 nor 4), read from the ELF: +0 0.6 (target height), +4 2, +8 0.15 (pitch offset), +0xC 2, +0x10 4, +0x14 0.8
  (alpha ease), +0x18 0.1 (its cap a step), +0x1C 0.5, +0x20 0.8 (the speeds' smoothing), +0x24 0.1 (the speeds' cap),
  +0x28 0.1, +0x2C 0.02, +0x30 1, **+0x34 0.7854 up / +0x38 1.4835 down** (indoors 0.7854 both).
- **The camera behind a vehicle** (2026-11-03, FUN_0029FAF0 decompiled with `tools/eedecomp.py` for the mouse; modes 18
  and 22, a0 the CCam, a1 the point it looks at; CCam +0x70 the vehicle). It is a camera on a string: at the start it
  measures its heading and pitch from Front = the point looked at - **+0x220** (where it stood, placed from beta and the
  pitch at the end of the last update), so a vehicle moving across the view drags it after itself. Then it turns that
  heading toward the direction the vehicle moves (its move speed +0x140 past 0.02 units a step; its nose for a boat,
  type +0x354 == 4) by a share `min(|the move speed across the view| x row +0x28 x step, 1)` of the gap, capped at
  **row +0x2C x step** (`0x487C14` + class x 0x3C), makes that a speed with `/ max(step, 1)` (0x2A0790, patched in
  section 4), adds the stick's term (|x| x x x 4.9e-5 x 0.000893 x FOV x row +0x30, only while **CCam +0x74 == 3**), caps
  it at row +0x24 and smooths it into +0x140 (pow(row +0x20, step)); beta += +0x140 x step. A change of beta or alpha
  below a small step is snapped back to the last update's (`0x487E8C` / `0x487E88`). The pitch is measured the same
  way from +0x220 and kept between row +0x38 below and a limit from the vehicle's size (else row +0x34) above; alpha eases toward it.
  At the end the source points are rebuilt from beta and that pitch, then the line of sight pushes Source (+0x20) in.
  The rows: `0x487BE8` + class x 0x3C, 9 classes picked from the model and the vehicle
  type (bikes, boats, ...); FUN_0029FAF0 is the only reader (a search of the generated code for the base's low half).
  So the stick turns it at the stick's top speed while the vehicle's motion pulls it back: the mouse through the stick
  was slow and fought the car (the user's report). **The mouse there** (src/game/vcs_carcam.cpp): a hook before
  FUN_0029FAF0 moves the source points by the vehicle's displacement since the last update (no drag), sets row +0x2C
  to 0 for every class (no pull), zeroes the speeds and turns beta, alpha, their last values and the source points
  about the point looked at by the mouse's angle: measured, the heading is exactly where the mouse put it (400 counts
  -1.000 rad) and stays there, at 30 / 60 / 144 fps, standing or driving. After Car camera return (1.5 s) without the
  mouse the hook eases beta toward behind the vehicle (the same rule the game uses: opposite its motion, else its nose)
  and the pitch back to before (1 - e^(-t / 0.6 s) of what is left, at most 2 rad/s), still with no drag or pull so it
  is as slow driving as standing, then gives the rows back; the game's camera carries on from there. The look-behind
  button (`0x6F4D4C`), CCam +0x74 != 3, a frame without this camera and the right stick (gamepad or camera keys) end it
  at once. The stick could not turn it while held or returning: its term goes through +0x140, zeroed there every
  update and smoothed from 0 (about a fifth of its speed), and steps below `0x487E94` are snapped back (the user's
  report: the gamepad did nothing until the camera was back behind the car). **BMX follow camera** (`#166`, 2026-11-24,
  `src/game/vcs_carcam.cpp`): `CBmx::CBmx` (`0x24ebc8`) calls `CBike::CBike` (`veh + 0x354 == 6`) and overwrites
  `+0x354 = 8`, which `FUN_0029FAF0` omitted alongside `type == 6` / Quad (`230`), dropping `BMX` into car `row[0]`
  (`1.3*colMaxZ - 0.40` instead of bike `row[2]` `1.1*colMaxZ - 0.10`), skipping bike speed FOV (`0x29ff78`), and
  reading `+0x7FC` instead of `+0x668` wheel contacts (`0x2a0840`, `0x2a1268`). `followCar` swaps `+0x354` `8 -> 6` and
  floors `CColModel +0x28` (`0.538 m` / `0.685 m`) to `0.71f` across the call (restored right after), raising `BMX`
  from `+0.300 / +0.801 m` to motorcycle-level `+0.681 / +1.30..+1.33 m` (`VCS_BMX_CAM=0` disables for A/B).
- **On foot: the stick, the camera on its string, walls** (2026-11-11; found for a mouse camera of its own on
  foot, which was built and taken out again the same day - the last point, and DECISIONS.md. By reading the decompile
  of FUN_0029dab0 again - `build/analysis/decomp/followped.c` - and the disassembly listing for the callers of the
  pad's stick getters and the readers of `0x6F4CB8`, then measured in hidden runs with the rig's `trace`).
  - **How the stick becomes his heading.** The player's control **FUN_00232DE8** (called from CPlayerPed::
    ProcessControl **FUN_00230640**, a0 the ped, at 0x231494 / 0x231550 / 0x2315A8 / 0x2315C0) reads the left stick
    through FUN_00285690 (x) and FUN_002857E8 (y) and sets **ped +0x8E4 (the heading he turns to; +0x8E0 the current
    one) = LimitRadianAngle(atan2(-x, -y) - `*(float *)0x6F4CB8`)** (the load at 0x232E34, atan2 at 0x232F3C).
    **`0x6F4CB8` = TheCamera +0x7E8 is the camera's heading** (VC's `Orientation`): written by FUN_0037B2C8 (called
    by CCamera::Process at 0x37ADC0, after the CCam's update) as atan2 of the frame camera's forward, then + pi by
    CCamera::Process for a look behind (0x37B1B4 / 0x37B284). Its other readers: the fight control FUN_00233728
    (0x2337CC), CPed::ProcessControl FUN_001F4BF0 (0x1F7760 / 0x1F7944), FUN_002339D0 (0x233A00; reached only with
    `0x488EB4` set), and three that place things around the camera: FUN_0018CD88 (0x18CD98), FUN_003E4270 /
    FUN_003E4528 (0x3E4430 / 0x3E46D8), FUN_0036AFD0 (0x36B118). The order in CGame::Process (FUN_003BA8D8): the pad
    0x3BA93C, FUN_003E3720 0x3BAAB8, FUN_0018CD88 0x3BAB98, **CWorld::Process 0x3BABD0** (the player's control, with
    the heading the last frame's camera left), **FUN_0036AFD0 0x3BABF4**, **CCamera::Process 0x3BAC38**. So the mouse
    steers him: whatever turns the camera turns the stick's meaning. The stick's size: `sqrt(x^2 + y^2) / 60`, a walk
    below 1, a run from 2 (120 units) - read in the listing (FUN_00231C20), not measured: a diagonal is no faster.
  - **The game's own turn behind a walking player** (followped.c 396-435): a share `min(his speed x table +0x28 x
    step, 1)` of the gap between the camera's heading and behind his nose, capped at **table +0x2C x step**
    (`0x487B5C` outdoors, `0x487B98` indoors; 0.02: 1 rad/s), none when the gap is over 2.967 (170 degrees: running at
    the camera leaves it in front of him). `0x487E10` set makes it a fixed turn instead (x `0x487E64` / `0x487E68`):
    **L1** (FUN_00286630 = CPad +0xA: "camera behind him", which also levels the pitch) and a shot from the hip with
    some guns (x 2.5; seen with the AK, type 28: the camera 1 rad off came behind him while he fired; not with the
    Micro SMG, 24, or the pistol, 19) latch it until he moves or the camera is there. All of it goes through the one cap, so
    0 there switches every automatic turn off (the table has no other reader). Not through the table: while he runs
    at a camera more than 90 degrees off, the pitch is eased toward a limit that shrinks to 0.349 rad with the camera
    right in front (453-469).
  - **Walls, and why the mouse's camera stopped at a building** (the user's report; fixed, the end of this point).
    The update first asks whether
    the camera stick is in use: CPad +6 / +8 (the right stick) or +0xA (L1) non-zero. **Stick at rest** and
    `0x487E58` 0: five lines (FUN_001908C0, buildings only) from beside the player - 0.3 behind the point looked at,
    0.17 apart across the view - to the camera's Source; while he moves, each blocked one adds `(i - 2) x 0.03` to
    **`0x487E54`**, which is added to beta every frame and falls by 5% a frame (the camera turns away from a wall he
    walks along; per frame, not per time step). **The line of sight that pulls Source in toward him (followped.c
    635) runs only when the stick is in use, when all five lines are blocked, or while `0x487E58` > 0** - the game
    sets it to 2 after a pull-in and counts it down, so a pulled-in camera stays pulled in. A mouse turn is none of
    these: Source is put at the full distance inside the wall, and FUN_002A4EC8 - the near plane's fit, as read in
    the listing: a sphere at Source + Front x near against the world, pushed out up to four times, the near clip
    shrunk to 0.15, else **the last good position kept** (CCam +0x90, `0x487E14` set) - leaves the camera where it
    last fitted. Measured at the Fort Baxter barracks door (-1648.87, -261.0; a wall behind him: the stick's camera
    is pulled in from 4.5 m to 2.3-3.4 m between 240 and 300 degrees): standing, 400 counts of mouse toward the wall
    turned beta the whole radian
    (3.690 -> 4.690) while the camera stood still from 3.945 on, 0.744 rad behind its heading, at 4.41 m; `0x487E54`
    stayed 0 (a standing ped's move speed is exactly 0) and `0x487E58` 0. The other calls of the update change
    neither beta nor the source points: FUN_002A4D38 (the pull-in's offset from the wall: tan(FOV / 2) x near x
    1.15), FUN_002A5590 (Source kept 0.5 above water), FUN_0029F960 (a ped the camera is inside), read in the
    listing. Nothing outside FUN_0029DAB0 reads `0x487E54` / `0x487E58` / `0x487E10`. **The fix** (2026-11-11,
    src/game/vcs_input.cpp, where the mouse turns the camera at the pad read): while the mouse turns the on-foot
    camera, and for 300 ms of game time after its last turn, `0x487E58` is set to 1 when it is 0 - before the
    camera's update of the same frame, which then takes the stick's path: no five lines, the pull-in. The 300 ms
    are for a slow hand: frames without a mouse count between frames with one would otherwise be the game's own turn
    away from a wall he walks along. Measured at the same wall at 30 / 60 / 144 fps, 400 counts toward it at 10 a
    frame, 2 a frame and 1 every third frame: the camera 0.001 rad from its heading, pulled in to 3.19 m, and still
    there 2 s later (the game keeps a pulled-in camera pulled in). `VCS_FOOT_WALL=0`: 0.744 rad behind its heading
    at 4.41 m, as before. Check: `tools/controls_check.py` ("at a wall the camera follows the mouse and is pulled
    in"; the stick's camera at the same wall is its reference).
  - **The update starts afresh** (beta from his heading, the source points rebuilt) while CCam +0xAC (its first
    update), `0x6F4528` (TheCamera +0x58: "behind him") or `0x6F4D28` (+0x858: "in front of him") is set; all three
    are 32-bit. After a teleport from far away it also starts at its lowest pitch (-1.483, above him looking down:
    0.39 m from him across the ground); L1 puts it level behind him (-0.056).
  - **A camera on a string, and why a sideways runner circles.** The update measures its heading and pitch from
    where the camera stood (the source points, placed around him at the end of the last update) to where he is now,
    and eases beta toward that. So when he moves across the view the camera pivots after him at his speed over its
    distance - a run's 4.5-5 m/s at 4.5 m - and since the stick follows the camera he runs a circle about it:
    measured with the gamepad's stick held to the right, 2.7-2.8 rad in 2 s (1.4 rad/s) at 30 / 60 / 144 fps. The
    capped turn above adds little to that. Source points moved along with him each frame (and the cap at 0, the speed
    +0x140 cleared) take the string away: the heading then stays where it is, to 0.000.
  - **Tried and taken out the same day** (the user's decision; three commits, 6948b7a / 993d670 / ea5628e, and their
    revert): a module that was the camera's heading on foot for the keyboard and mouse, by a pre-hook on FUN_0029DAB0.
    What it showed about the game: (1) **`0x487E58` set to 1 before the update gives the mouse's turn the stick's
    path** - no five lines, the pull-in: at the barracks door the camera then stood 0.001 rad from its heading,
    pulled in to 3.2 of 4.5 m, where it had stood 0.744 rad behind it (this part came back on its own: the fix
    above). (2) The cap at 0 in both table rows, the
    source points moved with him and the speeds +0x140 / +0x130 cleared before every update hold the heading exactly
    where it is put (as behind a vehicle); `0x487E60` / `0x487E5C` are the last update's beta / alpha, and a change
    under 0.0001 from them is undone. (3) **Replacing `0x6F4CB8` before FUN_00230640 and putting the camera's own
    back before FUN_0036AFD0 gives his control any heading for the stick** without touching the pad report: his
    heading held to +0.000 through a radian of camera turn. It falls as beta rises (4.713 - beta with the camera
    behind him). (4) `0x487E10` set means the game is turning the camera behind him itself (L1; the AK fired from the
    hip); with the cap at 0 that turn does nothing. (5) Three ways to use these were played and none kept: the keys
    keeping one direction through every turn of the camera (the mouse then did not steer: "disconnected"), the keys
    following a camera that held still and then turned slowly, and the camera coming round behind where he travels
    with the keys keeping their heading through that turn only. **2026-11-23 (`src/game/vcs_footcam.cpp`):** Kept the
    clean GTA PC movement model only (`mouse.camera_only` removed after playtesting showed locked world-heading WASD felt
    disconnected): `CCam::FollowPed` (`0x0029DAB0`) suppresses PS2 auto-swing (`kSwingCap = 0`) and translates camera source
    points (`+0x220/+0x230`) so `A`/`D`/`S` strafing holds camera angle while idle 360° orbit and `W` camera steering work
    natively; `VCS_FOOTCAM=0` restores PS2 auto-swing for A/B comparison.
- **The camera update** (2026-10-30, for the trainer's free camera; FUN_00378dd8 decompiled with `tools/eedecomp.py`):
  FUN_00378dd8 = CCamera::Process. At `0x378FC0` it calls **FUN_00294540 = CCam::Process** on the active CCam
  (`TheCamera + 0x70 + ActiveCam x 0x270`, ActiveCam = byte `TheCamera + 0x50`; the only caller), then
  **FUN_002A2ED0** (CCam::ProcessSpecialHeightRoutines: lifts the follow camera for peds near the player in modes 4,
  0x1E, 0x24) on the same CCam. CCam::Process switches on `mode - 1` (0..0x37) through the jump table at `0x4B1870`
  (`jr` at 0x2949E8); mode 4's case calls FUN_0029dab0. After them CCamera::Process builds the frame's camera from
  the CCam's **+0x20 Source**, **+0x10 Front**, **+0x60 Up** and **+0x134 FOV** (and +0x1A0, the target point, when
  `TheCamera + 0x890` is set: front = target - source), blending with the previous camera while `TheCamera + 0x8D0`
  (a byte) marks a transition. Writing those four after CCam::Process (in place of FUN_002A2ED0) moves everything: TheCamera +0x30,
  the frustum planes, culling, LODs and the world streaming (the city streamed in at full detail 640 m from the
  player), the sound listener. Found by tracing the call (generated code), reading the decompile for the fields the
  matrix is built from, then the free camera: its position appeared at TheCamera +0x30 / +0x90 / +0x250 / +0x810 /
  +0x960 / +0xA50 the next frame.
- **A cutscene waits on its camera** (2026-10-30): Soldier (JER_A1) launched with the free camera replacing
  CCam::Process sat on "Loading..." for good - the mission script at `0x22F8E` (main script: the cutscene's wait,
  inside 0x22F5E..0x22F97) and the camera in mode 17 at 240 s, where the same launch without it left the cutscene
  ~175 s in (mode 15 for its first ~35 s, then 17; on foot, mode 4, at ~190 s). With the update left running and the
  free camera written after it, the cutscene ends on time. So the cutscene's end is driven by the camera's own update
  (as in VC, where CCutsceneMgr::HasCutsceneFinished asks TheCamera for its position along the cutscene's spline).
  Found by comparing the two runs' active scripts and camera mode every 5 s.
- Teleported to (575, 175) the camera ends up at its lowest pitch (-1.483, straight down) - the game's own doing (the
  same with `VCS_INPUT_MAP=0`).

### 12c. Aiming: lock-on, the game's free aim, shots, scopes (2026-10-31)

Found for free aim with the mouse (src/game/vcs_aim.cpp), by decompiling (`tools/eedecomp.py`; the files in
`build/analysis/decomp/aim_cams.c`, `weapon_fire2.c`) and by watching the player ped while holding R1 / tapping L3 in a
hidden run (rig `peek` / `poke`, snapshots diffed).

- **The game has a free aim** (its help text `H_GUN03`; `C?FREE1` = L3, `C?FREE2` = the left stick): R1 held, then L3
  (R1 and L3 in the same pad report work too, from nothing). It is **a lock-on to an invisible dummy object**: the
  player's **+0x820 (the lock-on target)** becomes an entry of the object pool (`*(0x487AA4)`, model 671, `+0x48 & 0xE`
  = 8: an object; a ped is 6), first placed 30 m ahead of Vic, and **+0xC90** holds the same point. The left stick moves
  the dummy (Vic stands still), the right stick and the mouse do nothing, and the camera is the lock-on camera (mode 11,
  FUN_0029c280) centred on it. **The white circle with a dot** drawn on the dummy is the game's free-aim reticle:
  the HUD dictionary's texture **`sitem16`** (VC's M16 sight name), 64 x 64, 4-bit linear indices (the low nibble the
  left pixel) followed by its 16-colour CLUT (white, alpha 0x00-0x80). **0x6EDD94** holds its texture record (+0 the
  raster, whose +8 points at the pixels; +0x10 the name). Found 2026-11-12 from a RAM dump in free aim: the texture
  dump's 16 colours searched as a CLUT (0x11D9B60), the pixels right before it decoded against the dump (0
  mismatches low nibble first), the word pointing at the record. Rewriting the pixels and CLUT changes the reticle at
  once (the game uploads it each time it draws; vcs_aim.cpp's Dot).
- **Free-aim flag: bit 51 of the player's 64-bit flags at +0xCC8** (bit 19 of the word at +0xCCC; found by diffing the
  ped locked on a ped against in free aim: the only flag that differs). Bit 48 (+0xCCC bit 16) is set by any lock-on.
  Who reads bit 51: the lock-on camera (with it set there is no pitch limit and no crosshair offset: the target is
  centred), FireInstantHit (no random spread with it set, below), the HUD (circle with it, the lock-on triangles
  without), and the ped's control code (the left stick moves the dummy with it, Vic without it).
- **Cleared, the dummy stays the target** - the game then treats it as a lock-on to an object: Vic walks / strafes as he
  does locked on with that weapon (a pistol strafes: 3.3 m in a second with D), facing it, and moving the object moves
  the aim (the camera follows). **The lock drops when the dummy is over ~30 m from Vic** (25 m held, 40 m dropped:
  the weapons' lock-on range); behind a wall or behind Vic it holds.
- **Sprinting (Cross held) the game never enters free aim**: R1 + L3 leave +0x820 at 0 and the follow camera (mode 4)
  stays, for as long as he sprints; walking or running without Cross it locks the frame after. Found 2026-11-14 at
  144 fps from a per-frame log of the pad read (camera mode, beta, the aim's state) with a steady mouse: vcs_aim.cpp
  had taken the camera from the first R1, so the mouse turned nothing while it tried (20 frames) and the camera only
  turned in the 8 frames between tries - the user's "incredibly choppy" turn with the right button held while running.
  The mouse now turns the follow camera until the lock is there, and the aim starts where that camera looks.
- Lock-on camera (FUN_0029c280, modes 11 and 28): with a target it turns alpha (+0x78) / beta (+0x7C) toward the
  target's direction from Vic at most `0.1 x time step` a frame (1000 on its first frame, CCam +0xAC set); with no
  target (+0x820 = 0) the right stick turns it like the follow camera. Alpha (pitch) follows the target's elevation
  from about Vic's head. Front = (-cos beta cos alpha, -sin beta cos alpha, sin alpha): beta is the follow camera's
  convention (12b). `TheCamera + 0x950 / 0x954` = 0.53 / 0.47: the third-person crosshair's place on screen (VC's
  m_f3rdPersonCHairMultX / Y), used to offset the lock-on view for guns.
- **Blend or cut**: CCamera::CamControl (FUN_00372450) decides each mode change. **FUN_001F1698(ped) = the ped's weapon
  lets him move while aiming** (`FUN_00407120(type)` byte 0, bit 7): going from the lock-on camera (11, or 28) back to
  the follow camera (4) it is asked (call at 0x375B3C, return 0x375B44); 0 - a gun that stands Vic still (types 20 Equalizer,
  21-23 the shotguns, 25 Scorpion, 27 SMG, 28 / 29 the rifles, 33-35 flame-thrower, M249, minigun; 19 pistol, 24 Micro
  SMG and 26 Mac 10 walk - checked locked on in free aim, one hidden run per gun) - takes the jump cut: no blend (+0x8D0 left 0), +0x8AC set, the new CCam's heading at +0x190 set from its
  +0x80 / +0x84 plus pi. Otherwise CCamera::StartTransition (**FUN_0037C9C8**, the only writer of the durations: 1350,
  then the pair's own) blends. Found by a write watch on +0x8DC (pc 0x37CFEC / 0x37D1E8 inside FUN_0037C9C8) for a
  pistol and an AK release, then its callers (three, all in CamControl) and the decompile. vcs_aim.cpp answers 1 to that
  call in the frames after free aim ends, so every gun's aim ends in the same blend.
- **The blend between cameras**: when the active camera's mode changes, CCamera::Process blends the old view into the
  new one; **TheCamera + 0x8D0** (byte) is set while it runs, **+0x8D8** its start (CTimer ms, 0x4CD104), **+0x8DC** and
  **+0x8E0** its durations in ms - 400 / 350 into the lock-on (free-aim) camera, 350 / 350 out of it; the camera eases
  (0.5, 1.0, 0.5 m a frame cut to 100 ms). Found with the rig's `trace` of TheCamera + 0x800..0x9FF per frame through
  an aim. Lowering both durations after the blend has started shortens it smoothly (vcs_aim.cpp: 100 ms in, 200 ms
  out).
- Leaving any aim back to the follow camera (mode 4): **the follow camera's first update starts it afresh** - beta and
  the source points (+0x220 / +0x230, 12b) set to one heading of its own (156 deg in two releases whose aims were 100
  and 188 deg; the rig's `trace` of the CCam per frame), and that frame's view is built from it: a one-frame snap to
  another angle (the user saw it), then the follow camera eases toward its source points - a swing back to the view
  from before the aim when they are left. vcs_aim.cpp, in the hook after CCam::Process (FUN_002A2ED0, shared with the
  free camera), turns that first frame's whole view about Vic to the aim's heading - beta, source points, Source,
  Front, Up, the target point - before the frame's camera is built.
- **Shots** (a write watch on the shot ped's health with `VCS_WATCH_STACK=1`): FUN_002C3E48 = **CWeapon::FireInstantHit**
  (weapon, shooter, source, ...) -> FUN_002C6460 (the bullet's impact: damage through FUN_001D7940, effects) and
  FUN_002C5320 (tracers / shells). For a shooter with a target (+0x820) and ped +0x35C bit 0 (set while aiming) the end
  is the source plus the direction to the target (an object's +0x30, a ped's bone) times the weapon's range
  (`FUN_00407120(type) + 8`); for the player without bit 51 a random spread scaled by accuracy (+0x78E) and recoil
  (+0xC70) is added. Then **the line test FUN_002D0870(from a0, to a1, colpoint a2, entity a3, ..., shooter t1)** (a
  wrapper of CWorld::ProcessLineOfSight FUN_001908C0) - this call at 0x2C479C, return address **0x2C47A4**; FireInstantHit
  keeps its own copy of the source (s6) for what follows. The other calls of the wrapper in FireInstantHit: 0x2C41A4
  (vehicle targets), 0x2C490C, 0x2C4C98 (vehicle guns), 0x2C4F10 (no target). FUN_002CB7C0 is the drive-by shot,
  FUN_002CDA88 / FUN_002CD288 the NPCs' / doom aim corrections, FUN_002CEA70 = IsTypeMelee (weapon info +4 == 0).
- **A gun running dry** (clip and total at the slot's +8 / +0xC poked to 5, fired in free aim): about 100 frames in
  (60 fps) the game drops the lock and puts the fists in his hand (slot 0) - even with an SMG in another slot. R1 still
  held with the fists is the PS2's lock-on, on a ped near Vic (free aim used to pass it on; not observed directly - the
  user's report and the fists' lock-on checked elsewhere).
- **Weapon changes on foot**: R2 the next weapon, L2 the previous (one step a press); locked on they change the target.
  The current slot is the s8 at ped **+0x789**; slot n's weapon at +0x578 + n x 0x1C (type first).
- **Scopes and first-person weapon cameras** (FUN_00297CB8: modes 7 sniper, 8 rocket launcher, 34 M16, 45, 46 camera, 47
  binoculars): the stick's speed is added to alpha / beta (+0x78 / +0x7C) and alpha clamped to the limits of
  FUN_00297BC8, so writing them before the update turns the scope directly (vcs_input.cpp: exact, 400 counts a radian at
  70 deg). Modes 7, 46, 47 zoom: Square / Cross change the FOV (+0x134) and **0x487E2C** (the zoom it eases back
  toward, FUN_00371938) between 70 and 15 (4.8 for the camera, mode 46).
- **HUD** FUN_00323018 (called from CHud::Draw) draws the scope overlays for modes 7, 8, 34, 40-47 and the binoculars /
  camera / laser-sniper extras; the free-aim circle and the lock-on triangles are drawn elsewhere (not traced).
- **Guest RAM below the game** (the EE kernel's 0x00000-0x7FFFF) is all zero in play except a few words at 0x10000,
  0x74000 and 0x7C000; vcs_aim.cpp keeps the shot's start point at **0x60000**.
- **NPC reactions while aiming (`CPed::ProcessControl` `0x001F8D98..0x001F8DE8`)** (2026-12-15): inside `FUN_001F4BF0`,
  the aiming branch loads `target = *(this + 0x820)` (`m_pPointGunAt`), checks `(target->flags + 0x48) & 0xE == 6` (`CPed`),
  calls `FUN_002FCE00(target, aimer, 2.0943952f)` (`CanSeeEntity`, 120 deg cone via `0x3690B0` atan2 and `target + 0x8E0`
  heading), and if true calls `FUN_0021FB38(target, aimer)` (`ReactToPointGun` — checks `IsPlayer` `0x20C310`,
  `IsPedInControl` `0x1FD9E0`, 2D dist^2 `<= 225.0f` = 15 m, then sets threat `+0x6B4`, speech `0x20ED50`, and objective
  `0x214A90` / `0x174A90` / `0x30A150`). Because free aim (`State::Active` / `State::Script`) keeps `+0x820` on the
  invisible dummy object (`flags & 0xE == 8`), peds never reacted while free-aiming. `vcs_aim.cpp::reactAimedPed`
  (`VCS_AIM_REACT=0` off) finds the nearest live, on-foot ped along the reticle ray (`tMin..tMin + 40 m`, segment
  `z - 0.95..z + 0.90`, radius `0.55 m`) and runs `0x002FCE00` + `0x0021FB38` via `vcs_hook::callGuest` under
  `CheckpointDefer` before `CGame::Process`.
- **Free aim in a car: the drive-by mode** (2026-11-01; Jive Drive, mission 61 `LAN_B1`). The mission puts Vic in
  Lance's Stinger with `WARP_CHAR_INTO_CAR_AS_PASSENGER`, `SET_CHAR_DRIVEBY_MODE(0442) $G2A5 1` and
  **`SET_PLAYER_DRIVEBY_MODE(0481) $G2A5 1`** (0x100377..0x100384, again at 0x101BD8 after its cutscene) - the only
  mission that uses 0481 (a search of every mission's disassembly for 0481 / 04D6 SET_PLAYER_FORCE_FREE_AIMING; 04D6
  appears in JER_A1 (only ever 0) and SRANGE, the shooting range, on foot: below). From then on the game is in its own free aim: ped
  state 0x32, bit 51 set, the dummy object (+0x820 = +0xCF8) the target, the lock-on camera (mode 11) and the circle,
  no button held. Switching 0481 / 0442 off again does not end it; leaving the car does (checked with VCS_FREEAIM=0).
- **FUN_002343E0(ped, pad) is the free-aim dummy's update** (found by a write watch on the dummy's +0x30 in the car: pc
  0x47268C, a vector set, called from 0x234634 with s1 = the player; its only caller is FUN_00230640 at 0x23152C, the
  player's control for states 0x10 / 0x16 / 0x24 / 0x32 / 0x33 with bit 51 set). FUN_00219CC0(ped) = "in a vehicle"
  by state (0x32, 0x33, 0x37, 0x39, ...). In a vehicle it first moves the dummy by the car's movement since the last frame
  (+0xD00 keeps the car's position), then the left stick (FUN_00286928 / FUN_00286A20: x 1.5 times faster than on foot)
  turns it about the camera and puts it at **the weapon's range** (weapon info `*(*(0x712770) + 4) + type * 0x70`, +8:
  pistol 30, SMG / Mac 45, M249 / minigun 75, rifles 90; byte 0 bit 7 = moves while aiming) - in the car with no
  side-to-side limit (on foot +-110 deg from Vic's heading) and up / down only between 70 and 95 deg from Vic's up (20
  above level, 5 below). Then a line test from the camera to the dummy (FUN_001908C0) pulls it onto what it hits. The
  car's turning does not turn it: the aim keeps its world direction.
- The passenger's shots go through FireInstantHit's line test at 0x2C47A4 like the on-foot ones (vcs_aim.cpp's shot
  line counted them: 62 shots in 3 s of fire in Jive Drive). vcs_aim.cpp takes the car's free aim over when free aim
  is on (either device): the dummy written at the pad read at the gun's range along the mouse / right stick's aim
  (20 degrees above level and widened to **35 degrees below** by default so adjacent vehicles' wheels and low targets are reachable in Jive Drive, with `VCS_CAR_AIM_PITCH=0` restoring the PS2 `-5` deg limit; FUN_002343E0 skips its `95.0f` clamp whenever the left stick is centred at `$f22 == 0`), the lock-on camera turned by the same amount, the left stick centred; the game's
  update then adds the car's movement and the line test, as for its own stick.
- **The forced free aim on foot: Phil's shooting range** (2026-11-01; mission 13 `SRANGE`). **04D6
  SET_PLAYER_FORCE_FREE_AIMING** (handler FUN_002D5C20: the script handler table at 0x4BEAF0 is per opcode, 8 bytes
  each, the function at +4) sets **bit 53 of the ped's flags at +0xCC8** (word +0xCCC, mask 0x200000) and, unless he
  is already free aiming (FUN_00235C70), starts the free aim (FUN_002394D8) and the lock-on camera (FUN_0037C488(0x6F44D0,
  11)); 0 clears the bit and ends it (FUN_0023ADC0). Seen as a memory diff of the command on and off: +0xCCC 0x0040d400
  -> 0x0069d400 (bits 48, 51, 53), +0x820 the dummy, state 1 -> 0x11 (0x10 in the range), +0xD6C bit 0x400. The range
  sets it after each round's start (0x054EA8) and clears it between rounds and at the end. On foot FUN_002343E0 limits
  the stick's dummy to 50..110 deg from Vic's up (40 above level, 20 below) and 110 deg either side of his forward
  (+0x10) - only in the frames the stick moves it (with the sticks centred only the line test touches it). Bit 53 with
  an entity at +0x858 takes the car-like path (the dummy moved with that entity; not seen in a mission). The right
  button (R1) does nothing in the forced aim, but our own free aim's R1 + L3 and then R1 let go ended it for the round:
  vcs_aim.cpp now takes a script's free aim over (bit 51 + the dummy, in a vehicle or with bit 53) before its own entry.
  The range itself: an interior (area 2) behind Phil's door at (-710, -1541.8, 12.4) (the main script warps Vic to
  (-685.31, -1550.65, 30) and back), the marker at (-695.95, -1549.34, 30) launches mission 13
  (LOAD_AND_LAUNCH_MISSION_INTERNAL at 0x24957). Launched from elsewhere (the trainer) Vic falls through the booth's
  floor to the ground at z 12: the interior was never loaded. Targets: objects (models -18 / -42) in `$G1543[11]`,
  scored by HAS_OBJECT_BEEN_DAMAGED (+100; -200 when `$G1590[i]` is set - presumably the board not to shoot, not
  checked), the score `$G15A6`, the round's target `$G15A7`; their
  origin is at the board's foot (aim ~0.6 m above it).
- **A gun on a vehicle: Farewell To Arms** (2026-11-03; mission 95 `GON_C4`). The mission puts Vic in its helicopter's
  door (`$G1632`, a heli: SET_HELI_ORIENTATION) with `ATTACH_CHAR_TO_CAR(02B6) $G2A5 $G1632 1.6 1 0 3 70 34` (offset,
  direction 3 = facing the vehicle's right, 70 deg either side, weapon 34 the M249; 0x1A09C2, called from 0x1A66E2 about
  45 s after the launch) and `SET_ATTACHED_PLAYER_VERTICAL_CAMERA_ANGLE_MAX / MIN_LIMIT(04D0 / 04CF)` 55 / 10 (seen:
  10 deg up, the rest down); DETACH_CHAR_FROM_CAR(02B7) at its ends. It is not the free aim: no bit 51 / 53, no dummy
  (+0x820 0), ped state 0x16, **+0x858 the vehicle**, **+0x760 the limit either side** (1.222 = 70 deg), **+0x780 the
  direction** (u16), and the camera **mode 45** (VC's HELICANNON_1STPERSON) with the free-aim circle in the middle. Its
  update is the scopes' FUN_00297CB8: attached (FUN_0020C310(ped) and +0x858 set) alpha / beta start at 0 (+0xAC, the
  camera's first frame), the left stick turns them (0.0005 x FOV a step at full tilt, eased through +0x140 / +0x130),
  and **beta is the turn from the direction Vic faces, signed** - clamped to +-(+0x760) when that is below pi (wrapped
  by FUN_00369178 otherwise), alpha to FUN_00297BC8's limits; the view is the vehicle's matrix turned by the direction
  (1 +pi/2, 2 pi, 3 -pi/2) and beta, tilted by alpha. Not attached, the scopes' beta is the world heading in 0..2 pi.
  Found by logging the player and the active CCam every second through the mission (window shown), then the decompile.
  The scopes' mouse (vcs_input.cpp) wrapped beta into 0..2 pi, so the first turn right of the middle (beta just below
  0) became ~6.27 and the clamp made it +1.222, the left limit: the user's snap to the left. vcs_input.cpp keeps it
  signed when attached, and vcs_aim.cpp takes the mounted gun over when free aim is on (the mouse / right stick turn
  beta / alpha before the update, the left stick centred, the gamepad's R1 as Circle). The shots go down the camera's
  line as they are (a man under the circle hit, one 2 m beside him not: controls_check `mounted_gun`). The same
  attachment to a car (model 211) gives the same state and camera - how the check sets it up. JER_A1 attaches Vic to a
  car too (`0 0 0 0 360 0`: no weapon, not seen in its camera).
- **NPC drive-bys fire one shot every frame** (2026-11-08; the user saw NPCs in cars fire SMGs far too fast, faster
  at high frame rates). Found by following the drive-by shot (FUN_002CB7C0) and CWeapon::Fire's callers in the
  generated code, the decompiles (`build/analysis/decomp/weapon_fire_core.c`, `ped_carfire.c`, `ped_driveby.c`,
  `ped_burst_helpers.c`, `ped_cartarget.c`), then a per-frame trace of the shooter's weapon (rig `trace`).
  - The weapon in a ped's slot (ped + 0x574 + slot x 0x1C): +4 type, +8 state (0 ready, 1 firing, 2 reloading), +0xC
    clip, +0x10 ammo (not counted down at 25000 or more), +0x14 timer (CTimer ms). Weapon info
    (`*(*(0x712770) + 4) + type * 0x70`): **+0xC the firing rate in ms**, +0x10 the reload time, +0x14 the clip size.
    Read in the game: pistol (19) 209 / 450 / 17; Micro SMG (24) 120 / 500 / 50; Scorpion (25), Mac 10 (26), SMG (27)
    90 / 500 / 30; rifle (28) 89 / 1000 / 30.
  - **FUN_002C0F98 = CWeapon::Fire(weapon, shooter, source)** fires whenever the state is 0 or 1 - it never checks
    the timer. Afterwards it sets the timer to now + firing rate for the other types (shotguns, thrown, ...); for the instant-hit
    guns (types 19, 20, 24-29, 34, 35, 37: FireInstantHit) it sets **timer = now**, no delay: on foot the firing
    animation paces those guns.
  - **The NPC drive-by**: FUN_002163B8 (a ped in a vehicle, every frame) runs it when ped + 0x1D8 bit 3 is set
    (`SET_CHAR_DRIVEBY_MODE` 0442 sets it), the gun is one of types 24-27 (the SMGs: the only guns NPCs drive-by
    with) and **ped + 0x468, the threat** (set by the threat scan FUN_001EFFB0 through FUN_002186E8 for the ped types in
    the shooter's threat mask + 0x2AC - `SET_CHAR_THREAT_SEARCH`) is set. It plays the drive-by animation and
    **FUN_00216768** fires: when **FUN_00216690**, a burst gate, says so, it calls CWeapon::Fire - with no timer check
    of its own. The gate: ped + 0x6D4 the burst's end, + 0x6D0 the pause's end; a burst lasts 500-999 ms
    (FUN_00203BA0; + 0x4F0 / ×1.5 per ped when set), a pause 500 ms (FUN_00203A98; + 0x4F4). During a burst it
    answers "fire" **every frame**. So the passenger fires once a frame until the clip is empty, then reloads.
  - Measured (a parked car, a passenger with an SMG, `SET_CHAR_DRIVEBY_MODE` and `SET_CHAR_THREAT_SEARCH` player 1,
    `VCS_TIMESTEP`, 20 game seconds each; scratch script, not a tool): exactly one shot a frame while firing - **30
    shots/s at 30 fps** (the PS2), 60 at 60, 144 at 144 (a 30-round clip gone in 0.2 s). Averaged with pauses and
    reloads: 12.9 / 22.0 / 31.7 shots a game second at 30 / 60 / 144 fps. The gun's own rate is 90 ms: 11.1 shots/s.
  - **On the PS2 this is already the game's bug, not a choice**: 2.7x the SMG's rate at 30 fps. The player's own
    drive-bys check the timer and set a delay - FUN_002CEBE0 (driver, looking left / right) `now + rate`, FUN_002CF078
    / FUN_002CF4A8 (passenger / bike) a fixed `now + 70` ms - before FUN_002C1BB0 (CWeapon::FireFromCar, which, like
    Fire, does not check it). The NPC path was left with Fire's on-foot "no delay" and no animation to pace it, and
    its burst lengths are in milliseconds, so at the PS2's fixed 30 fps the number of shots in a burst came out as
    "a frame each". Above 30 fps it gets worse with the frame rate.
  - **On foot the attack animation is the pace** (found 2026-11-09: CWeapon::Fire's callers by `jal` scan, then
    `tools/eedecomp.py`). **FUN_001D26C8** (the ped attack, CPed::Attack; called from FUN_001F4BF0) reads the gun's
    animation times from weapon info **+0x44 loop start, +0x48 loop end, +0x4C fire point** (+0x50..+0x58 the crouched
    set; seconds), calls Fire on the frame the attack animation's time (assoc + 0x28; + 0xC the frame's step) passes
    the fire point, and once it passes the loop end, with the trigger held and ammo left, sets it back to the loop start
    (FUN_0018EB70, SetCurrentTime). One shot per loop. Read in the game: SMG / Scorpion / Mac 10 (25-27) loop
    0.3667-0.4667 s, fire 0.4333 - 0.1 s a loop, ~10 shots/s (rate +0xC says 90 ms); Micro SMG (24) 0.3667-0.5000 s,
    ~7.5/s (+0xC 120 ms). NPCs on foot go through the same function.
  - **The player's drive-by skips the reload** (an original-game bug, found 2026-11-10 from a player's report that
    drive-bys fire faster than on foot). FireFromCar (FUN_002C1BB0), on the last round of the clip, sets state 2 and
    the timer to `now + reload time` (weapon info + 0x10), but its caller then sets the timer again - FUN_002CEBE0 to
    `now + rate`, FUN_002CF078 / FUN_002CF4A8 to `now + 70` - so the reload ends one shot gap later and the clip is
    full again. Measured (Vic with an SMG, Circle held through the injected gamepad, driver looking left with L2;
    scratch script, `gamepad` control command): the gap between shots is the same as on foot at 30 fps (99 ms:
    the 90 ms rate, rounded up to the frame - 10.1 shots/s; on foot the animation loop gives 99 ms too), but on foot
    the reload is 2.3 s and in the car 0.1 s - 6.9 against 10.1 shots a second overall. At 144 fps: on foot 104 ms
    (9.6/s), driver 91-97 ms (10.5/s; the 90 ms is rounded up to a shorter frame). The NPC drive-by hook
    (vcs_driveby.cpp) does not touch the player's paths. The passenger path was not measured (L2 + Circle in an
    autodriven car fired nothing).
  - **Fixed as an option** (Enhancements > Combat: **Drive-by fire rate**; `src/game/vcs_driveby.cpp`): a hook on
    CWeapon::Fire for the two NPC calls (return addresses **0x2168B4** in FUN_00216768, **0x2169D4** in FUN_002168E8)
    lets a call through only when the shooter's next shot is due and otherwise returns 0, so the burst gate and the
    animation run every frame as before. "As on the PS2" (default): one shot per 1/30 s at any frame rate (every frame
    at 30 fps: the original). "The gun's own rate": weapon info +0xC. `VCS_DRIVEBY_HOOKS=0`: the original. A shot is
    told by the weapon's timer equalling the time of the call let through - not by the state: the weapon's own update
    puts state 1 back to 0 once the timer has passed, so after Fire's "timer = now" the gun reads ready again the very
    next frame (the first version waited for state 1 and never held a shot back). Measured within bursts: PS2 30.0 /
    30.0 / 29.9 shots/s at 30 / 60 / 144 fps, the gun's rate 10.8 / 11.0 / 11.1 (PROGRESS.md).
  - Setting up a drive-by in a test: `SET_CHAR_OBJ_KILL_CHAR_ANY_MEANS` makes the passenger of a standing car get
    out and fire on foot (animation-paced: a few shots a second); the threat search keeps him seated.
  - **100% completion unlimited ammo check & HUD reserve (`#155`, found 2026-11-24):** `CWeapon::Fire` (`0x002C0F98`) and
    `CWeapon::FireFromCar` (`0x002C1BB0`) call `CStats::GetPercentageCompleted()` (`FUN_0028B270`, returns `[0x4CD18C] * 100.0f / [0x4CD190]`
    clamped `<= 100.0f`) at `0x2C18B8` (`ra = 0x2C18C0`) and `0x2C1CD4` (`ra = 0x2C1CDC`): both decrement `ammoInClip` (`+0xC`) per shot
    and skip decrementing `ammoTotal` (`+0x10`) when `isPlayer && (ammoTotal >= 25000 || (type != 0x24 && pct >= 100.0f))` (`0x24 = 36`
    is the Remote Detonator, whose `Fire` sets `+0xC = +0x10 = 1` at `0x2C1748..0x2C1750` and consumes it `1 -> 0` to clear itself).
    Camera (`0x26 = 38`) jumps over the `isPlayer` setup (`0x2C179C`) leaving `$s0 = 0`, so even 100% still consumes Camera film.
    On `ammoInClip == 0` (`0x2C1938` / `0x2C1D14`), non-zero `ammoTotal` sets `state = 2` (reload, `FUN_002CDFB0` sets `+0xC = min(+0x10, clipSize)`)
    while `ammoTotal == 0` sets `state = 3` (`OutOfAmmo`). In `CHud::Draw` (`FUN_0031F478`), weapon ammo is hidden when
    `ammoTotal - ammoInClip >= 10000` (`0x31F8F8..0x31F928`). Hooked in `vcs_trainer.cpp` across both entry and recompiled
    resume slots inside `[0x002C0F98, 0x002C1B18)` (`-0x80` `$sp` frame) and `[0x002C1BB0, 0x002C1D80)` (`-0x20` `$sp` frame)
    because nested calls inside `Fire` / `FireFromCar` can unwind on EE scheduler checkpoints and resume mid-function
    (`VCS_TRAINER_AMMO_HOOK=0` fallback).

### 12d. Population: density, caps, spawn chance (2026-11-07, Enhancements > World)

Found from the density opcodes' handlers (0125 SET_CAR_DENSITY_MULTIPLIER -> `0x3D20F8`, 0264
SET_PED_DENSITY_MULTIPLIER -> `0x417848`; the VCS numbers, not GTA III's), the spawners' decompile
(`tools/eedecomp.py 0x430290 0x2b17a8 0x430148`), a grep of the generated code for every access to each global, and
probes in the game (rig, `worlddetail`).

- **Script multipliers**: CarDensityMultiplier `0x48A968`, PedDensityMultiplier `0x487FF8` (floats, 1.0). Scripts set
  them about 280 times (MAIN.SCM and 49 missions: 0 to clear the streets, 10 in the credits, 0.1..100 elsewhere);
  `FUN_00253F98` / `FUN_002AFCE8` / `FUN_004379E0` / `FUN_00437AE8` / `FUN_0024C428` put them back to 1.0, and
  `FUN_00426220` / `FUN_00427820` copy both into and out of a block (+0x90 / +0x94; a save or replay).
- **Cars**: `FUN_00430148` (CGame::Process, 0x3BAC88) calls the spawner `FUN_00430290` six times a frame while
  NumRandomCars (`0x48A96C`) < 30. The spawner returns when:
  - zone cars (`0x4E4A54`, u16 = zone value x the zone factor at `0x4E4A58`) x CarDensityMultiplier x **`0x48A680`
    (0.7)** <= NumRandomCars;
  - the counters `0x48A96C + 970 + 974 + 978 + 980 + 984` reach **`0x48A9A8` (16)** (`0x48A97C` is not in the sum;
    6 in the city - parked cars?);
  - the heap at `0x51D6A0` (free = +0x10 - +0xC - +0x14, `FUN_002BC1A8`) has less than 0x19000 bytes (it had
    650-900 KB in every probe; a ped takes about 6 KB of it);
  - no road spot is found at 110 m x GenerationDistMultiplier ahead (`FUN_00268880`, `FUN_00267928`) or the spot is
    taken (`FUN_0043C938`);
  - **a random 0..15 is above the road's class in `0x487498` = {0, 4, 7, 15}** (the smaller of the segment's two
    nodes, node flags >> 12 & 3): most tries end here.
  Standing in Little Haiti at noon, 6 random cars live at once while the zone allows 12.6: the spawn spots, not the
  density, set the number.
- **Peds**: `FUN_002B17A8` (from `FUN_002AFE80`, 0x3BAB44): allowed = min(zone peds x zone factor x
  PedDensityMultiplier x **`0x48A67C` (0.4)** (min(2 x it, 1) in a zone type `FUN_002AFC20(pos, 1)` marks) x (1 -
  0.8 sqrt(`0x4CD144`, the rain)), cap **`0x488004` (25)** outdoors / **`0x488008` (30)** elsewhere); it spawns while
  the ped count `0x4CD550` is below. Its spot search `FUN_00268048` uses the same class table (path nodes).
- **Who reads what** (grep of the generated code for each address's `lui` / offset pair): `0x48A680` only
  `FUN_00430290`; `0x48A67C` and `0x488004` / `0x488008` only `FUN_002B17A8`; `0x48A9A8` the two spawners and
  `FUN_0043BE00`; `0x487498` `FUN_00430290` and `FUN_00268048`. None is written by the game (`FUN_003B4588` writes
  `0x72A67C`, another `lui`).
- Pools: peds 70, vehicles 40 (the vehicle pool's size, not in 12 before). A random car's driver is a ped.
- **Removal** (2026-11-07, after the user saw cars vanish in front of them with more traffic; decompiled):
  - `FUN_00433008` = RemoveDistantCars: every vehicle every frame through `FUN_00433378` = PossiblyRemoveVehicle.
    Not for mission / kept cars (`FUN_0043B4A0`, flag +0x260 bit 43, `FUN_003E69F0` / `FUN_002612E8`); the limit is
    60 m (2D, from the player) when `FUN_003C4318(car)` is 0 - not on screen - and a set of camera / state conditions
    hold, else 160 m x GenerationDistMultiplier (`0x6F4CA0`); 70 m when the camera looks straight down
    (`0x6F44E8` < -0.9); x 1.5 with +0x260 bit 55. Beyond it the car goes unless `FUN_0025D998(pos)` - not a
    visibility test: inside one of the areas in the 0xD0-byte records from `0x50DF80` (types 0xE..0x10, 0x16..0x1E).
    Wrecks / abandoned cars (status 2 / 3) go after 5 s beyond 22 m off screen; status 5 after 60 s beyond 6.5 m.
  - **`FUN_00433188` = RemoveCarsIfThePoolGetsFull**: every 8th frame (`0x4CD124 & 7 == 2`), with fewer than 8 vehicle
    slots free (`FUN_0047FC30` counts them), the deletable car **closest to the camera** (`0x6F4500`) is deleted -
    on screen or not. **`FUN_002B0C00` = RemovePedsIfThePoolGetsFull** does the same for peds (`& 7 == 4`,
    `FUN_004793E8`, deletable = `FUN_001FFA80`); it runs first in `FUN_002AFE80`, the ped step.
  - Both delete through `FUN_0018FA50(entity, 1)` (CWorld::Remove) and the entity's vtable +0x10 (delete).
  - **`FUN_0025A428` = CTheScripts::ClearSpaceForMissionEntity**, called by CREATE_CAR (`0x3D03B0`): the entities
    overlapping the new car's collision (`FUN_00195380`) are removed (CWorld::Remove from 0x25A780) - a random car
    right in front of the camera vanishes when a script makes a car on its spot. The game's own behaviour, at every
    setting; the rig's `autodrive` does it too (found 2026-11-07: the two cars that vanished 4-6 m from the camera in
    the first seconds of test drives; reproduced by making a car on a released one's spot, the log naming 0x25A788).
- **Enhancements > World** (`vcs_world_detail.cpp`): Traffic / Pedestrian density scale 0.7 / 0.4 (so a script's 0
  stays 0 and its 10 becomes 10 x the setting), raise the caps (cars at most 28, peds 45), and give each spawner the
  class table with every chance ((v + 1) / 16) times the setting, class 0 unchanged - written before each spawner
  runs, since both read the one table. Each spawner's cap is set right before it runs from the pools as they are:
  above the original only while 16 slots stay free in each (2 more peds for a car's driver), so the extra traffic
  never brings the game to its pool-full deletion. And PossiblyRemoveVehicle is skipped for a car in view within the
  distance cars are drawn at (6o). Measured (world_check): peds at the Little Haiti spot about 25 -> 40 at 300%; random cars while driving
  about 9-10 -> 10-13 - the spawn spots stay the limit. With peds at 300% the random cars standing there fell to 0-5
  in one probe (cause not found; the heap was not it).

### 12e. DualSense extras (2026-11-05)

- Host-side only (src/game/vcs_dualsense.cpp, docs/CONTROLS.md): the game asks for nothing but the DualShock 2's two
  rumble motors (12a). The PS5 pad's light bar, adaptive triggers and finer haptics are driven from a little of the
  game's state read each host frame (as the F3 panel reads it), so there are no new game hooks. SDL carries the light
  bar (`SDL_SetGamepadLED`) and the triggers (`SDL_SendGamepadEffect`, a raw 47-byte `DS5EffectsState_t`; trigger
  arrays at struct +10 / +21, the Nielk1 encoding, enable bits 0x04 / 0x08 in byte 0). A report only touches the fields
  whose enable bits it sets, so the trigger reports, SDL's light-bar reports and the game's rumble do not clobber one
  another.
- **Player ped** CWorld::Players[0].m_pPed at **0x4E4910** (12/12b): +0x480 the vehicle (0 on foot), +0x8C4 state
  (0x37 driving), +0x4E4 health (float, 100 full), **+0x920 the wanted level** (police stars, a 32-bit int). Pauses at
  0x4CD2AC / 0x4CD11C (12b). The ped is heap-allocated (around 0x01D4_0000 in a run), so the wanted level has no fixed
  address: read it as `*(m_pPed + 0x920)`.
- **Wanted level** found 2026-11-05 by a changed-value memory scan (set the level 0..6 with the trainer's
  `ALTER_WANTED_LEVEL_NO_DROP`, snapshot guest RAM at each, keep the word that equals the level): a 32-bit int at
  **m_pPed + 0x920**, confirmed across two runs with different ped addresses. Early in the story the game caps the
  wanted level at 4, so it reads 0,1,2,3,4 and holds (not a bug). The 2007 CodeBreaker address `0x3AAAFC` tried first
  is **not** it (it never changed with the level - a cheat hook, not the variable). Override the offset with
  `VCS_WANTED_OFF=<hex>` if a build disagrees; `tools/rig.py peek <m_pPed+0x920> 4` and the `dualsense` command show
  the live value. (A separate copy tracks it at a lower heap address too - a HUD / CWanted mirror, not used.)
- **Vehicle fields** on the driven vehicle (m_pPed + 0x480), for the adaptive triggers: velocity **+0x140** and forward
  vector **+0x10** (3 floats each; 12a), **mass +0xD0** (float) and **type +0x354** (0 car, 1 boat, 4 heli, 6 bike).
  Masses read with the trainer's vehicle spawn (2026-11-05): moped 350, bike 500, Cheetah 1400, Sentinel 1600,
  Linerunner 3800, Fire Truck 10000, Rhino tank 25000, Dinghy / Maverick 5000. The trigger resistance scales with mass;
  acceleration (speed change) firms the throttle, the sideways slide (velocity across the forward vector) buzzes it
  (lost grip), and hard deceleration pulses the brake (ABS). On foot the gun in hand (slot m_pPed+0x789, weapon type at
  +0x578 + slot*0x1C; 12c) picks the fire trigger's weapon effect: automatics (22, 24-29, 33-35) buzz while firing, the
  rest give a wall that breaks at the shot.

### 12f. The clump animation update and its node loop (2026-11-13)

Found from the decompiles (`build/analysis/t2_agents/x.c`, `y.c`, `z.c`: the research spec `anim.md` there) and checked
in the game with src/game/vcs_anim.cpp's verify modes (PERFORMANCE.md 48).

- **FUN_00154d10(dt $f12, clump $a0, full $a1)** = the clump's animation update, from each entity's UpdateAnim
  (FUN_003c50a8, vtable +0x48) in CWorld::Process' first loop. `ad = *(clump + 0x18)` (+0 the association list, +8 the
  node count, +0xC the root-motion delta's pointer, +0x10 the nodes, 0x18 bytes each: +0 flags, +4 default position,
  +0x10 the node's frame). It stores `ad` in the global **0x481A68** (the callbacks read it), advances each association
  (FUN_00156800: blend; may delete it and call its callback), collects their node-state arrays into an `args` array on
  its stack (a flag word, then up to 11 pointers, 0 ended), then **FUN_00401ad8(ad, callback, args)**: for each node,
  callback(node, args) - 0x155068 (quaternion + position: skinned clumps, the peds), 0x155c08 (3x3 matrix + position),
  0x1552F8 (root motion only, `full` = 0: an off-screen entity). Then each association's time (FUN_00156710: end
  callbacks) and dirty flags (FUN_001b4688).
- **Root-motion `timeStep` 1-frame lag (`FUN_00154d10` -> `FUN_00156710` vs `FUN_001f1d38`):** because `FUN_00401ad8` runs before `FUN_00156710` (which writes `assoc + 0x0C` `timeStep = speed * dt` and advances `assoc + 0x28` `currentTime`), each node's displacement — including the clump's root-motion delta written to `*(ad + 0xC)` (`CPed +0x318/+0x31C/+0x320`) — is integrated over the **previous** `FUN_00154d10` call's `dt`, while `CPed::ProcessControl` (`FUN_001f1d38`) divides it by the **current** `CTimer::ms_fTimeStep`. Whenever `step` fluctuates frame-to-frame (e.g., sawtooth pacing spikes), velocity scales by `step_prev / step_curr`. `src/game/vcs_anim.cpp` (`entityUpdateAnim` at `0x003C50A8` + `clumpUpdate`, active even when `VCS_NATIVE_ANIM=0`; disable with `VCS_ANIM_STEP_FIX=0`) restricts rescaling via `t_allowPedStepFix` strictly to `CPed` (`(entity + 0x48 & 0xE) == 6u`) outside cutscenes (`0x0048F820 + 0x1C == 0u`), leaving `CCutsceneObject` (`FUN_0031AE38`) cumulative choreography untouched, and tracks each clump's previous update `dt` (`ad`, `dtCurr >= 1e-4f`) in a flat 2048-entry table `g_prevClumpDt` to rescale active root-motion deltas by `dtCurr / prevDt`.
- **The per-node callbacks** read the node's state of every association (`args[k]`, node i's at + 0x20 i: +0 angle,
  +4 1/sin, +8 / +0xC key offsets, +0x10 time left in the key, +0x14 / +0x1C the sequence, +0x18 the association),
  sample and blend (FUN_002805f0 and its keyframe / slerp / half-float helpers; sinf / cosf / rem_pio2f are host stubs),
  and write only: the node's frame ([+8, +0x24) quaternion + position, [+0x10, +0x4C) the matrix form), its node states
  (+0 .. +0x10), each `args[k]` moved on by 0x20 (every pointer, every node: also the root-motion variants
  FUN_00155338 / 001557e0), and a root-motion node (flags & 8, the delta pointer set) the clump's delta. No allocation,
  no callback, no other global: so the nodes of one clump are independent of each other - computing them in slices on
  several threads gives the same bytes as the game's order (16189 loops compared, 0 differences).
- An association's node-state array has its **animation's** node count (animation at association + 0x20, + 0x18 the
  count), often fewer than the clump's nodes (a ped's): the pointers of the nodes past it run into memory the callbacks
  find no sequence in, and those nodes are skipped.
- After the update the game itself turns some bones of the same clump (a head looking, a torso aiming) before the
  next one: a compare of a node's frame much later than the loop sees those, not the animation's (verify compares at
  the next FUN_00154d10's entry, same game frame only).
- Guest RAM **0x20000 - 0x5FFFF** (16 KB slots) holds the worker copies' stacks and args copies while the loop runs
  (the EE kernel's area below the game, all zero in play; vcs_aim.cpp's scratch is at 0x60000).

### 12g. Vic's models: gameplay and cutscene (2026-11-13)

The player asked for the cutscene Vic's hands (fingers apart) in gameplay. Found with `tools/img.py table` (the
model keys: CRC32 of the upper-case name, xor 0xFFFFFFFF) and the disc's sectors:

- **Gameplay**: `plr.mdl` is model **0** (GTA3PS2.IMG sectors 23-66, its textures `plr.xtx` 0-22); the outfits `plr2`
  .. `plr14` are models **155-167**. Bones: root, pelvis, spine, neck, head, jaw, the limbs, and **one finger bone a
  hand** (`l_finger` / `r_finger`: the fingers one mitten); meshes `ig_vance_arms`, `ig_vance_head_new`,
  `ig_vance_t_shirt`(`_back`), `ig_vance_trousers_camo`, `ig_vance_boots`, `ig_vance_dtag`, `ig_vance_arm_tattoo`.
- **Cutscene**: `csplr.xtx` (and `csplr2` .. `csplr14`) are named texture dictionaries; their models are **not in the
  streaming table** (loaded by name into the cutscene's special slots). The archive keeps a model right after its
  dictionary (vice1.xtx 4304 + 5 -> vice1.mdl 4309), and after `csplr.xtx` (18844, 74 sectors) a 73-sector gap holds an
  `ldm` model (1.65 times plr.mdl's size): **csplr.mdl**. Bones: the same body, **two finger bones a hand**
  (`l_finger0` the thumb, `l_finger01` the other fingers) and a whole face rig (brows, lids, lips, cheeks, jaw
  corners); meshes `shirt_arm` (arms and hands, the fingers apart), `cs_vance_head_x`, `cs_vic_head_details_x`,
  `shirt_tattoo` and the same clothes as plr.
- The way in (not done): a hybrid plr.mdl - plr's own model with csplr's `shirt_arm` hands in place of
  `ig_vance_arms`' (or the whole arms), skinned to plr's bones (the thumb on `l_hand`, the fingers on `l_finger`: the
  game's grip animations bend that one), its textures added to plr.xtx - as a mod-loader file (`modloader/<mod>/plr.mdl`,
  docs/MODS.md). Needs a reader / writer for skinned ped `ldm` models (tools/mdlinfo.py reads vehicles only).
- **Every cutscene character has its model there** (2026-11-13): after each `cs<name>.xtx` in GTA3PS2.IMG a gap holds
  an `ldm` model of about twice its gameplay model's sectors (csplr2, cslansm, csphil, csjerry, cslou, csmarty, ...).
  Unlike a gameplay ped's (its data at 0x20: {collision model, clump}, a global table of one render callback, function
  0x12, at the element's +0x24), a cutscene model's data starts with its element group and has no global table: put in
  a gameplay entry as it is it loads but draws nothing.
- **The skinned ped model** (read 2026-11-13): element +0x14 the geometry, +0x2C the animation hierarchy {+0 0x3000, +4
  the bone count, +0x30 the bones: 8 bytes each, {id (0xFF none), index, flags (2 push, 1 pop: the tree), ?}}; geometry
  +0x0C the materials, +0x18 the skin {+0 bone count, +0xC the inverse bind matrices, 64 bytes each}. A vertex's 4
  weights (V4-32) carry the bone index * 4 in their low 10 bits. Bone ids are the game's (24 / 34 the hands, 25 / 35
  the finger(s), 26 / 36 the cutscene's second finger joint, 44-60 the cutscene face). The gameplay plr's hands weight
  **no vertex to the finger bones**: its fingers are one half-open mitten, and every weapon is held by that fixed shape.
- **Cutscene animations: PS2/MOCAPPS2.DIR / .IMG** (2026-11-13): the directory 32 bytes an entry {sector, sectors,
  name[24]}; per cutscene a `.CAM`, a `.CUT` (text: info / offset, `model` - the characters and props, `text` - the
  subtitles' times) and a `.ANIM`, an `anim` resource (ident 0x6D696E61, relocatable like the models). At 0x20 a
  pointer per character to its animation {+0 the sequences, +4 name[20] (csplr, csLou...), +0x1C the sequence count,
  +0x20 the duration (float seconds)}; a sequence 12 bytes {u16 flags (1 rotation, 2 translation, 8 ?), s16 key count,
  the keys, u16 the bone id}; a key 10 bytes - an IEEE half quaternion (x y z w, the bone's rotation in its parent) and
  a half duration - or 16 with 3 halves of translation (flags & 2). The finger bones turn about their own z only (a
  hinge). Vic holds the Beretta through all of UMBB1 with both his finger joints at 43 degrees (his rest pose in the
  model: 0 / 20); relaxed hands spend most of the cutscenes at 20-25. Read by `build/analysis/hdped/work/mocap.py`
  (analysis; the game's data stays out of git).

### 12h. Melee: the near peds, and the peds it could not hit (2026-11-17)

The player's report (2026-11-15): many of the street's peds are intangible to fists, bats and knives while bullets and
cars hurt them. Decompiled with `tools/eedecomp.py` (`build/analysis/decomp/melee.c`, `melee2.c`, `pedvalid.c`) and
measured with `tools/melee_check.py`.

- **CWeapon::FireMelee `FUN_002c1d80`**(weapon, attacker, strike position) tries **only the attacker's near peds**
  (+0x6F8, 10, count +0x77A) and its near objects (+0x720, count +0x778) - no world scan, which is why bullets
  (ProcessLineOfSight) and cars (collision) still hurt the same peds. A candidate is skipped when its entity flags'
  **bit 9** (+0x48; bits 1-3 the type, 4-8 the status, so bit 9 is the first flag: bUsesCollision as in VC) is clear,
  unless it is dead (0x3A) or driving (0x37); then a coarse test (strike position to the ped's position within the
  weapon's radius, weapon info +0x20, plus the model's bounding radius) and the spheres of the shared ped collision
  model (`*0x486560 + 0x60`, offsets not rotated) - or the bone spheres (`FUN_003291b8`) for a fallen / dying ped.
- **CPed::ScanForEntities `FUN_001eeeb8`** fills the near peds one frame in 16 per ped (`(+0x48 >> 54) + frame & 15`):
  every ped of the 80 m world cells around it (cell list +0x24, `FUN_00472698`) within 30 m x the short at `0x4883AE`
  (1), sorted by distance (`FUN_001ef6c0`), the 10 nearest kept. Only **dead** peds are limited (4); peds in a vehicle
  only when its +0x354 is 6 (FireMelee knocks riders off for 6 and 2: the bikes, as read). Every frame it then drops near peds farther than that or for which
  **CPed::IsPedPointerValid `FUN_0020c400`** answers false.
- **The cause**: IsPedPointerValid (and IsPedPointerValid_NotInWorld `FUN_0020c3c8`) took GetHandle's slot and
  compared it with the PS2's 70 compiled in (`sltiu 0x46` / `0x47`). With the port's larger pool (9h) every ped in a slot
  from 70 up was dropped from every near list each frame: never a melee target, and invalid wherever else the game asks
  (AI targets, events). GetHandle `FUN_004701b8` already returns -1 past the pool's size, so both are done in
  `vcs_distance.cpp` against the pool's own size (for 70 slots the answers are the game's); `VCS_PED_VALID=0` puts the
  originals back. Their other callers (`build/analysis/decomp/pedvalid_callers.c`) each forget a ped the check calls
  invalid, so they forgot the high slots' peds too: the tables at `0x4E1B74` (`FUN_00179b58`) and
  `0x4E3464` (`FUN_00181208`), `0x70F324` (`FUN_003c1348`), another walk over a ped's near peds (`FUN_00307550`), and
  `FUN_0020c348` (NotInWorld, then in a vehicle). Measured (`melee_check.py --targets 25 --variant fixed=
  --variant original=VCS_PED_VALID=0`, the police spot, the player's card and settings): before, peds from slot 70 up
  0 / 5 hit and in Vic's near list at 0 / 9 blows - in the world and in their cell's list, 0.8-1.2 m from him; after,
  8 / 11 hit and listed at 14 / 14 (all slots 13 / 18; the misses are peds walking or turning out of the blow, below
  slot 70 as often). The population is unchanged (police spot, 3 minutes: 99-115 peds either way, the bands' near /
  middle counts alike).
- A ped out of the world (+0xE4 empty) is no target either - on the PS2 too. Standing at the police spot 0-7 of ~115
  are, each for under 8 s, all 42 m or more away: the population taking them out (bit 32, the bands past 100-200 m) or
  just making them. Only a teleport puts the player next to one (melee_check does not count those).
- A teleport moves a ped faster than the list follows: right after one the list is empty until the ped's next scan
  frame (up to 16 frames). `melee_check.py` waits for it; the player never notices (walking 30 m takes seconds).
- Not the cause (the first attempt's claims, 2026-11-15, checked and wrong): no limit of 4 living peds in the scan, the
  16-frame scan is the PS2's own (and twice as frequent at 60 fps), and bit 9 is set on the street's peds (every target
  measured had it). That attempt hooked ScanForEntities and FireMelee, wrote CTimer::m_FrameCounter around the call,
  set bit 9 on any ped near the player and moved the strike onto the nearest ped - and edited `generated/` by hand
  and edited `generated/` by hand (never do: the reverts of its commits left those files changed until restored).
- **A gun close to somebody neither fired nor struck** (2026-12-30): SetAttack `FUN_001D0970`(ped, target or 0) asks `FUN_001D23C8`(ped,
  target or 0, player) whether anybody is within 1.1 m (1.6 m with a two-handed gun; `FUN_001D25C0`), within 60 degrees of his front, and if so
  starts a blow (`FUN_001D4320`, state 0x11) in place of the shot. Locked on, the blow hits (18 health). With nobody locked on to it never came:
  the state lasts as long as the button, no animation, no damage, no round used, in every try, with every option of ours off. Why the blow
  is not chosen was not followed further (the move's choice: `FUN_0032A288`, `FUN_00124C20`). Free aim's target is an object, so it is that
  case too. `vcs_aim.cpp` answers "nobody" for the player without a locked ped: he fires. The shot's line (`FUN_002D0870`) starts at the
  muzzle, past somebody 0.8 - 1 m away, so it starts 0.2 m before his centre (from the centre
  itself nothing was hit: his own body, it seems). `VCS_CLOSE_SHOT=0`: the game's, both.

## 12b. Expanded vehicle pool validation & RC driving input (#207)

- **`CVehicle::IsVehiclePointerValid_NotInWorld` (`FUN_003EA008`) & SCM `DOES_VEHICLE_EXIST` (`FUN_003D64C8`, `0x034B`)**:
  Both functions hardcode the original PS2 40-slot vehicle pool (`sltiu 0x29` in `FUN_003EA008`; `(slot - 1) < 0x27` in `FUN_003D64C8`). With `kLargeCars` (`140`), mission vehicles spawned at slot `>= 40` — such as DomestoBot (`$G1517`) in `DIA_C3` when `sub_1e8d` runs `0x034B` after Armando's cutscene — fail `0x034B`, skip unfreeze (`0x0325`), and remain frozen (`ec = 0x40000006`). Hooked in `src/game/vcs_distance.cpp` (`carSlotValid`, `carValidNotInWorld`, `carScriptValid`) to validate against `*(pool + 8)` (`VCS_CAR_VALID=0` fallback; `carvalid` control command).
- **Remote-controlled vehicle keyboard input (`Players[0].m_pRemoteVehicle`)**:
  `src/game/vcs_input.cpp` (`remoteDriveEnabled()`, `VCS_REMOTE_DRIVE=0` fallback) includes active `m_pRemoteVehicle` alongside `pedState == 0x37` so `W`/`S` driving keys operate while controlling DomestoBot / RC vehicles rather than stalling in on-foot mode.

## 12c. Camera-lens Rain Droplets state (`gothamor#212`, `src/game/vcs_droplets.cpp`)

- **Weather & pause/interior/cutscene/shelter state**:
  - `CWeather::Rain` (`0x004CD144`, `float` `0..1`): `0.5` during rain/hurricane, `0.0` in sunny weather.
  - Pause/menu gates: `CTimer::m_UserPause` (`0x004CD2AC`), `CTimer::m_CodePause` (`0x004CD11C`), and frontend pause manager `vcs::frontend::open()` / `*(0x00729480 + 0x40)` (also checked on the render thread via `!f.menu` in `gs_hw.cpp::composeDisplay()`).
  - Cutscene active: `rd32(rd32(0x0048F820) + 0x1C) != 0`.
  - Interior / rain-suppressed zones: `CGame::currArea` (`0x00489F7Cu != 0`) or `*(rd32(0x00486838) + 0x3378) > 0.01f` (timecycle interior flag). Note: `0x006F4DEC` is actually `CCamera::m_fCameraAverageSpeed` (`m/frame`, > 0.5 above ~15 m/s at 30 fps), not an interior flag; checking `0x006F4DEC` previously wiped droplets via `clearDrops()` at high vehicle speeds. `vcs_droplets.cpp` also caps trail spawning below `kMaxTrailCap = 480` within `kMaxDrops = kMaxSend = 640` and uses quadratic ease-out `(1 - lifeFrac)^2` for smooth fade-out.
  - Roof / overhead shelter: mirrors `FUN_003EA5D0(FindPlayerPed())` using `Players[0].m_pPed` (`0x004E4910`), `(rd32(rd32(ped + 0x160) + 0xD0) & 0x800) && rd8(ped + 0x22C) && rd8(ped + 0x22D)`.
- **Water splash triggers (`src/game/vcs_particle_timing.cpp`)**: `CParticle::AddParticle` (`0x001E9078` / `0x001E9040`) notifies `vcs::droplets::notifySplash(...)` when water splash particle types (`26` `SPLASH`, `44` `CAR_SPLASH`, `45` `BOAT_SPLASH`, `50` `PED_SPLASH`, `75` `SWIM_SPLASH`) spawn within `8.0` m (`<= 64.0f` sq) of `TheCamera` position (`0x006F4500`, `kCameraMat + 0x30`).
- **Pre-HUD VBlank note**: VCS at 30 FPS renders 3D only on alternating VBlanks (`Frame::had3d == false` on odd VBlanks, while `composeDisplay()` still blits `shown` onto `*m_display`). `drawDroplets()` must be gated on `!f.menu` (and CPU-cleared droplet state) rather than `f.had3d`, or droplets strobe at 15/30 Hz.

## 12d. Hunter projectiles, `CCollision::TestLineSphere` & R5900 COP1 compare (`willzmkv#103`)

- **Mission `LAN_B6` (`"From Zero to Hero"`) bridge rocket loop:** During the bridge crossing (`state 8`, Hunter model `0x113`), the script fires missiles via `FUN_00180568` (`type = 0x12`) -> `CProjectileInfo::AddProjectile` (`FUN_001809A0`, active slots at `0x4E3460` stride `0x30`, spawned object pointers at `0x72D358`). Because the Hunter's entity flags (`+0x48 & 0xE == 4`) do not match `AddProjectile`'s creator-ignore type check (`== 6`), `owner + 0x854` stays `0`, so the first `CProjectileInfo::Update` (`FUN_00181208`) tests `CWorld::ProcessLineOfSight` (`FUN_0018FC88`, `pIgnoreEntity 0x4CD184 = rocket`) from `oldPos == curPos` right below the Hunter (a zero-length segment, transforming to local `[-0.000, 0.000, -1.500] -> [-0.000, 0.000, -1.500]` against the Hunter's `CColModel`: bbox `[-2.579, -9.315, -1.851]..[2.581, 5.561, 2.596]`, `29` spheres, `18` tris).
- **Why missiles self-detonated at spawn:** `FUN_002B7A10` (`CCollision::ProcessLineOfSight`) first checks the coarse bbox (`FUN_0012A278`, `1` inside) and then loops over the `29` spheres via `FUN_00129D70` (`CCollision::TestLineSphere`, e.g. sphere `[-0.000, -6.360, 0.071, r = 0.610]`). For zero-length segments (`d = end - start = (0, 0, 0)`), `FUN_00129D70` reaches `0x129EB4: div.s $f1, $f1, $f2` (`+0.0f / +0.0f`), where `ps2_fdiv_slow` saturates to `PS2_FLOAT_MAX_BITS` (`0x7FFFFFFF`, host IEEE-754 `NaN`). With host float comparisons (`FPU_C_OLT_S`), `0x129ED4: c.lt.s 1.0f, $f1` evaluated `1.0f < NaN` as `false` instead of PS2's finite `1.0f < +MAX` (`true`), taking `0x129EDC: bc1fl` to return `1` (false hit), immediately calling `FUN_00180FC8` (`reason = 1`) at spawn and launching the Hunter skyward (`Z` past `2900–3068 m` until teleport/state 9).
- **PS2 hardware rule:** R5900 EE COP1 has no NaNs, Infs, or denormals: exponent `255` (`0x7F800000..0x7FFFFFFF`) is finite and ordered largest in magnitude (`-MAX` `0xFFFFFFFF` .. `+MAX` `0x7FFFFFFF`), exponent `0` (any mantissa) compares equal to `±0.0f`, and unordered never occurs. Scan of all generated VCS EE functions showed `FPU_C_OLT_S` (5,236), `FPU_C_OLE_S` (1,227), and `FPU_C_EQ_S` (1,125) (plus `std::max` 486 / `std::min` 549).

## 12e. Issue `#113`: car explosions, RenderWare hierarchy transforms & 128 MB fast RDRAM (`2026-11-25`)

- **`CExplosion::AddExplosion` (`0x002E1140`) & `CExplosion::Update` (`0x002E23A0`)**: `0x0051E510` (48 entries of `0x50` bytes) is `CExplosion::aExplosions`, not vehicle headlight beams (section 4 / section 6j). Suppressing `0x002E1140`/`0x002E23A0` when a vehicle had no driver (`veh + 0x384 == 0`) silenced explosion SFX on unoccupied burning/bombed cars (`willzmkv#113`); `src/game/vcs_distance.cpp` now hooks only `CEntity::Process2dEffects` (`0x003C35A8`) for parked-vehicle coronas (`VCS_LEGACY_EXPLOSION_SUPPRESSION=1` restores the legacy hooks for A/B checks).
- **`RwMatrixMultiply` (`0x002C0A40`) & `RwFrameUpdateObjects` (`0x001B4FB8`)**: RenderWare affine 4x3 matrix multiply (`dst`, `m1`, `m2`, with `#pragma clang fp contract(off)` and full input load before store for in-place aliasing) and recursive frame hierarchy update accounted for ~5.4% of `GameThread` in dense Little Havana views. Native implementations in `src/game/vcs_overrides.cpp` (`VCS_NATIVE_RWFRAME=0` disables; `VCS_NATIVE_RWFRAME_VERIFY=1` compares every call bit-for-bit against guest execution).
- **128 MB fast RDRAM bounds (`PS2_RAM_SIZE`)**: VCS maps no PS2 hardware registers below `PS2_IO_BASE` (`0x10000000`). Raising `g_ps2FastReadLimit` / `g_ps2FastWriteLimit` from `PS2_FAST_RAM_LIMIT` (32 MB) to `PS2_RAM_SIZE - 16u` (128 MB) when read/write watchpoints are inactive (`PS2X_FAST_RAM_32MB=1` restores 32 MB) removes slow-path checks across the `0x02000000..0x07FFFFFF` streaming and HD World arenas (`ps2_runtime.cpp`).

## 12f. Native `CCollision::ProcessColModels` (`0x002B8ED0`) & VU0 rounding (`2026-11-26`)

- **`0x002B8ED0` (`CCollision::ProcessColModels`):** replaced natively in `src/game/vcs_collision_native.{h,cpp}` (controlled by `VCS_NATIVE_COL=0`, verified against guest execution via `VCS_NATIVE_COL_VERIFY=1`). Calls local-register SSE VU0 collision helpers (`vuSphereTriangleTest`, `vuSphereTriangleHit`, `vuSegmentTriangleHit` in `src/game/vcs_vu0_native.cpp`) on unpacked `int16_t` triangle vertices and normals, eliminating R5900/VU0 context copies and VU0 program dispatch overhead.
- **Cold normal-cache / pointer safety fallback:** falls back cleanly to guest `0x002B8ED0` only when a `CColModel` triangle list has `numTris != 0 && pNormals == 0` (cold LRU normal cache) or out-of-range pointers.
- **VU0 microprogram MXCSR rounding (`RC = 3` vs `RC = 0`):** `PS2Runtime::executeVU0Microprogram` (`third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_runtime.cpp:2171-2174`) runs VU0 microcode with **round-toward-zero** (`MXCSR RC = 3`, `(csr & ~0x6000u) | 0x6000u`), whereas EE code runs under host round-to-nearest-even (`RC = 0`). Matching that with `Vu0RoundGuard` around VU0 triangle tests while collecting sphere-hit distances and running `FPU_SUB_S` outside the guard (in EE rounding) eliminated `1..57 ULP` mismatches in `lineT` and achieved `0 diffs` across 65,536 verified calls (`[col-verify] checked=65536 diffs=0 fallbacks=18`).

## 12g. Native RSL/RW submission & RenderWare object internals (Passo 2.1, `2026-11-26`)

- **`clumpRender` (`FUN_002C0270`) `rpATOMICRENDER` gate:** bit `0x04` at `atomic + 0x02` (`rd8(rdram, atomic + 2u) & 4u`) gates the entire atomic draw including `dispatchAtomicCallback` (`beql $v0, $zero, label_2c02f0`); skipping only LTM updates while still invoking callbacks draws hidden/damaged/LOD vehicle/ped parts.
- **`uvSet` (`FUN_00317D48`) & `kUvMtxInitFlag` (`0x00520F80`):** guest `FUN_00317D48` skips UV matrix upload when `envObj + 0x00`/`+0x04` already match `(uScale, vScale)`, initializing `kUvMtxInitFlag = 1` on first real update. Native `uvSetImpl` must check `kUvMtxInitFlag == 0` *before* writing `envObj + 0x00/0x04` (routed consistently via `invokeUvSetHook`), otherwise falling back to `FUN_00317D48` reads the freshly written values and leaves `0x00520F80 == 0` forever.
- **`setupLights` (`FUN_001A73E0`):** when `!(flags & 8u)`, guest calls `resetLights` (`FUN_001A7038`); when `(flags & 8u)`, it conditionally calls `setLightAmbientGlobal` if `kAmbientEnableFlag != 0u` and *unconditionally* emits `setLightSpecGlobal` (`FUN_001CED88`) from `kOverrideAmbientRgb` (`0x004E5BB8`).
- **Packet/state parity details (`FUN_003298D8`, `FUN_002F62B8`, VU0 `0x0032E440`):**
  - `FUN_003298D8` upload-header BST (`0x006EE3F0` root, pool `*0x488760`, used `*0x4CD58C * 0x70`) and `renderSys` `0x1C/0x20` mutate during tag emission; parity snapshots must restore them before guest replay.
  - `FUN_002F62B8` leaves unused mip slots (`>= 1 + MXL` from preceding `TEX1_1` `0x14`) uninitialized on stack when constructing GS `0x34..0x37` (`MIPTBP1/2`), and `drawModel` emits a `FLUSHE` (`0x10000000`) word in `vif2` before the GIF tag.
  - `FUN_0032E440` (VU0 norm3 / directional light helper used in EE) runs under host round-to-nearest-even (RN), not VU0 RZ.
- **`CheckpointDeferGuard` (`EeScheduler::checkpointDue`):** native C++ hooks calling bounded guest sub-calls (`FUN_003298D8`, `FUN_002F8710`, etc.) mid-packet must bracket those calls with `ps2PushCheckpointDefer()` / `ps2PopCheckpointDefer()`, preventing mid-packet `g_checkpointUnwind` aborts while retaining cycle accounting and interrupts.
- **`GuestSpFrame` (`vcs_rsl_render_native.cpp`):** `entityRenderImpl` (`-0x20`), `clumpRenderImpl` (`-0x30`), `atomicRenderImpl` (`-0x1E0`), `stripRenderImpl` (`-0x60`), `texBindImpl` (`-0x10`), and `texApplyImpl` (`-0x60`) reserve their exact MIPS `$sp` frame depth across nested `vcs::rslworld` hooks (`callWrapped(..., 0u)`), preserving `sp < g_captureSp` in `vcs::rslworld::settleIm2D` so pending `Im2D 2FB690` captures do not terminate prematurely and split subsequent binds/models into extra `Item`s.

## 12h. Native `CRenderer` / `CVisibilityPlugins` / world culling internals (Passo 2.2, `2026-11-26`)
- **`vcs::renderer::install` (`src/game/vcs_renderer_native.{h,cpp}`):** installs 44 hooks covering `CRenderer`, `CVisibilityPlugins`, sphere/frustum/box culling, and world sector scanning (`VCS_NATIVE_RENDERER=0` disables; `VCS_NATIVE_RENDERER_VERIFY=1` runs dual execution and logs mismatches).
- **World sector grid & scan (`0x0035E620` `scanWorldImpl`, `0x0035C310` `scanWorldWrapperImpl`):**
  - Sector grid scale is **`1/80 m` (`0.0125f`, `0x3C4CCCCD`)** in `toSectorXY`, top-down box clip, and the `farClip > 300.0f` BigBuilding triangle scan (not `1/40 m` / `0.025f`).
  - `idxA` selection reads camera `at.z` at `camMat + 0x28u` (`0x35e8b4`), not `up.z` (`+ 0x18u`).
  - `scanWorldWrapperImpl` must restore caller saved registers (`$s0..$s7`, `$fp`) via `bak.restoreSavedOnly(ctx)` on fast-path return as well as fallback.
- **`0x0035EFD8` `setupEntityVisibilityImpl`:**
  - `camBase = 0x006F44D0`, `modeOff = rd8(camBase + 0x50) * 0x270`: the camera-target check at `0x35F2BC..0x35F300` runs only when `camType (camBase + modeOff + 0x70) == 0x10` and `vehPtr == 0u`, and reads the target entity pointer at `camBase + modeOff + 0xE4u` (`0x74($a2)` relative to `camBase + modeOff + 0x70u`).
  - For `miType == 3u`, updates visibility byte only when `rVt != 0u`, and when `rVt == 0u` jumps straight to distance calculation with `s5_isVehicleOrType = 0`.

## 12i. Cutscene `SET_CHAR_VISIBLE` bit 51 & `CClouds::Render` Moon (`2026-11-27`)
- **`op_0200` (`0x00416630`) vs `CPed::Render` (`0x00201300`) / `CPlayerPed::Render` (`0x0023A2C8`):** `SET_CHAR_VISIBLE(ped, FALSE)` clears `entity + 0x48` bit 19 (`~(1ULL << 19)`) and sets bit 51 (`1ULL << 51`). Only `CPlayerPed::Render` checks bit 51 before reaching `CEntity::Render` (`0x003C3E58`); non-player `CPed::Render` does not, so hidden non-player `CPed` models (such as cutscene dummy `L19` in `ch_mart` `MAR_A3`) render if scanned. `vcs_script_fixes.cpp` (`pedRenderVisibilityFix`, toggle `VCS_CUTSCENE_VISIBILITY_FIX=0`) adds the bit-51 early return on `0x00201300`.
- **`CClouds::Render` (`0x0018CE80`) Moon gate & Hor+ scaling (`vcs_display.cpp`, `VCS_MOON_FIX=0`):** calls `FUN_0039FED8` (`0x0018CF44`, return `0x0018CF4C`) before Moon setup, tests `fabsf(Hours*60 + Minutes + Seconds/60 - 180.0f) < 180.0f` (hiding the Moon from dusk until midnight), zeros alpha whenever `CloudCoverage` (`0x004CD2C8`) or `Foggyness` (`0x004CD14C`) hits `1.0f` (`weather=1, 2, 3, 5, 6`, plus `CWeather::Update` `0x3E3D10..0x3E3D64` checking `OldWeatherType` `0x004CD29E` twice and pinning `0x004CD14C = 1.0f` across the entire transition hour after `weather=3`), and sizes `RenderOneXLUSprite` (`0x003A03A8`, called at `0x0018D1AC`) from `CalcScreenCoors` (`0x0039FC48`) `outW` without correcting for Hor+ `aspectWidening()`. `drawFixedMoon` (matching unique return PCs `0x0018CF4C` / `0x0018D1AC` under `CheckpointDeferGuard` rather than a thread-local flag, immune to `EeScheduler::checkpointDue` unwinds) renders across `19:00..06:00` (peak `180 * (1 - 0.40*fog) * (1 - 0.35*rain) * (1 - 0.35*cloud)` across `20:30..05:00`) with `halfW = halfH * (640.0f / 448.0f) / ((4.0f / 3.0f) * aspectWidening())`.
- **The Moon's size while driving (2026-12-24, the player's report):** three things changed it. (1) `RenderOneXLUSprite` (`0x003A03A8`) cuts each corner to a whole pixel of 640x448 (`Im2D` vertices are s16), so width and height moved by one, each on its own. (2) `CalcScreenCoors` (`0x0039FC48`) gives `448 / depth` along the camera's direction, so the disc grew towards the sides. (3) `CCam` `+0x1A8` from `TheCamera` (`0x006F4678`, per camera `0x270`) is `tan(35 deg) / tan(FOV / 2)`: a fast car's camera opens from 70 to 80 degrees, 0.84. Now its size comes from the distance (always 101.1), the factor only counts above 1 (scopes), and the packet `FUN_002FB690` has just written gets corners in sixteenths of a pixel. Driven down the avenue: width 62 to 106 pixels and 171 changes in 1,065 frames before, one size after. `VCS_TRACE_MOON=1` logs both. Stars and the game's coronas still go through (1); the coronas' width under Hor+ is corrected since 2026-12-27 (9k).

## 12j. Double-buffered DMA packet buffer expansion (`0x00520F90` -> `2 x 2 MB`, `2026-11-28`)
- **PS2 limit & PC overflow (`0x00520F90` / `FUN_00476770` / `FUN_00478628`):** the guest DMA packet object at `0x00520F90` allocates two alternating `0x000E6670` (`~921 KB`) halves inline starting at `+0x20` (`0x00520FB0` and `0x00607620`). Under 21:9 + `VCS_HD_RADIUS=3` + `VCS_VIEW_DISTANCE=1000` + `VCS_SECTOR_EXTEND=650` while driving at high speed (`194 km/h`), per-frame packet traffic hits `933..952 KB` (up to `1446 KB` under `VCS_RSL_ITEMS=0`), crossing guest cutoff thresholds (`FUN_00478628 <= 0x12BFF` / `<= 0x50` or high `FUN_00476770` usage) and causing massive single-frame sector/prop dropouts (`74–86` missing sectors in `[hdworld-drop]`).
- **Expanded upper-RDRAM layout (`src/game/vcs_memory.{h,cpp}`, `VCS_PACKET_BUFFER_EXPAND=0` disables):** redirects `0x00520F90`'s two data halves to `0x07800000..0x07BFFFFF` (`kPacketBufferBase`, `kPacketHalfBytes = 0x00200000u`, `2 x 2 MB` between `kPacketHeapBase`/`kPacketHeapSize` at `0x07000000..0x077FFFFF` and `vcs_world_hd_coronas` at `0x07C00000`) via hooks on `0x00317C38u` (`beginPacketHalf`), `0x00272268u` (`kickPacketChain` when `$ra == 0x00317A44u`), `0x00476770u` (`packetUsedHook`, skipped if `VCS_TRACE_PACKETS` is set so `tracePacketUse` in `vcs_overrides.cpp` runs), and `0x00478628u` (`packetRoomHook`). `packetGuestUsed()` scales usage below the last `512 KB` (`0x00080000u`) and maps `1:1` (`0x000E6670 - avail`) inside the final `512 KB`; host packet walkers/builders (`vcs_rsl_render_native.cpp`, `vcs_rsl_native.cpp`, `vcs_rsl_world.cpp`, `vcs_world_hd.cpp`, `vcs_world_detail.cpp`, `vcs_renderer_native.cpp`, `rsl_trace.cpp`, `rsl_shadow.cpp`) use `activeHalfBounds`/`halfBoundsForAddr`/`inPacketBuffer`/`PS2_RAM_MASK` instead of `0x520FB0..0x6F1000` bounds and `0x01FFFFFFu` 32 MB masking. Note: `sectorHook` (`0x002409C8`) intentionally keeps `g_caching`/`g_materialCaching` open until `modelHook` (`0x002F7D58` calls `settleIm2D` before clearing `g_caching`) or the non-caching `0x00241168` fallback so neither tail bytes nor `EeScheduler` checkpoint unwinds corrupt cached sector DMA chains with `MARK`/`NEXT` tags.

## 12k. `GameThread` Native Invariants & Frame Lead Pacing (`2026-11-30`)
- **`PS2X_FRAME_LEAD` default (`0`) & `RenderWorker` contention:** in `ps2xRuntime/src/lib/ps2_runtime.cpp`, leaving `PS2X_FRAME_LEAD=1` enabled caused `waitNextFrame` to treat `gsHwFrameBuildNs() ~ 3 ms` as permanent `hasSlack` (`<= 75%` of `10 ms` at `100 fps`), waking `GameThread` early to overlap with `UploadFrame`/`RenderWorker` submission (`+0.88..+1.09 ms`). Default is now `0` (`=1` slack-checked / `=2` forced opt-in).
- **`vu1v::fused` normalization invariant (`ps2_vu1_compiled.h`, `vcs_vu0_native.cpp`):** `vu1v::fused<0xFu, false>(c, a, b)` on clean operands returns a value already guaranteed to have exponent in `[1..254]` or exact signed zero (`+-0.0f`), so chaining `fused(acc, ...)` directly without intermediate `vu1v::operand(acc)` preserves bit-exact parity (`0 differed` across `4.68M` `0x0EB8` and `4.08M` `0x0CF8` verified calls).
- **`sectorHook` / `drawableNow` (`vcs_world_hd.cpp`) & `resolveItems` (`vcs_rsl_world.cpp`):** `fromBuiltList(record)` is only inspected by `drawableNow` when a geometry/texture check fails (`why != nullptr`), and `table.arena.reserve(start + bytes)` before the `RefOp` assembly loop keeps `table.arena.data() + it.prefixAt` valid without `resize()`'s `o_memset` zero-fill; similarly `RpHAnim` node frame pointers in `vcs_anim::statesApart` cannot be assumed sorted (use stack cache `frames[128]` with unsliced fallback rather than `std::sort`).
- **RSL world `skipPosOnReplay` vs external `vu[52].x` (`0xDE` vs `0xE9`) (`2026-12-13`, `vcs_hle_world.cpp` / `vcs_rsl_world.cpp`):** static world `REF` blocks record into `vcs::rslworld::g_recordings` without capturing external absolute VU1 qword `52.x` (`0xDE` = wholly inside frustum / skip clip test vs `0xE9` = partially outside / run `clipTest`), which the EE flips dynamically per-draw/per-frame. Recording a distant road slab or building while `52.x == 0xDE` set `WorldMesh::skipPosOnReplay = true` (`vcs_hle_world.cpp:3551-3553`), causing `vcs::rslworld::replay` to omit `pos` UNPACKs later when the player drove near and `52.x` flipped to `0xE9`; `drawNative`'s `clipTest` loop (`loadI(vu, posBase + i)`) then read stale VU1 data, computed `all != 0u`, and falsely culled visible Downtown roads (`-748.78, 88.84`) and Little Haiti buildings (`-977.95, 16.04`). Fixed (`VCS_RSL_SAFE_SKIP_UNPACK=0` reverts to old behavior; `VCS_RSL_SKIP_UNPACK=0` disables all unpack skipping) by never setting `skipPosOnReplay` when `safeSkip` is enabled, restoring skipped unpacks via `flushMeshFallback()` before `vcsclip::clipWorld` or `drawNative`'s VU-memory fallback, and preventing `annotateSkippableUnpacks` from skipping any UV/color range that overlaps `pos - 1` (header) or `[pos, pos + max(count, 6))`.

## 12l. Boot, loading screens, save-load message loops & `DelayThread` polls (`2026-12-14`, Task 3.2)
- **No spinning priority-127 idle thread in VCS (`SLUS-21590`, verified by scanning all callers of `CreateThread` `0x004674A0` in `generated/ee/`):** the only `CreateThread` call sites are MPEG playback (`FUN_0040DD30` at `0x40DEDC` / `0x40DF38`, skipped when `VCS_SKIP_MOVIES=1`) and the SIF RPC server thread (`FUN_00450A40` at `0x450A8C`, entry `0x004509D8`, priority `0x68`, which blocks inside `sceSifRpcLoop` `0x0046B328`).
- **Synchronous boot loading bar (`FUN_0021DF88`, `FUN_003B9B60` `CGame::Initialise`, `FUN_0021E170` `LoadingScreen`):** `FUN_0021C928` (`main`) -> `FUN_0021C5E8` -> `FUN_0021CA70` (movies) -> `FUN_0021CAD0(0)` (2 legal splash frames via `0x21E170`) -> `FUN_003B9AE0` -> `FUN_0021ED88` (`TheGame`) -> `FUN_003B9B60` (`CGame::Initialise`, resets progress float `*0x486E04` in `FUN_0021DF88` and invokes `FUN_0021E170` synchronously 14 times across init milestones) -> main frame loop `FUN_0021E950` (`0x21EE38`). Unlike San Andreas, VCS has no timed 36 s loading render thread.
- **Fixed-frame save-load / new-game splash loops (`FUN_003BA478` -> `FUN_003B6918`):** all five call sites of `FUN_003B6918(frontend, msg, 1)` (draws centered text + `FUN_0021DAD8(1)` -> `WaitVBlank`) live inside `FUN_003BA478` (`ReInitGameObjectVariables` / auto-load / Load Game):
  - `0x003BA5D8` (`$s0 = 39..0`, 40 frames: "Loading...") and `0x003BA618` (`$s0 = 39..0`, 40 frames: "Starting New Game...");
  - `0x003BA6F8` (`$s0 = 69..0`, 70 frames: "Load Successful!");
  - `0x003BA788` / `0x003BA840` (`$s0 = 69..0`, 70 frames: save-load error messages, intentionally kept full duration).
  Because `FUN_003B6918` saves/restores `$s0` (`0x40($sp)`), `src/game/vcs_loading.cpp` (`VCS_LOADSCREEN=0` disables) uses a Rule 2 before-only hook setting `$s0 = -1` on the three normal loops so 1 full frame renders cleanly (preserving lazy GXT init at `0x48A2A0`) and the loop exits immediately on return, saving 108 frames (~4.16 s wall time on Fort Baxter cold boot).
- **`DelayThread(1000)` poll call sites (`FUN_00468318` = `CreateSema` + `SetAlarm` + `WaitSema` + `DeleteSema`):** `0x00241208` (`FUN_002411D0` stream wait), `0x002A63F8`/`0x002A6408` (`FUN_002A6330` sound init wait), `0x002207F8` (`FUN_00220778` sync read wait), `0x00221398` (`FUN_00221368` async wait), and `0x00221508` (`FUN_002214B8` stream channel wait). Under `VCS_IDLE=1` (default; `0` original, `2` deadline-jump), `vcs_loading.cpp` executes `EeScheduler::idleStep(mode == 1, min(usec, 1000))` directly and returns `KE_OK`.

## 12m. `CEntity` / `CPhysical`, `CSector`, `CPopulation::AddPed` & RSL object lifecycle (`2026-12-14`, Task 3.3)
- **`CEntity` & `CPhysical` layout (verified from `FUN_0018F8F8`, `FUN_00346D08`, `FUN_00347348`, `FUN_00347D20`, `FUN_003562C0`, `FUN_003C2B88`):**
  - `+0x00..+0x3F`: embedded `CMatrix` (`right +0x00`, `forward +0x10`, `up +0x20`, `pos +0x30`); `+0x40`: optional external `RslMatrix *` (`rwObj->node + 0x10`); `+0x48`: `uint64_t` flags (`m_nType = (flags >> 1) & 7`: `1=building, 2=vehicle, 3=ped, 4=object, 5=dummy`; bit `0x00800000` = `bIsBIGBuilding`); `+0x50`: `RslObject *m_pRwObject`; `+0x54`: `uint16_t m_nScanCode`; `+0x56`: `int16_t m_nModelIndex`; **`+0x5C`: `vtable *`** (NOT `+0x00` like SA; `+0x08` = `Add()`, `+0x2C` = `GetBoundRect()`).
  - `CPhysical` velocities & lists: `+0x70`: `m_vecTurnSpeed`, `+0x80`: `m_vecFrictionMoveSpeed`, `+0x90`: `m_vecFrictionTurnSpeed`, `+0xD0`: `m_fMass`, `+0xE4`: `CEntryInfoNode *m_pEntryInfoList` (`0x14` bytes: `{+0x00 listPtr, +0x04 ptrNode, +0x08 sector, +0x0C prev, +0x10 next}`), `+0xE8`: `CPtrNodeDoubleLink *m_pMovingListNode`, **`+0x140`**: `m_vecMoveSpeed` (clamped `[-4, 4]` in `ApplyMoveForce` `0x00347D20`; kinematic `CObject`s such as the 12 Ferris Wheel carriages briefly receive large 1-frame placement speeds on spawn).
- **World pointer lists (`FUN_001943B8`, `FUN_0018F8F8`, `FUN_00243350`, `FUN_00347348`, `FUN_00347C28`, `FUN_0035FAE8`):**
  - **`CPtrNodeDoubleLink` (`0x0C` bytes, `FUN_0010B548(0xC)`):** `{ +0x00 item, +0x04 prev, +0x08 next }` (`next` is `+0x08`, unlike SA's `+0x04`).
  - `*0x00486464` -> `CWorld::ms_aSectors`: `50 x 50 = 2500` `CSector` structs, stride `0x38` (all 14 `CPtrNodeDoubleLink` list heads at `+0x00..+0x34`, including `+0x04` `m_buildingsOverlap` verified in `FUN_001944B8` -> `FUN_001946B8`).
  - `*0x0048646C` -> `CWorld::ms_bigBuildingsList[4]` (**4** level lists, verified in `FUN_00243350` at `0x24347C: slti $v0, $a0, 0x4` — NOT 8).
  - `0x004E4AA0`: `CWorld::ms_listMovingEntityPtrs` (direct `CPtrList` head).
  - Key entry points: `0x0018F8F8` (`CWorld::Add`), `0x0018FA50` (`CWorld::Remove`), `0x001933C0` (`CWorld::Process`), `0x00347348` (`CPhysical::Add`), `0x00347660` (`CPhysical::Remove`), `0x00347740` (`CPhysical::Move`), `0x0034A220` (`CPhysical::CheckCollision`), `0x0034A2B8` (`CPhysical::CheckCollision_SimpleCar`).
- **`CPopulation::AddPed` (`0x002B2908`, `pedType $a0, modelId $a1, CVector *pos $a2, bool $a3`):** `$a1` is the model only for the types whose class takes one (4, 5, 7-15, 18, 20); for a policeman (6) it is the **cop type 0-6** and types 16 / 17 ignore it (9h, "A policeman without a model"). The switch covers `pedType in [4, 20]` (default returns `0` cleanly via `0x2B2FD8`); `modelId == 0` is **valid** (`FUN_002D85C8` substitutes the player model), while `modelId < 0` or `>= *(0x004CD10C)` or invalid `pos` pointer (`$a2`) would fault.
- **RSL `RslNode` & `RslObject` lifecycle (no global `_rwFrameSyncDirty` list or `ms_rwObjectInstances` LRU in VCS):**
  - `RslNode` (`0x9C` bytes): `+0x03` dirty flags (`bit 0` root subtree dirty, `bit 1` LTM dirty), `+0x04 parent`, `+0x10..+0x4F modelling`, `+0x50..+0x8F ltm`, `+0x90 child`, `+0x94 sibling`, `+0x98 root`. Sync entries: `0x001B50B0` (`RslNodeGetLtm`) -> `0x001B5040` (`RslNodeSyncRoot`) -> `0x001B4FB8` (`RslNodeSyncRecursive`, natively accelerated by `rwFrameUpdateNative` unless `VCS_NATIVE_RWFRAME=0`).
  - `RslObject` (`entity + 0x50`) handoff (`CObject::CObject(CDummyObject*)` `0x00102BA8`): `0x003C2B88` (`AttachToRwObject`), `0x003C2CA8` (`DetachFromRwObject`), `0x003C2D98` (`CEntity::DeleteRwObject`), `0x0022C8C8` (`CObject::DeleteRwObject`), `0x0039FAE8` (`RslElementDestroy`), `0x002C0178` (`RslElementGroupDestroy`). Guarded by `src/game/vcs_physguard.{h,cpp}`, `src/game/vcs_spawnguard.{h,cpp}`, and `src/game/vcs_rwcheck.{h,cpp}` (all strictly Rule 2 before-only).

## 12n. Long-session `float32` clock math & `CTimeCycle` layout (`2026-12-14`, Task 3.4)
- **Camera vs spline `CTimer::m_snTimeInMilliseconds` (`0x004CD104`) arithmetic:**
  - Unlike San Andreas, VCS's `CCamera::Process` (`0x00378DD8`: `0x379458`, `0x37AC60`) and `CamShake` (`0x00376988`, `0x00376A28`) already perform exact 32-bit unsigned integer subtraction `subu (now - start)` before `cvt.s.w`, so camera blends/shakes do not quantize at high save uptime.
  - The functions that DO convert `now` and `startTime` to `float32` before subtracting (losing 1 ms precision above `2^24 ms` ~ 4.66 h) are the three pure-leaf scripted spline/path interpolator helpers (object fields: `+0x70` `int32_t startTime`, `+0x74` `int32_t duration`, `+0x84` `float length`, `+0x88` `float speed`, `+0x90` `float progress`):
    - `0x0047FC60` (`FUN_0047FC60(obj)` -> `$f0`): `(float(now) - float(startTime)) / float(duration)`.
    - `0x002D1D90` (`FUN_002D1D90(obj)`): `obj->startTime = int(float(now) - float(duration) * obj->progress)`.
    - `0x002D1230` (`FUN_002D1230(obj, newSpeed)`): clamps `speed = max(0.01f, newSpeed)`, recomputes `duration = int((length / speed) * 1000.0f)` and `startTime = int(float(now) - t * float(newDuration))`.
    - Inline float32 progress call sites feeding `0x002D16A8` (`FUN_002D16A8(obj, float t, ...)`): `$ra = 0x00433A78` (`FUN_00433918` @ `0x433A70`), `$ra = 0x00431768` (`FUN_00430290` @ `0x431760`), and `$ra = 0x00431C50` (`FUN_00430290` @ `0x431C48`) recompute `$f12 = (float(now) - float(obj+0x70)) / float(obj+0x74)` inline (excluding `0x001545F8` in `FUN_001544E8` which passes a loop float); `FUN_00433918:151-174` also checks segment end via `float(start + dur) <= float(now)` (at most +/-16 ms completion edge shift at 124 h).
  - Handled by `src/game/vcs_timing_scriptcam.{h,cpp}` (`VCS_SCRIPTCAM60=0` disables; control command `scriptcam [0|1|reset]`) via strictly Rule 2 pure-leaf full replacements (`0x47FC60`, `0x2D1D90`, `0x2D1230`) plus a before-only `$f12` override on `0x2D16A8` gated to those 3 return addresses, using `int64_t`/`double` ONLY when `now >= 2^24 ms` (or `|startTime| >= 2^24`), leaving `< 4.66 h` runs bit-identical to original guest FPU execution.
- **`CTimeCycle` current colour set (`*0x00486838`, verified from `FUN_001CCEC0`, `FUN_001CCF20`, `FUN_003BA8D8`):**
  - Called from `CGame::Process` (`0x003BA8D8`) at `0x003BAC10: jal 0x001CCEC0` (`CTimeCycle::Update(*0x00486838)`), immediately followed by `0x003BAC18: jal 0x0040CE30` (`$ra = 0x003BAC20`).
  - `0x001CCEC0` skips `0x001CCF20` unless `0 < *(float*)(tc + 0x3378) < 1` (interior blend: every frame) or `(*(0x004CD124) & 0xF) == 0` (`CTimer::m_FrameCounter`: every 16 frames).
  - Exact statically verified current-colour-set fields inside `*0x00486838` (`+0x3280..+0x3364`):
    - **30 `float`s:** `+0x3280..+0x32B8` (15 ambient/directional RGBs), `+0x32F8..+0x3300` (sun/sprite sizes & brightness), `+0x330C`, `+0x3310`, `+0x331C` (farClip, fogStart, ground light), `+0x3344..+0x3364` (9 water/blur/radiosity floats).
    - **26 `int32_t`s:** `+0x32BC..+0x32D0` (SkyTop/SkyBottom RGB via `cvt.w.s + swc1`), `+0x32D4..+0x32DC` (FogColour RGB via `sw`: `(SkyTop + 2*SkyBottom)/3`), `+0x32E0..+0x32F4` (SunCore/SunCorona RGB), `+0x3314..+0x3318`, `+0x3320..+0x3340` (LowClouds / FluffyCloudsTop / FluffyCloudsBottom RGB).
    - **3 `int16_t`s:** `+0x3304`, `+0x3306`, `+0x3308` (ShadowStrength / LightShadowStrength / PoleShadowStrength; `+0x330A` is 2-byte padding).
    - **State fields left untouched:** `+0x3368` (`m_CurrentStoredValue`), `+0x336C`, `+0x3370`, `+0x3374`, `+0x3378` (`m_ExtraColourInter`).
  - Handled by `src/game/vcs_timecyc.{h,cpp}` (`VCS_TIMECYC_HYST=0` disables; control command `timecyc [0|1|reset]`) using two strictly Rule 2 before-only hooks (`0x001CCF20` sets per-frame recalc flag; `0x0040CE30` gated on `$ra == 0x003BAC20` applies `TimeCycleHysteresis`).

### 12k. Dismemberment: what the game kept, and Enhancements > Combat > Dismemberment (2026-12-29)

`src/game/vcs_gore.cpp` (`VCS_GORE`, off by default), `tools/gore_check.py`. Read from the recompiled code and checked in the
running game.

- **The game still has GTA III's dismemberment, switched on**: the flag `0x489F80` (nastyGame) is 1 (set by `FUN_0021C980`).
  `FUN_001D8C20` = CPed::RemoveBodyPart(ped, node, direction): 16 x particles 0x51 and 7 at the node's bone, ped +0x786 (s8) =
  the node that bleeds, and for the head (node 2) the headless flag, bit 0x400000 of +0x1C8. CPed::PreRender `FUN_00200660`
  scales a headless ped's head bones to nothing; limbs only bleed, they never come off.
- **Who calls it**: CPed::InflictDamage `FUN_001D7940` (ped, attacker, weapon, piece, direction 0-3, ?, f12 damage). The jump
  table by weapon is at `0x4A9BB0` (48 entries). Guns: rifles 28-31 and the M249 34 always, the shotgun 21 1 in 8, the rest 1 in
  16, never with +0x1D0 bit 9; the hit is then deadly whatever its damage. Explosions (12, 15, 18, 32, 44) that kill: each of
  nodes 3, 8, 2, 4, 7 on a coin's toss.
- **Pieces to nodes** (table `0x4A9C70`): 0 chest, 1 belly, 2 left arm (node 3), 3 right arm (4), 4 left leg (7), 5 right leg
  (8), 6 head (2). Nodes to bones: `FUN_003A8270`: 2 -> 5, 3 -> 32, 4 -> 22, 7 -> 41, 8 -> 51.
- **A ped's bones**: clump +0x50, its first atomic (link - 0x1C), the hierarchy at atomic +0x2C: +4 the count, +0x28 the world
  matrices (64 bytes each), +0x30 the bones {id, index, flags 2 push / 1 pop}. Each draw copies them (times the inverse bind
  matrices) into its packet, so changing them between two CEntity::Render calls draws the same ped in two poses.
- **How parts come off**: the body is drawn with the part's bones shrunk into the joint; before it, the same ped once more for
  each part, all the other bones shrunk into the joint and the part's own at its place. Shrinking each bone into its own place
  instead would stretch the skin between them. The part's way (thrown, one bounce, level at rest) is worked out from the game's
  clock, so it is the same at any frame rate. It is drawn with its ped: it leaves when the body does,
  and when the game leaves the body out of the picture. The cut shows the skin or the clothes, no flesh.
- **Blood on the ground**: `FUN_003898E8` = AddPermanentShadow (type, texture `*0x489190`, position, intensity, r, g, b, ms;
  f12-f15 the two axes, f16 the depth, f17 the scale), 48 at most in the game. `FUN_001967F8` = the ground below (x, y, z).

### 12l. Playing San Andreas animations on the game's peds: Enhancements > Combat > Executions (2026-12-29)

`src/game/vcs_executions.cpp` (`VCS_EXECUTIONS`, off by default), `tools/exec_check.py`. Checked in the running game.

- **The skeleton is San Andreas's**: 25 bones with its numbers and parents (0 > 1 > 2 > 3 > 4 > 5 > 6; 4 > 31-35 and 21-25; 2 > 41-43 and 51-53;
  two 255 without a number at the feet; no 7, 8, 26, 36, 44, 54). Vic's idle against `idle_stance` of San Andreas's ped.ifp: most bones within 15
  degrees. Not the same: 6 (the jaw, 116 degrees off) and 25 / 35 (the
  fingers, 69 / 35); the mod's keys for them never change, and used here they twist mouth and fingers, so these keep the game's own pose. A key's quaternion (x, y, z, w) is used as it is: matrix rows = right, forward, up; world = key x parent.
- **The root** (bone 0) is relative to the ped's matrix; its first row is the ped's forward. Its height is 0 at the ped's
  origin, about 0.9 m over the ankles.
- **The mod's files**: `.ifp` is ANP3; the root's keys in it hold only the height. The way over the ground is in the `.root` file: "MHR1", a
  count, then name (24 bytes), places, rate (30.0), x y floats. Each ped's is in his own start frame; the attacker starts `Behind` metres
  behind the victim, facing the same way, and `PlayerEnd` is in the attacker's frame. Without `.root` the two do not touch.
- **Where the pose goes in**: over the world matrices at the start of PreRender `FUN_00200660` (which reads them, then works
  the bones out anew: writing there alone shows nothing) and of CEntity::Render `FUN_003C3E58`; the weapon in the hand and the shadow follow. A ped's place: matrix +0, position +0x30, speed +0x140, rotation +0x8E0 / +0x8E4.
- `FUN_001908C0` = CWorld::ProcessLineOfSight(from, to, colpoint, entity *, t0 buildings, t1 vehicles, t2 peds, t3 objects, the rest on
  the stack from sp + 0, 8 bytes each); the hit's place is the colpoint's first vector.
- The camera is written where the free camera writes it (12b), after the CCam's update.

### 12m. Crouching: all of Vice City's is still there, walking and rolling are ours (2026-12-29)

`src/game/vcs_crouch.cpp` (`VCS_CROUCH`, on by default), `tools/crouch_check.py`. From the decompiles against reVC's CPed, then
checked in the running game.

- **`FUN_00286578` = CPad::DuckJustDown, compiled to `return 0`.** That is all the PS2 lacks. The player's control calls it twice a frame in
  `FUN_00233C80`, `FUN_00233FF0` and `FUN_00235D30`, as Vice City does: to crouch, else to stand up.
- Ped flags (u64 at +0x1C8): bit 45 bIsDucking, bit 44 bCrouchWhenShooting. +0x6E0 the crouch's timer (60 s). +0x8D4 the move
  state (5 sprinting).
- `FUN_0030A150(ped, ms, force)` SetDuck, `FUN_0030A318` Duck, `FUN_0030A468(ped, clear timer)` ClearDuck. Animations: 0x99 duck down,
  0x9A duck low, 0x9B duck with a weapon; in a weapon's group 0xD6 fire, 0xD7 crouched fire, 0xD9 crouched reload.
- Weapon info +0 flags: 0x20000 crouched fire (all guns 19 - 31), 0x8000 reload; +0x50 / +0x54 / +0x58 the crouched loop start, end and fire point.
  `FUN_00476098(info, flag)` tests one. `FUN_00215868(blend, ped, clump, group, id)` BlendAnimation, `FUN_002159A8(ped, clump, id)` finds one.
- **A bug nobody met on the PS2**: after a crouched shot the game puts 0x9B straight at its end (`FUN_0018EB70`, SetCurrentTime). The keys' times
  are half floats and add up to less than the animation's length, so `FUN_00280F98` runs past the last key and leaves every bone at the first
  one: Vic half stands while the game has him crouched. The hook asks for 2 ms before the end.
- **Walking and rolling crouched** (2026-12-29) are not the game's: `src/game/vcs_crouch_motion.h`, first from the Liberty City Stories port, the
  poses since 2026-12-30 re-created after San Andreas's; the legs worked out from where the feet stand; no animation file. `FUN_001F25F0` = CPed::UpdatePosition (found by its store to the speed +0x140; called at
  0x1F87E0 in CPed::ProcessControl `FUN_001F4BF0`): +0x794 / +0x798, metres in 1/50 s, become the speed, so walls and slopes stay the game's.
  `FUN_001F1D38` before it fills them from the animation. The hook writes them, and the heading (+0x8E0, +0x8E4), before it runs.
- The pose goes in at CEntity::Render, where the bones are the game's own, worked out anew (the pelvis's height there never was the one written
  the frame before); at PreRender the last pose shown is put back for the weapon and the shadow. Bone axes: row 0 along the bone, row 2 the hinge.
- Animations of a ped: `*(*(clump +0x50) + 0x18)`, each +0 next, +8 flags, +0x10 weight, +0x20 the animation (+0x20 its length), +0x24 the weight's
  change a second, +0x28 time, +0x30 number. From 0x9B to the crouched shot 0xD7 their weights add up to more than 1 for some frames: the body sank
  17 cm into the ground; the hook does the passage at once and fades over 0.16 s from the pose shown last.
- +0x6E0 = 0xFFFFFFFF: the crouch never ends by itself (else after a minute). Ped states here: 1 on foot, 0x16 aiming, 0x10 shooting, 0x11 fists up.
- Stick: `FUN_00285690` / `FUN_002857E8` (left-right, up-down, -127 - 127), `FUN_002864A8` target, `FUN_00286148` attack; the camera's angle `0x6F4CB8`.
- **The shotguns' crouched times do not fit their animation** (weapon info +0x50 / +0x54, never seen on the PS2). Aiming holds the shot's
  animation 0xD7 at the loop's start, 0.3 s: the barrel is still 45 degrees up on its way down (the others hold at 0.367 s and later). For 22
  and 23 the loop ends at 1.0 s, after the animation (0.97 s): no second shot in it, he lowered the gun and brought it up for each one, 1.06 s
  apart; now 0.62 s. The hook writes 0.367 for the start and 0.92 for the end while he is crouched with one, and puts the game's back.
- The crouched reload 0xD9 is an animation of its own: `keepCrouched` had pushed it out after a frame. The revolver's crouched shot throws it
  straight up (standing, 45 degrees), the pistol's nearly; half of that is shown.
- **The camera, as San Andreas does it** (read in the PC executable: `FUN_005198A0`, called by the aim's camera at 0x530417, and
  `FUN_005197B0`, by the follow camera's at 0x532038 / 0x52E514): the camera and the point it looks at both go down, by 0.35 m aiming; else
  0.7 m standing still and 0.2 m on the move. The way there: 0.13 / 0.1 of what is left each 1/50 s. The aim's point
  is 0.5 m over the player and 0.2 m to their right (so the camera is behind the back, the head just left of the reticle), 1.0 + 1.6 cos(pitch) m
  behind. The weapon skill does not enter into the camera: poor uses other animations (`riflebad`, `uzibad`...: the gun low), and firing on
  the move comes with the skill (`data/weapon.dat`); the assault rifles narrow the view to 50 degrees, as here.
- **Vice City Stories' own is the same code with other numbers**: `FUN_0029C280` (the aim) takes its point from `FUN_002962D8` - the place + 0.6 +
  row +0x10 of the table 0x487AD8 (rows of 0x1C: distance, its cosine's share, ..., the pitch's limits; 0 on foot, 1 in a car, 2 melee), and
  0.55 m, a constant in the code, to the right - and never lowers it: 0.73 m over Vic while he aimed, standing or crouched. For the crouched
  player `aimPoint` stands in for `FUN_002962D8` (the shots ask it too, so they agree): 0.6 - 0.33 m up (0.6 walking), 0.45 m to the right; row 0's
  distance is written for the crouched aim (1.65 m behind, 2.6 else) and CCam +0x134 narrowed to 50 degrees, so that the legs are under the picture.
  The game brings that field of view back to its own by a degree each 1/50 s, so the hook goes that much further. The game lets the point trail the player (CCam +0x30, by a fifth of the distance squared): moved along, else the way down took over a
  second. `crouch::lowerCamera` lowers the follow camera's point (`FUN_0029DAB0`, a1) with its source points, else it only looks down.
  Free aim's dummy turns about a point as much lower. `VCS_CROUCH_CAMERA=0`: as before.
- Aiming, the game leaves the body where it was (up to 74 degrees off in free aim) and twists the chest to the target (+0x820). Crouched, the hook
  turns him to it: forward would lead aside.
- **What made the first version look wrong** (2026-12-30, measured bone by bone): aiming a long gun the game turns the spine 60 - 64 degrees to the right;
  with the hips held straight the waist was wrung flat. The hips, spine and chest now take a part of the turn each (22, 30, 46 degrees at most).
  The hips turned far with the knees straight ahead put one leg through the other: the leg on the side they turn to opens more. Fades between two
  poses turn the bones; blending their matrices shrank the limbs.
- Vic's thighs hang from the spine (2), not the pelvis (1), and his clavicles from the neck (4). Along the bones, in metres: spine 0.1, 0.181, neck 0.24,
  head 0.139; upper arm 0.171 from the clavicle, forearm 0.278, hand 0.265; shin 0.44, foot 0.48.
- San Andreas's crouched walk: 2.74 m in 0.733 s forwards, 1.85 m in 1 s backwards, the roll 2.8 m in 0.933 s.
- Crouched the game holds a pistol (19, 20) out on straight arms: both hands come back 13 cm and 11 cm to the right, out from before the face, the elbows down and out (24 too); the hands keep their turn, so the aim. The pistol (19) has a pose of its own, `crouch::pistol`: one hand, as Liberty City Stories aims it, the left arm loose as in San Andreas (Liberty City Stories' turns the bone a quarter round itself on this skeleton); the game's only while he reloads (0xD9). It keeps the aim up and down (the game turns him from the chest, tag 3, up) and the kick. 20 and 24 stay in both hands.
- **Raising and lowering the weapon** (2026-12-30, the barrel's rise measured in every frame): 0xD7's first 0.37 s swing it up from the ground past the
  vertical, and after the last shot's kick (weapon info +0x54) its tail lifts the barrel to the sky, then drops it to the ground, and takes no
  other shot for half a second. The hook holds 0xD7 at the loop's start for 0.2 s while the pose fades there from the one shown last, ends it when
  the kick is over, and keeps the weapon up for 0.8 s after a shot without aiming, so clicks one after another do not lower it between them.
- `VCS_CROUCH_LOG=FILE`: a line for every frame shown.
- CPad (0x5147A8, u16 each): L1 +0xA, L2 +0xC, R1 +0xE, Select +0x24, Square +0x26, Triangle +0x28, Cross +0x2A, Circle +0x2C, L3 +0x2E,
  R3 +0x30; the frame before at +0x30 from each; +0x92 the layout, +0x96 controls disabled.

### 12o. The arrow over whoever free aim points at (2026-12-30)

- San Andreas (read in the PC executable, `FUN_00628900`, called for the player after the world): a triangle in the world over the ped
  the mouse aims at, for 1000 ms after the aim has left them. No texture, depth tested, not written, alpha blended. Colour: red
  `(1 - h) * 255`, green `h * 255` with h = health / most health; black when dead. Size: 0.175 m up to 10 m away, growing evenly to 1 m at 60 m.
  The tip is solid, both base corners are transparent, every corner is moved a metre towards the camera. It points up over everybody except
  one gang's members (ped type 7, the Ballas), over whom it points down; here it always points up.
- The ped's most health is +0x828 (`FUN_00318DE8`, `FUN_00319058`, the lock-on's own triangles, divide +0x4E4 by it).
- Immediate 3D: `RwIm3DTransform` `FUN_002FBFA8` (vertices, count, matrix or 0, flags 0x18), `RwIm3DRenderIndexedPrimitive` `FUN_002FC2E8`
  (3 = triangle list, u16 indices, count), end `FUN_002FC1F0`. A vertex is 0x18 bytes: x, y, z floats, u, v floats, r, g, b, a bytes at +0x14.
- `RwRenderStateSet` `FUN_00175198` (state, value): 1 texture, 4 depth **test**, 6 depth **write**, 8 / 9 source / destination blend
  (5 / 6 alpha, inverse alpha), 10 vertex alpha.
- It is drawn before the rain streaks (`FUN_003E52C8`, called every frame with the effects after the world, `FUN_0021EFB8`). From
  `CWeaponEffects::Render` `FUN_00318F38`, a little later in the same function, nothing showed; why was not looked into.
- Who is aimed at: `findAimedPed` up to the weapon's range, then `CWorld::ProcessLineOfSight` (buildings, vehicles, objects) up to them.

### 12i. The road graph, and the GPS route over it (2026-12-24)

`src/game/vcs_gps.cpp`, the setting Enhancements > Radar > **GPS route** (`VCS_GPS`). The graph's place, its node format and the
water nodes were found by olaftnt (gothamor/gta-vcs-recomp, PR 183); the lanes were read here from a dump of the running game.

- `ThePaths` = `*0x00487490`, all in memory at once: `+0x00` the nodes, `+0x04` the roads' lanes, `+0x08` the lanes' index per
  link, `+0x0C` nodes in all (8387), `+0x10` car nodes (3079, the first ones; the rest are the peds'), `+0x7BA0` the links.
- Node, 10 bytes: s16 x, y (1/8 m), s8 z (whole metres; below 0: z - 100), u8 width, s16 first link, u16 flags. Flags: 0-3 links,
  0x10 dead end, 0x20 switched off for traffic, 0x40 between the islands, 0x100 water (boats), 0x200 small boats (`FUN_00268880`,
  the nearest node, filters by 0x20 / 0x40 / 0x100 / 0x200; the names are VC's).
- Link: u16, `& 0x3FFF` the other node. The u16 at the same index in `+0x08` names the road, one per pair of nodes (3177 for 6354
  links): 4 bytes, u16 `& 0x3FFF` one of its two nodes, u8 lanes. Bits 0-2 are the lanes **towards** that node, 3-5 the lanes away
  from it, 0 on one side = one way (570 roads). Checked: all 6354 links' roads name one of their own two nodes; and with this
  reading the opposite carriageway is on the left in 30 of 30 pairs, with the other in none.
- The way starts and ends on the nearest piece of road (heights count tenfold past 2 m: roads run over each other), at the end on
  any road up to 22 m farther (an avenue's other side). Against the traffic costs 8 x the length, a bridge between the islands
  (0x20 with 0x40) 1.4 x.
- 0x20 without 0x40 is no street (2026-12-27, the player's report: the way led between houses). Laid over the map and looked at
  from above: the alley behind Ocean Beach's houses (197 nodes), the beach, yards, driveways, and a wooden footbridge from the
  airport into a yard between houses (x -1352..-1179, y -325..-300). At 1.4 x, 107 of 1,500 simulated ways between random street
  nodes used one, 105 of them the footbridge; at 20 x none does, and the mean way is 2 % longer (1,910 m, before 1,873 m). They stay
  in the graph: the airfield's paths hang on them. A way starts or ends on one only when the place is within 8 m of it and no
  street is nearer, or when no street is within 100 m; and when more than 60 m of it would run on such roads, it is worked out again
  from and to the streets beside the two places (the long alley meets the streets at few nodes: up to 551 m between houses, now 58).
  Only the beach and the airfield, with no street near, still have longer stretches. The last straight line to the destination is drawn up to 8 m (it was 15 m).
- Some streets run under the map picture's white blocks (the docks near -936, -1326; -30, -1307): the picture is off there, from
  above they are streets.
- The game never takes the player's own destination off. With the GPS on, `gps::arrived` does, at the frame kick with the game's own
  routine: within 20 m of it, or of the way's end when that is less than 80 m from it (half of the places on buildings are over 39 m
  from a road). The player must have been away from that one of
  the two since it was set: a house beside the street they stand on would go at once otherwise. Mission marks are never touched.
- Radar: `FUN_00113418` draws the marks, for the HUD and for the game's pause map (`+0x1AD9` set); `FUN_00114C98` world to radar
  (middle `0x4D3E68`, sine / cosine `0x4D3E70` / `74`, range `+0x1AC8`), `FUN_00114758` radar to the screen. The line goes out
  before it, by `drawHudStrips` (`vcs_hud.cpp`): `RwIm2D` takes whole pixels, so the packet's places are rewritten in sixteenths, as
  the Moon's (6f). An Im2D triangle *list* whose count divides by 6 goes out as quads (`FUN_002FB9D0`): strips are used.
- The player's vehicle is the ped's `+0x480`; `0x4E4914` is the remote-controlled one.
- Not known: whether a bridge the story still keeps shut is marked in the graph; the route may lead over it.

Check: `tools/gps_check.py`.

### The radar's map and blips in sixteenths of a pixel (2026-12-26, the player's report: the minimap trembles by small pixels)

- `FUN_001178F8` draws the map: the scissor, then up to four tiles (`FUN_001171A8(radar, column, row)`). A tile's four corners are
  floats at `sp + 0x80`, cut to sixteenths by the game itself; `FUN_003E0720` then writes them as Im2D vertices, whole pixels of
  640x448, each corner cut on its own (return address `0x117620`). So the tiles stepped a PS2 pixel at a time and changed shape while
  the map turned and slid - the Moon's fault (6f).
- The blips (`FUN_001112C0`, `FUN_00111C30`, the player's arrow `FUN_00116E08`) are CSprite2d draws: `FUN_003E0198(rect, colours,
  scale)` or `FUN_003E0368(four corners in f12..f19)` write the vertices, then Im2D is called with the return addresses `0x3E0018`,
  `0x3DFF64`, `0x3E0094` or `0x3E0164`. The caller's own return address, at `sp + 8`, is in CRadar's code (`0x110000..0x118000`) for a
  blip and not for the radar's disc, which stands still and keeps its whole pixels.
- `vcs_hud.cpp` keeps the floats (`radarCorners`, compared with the vertices first) and rewrites the packet Im2D has just written
  (`placeExact`). Q carries the mark and the anchor (`kGSHwExactMark` in gs_hw.h), as S and T are the map's texture coordinates.
- Measured by `tools/radar_check.py` over a drive (3,044 frames): a map corner's step was up to 0.94 PS2 pixels away from the one the
  game asked for (RMS 0.30), now 0; a blip's up to 1.00 (RMS 0.09), now 0.06 at most (the rounding to a sixteenth).
  The renderer's own count over such a drive: 16,000 draws, 95,657 corners between whole pixels, none moved back.

## 13. Open questions / next research targets

- Main loop, frame limiter, CTimer (section 4) - milestone 4 (60 fps).
- Vehicle structure, "in vehicle" / "in water" ped flags.
- After dying (hospital respawn, clock jumps to ~01:25) the world around the hospital was not drawn for ~40 s,
  only lights (autodrive soak 2026-10-23) - streaming or rendering, to find out (milestone 2).
- Mission-passed flags (storyline globals) - for reaching late-game states.
- Cheat handlers (weapons, health, vehicles, weather) - the script commands cover these for now.
- Collision: VU0 program 0 (section 6c), collision streaming - the fall-through bug.
- Vehicle against vehicle at shorter frames (11h): the same hit pushes a parked van at 30 fps and turns it at 60 (the
  impulse spread over two frames, the torque's sign reversed), and the ramming truck's AI brakes to a stop at 30 but
  rolls on at 60. Not found where: the contact point's depth per step, or the car AI's "have I hit my target" test.
  Players also report cars taking damage faster above 30 fps (GitHub issue 17's comments).
- HUD / font / sprite call sites (CHud, CFont, CSprite2d, CSprite) - milestone 3 (2D at the RW level).
- Sound driver command protocol in full (section 9) - milestone 6.
- Threads and their priorities.
