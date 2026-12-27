// [gta-recomp][sa] Long-session float32 clock precision guard for GTA: Vice City Stories (SLUS-21590).
//
// Strictly Rule 2 compliant (pure leaf full replacements; zero post-call state restoration):
//   - 0x0047FC60 (FUN_0047FC60): spline progress `(now - startTime) / duration`
//   - 0x002D1D90 (FUN_002D1D90): spline start-time resync `startTime = int(now - duration * progress)`
//   - 0x002D1230 (FUN_002D1230): spline speed change preserving progress `t`
#include "game/vcs_timing_scriptcam.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_rwcheck.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>

namespace vcs::timing_scriptcam
{
    namespace
    {
        constexpr uint32_t kFnSplineProgress = 0x0047FC60u;
        constexpr uint32_t kFnSplineSyncStart = 0x002D1D90u;
        constexpr uint32_t kFnSplineSetSpeed = 0x002D1230u;
        constexpr uint32_t kFnSplineEval = 0x002D16A8u;
        // Verified call sites that compute `$f12 = (float(now) - float(obj+0x70)) / float(obj+0x74)` inline in float32
        // before calling 0x002D16A8 (excludes 0x001545F8 in FUN_001544E8 which passes a loop float, not clock time).
        constexpr uint32_t kSplineEvalRa0 = 0x00433A78u; // FUN_00433918 @ 0x433A70
        constexpr uint32_t kSplineEvalRa1 = 0x00431768u; // FUN_00430290 @ 0x431760
        constexpr uint32_t kSplineEvalRa2 = 0x00431C50u; // FUN_00430290 @ 0x431C48

        std::atomic<bool> g_enabled{true};
        std::atomic<uint32_t> g_lastClockMs{0u};
        std::atomic<uint64_t> g_calls[4] = {};
        std::atomic<uint64_t> g_exact[4] = {};

        PS2Runtime::RecompiledFunction g_orig[4] = {};

        inline bool needsExactClock(uint32_t nowMs, int32_t startMs) noexcept
        {
            constexpr int32_t kSignedLimit = static_cast<int32_t>(kExactFloatLimit);
            return nowMs >= kExactFloatLimit || startMs >= kSignedLimit || startMs <= -kSignedLimit;
        }

        inline bool fitsInt32(double v) noexcept
        {
            return std::isfinite(v) && v >= -2147483648.0 && v <= 2147483647.0;
        }

        // Pure leaf replacement for FUN_0047FC60(obj $a0) -> float $f0.
        PS2_GUEST_CC void hookSplineProgress(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_calls[0].fetch_add(1u, std::memory_order_relaxed);
            if (!g_enabled.load(std::memory_order_relaxed) || !rdram)
            {
                g_orig[0](rdram, ctx, runtime);
                return;
            }

            const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
            const uint32_t obj = GPR_U32(ctx, 4);
            uint32_t objPhys = 0u;
            if ((obj & 3u) != 0u || !vcs_guest::unmaskRam(obj, objPhys) ||
                !vcs_guest::inRam(objPhys, kSplineDurationOff + 4u, layout))
            {
                g_orig[0](rdram, ctx, runtime);
                return;
            }

            uint32_t nowMs = 0u;
            int32_t startMs = 0;
            if (!vcs_guest::readIn(rdram, kTimerMsAddr, nowMs, layout) ||
                !vcs_guest::readIn(rdram, objPhys + kSplineStartTimeOff, startMs, layout))
            {
                g_orig[0](rdram, ctx, runtime);
                return;
            }
            g_lastClockMs.store(nowMs, std::memory_order_relaxed);
            if (!needsExactClock(nowMs, startMs))
            {
                g_orig[0](rdram, ctx, runtime);
                return;
            }

            int32_t durMs = 0;
            float progress = 0.0f;
            if (!vcs_guest::readIn(rdram, objPhys + kSplineDurationOff, durMs, layout) ||
                !computeSplineProgress(nowMs, startMs, durMs, progress))
            {
                g_orig[0](rdram, ctx, runtime);
                return;
            }

            g_exact[0].fetch_add(1u, std::memory_order_relaxed);
            ctx->f[0] = progress;
            ctx->pc = GPR_U32(ctx, 31);
        }

        // Pure leaf replacement for FUN_002D1D90(obj $a0).
        PS2_GUEST_CC void hookSplineSyncStart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_calls[1].fetch_add(1u, std::memory_order_relaxed);
            if (!g_enabled.load(std::memory_order_relaxed) || !rdram)
            {
                g_orig[1](rdram, ctx, runtime);
                return;
            }

            const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
            const uint32_t obj = GPR_U32(ctx, 4);
            uint32_t objPhys = 0u;
            if ((obj & 3u) != 0u || !vcs_guest::unmaskRam(obj, objPhys) ||
                !vcs_guest::inRam(objPhys, kSplineMinSize, layout))
            {
                g_orig[1](rdram, ctx, runtime);
                return;
            }

