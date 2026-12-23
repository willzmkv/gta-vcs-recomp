// The global menu in the game (menu/menu.h): when it opens, the player's keyboard, mouse and gamepad fed to it, its
// picture handed to the presenter. It opens with its own key (controls.global_menu_key, F1) and pauses the game
// (vcs::frontend::holdPause). Escape / Start still open the game's pause menu, until this one can save and load, and F2 /
// F5 stay until it does all they do (issues #49 - #53).
#pragma once

#include <filesystem>

namespace ui
{
    // exeFolder: where vcs.exe is (launcher/assets next to it in a release). Adds the control command
    // "gmenu [page[:tab]] | close | state | mouse X Y" (the pointer in window pixels, for hidden runs).
    void installGlobalMenu(const std::filesystem::path &exeFolder);
    void drawGlobalMenu();    // main thread, once per host frame
    void shutdownGlobalMenu();
    bool globalMenuOpen();
    bool globalMenuBlocksInput(); // open, or its keys still held after closing
}
