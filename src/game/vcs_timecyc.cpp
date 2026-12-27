// [gta-recomp][sa] Timecycle +/-1 ULP flicker hysteresis guard for GTA: Vice City Stories (SLUS-21590).
//
// Strictly Rule 2 before-only hooks:
//   - 0x001CCF20 (CTimeCycle recalc): marks `g_recalcRanThisFrame = true`.
//   - 0x0040CE30 (called at 0x003BAC18 in CGame::Process, $ra == 0x003BAC20, right after 0x001CCEC0):
//     applies TimeCycleHysteresis when recalc ran this frame.
#include "game/vcs_timecyc.h"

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

namespace vcs::timecyc
{
    namespace
    {
        constexpr uint32_t kFnTimeCycleCalc = 0x001CCF20u;
        constexpr uint32_t kTimeCycleCalcRa = 0x001CCF14u; // call site 0x001CCF0C inside CTimeCycle::Update (0x001CCEC0)
        constexpr uint32_t kFnPostTimeCycle = 0x0040CE30u;
        constexpr uint32_t kPostTimeCycleRa = 0x003BAC20u; // call site 0x003BAC18 in CGame::Process (0x003BA8D8)

        constexpr float kFloatRelNoiseEps = 2.5e-4f;
        constexpr float kFloatColorStepEps = 1.2f / 255.0f;

        std::atomic<bool> g_enabled{true};
        std::atomic<bool> g_resetRequested{false};
        std::atomic<bool> g_resetCountersRequested{false};
        std::atomic<uint64_t> g_statCalls{0};
        std::atomic<uint64_t> g_statHeld{0};
        std::atomic<uint64_t> g_statAccepted{0};

        // Game-thread-only state (never mutated from control thread directly).
        bool g_recalcRanThisFrame = false;
        TimeCycleHysteresis g_hysteresis;

        PS2Runtime::RecompiledFunction g_origTimeCycleCalc = nullptr;
        PS2Runtime::RecompiledFunction g_origPostTimeCycle = nullptr;

