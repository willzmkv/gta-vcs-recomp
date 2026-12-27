// The global menu in the game (menu/menu.h): when it opens, the player's keyboard, mouse and gamepad fed to it, its
// picture handed to the presenter. It opens with its own key (controls.global_menu_key, F1) and pauses the game
// (vcs::frontend::holdPause). Escape / Start open it in the game's pause menu's place, F2 and F5 at its settings and its
// trainer (issues #49 - #53).
#pragma once

#include <filesystem>
#include <string>

namespace ui
{
    // exeFolder: where vcs.exe is (launcher/assets next to it in a release). Adds the control command
    // "gmenu [page[:tab]] | close | state | mouse X Y" (the pointer in window pixels, for hidden runs).
    void installGlobalMenu(const std::filesystem::path &exeFolder);
    void drawGlobalMenu();    // main thread, once per host frame
    void shutdownGlobalMenu();
    // F2 / F5: opens it at `page`, or closes it. false: it cannot come now (another menu is up, or the setting
    // controls.new_pause_menu is off), and the key's own panel opens
    bool toggleGlobalMenu(const std::string &page);
    bool globalMenuOpen();
    bool globalMenuWaitingForKey(); // a key is being bound, or was this frame
    bool globalMenuBlocksInput(); // open, or its keys still held after closing
}
