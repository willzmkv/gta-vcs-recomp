// The kit's host side: what the launcher's UI code expects from its platform layer, given by the game, and its draw list
// handed out as a KitFrame.
#include "menu/menu.h"

#include "core/math.h"
#include "menu/screen.h"
#include "model/sound.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/font.h"
#include "ui/ui.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

// the parts of the launcher's platform layer its UI code uses
namespace platform
{
    Input input;
    Window window;
    void setCursor(Cursor) {}
}

namespace sound
{
    void play(Sfx) {} // the game's own menu sounds come with the shell (phase 2)
}

namespace vcs::menu
{
    namespace
    {
        using render::Instance;
        static_assert(sizeof(Instance) == sizeof(KitInstance) && offsetof(Instance, clip) == offsetof(KitInstance, clip) &&
                      offsetof(Instance, color0) == offsetof(KitInstance, color0) &&
                      offsetof(Instance, kind) == offsetof(KitInstance, kind) &&
                      offsetof(Instance, params) == offsetof(KitInstance, params));

        bool g_ready = false, g_open = false;
        double g_last = 0;
        KitFrame g_frame;
        uint64_t g_glyphVersion = 0;
        Input g_previous;

        // a held direction: at once, then after 0.4 s every 0.09 s
        struct Repeat
        {
            double next = 0;
            bool held = false;
            bool step(bool down, double now, bool repeats)
            {
                if (!down)
                {
                    held = false;
                    return false;
                }
                if (!held)
                {
                    held = true;
                    next = now + 0.4;
                    return true;
                }
                if (!repeats || now < next)
                    return false;
                next = now + 0.09;
                return true;
            }
        };
        Repeat g_up, g_down, g_left, g_right, g_accept, g_back, g_prev, g_next, g_clear, g_reset;

        // what is held now is not a press in the menu
        void ignoreHeld()
        {
            for (Repeat *r : {&g_up, &g_down, &g_left, &g_right, &g_accept, &g_back, &g_prev, &g_next, &g_clear, &g_reset})
                *r = {1e30, true};
        }
    }

    bool init(const Assets &assets, std::string &error)
    {
        if (g_ready)
            return true;
        auto utf8 = [](const std::filesystem::path &p) {
            const std::u8string s = p.u8string();
            return std::string(s.begin(), s.end());
        };
        if (!render::fontsInit(error, {utf8(assets.fonts / "inter" / "Inter-Regular.ttf"), utf8(assets.fonts / "inter" / "Inter-SemiBold.ttf"),
                                       utf8(assets.fonts / "oswald" / "Oswald-SemiBold.ttf")}))
            return false;
        if (!render::imagesInit(assets.launcher, assets.palms))
            error = "no pictures in " + utf8(assets.launcher); // the menu works without them
        g_ready = true;
        return true;
    }

    void shutdown()
    {
        if (g_ready)
            render::fontsShutdown();
        g_ready = g_open = false;
        g_frame = {};
    }

    void open(const std::string &page)
    {
        if (!g_ready)
            return;
        menuscreen::reset(page);
        g_open = true;
        g_last = 0;
        ignoreHeld(); // Escape, Start
    }

    void close() { g_open = false; }
    bool isOpen() { return g_open; }
    bool capturing() { return g_open && menuscreen::capturing(); }
    bool busy() { return g_open && menuscreen::busy(); }
    void setLists(const Lists &lists) { menuscreen::setLists(lists); }
    bool portuguese() { return menuscreen::portuguese(); }
    std::string listText() { return menuscreen::listText(); }
    std::string takeRequest() { return menuscreen::takeRequest(); }
    std::string describe() { return g_open ? menuscreen::describe() : "closed"; }

    const KitFrame *frame(int width, int height, double now, const Input &in)
    {
        if (!g_ready || !g_open || width <= 0 || height <= 0)
            return nullptr;
        const float dt = g_last > 0 ? float(std::clamp(now - g_last, 0.0, 0.1)) : 0.0f;
        g_last = now;

        platform::Window &w = platform::window;
        w.width = width;
        w.height = height;
        const float scale = float(height) / 720.0f; // the launcher's logical units, by the window's height
        if (scale != ui::state.scale)
            render::fontsClearCache();
        w.dpiScale = ui::state.scale = scale;

        platform::Input &p = platform::input;
        const float mx = in.mouseInside ? in.mouseX : -1e6f, my = in.mouseInside ? in.mouseY : -1e6f;
        p.mouseMoved = mx != p.mouseX || my != p.mouseY;
        p.mouseX = mx;
        p.mouseY = my;
        p.mouseInside = in.mouseInside;
        for (int b = 0; b < 3; ++b)
        {
            p.pressed[b] = in.mouseDown[b] && !g_previous.mouseDown[b];
            p.released[b] = !in.mouseDown[b] && g_previous.mouseDown[b];
            p.down[b] = in.mouseDown[b];
        }
        p.wheel = in.wheel;
        g_previous = in;

        menuscreen::Nav nav;
        nav.up = g_up.step(in.up, now, true);
        nav.down = g_down.step(in.down, now, true);
        nav.left = g_left.step(in.left, now, true);
        nav.right = g_right.step(in.right, now, true);
        nav.accept = g_accept.step(in.accept, now, false);
        nav.back = g_back.step(in.back, now, false);
        nav.previous = g_prev.step(in.previous, now, false);
        nav.next = g_next.step(in.next, now, false);
        nav.clear = g_clear.step(in.clear, now, false);
        nav.reset = g_reset.step(in.reset, now, false);
        nav.pressedKey = in.pressedKey;
        nav.anyHeld = in.anyHeld;
        nav.gamepad = in.gamepad;
        nav.keyName = in.keyName;

        render::fontsBeginFrame();
        render::beginFrame(float(width), float(height));
        ui::beginFrame(dt, now);
        const bool bound = menuscreen::capturing();
        const bool stay = menuscreen::draw({0, 0, float(width), float(height)}, nav);
        if (bound && !menuscreen::capturing())
            ignoreHeld(); // the key just bound
        ui::endFrame();
        render::endFrame();
        if (!stay)
            g_open = false;

        render::GlyphAtlas &a = render::atlas;
        if (a.dirtyX0 < a.dirtyX1 && a.dirtyY0 < a.dirtyY1)
        {
            ++g_glyphVersion;
            a.dirtyX0 = a.dirtyY0 = a.size;
            a.dirtyX1 = a.dirtyY1 = 0;
        }
        g_frame.instances = reinterpret_cast<const KitInstance *>(render::draw.instances.data());
        g_frame.count = render::draw.instances.size();
        g_frame.blur = menuscreen::blur();
        g_frame.width = float(width);
        g_frame.height = float(height);
        g_frame.glyphs = a.pixels.data();
        g_frame.glyphSize = a.size;
        g_frame.glyphGeneration = a.generation;
        g_frame.glyphVersion = g_glyphVersion;
        g_frame.images = render::imageAtlas.pixels.data();
        g_frame.imageWidth = render::imageAtlas.width;
        g_frame.imageHeight = render::imageAtlas.height;
        g_frame.imageGeneration = render::imageAtlas.generation;
        return stay ? &g_frame : nullptr;
    }
}