            uint32_t nowMs = 0u;
            if (!vcs_guest::readIn(rdram, kTimerMsAddr, nowMs, layout))
            {
                g_orig[1](rdram, ctx, runtime);
                return;
            }
            g_lastClockMs.store(nowMs, std::memory_order_relaxed);
            if (nowMs < kExactFloatLimit)
            {
                g_orig[1](rdram, ctx, runtime);
                return;
            }

            int32_t durMs = 0;
            float progress = 0.0f;
            int32_t newStartMs = 0;
            if (!vcs_guest::readIn(rdram, objPhys + kSplineDurationOff, durMs, layout) ||
                !vcs_guest::readIn(rdram, objPhys + kSplineProgressOff, progress, layout) ||
                !recomputeSplineStartTime(nowMs, durMs, progress, newStartMs))
            {
                g_orig[1](rdram, ctx, runtime);
                return;
            }

            g_exact[1].fetch_add(1u, std::memory_order_relaxed);
            (void)vcs_guest::writeIn(rdram, objPhys + kSplineStartTimeOff, newStartMs, layout);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // Pure leaf replacement for FUN_002D1230(obj $a0, float newSpeed $f12).
        PS2_GUEST_CC void hookSplineSetSpeed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_calls[2].fetch_add(1u, std::memory_order_relaxed);
            if (!g_enabled.load(std::memory_order_relaxed) || !rdram)
            {
                g_orig[2](rdram, ctx, runtime);
                return;
            }

            const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
            const uint32_t obj = GPR_U32(ctx, 4);
            uint32_t objPhys = 0u;
            if ((obj & 3u) != 0u || !vcs_guest::unmaskRam(obj, objPhys) ||
                !vcs_guest::inRam(objPhys, kSplineMinSize, layout))
            {
                g_orig[2](rdram, ctx, runtime);
                return;
            }

            uint32_t nowMs = 0u;
            int32_t oldStartMs = 0;
            if (!vcs_guest::readIn(rdram, kTimerMsAddr, nowMs, layout) ||
                !vcs_guest::readIn(rdram, objPhys + kSplineStartTimeOff, oldStartMs, layout))
            {
                g_orig[2](rdram, ctx, runtime);
                return;
            }
            g_lastClockMs.store(nowMs, std::memory_order_relaxed);
            if (!needsExactClock(nowMs, oldStartMs))
            {
                g_orig[2](rdram, ctx, runtime);
                return;
            }

            int32_t oldDurMs = 0;
            float length = 0.0f;
            const float requestedSpeed = ctx->f[12];
            float outSpeed = 0.0f;
            int32_t outNewDurMs = 0;
            int32_t outNewStartMs = 0;
            if (!vcs_guest::readIn(rdram, objPhys + kSplineDurationOff, oldDurMs, layout) ||
                !vcs_guest::readIn(rdram, objPhys + kSplineLengthOff, length, layout) ||
                !applySplineSpeedChange(nowMs, oldStartMs, oldDurMs, length, requestedSpeed, outSpeed, outNewDurMs,
                                        outNewStartMs))
            {
                g_orig[2](rdram, ctx, runtime);
                return;
            }

