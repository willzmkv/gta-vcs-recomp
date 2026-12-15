// [gta-recomp][sa] Long-session float32 clock precision guard for GTA: Vice City Stories (SLUS-21590).
//
// In VCS, CCamera::Process (0x00378DD8) and CamShake already subtract CTimer::m_snTimeInMilliseconds (0x004CD104) as
// exact 32-bit integers before converting to float, so camera transitions/shakes do not suffer float32 quantization.
// However, the scripted spline/path interpolator leaf functions (0x0047FC60, 0x002D1D90, 0x002D1230) convert `now`
// and `startTime` to float32 BEFORE subtracting. Above 2^24 ms (~4.66 hours of save uptime), float(now) quantizes
// to 2/4/8/16/32 ms steps, causing scripted paths to stutter or stall at 60+ fps.
//
// All three hooked functions are verified pure leaf functions (zero calls, zero syscalls, zero checkpoints) and are
// handled via Rule 2 full replacement ONLY when the clock crosses the 2^24 ms exact-float ceiling (leaving < 4.66 h
// runs bit-identical to original guest FPU execution).
//
// Switches (Rule 1):
//   VCS_SCRIPTCAM60=0  disable high-uptime int64/double spline clock math (default: on)
#pragma once

#include <cstdint>

class PS2Runtime;

namespace vcs::timing_scriptcam
{
    // Verified VCS SLUS-21590 addresses & spline interpolator layout (docs/game-internals.md §12n).
    constexpr uint32_t kTimerMsAddr = 0x004CD104u; // CTimer::m_snTimeInMilliseconds
    constexpr uint32_t kSplineStartTimeOff = 0x70u; // int32_t m_nStartTime
    constexpr uint32_t kSplineDurationOff = 0x74u;  // int32_t m_nDuration
    constexpr uint32_t kSplineLengthOff = 0x84u;    // float m_fLength
    constexpr uint32_t kSplineSpeedOff = 0x88u;     // float m_fSpeed
    constexpr uint32_t kSplineProgressOff = 0x90u;  // float m_fProgress
    constexpr uint32_t kSplineMinSize = 0x94u;

    constexpr float kMinSplineSpeed = 0.01f;        // 0x3C23D70A in FUN_002D1230
    constexpr uint32_t kExactFloatLimit = 1u << 24; // 16,777,216 ms (~4.66 h): exact float32 integer ceiling

    // Pure testable seam for FUN_0047FC60: exact ((nowMs - startTimeMs) / durationMs) in double precision.
    // Returns false if durationMs == 0 so the caller can fall back to the original guest code (preserving DZ flag).
    bool computeSplineProgress(uint32_t nowMs, int32_t startTimeMs, int32_t durationMs, float &outProgress) noexcept;

    // Pure testable seam for FUN_002D1D90: exact trunc(nowMs - durationMs * progress) toward zero.
    // Returns false if progress is non-finite or the result overflows int32_t.
    bool recomputeSplineStartTime(uint32_t nowMs, int32_t durationMs, float progress, int32_t &outStartTimeMs) noexcept;

    // Pure testable seam for FUN_002D1230: update speed, duration, and startTime preserving exact progress `t`.
    // Returns false if oldDurationMs == 0 or any input/intermediate overflows int32_t / is non-finite.
    bool applySplineSpeedChange(uint32_t nowMs, int32_t oldStartMs, int32_t oldDurationMs, float length,
                                float requestedSpeed, float &outSpeed, int32_t &outNewDurationMs,
                                int32_t &outNewStartMs) noexcept;

    void install(PS2Runtime &runtime);
    bool enabled() noexcept;
}
