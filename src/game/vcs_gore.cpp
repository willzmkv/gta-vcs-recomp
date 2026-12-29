// Dismemberment (vcs_gore.h; docs/game-internals.md 12k).
//
// Which part: CPed::RemoveBodyPart, called by the game's own damage code (GTA III's odds: rifles always, shotgun 1 in 8, other
// guns 1 in 16, explosions at random), and here for the hit that kills when it lands on a limb or the head, and for blades.
//
// The look: a ped is one skinned model, so a part is taken off by its bones. The body is drawn with the part's bones shrunk
// into the joint; the part is the same ped drawn once more with every other bone shrunk into that joint and the part's own
// bones moved to where it flies or lies. The bones are copied into the draw's packet at each draw, so one array serves all.
#include "game/vcs_gore.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace vcs::gore
{
    namespace
    {
        using vcs_guest::rd16;
        using vcs_guest::rd32;
        using vcs_guest::rd8;
        using vcs_guest::rdf;
        using vcs_guest::wrf;
        using Fn = PS2Runtime::RecompiledFunction;

        constexpr uint32_t kInflictDamage = 0x001D7940u; // CPed::InflictDamage(ped, attacker, weapon, piece, direction, ?, f12)
        constexpr uint32_t kRemoveBodyPart = 0x001D8C20u; // (ped, node, direction)
        constexpr uint32_t kPreRender = 0x00200660u;      // CPed::PreRender
        constexpr uint32_t kEntityRender = 0x003C3E58u;   // CEntity::Render: a ped's model, without its weapon
        constexpr uint32_t kInVehicle = 0x00219D50u;      // CPed: sitting in a vehicle
        constexpr uint32_t kGroundZ = 0x001967F8u;        // CWorld::FindGroundZFor3DCoord(found *, x, y, z) -> f0
        constexpr uint32_t kAddParticle = 0x001E9040u;    // (type, position, direction, entity, ..., f12 size)
        constexpr uint32_t kAddPermanentShadow = 0x003898E8u;
        constexpr uint32_t kReturn = 0x0000FFF0u; // no function there
        constexpr uint32_t kPlayer = 0x004E4910u, kTimeMs = 0x004CD104u, kPedPool = 0x00487A94u, kBloodTexture = 0x00489190u;
        constexpr uint32_t kPedSize = 0xD20u;
        constexpr int kHead = 2, kArmL = 3, kArmR = 4, kLegL = 7, kLegR = 8;
        constexpr uint32_t kMaxBones = 64u;

        std::atomic<bool> g_on{false};
        std::atomic<int> g_draws{0};
        Fn g_inflict = nullptr, g_remove = nullptr, g_preRender = nullptr, g_entityRender = nullptr;
        std::minstd_rand g_random{20061031u}; // the game's own random numbers stay as they are without this

        float roll(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(g_random); }

        struct Vec
        {
            float x = 0, y = 0, z = 0;
        };
        Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
        Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
        Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
        float dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
        Vec cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
        Vec unit(Vec a, Vec otherwise)
        {
            const float n = std::sqrt(dot(a, a));
            return n > 1e-4f ? a * (1.0f / n) : otherwise;
        }
        Vec turned(Vec v, Vec axis, float angle) // Rodrigues
        {
            const float c = std::cos(angle), s = std::sin(angle);
            return v * c + cross(axis, v) * s + axis * (dot(axis, v) * (1.0f - c));
        }
        Vec vecAt(const uint8_t *ram, uint32_t a) { return {rdf(ram, a), rdf(ram, a + 4u), rdf(ram, a + 8u)}; }
        void putVec(uint8_t *ram, uint32_t a, Vec v)
        {
            wrf(ram, a, v.x);
            wrf(ram, a + 4u, v.y);
            wrf(ram, a + 8u, v.z);
        }

        // A ped's bones: RpHAnim's flat tree (flags 2 push, 1 pop) and the world matrices, 64 bytes each.
        struct Skeleton
        {
            uint32_t matrices = 0, count = 0;
            std::array<uint8_t, kMaxBones> id{}, parent{};
            int index(uint8_t bone) const
            {
                for (uint32_t i = 0; i < count; ++i)
                    if (id[i] == bone)
                        return static_cast<int>(i);
                return -1;
            }
            bool under(uint32_t bone, uint32_t root) const
            {
                for (; bone > root; bone = parent[bone])
                    ;
                return bone == root;
            }
        };
        bool readSkeleton(const uint8_t *ram, uint32_t ped, Skeleton &s)
        {
            const uint32_t clump = rd32(ram, ped + 0x50u);
            const uint32_t link = clump ? rd32(ram, clump + 8u) : 0u;
            if (!link || link == clump + 8u)
                return false;
            const uint32_t hierarchy = rd32(ram, link - 0x1Cu + 0x2Cu);
            if (!hierarchy)
                return false;
            s.count = rd32(ram, hierarchy + 4u);
            s.matrices = rd32(ram, hierarchy + 0x28u);
            const uint32_t bones = rd32(ram, hierarchy + 0x30u);
            if (!s.count || s.count > kMaxBones || !vcs_guest::inRam(s.matrices, s.count * 64u) || !vcs_guest::inRam(bones, s.count * 8u))
                return false;
            std::array<uint8_t, kMaxBones> stack{};
            uint32_t depth = 0;
            uint8_t parent = 0;
            for (uint32_t i = 0; i < s.count; ++i)
            {
                const int flags = rd8(ram, bones + i * 8u + 2u);
                s.id[i] = static_cast<uint8_t>(rd8(ram, bones + i * 8u));
                s.parent[i] = parent;
                if ((flags & 2) && depth < kMaxBones)
                    stack[depth++] = parent;
                if (!(flags & 1))
                    parent = static_cast<uint8_t>(i);
                else if (depth)
                    parent = stack[--depth];
            }
            return true;
        }

        // The bone each of the game's body part nodes hangs from (FUN_003A8270).
        int boneOf(int node)
        {
            switch (node)
            {
            case kHead: return 5;
            case kArmL: return 32;
            case kArmR: return 22;
            case kLegL: return 41;
            case kLegR: return 51;
            default: return -1;
            }
        }

        struct Bone
        {
            Vec right, up, at, pos;
        };
        struct Part
        {
            int node = 0;
            uint32_t root = 0;
            bool shown = false;      // a head hit by a bullet or an explosion bursts: nothing of it is left
            std::vector<Bone> bones; // the part's own, as they were when it came off
            Vec joint, middle, velocity, axis;
            float angle = 0.0f, landing = 0.0f, floor = 0.0f; // radians when it lands, seconds, the middle's height at rest
            uint32_t since = 0;
            bool stained = false;
        };
        struct Hit
        {
            uint32_t weapon = 0, attacker = 0, time = 0;
            int piece = 0;
        };
        struct Body
        {
            int owner = 0; // the pool's flag byte: another ped in the same place has another
            uint32_t model = 0;
            Hit hit;
            bool fresh = false; // `hit` not looked at since the ped died
            std::vector<Part> parts;
            uint32_t spurt = 0;
        };
        std::unordered_map<uint32_t, Body> g_bodies; // by ped (the pool's places: bounded)
        struct Test
        {
            uint32_t ped = 0, weapon = 0, piece = 0, direction = 0;
        };
        std::mutex g_testMutex;
        Test g_test;
        std::unordered_map<uint32_t, std::vector<Vec>> g_places; // where the parts were last drawn, for the "gore" command

        uint32_t now(const uint8_t *ram) { return rd32(ram, kTimeMs); }
        int ownerOf(const uint8_t *ram, uint32_t ped)
        {
            const uint32_t pool = rd32(ram, kPedPool);
            return rd8(ram, rd32(ram, pool + 4u) + (ped - rd32(ram, pool)) / kPedSize);
        }
        void forget(uint32_t ped)
        {
            g_bodies.erase(ped);
            std::lock_guard<std::mutex> lock(g_testMutex);
            g_places.erase(ped);
        }
        Body *known(const uint8_t *ram, uint32_t ped)
        {
            const auto it = g_bodies.find(ped);
            if (it == g_bodies.end())
                return nullptr;
            if (it->second.owner == ownerOf(ram, ped) && it->second.model == rd16(ram, ped + 0x56u))
                return &it->second;
            forget(ped);
            return nullptr;
        }
        Body &bodyOf(const uint8_t *ram, uint32_t ped)
        {
            if (Body *b = known(ram, ped))
                return *b;
            Body &b = g_bodies[ped];
            b.owner = ownerOf(ram, ped);
            b.model = rd16(ram, ped + 0x56u);
            return b;
        }
        bool dying(const uint8_t *ram, uint32_t ped)
        {
            const uint32_t state = rd32(ram, ped + 0x8C4u);
            return state == 0x39u || state == 0x3Au;
        }

        // Calls of the game's bounded routines (DECISIONS.md, 2026-12-29); `false` from ok(): the thread is being unwound, leave
        // at once.
        class Caller
        {
        public:
            Caller(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime) : m_ram(ram), m_ctx(ctx), m_runtime(runtime) {}
            template <class Setup> bool operator()(uint32_t function, Setup setup, bool ownStack = true)
            {
                const Fn fn = m_runtime->lookupFunction(function);
                if (!fn || !m_ok)
                    return false;
                const R5900Context saved = *m_ctx;
                if (ownStack)
                    SET_GPR_U32(m_ctx, 29, item() - 0x40u);
                setup(m_ctx);
                {
                    vcs_hook::CheckpointDefer defer;
                    m_ok = vcs_hook::callGuest(fn, function, kReturn, m_ram, m_ctx, m_runtime) ||
                           vcs_hook::finishGuestCall(kReturn, m_ram, m_ctx, m_runtime);
                }
                if (!m_ok)
                    return false;
                result = GPR_U32(m_ctx, 2);
                resultF = m_ctx->f[0];
                *m_ctx = saved;
                return true;
            }
            uint32_t item() const { return ((GPR_U32(m_ctx, 29) & 0x01FFFFFFu) - 0x100u) & ~0xFu; } // 0x40 bytes of the stack
            bool ok() const { return m_ok; }
            uint32_t result = 0;
            float resultF = 0.0f;

        private:
            uint8_t *m_ram;
            R5900Context *m_ctx;
            PS2Runtime *m_runtime;
            bool m_ok = true;
        };

        void blood(Caller &call, uint8_t *ram, uint32_t type, Vec at, Vec direction)
        {
            const uint32_t item = call.item();
            putVec(ram, item, at);
            putVec(ram, item + 0x10u, direction);
            call(kAddParticle, [&](R5900Context *c) {
                SET_GPR_U32(c, 4, type);
                SET_GPR_U32(c, 5, item);
                SET_GPR_U32(c, 6, item + 0x10u);
                for (int r = 7; r <= 11; ++r)
                    SET_GPR_U32(c, r, 0);
                c->f[12] = 0.0f;
            });
        }

        // A stain on the ground, as the game's own under a bleeding ped (CPed::ProcessControl, 0x1F90D0).
        void stain(Caller &call, uint8_t *ram, Vec at, float size)
        {
            const uint32_t item = call.item();
            putVec(ram, item, at + Vec{0, 0, 1.0f});
            call(kAddPermanentShadow, [&](R5900Context *c) {
                SET_GPR_U32(c, 4, 1);
                SET_GPR_U32(c, 5, rd32(ram, kBloodTexture));
                SET_GPR_U32(c, 6, item);
                SET_GPR_U32(c, 7, 255);
                SET_GPR_U32(c, 8, 255);
                SET_GPR_U32(c, 9, 0);
                SET_GPR_U32(c, 10, 0);
                SET_GPR_U32(c, 11, 30000);
                c->f[12] = size;
                c->f[13] = c->f[14] = 0.0f;
                c->f[15] = -size;
                c->f[16] = 4.0f;
                c->f[17] = 1.0f;
            });
        }

        float flightSeconds(float up, float drop) { return (up + std::sqrt(std::max(0.0f, up * up + 19.6f * drop))) / 9.8f; }

        // The part's bones as they are now, and its way from there: thrown away from the shot, turning, to lie flat.
        void takeOff(Caller &call, uint8_t *ram, uint32_t ped, int node, bool burst, uint32_t attacker, bool blast)
        {
            Body &body = bodyOf(ram, ped);
            for (const Part &p : body.parts)
                if (p.node == node)
                    return;
            Skeleton s;
            const int root = boneOf(node) >= 0 && readSkeleton(ram, ped, s) ? s.index(static_cast<uint8_t>(boneOf(node))) : -1;
            if (root < 0)
                return;
            Part p;
            p.node = node;
            p.root = static_cast<uint32_t>(root);
            p.shown = !burst;
            p.since = now(ram);
            Vec end;
            for (uint32_t i = p.root; i < s.count; ++i)
                if (s.under(i, p.root))
                {
                    const uint32_t m = s.matrices + i * 64u;
                    p.bones.push_back({vecAt(ram, m), vecAt(ram, m + 16u), vecAt(ram, m + 32u), vecAt(ram, m + 48u)});
                    end = p.bones.back().pos;
                }
            p.joint = p.bones.front().pos;
            p.middle = (p.joint + end) * 0.5f;
            const Vec centre = vecAt(ram, ped + 0x30u);
            const float turn = roll(0.0f, 6.2832f);
            Vec away{std::cos(turn), std::sin(turn), 0.0f};
            if (attacker && attacker != ped && !blast)
            {
                away = centre - vecAt(ram, attacker + 0x30u);
                away.z = 0.0f;
                away = unit(away, {0, 1, 0});
            }
            Vec outward = p.middle - centre;
            outward.z = 0.0f;
            const float force = blast ? 2.2f : 1.0f;
            p.velocity = away * (roll(0.5f, 1.3f) * force) + unit(outward, away) * (roll(0.4f, 0.9f) * force);
            p.velocity.z = roll(1.2f, 2.2f) * force;
            const float radius = node == kHead ? 0.10f : node == kArmL || node == kArmR ? 0.05f : 0.08f;
            const float feet = centre.z - 1.0f;
            p.floor = feet + radius;
            // shortcut: the ground at the first guess of the landing place, no walls on the way (thrown a metre or two)
            p.landing = flightSeconds(p.velocity.z, p.middle.z - p.floor);
            const Vec lands = p.middle + p.velocity * p.landing;
            call(kGroundZ, [&](R5900Context *c) {
                SET_GPR_U32(c, 4, call.item());
                c->f[12] = lands.x;
                c->f[13] = lands.y;
                c->f[14] = centre.z;
            });
            if (!call.ok())
                return;
            if (rd32(ram, call.item()) && call.resultF < centre.z && call.resultF > feet - 20.0f)
            {
                p.floor = call.resultF + radius;
                p.landing = flightSeconds(p.velocity.z, p.middle.z - p.floor);
            }
            // turned about a level axis until the limb is level, once around on the way
            const Vec along = unit(end - p.joint, {0, 0, 1});
            const Vec level = unit({along.x, along.y, 0.0f}, away);
            p.axis = unit(cross(along, level), unit(cross({0, 0, 1}, level), {1, 0, 0}));
            p.angle = std::acos(std::clamp(dot(along, level), -1.0f, 1.0f)) + (roll(0, 1) < 0.5f ? -6.2832f : 6.2832f);
            body.parts.push_back(std::move(p));
            const Vec up{0, 0, 0.05f};
            for (int i = 0; i < 12 && call.ok(); ++i)
                blood(call, ram, 8u, body.parts.back().joint, Vec{roll(-0.04f, 0.04f), roll(-0.04f, 0.04f), 0} + up);
        }

        // Where the part is `t` seconds after it came off: its middle and how far it has turned.
        void place(const Part &p, float t, Vec &middle, float &angle)
        {
            const float flown = std::min(t, p.landing);
            middle = p.middle + p.velocity * flown + Vec{0, 0, -4.9f * flown * flown};
            angle = p.angle * (p.landing > 0.0f ? flown / p.landing : 1.0f);
            if (t < p.landing)
                return;
            middle.z = p.floor;
            constexpr float kBounce = 0.28f; // one low bounce, on along the way at a third of the speed
            const float b = std::min(t - p.landing, kBounce);
            middle = middle + Vec{p.velocity.x, p.velocity.y, 0} * (0.33f * b) + Vec{0, 0, 4.9f * b * (kBounce - b)};
        }

        void shrink(uint8_t *ram, uint32_t matrix, Vec into)
        {
            for (uint32_t row = 0; row < 3u; ++row)
                putVec(ram, matrix + row * 16u, {});
            putVec(ram, matrix + 48u, into);
        }

        PS2_GUEST_CC void inflictDamage(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kInflictDamage && g_on.load(std::memory_order_relaxed))
            {
                const uint32_t ped = GPR_U32(ctx, 4);
                if (ped != rd32(ram, kPlayer) && !dying(ram, ped))
                {
                    Body &body = bodyOf(ram, ped);
                    body.hit = {GPR_U32(ctx, 6), GPR_U32(ctx, 5), now(ram), static_cast<int>(GPR_U32(ctx, 7))};
                    body.fresh = true;
                }
            }
            g_inflict(ram, ctx, runtime);
        }

        PS2_GUEST_CC void removeBodyPart(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ped = GPR_U32(ctx, 4);
            if (ctx->pc == kRemoveBodyPart && g_on.load(std::memory_order_relaxed) && ped != rd32(ram, kPlayer))
            {
                Caller call(ram, ctx, runtime);
                const int node = static_cast<int>(GPR_U32(ctx, 5));
                call(kInVehicle, [&](R5900Context *c) { SET_GPR_U32(c, 4, ped); });
                if (call.ok() && !call.result) // in a vehicle: the game's own (the head only)
                {
                    const Hit hit = bodyOf(ram, ped).hit;
                    const bool blade = hit.weapon >= 7u && hit.weapon <= 11u;
                    const bool gun = hit.weapon >= 19u && hit.weapon <= 35u && hit.weapon != 32u && hit.weapon != 33u;
                    takeOff(call, ram, ped, node, node == kHead && !blade, hit.attacker, !blade && !gun);
                }
                if (!call.ok())
                    return;
            }
            g_remove(ram, ctx, runtime);
        }

        // The hit that killed, when the game's odds left the part on: 0 none.
        int partKilledAt(const Hit &hit)
        {
            const bool blade = hit.weapon == 7u || (hit.weapon >= 9u && hit.weapon <= 11u); // axe, machete, katana, chainsaw
            const bool gun = hit.weapon >= 19u && hit.weapon <= 35u && hit.weapon != 32u && hit.weapon != 33u;
            static constexpr int kNodes[] = {0, 0, kArmL, kArmR, kLegL, kLegR, kHead};
            if ((gun || blade) && hit.piece >= 2 && hit.piece <= 6)
                return kNodes[hit.piece];
            if (!blade)
                return 0;
            static constexpr int kSwung[] = {kHead, kHead, kArmL, kArmR}; // melee hits name the torso
            return kSwung[g_random() % 4u];
        }

        PS2_GUEST_CC void preRender(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ped = GPR_U32(ctx, 4);
            if (ctx->pc == kPreRender)
            {
                Test test;
                {
                    std::lock_guard<std::mutex> lock(g_testMutex);
                    if (g_test.ped == ped)
                        std::swap(test, g_test);
                }
                Caller call(ram, ctx, runtime);
                if (test.ped && !call(kInflictDamage, [&](R5900Context *c) {
                        SET_GPR_U32(c, 4, ped);
                        SET_GPR_U32(c, 5, test.weapon < 40u ? rd32(ram, kPlayer) : 0u);
                        SET_GPR_U32(c, 6, test.weapon);
                        SET_GPR_U32(c, 7, test.piece);
                        SET_GPR_U32(c, 8, test.direction);
                        SET_GPR_U32(c, 9, 0);
                        c->f[12] = 1000.0f;
                    }))
                    return;
                Body *body = known(ram, ped);
                if (body && !g_on.load(std::memory_order_relaxed))
                {
                    forget(ped);
                    body = nullptr;
                }
                if (body && !dying(ram, ped))
                {
                    if (!body->parts.empty() && now(ram) - body->parts.front().since > 1000u)
                        forget(ped); // revived: whole again
                    body = nullptr;
                }
                if (body && body->fresh)
                {
                    body->fresh = false;
                    // the game's own exemption (+0x1D0 bit 9: a script said no critical hits)
                    const int node = body->parts.empty() && now(ram) - body->hit.time < 1000u && !(rd32(ram, ped + 0x1D0u) & 0x200u)
                                         ? partKilledAt(body->hit)
                                         : 0;
                    if (node && !call(kRemoveBodyPart, [&](R5900Context *c) {
                            SET_GPR_U32(c, 4, ped);
                            SET_GPR_U32(c, 5, static_cast<uint32_t>(node));
                            SET_GPR_U32(c, 6, 0);
                        }))
                        return;
                    body = known(ram, ped);
                }
                if (body && !body->parts.empty())
                {
                    const uint32_t time = now(ram);
                    Skeleton s;
                    // the stumps bleed for five seconds, less and less
                    if (time - body->spurt >= 66u && readSkeleton(ram, ped, s))
                    {
                        body->spurt = time;
                        for (const Part &p : body->parts)
                        {
                            const float age = (time - p.since) * 0.001f;
                            if (age > 5.0f || p.root >= s.count || std::fmod(age, 0.8f) > 0.45f)
                                continue;
                            const Vec joint = vecAt(ram, s.matrices + p.root * 64u + 48u);
                            const Vec from = vecAt(ram, s.matrices + s.parent[p.root] * 64u + 48u);
                            const Vec out = unit(joint - from, {0, 0, 1}) * (0.06f * (1.0f - age / 6.0f));
                            for (int i = 0; i < 3 && call.ok(); ++i)
                                blood(call, ram, 8u, joint, out + Vec{roll(-0.012f, 0.012f), roll(-0.012f, 0.012f), roll(0, 0.02f)});
                        }
                    }
                    for (Part &p : body->parts)
                        if (!p.stained && call.ok() && (time - p.since) * 0.001f > p.landing + 0.3f)
                        {
                            p.stained = true;
                            Vec at;
                            float angle;
                            place(p, 100.0f, at, angle);
                            stain(call, ram, at, p.shown ? 0.35f : 0.6f);
                        }
                    if (!call.ok())
                        return;
                }
            }
            g_preRender(ram, ctx, runtime);
        }

        PS2_GUEST_CC void entityRender(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static bool inside = false; // the nested draw of a part comes in here too
            const uint32_t ped = GPR_U32(ctx, 4);
            Skeleton s;
            Body *body = nullptr;
            if (ctx->pc == kEntityRender && !inside && !g_bodies.empty() && g_bodies.count(ped) && (body = known(ram, ped)) &&
                !body->parts.empty() && readSkeleton(ram, ped, s))
            {
                static std::vector<uint8_t> kept;
                uint8_t *matrices = ram + (s.matrices & PS2_RAM_MASK);
                kept.assign(matrices, matrices + s.count * 64u);
                Caller call(ram, ctx, runtime);
                std::vector<Vec> places;
                for (const Part &p : body->parts)
                {
                    if (!p.shown)
                        continue;
                    Vec middle;
                    float angle;
                    place(p, (now(ram) - p.since) * 0.001f, middle, angle);
                    const auto moved = [&](Vec v) { return turned(v - p.middle, p.axis, angle) + middle; };
                    const Vec joint = moved(p.joint);
                    places.push_back(middle);
                    size_t n = 0;
                    for (uint32_t i = 0; i < s.count; ++i)
                    {
                        const uint32_t m = s.matrices + i * 64u;
                        if (!s.under(i, p.root) || n >= p.bones.size())
                        {
                            shrink(ram, m, joint);
                            continue;
                        }
                        const Bone &b = p.bones[n++];
                        putVec(ram, m, turned(b.right, p.axis, angle));
                        putVec(ram, m + 16u, turned(b.up, p.axis, angle));
                        putVec(ram, m + 32u, turned(b.at, p.axis, angle));
                        putVec(ram, m + 48u, moved(b.pos));
                    }
                    inside = true;
                    call(kEntityRender, [](R5900Context *) {}, false);
                    inside = false;
                    if (!call.ok())
                        return;
                    g_draws.fetch_add(1, std::memory_order_relaxed);
                }
                {
                    std::lock_guard<std::mutex> lock(g_testMutex);
                    if (g_places.size() > 256u)
                        g_places.clear();
                    g_places[ped] = std::move(places);
                }
                std::memcpy(matrices, kept.data(), kept.size());
                for (const Part &p : body->parts)
                {
                    const Vec joint = vecAt(ram, s.matrices + p.root * 64u + 48u);
                    for (uint32_t i = p.root; i < s.count; ++i)
                        if (s.under(i, p.root))
                            shrink(ram, s.matrices + i * 64u, joint);
                }
            }
            g_entityRender(ram, ctx, runtime);
        }
    }

    bool severed(uint32_t ped)
    {
        const Body *body = g_bodies.empty() ? nullptr : known(vcs_guest::liveRam(), ped);
        return body && !body->parts.empty();
    }

    void registerSettings()
    {
        settings::Spec s;
        s.key = "enhance.dismemberment";
        s.page = "Enhancements";
        s.section = "Combat";
        s.label = "Dismemberment";
        s.help = "Heads and limbs come off people killed by a shot there, a blade or an explosion, and lie where they fall. Off: "
                 "as in the original game, where only heads vanish.";
        s.type = settings::Type::Toggle;
        s.defaultValue = 0;
        s.env = "VCS_GORE";
        s.onChange = [](int v) { g_on.store(v != 0, std::memory_order_relaxed); };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        vcs_hook::replace(runtime, kInflictDamage, &inflictDamage, g_inflict, "gore");
        vcs_hook::replace(runtime, kRemoveBodyPart, &removeBodyPart, g_remove, "gore");
        vcs_hook::replace(runtime, kPreRender, &preRender, g_preRender, "gore");
        vcs_hook::replace(runtime, kEntityRender, &entityRender, g_entityRender, "gore");
        // gore -> ok <parts drawn since the start>; gore hit <ped, hex> <weapon> <piece> <direction>: a deadly hit, from the
        // player; gore where <ped>: also x y z of each of its parts (tools/gore_check.py)
        ps2control::addCommand("gore", [](const std::string &args, ps2control::Reply reply) {
            Test t;
            if (std::sscanf(args.c_str(), "hit %x %u %u %u", &t.ped, &t.weapon, &t.piece, &t.direction) == 4)
            {
                std::lock_guard<std::mutex> lock(g_testMutex);
                g_test = t;
            }
            std::string out = "ok " + std::to_string(g_draws.load());
            if (std::sscanf(args.c_str(), "where %x", &t.ped) == 1)
            {
                std::lock_guard<std::mutex> lock(g_testMutex);
                for (const Vec &v : g_places[t.ped])
                    out += " " + std::to_string(v.x) + " " + std::to_string(v.y) + " " + std::to_string(v.z);
            }
            reply(out);
        });
    }
}
