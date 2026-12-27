# Linux

The native Linux build: the same source, the same `python3 tools/build.py` pipeline, and the same game as on
Windows. It is built with the distro's own clang and libraries (a plain host build: no container or Flatpak), and it
draws with a Vulkan backend of the RHI (`src/rhi/vulkan`). Decisions: DECISIONS.md, 2026-10-30. The Steam Deck is
postponed; nothing here blocks it.

## Building

```
python3 tools/build.py --check-deps                    # what is missing, and the command that installs it
python3 tools/build.py --recompile "<your disc>.iso"   # disc -> generated C++ -> build/vcs
python3 tools/build.py --quick                         # day-to-day rebuilds (no LTO)
python3 tools/run.py 0 play                            # play (window; build/run/play.log)
```

Needed (the `--check-deps` list, Debian / Ubuntu names):

| What | Packages |
|---|---|
| Compiler: clang 19+, lld, llvm (`llvm-profdata`, `llvm-symbolizer`) | `clang-20 lld-20 llvm-20` (Ubuntu 24.04 / Mint 22; newer from apt.llvm.org) |
| Build tools | `pkg-config git`; `cmake ninja-build` optional: without CMake 3.21+ / Ninja 1.10+ (Debian 11's 3.18, say) the build downloads Kitware's / Ninja's own x86-64 or aarch64 builds into `build/build-tools` (`toolchain.build_tools`) |
| Vulkan shaders (HLSL -> SPIR-V) | `glslang-tools` |
| Movies | `libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev` |
| SDL3, built from source: window (X11, Wayland), audio, gamepads | `libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev libwayland-dev wayland-protocols libxkbcommon-dev libdecor-0-dev libpipewire-0.3-dev libpulse-dev libasound2-dev libudev-dev libdbus-1-dev` |
| Optional: Vulkan validation (`PS2X_RHI_DEBUG=1`) | `vulkan-validationlayers` |
| The launcher (`build.py --launcher`), on top of the above | `libvulkan-dev libfreetype-dev libfontconfig-dev` (X11, Wayland, xkbcommon, D-Bus: already listed) |

Fedora / Arch get the right package names from `--check-deps`. On Fedora the movie headers follow the FFmpeg that is
installed: `ffmpeg-free-devel` (Fedora's), or `ffmpeg-devel` when RPMFusion's `ffmpeg-libs` is there - Fedora's
`libavcodec-free` conflicts with it, and dnf then refused the whole install (issue 63; `toolchain._fedora_ffmpeg_devel`).
The check looks for the headers (`pkg-config`), so an FFmpeg installed without its `-devel` package still counts as
missing. A Vulkan 1.3 driver is needed to play (Mesa's RADV /
ANV, NVIDIA's driver): `vulkaninfo --summary` shows it. The Vulkan headers, volk (the loader) and VMA come with the
build (FetchContent), so no Vulkan SDK is needed.

- **The compiler is clang only** (`tools/toolchain.py` takes the newest LLVM 19+ from `/usr/lib/llvm-<N>/bin` or
  PATH). It is the same compiler as on Windows (llvm-mingw's clang, or clang-cl), so the generated code and its numerics are the same; and
  `PS2_GUEST_CC` needs its `preserve_none`. GCC is not supported.
- **The flags match clang-cl's** (`ps2xRuntime/cmake/ReleaseMode.cmake`): `-march=x86-64-v3` (= `/arch:AVX2`; for an
  older CPU `-march=sandybridge` = `/arch:AVX`, or x86-64-v2 - `PS2X_CPU`, picked from `/proc/cpuinfo`),
  `-ffp-contract=off` (the PS2 rounds a multiply-add twice: DECISIONS.md 2026-10-22), `-fno-math-errno`,
  **`-fno-strict-aliasing`** (clang-cl's default; the runtime and generated code read guest memory through casts), no
  stack protector or CET (Ubuntu turns them on).
- **Memory**: a unity batch of generated code takes up to ~2 GB to compile. CMake allows one compile job, and one
  ThinLTO job at the link, per 2 GB of RAM (at most one per core): `VCS_COMPILE_JOBS` and `PS2X_LTO_JOBS` in the CMake
  cache override this.
- The game is `build/vcs` and its settings are `build/vcs.ini`. Saves and caches go to `$XDG_DATA_HOME/VCSRecomp`
  (`~/.local/share/VCSRecomp`); `VCS_DATA_DIR` works as on Windows.

## The launcher

Players get it as an AppImage with every release (`VCS-Recomp-<v>-x86_64.AppImage`, glibc 2.35+: Ubuntu 22.04,
Debian 12 and newer; docs/LAUNCHER.md "The Linux release"); it puts the release's files in
`~/.local/share/VCSRecomp/install` and builds the game there. On Debian / Ubuntu releases whose clang is older than 19
the package step adds LLVM's repository (apt.llvm.org) first (`tools/linux_packages.py`).

`python3 tools/build.py --launcher` builds `VCSLauncher` (repository root): the same launcher as on Windows - setup,
build, play - native on X11 and Wayland, drawing with Vulkan and FreeType (docs/LAUNCHER.md "Linux"). Its build tools
step installs missing packages through `pkexec` (`python3 tools/build.py --install-deps`, the desktop's password
prompt) or opens a terminal with the command. `VCS_LAUNCHER_VIDEO=x11|wayland`, `VCS_LAUNCHER_VK_DEBUG=1` and
`VCS_LAUNCHER_VK_DEVICE=<name>` are its switches.

## Running

- The renderer is Vulkan (`[present] Vulkan on <GPU>` in the log). `VCS_RHI=null` draws nothing: the null backend,
  for checking the CPU side on its own.
- **Which graphics card**: Graphics > **Graphics card** lists the cards by name, a dedicated card before an integrated
  one ("(integrated)" after its name), the first the default (since 2026-11-12, DECISIONS.md; `VCS_GPU=<id>` for one
  run). The log's `[rhi] graphics cards, fastest first:` line has the same list, each card with its id and, when it
  cannot be used, what it lacks; after "not in the list:" the devices the menu leaves out (software renderers, Vulkan
  older than 1.3); after "using" the one taken. On the laptop: `Intel(R) HD Graphics 520 (SKL GT2) (integrated)
  [364574466]; not in the list: llvmpipe (LLVM 20.1.2, 256 bits) (software); using Intel(R) HD Graphics 520 (SKL
  GT2)`. `VCS_VK_DEVICE=<number | part of the name>` picks one whatever the setting says ("(VCS_VK_DEVICE)" after the
  name). Mesa's software renderer (llvmpipe) is only taken when nothing else can be used, and the log then says so
  (`[rhi] Vulkan: drawing with the software renderer`): a few frames a second.
- **Hidden test runs** (`PS2X_HIDDEN=1`, everything in `tools/` uses it) make no swapchain at all: the back buffer is
  a texture. Presenting to a hidden window can block forever under Wayland (FIFO waits for a frame callback that never
  comes), and screenshots come from off-screen captures anyway.
- SDL picks Wayland when it runs, X11 otherwise. `SDL_VIDEO_DRIVER=x11` / `wayland` chooses for one run.
- The control channel (`tools/gamectl.py`, the rig) is the same TCP port. The rig copies cards with `shutil` (Linux
  keeps no settable creation time; the card's `.ps2x-order` file holds its directory order) and stops a hung game
  through its process group.

## Debugging

- **Crashes**: SIGSEGV / SIGBUS / SIGILL / SIGFPE print `[crash]` lines with each frame as `module+offset (symbol)`,
  and an `llvm-symbolizer -e <module> <offsets>` line that gives files and lines (`src/debug/crash.cpp`; the exe is
  linked `-rdynamic`, and the runtime and our code carry line tables). The process then dies of the signal itself, so
  the exit status and core dumps stay as they would be. For anything harder: `gdb --args build/vcs <iso>`
  (`tools/minidbg.py` is Windows only).
- **Profiler**: `VCS_PROFILE=5` works as on Windows (`src/debug/profiler.cpp`: one SIGPROF per sample instead of
  SuspendThread), including `VCS_PROFILE_THREAD`, `VCS_PROFILE_SPIKES` and `VCS_PROFILE_GUEST_FILE`.
  `VCS_PROFILE_CALLERS` and `VCS_PROFILE_LINES` are Windows only: `perf record -g build/vcs <iso>` covers them.
- **RADV 26.3.1 HUD crash**: with core Vulkan 1.3 dynamic depth testing, RADV can generate a fragment
  epilog for a shader that exports `FragDepth` without initializing its epilog cache. This affects the
  GS's depth-only HUD fill at `vkCmdDraw`. The Vulkan backend explicitly enables
  `VK_EXT_extended_dynamic_state` and its feature bit on RADV when advertised, which initializes the
  cache without disabling dynamic depth or changing the draw (`PS2X_RHI_RADV_EPILOG=0` disables the
  workaround). See Mesa's `radv_device.c` and `radv_pipeline_graphics.c` at tag `mesa-26.3.1`.
- **Vulkan**: `PS2X_RHI_DEBUG=1` turns on the Khronos validation layer and prints its messages as `[rhi] vulkan`.
  `VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true` adds the synchronization checks. `PS2X_RHI_STATS=1` prints draws,
  descriptor writes, passes, suspended passes, barriers, upload volume and the CPU's waits (fence, acquire, submit,
  present) per frame every 5 s. `PS2X_GPU_TIMING=1` gives GPU time per marker as on D3D11 (gs_hw breaks the pass at
  every draw for it); `PS2X_RHI_GPU_TIME=1` times the passes as they are and the whole frame.
- **A locked desktop** (the greeter on another VT; found 2026-11-10): logind takes the card's device nodes
  (`/dev/dri/*`, an ACL for the active session's user) away, so Vulkan finds only llvmpipe (`vulkaninfo --summary`:
  "Unable to open device /dev/dri/renderD128: Permission denied") and the game draws on the processor at ~6 fps; and
  the window manager maps no window, so a shown window waits in `SDL_ShowWindow` for ever (the log ends at
  `[platform] full screen`). Neither is the game's: test with the desktop unlocked. What still works behind the lock,
  from a shell without `DISPLAY`: `DISPLAY=:0 XAUTHORITY=~/.Xauthority VCS_RHI=null` and hidden runs (the tools'
  default) - the game at full speed without a picture, which is enough for every check that reads the game's memory
  or the log (`controls_check.py` then fails its "screenshot key": the PNG is black).
- **Benchmarks**: run without the control channel (`PS2X_PERF_LOG` gives the [perf] lines): the control channel turns
  on the brightness probe, a full GPU wait every frame (PERFORMANCE.md 16).

### Disc-free Vulkan depth-fill check

This runs the actual GS quad vertex shader and depth-fill fragment shader through the Vulkan RHI, then
reads back a D32F pixel. Use the pinned dependencies already fetched by CMake under `build/release/_deps`
(or point `deps` at the matching Vulkan-Headers, volk and VMA source directories). Run on RADV for the
crash regression; Lavapipe can check the rendering result and Vulkan validation but not the RADV workaround.

```sh
deps=build/release/_deps
d=build/vulkan-depth-smoke
s=src/render/shaders/gs_util.hlsl
mkdir -p "$d"
python3 tools/hlsl_spirv.py --stage vert --entry vs_main --name kQuadVS --out "$d/vs_main.h" "$s"
python3 tools/hlsl_spirv.py --stage frag --entry ps_fill_depth --name kFillDepthPS --out "$d/ps_fill_depth.h" "$s"
clang -I"$deps/vulkanheaders-src/include" -c "$deps/volk-src/volk.c" -o "$d/volk.o"
clang++ -std=c++20 -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -DVK_NO_PROTOTYPES -DVCS_HAVE_VULKAN=1 -Isrc -I"$d" \
  -I"$deps/vulkanheaders-src/include" -I"$deps/volk-src" -I"$deps/vulkanmemoryallocator-src/include" \
  tools/vulkan_depth_smoke.cpp src/rhi/rhi.cpp src/rhi/vulkan/rhi_vulkan.cpp "$d/volk.o" \
  -ldl -pthread -o "$d/test"
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/radeon_icd.json \
  PS2X_RHI_STATIC_DEPTH=0 VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true "$d/test"
```

Expect `Vulkan validation layer on`, a RADV device, and `HUD depth fill passed`, with no validation errors.
For a full game check, rebuild with `python3 tools/build.py`, then run past the intro with validation on
and both render threads left at their defaults.

## Differences from Windows, and why

| Area | Windows | Linux | Why |
|---|---|---|---|
| Renderer | D3D11 (reference) | Vulkan | D3D11 is Windows only. The Vulkan backend builds by default on Windows too (`-DVCS_RHI_VULKAN=ON`, `OFF` to skip; glslang downloads into `build/build-tools`), then Graphics > Graphics API, to compare it with D3D11 on the same PC |
| Shaders | D3DCompile (Windows' d3dcompiler_47.dll) -> DXBC (`tools/hlsl_dxbc.py`; fxc's bytes) | glslang -> SPIR-V (`tools/hlsl_spirv.py`) | One HLSL source. glslang ignores `[[vk::index(1)]]`, so the script moves the second output to Location 0 Index 1 itself. `VCS_SPIRV` adds a point size, which Vulkan needs for points |
| Dear ImGui | `imgui_impl_dx11` | `render/ui_renderer.cpp` (through the RHI) | One pipeline for every target format (the swapchain's BGRA, the RGBA captures) |
| Write watch (`ps2_write_watch.cpp`) | `GetWriteWatch` (dirty bits: free writes) | userfaultfd async write-protect + `PAGEMAP_SCAN`, **opt-in** (`PS2X_WRITE_WATCH=1`) | Correct (0 wrong skips), but each first write to a page after a fold is a page fault on the game thread: no net gain measured (PERFORMANCE.md 20) |
| Card creation time | `GetFileAttributesExW` | `statx` birth time (mtime without one) | Only the order of new entries; `.ps2x-order` is the source of truth |

## Work list

| Step | Status |
|---|---|
| Toolchain: clang 19+ found, flags as clang-cl, RAM-capped jobs, `--check-deps` | done (2026-10-30): builds with clang 20 on Mint 22.3. Ubuntu's clang-20 picks GCC 14's folder, which has no libstdc++: `toolchain.py` passes `--gcc-install-dir` of the newest GCC that has one. SDL's XTest is off (one package less). libstdc++ needed a few includes MSVC's STL brought in |
| Recompile on Linux; `generated/` the same as on Windows | recompiles (10,387 files); tree hash `0f27b7e8...` (CRLF -> LF, names + contents of generated/ee and vu1) - to compare with a Windows recompile |
| Host / runtime fixes: exe folder, XDG data folder, `_BitScanForward`, `fseek` sign on LP64, IOP `strtol` 32-bit, control socket SIGPIPE / reuse, debug trap, card birth time, rig kill / copy | done (2026-10-30), syntax-checked with GCC 13 |
| Null RHI backend (`VCS_RHI=null`) | done, not run in the game yet |
| Vulkan RHI backend + SPIR-V shaders + RHI ImGui renderer | runs (2026-10-30, HD 520 / Mesa ANV, X11): title flyover and intro cutscene look right; 27-29 fps at the 30 fps cap in a quick build. Fixed on the way: bindings kept pointers to destroyed buffers (D3D11 keeps a reference) - destroyed objects now unbind themselves |
| Bit-exact checks on Linux: `PS2X_HLE_VERIFY=1`, `PS2X_VU0_VERIFY=1`, `--iop-tests` | VU0: 0 differences in millions of runs of every program; SPU2 tests pass; HLE (150 s from an empty card: flyover, intro): setup programs, re-draws, C++ clipper, env pass exact; world fast path 8 packets within 1 and 11 off of 2.46 M (103 vertices, ST / XYZF) - not Linux's: Windows' reference has the same (2026-11-03, 150 s: clang-cl 8 within 1 / 13 off of 3.35 M, llvm-mingw 11 / 14 of 3.08 M) |
| Vulkan validation (`PS2X_RHI_DEBUG=1`, 70 s flyover + intro) | clean: 0 errors, 0 warnings; 1-2 suspended passes a frame (in-pass copies), 0 waits |
| Picture: Windows D3D11 vs Windows Vulkan, Windows reference vs Linux Vulkan (`scenes.py compare`) | to do |
| Crash handler (signals, module+offset, llvm-symbolizer line) | done, tested in a stand-alone program |
| Sampling profiler (SIGPROF) | works in the game (`VCS_PROFILE_THREAD=MainThread`, PERFORMANCE.md 16) |
| Write watch: userfaultfd `WP_ASYNC` + `PAGEMAP_SCAN` (Linux 6.7+) | done, opt-in: correct, no net gain on the laptop (PERFORMANCE.md 20) |
| PGO on Linux (training from a new game when the rig's saves are missing) | done: no measurable gain over ThinLTO on the laptop (PERFORMANCE.md 20) |
| Input delay measured and cut (host-paced frames, frame lead) | done: 60 cap 50 -> 34 ms (PERFORMANCE.md 19) |
| The scheduler's guest-thread switches (C++ throws) on Linux vs Windows: `bench.py` | to do |
| GPU timing (`PS2X_GPU_TIMING`) for Vulkan: timestamp queries | done (and `PS2X_RHI_GPU_TIME`) |
| Vulkan optimisation pass: layout-based barriers, incremental push descriptors; spirv-opt measured (no gain) | done: 60 fps locked at a 60 cap on the HD 520 (PERFORMANCE.md 16) |
| The rig on Linux: regress, tour, saves, trainer, controls, shakedown, finale, soundcheck, soak, framerate audit | run (2026-12-26, RX 7700 XT / RADV): `regress.py`'s 16 steps (next row), trainer 43 of 43, finale with and without `--story` (it now finds the mission by number: a language mod translates the name). Sound against the emulated IOP, MAR_A1: every 5 s window from 20 s on identical, the drive before it off by event timing as on Windows (a Windows recording kept from 2026-11-25 has the same native-only SPU2 writes). Frame-rate audit at 15 / 30 / 60 / 100: at 30 - 100 inside the kept Windows runs' ranges (10% allowed) but for `brake heading_deg` (thousandths of a degree) and `footcam`, which gives 0 to 162 on Windows too. `soak.py` ported from PowerShell, its route now where the AI car drives off, at 60 fps with independent timing; `memcheck.game_pid` finds the game by its program file, as Linux calls the process `MainThread` after its main thread. Two soaks of 2 hours side by side: no crash or hang, all 478 samples ok, private memory growing ever more slowly (1096 -> 1112 MB and 975 -> 1014 MB from minute 25 to 85), then 223 and 215 MB released at once in the same second in both, as another game started on the machine (why is not known); before `malloc_limits` |
| The launcher: X11 + Wayland, Vulkan, FreeType, portal dialogs, `--install-deps`; CI job on Ubuntu 24.04 (lavapipe) | done (2026-11-01): checked in nested Xephyr / weston (docs/LAUNCHER.md "Checked (Linux)"); GNOME / KDE by hand to do; a Linux release to do |
| The Windows stutter work (PERFORMANCE.md 21-24) on Linux | done (2026-11-02, PERFORMANCE.md 25): portable, in; Vulkan's free-threaded texture creation added, off by default (no gain on the laptop; `PS2X_HW_EARLY_TEXTURES=1`); `cruise.py` from a copy of the player's card |
| Hitches driving in the city on the laptop (PERFORMANCE.md 26) | measured: the main thread's driver CPU per draw and the GPU, both at the 60 Hz budget in dense views. Done: no shader depth on Vulkan (early Z), constants written only when they change, redundant Vulkan state not recorded (GPU -10%, main thread -10-15%); then (PERFORMANCE.md 27) depth as dynamic state (pipeline binds -60 to -70%) and vertex uploads of the written bytes only: main thread -12 to -16%, its frames over 20 ms 61 -> 24 |
| The GitHub issues round of 2026-11-10 (0.2.5's changes: Purple Haze, the radio wheel, rotor damage, F12, the graphics card) | done (2026-11-10; PROGRESS.md milestone 9 has the numbers): first behind a locked desktop on the null renderer, then on the HD 520 with the window shown - all pass (`haze_check.py` with its picture, `controls_check.py` 75 of 75, `shakedown.py`), 57.5 fps at a 60 cap as before; the Vulkan backend got its `[rhi] graphics cards` line. 2026-11-12: merged with the setting's list of cards by name; the list, the "(integrated)" mark and the one log line seen on the HD 520. Not checked: a ThinLTO build, two cards |
| Performance on this laptop (i5 Skylake, HD 520: the "modest hardware" target) in PERFORMANCE.md | 30 locked (original timing), 60 locked at a 60 cap, ~83 shown fps uncapped (frame-rate independent; PERFORMANCE.md 16-18) |
| `exp/native-cxx` on Linux (the direct arena, FSR 3.1 / 4.1's code, the global menu) | builds and runs (2026-12-26, CachyOS, clang 23, ThinLTO, RX 7700 XT / RADV 26.3.3; the launcher too). Fixed: AMD's header's `__declspec` (`src/rhi/fsr.h`), missing `<cstring>`s, the arena's signal handler (it ran with the default MXCSR: PS2RECOMP_PATCHES.md), the graphics card's name wider than its menu row (RADV and NVK append the chip and compiler in brackets: left out unless two cards would read the same), a new game stuck behind the loading bar with original timing and a low `Population distance` (game-internals.md 4). `VCS_SELFTEST` 0 failures on null and Vulkan with validation, `gmenu_check.py --backends vulkan` 114 of 114. Regression: every pass / fail step passes, no crash; the tour's one falling spot (-925, 1175) is the Windows run's of 2026-11-18 too. Not checked: the reference scenes against Windows (no baseline kept), a window on screen, sound by ear, a physical gamepad. FSR 3.1 / 4.1 work since 2026-12-26 (AMD's Windows DLL in the game's own loader: NATIVE_RENDERER.md "FSR 3.1 and 4.1"), checked on this card only |

## The Windows game built and tested on Linux (2026-12-27)

No Windows PC is left to test releases on, so `vcs.exe` is cross-compiled here and run under Proton. The source stays as it is; the
build folder is one of its own (`../vcs-agent-build-wincross`).

- **Compiler**: the Linux archive of the llvm-mingw release `tools/toolchain.py` pins (`...-ucrt-ubuntu-22.04-x86_64.tar.xz`), a CMake
  toolchain file with `CMAKE_SYSTEM_NAME Windows` and the `x86_64-w64-mingw32-` programs, and CMake run directly with the options
  `toolchain.configure` passes. **`-DPS2X_ENABLE_AGRESSIVE_LOGS=OFF` among them**: it is on by default, and the game then writes every
  guest call to `ps2_log.txt` (over 1 GB, 80 ms a frame instead of 4).
- **Shaders**: `tools/hlsl_dxbc.py` needs Microsoft's `d3dcompiler_47.dll`. A wrapper given as `Python3_EXECUTABLE` copies the headers a
  Windows build of the same shader sources left in `release/src/render/shaders/dxbc`. When a shader changes, they must be made again.
- **Running**: a script named `vcs` beside `vcs.exe` starts it with Proton's `runinprefix` (the verb that passes the output on), a
  prefix per control port, `Z:` paths, and `WINEDLLOVERRIDES="d3d11,d3d10core,d3d9,dxgi,d3d12,d3d12core=n"`: without it Wine's own D3D12
  answers, as an "ATI Radeon HD 5600", and the self-test's GPU culling fails. `VCS_BUILD_DIR=<folder>` then makes the tools use it. Two
  games of the same check need two build folders, or they write one log.
- **What it covers**: that it compiles, the game's logic, both renderers through vkd3d-proton and RADV. Not Windows' own heap, its
  graphics drivers, or the launcher's installation.
- **Memory over 90 minutes** (2.0.0, D3D12, 1080p, 60 fps, the soak's spots changed every 30 s; the process' own memory, RssAnon,
  2026-12-27): 1224 MB after 10 minutes, 1272 after 30, 1287 after 50, 1311 after 60, 1322 at the end; +2.5 MB a minute over minutes
  10-25, then 0.6 (25-40), 0.9 (40-55), 0.2 (55-70) and 0.5 (70-90): the growth slows as the Linux build's does (PERFORMANCE.md), and
  no leak was found - under Proton, which says nothing of Windows' own heap. The
  build of 2026-12-24 beside it grew by 3.1 and 0.8 MB a minute over minutes 10-40 and froze at 42 minutes; its freeze report does not
  say where, so whether it is one of the hangs fixed since (game-internals.md 9e) is not known.
- **Shown runs on a nested KWin need a D-Bus session of their own** (`dbus-run-session --config-file` with a bus that has no service
  folders): on the desktop's bus every KWin hears the same global shortcuts, so closing a window can close the test games as well.
  Two runs ended in the same second as the user's own game, most likely this way: one `Window Close` through kglobalaccel closed both
  of two nested KWins that shared a bus.

First result (`exp/native-cxx`): the branch did not compile for Windows (`std::abs` without `<cstdlib>`, `display_pace.h`). With that
fixed, on D3D12 and Vulkan: `radar_check`, `hud_check`, `gps_check`, `limits_check`, `fsr_check` pass and 25 minutes of driving in a
visible window, switched to full screen and back, with FSR 4.1.2 ran at 60 fps without a crash; the self-test (0 failures) and
`distance_check` on D3D12.
