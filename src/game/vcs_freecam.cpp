// See vcs_freecam.h and docs/TRAINER.md.
#include "game/vcs_freecam.h"

#include "game/vcs_aim.h"
#include "game/vcs_executions.h"
#include "game/vcs_input.h"
#include "game/vcs_trainer.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include "runtime/ps2_host_std.h"

namespace vcs::freecam
{
    namespace
    {
        constexpr uint32_t kRamMask = PS2_RAM_MASK;
        // TheCamera and its CCams (game-internals.md 12b)
        constexpr uint32_t kTheCamera = 0x006F44D0u;
        constexpr uint32_t kActiveCam = kTheCamera + 0x50u; // byte: which of Cams[3] is active
        constexpr uint32_t kCams = kTheCamera + 0x70u, kCamSize = 0x270u;
        constexpr uint32_t kCamFront = 0x10u, kCamSource = 0x20u, kCamUp = 0x60u, kCamFov = 0x134u, kCamTarget = 0x1A0u;
        constexpr uint32_t kCamHeightRoutines = 0x002A2ED0u; // CCam::ProcessSpecialHeightRoutines(cam), right after
                                                             // CCam::Process (FUN_00294540)

        constexpr float kTurnRate = 2.5f;   // radians a second, the stick at full tilt (the game's own top speed)
        constexpr float kZoomRate = 40.0f;  // degrees a second
        constexpr float kPitchLimit = 1.55f;

        PS2Runtime::RecompiledFunction g_origHeight = nullptr;
        std::atomic<bool> g_installed{false};

        // game thread
        bool g_flying = false;
        float g_x = 0, g_y = 0, g_z = 0, g_yaw = 0, g_pitch = 0, g_fov = 70;
        std::chrono::steady_clock::time_point g_last{};

        std::mutex g_poseMutex;
        Pose g_pose;
        bool g_placed = false; // place(): a pose waiting for the next update (under g_poseMutex)
        float g_place[5] = {};
        bool g_orbiting = false; // orbit() (under g_poseMutex)
        float g_orbit[3] = {};

        float rdf(const uint8_t *ram, uint32_t a)
        {
            float v;
            std::memcpy(&v, ram + (a & kRamMask), 4);
            return v;
        }
        void wrf(uint8_t *ram, uint32_t a, float v) { std::memcpy(ram + (a & kRamMask), &v, 4); }
        void wrVec(uint8_t *ram, uint32_t a, float x, float y, float z)
        {
            wrf(ram, a, x);
            wrf(ram, a + 4, y);
            wrf(ram, a + 8, z);
        }

        bool activeCam(const uint8_t *ram, uint32_t cam) { return cam == kCams + ram[kActiveCam] * kCamSize; }

        // The camera where the game's camera was: no jump when the free camera starts.
        void begin(const uint8_t *ram, uint32_t cam)
        {
            g_x = rdf(ram, cam + kCamSource);
            g_y = rdf(ram, cam + kCamSource + 4);
            g_z = rdf(ram, cam + kCamSource + 8);
            const float fx = rdf(ram, cam + kCamFront), fy = rdf(ram, cam + kCamFront + 4), fz = rdf(ram, cam + kCamFront + 8);
            g_yaw = std::atan2(fy, fx);
            g_pitch = std::clamp(std::asin(std::clamp(fz, -1.0f, 1.0f)), -kPitchLimit, kPitchLimit);
            const float fov = rdf(ram, cam + kCamFov);
            g_fov = fov >= 10.0f && fov <= 130.0f ? fov : 70.0f;
            g_last = ps2x::hostNow();
            g_flying = true;
            std::fprintf(stderr, "[freecam] on at (%.1f, %.1f, %.1f)\n", g_x, g_y, g_z);
        }

        void end()
        {
            if (!g_flying)
                return;
            g_flying = false;
            std::lock_guard<std::mutex> lock(g_poseMutex);
            g_pose.active = false;
            std::fprintf(stderr, "[freecam] off\n");
        }

        // One camera update: the controls move and turn it (real time, so neither the frame rate nor the game speed
        // changes how fast it flies), then the CCam gets it.
        void update(uint8_t *ram, uint32_t cam)
        {
            const auto now = ps2x::hostNow();
            const float dt = std::clamp(std::chrono::duration<float>(now - g_last).count(), 0.0f, 0.1f);
            g_last = now;
            const input::FreeCamInput in = input::takeFreeCameraInput();

            g_yaw = std::remainder(g_yaw + in.turn + in.turnRate * kTurnRate * dt, 6.2831855f);
            g_pitch = std::clamp(g_pitch + in.tilt + in.tiltRate * kTurnRate * dt, -kPitchLimit, kPitchLimit);
            {
                std::lock_guard<std::mutex> lock(g_poseMutex);
                if (g_placed)
                {
                    g_x = g_place[0], g_y = g_place[1], g_z = g_place[2];
                    g_yaw = g_place[3], g_pitch = std::clamp(g_place[4], -kPitchLimit, kPitchLimit);
                    g_placed = false;
                }
            }
            g_fov = std::clamp(g_fov - in.zoom * kZoomRate * dt, 20.0f, 110.0f);

            const float cy = std::cos(g_yaw), sy = std::sin(g_yaw), cp = std::cos(g_pitch), sp = std::sin(g_pitch);
            const float front[3] = {cp * cy, cp * sy, sp};
            const float right[3] = {sy, -cy, 0.0f};
            const float up[3] = {-cy * sp, -sy * sp, cp};
            const float speed = static_cast<float>(trainer::freeCameraSpeed()) * (in.fast ? 4.0f : 1.0f) * (in.slow ? 0.25f : 1.0f);
            const float step = speed * dt;
            g_x += (front[0] * in.forward + right[0] * in.strafe) * step;
            g_y += (front[1] * in.forward + right[1] * in.strafe) * step;
            g_z += (front[2] * in.forward + in.rise) * step;

            wrVec(ram, cam + kCamSource, g_x, g_y, g_z);
            wrVec(ram, cam + kCamFront, front[0], front[1], front[2]);
            wrVec(ram, cam + kCamUp, up[0], up[1], up[2]);
            wrVec(ram, cam + kCamTarget, g_x + front[0], g_y + front[1], g_z + front[2]);
            wrf(ram, cam + kCamFov, g_fov);

            std::lock_guard<std::mutex> lock(g_poseMutex);
            g_pose = {true, g_x, g_y, g_z, g_yaw, g_pitch, g_fov};
        }

