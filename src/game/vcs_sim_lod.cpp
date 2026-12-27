// Ambient simulation LOD (Frente D / Passo 2.3): time-slices ambient (createdBy == 1) vehicles outside the near
// radius when host FPS >= 50, with controlled CTimer::ms_fTimeStep compensation on active update ticks.
#include "game/vcs_sim_lod.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vcs::sim_lod
{
    namespace
    {
        constexpr uint32_t kWorldProcess = 0x001933C0u;       // CWorld::Process
        constexpr uint32_t kCarProcessControl = 0x0013A0A0u;  // CAutomobile::ProcessControl
        constexpr uint32_t kBikeProcessControl = 0x00337208u; // CBike::ProcessControl
        constexpr uint32_t kProcessCollision = 0x00348D40u;   // CPhysical::ProcessCollision

        constexpr uint32_t kVehiclePoolPtr = 0x00487A98u;
        constexpr uint32_t kVehicleStride = 0x8C0u;
        constexpr uint32_t kMaxVehSlots = 1024u;
        constexpr uint32_t kCarVtable = 0x0048F8C0u;
        constexpr uint32_t kBikeVtable = 0x00490F10u;

        constexpr uint32_t kTimeStep = 0x004CD110u;     // CTimer::ms_fTimeStep
        constexpr uint32_t kFrameCounter = 0x004CD124u; // CTimer::m_FrameCounter
        constexpr uint32_t kFreezeFlag = 0x004CD2D4u;   // u8 non-zero in cutscenes
        constexpr uint32_t kCameraPos = 0x006F4500u;    // camera world pos xyz
        constexpr uint32_t kCameraFront = 0x006F44E0u;  // camera forward xyz
        constexpr uint32_t kPlayerWorldBase = 0x004E4910u;

        constexpr float kNearInViewFps60 = 130.0f;
        constexpr float kNearInViewHighFps = 90.0f;
        constexpr float kFarRadius = 160.0f;
        constexpr float kBehindNearRadius = 60.0f;
        constexpr float kBehindFarRadius = 130.0f;
        constexpr float kMaxCompensatedStep = 2.5f;

        std::atomic<bool> g_enabled{false}; // off by default: no gain measured (DECISIONS.md 2026-12-23)
        PS2Runtime::RecompiledFunction g_origWorldProcess = nullptr;
        PS2Runtime::RecompiledFunction g_origCarControl = nullptr;
        PS2Runtime::RecompiledFunction g_origBikeControl = nullptr;
        PS2Runtime::RecompiledFunction g_origProcessCollision = nullptr;

        struct SlotLod
        {
            int32_t frame = -1;
            uint32_t ent = 0;
            uint8_t every = 1;
            bool skip = false;
        };
        SlotLod g_slots[kMaxVehSlots];

        std::chrono::steady_clock::time_point g_lastWorldTick{};
        bool g_hasTick = false;
        float g_smoothedFps = 60.0f;
        bool g_fpsGateActive = false;

        std::atomic<uint64_t> g_statUpdated{0};
        std::atomic<uint64_t> g_statSkipped{0};
        std::atomic<uint32_t> g_statLastEveryGt1{0};

        inline uint32_t rdU32(const uint8_t *ram, uint32_t addr) noexcept
        {
            uint32_t v = 0;
            std::memcpy(&v, ram + (addr & PS2_RAM_MASK), 4u);
            return v;
        }
        inline int32_t rdS32(const uint8_t *ram, uint32_t addr) noexcept
        {
            int32_t v = 0;
            std::memcpy(&v, ram + (addr & PS2_RAM_MASK), 4u);
            return v;
        }
        inline uint64_t rdU64(const uint8_t *ram, uint32_t addr) noexcept
        {
            uint64_t v = 0;
            std::memcpy(&v, ram + (addr & PS2_RAM_MASK), 8u);
            return v;
        }
        inline float rdF32(const uint8_t *ram, uint32_t addr) noexcept
        {
            float v = 0.0f;
            std::memcpy(&v, ram + (addr & PS2_RAM_MASK), 4u);
            return v;
        }
        inline void wrF32(uint8_t *ram, uint32_t addr, float v) noexcept
        {
            std::memcpy(ram + (addr & PS2_RAM_MASK), &v, 4u);
        }

        inline bool validRamAddr(uint32_t addr, uint32_t size) noexcept
        {
            const uint32_t phys = addr & 0x1FFFFFFFu;
            return addr != 0u && (addr & 3u) == 0u && phys + size <= PS2_RAM_SIZE;
        }

        struct TimeStepScope
        {
            uint8_t *ram = nullptr;
            float saved = 0.0f;
            bool modified = false;

            TimeStepScope(uint8_t *rdram, uint8_t every) noexcept
            {
                if (every > 1u && rdram)
                {
                    ram = rdram;
                    saved = rdF32(rdram, kTimeStep);
                    const float scaled = std::min(saved * static_cast<float>(every), kMaxCompensatedStep);
                    if (scaled > saved)
                    {
                        wrF32(rdram, kTimeStep, scaled);
                        modified = true;
                    }
                }
            }
            ~TimeStepScope()
            {
                if (modified && ram)
                    wrF32(ram, kTimeStep, saved);
            }
        };

        void updateHostFpsGate(const uint8_t *rdram) noexcept
        {
            const auto now = std::chrono::steady_clock::now();
            if (g_hasTick)
            {
                const float dt = std::chrono::duration<float>(now - g_lastWorldTick).count();
                if (dt > 0.0005f && dt < 0.25f)
                {
                    const float inst = 1.0f / dt;
                    g_smoothedFps = g_smoothedFps * 0.85f + inst * 0.15f;
                }
            }
            g_lastWorldTick = now;
            g_hasTick = true;

            if (!g_enabled.load(std::memory_order_relaxed) || rdram[kFreezeFlag & PS2_RAM_MASK] != 0u)
            {
                g_fpsGateActive = false;
                return;
            }
            if (g_fpsGateActive)
                g_fpsGateActive = g_smoothedFps >= 48.0f;
            else
                g_fpsGateActive = g_smoothedFps >= 52.0f;
        }

        const SlotLod *vehicleLodDecision(const uint8_t *rdram, uint32_t veh) noexcept
        {
            if (!g_fpsGateActive || !validRamAddr(veh, kVehicleStride))
                return nullptr;

            const uint32_t pool = rdU32(rdram, kVehiclePoolPtr);
            if (!validRamAddr(pool, 16u))
                return nullptr;
            const uint32_t entries = rdU32(rdram, pool);
            const uint32_t size = std::min(rdU32(rdram, pool + 8u), kMaxVehSlots);
            if (entries == 0u || veh < entries)
                return nullptr;
            const uint32_t diff = veh - entries;
            if (diff >= size * kVehicleStride || (diff % kVehicleStride) != 0u)
                return nullptr;
            const uint32_t slot = diff / kVehicleStride;
            const uint32_t frame = rdU32(rdram, kFrameCounter);
            SlotLod &s = g_slots[slot];
            if (s.frame == static_cast<int32_t>(frame) && s.ent == veh)
                return &s;

            s.frame = static_cast<int32_t>(frame);
            s.ent = veh;
            s.every = 1u;
            s.skip = false;

            const uint32_t vt = rdU32(rdram, veh + 0x5Cu);
            if (vt != kCarVtable && vt != kBikeVtable)
                return &s;
            if (rdram[(veh + 0x264u) & PS2_RAM_MASK] != 1u) // strict createdBy == 1 ambient check
                return &s;
            if (veh == rdU32(rdram, kPlayerWorldBase + 0x450u))
                return &s;
            if (rdram[(veh + 0x232u) & PS2_RAM_MASK] != 0u || rdram[(veh + 0x234u) & PS2_RAM_MASK] != 0u)
                return &s;
            if ((rdU64(rdram, veh + 0x268u) & 0x20u) != 0u) // emergency siren/alarm
                return &s;
            if ((rdU64(rdram, veh + 0x260u) & 0x80000000000ull) != 0u)
                return &s;
            if (rdF32(rdram, veh + 0x27Cu) < 250.0f || rdF32(rdram, veh + 0x10Cu) > 0.0f)
                return &s;

            const uint32_t status = static_cast<uint32_t>((rdU64(rdram, veh + 0x48u) >> 4u) & 0x1Fu);
            if (status != 2u && status != 4u) // only rails (2) or parked (4); active physics (3) stays 1:1
                return &s;

            const uint32_t drv = rdU32(rdram, veh + 0x384u);
            if (drv != 0u)
            {
                if (!validRamAddr(drv, 0x900u))
                    return &s;
                const int32_t drvCreated = rdS32(rdram, drv + 0x8F4u);
                const int32_t drvState = rdS32(rdram, drv + 0x8C4u);
                if (drvCreated != 1 || (drvState != 0x37 && drvState != 0x3A))
                    return &s;
            }

            const float vx = rdF32(rdram, veh + 0x30u);
            const float vy = rdF32(rdram, veh + 0x34u);
            const float vz = rdF32(rdram, veh + 0x38u);
            const float cx = rdF32(rdram, kCameraPos + 0u);
            const float cy = rdF32(rdram, kCameraPos + 4u);
            const float cz = rdF32(rdram, kCameraPos + 8u);
            const float dx = vx - cx, dy = vy - cy, dz = vz - cz;
            const float d2 = dx * dx + dy * dy;

            const uint32_t playerPed = rdU32(rdram, kPlayerWorldBase);
            if (validRamAddr(playerPed, 0x40u))
            {
                const float pdx = vx - rdF32(rdram, playerPed + 0x30u);
                const float pdy = vy - rdF32(rdram, playerPed + 0x34u);
                if (pdx * pdx + pdy * pdy <= kBehindNearRadius * kBehindNearRadius)
                    return &s;
            }

            const float fx = rdF32(rdram, kCameraFront + 0u);
            const float fy = rdF32(rdram, kCameraFront + 4u);
            const float fz = rdF32(rdram, kCameraFront + 8u);
            const float along = dx * fx + dy * fy + dz * fz;
            const bool inCone = along >= 0.15f * std::sqrt(d2 + dz * dz);

            const float inViewNear = (g_smoothedFps >= 90.0f) ? kNearInViewHighFps : kNearInViewFps60;
            if (!inCone)
            {
                if (d2 > kBehindFarRadius * kBehindFarRadius)
                    s.every = 3u;
                else if (d2 > kBehindNearRadius * kBehindNearRadius)
                    s.every = 2u;
            }
            else if (d2 > kFarRadius * kFarRadius)
            {
                s.every = 3u;
            }
            else if (d2 > inViewNear * inViewNear)
            {
                s.every = 2u;
            }

            s.skip = (s.every > 1u) && ((frame + slot) % s.every != 0u);
            if (s.every > 1u)
                g_statLastEveryGt1.fetch_add(1, std::memory_order_relaxed);
            return &s;
        }

        PS2_GUEST_CC void worldProcessHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kWorldProcess)
            {
                g_statLastEveryGt1.store(0u, std::memory_order_relaxed);
                updateHostFpsGate(rdram);
            }
            g_origWorldProcess(rdram, ctx, runtime);
        }

        template <uint32_t Pc, PS2Runtime::RecompiledFunction *OrigFn>
        PS2_GUEST_CC void vehControlHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == Pc)
            {
                if (const SlotLod *s = vehicleLodDecision(rdram, GPR_U32(ctx, 4)); s && s->every > 1u)
                {
                    if (s->skip)
                    {
                        g_statSkipped.fetch_add(1, std::memory_order_relaxed);
                        ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    g_statUpdated.fetch_add(1, std::memory_order_relaxed);
                    TimeStepScope stepGuard(rdram, s->every);
                    (*OrigFn)(rdram, ctx, runtime);
                    return;
                }
            }
            (*OrigFn)(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void vehCollisionHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kProcessCollision)
            {
                if (const SlotLod *s = vehicleLodDecision(rdram, GPR_U32(ctx, 4)); s && s->every > 1u)
                {
                    if (s->skip)
                    {
                        ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    TimeStepScope stepGuard(rdram, s->every);
                    g_origProcessCollision(rdram, ctx, runtime);
                    return;
                }
            }
            g_origProcessCollision(rdram, ctx, runtime);
        }
    } // namespace

    void registerSettings()
    {
        settings::Spec s;
        s.key = "world.sim_lod";
        s.page = "Graphics";
        s.section = "Distance and population (experimental)";
        s.label = "Simulation LOD";
        s.help = "Reduces simulation update rate for distant ambient traffic above 50 fps with time-step compensation. "
                 "Never affects mission or player vehicles.";
        s.type = settings::Type::Toggle;
        s.defaultValue = 0;
        s.env = "VCS_SIM_LOD";
        s.onChange = [](int v) { g_enabled.store(v != 0, std::memory_order_relaxed); };
        settings::add(s);
    }

    bool enabled() noexcept
    {
        return g_enabled.load(std::memory_order_relaxed);
    }

    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("VCS_SIM_LOD");
        if (env && (env[0] == '0' || env[0] == '1') && env[1] == '\0')
            g_enabled.store(env[0] == '1', std::memory_order_relaxed);

        if ((g_origWorldProcess = runtime.lookupFunction(kWorldProcess)))
            runtime.replaceFunction(kWorldProcess, &worldProcessHook);
        if ((g_origCarControl = runtime.lookupFunction(kCarProcessControl)))
            runtime.replaceFunction(kCarProcessControl, &vehControlHook<kCarProcessControl, &g_origCarControl>);
        if ((g_origBikeControl = runtime.lookupFunction(kBikeProcessControl)))
            runtime.replaceFunction(kBikeProcessControl, &vehControlHook<kBikeProcessControl, &g_origBikeControl>);
        if ((g_origProcessCollision = runtime.lookupFunction(kProcessCollision)))
            runtime.replaceFunction(kProcessCollision, &vehCollisionHook);

        ps2control::addCommand("simlod", [](const std::string &, ps2control::Reply reply) {
            char text[160];
            std::snprintf(text, sizeof(text), "ok on=%d gate=%d fps=%.1f sliced_active=%u updated=%llu skipped=%llu",
                          enabled() ? 1 : 0, g_fpsGateActive ? 1 : 0, g_smoothedFps,
                          g_statLastEveryGt1.load(std::memory_order_relaxed),
                          static_cast<unsigned long long>(g_statUpdated.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_statSkipped.load(std::memory_order_relaxed)));
            reply(text);
        });
    }
}
