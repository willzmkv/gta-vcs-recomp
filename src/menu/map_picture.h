// The map's picture for the global menu (menu_art/map.png, tools/menu_map.py), read in the background when the menu first
// opens: 4096x4096 takes a few tenths of a second, which the menu's way in must not wait for.
#pragma once

#include "menu/kit_frame.h"

#include <filesystem>

namespace mappicture
{
    void start(const std::filesystem::path &path);
    void stop();
    bool exists(); // the file is there: read, or being read
    int size();    // pixels a side; 0 until it is read
    void give(vcs::menu::KitFrame &frame);
}
