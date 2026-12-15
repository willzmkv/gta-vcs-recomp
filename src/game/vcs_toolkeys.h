// [vcs][sa] Unified dispatcher for port tool keys (F8 screenshot, F3 debug overlay, F4 perf log, F9/F12 future).
// Supports Plain F-keys (default, authentic VCS port behavior), Chord (Ctrl+Shift / Alt+Shift / Ctrl+Alt + key,
// freeing plain F-keys for mods), or Off. Env overrides: VCS_TOOL_KEYS=0|1|2, VCS_TOOL_CHORD=0|1|2.
#pragma once

#include "game/vcs_toolkeys_core.h"

#include <string>
#include <vector>

namespace vcs::toolkeys
{
    void registerSettings();
    void install();

    Mode toolMode();
    Chord chord();
    int toolKey(Tool t);

    // Main thread, per host frame: true when the tool's hotkey fired (or a startTool() request was queued).
    bool pressed(Tool t);
    void startTool(Tool t);
    bool requestPending(Tool t);

    std::string toolKeyLabel(Tool t);
    std::string toolKeysText();

    // Any thread: true if a mod script must not observe `key` right now.
    bool hiddenFromMods(int key);
    bool isPortSetting(const std::string &settingKey);

    struct Reserved
    {
        int key = 0;
        std::string what;
        std::string setting;
        bool control = false;
    };
    std::vector<Reserved> reservedKeys();
} // namespace vcs::toolkeys
