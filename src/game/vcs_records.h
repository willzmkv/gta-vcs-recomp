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
    struct Message
    {
        enum Kind { Dialogue, Help, Other }; // Other: the objectives, notices
        Kind kind = Other;
        std::string speaker, text;           // a control's name in it stands between \x01 and \x02
    };
    struct Snapshot
    {
        std::vector<Stat> stats;
        std::string rating;                // the criminal rating's name
        float complete = 0;                // percent
        std::vector<Message> messages; // the newest first
    };

    void ask(); // any thread: what follows is read anew
    std::shared_ptr<const Snapshot> snapshot(); // null until the game has answered the last ask()

    // Game thread: the key of the text at an address of the text tables; empty: none's
    std::string keyOf(const uint8_t *ram, uint32_t text);

    void install(PS2Runtime &runtime); // what kind each message is, as the game adds it

    // Game thread, at the frame kick. False: the game is stopping in the middle of a call; return at once.
    bool onFrameKick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
