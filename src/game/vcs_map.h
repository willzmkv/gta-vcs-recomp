// What the game's own pause map shows - its radar's marks, the player, the empires, the collectables found out, the zones'
// names - and what can be done on it, for the global menu's map (menu/map.h); docs/game-internals.md 6m.
#pragma once

#include "menu/map.h"
#include "ps2_runtime.h"

namespace vcs::map
{
    menu::MapSource &source(); // any thread

    // Game thread: the player and the marks there is a way to (the GPS route, game/vcs_gps.h).
    struct Goal
    {
        uint32_t mark = 0, color = 0; // the mark's handle; 0xRRGGBB
        float x = 0, y = 0, z = 0;
        bool own = false; // the destination the player set
    };
    struct Trip
    {
        bool player = false, vehicle = false;
        float x = 0, y = 0, z = 0, forwardX = 0, forwardY = 1;
        std::vector<Goal> goals;
    };
    Trip trip(uint8_t *ram);

    // Game thread, at the frame kick. False: the game is stopping in the middle of a call; return at once.
    bool onFrameKick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
