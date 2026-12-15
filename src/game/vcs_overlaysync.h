// [vcs][sa] Camera view projection and tear-free overlay snapshot sync for host overlays (e.g. vcs_aimbar).
//
// VCS SLUS-21590 verified addresses (docs/game-internals.md 12b, vcs_aim.cpp, game_info.cpp):
//   TheCamera  = 0x006F44D0 (+0x50 active CCam index, +0x70 Cams[3] stride 0x270)
//   CCam       = +0x00 mode (u16), +0x10 Front (vec3), +0x20 Source (vec3), +0x60 Up (vec3), +0x134 FOV (deg)
// VCS_OVERLAY_SYNC=0 reads the live guest RAM camera directly instead of the recorded camera snapshot.
#pragma once

#include "game/vcs_display.h"
#include "game/vcs_guest.h"
#include "game/vcs_memory.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace vcs::overlaysync
{
    constexpr uint32_t kTheCamera = 0x006F44D0u;
    constexpr uint32_t kActiveCam = kTheCamera + 0x50u;
    constexpr uint32_t kCams = kTheCamera + 0x70u;
    constexpr uint32_t kCamSize = 0x270u;
    constexpr uint32_t kCamFront = 0x10u;
    constexpr uint32_t kCamSource = 0x20u;
    constexpr uint32_t kCamUp = 0x60u;
    constexpr uint32_t kCamFov = 0x134u;

    struct View
    {
        float right[3] = {1.0f, 0.0f, 0.0f};
        float fwd[3] = {0.0f, 1.0f, 0.0f};
        float up[3] = {0.0f, 0.0f, 1.0f};
        float pos[3] = {0.0f, 0.0f, 0.0f};
        float tanH = 0.7f;
        float tanV = 0.525f;
        int mode = 0;
        bool ok = false;
    };

    inline View readLiveView(const uint8_t *rdram) noexcept
    {
        View v{};
        if (!rdram)
            return v;
        const uint8_t active = rdram[kActiveCam & PS2_RAM_MASK];
        const uint32_t cam = kCams + static_cast<uint32_t>(active <= 2u ? active : 0u) * kCamSize;
        uint32_t modeWord = 0;
        std::memcpy(&modeWord, rdram + (cam & PS2_RAM_MASK), 4);
        v.mode = static_cast<int>(modeWord & 0xFFFFu);
        auto rdf = [&](uint32_t a) noexcept {
            float f = 0.0f;
            std::memcpy(&f, rdram + (a & PS2_RAM_MASK), 4);
            return f;
        };
        for (uint32_t i = 0; i < 3u; ++i)
        {
            v.fwd[i] = rdf(cam + kCamFront + 4u * i);
            v.pos[i] = rdf(cam + kCamSource + 4u * i);
            v.up[i] = rdf(cam + kCamUp + 4u * i);
        }
        v.right[0] = v.fwd[1] * v.up[2] - v.fwd[2] * v.up[1];
        v.right[1] = v.fwd[2] * v.up[0] - v.fwd[0] * v.up[2];
        v.right[2] = v.fwd[0] * v.up[1] - v.fwd[1] * v.up[0];

        float fov = rdf(cam + kCamFov);
        if (!(fov > 5.0f && fov < 170.0f))
            fov = 70.0f;
        const float halfTan = std::tan(fov * 0.5f * 3.14159265f / 180.0f);
        const float widening = std::clamp(vcs::aspectWidening(), 0.5f, 4.0f);
        v.tanH = halfTan * widening;
        v.tanV = halfTan * 0.75f; // Hor+: vertical FOV stays constant at 4:3
        const float fwdLenSq = v.fwd[0] * v.fwd[0] + v.fwd[1] * v.fwd[1] + v.fwd[2] * v.fwd[2];
        const float rightLenSq = v.right[0] * v.right[0] + v.right[1] * v.right[1] + v.right[2] * v.right[2];
        v.ok = std::isfinite(v.pos[0]) && std::isfinite(v.pos[1]) && std::isfinite(v.pos[2]) &&
               std::isfinite(v.fwd[0]) && std::isfinite(v.fwd[1]) && std::isfinite(v.fwd[2]) &&
               std::isfinite(v.up[0]) && std::isfinite(v.up[1]) && std::isfinite(v.up[2]) &&
               fwdLenSq > 0.25f && rightLenSq > 0.01f;
        if (v.ok)
        {
            const float invRight = 1.0f / std::sqrt(rightLenSq);
            v.right[0] *= invRight;
            v.right[1] *= invRight;
            v.right[2] *= invRight;
        }
        return v;
    }

    namespace detail
    {
        inline std::mutex &mutex()
        {
            static std::mutex m;
            return m;
        }
        inline View &snapshot()
        {
            static View s{};
            return s;
        }
        inline std::atomic<bool> &enabledFlag()
        {
            static std::atomic<bool> f{vcs_env::defaultOn("VCS_OVERLAY_SYNC")};
            return f;
        }
    } // namespace detail

    inline bool syncEnabled() noexcept { return detail::enabledFlag().load(std::memory_order_relaxed); }
    inline void setSyncEnabled(bool on) noexcept { detail::enabledFlag().store(on, std::memory_order_relaxed); }

    // Game thread: snapshot the camera right after CCamera::Process updates it.
    inline void recordCameraFrame(const uint8_t *rdram)
    {
        if (!syncEnabled() || !rdram)
            return;
        const View v = readLiveView(rdram);
        if (!v.ok)
            return;
        std::lock_guard<std::mutex> lock(detail::mutex());
        detail::snapshot() = v;
    }

    // Main thread: tear-free camera view for overlay projection.
    inline View shownView(const uint8_t *rdram)
    {
        if (syncEnabled())
        {
            std::lock_guard<std::mutex> lock(detail::mutex());
            if (detail::snapshot().ok)
                return detail::snapshot();
        }
        return readLiveView(rdram);
    }

    // Project world point `p` onto normalized picture coordinates [0..1] (y down).
    inline bool project(const View &v, const float p[3], float &sx, float &sy) noexcept
    {
        if (!v.ok)
            return false;
        const float rx = p[0] - v.pos[0];
        const float ry = p[1] - v.pos[1];
        const float rz = p[2] - v.pos[2];
        const float x = rx * v.right[0] + ry * v.right[1] + rz * v.right[2];
        const float y = rx * v.fwd[0] + ry * v.fwd[1] + rz * v.fwd[2];
        const float z = rx * v.up[0] + ry * v.up[1] + rz * v.up[2];
        if (y < 0.2f || v.tanH <= 1e-4f || v.tanV <= 1e-4f)
            return false;
        sx = 0.5f + 0.5f * (x / y) / v.tanH;
        sy = 0.5f - 0.5f * (z / y) / v.tanV;
        return std::isfinite(sx) && std::isfinite(sy);
    }

    // Shortest distance between ray p0 + t*d (t >= 0, d unit) and segment a..b.
    inline float rayToSegment(const float p0[3], const float d[3], const float a[3], const float b[3], float &t) noexcept
    {
        const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        const float w[3] = {p0[0] - a[0], p0[1] - a[1], p0[2] - a[2]};
        auto dot = [](const float *lhs, const float *rhs) noexcept {
            return lhs[0] * rhs[0] + lhs[1] * rhs[1] + lhs[2] * rhs[2];
        };
        const float bb = dot(d, u), cc = dot(u, u), dd = dot(d, w), ee = dot(u, w);
        const float den = cc - bb * bb;
        float s = den > 1e-6f ? (bb * dd - ee) / -den : 0.0f;
        s = std::clamp(s, 0.0f, 1.0f);
        t = std::max(0.0f, bb * s - dd);
        const float q[3] = {w[0] + t * d[0] - s * u[0], w[1] + t * d[1] - s * u[1], w[2] + t * d[2] - s * u[2]};
        return std::sqrt(dot(q, q));
    }
} // namespace vcs::overlaysync
