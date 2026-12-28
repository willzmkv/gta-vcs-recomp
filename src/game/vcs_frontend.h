// The game's pause menu (the "frontend": Map, Brief, Game, Stats, Controls, Audio, Display and the save / load pages;
// game-internals.md 6m) with the keyboard and the mouse, the PC way: Enter selects (Cross), Escape goes back
// (Triangle; on the tab bar that closes the menu), the cursor shows and points at items, a click selects, sliders
// follow the cursor, the wheel turns choices / scrolls / zooms the map, the map pans by dragging, the right button
// goes back. Everything goes through the game's own pad: the menu sees D-pad steps, Cross and Triangle as if pressed,
// so it moves, sounds and switches pages as it does with a gamepad, whose buttons are left as they are.
#pragma once

#include <cstdint>

class PS2Runtime;

namespace vcs::frontend
{
    // At start-up (applyVcs, after installHudHooks: the Im2D hooks chain onto the HUD's): the menu draw, its pages'
    // and items' draws (to know where each item is on screen), the control-channel commands menustate / menumouse.
    // VCS_MENU_MOUSE=0 leaves the menu to the pad (Enter / Escape still select / go back).
    void install(PS2Runtime &runtime);

    bool open(); // the pause menu (or the save menu) is up; any thread

    // Main thread, once per host frame: where the cursor is over the menu's 640x448 picture (the 4:3 area the menu is
    // shown in, game/vcs_hud.cpp keeps it there in widescreen).
    void onHostFrame();

    // Game thread, at each pad read. `user`: the buttons the bindings and the gamepad press, and whether a stick is
    // moved - the player's own input, which takes over from the mouse. Returns the buttons the menu adds (Cross for
    // Enter, Triangle for Escape, the mouse's steps), once per game frame.
    uint16_t padButtons(uint16_t user, bool sticks, bool blocked);

    // Game thread: `key` is the menu's (Escape, Enter, the left / right mouse buttons, the wheel while the menu is up,
    // or still held from then): the bindings leave it out - Escape is Start's key outside the menu, the left button
    // Circle's.
    bool ownsKey(int key);

    // Any thread: the game stands still while `on` (the global menu is open), through its own pause flag, as under its
    // pause menu. Taken and given back at the frame kick; never taken over a pause of the game's own.
    void holdPause(bool on);

    // The global menu in this menu's place (setting controls.new_pause_menu). Game thread, at each pad read, with the
    // player's own buttons: a press of Start that would open this menu is taken out and asks for the global one instead.
    // Everywhere the game ignores Start or has another use for it (starting, cutscenes, the save menu) it is left alone.
    uint16_t takeStart(uint16_t buttons, bool blocked);
    void setNewMenu(bool on);
    bool newMenuWanted();  // main thread: such a press since the last call
    bool saveMenuWanted(); // main thread: ACTIVATE_SAVE_MENU (safehouse) redirected to the global menu's Save page

    // Any thread: opens this menu on a tab ("Map_t", "Brief_t", "Game_t", "Stats_t") once the game runs and has its input
    // back - the pages the global menu does not have yet.
    void openTab(const char *tab);

    // Saving, loading, deleting and a new game for the global menu: this menu does them, out of sight behind that one, by its
    // own pages and actions, so that the card is only ever written as the game writes it. Any thread. An errand starts with
    // the global menu up, gives the pause up to this menu while it runs, and presses the pages' buttons by their items'
    // names; what it does not know (a card to format, a page that never comes) it leaves without a Yes.
    enum class Errand
    {
        Save,    // over whatever the slot holds; outside missions only (the caller sees to it)
        Load,
        Delete,
        NewGame,
    };
    enum class ErrandState
    {
        None,
        Running,
        Done,   // Load, NewGame: the game is loading. Save, Delete: this menu is closed again
        Failed, // open(): this menu is still up, for the player
    };
    void startErrand(Errand what, int slot = 0); // slot 0..7
    ErrandState errandState();
    void endErrand(); // its end was seen

    void onFrameKick(); // the frame's display list goes out: the menu's drawing is over (game thread)

    // Game thread, inside a 2D draw: the menu item being drawn (its draw entered at a higher stack pointer than `sp`, the
    // caller's), 0 outside one or with the menu's mouse off (VCS_MENU_MOUSE=0). The button prompts' help-bar buttons.
    uint32_t drawingItem(uint32_t sp);

    // Pure map click-to-waypoint helper (tested in selftest.cpp): converts a click at (clickX, clickY) inside a map box
    // centered at (centerX, centerY) into clamped (map+0xE4, map+0xE8) offset around (240, 114) within +-reach.
    void computeMapClickOffset(float curX, float curY, float clickX, float clickY, float centerX, float centerY,
                               float ux, float uy, float reach, float &outX, float &outY) noexcept;
}
