// What the game's own Stats and Brief pages show, for the global menu: the game's routines write each line (its values, its
// language, its rules for which lines exist), called at the frame kick; docs/game-internals.md 6m.
#pragma once

#include "ps2_runtime.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vcs::records
{
    struct Stat
    {
        std::string name, value; // no value: a heading
        bool under = false;      // belongs to the heading above
    };
    struct Snapshot
    {
        std::vector<Stat> stats;
        std::string rating;                // the criminal rating's name
        float complete = 0;                // percent
        std::vector<std::string> messages; // the newest first
    };

    void ask(bool portuguese); // any thread: what follows is read anew (the language of the controls' names only)
    std::shared_ptr<const Snapshot> snapshot(); // null until the game has answered the last ask()

    // Game thread, at the frame kick. False: the game is stopping in the middle of a call; return at once.
    bool onFrameKick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
