// The global menu's map page (issue #52): the city drawn from the player's disc, moved and zoomed smoothly, the radar's
// marks, the player, the destination, the legend with the empires and the collectables, and the place's name.
#pragma once

#include "menu/map.h"
#include "menu/screen.h"

#include <string>

namespace menuscreen
{
    bool mapReady(); // the picture is there (else the game's own map does)
    void mapOpened(vcs::menu::MapSource *source); // the page comes in: around the player
    // under the pages' bar. False: back
    bool mapPage(core::Rect window, const Nav &nav, vcs::menu::MapSource *source, float enter);
    std::string mapDescribe();                              // tests: the view, the row, the place, the destination
    std::string mapList(vcs::menu::MapSource *source);      // tests: the marks, "name<tab>sprite x y"
}