        // orbit()'s picture of the player, looking at his middle.
        const executions::Shot *orbiting(const uint8_t *ram)
        {
            static executions::Shot shot;
            float side, far, high;
            {
                std::lock_guard<std::mutex> lock(g_poseMutex);
                side = g_orbit[0], far = g_orbit[1], high = g_orbit[2];
                if (!g_orbiting)
                    return nullptr;
            }
            uint32_t ped = 0;
            std::memcpy(&ped, ram + 0x004E4910u, 4); // CWorld::Players[0].m_pPed
            if (!ped)
                return nullptr;
            const float a = rdf(ram, ped + 0x8E0u) + side, x = -std::sin(a), y = std::cos(a), n = std::hypot(far, high);
            const float level = far / n, down = -high / n;
            const float from[3] = {rdf(ram, ped + 0x30u) - x * far, rdf(ram, ped + 0x34u) - y * far, rdf(ram, ped + 0x38u) - 0.25f + high};
            const float front[3] = {x * level, y * level, down}, up[3] = {-x * down, -y * down, level};
            std::copy(from, from + 3, shot.from), std::copy(front, front + 3, shot.front), std::copy(up, up + 3, shot.up);
            shot.fov = 60;
            return &shot;
        }

        // CCam::ProcessSpecialHeightRoutines(cam a0), which CCamera::Process calls right after the active CCam's update:
        // while flying, the free camera takes the CCam's place here (the game's update has run - a cutscene finishes
        // only when its camera has played its path) and the height routine, which lifts the follow camera over peds
        // near the player, is skipped.
        PS2_GUEST_CC void camHeight(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t cam = GPR_U32(ctx, 4);
            if (!activeCam(rdram, cam))
                return g_origHeight(rdram, ctx, runtime);
            bool unwound = false;
            const executions::Shot *shot = executions::update(rdram, ctx, runtime, unwound);
            if (unwound)
                return;
            if (!flying())
            {
                end();
                if (!shot)
                    shot = orbiting(rdram);
                if (shot)
                {
                    const float *p = shot->from, *f = shot->front, *u = shot->up;
                    wrVec(rdram, cam + kCamSource, p[0], p[1], p[2]);
                    wrVec(rdram, cam + kCamFront, f[0], f[1], f[2]);
                    wrVec(rdram, cam + kCamUp, u[0], u[1], u[2]);
                    wrVec(rdram, cam + kCamTarget, p[0] + f[0], p[1] + f[1], p[2] + f[2]);
                    wrf(rdram, cam + kCamFov, shot->fov);
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                aim::cameraUpdated(cam); // free aim's hand-back to the follow camera (game/vcs_aim.h)
                return g_origHeight(rdram, ctx, runtime);
            }
            if (!g_flying)
                begin(rdram, cam);
            update(rdram, cam);
            ctx->pc = GPR_U32(ctx, 31);
        }
    }

    void install(PS2Runtime &runtime)
    {
        if (const char *e = std::getenv("VCS_FREECAM"); e && e[0] == '0')
            return;
        g_origHeight = runtime.lookupFunction(kCamHeightRoutines);
        if (!g_origHeight)
            return;
        runtime.replaceFunction(kCamHeightRoutines, &camHeight);
        g_installed = true;
    }

    bool flying() { return g_installed.load(std::memory_order_relaxed) && trainer::toggle(trainer::FreeCamera) && trainer::ready(); }

    void place(float x, float y, float z, float yaw, float pitch)
    {
        std::lock_guard<std::mutex> lock(g_poseMutex);
        g_place[0] = x, g_place[1] = y, g_place[2] = z, g_place[3] = yaw, g_place[4] = pitch;
        g_placed = true;
    }

    void orbit(bool on, float side, float distance, float height)
    {
        std::lock_guard<std::mutex> lock(g_poseMutex);
        g_orbiting = on, g_orbit[0] = side, g_orbit[1] = distance, g_orbit[2] = height;
    }

    Pose pose()
    {
        std::lock_guard<std::mutex> lock(g_poseMutex);
        return g_pose;
    }
}
