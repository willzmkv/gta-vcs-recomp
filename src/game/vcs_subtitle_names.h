// The speaker's name before each spoken line of the subtitles, "Vic: ..." (Enhancements > Subtitles > Speaker's name;
// docs/game-internals.md 6n2). Off leaves the text as the game writes it.
#pragma once

#include <cstdint>

class PS2Runtime;
struct R5900Context;

namespace vcs::subnames
{
    void install(PS2Runtime &runtime);
    void setOn(bool on);
    // the game's colour codes taken out of a line that has a name (Subtitle colour: White), so that only the name has one
    void setPlainLines(bool on);
    bool shown(); // game thread: the message on the screen starts with a name
    // Before FUN_00261BE8 draws a text: a message whose name makes it a row too long for its place is drawn higher
    void beforeText(uint8_t *ram, R5900Context *ctx);
}
