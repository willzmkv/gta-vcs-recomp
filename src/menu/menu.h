// The global menu (T12; plan 2026-11-17-global-menu.md, issues #48-#53): one full-screen PC menu in the launcher's look
// in place of the game's pause menu, F2 and F5. It is drawn by the launcher's own UI code (launcher/render, launcher/ui),
// built a second time for the game in a library whose namespaces are renamed (src/menu/CMakeLists.txt), and by
// render/kit_renderer.h through the game's RHI. This header is all the game sees of it. Main thread only.
#pragma once

#include "menu/brief.h"
#include "menu/kit_frame.h"
#include "menu/list.h"
#include "menu/map.h"

#include <filesystem>
#include <string>

namespace vcs::menu
{
    struct Input
    {
        float mouseX = 0, mouseY = 0; // window pixels
        bool mouseInside = false;
        bool mouseDown[3] = {};       // left, right, middle
        float wheel = 0;              // notches, positive away from the user
        // held; the kit finds the presses and repeats them
        bool up = false, down = false, left = false, right = false, accept = false, back = false, previous = false,
             next = false, clear = false, reset = false, panel = false;
        // the map: held, -1..1 (right, down; in); `stick`: up .. right above are the left stick's, which moves the map there
        float panX = 0, panY = 0, zoom = 0;
        bool stick = false;
        // while capturing(): the platform::Key pressed this frame (0: none), and whether anything at all is held
        int pressedKey = 0;
        bool anyHeld = false;
        bool gamepad = false; // the last device used: whose buttons the footer names
        const char *(*keyName)(int key) = nullptr; // a key binding's name (the kit has no platform layer of the game's)
    };

    struct Assets
    {
        std::filesystem::path launcher; // launcher/assets: the logo
        std::filesystem::path fonts;    // assets/fonts: Oswald and Inter
        std::filesystem::path palms;    // the player's disc's pause menu picture (tools/menu_art.py); may not exist
        std::filesystem::path map, mapIcons; // the city and its icons (tools/menu_map.py); without them Map is the game's own
    };
    bool init(const Assets &assets, std::string &error); // at the first opening
    void shutdown();
    struct Lists // the pages the game gives
    {
        ListSource *trainer = nullptr, *modSettings = nullptr, *game = nullptr, *quit = nullptr, *stats = nullptr;
        BriefSource *brief = nullptr;
        MapSource *map = nullptr;
    };
    void setLists(const Lists &lists);
    // tests: "missing", "long" and the table's own errors, a line each - of the settings, of `rows` and of `words`, all English
    std::string textReport(const std::vector<ListRow> &rows, const std::vector<std::string> &words);
    std::string listText(); // tests: the list shown, "label<tab>value" rows between " | " (the map: its marks)

    void open(const std::string &page = {}); // "" (the hub), "settings", "settings:Display", ...
    void close();   // it fades out over the game, which goes on at once
    void hide();    // at once: something else takes the screen
    bool isOpen();
    bool visible(); // open, or still fading out: frame() has something to draw
    bool busy();      // the game works for it (a save): it cannot close now
    bool capturing(); // a key is being bound: the next one pressed is for it

    // Lays the menu out for a window and handles its input; null while it is not visible. The data stays valid until the
    // next call.
    const KitFrame *frame(int width, int height, double now, const Input &input);

    // What the player chose that the game has to do, once: "tab:NAME" (the game's own menu on that tab). The menu is closed.
    std::string takeRequest();

    // What the player just did, for the game's menu sounds: the strongest of a frame, once.
    enum class Cue { None, Move, Confirm, Back };
    Cue takeCue();

    std::string describe(); // the control channel: what is shown and selected
}
