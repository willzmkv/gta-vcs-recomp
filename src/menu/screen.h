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
             next = false, clear = false, reset = false, panel = false; // pressed or repeated this frame
        float panX = 0, panY = 0, zoom = 0; // held: menu.h
        bool stick = false;
        int pressedKey = 0;   // capturing(): menu.h
        bool anyHeld = false;
        bool gamepad = false;
        const char *(*keyName)(int key) = nullptr;
    };
    void reset(const std::string &page);
    // `shown`: 0..1, how far the menu has come in, in time. False: the menu wants to close
    bool draw(core::Rect window, const Nav &nav, float shown);
    bool overGame(); // the page shown lets the game show, blurred, behind it
    float ease(float t); // 0..1, slow at both ends
    float panelSlide(float shown); // pixels: how far left of its place the hub's panel is
    float panelRight();            // its right edge, pixels
    void setLists(const vcs::menu::Lists &lists);
    std::string textReport(const std::vector<vcs::menu::ListRow> &rows, const std::vector<std::string> &words);
    std::string listText();
    bool busy();
    bool capturing();
    std::string takeRequest(); // menu.h
    vcs::menu::Cue takeCue();
    std::string describe();
}
