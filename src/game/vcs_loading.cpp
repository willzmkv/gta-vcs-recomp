// [gta-recomp][sa] Loading screen and idle poll acceleration for GTA: Vice City Stories (SLUS-21590).
//
// Reverse-engineered from generated/ee (docs/game-internals.md):
// 1. Unlike San Andreas (which runs a 36 s clock-driven render thread), VCS has no spinning priority-127 idle thread
//    (the only CreateThread callers are MPEG playback 0x40DD30 and the SIF RPC server 0x450A40/0x4509D8) and calls
//    LoadingScreen (0x21E170) synchronously from CGame::Initialise (0x3B9B60) across 14 init checkpoints.
// 2. Save auto-load on boot and manual Load Game / Restart (FUN_003BA478) run two fixed-frame static text loops via
//    FUN_003B6918(frontend, msg, 1) where each iteration draws one frame and calls FUN_0021DAD8(1) -> WaitVBlank:
//      - 40 frames ($s0 = 39..0) at ra=0x003BA5D8 ("Loading...") or ra=0x003BA618 ("Starting New Game...")
//      - 70 frames ($s0 = 69..0) at ra=0x003BA6F8 ("Load Successful!")
//      - (Error loops at ra=0x003BA788 / 0x003BA840 are intentionally left untouched so load errors remain readable.)
//    Because FUN_003B6918 preserves $s0 across its body, a Rule 2 before-only hook setting $s0 = -1 on entry lets the
//    first frame render cleanly (including lazy GXT table init at 0x48A2A0) and exits the loop upon return, saving
//    108 frames (~1.8 s at 60 fps / ~3.6 s at 30 fps) on every save load.
// 3. During loading phases (FUN_0021DF88 CGame::Initialise bar reset and FUN_003BA478 save-load/re-init, until the
//    main frame loop FUN_0021E950 resumes), raising the EE guest charge shift (VCS_LOAD_CHARGE_SHIFT, default 3)
//    prevents the EE clock from racing ahead of real time and stalling in EeScheduler::processDueDeadlines().
// 4. Streaming / sound-init polling loops call DelayThread(1000) (0x468318 -> CreateSema + SetAlarm + WaitSema +
//    DeleteSema) at ra = 0x241208, 0x2A63F8, 0x2A6408, 0x2207F8, 0x221398, 0x221508. Under VCS_IDLE=1 (default) or 2,
//    these poll delays execute EeScheduler::idleStep(mode == 1, min(usec, 1000)) directly, avoiding kernel semaphore
//    churn and waking immediately on pending events.
#include "game/vcs_loading.h"

