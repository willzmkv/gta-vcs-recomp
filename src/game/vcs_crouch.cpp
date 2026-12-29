// [vcs] Crouching (game/vcs_crouch.h, docs/game-internals.md 12m).
#include "game/vcs_crouch.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "settings/settings.h"

#include <algorithm>
#include <atomic>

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
    }

    void setHeld(bool held) { g_held.store(held, std::memory_order_relaxed); }

    void registerSettings()
    {
        settings::Spec s;
        s.key = "enhance.crouch";
        s.page = "Enhancements";
        s.section = "Combat";
        s.label = "Crouch";
        s.help = "L3 (C on the keyboard) crouches and stands up again, as in Vice City: you aim, fire and reload crouched. "
                 "Sprinting stands up too. Off: the button does nothing on foot, as on the PS2.";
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
    }
}
