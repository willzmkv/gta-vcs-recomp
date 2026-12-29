// [vcs][sa] Dear ImGui renderer for Lua script HUD items, messages, and ui.menu overlays.
#pragma once

#include "game/vcs_lua_hud_model.h"

namespace vcs::luahud
{
    constexpr int kMaxImageSide = 2048;
    constexpr long long kMaxImageBytes = 8 * 1024 * 1024;
    Model &sharedModel();
    void draw(uint32_t gameFrame, uint64_t hostMs, int hudLayout);
} // namespace vcs::luahud