            g_exact[2].fetch_add(1u, std::memory_order_relaxed);
            (void)vcs_guest::writeIn(rdram, objPhys + kSplineSpeedOff, outSpeed, layout);
            (void)vcs_guest::writeIn(rdram, objPhys + kSplineDurationOff, outNewDurMs, layout);
            (void)vcs_guest::writeIn(rdram, objPhys + kSplineStartTimeOff, outNewStartMs, layout);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // Rule 2 before-only hook on FUN_002D16A8(obj $a0, float t $f12, ...): replaces the quantized float32 `$f12`
        // passed by the 3 inline clock-progress call sites when uptime crosses 2^24 ms.
        PS2_GUEST_CC void hookSplineEval(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            if ((ra == kSplineEvalRa0 || ra == kSplineEvalRa1 || ra == kSplineEvalRa2) &&
                g_enabled.load(std::memory_order_relaxed) && rdram)
            {
                g_calls[3].fetch_add(1u, std::memory_order_relaxed);
                const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
                const uint32_t obj = GPR_U32(ctx, 4);
                uint32_t objPhys = 0u;
                uint32_t nowMs = 0u;
                int32_t startMs = 0;
                int32_t durMs = 0;
                if ((obj & 3u) == 0u && vcs_guest::unmaskRam(obj, objPhys) &&
                    vcs_guest::inRam(objPhys, kSplineDurationOff + 4u, layout) &&
                    vcs_guest::readIn(rdram, kTimerMsAddr, nowMs, layout) &&
                    vcs_guest::readIn(rdram, objPhys + kSplineStartTimeOff, startMs, layout))
                {
                    g_lastClockMs.store(nowMs, std::memory_order_relaxed);
                    float progress = 0.0f;
                    if (needsExactClock(nowMs, startMs) &&
                        vcs_guest::readIn(rdram, objPhys + kSplineDurationOff, durMs, layout) &&
                        computeSplineProgress(nowMs, startMs, durMs, progress))
                    {
                        ctx->f[12] = progress;
                        g_exact[3].fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
            g_orig[3](rdram, ctx, runtime);
        }
    }

    bool computeSplineProgress(uint32_t nowMs, int32_t startTimeMs, int32_t durationMs, float &outProgress) noexcept
    {
        if (durationMs == 0)
            return false;
        const int64_t elapsed = static_cast<int64_t>(nowMs) - static_cast<int64_t>(startTimeMs);
        outProgress = static_cast<float>(static_cast<double>(elapsed) / static_cast<double>(durationMs));
        return true;
    }

    bool recomputeSplineStartTime(uint32_t nowMs, int32_t durationMs, float progress, int32_t &outStartTimeMs) noexcept
    {
        if (!std::isfinite(progress))
            return false;
        const double v = static_cast<double>(nowMs) - static_cast<double>(durationMs) * static_cast<double>(progress);
        if (!fitsInt32(v))
            return false;
        outStartTimeMs = static_cast<int32_t>(std::trunc(v));
        return true;
    }

    bool applySplineSpeedChange(uint32_t nowMs, int32_t oldStartMs, int32_t oldDurationMs, float length,
                                float requestedSpeed, float &outSpeed, int32_t &outNewDurationMs,
                                int32_t &outNewStartMs) noexcept
    {
        if (oldDurationMs == 0 || !std::isfinite(length) || !std::isfinite(requestedSpeed))
            return false;

        const float speed = (requestedSpeed > kMinSplineSpeed) ? requestedSpeed : kMinSplineSpeed;
        const double newDurD = (static_cast<double>(length) / static_cast<double>(speed)) * 1000.0;
        if (!fitsInt32(newDurD))
            return false;
        const int32_t newDur = static_cast<int32_t>(std::trunc(newDurD));

        const double elapsed = static_cast<double>(static_cast<int64_t>(nowMs) - static_cast<int64_t>(oldStartMs));
        const double t = elapsed / static_cast<double>(oldDurationMs);
        const double newStartD = static_cast<double>(nowMs) - t * static_cast<double>(newDur);
        if (!fitsInt32(newStartD))
            return false;

        outSpeed = speed;
        outNewDurationMs = newDur;
        outNewStartMs = static_cast<int32_t>(std::trunc(newStartD));
        return true;
    }

    bool enabled() noexcept { return g_enabled.load(std::memory_order_relaxed); }

    void install(PS2Runtime &runtime)
    {
        g_enabled.store(!vcs_env::off("VCS_SCRIPTCAM60"), std::memory_order_relaxed);

        // Hook unconditionally so live `scriptcam 0|1` toggles work; when off, hooks tail-call g_orig immediately.
        const bool ok0 = vcs_hook::tryReplace(runtime, kFnSplineProgress, &hookSplineProgress, g_orig[0]);
        const bool ok1 = vcs_hook::tryReplace(runtime, kFnSplineSyncStart, &hookSplineSyncStart, g_orig[1]);
        const bool ok2 = vcs_hook::tryReplace(runtime, kFnSplineSetSpeed, &hookSplineSetSpeed, g_orig[2]);
        const bool ok3 = vcs_hook::tryReplace(runtime, kFnSplineEval, &hookSplineEval, g_orig[3]);

        std::fprintf(stderr, "[timing] script spline clock guard (VCS_SCRIPTCAM60=0 disables): %s (hooked=%d%d%d%d)\n",
                     (enabled() && ok0 && ok1 && ok2 && ok3) ? "active" : "disabled", ok0 ? 1 : 0, ok1 ? 1 : 0,
                     ok2 ? 1 : 0, ok3 ? 1 : 0);

        ps2control::addCommand("scriptcam", [](const std::string &args, ps2control::Reply reply) {
            if (args == "0" || args == "1")
                g_enabled.store(args == "1", std::memory_order_relaxed);
            else if (args == "reset")
            {
                for (int i = 0; i < 4; ++i)
                {
                    g_calls[i].store(0u, std::memory_order_relaxed);
                    g_exact[i].store(0u, std::memory_order_relaxed);
                }
            }
            const uint32_t clockMs = g_lastClockMs.load(std::memory_order_relaxed);
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "ok scriptcam=%d hooked=%d%d%d%d clock_ms=%u calls=%llu/%llu/%llu/%llu exact=%llu/%llu/%llu/%llu",
                          enabled() ? 1 : 0, g_orig[0] ? 1 : 0, g_orig[1] ? 1 : 0, g_orig[2] ? 1 : 0, g_orig[3] ? 1 : 0,
                          clockMs, static_cast<unsigned long long>(g_calls[0].load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_calls[1].load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_calls[2].load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_calls[3].load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_exact[0].load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_exact[1].load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_exact[2].load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_exact[3].load(std::memory_order_relaxed)));
            reply(buf);
        });
    }
}
