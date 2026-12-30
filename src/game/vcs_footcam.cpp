// See vcs_footcam.h and game-internals.md 12b ("On foot: the stick, the camera on its string, walls").
#include "game/vcs_footcam.h"
#include "game/vcs_crouch.h"

#include "game/vcs_freecam.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vcs::footcam
{
    namespace
    {
        constexpr uint32_t kRamMask = 0x01FFFFFFu;
        constexpr uint32_t kFollowPed = 0x0029DAB0u;     // CCam::FollowPed (mode 4): a0 CCam, a1 target pos
        constexpr uint32_t kTheCamera = 0x006F44D0u;
        constexpr uint32_t kActiveCam = kTheCamera + 0x50u;
        constexpr uint32_t kCams = kTheCamera + 0x70u, kCamSize = 0x270u;
        constexpr uint32_t kBehindPlayer = kTheCamera + 0x58u;
        constexpr uint32_t kInFrontOfPlayer = kTheCamera + 0x858u;
        constexpr uint32_t kLooksAtPlayer = kTheCamera + 0x888u;
        constexpr uint32_t kCamTargetEntity = 0x70u, kCamRestart = 0xACu;
        constexpr uint32_t kCamPitchSpeed = 0x130u, kCamHeadingSpeed = 0x140u;
        constexpr uint32_t kCamPoints[2] = {0x220u, 0x230u};
        constexpr uint32_t kModeFollowPed = 4;
        constexpr uint32_t kTable = 0x00487B30u, kTableRow = 0x3Cu, kSwingCap = 0x2Cu;
        constexpr uint32_t kCentring = 0x00487E10u;
        constexpr uint32_t kCamStickLocked = 0x00488EB4u;
        constexpr uint32_t kPad0 = 0x005147A8u; // +0xA L1, +0x96 DisablePlayerControls
        constexpr uint32_t kPlayerPed = 0x004E4910u;
        constexpr uint32_t kFrameCounter = 0x004CD124u;
        constexpr uint32_t kUserPause = 0x004CD2ACu, kCodePause = 0x004CD11Cu;

        uint8_t *g_rdram = nullptr;
        PS2Runtime::RecompiledFunction g_origCamera = nullptr;
        std::atomic<bool> g_installed{false};

        // Game thread state
        std::atomic<bool> g_enabled{true};
        std::atomic<bool> g_steady{false};
        std::atomic<bool> g_colAim{true};
        std::atomic<bool> g_stick{false};
        std::atomic<uint64_t> g_colAligned{0};

        uint32_t g_frame = 0;
        float g_lastTarget[3] = {};
        bool g_swingOff = false;
        float g_swingCaps[2] = {};

        uint32_t rd32(uint32_t a)
        {
            uint32_t v = 0;
            std::memcpy(&v, g_rdram + (a & kRamMask), 4);
            return v;
        }
        int16_t rd16(uint32_t a)
        {
            int16_t v = 0;
            std::memcpy(&v, g_rdram + (a & kRamMask), 2);
            return v;
        }
        float rdf(uint32_t a)
        {
            float v = 0.0f;
            std::memcpy(&v, g_rdram + (a & kRamMask), 4);
            return v;
        }
        void wr32(uint32_t a, uint32_t v) { std::memcpy(g_rdram + (a & kRamMask), &v, 4); }
        void wrf(uint32_t a, float v) { std::memcpy(g_rdram + (a & kRamMask), &v, 4); }

        void swingOff(bool off)
        {
            if (off == g_swingOff)
                return;
            for (int i = 0; i < 2; ++i)
            {
                const uint32_t at = kTable + i * kTableRow + kSwingCap;
                if (off)
                    g_swingCaps[i] = rdf(at);
                wrf(at, off ? 0.0f : g_swingCaps[i]);
            }
            g_swingOff = off;
        }

        // True: the camera's points went along with the target.
        bool prepare(uint32_t cam, uint32_t target)
        {
            const bool stick = g_stick.exchange(false, std::memory_order_relaxed);
            if (freecam::flying())
            {
                swingOff(false);
                return false;
            }

            const uint32_t frame = rd32(kFrameCounter);
            const bool gap = frame - g_frame > 1;
            g_frame = frame;

            float moved[3] = {};
            for (int i = 0; i < 3; ++i)
            {
                const float p = rdf(target + i * 4);
                moved[i] = gap ? 0.0f : p - g_lastTarget[i];
                g_lastTarget[i] = p;
            }

            const bool steady = g_steady.load(std::memory_order_relaxed);
            const uint32_t ped = rd32(kPlayerPed);
            if (cam != kCams + g_rdram[kActiveCam] * kCamSize ||
                (rd32(cam) & 0xFFFFu) != kModeFollowPed ||
                !ped || rd32(cam + kCamTargetEntity) != ped ||
                rd32(cam + kCamRestart) != 0 ||
                rd32(kBehindPlayer) != 0 || rd32(kInFrontOfPlayer) != 0 ||
                rd32(kLooksAtPlayer) != 1 ||
                (!g_enabled.load(std::memory_order_relaxed) && !steady) ||
                rd16(kPad0 + 0x96u) != 0 ||
                rd32(kCamStickLocked) != 0 || g_rdram[kUserPause] ||
                g_rdram[kCodePause] || rd16(kPad0 + 0xAu) != 0 || stick || gap)
            {
                swingOff(false);
                return false;
            }

            // Translate the camera's source points alongside Vic and suppress PS2 auto-swing so
            // sideways/backward keys (A/D/S) walk cleanly without pulling the camera into circles.
            swingOff(true);
            for (uint32_t off : kCamPoints)
                for (int i = 0; i < 3; ++i)
                    wrf(cam + off + i * 4, rdf(cam + off + i * 4) + moved[i]);
            // [vcs][sa] VCS_CAM_COLAIM: keep Source (+0x20) aligned along the wanted (beta, alpha) direction at the
            // same target distance before FollowPed's collision test to stop high-FPS wall "breathing".
            if (g_colAim.load(std::memory_order_relaxed))
            {
                const float alpha = rdf(cam + 0x78u);
                const float beta = rdf(cam + 0x7Cu);
                const float tx = rdf(target), ty = rdf(target + 4u), tz = rdf(target + 8u);
                const float sx = rdf(cam + 0x20u), sy = rdf(cam + 0x24u), sz = rdf(cam + 0x28u);
                const float dx = sx - tx, dy = sy - ty, dz = sz - tz;
                const float dl = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (std::isfinite(alpha) && std::isfinite(beta) && std::isfinite(dl) && dl > 0.1f && dl < 25.0f)
                {
                    const float ca = std::cos(alpha);
                    wrf(cam + 0x20u, tx + dl * ca * std::cos(beta));
                    wrf(cam + 0x24u, ty + dl * ca * std::sin(beta));
                    wrf(cam + 0x28u, tz - dl * std::sin(alpha));
                    g_colAligned.fetch_add(1, std::memory_order_relaxed);
                }
            }
            wrf(cam + kCamHeadingSpeed, 0.0f);
            wrf(cam + kCamPitchSpeed, 0.0f);
            wr32(kCentring, 0);
            return true;
        }

        PS2_GUEST_CC void followPed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t cam = GPR_U32(ctx, 4);
            const float lower = crouch::lowerCamera(rdram, GPR_U32(ctx, 5), false);
            if (!prepare(cam, GPR_U32(ctx, 5)) && lower != 0) // where it stands goes down too, else it only looks down
                for (uint32_t off : kCamPoints)
                    wrf(cam + off + 8, rdf(cam + off + 8) + lower);
            g_origCamera(rdram, ctx, runtime);
        }
    }

    void install(PS2Runtime &runtime)
    {
        g_rdram = runtime.memory().getRDRAM();
        if (const char *e = std::getenv("VCS_FOOTCAM"); e && e[0] == '0')
        {
            std::fprintf(stderr, "[footcam] off (VCS_FOOTCAM=0)\n");
            return;
        }
        g_colAim.store(vcs_env::defaultOn("VCS_CAM_COLAIM"), std::memory_order_relaxed);
        g_origCamera = runtime.lookupFunction(kFollowPed);
        if (!g_origCamera)
        {
            std::fprintf(stderr, "[footcam] not installed: FollowPed missing\n");
            return;
        }
        runtime.replaceFunction(kFollowPed, &followPed);
        g_installed = true;
        ps2control::addCommand("footcam", [](const std::string &, ps2control::Reply reply) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "ok enabled=%d steady=%d colaim=%d aligned=%llu swingoff=%d",
                          g_enabled.load(std::memory_order_relaxed) ? 1 : 0,
                          g_steady.load(std::memory_order_relaxed) ? 1 : 0,
                          g_colAim.load(std::memory_order_relaxed) ? 1 : 0,
                          static_cast<unsigned long long>(g_colAligned.load(std::memory_order_relaxed)),
                          g_swingOff ? 1 : 0);
            reply(buf);
        });
        ps2control::addCommand("camcol", [](const std::string &args, ps2control::Reply reply) {
            if (args == "0" || args == "1")
                g_colAim.store(args[0] == '1', std::memory_order_relaxed);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "ok colaim=%d aligned=%llu",
                          g_colAim.load(std::memory_order_relaxed) ? 1 : 0,
                          static_cast<unsigned long long>(g_colAligned.load(std::memory_order_relaxed)));
            reply(buf);
        });
    }

    void enable(bool on) { g_enabled.store(on, std::memory_order_relaxed); }
    void stickMoved() { g_stick.store(true, std::memory_order_relaxed); }
    void setSteady(bool on) { g_steady.store(on, std::memory_order_relaxed); }
    void setColAim(bool on) { g_colAim.store(on, std::memory_order_relaxed); }
}
