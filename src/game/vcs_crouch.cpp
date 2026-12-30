// [vcs] Crouching (game/vcs_crouch.h, docs/game-internals.md 12m). The button, the aiming and the shots are the game's; walking
// and rolling crouched, which it never had, and the passages between its poses come from the Liberty City Stories port.
#include "game/vcs_crouch.h"

#include "game/vcs_crouch_motion.h"
#include "game/vcs_executions.h"
#include "game/vcs_gore.h"
#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_ped_bones.h"
#include "settings/settings.h"
#include "util/env.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace vcs::crouch
{
    namespace
    {
        constexpr uint32_t kDuckJustDown = 0x00286578u; // CPad::DuckJustDown: "return 0" on the PS2
        constexpr uint32_t kFrameCounter = 0x004CD124u; // CTimer::m_FrameCounter
        constexpr uint32_t kPlayerPed = 0x004E4910u;    // CWorld::Players[0].m_pPed
        constexpr uint32_t kPedFlags = 0x1CCu;          // the ped flags' upper half: bIsDucking, bCrouchWhenShooting
        constexpr uint32_t kDucking = 0x2000u, kShootDucked = 0x1000u;

        constexpr uint32_t kSetCurrentTime = 0x0018EB70u; // CAnimBlendAssociation::SetCurrentTime(time $f12, this $a0)
        constexpr uint32_t kDuckWeapon = 0x9Bu;           // ANIM_STD_DUCK_WEAPON: going down, its last frame held

        std::atomic<bool> g_on{true}, g_held{false};
        PS2Runtime::RecompiledFunction g_orig = nullptr, g_setCurrentTime = nullptr;

        // The player's control asks twice a frame (to crouch, then to stand up): both get the same answer.
        void PS2_GUEST_CC duckJustDown(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            static uint32_t frame = 0;
            static bool was = false, pressed = false;
            const uint32_t now = vcs_guest::rd32(rdram, kFrameCounter);
            if (now != frame)
            {
                const bool held = g_on.load(std::memory_order_relaxed) && g_held.load(std::memory_order_relaxed);
                pressed = held && !was;
                was = held;
                frame = now;
                // Standing up by itself (a jump, a stab) the game forgets the "shoot crouched" half: a pistol would then no
                // longer be held out in one hand.
                const uint32_t ped = g_on.load(std::memory_order_relaxed) ? vcs_guest::rd32(rdram, kPlayerPed) : 0u;
                if (const uint32_t flags = ped ? vcs_guest::rd32(rdram, ped + kPedFlags) : 0u; (flags & (kDucking | kShootDucked)) == kShootDucked)
                    vcs_guest::wr32(rdram, ped + kPedFlags, flags & ~kShootDucked);
            }
            SET_GPR_U32(ctx, 2, pressed ? 1u : 0u);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // After a crouched shot or reload the game puts the crouch straight at its end. The keys' times are half floats:
        // their sum falls short of the length, no key is found and the bones stay at the first one, standing. A hair before
        // the end finds the last.
        void PS2_GUEST_CC setCurrentTime(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t assoc = GPR_U32(ctx, 4);
            if ((vcs_guest::rd32(rdram, assoc + 0x30u) & 0xFFFFu) == kDuckWeapon)
                ctx->f[12] = std::min(ctx->f[12], vcs_guest::rdf(rdram, vcs_guest::rd32(rdram, assoc + 0x20u) + 0x20u) - 0.002f);
            g_setCurrentTime(rdram, ctx, runtime);
        }

        // ---- walking and rolling ----
        using namespace ped;
        constexpr uint32_t kUpdatePosition = 0x001F25F0u; // CPed::UpdatePosition: +0x794 (metres in 1/50 s) becomes the ped's speed
        constexpr uint32_t kPreRender = 0x00200660u, kEntityRender = 0x003C3E58u;
        constexpr uint32_t kClearDuck = 0x0030A468u, kBlendAnimation = 0x00215868u;
        constexpr uint32_t kWalkLeftRight = 0x00285690u, kWalkUpDown = 0x002857E8u, kGetTarget = 0x002864A8u, kGetWeapon = 0x00286148u;
        constexpr uint32_t kPad = 0x005147A8u, kTimeStep = 0x004CD110u, kTimeMs = 0x004CD104u;
        constexpr uint32_t kCameraAngle = 0x006F4CB8u; // the stick's forward is its negative
        constexpr uint32_t kWeaponInfo = 0x00712770u, kCrouchedFire = 0x20000u;
        constexpr uint32_t kState = 0x8C4u, kMoved = 0x794u, kHeading = 0x8E0u, kHeadingWanted = 0x8E4u, kTarget = 0x820u, kDuckTimer = 0x6E0u;
        constexpr float kFade = 0.16f, kRaise = 0.2f, kLinger = 0.8f; // seconds: a fade, raising a weapon, keeping it up after a shot

        using Bones = std::array<float, kMaxBones * 16>;
        struct Motion
        {
            uint32_t ped = 0;             // the player
            uint32_t moved = 0, shown = 0; // the frames of the last step and the last pose
            float heading = 0;            // the game would face the camera all the time
            float walk = 0, phase = 0;    // -1..1 of the full speed; 0..1 of the cycle
            int roll = 0;                 // which way
            float rollTime = 0;
            float fade = 0;               // seconds left from the pose last drawn into the new one
            bool ducking = false, aiming = false;
            bool aimed = false;           // shown with the game's own aimed or reloading upper body
            bool both = false;            // a weapon for both hands
            bool pistol = false;
            float fadeTime = kFade;
            bool down = false;            // the crouched pose has been reached
            float breath = 0;             // -1..1
            float gap = 0;                // seconds since it was all there
            uint32_t count = 0;
            Bones own{}, from{}, level{}; // as last shown, in the ped's space; the fade's start; the weapon held to aim
            uint32_t shotWeapon = 0, levelWeapon = 0; // whose shot `shotTime` and whose hold `level` are
            float shotTime = -1, wait = 0, linger = 0;
            bool over = false;            // the last shot's kick is
            bool held = false;            // the weapon still up after a shot
            void change(float time = kFade) { from = own, fade = fadeTime = std::max(time, fade); }
            bool moving() const { return walk != 0 || roll != 0; }
        };
        Motion g_move;
        std::atomic<bool> g_rolling{false};
        constexpr uint32_t kAimCamera = 0x0029C280u, kAimPoint = 0x002962D8u, kWorldLine = 0x001908C0u, kAimRow = 0x00487AD8u, kFovFixed = 0x006F4DA0u;
        constexpr float kSide = 0.55f;                  // the game's: how far right of the player the aim's camera looks
        // Crouched it comes over the shoulder: the legs stay under the picture. Metres to the right, how much lower the point (walking he is
        // taller), how far behind it (the game's: 2.6), degrees (the game's: 70, the assault rifles 50).
        constexpr float kCrouchSide = 0.45f, kCrouchDrop = -0.33f, kCrouchWalkDrop = 0.0f, kCrouchBack = 1.65f, kCrouchFov = 50.0f;
        float g_drop = 0, g_near = 0; // game thread: the camera's, metres; 0..1 the aim's way over the shoulder
        float sideNow() { return kSide + (kCrouchSide - kSide) * g_near; }
        uint32_t g_dropFrame = 0;
        Fn g_aimCamera = nullptr, g_aimPoint = nullptr;
        Fn g_updatePosition = nullptr, g_preRender = nullptr, g_entityRender = nullptr;

        bool ducking(const uint8_t *ram, uint32_t ped) { return (rd32(ram, ped + kPedFlags) & kDucking) != 0; }
        uint32_t weaponOf(const uint8_t *ram, uint32_t ped) { return ped + 0x578u + rd8(ram, ped + 0x789u) * 0x1Cu; } // type, state, clip, rounds

        // The ped's animations: +0 next, +8 flags, +0x10 weight, +0x24 its change, +0x30 the number.
        template <class Each> void animations(const uint8_t *ram, uint32_t ped, Each each)
        {
            const uint32_t clump = rd32(ram, ped + 0x50u), list = clump ? rd32(ram, clump + 0x18u) : 0u;
            uint32_t a = list ? rd32(ram, list) : 0u;
            for (int n = 0; a && n < 32; ++n, a = rd32(ram, a))
                each(a, rd16(ram, a + 0x30u) & 0xFFFFu);
        }

        // The shotguns' crouched times (weapon info +0x50 the loop's start, where he holds it aiming, +0x54 its end) do not fit their
        // animation. It is held at 0.3 s, the barrel still 45 degrees up on its way down (the others at 0.37 s and later, level); and
        // for 22 and 23 the loop ends at 1 s, after the animation does, so he lowered the gun after every shot. While he is crouched
        // with one.
        void fixShotgun(uint8_t *ram, uint32_t ped)
        {
            static uint32_t s_at = 0;
            static float s_start = 0, s_end = 0;
            const uint32_t weapon = rd32(ram, weaponOf(ram, ped));
            const uint32_t at = weapon >= 21u && weapon <= 23u && ducking(ram, ped) ? rd32(ram, rd32(ram, kWeaponInfo) + 4u) + weapon * 0x70u + 0x50u : 0u;
            if (at != s_at)
            {
                if (s_at)
                    wrf(ram, s_at, s_start), wrf(ram, s_at + 4u, s_end);
                if (at)
                    s_start = rdf(ram, at), s_end = rdf(ram, at + 4u);
                s_at = at;
            }
            if (!at)
                return;
            wrf(ram, at, std::max(s_start, 0.367f));
            wrf(ram, at + 4u, std::min(s_end, 0.92f));
        }

        // The crouched shot's animation: where it is held to aim (its first part swings the weapon up from the ground, barrel to the sky).
        float holdOf(const uint8_t *ram, uint32_t weapon) { return rdf(ram, rd32(ram, rd32(ram, kWeaponInfo) + 4u) + weapon * 0x70u + 0x50u); }

        float endOf(const uint8_t *ram, uint32_t weapon) { return rdf(ram, rd32(ram, rd32(ram, kWeaponInfo) + 4u) + weapon * 0x70u + 0x54u); }

        // He goes straight from the pose shown last to that hold, kRaise long, and only then may the shot come. The guns of single
        // shots go back to it from the end of the kick in a jump: a fade, and the pump-action ones wait, for the pace of their table.
        // After the last shot's kick (the loop's end) the animation lifts the barrel to the sky, lowers it to the ground, and takes no
        // other shot for half a second: over at once, and the weapon stays up (`held`).
        void raise(uint8_t *ram, uint32_t ped, uint32_t weapon, float dt, Caller &call)
        {
            Motion &m = g_move;
            uint32_t shot = 0, over = 0;
            animations(ram, ped, [&](uint32_t a, uint32_t id) { if (id == 0xD7u) (rdf(ram, a + 0x24u) >= 0 ? shot : over) = a; });
            m.over = over && !shot;
            if (!shot || weapon != m.shotWeapon)
                m.shotWeapon = weapon, m.shotTime = -1, m.wait = m.held ? 0.02f : kRaise;
            if (!shot || weapon < 19u || weapon > 29u)
                return;
            const float time = rdf(ram, shot + 0x28u);
            if (weapon >= 20u && weapon <= 23u && m.shotTime > time + 0.2f)
                m.change(0.15f), m.wait = weapon >= 22u ? 0.15f : 0.0f;
            m.shotTime = time;
            m.over = m.wait <= 0 && rd32(ram, ped + kState) == 0x10u && time > endOf(ram, weapon) + 0.035f;
            if (m.wait <= 0 && !m.over)
                return;
            m.wait -= dt;
            call(kSetCurrentTime, [&](R5900Context *c) {
                c->f[12] = m.over ? rdf(ram, rd32(ram, shot + 0x20u) + 0x20u) - 0.002f : holdOf(ram, weapon);
                SET_GPR_U32(c, 4, shot);
            });
        }

        // Lowering a weapon, the game goes through the standing animations before the crouched one comes back, or forgets it.
        // Never while he aims or shoots (states 0x16 and 0x10): that is an animation of its own, which this one would push out, and with it the shot.
        void keepCrouched(uint8_t *ram, uint32_t ped, Caller &call)
        {
            bool there = false;
            animations(ram, ped, [&](uint32_t a, uint32_t id) { there |= ((id >= 0x99u && id <= kDuckWeapon) || id == 0xD9u) && rdf(ram, a + 0x24u) >= 0; }); // or he reloads
            const uint32_t clump = rd32(ram, ped + 0x50u);
            if (there || !clump || !call(kBlendAnimation, [&](R5900Context *c) {
                    c->f[12] = 1000.0f; // at once
                    SET_GPR_U32(c, 4, ped);
                    SET_GPR_U32(c, 5, clump);
                    SET_GPR_U32(c, 6, 0);
                    SET_GPR_U32(c, 7, kDuckWeapon);
                }))
                return;
            const uint32_t a = call.result;
            if (!a)
                return;
            vcs_guest::wr32(ram, a + 8u, rd32(ram, a + 8u) & ~8u); // it stays at its end, as in SetDuck
            call(kSetCurrentTime, [&](R5900Context *c) {
                c->f[12] = rdf(ram, rd32(ram, a + 0x20u) + 0x20u);
                SET_GPR_U32(c, 4, a);
            });
            g_move.change();
        }

        // How much of the pose comes from the crouched animations: the pose, the shots, the reloads. 1 is all of it; less half
        // stands, and between two of them this game goes over 1, which sinks the body into the ground.
        template <class Each> void crouchedOnes(const uint8_t *ram, uint32_t ped, Each each)
        {
            animations(ram, ped, [&](uint32_t a, uint32_t id) {
                if ((id >= 0x99u && id <= kDuckWeapon) || id == 0xD7u || id == 0xD9u)
                    each(a, rdf(ram, a + 0x10u), rdf(ram, a + 0x24u));
            });
        }
        bool allCrouched(const uint8_t *ram, uint32_t ped)
        {
            float part = 0;
            crouchedOnes(ram, ped, [&](uint32_t, float weight, float) { part += weight; });
            return std::fabs(part - 1.0f) <= 0.02f;
        }
        // The passage from one to the next, done now; false: there is none.
        bool completeCrouch(uint8_t *ram, uint32_t ped)
        {
            const auto end = [](float weight, float change) { return change > 0 ? 1.0f : change < 0 ? 0.0f : weight; };
            float part = 0;
            crouchedOnes(ram, ped, [&](uint32_t, float weight, float change) { part += end(weight, change); });
            if (std::fabs(part - 1.0f) > 0.02f)
                return false;
            crouchedOnes(ram, ped, [&](uint32_t a, float weight, float change) {
                wrf(ram, a + 0x10u, end(weight, change));
                if (change > 0)
                    wrf(ram, a + 0x24u, 0.0f);
            });
            return true;
        }
        bool canComplete(const uint8_t *ram, uint32_t ped) // standing by, attacking, aiming; not falling or hurt
        {
            const uint32_t state = rd32(ram, ped + kState);
            return state == 1u || state == 0x10u || state == 0x16u;
        }

        // Before CPed::UpdatePosition: walls and slopes stay the game's. False: the thread is being unwound, leave at once.
        bool step(uint8_t *ram, uint32_t ped, Caller &call)
        {
            Motion &m = g_move;
            if (m.ped != ped)
                m = Motion{}, m.ped = ped;
            const float steps = std::clamp(rdf(ram, kTimeStep), 0.0f, 3.0f), dt = steps / 50.0f;
            m.moved = rd32(ram, kFrameCounter);
            m.fade = std::max(0.0f, m.fade - dt);
            fixShotgun(ram, ped);
            m.linger = std::max(0.0f, m.linger - dt);
            const bool was = m.moving(), walked = m.walk != 0;
            const auto stand = [&] {
                m.walk = 0, m.roll = 0;
                m.ducking = m.aiming = m.held = false;
            };
            if (!ducking(ram, ped) || executions::playing())
            {
                if (was || m.ducking)
                    m.change();
                stand();
                return true;
            }
            const float current = rdf(ram, ped + kHeading);
            const bool began = !m.ducking;
            if (began)
                m.heading = current, m.change(0.25f);
            m.ducking = true;
            vcs_guest::wr32(ram, ped + kDuckTimer, 0xFFFFFFFFu); // the game's crouch ends by itself after a minute

            const auto pad = [&](uint32_t function) {
                call(function, [](R5900Context *c) { SET_GPR_U32(c, 4, kPad); });
                return static_cast<int16_t>(call.result);
            };
            const float right = pad(kWalkLeftRight) / 128.0f, forward = -pad(kWalkUpDown) / 128.0f;
            const uint32_t weapon = rd32(ram, weaponOf(ram, ped));
            const bool aiming = pad(kGetTarget) != 0 && weapon >= 12u; // blades do not aim
            const bool firing = pad(kGetWeapon) != 0;
            if (!call.ok())
                return false;
            // The launcher, the flamethrower, the M60 and the minigun have no crouched shot: he gets up.
            if (weapon >= 19u && (aiming || firing) && !(rd32(ram, rd32(ram, rd32(ram, kWeaponInfo) + 4u) + weapon * 0x70u) & kCrouchedFire))
            {
                call(kClearDuck, [&](R5900Context *c) {
                    SET_GPR_U32(c, 4, ped);
                    SET_GPR_U32(c, 5, 1);
                });
                m.change();
                stand();
                return call.ok();
            }
            m.aiming = aiming || firing;
            raise(ram, ped, weapon, dt, call);
            if (!call.ok())
                return false;
            Command want = commandOf(right, forward, aiming);
            if (aiming || want.walk != 0)
                m.linger = 0;
            else if (rd32(ram, ped + kState) == 0x10u)
                m.linger = kLinger;
            // Only then the arms and the back are the game's; its crouch is one squat for every weapon, the eyes on the knee.
            bool aimed = rd32(ram, ped + kState) != 1u;
            animations(ram, ped, [&](uint32_t a, uint32_t id) { aimed |= (id == 0xD7u || id == 0xD9u) && rdf(ram, a + 0x10u) > 0.02f; });
            const bool held = (!aimed ? m.linger > 0 : m.over) && m.levelWeapon == weapon && !m.roll; // one click after another: he keeps it up between them
            aimed |= held;
            if (aimed != m.aimed || held != m.held)
                m.change(aimed ? 0.22f : 0.3f);
            m.aimed = aimed, m.held = held;
            m.pistol = weapon == 19u || weapon == 20u || weapon == 24u;
            m.both = (weapon >= 21u && weapon <= 23u) || weapon >= 27u;
            if (rd32(ram, ped + kState) == 1u)
                keepCrouched(ram, ped, call);
            if (!call.ok())
                return false;
            // From one crouched animation to the next the game fades through the standing pose under them and he bobs up. Once
            // down there is no such fade, only ours from the pose shown last.
            if (m.down && canComplete(ram, ped) && !allCrouched(ram, ped) && completeCrouch(ram, ped))
                m.change();
            if (aiming || firing || m.roll)
                m.heading = current;
            if (firing && !m.roll)
                want = {}, m.walk = 0;

            if (!m.roll && want.roll)
                m.roll = want.roll, m.rollTime = 0, m.walk = 0, m.change();
            float along = 0, aside = 0; // m/s
            if (m.roll)
            {
                const float before = rollAt(m.rollTime).way;
                m.rollTime += dt;
                if (dt > 0)
                    aside = static_cast<float>(m.roll) * (rollAt(m.rollTime).way - before) * kRollLength / dt;
                if (m.rollTime >= kRollTime)
                    m.roll = 0, m.change();
            }
            else
            {
                const float most = began ? 1.0f : steps * 0.07f; // on the move already: no stop between the run and the crouched one
                m.walk += std::clamp(want.walk - m.walk, -most, most);
                if (std::fabs(m.walk) < 0.01f && want.walk == 0)
                    m.walk = 0;
                const uint32_t target = aiming ? rd32(ram, ped + kTarget) : 0u;
                if (target || (!aiming && want.walk > 0))
                {
                    // Aiming, to who or what he aims at: the game only twists his chest there, and forward would lead aside.
                    const Vec way = target ? vecAt(ram, target + 0x30u) - vecAt(ram, ped + 0x30u) : Vec{};
                    const float to = target ? std::atan2(-way.x, way.y) : std::atan2(-right, forward) - rdf(ram, kCameraAngle);
                    const float off = std::remainder(to - m.heading, 2 * kPi), turn = 9.0f * dt;
                    m.heading = std::remainder(m.heading + std::clamp(off, -turn, turn), 2 * kPi);
                }
                if (target || !m.aiming)
                {
                    wrf(ram, ped + kHeading, m.heading);
                    wrf(ram, ped + kHeadingWanted, m.heading);
                }
                if (m.walk != 0)
                {
                    if (!walked)
                        m.phase = 0;
                    m.phase = std::fmod(m.phase + dt / cycleOf(m.walk), 1.0f);
                    along = m.walk * (m.walk > 0 ? kForward : kBackward);
                }
                if ((m.walk != 0) != walked)
                    m.change();
            }
            if (along == 0 && aside == 0)
                return true;
            const float heading = rdf(ram, ped + kHeading), s = std::sin(heading), c = std::cos(heading);
            wrf(ram, ped + kMoved, (-s * along + c * aside) / 50.0f);
            wrf(ram, ped + kMoved + 4u, (c * along + s * aside) / 50.0f);
            return true;
        }

        void PS2_GUEST_CC updatePosition(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ped = GPR_U32(ctx, 4);
            if (ctx->pc == kUpdatePosition && ped && ped == rd32(ram, kPlayerPed))
            {
                if (g_on.load(std::memory_order_relaxed))
                {
                    Caller call(ram, ctx, runtime);
                    if (!step(ram, ped, call))
                        return;
                }
                else if (g_move.ped)
                    g_move = Motion{};
                g_rolling.store(g_move.roll != 0, std::memory_order_relaxed);
            }
            g_updatePosition(ram, ctx, runtime);
        }

        Basis basisAt(const float *m) { return {{m[0], m[1], m[2]}, {m[4], m[5], m[6]}, {m[8], m[9], m[10]}}; }
        Vec placeAt(const float *m) { return {m[12], m[13], m[14]}; }
        void putBone(float *m, const Basis &b, Vec p)
        {
            const Vec rows[4] = {b.right, b.up, b.at, p};
            for (int r = 0; r < 4; ++r)
                m[r * 4] = rows[r].x, m[r * 4 + 1] = rows[r].y, m[r * 4 + 2] = rows[r].z;
        }

        // The game builds a skeleton from each bone's own turn, parents first (RslTAnimTreeUpdateMatrices); so does this. A bone
        // named in poseOf gets that direction, one that is not keeps its turn on its parent, and every bone keeps its
        // place on its parent: no length changes. The legs are worked out from where the feet stand.
        void writeMotion(const Motion& move, const Basis& own, Vec origin, float* m, const Skeleton& s) {
            const Vec ground = origin - Vec{0, 0, 1.0f};
            const int pelvis = s.index(1), spine = s.index(2);
            if (pelvis < 0 || spine < 0) return;
            const int thighs[2] = {s.index(41), s.index(51)};
            const auto upper = [&](int i) { // the legs hang from the spine in this game, not from the pelvis
                for (const int thigh : thighs) if (thigh >= 0 && s.under(i, thigh)) return false;
                return s.under(i, spine);
            };
            std::array<float, kMaxBones * 16> old;
            std::memcpy(old.data(), m, static_cast<size_t>(s.count) * 16 * sizeof(float));
            const auto was = [&](int i) { return basisAt(old.data() + i * 16); };
            const auto offset = [&](int i) { return was(s.parent[i]).in(placeAt(old.data() + i * 16) - placeAt(old.data() + s.parent[i] * 16)); };

            const float part = move.roll ? rollAt(move.rollTime).part : 1.0f; // of the roll; the rest is the pose before and after it
            const Pose roll = move.roll ? rollPose(move.rollTime, move.roll) : Pose{};
            Pose pose = move.walk == 0 ? rest(move.breath) : poseOf(move.walk, move.phase, move.both ? Carry::BothHands : Carry::OneHand);
            const bool aimed = move.aimed;
            // The hips' turn. Aiming, the game turns them up to 65 degrees to the right with the back; walking that would put one leg
            // through the other, and hips straight ahead under such a back wring the waist flat: each bone takes a part of it.
            const Vec hipsAt = own.in(was(pelvis).at);
            const float turn = aimed ? std::clamp(std::atan2(hipsAt.y, -hipsAt.x), -0.4f, 0.4f) : 0.4f;
            // Walking he leans forward under the weapon, which keeps its aim: only the back turns, not the arms.
            const auto most = [&](int tag) { return tag == 1 ? 0.38f : tag == 2 ? 0.52f : tag == 3 ? 0.8f : 4.0f; };
            const auto lean = [&](int tag) { return tag == 1 ? 10.0f : tag == 2 ? 14.0f : tag == 3 ? 22.0f : tag == 4 ? 14.0f : 0.0f; };
            const Vec hips = placeAt(old.data() + pelvis * 16);
            Vec to = aimed && move.walk == 0 ? hips : ground + own.out(pose.hips);
            if (move.roll)
                to = to + (ground + own.out(roll.hips) - to) * part;
            std::array<Basis, kMaxBones> base; // without the roll

            for (int i = 0; i < static_cast<int>(s.count); ++i) {
                const int up = s.parent[i], tag = s.id[i];
                const Basis parent = i ? basisAt(m + up * 16) : own, before = i ? was(up) : own;
                const Vec p = i == pelvis ? to : i ? placeAt(m + up * 16) + parent.out(offset(i)) : to + placeAt(old.data()) - hips;
                if (move.walk != 0 && (tag == 41 || tag == 51)) { // the leg, down to where its foot stands
                    const int side = tag == 51, shin = s.index(tag + 1), foot = s.index(tag + 2), toe = s.index(side ? 55 : 54);
                    if (shin > i && foot > shin && toe > foot) {
                        const Step step = stepOf(move.walk, move.phase, side, offset(toe), turn);
                        const Vec ankle = ground + own.out(step.ankle);
                        const Leg leg = bend(p, ankle, own.out({std::sin(kneeTurn(turn, side)), std::cos(kneeTurn(turn, side)), 0}), length(offset(shin)), length(offset(foot)));
                        const Vec hinge = own.in(cross(leg.ankle - leg.knee, leg.knee - p));
                        pose.set(tag, along(own.in(leg.knee - p), hinge));
                        pose.set(tag + 1, along(own.in(leg.ankle - leg.knee), hinge));
                        pose.set(tag + 2, step.foot);
                        pose.set(side ? 55 : 54, step.toes);
                    }
                }
                const Basis within{before.in(was(i).right), before.in(was(i).up), before.in(was(i).at)};
                Basis b{parent.out(within.right), parent.out(within.up), parent.out(within.at)};
                const bool games = aimed && (i == pelvis || upper(i)); // aims with the game's own arms and back
                if (games) {
                    b = was(i);
                    if (const float part = std::min(1.0f, std::fabs(move.walk) * 2.0f); part > 0 && tag >= 1 && tag <= 4) {
                        const Vec at = own.in(b.at);
                        const float yaw = std::atan2(at.y, -at.x), by = -lean(tag) * kPi / 180.0f * part, back = (yaw - std::clamp(yaw, -most(tag), most(tag))) * part;
                        const auto round = [&](Vec v) { return turned(turned(v, own.at, back), own.right, by); };
                        b = {round(b.right), round(b.up), round(b.at)};
                    }
                }
                else if (aimed && move.walk == 0) b = was(i);
                else if (const Basis* want = pose.of(tag)) b = {own.out(want->right), own.out(want->up), own.out(want->at)};
                if (move.roll) {
                    const Basis& up = i ? base[s.parent[i]] : own;
                    if (i && !pose.of(tag) && !aimed) b = {up.out(within.right), up.out(within.up), up.out(within.at)};
                    base[i] = b;
                    if (const Basis* want = roll.of(tag)) b = between(b, {own.out(want->right), own.out(want->up), own.out(want->at)}, part);
                    else if (i) b = {parent.out(up.in(b.right)), parent.out(up.in(b.up)), parent.out(up.in(b.at))};
                }
                putBone(m + i * 16, b, p);
            }
            if (!move.roll) return;
            float low = 0; // nothing goes into the ground
            for (int i = 0; i < static_cast<int>(s.count); ++i) low = std::max(low, ground.z + 0.05f - m[i * 16 + 14]);
            for (int i = 0; i < static_cast<int>(s.count); ++i) m[i * 16 + 14] += low * part;
        }

        // Crouched the game holds a pistol out on straight arms. Both hands come back towards the shoulder, and over to that side
        // instead of before his face, the elbows down and out;
        // the hands keep their turn, and with it the aim, and the shot's kick.
        void bendArms(const Basis &own, float *m, const Skeleton &s)
        {
            constexpr float kBack = 0.13f, kAside = 0.11f;
            const auto at = [&](int i) { return placeAt(m + i * 16); };
            const int gun = s.index(24), shoulder = s.index(22), fore = s.index(23);
            if (gun < 0 || shoulder < 0 || fore < 0)
                return;
            const float reach = length(at(gun) - at(shoulder)), arm = length(at(fore) - at(shoulder)) + length(at(gun) - at(fore));
            const float out = smooth((reach / arm - 0.8f) / 0.15f); // reloading they are bent already
            const Vec back = (unit(at(shoulder) - at(gun), own.up) * kBack + own.right * kAside) * out;
            for (const int tag : {22, 32})
            {
                const int upper = s.index(tag), lower = s.index(tag + 1), hand = s.index(tag + 2);
                if (upper < 0 || lower <= upper || hand <= lower)
                    return;
                const Vec from = at(upper), to = at(hand) + back, elbow = at(lower);
                const Leg bent = bend(from, to, own.out({tag == 22 ? 0.75f : -0.75f, 0, -0.65f}), length(elbow - from), length(at(hand) - elbow));
                const Vec hinge = cross(bent.ankle - bent.knee, bent.knee - from), moved = bent.ankle - at(hand);
                for (int i = hand; i < static_cast<int>(s.count); ++i)
                    if (s.under(static_cast<uint32_t>(i), static_cast<uint32_t>(hand)))
                        putBone(m + i * 16, basisAt(m + i * 16), at(i) + moved);
                putBone(m + upper * 16, along(bent.knee - from, hinge), from);
                putBone(m + lower * 16, along(bent.ankle - bent.knee, hinge), bent.knee);
            }
        }

        // The toes have no number of their own in this game (both 255): Liberty City Stories' 54 and 55, by the foot they hang from.
        bool bonesOf(uint8_t *ram, uint32_t ped, Skeleton &s)
        {
            if (!readSkeleton(ram, ped, s))
                return false;
            for (uint32_t i = 1; i < s.count; ++i)
                if (s.id[i] == 255u)
                    s.id[i] = s.id[s.parent[i]] == 43u ? 54u : s.id[s.parent[i]] == 53u ? 55u : 255u;
            return true;
        }
        struct Place
        {
            Basis axes;
            Vec origin;
        };
        Place placeOf(const uint8_t *ram, uint32_t ped)
        {
            const float heading = rdf(ram, ped + kHeading), sn = std::sin(heading), cs = std::cos(heading);
            return {{{cs, sn, 0}, {-sn, cs, 0}, {0, 0, 1}}, vecAt(ram, ped + 0x30u)};
        }
        // The pose shown last, where the ped is now.
        void putOwn(const Motion &move, const Place &at, float *m, size_t first, size_t last)
        {
            for (size_t i = first; i < last; i += 4)
            {
                const Vec v{move.own[i], move.own[i + 1], move.own[i + 2]}, p = i % 16 == 12 ? at.origin + at.axes.out(v) : at.axes.out(v);
                m[i] = p.x, m[i + 1] = p.y, m[i + 2] = p.z;
            }
        }

        void log(uint8_t *ram, uint32_t ped, const float *m, const Skeleton &s, float base);

        // At CEntity::Render the bones are the game's, worked out anew by PreRender: the pose goes over them once a frame.
        // From another pose (in the ped's space) into the one there, by k. The bones turn; each hangs from its parent, as long as it is.
        void mix(const Bones &from, float k, const Place &at, float *m, const Skeleton &s)
        {
            Bones to;
            std::memcpy(to.data(), m, static_cast<size_t>(s.count) * 16 * sizeof(float));
            const int pelvis = s.index(1);
            for (int i = 0; i < static_cast<int>(s.count); ++i)
            {
                const Basis was = basisAt(from.data() + i * 16), b = basisAt(to.data() + i * 16);
                Vec p = placeAt(to.data() + i * 16);
                if (i == 0 || i == pelvis)
                    p = p * k + (at.origin + at.axes.out(placeAt(from.data() + i * 16))) * (1.0f - k);
                else
                {
                    const float *up = to.data() + s.parent[i] * 16;
                    p = placeAt(m + s.parent[i] * 16) + basisAt(m + s.parent[i] * 16).out(basisAt(up).in(p - placeAt(up)));
                }
                putBone(m + i * 16, between({at.axes.out(was.right), at.axes.out(was.up), at.axes.out(was.at)}, b, k), p);
            }
        }

        void keep(Bones &out, const Place &at, const float *m, size_t size)
        {
            for (size_t i = 0; i < size; i += 4)
            {
                const Vec v{m[i], m[i + 1], m[i + 2]}, in = at.axes.in(i % 16 == 12 ? v - at.origin : v);
                out[i] = in.x, out[i + 1] = in.y, out[i + 2] = in.z;
            }
        }

        // The weapon held to aim, for when he keeps it up; and the pistols' crouched shots: the revolver's throws it straight up, both
        // arms before his face (standing, half as far), the other's nearly. Half of that.
        void holdLevel(uint8_t *ram, uint32_t ped, const Place &at, float *m, const Skeleton &s)
        {
            Motion &move = g_move;
            const uint32_t weapon = rd32(ram, weaponOf(ram, ped));
            if (!move.ducking || !move.aimed || move.roll || move.walk != 0)
                return;
            if (move.held)
                return mix(move.level, 0, at, m, s);
            const float hold = holdOf(ram, weapon);
            float time = -1;
            animations(ram, ped, [&](uint32_t a, uint32_t id) { if (id == 0xD7u && rdf(ram, a + 0x10u) > 0.99f) time = rdf(ram, a + 0x28u); });
            if (time > hold - 0.001f && time < hold + 0.04f)
                keep(move.level, at, m, static_cast<size_t>(s.count) * 16), move.levelWeapon = weapon;
            else if ((weapon == 19u || weapon == 20u) && move.levelWeapon == weapon && time > hold)
                mix(move.level, 0.5f, at, m, s);
        }

        // The pistol in one hand (vcs_crouch_motion.h, pistol) instead of the game's pose, which holds it in both; while he reloads
        // the game's. The game turns him from the chest up with the aim: the lean of the chest, 18 degrees level, tells how far.
        void aimPistol(const uint8_t *ram, uint32_t ped, const Place &at, float *m, const Skeleton &s)
        {
            const int pelvis = s.index(1), chest = s.index(3), hand = s.index(24);
            float games = 0;
            animations(ram, ped, [&](uint32_t a, uint32_t id) { if (id == 0xD9u) games = std::clamp(rdf(ram, a + 0x10u), 0.0f, 1.0f); });
            if (pelvis < 0 || chest < 0 || hand < 0 || games >= 1)
                return;
            Bones was;
            const size_t size = static_cast<size_t>(s.count) * 16;
            std::memcpy(was.data(), m, size * sizeof(float));
            const auto old = [&](int i) { return basisAt(was.data() + i * 16); };
            const Vec back = at.axes.in(old(chest).right), gun = at.axes.in(old(hand).right);
            const float pitch = std::clamp(0.31f - std::atan2(back.y, back.z), -0.9f, 0.9f);
            const float kick = std::clamp(std::atan2(gun.z, std::hypot(gun.x, gun.y)) - pitch, -1.2f, 1.2f);
            const Pose pose = crouch::pistol(pitch, kick);
            const Vec from = placeAt(was.data() + pelvis * 16), to = at.origin - Vec{0, 0, 1.0f} + at.axes.out(pose.hips);
            float low = 1e9f, lowWas = 1e9f;
            for (int i = 0; i < static_cast<int>(s.count); ++i)
            {
                const int up = s.parent[i];
                Basis b = old(i);
                Vec p = i == pelvis ? to : to + placeAt(was.data() + i * 16) - from;
                if (i && i != pelvis)
                {
                    const Basis parent = basisAt(m + up * 16), before = old(up);
                    p = placeAt(m + up * 16) + parent.out(before.in(placeAt(was.data() + i * 16) - placeAt(was.data() + up * 16)));
                    b = {parent.out(before.in(b.right)), parent.out(before.in(b.up)), parent.out(before.in(b.at))};
                }
                if (const Basis *want = pose.of(s.id[i]))
                    b = {at.axes.out(want->right), at.axes.out(want->up), at.axes.out(want->at)};
                putBone(m + i * 16, b, p);
                if (s.id[i] == 54u || s.id[i] == 55u)
                    low = std::min(low, p.z), lowWas = std::min(lowWas, was[static_cast<size_t>(i) * 16 + 14]);
            }
            if (low < 1e8f) // his legs are not as long as those the pose is from: the feet on the ground
                for (size_t i = 0; i < size; i += 16)
                    m[i + 14] += lowWas - low;
            if (games > 0)
            {
                Bones own{};
                keep(own, at, m, size);
                std::memcpy(m, was.data(), size * sizeof(float));
                mix(own, games, at, m, s);
            }
        }

        void show(uint8_t *ram, uint32_t ped)
        {
            Motion &move = g_move;
            Skeleton s;
            const uint32_t frame = rd32(ram, kFrameCounter);
            if (frame - move.moved > 2u || !bonesOf(ram, ped, s)) // not on foot
                return;
            float *m = reinterpret_cast<float *>(ram + (s.matrices & PS2_RAM_MASK));
            const Place at = placeOf(ram, ped);
            const size_t size = static_cast<size_t>(s.count) * 16;
            const bool known = s.count == move.count && frame - move.shown <= 2u;
            if (known && move.shown == frame)
            {
                putOwn(move, at, m, 0, size);
                return;
            }
            const float base = m[std::max(0, s.index(1)) * 16 + 14];
            move.breath = std::sin(static_cast<float>(rd32(ram, kTimeMs) % 3200u) * (2 * kPi / 3200.0f));
            holdLevel(ram, ped, at, m, s);
            const bool oneHand = move.ducking && move.aimed && rd32(ram, weaponOf(ram, ped)) == 19u;
            const bool pistol = move.ducking && move.aimed && move.pistol && !oneHand;
            if (oneHand)
                aimPistol(ram, ped, at, m, s);
            if (pistol && move.roll) // before the roll goes over it, else the arms are straight for a moment as he comes up
                bendArms(at.axes, m, s);
            if (move.moving() || (move.ducking && !move.aimed))
                writeMotion(move, at.axes, at.origin, m, s);
            if (pistol && !move.roll)
                bendArms(at.axes, m, s);
            if (known && move.fade > 0)
                mix(move.from, smooth(1.0f - move.fade / move.fadeTime), at, m, s);
            const bool crouched = allCrouched(ram, ped);
            if (!move.ducking)
                move.down = false;
            else if (crouched)
                move.down = true, move.gap = 0;
            // The frame or two before step() completes the crouch: the pose shown last. Walking, the legs are our own.
            if (move.down && !crouched && !move.roll && known && canComplete(ram, ped) && (move.gap += rdf(ram, kTimeStep) / 50.0f) < 0.1f)
                for (uint32_t i = 0; i < s.count; ++i)
                    if (move.walk == 0 || s.under(i, static_cast<uint32_t>(std::max(0, s.index(3)))))
                        putOwn(move, at, m, i * 16u, i * 16u + 16u);
            keep(move.own, at, m, size);
            move.count = s.count;
            move.shown = frame;
            log(ram, ped, m, s, base);
        }

        // VCS_CROUCH_LOG=FILE: a line a frame, what the game thinks and what is shown (tools/crouch_check.py).
        void log(uint8_t *ram, uint32_t ped, const float *m, const Skeleton &s, float base)
        {
            static const char *const path = std::getenv("VCS_CROUCH_LOG");
            if (!path || !*path)
                return;
            static std::ofstream out(path);
            if (!out.tellp())
                out << "ms,ducking,state,walk,roll,rounds,base,pelvis,foot,size,arm_ahead,heading_off,x,y,z,legs,wring,back,reach,gun,animations\n";
            const auto bone = [&](int tag) { return m + std::max(0, s.index(static_cast<uint8_t>(tag))) * 16; };
            const Place at = placeOf(ram, ped);
            const float ground = at.origin.z - 1.0f;
            const Vec arm = unit(placeAt(bone(24)) - placeAt(bone(22)), {});
            const auto place = [&](int tag) { return placeAt(bone(tag)); };
            const auto turn = [&](int tag) { const Vec side = at.axes.in(basisAt(bone(tag)).at); return std::atan2(side.y, -side.x); };
            const float legs = legsApart({place(41), place(42), place(43), place(54)}, {place(51), place(52), place(53), place(55)});
            const float wring = std::max(std::fabs(std::remainder(turn(2) - turn(1), 2 * kPi)), std::fabs(std::remainder(turn(3) - turn(2), 2 * kPi)));
            const float reach = length(place(24) - place(22)) / std::max(0.1f, length(place(23) - place(22)) + length(place(24) - place(23)));
            const float back = length(place(2) - place(1)) + length(place(3) - place(2)) + length(place(4) - place(3));
            out << rd32(ram, kTimeMs) << ',' << ducking(ram, ped) << ',' << rd32(ram, ped + kState) << ',' << g_move.walk << ',' << g_move.roll << ','
                << rd32(ram, weaponOf(ram, ped) + 0xCu) << ',' << base - ground << ',' << bone(1)[14] - ground << ','
                << std::min({bone(43)[14], bone(53)[14], bone(54)[14], bone(55)[14]}) - ground << ','
                << length({bone(1)[0], bone(1)[1], bone(1)[2]}) << ',' << dot(arm, at.axes.up) << ','
                << std::remainder(rdf(ram, ped + kHeading) + rdf(ram, kCameraAngle), 2 * kPi) << ',' << at.origin.x << ',' << at.origin.y << ',' << at.origin.z << ',' << legs << ',' << wring << ',' << back << ',' << reach << ',' << bone(24)[2] << ';' << bone(24)[6] << ';' << bone(24)[10] << ',';
            animations(ram, ped, [&](uint32_t a, uint32_t id) { out << std::hex << id << std::dec << ':' << rdf(ram, a + 0x10u) << ':' << rdf(ram, a + 0x24u) << ':' << rdf(ram, a + 0x28u) << ' '; });
            out << '\n' << std::flush;
        }

        // The aim's camera (CCam's mode 11: locked on, and free aim): a1 the point it looks at, over the player.
        void PS2_GUEST_CC aimCamera(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kAimCamera)
            {
                const uint32_t cam = GPR_U32(ctx, 4), ped = rd32(ram, kPlayerPed);
                const float side = sideNow(), was = g_near, down = lowerCamera(ram, GPR_U32(ctx, 5), true);
                // The game lets the point (CCam +0x30, unless +0x40 starts it anew) trail the player: not behind this too.
                if (ped && !rd32(ram, cam + 0x40u) && (down != 0 || was != g_near))
                    putVec(ram, cam + 0x30u, vecAt(ram, cam + 0x30u) + vecAt(ram, ped) * (sideNow() - side) + Vec{0, 0, down});
                static const float s_back[] = {rdf(ram, kAimRow), rdf(ram, kAimRow + 4u)}; // of the distance, and with the pitch's cosine
                for (uint32_t i = 0; i < 2; ++i)
                    wrf(ram, kAimRow + i * 4u, s_back[i] * (1.0f + (kCrouchBack / (s_back[0] + s_back[1]) - 1.0f) * g_near));
                // The game brings the view's angle back to its own by a degree a step: that much further.
                if (g_near > 0 || was > 0)
                {
                    const uint32_t weapon = ped ? rd32(ram, weaponOf(ram, ped)) : 0u;
                    const float own = weapon == 28u || weapon == 29u ? 50.0f : 70.0f, fov = own + (kCrouchFov - own) * g_near;
                    wrf(ram, cam + 0x134u, fov - (fov < own && !rd8(ram, kFovFixed) ? rdf(ram, kTimeStep) : 0.0f));
                }
            }
            g_aimCamera(ram, ctx, runtime);
        }

        // The point itself (a0, for the camera a1 over the ped a2; the shots ask for it too), the game's but for where the crouched
        // player's is: 0.6 m over him and 0.55 m to his right, each a little more with a rifle's narrower view, and this side of a wall.
        void PS2_GUEST_CC aimPoint(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t out = GPR_U32(ctx, 4), cam = GPR_U32(ctx, 5), ped = GPR_U32(ctx, 6);
            const bool ours = ctx->pc == kAimPoint && ped && ped == rd32(ram, kPlayerPed) && (g_drop < -0.001f || g_near > 0.001f) &&
                              !rd32(ram, ped + 0x480u) && rd32(ram, rd32(ram, rd32(ram, kWeaponInfo) + 4u) + rd32(ram, weaponOf(ram, ped)) * 0x70u + 4u);
            if (!ours)
                return g_aimPoint(ram, ctx, runtime);
            const float narrow = std::max(0.0f, 70.0f - rdf(ram, cam + 0x134u));
            const Vec from = vecAt(ram, ped + 0x30u);
            Vec to = from + vecAt(ram, ped) * (sideNow() + std::min(1.0f, narrow / 35.0f) * 0.1f);
            to.z += 0.6f + g_drop + std::min(1.0f, narrow / 20.0f) * 0.1f;
            Caller call(ram, ctx, runtime);
            const uint32_t item = call.item(), hit = item + 0x40u;
            putVec(ram, item, from);
            putVec(ram, item + 0x10u, to);
            vcs_guest::wr32(ram, item + 0x20u, 0u);
            call(kWorldLine, [&](R5900Context *c) {
                SET_GPR_U32(c, 4, item);
                SET_GPR_U32(c, 5, item + 0x10u);
                SET_GPR_U32(c, 6, hit);
                SET_GPR_U32(c, 7, item + 0x20u);
                SET_GPR_U32(c, 8, 1); // buildings
                for (int r = 9; r <= 11; ++r)
                    SET_GPR_U32(c, r, 0);
            });
            if (!call.ok())
                return;
            if (call.result)
                to = vecAt(ram, hit) + vecAt(ram, hit + 0x20u) * 0.1f;
            putVec(ram, out, to);
            SET_GPR_U32(ctx, 2, out);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // PreRender reads the bones (the weapon in the hand, the shadow) before it works them out anew: the pose shown last.
        template <uint32_t Address, Fn *Original> void PS2_GUEST_CC posed(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ped = GPR_U32(ctx, 4);
            if (ctx->pc == Address && ped && ped == g_move.ped && g_on.load(std::memory_order_relaxed) && !gore::drawingPart() && !executions::playing())
            {
                Skeleton s;
                if (Address == kEntityRender)
                    show(ram, ped);
                else if ((g_move.moving() || g_move.fade > 0) && rd32(ram, kFrameCounter) - g_move.shown <= 2u && readSkeleton(ram, ped, s) && s.count == g_move.count)
                    putOwn(g_move, placeOf(ram, ped), reinterpret_cast<float *>(ram + (s.matrices & PS2_RAM_MASK)), 0, static_cast<size_t>(s.count) * 16);
            }
            (*Original)(ram, ctx, runtime);
        }
    }

    void setHeld(bool held) { g_held.store(held, std::memory_order_relaxed); }

    bool rolling() { return g_rolling.load(std::memory_order_relaxed); }

    // As San Andreas does it (game-internals.md 12m). The game places its camera, and keeps it out of walls, from this point.
    float lowerCamera(uint8_t *ram, uint32_t point, bool aims)
    {
        static const bool s_on = vcs_env::defaultOn("VCS_CROUCH_CAMERA");
        const uint32_t ped = rd32(ram, kPlayerPed), frame = rd32(ram, kFrameCounter);
        const bool down = s_on && ped && g_on.load(std::memory_order_relaxed) && ducking(ram, ped);
        const Vec speed = ped ? vecAt(ram, ped + 0x140u) : Vec{};
        const bool moving = dot(speed, speed) > 1e-6f;
        const float goal = !down ? 0.0f : aims ? (moving ? kCrouchWalkDrop : kCrouchDrop) : moving ? -0.2f : -0.7f;
        const float near = down && aims ? 1.0f : 0.0f;
        const float was = g_drop;
        const float part = 1.0f - std::exp((aims ? -0.13f : -0.1f) * std::clamp(rdf(ram, kTimeStep), 0.0f, 3.0f));
        if (frame - g_dropFrame > 2u) // another camera until now
            g_drop = goal, g_near = near;
        else if (frame != g_dropFrame)
            g_drop += (goal - g_drop) * part, g_near = std::fabs(near - g_near) < 0.002f || !aims ? near : g_near + (near - g_near) * part;
        g_dropFrame = frame;
        wrf(ram, point + 8u, rdf(ram, point + 8u) + g_drop);
        return g_drop - was;
    }

    float cameraDrop() { return g_drop; }

    void registerSettings()
    {
        settings::Spec s;
        s.key = "enhance.crouch";
        s.page = "Enhancements";
        s.section = "Combat";
        s.label = "Crouch";
        s.help = "L3 (C on the keyboard) crouches and stands up again: you walk, aim, fire and reload crouched. Aiming, a full push to "
                 "the side rolls. Sprinting stands up too. Off: the button does nothing on foot, as on the PS2.";
        s.type = settings::Type::Toggle;
        s.defaultValue = 1;
        s.env = "VCS_CROUCH";
        s.onChange = [](int v) { g_on.store(v != 0, std::memory_order_relaxed); };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        vcs_hook::replace(runtime, kDuckJustDown, &duckJustDown, g_orig, "crouch");
        vcs_hook::replace(runtime, kSetCurrentTime, &setCurrentTime, g_setCurrentTime, "crouch");
        vcs_hook::replace(runtime, kUpdatePosition, &updatePosition, g_updatePosition, "crouch");
        vcs_hook::replace(runtime, kAimCamera, &aimCamera, g_aimCamera, "crouch");
        vcs_hook::replace(runtime, kAimPoint, &aimPoint, g_aimPoint, "crouch");
        vcs_hook::replace(runtime, kPreRender, &posed<kPreRender, &g_preRender>, g_preRender, "crouch");
        vcs_hook::replace(runtime, kEntityRender, &posed<kEntityRender, &g_entityRender>, g_entityRender, "crouch");
    }
}
