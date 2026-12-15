// [vcs][sa] Free-aim target health & armour bar overlay.
// Draws a restrained floating health/armour bar over the live ped under the reticle during free aim.
// Setting: enhance.aim_healthbar (VCS_AIM_HEALTHBAR=0 disables). Control command: `aimbar`.
#pragma once

#include <cstdint>

class PS2Runtime;

namespace vcs::aimbar
{
    void registerSettings();
    void install(PS2Runtime &runtime);
    // Main thread, once per host frame during Dear ImGui frame (after menus).
    void frame(bool menuOpen);
} // namespace vcs::aimbar
