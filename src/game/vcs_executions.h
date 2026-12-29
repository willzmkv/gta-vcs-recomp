// Executions (Enhancements > Combat): behind somebody who has not noticed, with a weapon in hand, the attack becomes one of
// Manhunt's executions - two animations played together, fixed cameras, blood and sound. Three levels, by how long the target
// was held first.
//
// Nothing of it is in this repository: animations, timings, cameras and sounds are read while the game runs from the folders
// manhunt/ and manhunt2/ of the San Andreas mod "SA Ultra Violence", put into modloader/ by the player (docs/MODS.md).
// Without them the option does nothing. Off: the game's own attack, untouched.
#pragma once

#include "ps2_guest_cc.h"

#include <cstdint>

class PS2Runtime;
struct R5900Context;

namespace vcs::executions
{
    void registerSettings();
    void install(PS2Runtime &runtime); // after gore::install: its hooks have to be the inner ones

    // The pad's report (any thread): the attack button taken for a strike, and nothing pressed while one plays. `true`: the
    // sticks are to rest too.
    bool filterPad(uint16_t &buttons, uint16_t attack, uint16_t target, uint16_t kept);
    bool playing(); // any thread

    struct Shot
    {
        float from[3], front[3], up[3], fov;
    };
    // Game thread, at the camera's update, after the world's: one step of what plays, and the camera it wants. `unwound`: the
    // guest thread is being unwound, return at once.
    const Shot *update(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime, bool &unwound);
}
