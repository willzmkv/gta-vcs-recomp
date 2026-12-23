// Ambient simulation LOD (Frente D / Passo 2.3): time-slices ambient (createdBy == 1) vehicles outside the near radius
// when host FPS >= 50, compensating CTimer::ms_fTimeStep on active ticks so traffic keeps real-time speed.
// VCS_SIM_LOD=0 disables cleanly; UI toggle under Graphics > Distance and population (experimental).
#pragma once

class PS2Runtime;

namespace vcs::sim_lod
{
    void registerSettings();
    void install(PS2Runtime &runtime);
    bool enabled() noexcept;
}
