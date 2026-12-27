// [vcs][sa] Dear ImGui renderer for Lua script HUD items, messages, and ui.menu overlays.
#pragma once

#include "game/vcs_lua_hud_model.h"

namespace vcs::luahud
{
    Model &sharedModel();
    void draw(uint32_t gameFrame, uint64_t hostMs, int hudLayout);
} // namespace vcs::luahud
