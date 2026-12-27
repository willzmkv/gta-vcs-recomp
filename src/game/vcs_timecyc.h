// [gta-recomp][sa] Timecycle +/-1 ULP flicker hysteresis guard for GTA: Vice City Stories (SLUS-21590).
//
// CTimeCycle::Update (0x001CCEC0 -> 0x001CCF20) blends hourly colour sets into the current colour set inside the
// CTimeCycle object at *0x00486838 (+0x3280..+0x3364). Floating-point rounding noise of `a*(1-t) + b*t` around
// plateau hours can flip truncated integer colour channels by 1 level or ambient floats by ~1/255 across updates.
//
// Strictly Rule 2 before-only hooks (zero post-call state restoration):
//   - 0x001CCF20 (CTimeCycle recalc): marks that the current colour set is being recomputed this frame.
//   - 0x0040CE30 (called at 0x003BAC18 in CGame::Process, immediately after 0x001CCEC0, $ra == 0x003BAC20):
//     applies hysteresis to the statically verified float / int32 / int16 fields when recalc ran this frame,
//     leaving state/control fields (+0x3368..+0x3378) untouched.
//
// Switches (Rule 1):
//   VCS_TIMECYC_HYST=0  disable timecycle hysteresis (default: on)
#pragma once

#include "game/vcs_guest.h"

#include <array>
#include <cstdint>

class PS2Runtime;

namespace vcs::timecyc
{
    // Verified VCS SLUS-21590 CTimeCycle layout (docs/game-internals.md §12n, FUN_001CCF20).
    constexpr uint32_t kTimeCyclePtrAddr = 0x00486838u;
    constexpr uint32_t kExtraColourInterOff = 0x3378u; // float: 0 or 1 -> 16-frame cadence; (0,1) -> every frame
    constexpr uint32_t kTimeCycleMinSize = 0x337Cu;

    // Update-count hold thresholds:
    //  - Outside interior blends, FUN_001CCEC0 only calls FUN_001CCF20 every 16 frames ((m_FrameCounter & 0xF) == 0),
    //    so 3 consecutive matching updates (~48 frames) blocks alternating +/-1 flicker while allowing slow ramps.
    //  - During interior blends (0 < extraInter < 1), FUN_001CCF20 runs every frame, matching SA's 30-frame hold.
    constexpr uint32_t kHoldUpdatesCadenced = 3u;
    constexpr uint32_t kHoldUpdatesPerFrame = 30u;

    constexpr size_t kFloatFieldCount = 30u;
    constexpr size_t kInt32FieldCount = 26u;
    constexpr size_t kInt16FieldCount = 3u;

    // Statically verified offsets inside *0x00486838 (never touches state fields +0x3368..+0x3378).
    constexpr std::array<uint32_t, kFloatFieldCount> kFloatOffsets = {
        // Ambient / Ambient_Obj / Ambient_Bl / Ambient_Obj_Bl / Directional RGB (15 floats)
        0x3280u, 0x3284u, 0x3288u, 0x328Cu, 0x3290u, 0x3294u, 0x3298u, 0x329Cu,
        0x32A0u, 0x32A4u, 0x32A8u, 0x32ACu, 0x32B0u, 0x32B4u, 0x32B8u,
        // SunSize, SpriteSize, SpriteBrightness (3 floats)
        0x32F8u, 0x32FCu, 0x3300u,
        // FarClip, FogStart, LightsOnGroundBrightness (3 floats)
        0x330Cu, 0x3310u, 0x331Cu,
        // Water / Blur / Radiosity / PostFX (9 floats)
        0x3344u, 0x3348u, 0x334Cu, 0x3350u, 0x3354u, 0x3358u, 0x335Cu, 0x3360u, 0x3364u,
    };

    constexpr std::array<uint32_t, kInt32FieldCount> kInt32Offsets = {
        // SkyTop RGB, SkyBottom RGB (6 int32s, written via cvt.w.s + swc1)
        0x32BCu, 0x32C0u, 0x32C4u, 0x32C8u, 0x32CCu, 0x32D0u,
        // FogColour RGB (3 int32s, written via sw)
        0x32D4u, 0x32D8u, 0x32DCu,
        // SunCore RGB, SunCorona RGB (6 int32s, written via cvt.w.s + swc1)
        0x32E0u, 0x32E4u, 0x32E8u, 0x32ECu, 0x32F0u, 0x32F4u,
        // Cloud/misc int32s (2 int32s, written via sw $zero / cvt.w.s + swc1)
        0x3314u, 0x3318u,
        // LowClouds / FluffyCloudsTop / FluffyCloudsBottom RGB (9 int32s, written via cvt.w.s + swc1)
        0x3320u, 0x3324u, 0x3328u, 0x332Cu, 0x3330u, 0x3334u, 0x3338u, 0x333Cu, 0x3340u,
    };

    constexpr std::array<uint32_t, kInt16FieldCount> kInt16Offsets = {
        // ShadowStrength, LightShadowStrength, PoleShadowStrength (3 int16s; +0x330A is padding)
        0x3304u, 0x3306u, 0x3308u,
    };

    struct Stats
    {
        uint64_t calls = 0;
        uint64_t held = 0;
        uint64_t accepted = 0;
    };

    // Pure testable seam: fixed-capacity, zero-allocation hysteresis filter over VCS's CTimeCycle current colour set.
    class TimeCycleHysteresis
    {
    public:
        void reset() noexcept;
        void resetCounters() noexcept;

        // Apply hysteresis in-place to the current colour set at `tcAddr`.
        // Returns false if `ram` is null or `tcAddr` is out of guest RAM bounds.
        bool apply(uint8_t *ram, uint32_t tcAddr, const vcs_guest::ExtendedLayout &layout,
                   uint32_t holdFrames) noexcept;

        Stats stats() const noexcept { return m_stats; }

    private:
        struct IntLane
        {
            int32_t held = 0;
            int32_t cand = 0;
            uint32_t seen = 0;
            bool valid = false;
        };
        struct FloatLane
        {
            float held = 0.0f;
            float cand = 0.0f;
            uint32_t seen = 0;
            bool valid = false;
        };

        int32_t settleInt(IntLane &lane, int32_t value, uint32_t holdFrames) noexcept;
        float settleFloat(FloatLane &lane, float value, uint32_t holdFrames) noexcept;

        uint32_t m_lastTcAddr = 0;
        std::array<IntLane, kInt32FieldCount> m_i32{};
        std::array<IntLane, kInt16FieldCount> m_i16{};
        std::array<FloatLane, kFloatFieldCount> m_f32{};
        Stats m_stats{};
    };

    void install(PS2Runtime &runtime);
    bool enabled() noexcept;
}
