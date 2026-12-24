// The menu's pages (screen.cpp), inside the kit's library: only kit.cpp calls these.
#pragma once

#include "core/math.h"
#include "menu/menu.h"

#include <string>

namespace menuscreen
{
    struct Nav
    {
        bool up = false, down = false, left = false, right = false, accept = false, back = false, previous = false,
             next = false, clear = false, reset = false; // pressed or repeated this frame
        int pressedKey = 0;   // capturing(): menu.h
        bool anyHeld = false;
        bool gamepad = false;
        const char *(*keyName)(int key) = nullptr;
    };
    void reset(const std::string &page);
    bool draw(core::Rect window, const Nav &nav); // false: the menu wants to close
    float blur(); // how much of the game shows blurred behind (KitFrame::blur)
    void setLists(const vcs::menu::Lists &lists);
    bool portuguese();
    std::string listText();
    bool busy();
    bool capturing();
    std::string takeRequest(); // menu.h
    std::string describe();
}