        // Rule 2 before-only hook on CTimeCycle inner recalc (0x001CCF20, gated to CTimeCycle::Update 0x001CCEC0).
        PS2_GUEST_CC void hookTimeCycleCalc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kTimeCycleCalcRa && g_enabled.load(std::memory_order_acquire))
                g_recalcRanThisFrame = true;
            g_origTimeCycleCalc(rdram, ctx, runtime);
        }

        // Rule 2 before-only hook on 0x0040CE30 (invoked at 0x003BAC18 immediately after CTimeCycle::Update).
        PS2_GUEST_CC void hookPostTimeCycle(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kPostTimeCycleRa)
            {
                const bool on = g_enabled.load(std::memory_order_acquire);
                if (g_resetRequested.exchange(false, std::memory_order_acq_rel))
                {
                    g_hysteresis.reset();
                    g_recalcRanThisFrame = false;
                }
                if (g_resetCountersRequested.exchange(false, std::memory_order_acq_rel))
                {
                    g_hysteresis.resetCounters();
                    g_statCalls.store(0u, std::memory_order_relaxed);
                    g_statHeld.store(0u, std::memory_order_relaxed);
                    g_statAccepted.store(0u, std::memory_order_relaxed);
                }

                if (on && g_recalcRanThisFrame && rdram)
                {
                    g_recalcRanThisFrame = false;
                    const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
                    uint32_t tcAddr = 0u;
                    uint32_t tcPhys = 0u;
                    if (vcs_guest::readIn(rdram, kTimeCyclePtrAddr, tcAddr, layout) && tcAddr != 0u &&
                        (tcAddr & 3u) == 0u && vcs_guest::unmaskRam(tcAddr, tcPhys) &&
                        vcs_guest::inRam(tcPhys, kTimeCycleMinSize, layout))
                    {
                        float extraInter = 0.0f;
                        (void)vcs_guest::readIn(rdram, tcPhys + kExtraColourInterOff, extraInter, layout);
                        const bool inInteriorBlend = std::isfinite(extraInter) && extraInter > 0.0f && extraInter < 1.0f;
                        const uint32_t holdFrames = inInteriorBlend ? kHoldUpdatesPerFrame : kHoldUpdatesCadenced;
                        if (g_hysteresis.apply(rdram, tcAddr, layout, holdFrames))
                        {
                            const Stats s = g_hysteresis.stats();
                            g_statCalls.store(s.calls, std::memory_order_relaxed);
                            g_statHeld.store(s.held, std::memory_order_relaxed);
                            g_statAccepted.store(s.accepted, std::memory_order_relaxed);
                        }
                    }
                }
                else
                {
                    g_recalcRanThisFrame = false;
                }
            }
            g_origPostTimeCycle(rdram, ctx, runtime);
        }
    }

    void TimeCycleHysteresis::reset() noexcept
    {
        m_lastTcAddr = 0u;
        m_i32.fill(IntLane{});
        m_i16.fill(IntLane{});
        m_f32.fill(FloatLane{});
    }

    void TimeCycleHysteresis::resetCounters() noexcept
    {
        m_stats = Stats{};
    }

    int32_t TimeCycleHysteresis::settleInt(IntLane &lane, int32_t value, uint32_t holdFrames) noexcept
    {
        if (!lane.valid)
        {
            lane = {value, value, 0u, true};
            return value;
        }
        if (value == lane.held)
        {
            lane.seen = 0u;
            return lane.held;
        }
        const int64_t diff = static_cast<int64_t>(value) - static_cast<int64_t>(lane.held);
        if (diff > 1 || diff < -1)
        {
            lane.held = lane.cand = value;
            lane.seen = 0u;
            ++m_stats.accepted;
            return value;
        }
        if (value == lane.cand)
            ++lane.seen;
        else
        {
            lane.cand = value;
            lane.seen = 1u;
        }
        if (holdFrames <= 1u || lane.seen >= holdFrames)
        {
            lane.held = value;
            lane.seen = 0u;
            ++m_stats.accepted;
            return value;
        }
        ++m_stats.held;
        return lane.held;
    }

    float TimeCycleHysteresis::settleFloat(FloatLane &lane, float value, uint32_t holdFrames) noexcept
    {
        if (!std::isfinite(value))
            return value;
        if (!lane.valid)
        {
            lane = {value, value, 0u, true};
            return value;
        }
        const float af = std::fabs(lane.held);
        const float d = std::fabs(value - lane.held);
        if (d <= af * kFloatRelNoiseEps)
        {
            lane.seen = 0u;
            return lane.held;
        }
        if (af <= 1.0f && d <= kFloatColorStepEps)
        {
            if (std::fabs(value - lane.cand) <= af * kFloatRelNoiseEps)
                ++lane.seen;
            else
            {
                lane.cand = value;
                lane.seen = 1u;
            }
            if (holdFrames <= 1u || lane.seen >= holdFrames)
            {
                lane.held = value;
                lane.seen = 0u;
                ++m_stats.accepted;
                return lane.held;
            }
            ++m_stats.held;
            return lane.held;
        }
        lane.held = lane.cand = value;
        lane.seen = 0u;
        ++m_stats.accepted;
        return lane.held;
    }

    bool TimeCycleHysteresis::apply(uint8_t *ram, uint32_t tcAddr, const vcs_guest::ExtendedLayout &layout,
                                    uint32_t holdFrames) noexcept
    {
        uint32_t tcPhys = 0u;
        if (!ram || tcAddr == 0u || (tcAddr & 3u) != 0u || !vcs_guest::unmaskRam(tcAddr, tcPhys) ||
            !vcs_guest::inRam(tcPhys, kTimeCycleMinSize, layout))
            return false;

        if (tcPhys != m_lastTcAddr)
        {
            reset();
            m_lastTcAddr = tcPhys;
        }

        ++m_stats.calls;

        for (size_t i = 0; i < kFloatFieldCount; ++i)
        {
            const uint32_t addr = tcPhys + kFloatOffsets[i];
            float cur = 0.0f;
            if (!vcs_guest::readIn(ram, addr, cur, layout))
                continue;
            const float out = settleFloat(m_f32[i], cur, holdFrames);
            if (out != cur && std::isfinite(out))
                (void)vcs_guest::writeIn(ram, addr, out, layout);
        }

        for (size_t i = 0; i < kInt32FieldCount; ++i)
        {
            const uint32_t addr = tcPhys + kInt32Offsets[i];
            int32_t cur = 0;
            if (!vcs_guest::readIn(ram, addr, cur, layout))
                continue;
            const int32_t out = settleInt(m_i32[i], cur, holdFrames);
            if (out != cur)
                (void)vcs_guest::writeIn(ram, addr, out, layout);
        }

        for (size_t i = 0; i < kInt16FieldCount; ++i)
        {
            const uint32_t addr = tcPhys + kInt16Offsets[i];
            int16_t cur = 0;
            if (!vcs_guest::readIn(ram, addr, cur, layout))
                continue;
            const int32_t out = settleInt(m_i16[i], static_cast<int32_t>(cur), holdFrames);
            if (out != static_cast<int32_t>(cur))
                (void)vcs_guest::writeIn(ram, addr, static_cast<int16_t>(out), layout);
        }

        return true;
    }

    bool enabled() noexcept { return g_enabled.load(std::memory_order_acquire); }

    void install(PS2Runtime &runtime)
    {
        g_enabled.store(!vcs_env::off("VCS_TIMECYC_HYST"), std::memory_order_release);

        // Hook unconditionally so live `timecyc 0|1` toggles work cleanly.
        const bool okCalc = vcs_hook::tryReplace(runtime, kFnTimeCycleCalc, &hookTimeCycleCalc, g_origTimeCycleCalc);
        const bool okPost = vcs_hook::tryReplace(runtime, kFnPostTimeCycle, &hookPostTimeCycle, g_origPostTimeCycle);

        std::fprintf(stderr, "[timing] timecycle hysteresis guard (VCS_TIMECYC_HYST=0 disables): %s (hooked=%d%d)\n",
                     (enabled() && okCalc && okPost) ? "active" : "disabled", okCalc ? 1 : 0, okPost ? 1 : 0);

        ps2control::addCommand("timecyc", [](const std::string &args, ps2control::Reply reply) {
            if (args == "0")
            {
                g_resetRequested.store(true, std::memory_order_relaxed);
                g_enabled.store(false, std::memory_order_release);
            }
            else if (args == "1")
            {
                g_resetRequested.store(true, std::memory_order_relaxed);
                g_enabled.store(true, std::memory_order_release);
            }
            else if (args == "reset")
            {
                g_resetRequested.store(true, std::memory_order_relaxed);
                g_resetCountersRequested.store(true, std::memory_order_release);
                g_statCalls.store(0u, std::memory_order_relaxed);
                g_statHeld.store(0u, std::memory_order_relaxed);
                g_statAccepted.store(0u, std::memory_order_relaxed);
            }
            char buf[192];
            std::snprintf(buf, sizeof(buf), "ok timecyc=%d hooked=%d%d calls=%llu held=%llu accepted=%llu",
                          enabled() ? 1 : 0, g_origTimeCycleCalc ? 1 : 0, g_origPostTimeCycle ? 1 : 0,
                          static_cast<unsigned long long>(g_statCalls.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_statHeld.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_statAccepted.load(std::memory_order_relaxed)));
            reply(buf);
        });
    }
}
