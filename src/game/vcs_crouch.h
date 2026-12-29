// [vcs] Crouching, Vice City's: the game still has all of it (SetDuck, the crouched shots and reloads of every gun), only
// the button's test was made to answer no (docs/game-internals.md 12m).
#pragma once

class PS2Runtime;

namespace vcs::crouch
{
    void registerSettings();
    void install(PS2Runtime &runtime);
    // The player holds the crouch button (L3) on foot; from the pad read, before free aim puts its own L3 in.
    void setHeld(bool held);
}
