// The GPS route: along the roads to the player's own destination and to the mission's nearest mark, on the radar and on both
// pause maps. After olaftnt's (gothamor/gta-vcs-recomp, PR 183), which found the road graph; docs/game-internals.md 12i.
#pragma once

#include "menu/map.h"

#include <cstdint>
#include <vector>

class PS2Runtime;

namespace vcs::gps
{
    void registerSettings(); // Enhancements > Radar > GPS route
    void install(PS2Runtime &runtime);

    // Game thread: the routes as they are now, for the global menu's map (empty: off, inside, nowhere to go).
    std::vector<menu::MapRoute> routes(uint8_t *ram);

    // Game thread: the player has reached the destination they set (never with the GPS off).
    bool arrived(const uint8_t *ram);
}
