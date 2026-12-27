// [vcs][sa] Sandboxed Lua 5.4 script engine for mods (`<mod>/scripts/main.lua`).
//
// Each active mod with a `scripts/main.lua` runs in its own sandboxed Lua 5.4 state on the game thread
// (64 MB RAM cap, 250 ms watchdog per step, no io/os/package/debug, `fs` jailed to mod folder read + `save/` write).
// Hot-reloads automatically when `.lua` files change and cleans up spawned entities on reload/unload.
// Control commands: `lua list`, `lua reload [MOD]`, `lua log [MOD]`, `lua exec MOD CODE`.
// Rule 1 switch: VCS_LUA=0 disables the entire Lua runtime.
#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

class PS2Runtime;
struct R5900Context;

namespace vcs::lua
{
    void install(PS2Runtime &runtime);
    // Called by modloader when the active mod list changes (name, folder path).
    void setActiveMods(std::vector<std::pair<std::string, std::filesystem::path>> mods);
    // Game thread, once per game frame (invoked from rig/frame hook).
    void onGameFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    // Main/UI thread, once per host frame: renders Lua HUD items, messages, and ui.menu overlays.
    void drawScriptHud();
    // Any thread: number of active Lua mod scripts currently running.
    int runningCount();
    // Shutdown/unload all Lua states cleanly.
    void shutdown();

    // Unit-test entry point called by selftest.cpp: exercises a real Lua 5.4 sandbox (64 MB cap, 250 ms watchdog,
    // forbidden globals absent, fs jail, settings & hud integration).
    bool runSandboxSelfTest(std::string &detail);
} // namespace vcs::lua