#include "game/vcs_hook.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_fast_clock.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_host_std.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace vcs::loading
{
    namespace
    {
        constexpr uint32_t kFnLoadingBarReset = 0x0021DF88u; // called at start of CGame::Initialise (0x3B9B60)
        constexpr uint32_t kFnGameFrame = 0x0021E950u;       // main per-frame loop entry (TheGame 0x21EE38)
        constexpr uint32_t kFnSaveLoadReInit = 0x003BA478u;  // save auto-load / Load Game / New Game re-init
        constexpr uint32_t kFnDrawLoadMessage = 0x003B6918u; // static message frame inside FUN_003BA478 loops
        constexpr uint32_t kFnDelayThread = 0x00468318u;     // libkernel DelayThread(usec)

        // Return addresses in FUN_003BA478 for non-error fixed-frame splash loops (40 / 70 frames).
        constexpr uint32_t kRaLoadMsg = 0x003BA5D8u;
        constexpr uint32_t kRaNewGameMsg = 0x003BA618u;
        constexpr uint32_t kRaLoadOkMsg = 0x003BA6F8u;

        // Return addresses for 1 ms DelayThread polling loops during boot/streaming/sound init.
        constexpr uint32_t kRaStreamWait = 0x00241208u;     // FUN_002411D0
        constexpr uint32_t kRaSoundInitWait1 = 0x002A63F8u; // FUN_002A6330
        constexpr uint32_t kRaSoundInitWait2 = 0x002A6408u; // FUN_002A6330
        constexpr uint32_t kRaSyncReadWait = 0x002207F8u;   // FUN_00220778
        constexpr uint32_t kRaAsyncReadWait = 0x00221398u;  // FUN_00221368
        constexpr uint32_t kRaChannelWait = 0x00221508u;    // FUN_002214B8

        enum class IdleMode : int
        {
            Legacy = 0,
            RealTime = 1,
            DeadlineJump = 2,
        };

        const auto g_t0 = ps2x::hostNow();

        std::atomic<bool> g_fastScreens{true}; // true fast (default), false authentic (VCS_LOADSCREEN=0)
        std::atomic<IdleMode> g_idleMode{IdleMode::RealTime};
        std::atomic<int> g_loadShift{3};       // VCS_LOAD_CHARGE_SHIFT (-1: unchanged)
        std::atomic<bool> g_screenUp{false};   // cross-thread visibility for freeze watchdogs
        std::atomic<int> g_screens{0};
        std::atomic<uint64_t> g_idleSteps{0};
        std::atomic<uint64_t> g_skippedFrames{0};
        bool g_log = false;

        // EE executor thread state only.
        bool g_inLoadPhase = false;
        int g_savedShift = -1;
        uint64_t g_phaseStartNs = 0;
        uint64_t g_phaseSkippedStart = 0;

        PS2Runtime::RecompiledFunction g_origLoadingBarReset = nullptr;
        PS2Runtime::RecompiledFunction g_origGameFrame = nullptr;
        PS2Runtime::RecompiledFunction g_origSaveLoadReInit = nullptr;
        PS2Runtime::RecompiledFunction g_origDrawLoadMessage = nullptr;
        PS2Runtime::RecompiledFunction g_origDelayThread = nullptr;

        uint64_t nowNs() noexcept
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow() - g_t0).count());
        }

        double secs(uint64_t ns) noexcept { return static_cast<double>(ns) / 1e9; }

        void enterLoadPhase(PS2Runtime *runtime, const char *kind) noexcept
        {
            const bool alreadyIn = g_inLoadPhase;
            g_inLoadPhase = true;
            g_screenUp.store(true, std::memory_order_release);
            if (!alreadyIn)
            {
                const int n = g_screens.fetch_add(1, std::memory_order_relaxed) + 1;
                g_phaseStartNs = nowNs();
                g_phaseSkippedStart = g_skippedFrames.load(std::memory_order_relaxed);
                if (g_log)
                    std::fprintf(stderr, "[load] +%.3f s loading phase %d start (%s)\n", secs(g_phaseStartNs), n, kind);
            }
            const int shift = g_loadShift.load(std::memory_order_relaxed);
            if (shift >= 0 && g_fastScreens.load(std::memory_order_relaxed))
            {
                EeScheduler &scheduler = runtime->eeScheduler();
                if (g_savedShift < 0)
                    g_savedShift = static_cast<int>(scheduler.fastClock().chargeShift);
                scheduler.setGuestChargeShift(static_cast<uint32_t>(std::min(shift, 5)));
            }
        }

        void leaveLoadPhase(PS2Runtime *runtime) noexcept
        {
            g_inLoadPhase = false;
            g_screenUp.store(false, std::memory_order_release);
            if (g_savedShift >= 0)
            {
                runtime->eeScheduler().setGuestChargeShift(static_cast<uint32_t>(g_savedShift));
                g_savedShift = -1;
            }
            if (g_log)
            {
                const uint64_t t = nowNs();
                const uint64_t skipped = g_skippedFrames.load(std::memory_order_relaxed) - g_phaseSkippedStart;
                std::fprintf(stderr, "[load] +%.3f s loading phase %d done: %.3f s (skipped %llu splash frames)\n",
                             secs(t), g_screens.load(std::memory_order_relaxed), secs(t - g_phaseStartNs),
                             static_cast<unsigned long long>(skipped));
            }
        }

        // Rule 2 before-only hooks: no logic after orig(...) returns.
        PS2_GUEST_CC void loadingBarReset(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            enterLoadPhase(runtime, "boot");
            g_origLoadingBarReset(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void saveLoadReInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            enterLoadPhase(runtime, "save/reinit");
            g_origSaveLoadReInit(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void gameFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_inLoadPhase)
                leaveLoadPhase(runtime);
            g_origGameFrame(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void drawLoadMessage(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            const int32_t rem = GPR_S32(ctx, 16); // caller FUN_003BA478's $s0 loop counter (preserved by FUN_003B6918)
            if (shouldFastSkipSaveMessage(ra, fastLoadingScreens(), rem))
            {
                SET_GPR_S32(ctx, 16, -1); // draw this frame once cleanly, then exit caller's `bgez $s0` loop
                g_skippedFrames.fetch_add(static_cast<uint64_t>(rem) + 1u, std::memory_order_relaxed);
                if (g_log)
                    std::fprintf(stderr, "[load] +%.3f s fast-skip %d extra splash frames at ra=0x%08x\n",
                                 secs(nowNs()), rem + 1, ra);
            }
            g_origDrawLoadMessage(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void delayThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const IdleMode mode = g_idleMode.load(std::memory_order_relaxed);
            const uint32_t ra = GPR_U32(ctx, 31);
            const uint32_t usec = GPR_U32(ctx, 4);
            if (mode != IdleMode::Legacy && isPollDelayCaller(ra, usec) &&
                runtime->eeScheduler().idleStep(mode == IdleMode::RealTime, std::min(usec, 1000u)))
            {
                g_idleSteps.fetch_add(1, std::memory_order_relaxed);
                SET_GPR_U32(ctx, 2, 0u); // KE_OK
                ctx->pc = ra;
                return;
            }
            g_origDelayThread(rdram, ctx, runtime);
        }
    }

    bool shouldFastSkipSaveMessage(uint32_t returnAddress, bool fastEnabled, int32_t remainingFrames) noexcept
    {
        if (!fastEnabled || remainingFrames < 0)
            return false;
        return returnAddress == kRaLoadMsg || returnAddress == kRaNewGameMsg || returnAddress == kRaLoadOkMsg;
    }

    bool isPollDelayCaller(uint32_t returnAddress, uint32_t usec) noexcept
    {
        if (usec == 0u || usec > 2000u)
            return false;
        switch (returnAddress)
        {
        case kRaStreamWait:
        case kRaSoundInitWait1:
        case kRaSoundInitWait2:
        case kRaSyncReadWait:
        case kRaAsyncReadWait:
        case kRaChannelWait:
            return true;
        default:
            return false;
        }
    }

    void setFastLoadingScreens(bool on) noexcept { g_fastScreens.store(on, std::memory_order_relaxed); }
    bool fastLoadingScreens() noexcept { return g_fastScreens.load(std::memory_order_relaxed); }
    bool screenUp() noexcept { return g_screenUp.load(std::memory_order_acquire); }
    bool chargeShiftActive() noexcept { return g_inLoadPhase && g_savedShift >= 0; }
    double secondsSinceStart() noexcept { return secs(nowNs()); }

    void install(PS2Runtime &runtime)
    {
        g_fastScreens.store(!vcs_env::off("VCS_LOADSCREEN"), std::memory_order_relaxed);
        g_log = vcs_env::is1("VCS_LOAD_LOG");
        if (const auto e = vcs_env::optInt("VCS_LOAD_CHARGE_SHIFT"))
            g_loadShift.store(*e, std::memory_order_relaxed);
        if (const auto e = vcs_env::optInt("VCS_IDLE"))
            g_idleMode.store(static_cast<IdleMode>(std::clamp(*e, 0, 2)), std::memory_order_relaxed);

        vcs_hook::replace(runtime, kFnLoadingBarReset, &loadingBarReset, g_origLoadingBarReset, "loading");
        vcs_hook::replace(runtime, kFnSaveLoadReInit, &saveLoadReInit, g_origSaveLoadReInit, "loading");
        vcs_hook::replace(runtime, kFnGameFrame, &gameFrame, g_origGameFrame, "loading");
        vcs_hook::replace(runtime, kFnDrawLoadMessage, &drawLoadMessage, g_origDrawLoadMessage, "loading");
        if (g_idleMode.load(std::memory_order_relaxed) != IdleMode::Legacy)
            vcs_hook::replace(runtime, kFnDelayThread, &delayThread, g_origDelayThread, "loading");

        const IdleMode idleMode = g_idleMode.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[load] idle polls: %s\n",
                     idleMode == IdleMode::Legacy
                         ? "original DelayThread (VCS_IDLE=0)"
                         : idleMode == IdleMode::RealTime
                               ? "EeScheduler::idleStep real-time (VCS_IDLE=1)"
                               : "EeScheduler::idleStep deadline-jump (VCS_IDLE=2, experimental)");
        std::fprintf(stderr, "[load] loading screens: %s%s\n",
                     fastLoadingScreens() ? "fast (VCS_LOADSCREEN=0: authentic PS2 loops)"
                                          : "authentic PS2 loops (VCS_LOADSCREEN=0)",
                     g_log ? ", time line on (VCS_LOAD_LOG=1)" : "");

        ps2control::addCommand("loadtime", [](const std::string &args, ps2control::Reply reply) {
            if (args == "fast 1" || args == "fast 0")
                setFastLoadingScreens(args.back() == '1');
            else if (args.rfind("idle ", 0) == 0 && g_idleMode.load(std::memory_order_relaxed) != IdleMode::Legacy)
                g_idleMode.store(static_cast<IdleMode>(std::clamp(std::atoi(args.c_str() + 5), 1, 2)),
                                 std::memory_order_relaxed);
            char b[224];
            std::snprintf(b, sizeof(b),
                          "ok t=%.3f screens=%d fast=%d idle=%d idle_steps=%llu skipped_frames=%llu screen_up=%d",
                          secondsSinceStart(), g_screens.load(std::memory_order_relaxed), fastLoadingScreens() ? 1 : 0,
                          static_cast<int>(g_idleMode.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_idleSteps.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_skippedFrames.load(std::memory_order_relaxed)),
                          screenUp() ? 1 : 0);
            reply(b);
        });
    }
}
