// What the game's own pause map shows - its radar's marks, the player, the empires, the collectables found out, the zones'
// names - and what can be done on it, for the global menu's map (menu/map.h); docs/game-internals.md 6m.
#pragma once

#include "menu/map.h"
#include "ps2_runtime.h"

namespace vcs::map
{
    menu::MapSource &source(); // any thread

    // Game thread, at the frame kick. False: the game is stopping in the middle of a call; return at once.
    bool onFrameKick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
