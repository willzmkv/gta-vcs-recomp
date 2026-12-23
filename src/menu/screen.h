// The menu's pages (screen.cpp), inside the kit's library: only kit.cpp calls these.
#pragma once

#include "core/math.h"

#include <string>

namespace menuscreen
{
    struct Nav
    {
        bool up = false, down = false, left = false, right = false, accept = false, back = false, previous = false,
             next = false; // pressed or repeated this frame
        bool gamepad = false;
        const char *(*keyName)(int key) = nullptr;
    };
    void reset(const std::string &page);
    bool draw(core::Rect window, const Nav &nav); // false: the menu wants to close
    float blur(); // how much of the game shows blurred behind (KitFrame::blur)
    std::string takeRequest(); // menu.h
    std::string describe();
}
