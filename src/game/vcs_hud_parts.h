// The game's own HUD, piece by piece: a mod's script can put one away to draw its own (hud.hide; game/vcs_lua.h).
// CHud::Draw calls one function a piece (docs/game-internals.md 6f).
#pragma once

class PS2Runtime;

namespace vcs::hudparts
{
    // Before the hooks that keep a piece's counters in game time (vcs_effects_timing.cpp): those go around these.
    void install(PS2Runtime &runtime);
    // Any thread: the game is drawing its HUD now (not in a menu, a cutscene or a fade, nor with the HUD switched off).
    bool gameHudShown();
} // namespace vcs::hudparts
