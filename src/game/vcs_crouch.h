// [vcs] Crouching, Vice City's: the game still has all of it (SetDuck, the crouched shots and reloads of every gun), only
// the button's test was made to answer no (docs/game-internals.md 12m). Walking and rolling crouched are ours.
#pragma once

#include <cstdint>

class PS2Runtime;

namespace vcs::crouch
{
    void registerSettings();
    void install(PS2Runtime &runtime);
    // The player holds the crouch button (L3) on foot; from the pad read, before free aim puts its own L3 in.
    void setHeld(bool held);
    // In a crouched roll: no shots (the pad read takes the attack button out).
    bool rolling();
    // Before the follow camera or the aim's works out its frame: lowers the point it looks at (at a guest address) for the crouched player.
    // Returns how much further than the frame before.
    float lowerCamera(uint8_t *ram, uint32_t point, bool aims);
    // How far that is now, metres (0 or less).
    float cameraDrop();
}
