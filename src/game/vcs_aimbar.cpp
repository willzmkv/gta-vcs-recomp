// [vcs][sa] Free-aim target health & armour bar overlay (see game/vcs_aimbar.h).
#include "game/vcs_aimbar.h"

#include "game/vcs_aim.h"
#include "game/vcs_display.h"
#include "game/vcs_guest.h"
#include "game/vcs_overlaysync.h"
#include "game/vcs_rwcheck.h"
#include "imgui.h"
#include "ps2_runtime.h"
#include "render/presenter.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace vcs::aimbar
{
    namespace
    {
        // Verified VCS SLUS-21590 addresses (game_info.cpp, vcs_physguard.cpp, vcs_aim.cpp).
        constexpr uint32_t kPlayerPed = 0x004E4910u;
        constexpr uint32_t kPedPoolPtr = 0x00487A94u;
        constexpr uint32_t kPedStride = 0xD20u;
        constexpr uint32_t kPedPos = 0x30u;
        constexpr uint32_t kPedModel = 0x56u;
        constexpr uint32_t kPedHealth = 0x4E4u;
        constexpr uint32_t kPedArmour = 0x4E8u;
        constexpr uint32_t kPedSlot = 0x789u;
        constexpr uint32_t kPedWeapons = 0x578u;
        constexpr uint32_t kWeaponInfo = 0x00712770u;
        constexpr uint32_t kUserPause = 0x004CD2ACu;
        constexpr uint32_t kCodePause = 0x004CD11Cu;

        const uint8_t *g_rdram = nullptr;
        std::atomic<uint32_t> g_only{0}; // test helper: aimbar only <hex>

        struct Pool
        {
            uint32_t objs = 0, flags = 0, size = 0;
            bool ok = false;
        };

        uint32_t rd32(uint32_t a, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            uint32_t v = 0;
            vcs_guest::readIn(g_rdram, a, v, layout);
            return v;
        }
        int16_t rd16s(uint32_t a, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            int16_t v = 0;
            vcs_guest::readIn(g_rdram, a, v, layout);
            return v;
        }
        float rdf(uint32_t a, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            float v = 0.0f;
            vcs_guest::readIn(g_rdram, a, v, layout);
            return v;
        }
        uint8_t rd8(uint32_t a, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            uint8_t v = 0;
            vcs_guest::readIn(g_rdram, a, v, layout);
            return v;
        }

        Pool pedPool(const vcs_guest::ExtendedLayout &layout) noexcept
        {
            Pool p{};
            const uint32_t pl = rd32(kPedPoolPtr, layout);
            if (!vcs_guest::inRam(pl, 0x10u, layout))
                return p;
            p.objs = rd32(pl, layout);
            p.flags = rd32(pl + 4u, layout);
            p.size = rd32(pl + 8u, layout);
            p.ok = p.size > 0u && p.size < 0x10000u &&
                   vcs_guest::inRam(p.objs, p.size * kPedStride, layout) &&
                   vcs_guest::inRam(p.flags, p.size, layout);
            return p;
        }

        bool inPool(const Pool &p, uint32_t ped, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            if (!p.ok || ped < p.objs || (ped - p.objs) % kPedStride != 0u)
                return false;
            const uint32_t idx = (ped - p.objs) / kPedStride;
            return idx < p.size && (rd8(p.flags + idx, layout) & 0x80u) == 0u &&
                   vcs_guest::inRam(ped, kPedStride, layout);
        }

        bool pedPos(uint32_t ped, float out[3], const vcs_guest::ExtendedLayout &layout) noexcept
        {
            for (uint32_t i = 0; i < 3u; ++i)
                out[i] = rdf(ped + kPedPos + 4u * i, layout);
            return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
        }

        float weaponRange(uint32_t player, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            const int8_t slot = static_cast<int8_t>(rd8(player + kPedSlot, layout));
            if (slot < 0 || slot >= 10)
                return 0.0f;
            const uint32_t type = rd32(player + kPedWeapons + static_cast<uint32_t>(slot) * 0x1Cu, layout);
            if (type == 0u || type >= 60u)
                return 0.0f;
            const uint32_t tblPtr = rd32(kWeaponInfo, layout);
            const uint32_t tbl = tblPtr ? rd32(tblPtr + 4u, layout) : 0u;
            const float range = tbl ? rdf(tbl + type * 0x70u + 8u, layout) : 0.0f;
            return (range >= 5.0f && range <= 250.0f) ? range : 35.0f;
        }

        struct PedInfo
        {
            bool valid = false;
            uint32_t ped = 0;
            int model = -1;
            float health = 0.0f;
            float maxHealth = 100.0f;
            float armour = 0.0f;
            float distance = 0.0f;
            bool dead = false;
        };

        bool describePed(uint32_t ped, PedInfo &out, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            out = PedInfo{};
            if (!inPool(pedPool(layout), ped, layout))
                return false;
            out.valid = true;
            out.ped = ped;
            out.model = rd16s(ped + kPedModel, layout);
            out.health = rdf(ped + kPedHealth, layout);
            out.armour = rdf(ped + kPedArmour, layout);
            if (!std::isfinite(out.health))
                out.health = 0.0f;
            if (!std::isfinite(out.armour))
                out.armour = 0.0f;
            out.maxHealth = std::max(100.0f, out.health);
            out.dead = out.health < 0.5f;
            float p[3], q[3];
            const uint32_t pl = rd32(kPlayerPed, layout);
            if (pedPos(ped, p, layout) && vcs_guest::inRam(pl, kPedStride, layout) && pedPos(pl, q, layout))
            {
                const float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
                out.distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            return true;
        }

        bool findTarget(PedInfo &out, float &sx, float &sy, const vcs_guest::ExtendedLayout &layout) noexcept
        {
            out = PedInfo{};
            const uint32_t player = rd32(kPlayerPed, layout);
            const Pool pool = pedPool(layout);
            if (!vcs_guest::inRam(player, kPedStride, layout) || !pool.ok)
                return false;
            const float range = weaponRange(player, layout);
            const overlaysync::View v = overlaysync::shownView(g_rdram);
            if (range <= 0.0f || !v.ok)
                return false;

            // Free-aim crosshair sits at screen center (0.5, 0.5) in VCS.
            float d[3] = {v.fwd[0], v.fwd[1], v.fwd[2]};
            const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (!(len > 0.1f))
                return false;
            d[0] /= len;
            d[1] /= len;
            d[2] /= len;

            float pp[3] = {};
            const bool havePlayer = pedPos(player, pp, layout);
            const uint32_t only = g_only.load(std::memory_order_relaxed);
            uint32_t best = 0;
            float bestT = 1e9f;

            for (uint32_t i = 0; i < pool.size; ++i)
            {
                if ((rd8(pool.flags + i, layout) & 0x80u) != 0u)
                    continue;
                const uint32_t ped = pool.objs + i * kPedStride;
                if (ped == player || (only != 0u && ped != only))
                    continue;
                const float hp = rdf(ped + kPedHealth, layout);
                if (!(hp >= 0.5f))
                    continue;
                float p[3];
                if (!pedPos(ped, p, layout))
                    continue;
                if (havePlayer && std::fabs(p[0] - pp[0]) + std::fabs(p[1] - pp[1]) + std::fabs(p[2] - pp[2]) < 0.01f)
                    continue;
                const float a[3] = {p[0], p[1], p[2] - 0.95f};
                const float b[3] = {p[0], p[1], p[2] + 0.80f};
                float t = 0.0f;
                const float dist = overlaysync::rayToSegment(v.pos, d, a, b, t);
                if (t < 0.5f || t > range + 3.0f)
                    continue;
                if (dist > 0.42f + 0.012f * t)
                    continue;
                if (t < bestT)
                {
                    bestT = t;
                    best = ped;
                }
            }
            if (!best || !describePed(best, out, layout))
                return false;
            if (out.distance > range + 2.0f)
                return false;
            float head[3];
            if (!pedPos(best, head, layout))
                return false;
            head[2] += 0.90f;
            return overlaysync::project(v, head, sx, sy);
        }

        struct Shown
        {
            uint32_t ped = 0;
            int model = -1;
            float maxHealth = 100.0f;
            float frac = 1.0f, ghost = 1.0f, armour = 0.0f;
            float alpha = 0.0f;
            float lastSeen = -100.0f;
            float sx = 0.5f, sy = 0.5f;
        };
        Shown g_s;
        double g_time = 0.0;
        std::mutex g_mu;

        struct Report
        {
            bool enabled = false, freeAim = false, visible = false, seen = false;
            PedInfo info;
            float sx = 0.5f, sy = 0.5f, alpha = 0.0f, frac = 0.0f, ghost = 0.0f;
        } g_rep;

        constexpr float kFade = 0.15f;
        constexpr float kHold = 0.30f;
    } // namespace

    void registerSettings()
    {
        settings::Spec s{};
        s.key = "enhance.aim_healthbar";
        s.page = "Enhancements";
        s.section = "Combat";
        s.label = "Free aim health bar";
        s.help = "Shows a small health and armour bar above the pedestrian under the crosshair while using free aim.";
        s.type = settings::Type::Toggle;
        s.defaultValue = 1;
        s.env = "VCS_AIM_HEALTHBAR";
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        g_rdram = runtime.memory().getRDRAM();
        ps2control::addCommand("aimbar", [](const std::string &args, ps2control::Reply reply) {
            if (args.rfind("only ", 0) == 0)
            {
                g_only.store(static_cast<uint32_t>(std::strtoul(args.c_str() + 5, nullptr, 16)),
                             std::memory_order_relaxed);
                return reply("ok");
            }
            if (args == "sync 0" || args == "sync 1")
            {
                overlaysync::setSyncEnabled(args[5] == '1');
                return reply("ok");
            }
            Report r;
            {
                std::lock_guard<std::mutex> lock(g_mu);
                r = g_rep;
            }
            char buf[384];
            std::snprintf(buf, sizeof(buf),
                          "ok enabled=%d freeaim=%d seen=%d visible=%d ped=%08x model=%d health=%.1f max=%.1f "
                          "armour=%.1f dist=%.1f frac=%.3f ghost=%.3f alpha=%.2f screen=%.3f,%.3f sync=%d",
                          r.enabled ? 1 : 0, r.freeAim ? 1 : 0, r.seen ? 1 : 0, r.visible ? 1 : 0,
                          r.info.valid ? r.info.ped : 0u, r.info.model, r.info.health, r.info.maxHealth,
                          r.info.armour, r.info.distance, r.frac, r.ghost, r.alpha, r.sx, r.sy,
                          overlaysync::syncEnabled() ? 1 : 0);
            reply(buf);
        });
    }

    void frame(bool menuOpen)
    {
        if (!g_rdram)
            return;
        const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
        const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f);
        g_time += dt;
        const bool enabled = settings::value("enhance.aim_healthbar") != 0;
        const bool paused = rd8(kUserPause, layout) != 0 || rd8(kCodePause, layout) != 0;
        const bool aiming = !menuOpen && !paused && vcs::aim::aiming();

        PedInfo info{};
        float sx = 0.5f, sy = 0.5f;
        const bool seen = enabled && aiming && findTarget(info, sx, sy, layout);

        Shown &s = g_s;
        if (seen)
        {
            if (s.ped != info.ped || s.model != info.model)
            {
                s.ped = info.ped;
                s.model = info.model;
                s.maxHealth = std::max(100.0f, info.health);
                s.frac = s.ghost = std::clamp(info.health / s.maxHealth, 0.0f, 1.0f);
                s.armour = std::clamp(info.armour / 100.0f, 0.0f, 1.0f);
            }
            s.lastSeen = static_cast<float>(g_time);
            s.sx = sx;
            s.sy = sy;
        }

        PedInfo cur{};
        const bool curOk = s.ped != 0u && describePed(s.ped, cur, layout) && cur.model == s.model && !cur.dead;
        const bool hold = enabled && aiming && curOk && (static_cast<float>(g_time) - s.lastSeen < kHold);
        if (curOk)
        {
            s.maxHealth = std::max(s.maxHealth, cur.health);
            const float wantF = std::clamp(cur.health / std::max(1.0f, s.maxHealth), 0.0f, 1.0f);
            const float wantA = std::clamp(cur.armour / 100.0f, 0.0f, 1.0f);
            const float k = 1.0f - std::exp(-dt / 0.08f);
            const float kg = 1.0f - std::exp(-dt / 0.45f);
            s.frac += (wantF - s.frac) * k;
            s.armour += (wantA - s.armour) * k;
            s.ghost = wantF > s.ghost ? wantF : s.ghost + (wantF - s.ghost) * kg;
        }
        if (hold && !seen)
        {
            const overlaysync::View v = overlaysync::shownView(g_rdram);
            float head[3];
            if (v.ok && pedPos(s.ped, head, layout))
            {
                head[2] += 0.90f;
                float nx = 0.0f, ny = 0.0f;
                if (overlaysync::project(v, head, nx, ny))
                {
                    s.sx = nx;
                    s.sy = ny;
                }
            }
        }

        const float targetAlpha = (hold || seen) ? 1.0f : 0.0f;
        const float step = dt / kFade;
        s.alpha = targetAlpha > s.alpha ? std::min(targetAlpha, s.alpha + step) : std::max(targetAlpha, s.alpha - step);
        if (s.alpha <= 0.0f && !hold)
            s.ped = 0;

        Report rep{};
        rep.enabled = enabled;
        rep.freeAim = aiming;
        rep.seen = seen;
        rep.visible = s.alpha > 0.01f && curOk;
        rep.info = curOk ? cur : info;
        rep.sx = s.sx;
        rep.sy = s.sy;
        rep.alpha = s.alpha;
        rep.frac = s.frac;
        rep.ghost = s.ghost;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_rep = rep;
        }

        if (!rep.visible || menuOpen)
            return;

        const ImGuiViewport *vp = ImGui::GetMainViewport();
        if (!vp)
            return;
        float px0 = 0.0f, py0 = 0.0f, pw = 0.0f, ph = 0.0f;
        const float aspect = (4.0f / 3.0f) * std::clamp(vcs::aspectWidening(), 0.5f, 4.0f);
        present::fitRect(aspect, aspect, vp->Size.x, vp->Size.y, px0, py0, pw, ph);
        if (pw < 8.0f || ph < 8.0f)
            return;
        px0 += vp->Pos.x;
        py0 += vp->Pos.y;

        const float w = std::round(std::clamp(ph * 0.10f, 52.0f, 128.0f));
        const float h = std::max(5.0f, std::round(w * 0.09f));
        const float edge = std::max(1.0f, std::round(h * 0.2f));
        const float cxp = std::clamp(px0 + s.sx * pw, px0 + w * 0.5f + 4.0f, px0 + pw - w * 0.5f - 4.0f);
        const float yb = std::clamp(py0 + s.sy * ph - h * 0.5f, py0 + h * 3.0f, py0 + ph - h * 2.0f);
        const float x0 = std::round(cxp - w * 0.5f);
        const float x1 = x0 + w;

        ImDrawList *dl = ImGui::GetForegroundDrawList();
        const float a = s.alpha * s.alpha * (3.0f - 2.0f * s.alpha);
        auto col = [&](int r, int g, int b, float al) {
            return IM_COL32(r, g, b, static_cast<int>(std::clamp(al * a, 0.0f, 1.0f) * 255.0f));
        };
        if (s.armour > 0.01f)
        {
            const float ah = std::max(4.0f, std::round(h * 0.75f));
            const float ay1 = yb - h - edge * 2.0f;
            const float ay0 = ay1 - ah;
            dl->AddRectFilled(ImVec2(x0 - edge, ay0 - edge), ImVec2(x1 + edge, ay1 + edge), col(0, 0, 0, 0.85f));
            dl->AddRectFilled(ImVec2(x0, ay0), ImVec2(x1, ay1), col(40, 40, 40, 1.0f));
            dl->AddRectFilled(ImVec2(x0, ay0), ImVec2(x0 + w * s.armour, ay1), col(225, 225, 225, 1.0f));
        }
        dl->AddRectFilled(ImVec2(x0 - edge, yb - h - edge), ImVec2(x1 + edge, yb + edge), col(0, 0, 0, 0.85f));
        dl->AddRectFilled(ImVec2(x0, yb - h), ImVec2(x1, yb), col(30, 6, 6, 1.0f));
        const float gx = x0 + w * std::clamp(s.ghost, 0.0f, 1.0f);
        const float fx = x0 + w * std::clamp(s.frac, 0.0f, 1.0f);
        if (gx > fx + 0.5f)
            dl->AddRectFilled(ImVec2(fx, yb - h), ImVec2(gx, yb), col(245, 200, 120, 0.9f));
        if (fx > x0 + 0.5f)
            dl->AddRectFilledMultiColor(ImVec2(x0, yb - h), ImVec2(fx, yb), col(185, 28, 34, 1.0f),
                                        col(185, 28, 34, 1.0f), col(96, 12, 16, 1.0f), col(96, 12, 16, 1.0f));
    }
} // namespace vcs::aimbar
