// The language of the text the game shows, for the global menu (menu/language.h). Told by the text itself: the disc's file
// for English may hold a translation (a Portuguese one; game-internals.md 6n), which the game's own setting cannot say.
#pragma once

#include <cstdint>

namespace vcs::textlanguage
{
    void onFrameKick(const uint8_t *rdram);
    int current(); // a vcs::menu::Language; -1: no text read yet, or none of these. Any thread
}
