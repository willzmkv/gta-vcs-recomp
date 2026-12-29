// The game's own HUD, piece by piece (see game/vcs_hud_parts.h).
#include "game/vcs_hud_parts.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_lua_hud.h"
#include "ps2_runtime.h"
#include "runtime/ps2_host_std.h"
#include "util/env.h"

#include <atomic>
#include <chrono>

namespace vcs::hudparts
{
    namespace
    {
        constexpr uint32_t kOptions = 0x0048F3D0u, kOptionHud = 0x28u; // the pause menu's HUD on / off

        struct Piece
        {
            uint32_t address, part;
        };
        constexpr Piece kPieces[] = {
            {0x0031EB18u, luahud::PartMoney},  {0x0031F478u, luahud::PartWeapon}, {0x0031FCE8u, luahud::PartHealth},
            {0x0031E3F8u, luahud::PartArmour}, {0x0031FDF0u, luahud::PartWanted}, {0x0031ED10u, luahud::PartClock},
        };
        constexpr int kPieceCount = static_cast<int>(std::size(kPieces));

        PS2Runtime::RecompiledFunction g_orig[kPieceCount]{};
        std::atomic<int64_t> g_shownMs{-1000000};

        int64_t nowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(ps2x::hostNow().time_since_epoch()).count();
        }

        template <int I>
        PS2_GUEST_CC void piece(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (kPieces[I].part == luahud::PartWanted) // CHud::Draw calls it whenever the HUD is up, stars or none
            {
                const uint32_t options = vcs_guest::readOrZero<uint32_t>(rdram, kOptions);
                if (options && vcs_guest::readOrZero<uint32_t>(rdram, options + kOptionHud))
                    g_shownMs.store(nowMs(), std::memory_order_relaxed);
            }
            if (luahud::sharedModel().hiddenParts() & kPieces[I].part)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_orig[I](rdram, ctx, runtime);
        }
    } // namespace

    void install(PS2Runtime &runtime)
    {
        if (!vcs_env::defaultOn("VCS_LUA"))
            return;
        static constexpr PS2Runtime::RecompiledFunction hooks[] = {&piece<0>, &piece<1>, &piece<2>, &piece<3>, &piece<4>, &piece<5>};
        static_assert(std::size(hooks) == std::size(kPieces));
        for (int i = 0; i < kPieceCount; ++i)
            vcs_hook::replace(runtime, kPieces[i].address, hooks[i], g_orig[i], "hudparts");
    }

    bool gameHudShown() { return nowMs() - g_shownMs.load(std::memory_order_relaxed) < 120; }
} // namespace vcs::hudparts
