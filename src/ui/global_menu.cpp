// See global_menu.h.
#include "ui/global_menu.h"

#include "game/vcs_frontend.h"
#include "game/vcs_map.h"
#include "game/vcs_sound.h"
#include "game/vcs_text_language.h"
#include "menu/language.h"
#include "menu/menu.h"
#include "platform/platform.h"
#include "render/presenter.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_host_std.h"
#include "settings/settings.h"
#include "ui/menu_lists.h"
#include "ui/settings_menu.h"
#include "ui/trainer_menu.h"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace ui
{
    namespace
    {
        // the control channel's requests, taken by the next frame
        std::mutex g_mutex;
        bool g_request = false, g_requestClose = false;
        std::string g_requestPage, g_state = "closed";

        float g_testMouseX = -1, g_testMouseY = -1; // "gmenu mouse"

        bool g_open = false, g_draining = false, g_failed = false, g_wasCapturing = false;
        std::filesystem::path g_exeFolder;

        // launcher/assets and assets/fonts: next to vcs.exe, or in the source folder this was built from. The palms come out of
        // the player's disc at the build's end, next to vcs.exe
        vcs::menu::Assets assets()
        {
            std::filesystem::path root = g_exeFolder;
#ifdef VCS_SOURCE_ROOT
            std::error_code ec;
            if (!std::filesystem::is_directory(root / "launcher" / "assets", ec))
                root = std::filesystem::path(VCS_SOURCE_ROOT);
#endif
            return {root / "launcher" / "assets", root / "assets" / "fonts", g_exeFolder / "menu_art" / "palms.png",
                    g_exeFolder / "menu_art" / "map.png", g_exeFolder / "menu_art" / "icons.png"};
        }

        // The player's devices count, except in test runs (ps2control::physicalInputOn is no use here: the menu itself has
        // the game's input blocked while it is open).
        bool playersDevices()
        {
            static const bool on = [] {
                const char *v = std::getenv("PS2X_INPUT");
                return !ps2control::hiddenMode() && !(v && std::strcmp(v, "injected") == 0);
            }();
            return on;
        }

        vcs::menu::Input readInput()
        {
            using namespace platform;
            static const bool physical = playersDevices(); // keys injected through the control channel always count
            auto keyDown = [](int key) { return ps2control::keyDown(key) || (physical && platform::keyDown(key)); };
            auto keyPressed = [](int key) { return ps2control::keyPressed(key) || (physical && platform::keyPressed(key)); };
            auto gamepadButton = [](GamepadButton b) { return physical && platform::gamepadButton(b); };
            auto gamepadAxis = [](GamepadAxis a) { return physical ? platform::gamepadAxis(a) : 0.0f; };
            vcs::menu::Input in;
            if (physical)
                in.mouseInside = mousePosition(in.mouseX, in.mouseY);
            if (g_testMouseX >= 0)
            {
                in.mouseInside = true;
                in.mouseX = g_testMouseX;
                in.mouseY = g_testMouseY;
            }
            in.mouseDown[0] = keyDown(KEY_MOUSE_LEFT) || (physical && mouseDown(MOUSE_LEFT));
            in.mouseDown[1] = keyDown(KEY_MOUSE_RIGHT) || (physical && mouseDown(MOUSE_RIGHT));
            in.mouseDown[2] = physical && mouseDown(MOUSE_MIDDLE);
            in.wheel = (keyPressed(KEY_WHEEL_UP) ? 1.0f : 0.0f) - (keyPressed(KEY_WHEEL_DOWN) ? 1.0f : 0.0f);
            const float x = gamepadAxis(AXIS_LEFT_X), y = gamepadAxis(AXIS_LEFT_Y);
            const bool vertical = std::fabs(y) >= std::fabs(x); // one direction at a time
            in.up = keyDown(KEY_UP) || gamepadButton(GAMEPAD_DPAD_UP) || (vertical && y < -0.6f);
            in.down = keyDown(KEY_DOWN) || gamepadButton(GAMEPAD_DPAD_DOWN) || (vertical && y > 0.6f);
            in.left = keyDown(KEY_LEFT) || gamepadButton(GAMEPAD_DPAD_LEFT) || (!vertical && x < -0.6f);
            in.right = keyDown(KEY_RIGHT) || gamepadButton(GAMEPAD_DPAD_RIGHT) || (!vertical && x > 0.6f);
            in.accept = keyDown(KEY_ENTER) || gamepadButton(GAMEPAD_SOUTH);
            in.back = keyDown(KEY_ESCAPE) || gamepadButton(GAMEPAD_EAST); // (the right button: the page decides)
            in.clear = keyDown(KEY_DELETE) || keyDown(KEY_BACKSPACE) || gamepadButton(GAMEPAD_WEST);
            in.reset = keyDown(KEY_R) || gamepadButton(GAMEPAD_NORTH);
            in.panel = keyDown(KEY_TAB) || gamepadButton(GAMEPAD_WEST);
            // the map: W A S D or either stick moves it, + and - or the triggers zoom
            in.stick = std::hypot(x, y) > 0.2f;
            const float rx = gamepadAxis(AXIS_RIGHT_X), ry = gamepadAxis(AXIS_RIGHT_Y);
            const bool right = std::hypot(rx, ry) > 0.2f;
            in.panX = std::clamp((in.stick ? x : 0) + (right ? rx : 0) + (keyDown(KEY_D) ? 1.0f : 0.0f) - (keyDown(KEY_A) ? 1.0f : 0.0f), -1.0f, 1.0f);
            in.panY = std::clamp((in.stick ? y : 0) + (right ? ry : 0) + (keyDown(KEY_S) ? 1.0f : 0.0f) - (keyDown(KEY_W) ? 1.0f : 0.0f), -1.0f, 1.0f);
            const float triggers = gamepadAxis(AXIS_RIGHT_TRIGGER) - gamepadAxis(AXIS_LEFT_TRIGGER);
            const bool closer = keyDown(KEY_EQUAL) || keyDown(KEY_KP_ADD) || keyDown(KEY_PAGE_UP);
            const bool farther = keyDown(KEY_MINUS) || keyDown(KEY_KP_SUBTRACT) || keyDown(KEY_PAGE_DOWN);
            in.zoom = std::clamp((std::fabs(triggers) > 0.1f ? triggers : 0) + (closer ? 1.0f : 0.0f) - (farther ? 1.0f : 0.0f), -1.0f, 1.0f);
            if (vcs::menu::capturing())
            {
                for (int k = 1; k < KEY_COUNT; ++k)
                {
                    in.anyHeld = in.anyHeld || keyDown(k);
                    if (!in.pressedKey && keyPressed(k))
                        in.pressedKey = k;
                }
                for (int b = 0; b < GAMEPAD_BUTTON_COUNT; ++b)
                    in.anyHeld = in.anyHeld || gamepadButton(static_cast<GamepadButton>(b));
            }
            in.previous = keyDown(KEY_Q) || gamepadButton(GAMEPAD_LEFT_SHOULDER);
            in.next = keyDown(KEY_E) || gamepadButton(GAMEPAD_RIGHT_SHOULDER);
            static bool gamepad = false;
            if (in.stick || right || std::fabs(triggers) > 0.1f || gamepadButton(GAMEPAD_WEST) || gamepadButton(GAMEPAD_NORTH) || gamepadButton(GAMEPAD_DPAD_UP) || gamepadButton(GAMEPAD_DPAD_DOWN) ||
                gamepadButton(GAMEPAD_DPAD_LEFT) || gamepadButton(GAMEPAD_DPAD_RIGHT) || gamepadButton(GAMEPAD_SOUTH) ||
                gamepadButton(GAMEPAD_EAST) || gamepadButton(GAMEPAD_LEFT_SHOULDER) || gamepadButton(GAMEPAD_RIGHT_SHOULDER))
                gamepad = true;
            else if (in.up || in.down || in.left || in.right || in.accept || in.back || in.previous || in.next || in.reset || in.panel ||
                     in.panX != 0 || in.panY != 0 || in.zoom != 0 || in.mouseDown[0])
                gamepad = false;
            in.gamepad = gamepad;
            in.keyName = platform::keyName;
            return in;
        }

        // Start, which opens the menu, closes it from any page: the gamepad's, or a key bound to it (Escape goes back)
        bool startHeld()
        {
            const bool physical = playersDevices();
            bool held = physical && platform::gamepadButton(platform::GAMEPAD_START);
            for (const char *id : {"keys.start", "keys.start2"})
                if (const int key = settings::value(id); key > 0 && key != platform::KEY_ESCAPE)
                    held = held || ps2control::keyDown(key) || (physical && platform::keyDown(key));
            return held;
        }

        bool anyHeld(const vcs::menu::Input &in)
        {
            return startHeld() || in.mouseDown[0] || in.mouseDown[1] || in.up || in.down || in.left || in.right || in.accept || in.back ||
                   in.previous || in.next || in.clear || in.reset || in.panel;
        }
    }

    void installGlobalMenu(const std::filesystem::path &exeFolder)
    {
        g_exeFolder = exeFolder;
        ps2control::addCommand("gmenu", [](const std::string &args, ps2control::Reply reply) {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (args == "state")
            {
                reply("ok " + g_state);
                return;
            }
            if (args == "rows")
            {
                reply("ok " + vcs::menu::listText());
                return;
            }
            if (args.rfind("texts ", 0) == 0) // gmenu texts FILE: what the languages lack (menu.h, textReport)
            {
                std::vector<std::string> words;
                for (int k = 1; k < platform::KEY_COUNT; ++k)
                    if (const char *name = platform::keyName(k); name && *name && std::strcmp(name, "?") != 0)
                        words.push_back(name);
                std::ofstream file(std::filesystem::path(args.substr(6)), std::ios::binary);
                file << vcs::menu::textReport(trainerTexts(), words);
                reply(file ? "ok" : "error cannot write " + args.substr(6));
                return;
            }
            if (args.rfind("mouse ", 0) == 0)
            {
                // (commands run on the main thread, as drawGlobalMenu)
                const bool ok = std::sscanf(args.c_str() + 6, "%f %f", &g_testMouseX, &g_testMouseY) == 2;
                reply(ok ? "ok" : "error gmenu mouse X Y");
                return;
            }
            g_request = true;
            g_requestClose = args == "close";
            g_requestPage = args;
            reply("ok");
        });
    }

    bool globalMenuWaitingForKey() { return g_wasCapturing || vcs::menu::capturing(); }

    bool toggleGlobalMenu(const std::string &page)
    {
        if (globalMenuWaitingForKey() || vcs::menu::busy())
            return true; // the press was for the key; or not now
        if (!g_open && (g_failed || !settings::value("controls.new_pause_menu") || vcs::frontend::open() || settingsMenuOpen() || trainerMenuOpen()))
            return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_request = true;
        g_requestClose = g_open;
        g_requestPage = page;
        return true;
    }

    void drawGlobalMenu()
    {
        g_wasCapturing = vcs::menu::capturing();
        const int language = vcs::textlanguage::current(); // the game's, whatever page is open
        vcs::menu::setLanguage(language >= 0 ? vcs::menu::Language(language) : vcs::menu::systemLanguage());
        bool request = false, close = false;
        std::string page;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            request = std::exchange(g_request, false);
            close = g_requestClose;
            page = g_requestPage;
        }
        const int key = settings::value("controls.global_menu_key");
        const bool physical = !ps2control::hiddenMode() && !ImGui::GetIO().WantTextInput;
        if (key && !vcs::menu::capturing() && !vcs::menu::busy() && ((physical && platform::keyPressed(key)) || ps2control::keyPressed(key)))
        {
            if (vcs::menu::isOpen())
                request = close = true;
            else if (!settingsMenuOpen() && !trainerMenuOpen() && !vcs::frontend::open()) // one menu at a time
            {
                request = true;
                close = false;
                page.clear();
            }
        }
        if (const int map = settings::value("controls.map_key"); // (a letter: it only opens, a text field may be up)
            map && !vcs::menu::isOpen() && !vcs::menu::capturing() && !vcs::menu::busy() && !settingsMenuOpen() && !trainerMenuOpen() &&
            !vcs::frontend::open() && ((physical && platform::keyPressed(map)) || ps2control::keyPressed(map)))
        {
            request = true;
            close = false;
            page = "map";
        }
        const bool start = startHeld();
        static bool startWas = false;
        if (vcs::menu::capturing() || vcs::menu::busy())
        {
            startWas = true; // the key being bound may become Start's
            request = false;
        }
        // its fonts and pictures while the game still loads: read at the first pause, they held a frame for 58 ms
        static bool s_read = false;
        if (std::string error; !s_read)
        {
            s_read = true;
            vcs::menu::init(assets(), error);
            if (!error.empty())
                std::fprintf(stderr, "[gmenu] %s\n", error.c_str());
        }
        const bool startPressed = start && !startWas;
        startWas = start;
        if (vcs::frontend::saveMenuWanted() && !request && !vcs::menu::isOpen() && !settingsMenuOpen() && !trainerMenuOpen())
        {
            request = true;
            close = false;
            page = "game:save";
        }
        else if (vcs::frontend::newMenuWanted() && !request && !vcs::menu::isOpen() && !settingsMenuOpen() && !trainerMenuOpen())
        {
            request = true;
            close = false;
            page.clear();
        }
        else if (startPressed && g_open)
            request = close = true;
        if (request && close)
            vcs::menu::close();
        else if (request && !g_failed)
        {
            std::string error;
            if (vcs::menu::init(assets(), error))
            {
                vcs::menu::setLists({&trainerList(), &modSettingsList(), &gameList(), &quitList(), &statsList(), &briefSource(), &vcs::map::source()});
                vcs::menu::open(page);
            }
            else
                g_failed = true;
            if (!error.empty())
                std::fprintf(stderr, "[gmenu] %s\n", error.c_str());
        }

        const bool was = g_open;
        const vcs::menu::KitFrame *frame = nullptr;
        if (vcs::menu::visible()) // (fading out too)
        {
            int w = 0, h = 0;
            platform::windowSize(w, h);
            const double now = std::chrono::duration<double>(ps2x::hostNow().time_since_epoch()).count();
            frame = vcs::menu::frame(w, h, now, readInput());
        }
        bool toGame = false; // to the game's own menu, which has its own sound
        if (const std::string wanted = vcs::menu::takeRequest(); wanted.rfind("tab:", 0) == 0)
        {
            vcs::menu::hide();
            frame = nullptr;
            toGame = true;
            for (const char *name : {"Map_t", "Brief_t", "Game_t", "Stats_t"})
                if (wanted.compare(4, std::string::npos, name) == 0)
                    vcs::frontend::openTab(name);
        }
        present::setMenuFrame(frame);
        g_open = vcs::menu::isOpen();
        vcs::frontend::holdPause(g_open);
        if (was && !g_open)
            g_draining = true;
        static bool s_sounded = false; // the menu was open at the last frame, as heard
        const vcs::menu::Cue cue = vcs::menu::takeCue();
        if (g_open != s_sounded && !toGame)
            vcs::playMenuSound(vcs::MenuSound::Toggle);
        else if (cue != vcs::menu::Cue::None && !toGame)
            vcs::playMenuSound(cue == vcs::menu::Cue::Back ? vcs::MenuSound::Back
                               : cue == vcs::menu::Cue::Confirm ? vcs::MenuSound::Confirm : vcs::MenuSound::Move);
        s_sounded = g_open;
        if (g_draining && !anyHeld(readInput()))
            g_draining = false;
        if (g_open || was || request)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_state = vcs::menu::describe();
        }
    }

    void shutdownGlobalMenu()
    {
        present::setMenuFrame(nullptr);
        vcs::menu::shutdown();
        g_open = false;
    }

    bool globalMenuOpen() { return g_open; }
    bool globalMenuBlocksInput() { return g_open || g_draining; }
}
