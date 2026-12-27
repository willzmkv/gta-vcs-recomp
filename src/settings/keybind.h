// Binding a key to a Key setting: which keys it may take, and the keys of a group kept apart (settings::Spec::group). The
// settings menu (ui/settings_menu.h) and the global menu (menu/menu.h) both bind through it.
#pragma once

#include <string>

namespace settings
{
    struct Spec;

    const Spec *find(const std::string &key); // null: no such setting

    // The key `pressed` stands for in `s`; 0 when it cannot be bound. A control binding (Spec::optional) takes any key, mouse
    // button or wheel notch with a name but Escape, either Shift / Ctrl / Alt as the left one and Keypad Enter as Enter (the
    // bindings take both sides, game/vcs_input.cpp). A menu key may not be one of the menus' own keys, a modifier or the mouse.
    int bindableKey(const Spec &s, int pressed);

    // Binds `key` (0 clears). An optional setting of the group that had it loses it; a required one (the menu keys, exclusive
    // across groups) refuses: false, with the reason in `refusal`.
    bool bindKey(const Spec &s, int key, std::string &refusal);
}
