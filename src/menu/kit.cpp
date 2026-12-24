// The kit's host side: what the launcher's UI code expects from its platform layer, given by the game, and its draw list
// handed out as a KitFrame.
#include "menu/menu.h"

#include "core/math.h"
#include "menu/map_picture.h"
#include "menu/screen.h"
#include "model/sound.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/font.h"
#include "ui/ui.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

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

        // The menu comes in and goes, and its full pages come in over the hub and go, by time. What goes is the last frame
        // laid out, drawn again fading: its pages read the game, which goes on (or loads something else) meanwhile.
        constexpr float kIn = 0.34f, kOut = 0.22f, kPage = 0.20f; // seconds
        float g_shown = 0;                       // 0..1, in time; open or closing
        std::vector<Instance> g_kept, g_mixed;   // the last frame laid out; the one mixed from two
        float g_keptShown = 1;                   // g_shown it was laid out at
        bool g_keptOverGame = false;
        uint32_t g_keptGlyphs = 0;               // the atlas its glyphs are in
        std::vector<Instance> g_leaving;         // the page before, while the change between the hub and a full page lasts
        float g_change = 1;                      // 0..1 of that change
        uint32_t g_leavingGlyphs = 0;

        // copies fading and, over the hub, its panel sliding
        void append(std::vector<Instance> &out, const std::vector<Instance> &in, float opacity, float slide)
        {
            const float edge = menuscreen::panelRight();
            for (Instance i : in)
            {
                for (auto *c : {&i.color0, &i.color1, &i.border})
                    *c = core::fade(*c, opacity);
                if (slide != 0 && i.rect[0] < edge)
                {
                    i.rect[0] += slide;
                    i.rect[2] += slide;
                    if (i.kind == uint32_t(render::kLine) || i.kind == uint32_t(render::kQuad)) // corners in uv, radii
                    {
                        i.uv[0] += slide;
                        i.uv[2] += slide;
                        i.radii[0] += slide;
                        i.radii[2] += slide;
                    }
                }
                out.push_back(i);
            }
        }

        void give(const std::vector<Instance> &instances, float blur)
        {
            g_frame.instances = reinterpret_cast<const KitInstance *>(instances.data());
            g_frame.count = instances.size();
            g_frame.blur = blur;
        }

        const KitFrame *leave(float dt) // the menu closing
        {
            g_shown = std::max(0.0f, g_shown - dt / kOut);
            if (g_shown <= 0 || g_keptGlyphs != render::atlas.generation)
            {
                g_shown = 0;
                return nullptr;
            }
            const float now = menuscreen::ease(g_shown), was = menuscreen::ease(g_keptShown);
            g_mixed.clear();
            append(g_mixed, g_kept, was > 0 ? std::min(1.0f, now / was) : 0,
                   g_keptOverGame ? menuscreen::panelSlide(g_shown) - menuscreen::panelSlide(g_keptShown) : 0);
            give(g_mixed, g_keptOverGame ? now : 0);
            return &g_frame;
        }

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
        Repeat g_up, g_down, g_left, g_right, g_accept, g_back, g_prev, g_next, g_clear, g_reset, g_panel;

        // what is held now is not a press in the menu
        void ignoreHeld()
        {
            for (Repeat *r : {&g_up, &g_down, &g_left, &g_right, &g_accept, &g_back, &g_prev, &g_next, &g_clear, &g_reset, &g_panel})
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
        if (!render::imagesInit(assets.launcher, assets.palms, assets.mapIcons))
            error = "no pictures in " + utf8(assets.launcher); // the menu works without them
        mappicture::start(assets.map);
        g_ready = true;
        return true;
    }

    void shutdown()
    {
        if (g_ready)
            render::fontsShutdown();
        mappicture::stop();
        g_ready = g_open = false;
        g_frame = {};
    }

    void open(const std::string &page)
    {
        if (!g_ready)
            return;
        menuscreen::reset(page);
        g_open = true; // (still going: it comes back from where it is)
        g_leaving.clear();
        g_change = 1;
        g_last = 0;
        ignoreHeld(); // Escape, Start
    }

    void close() { g_open = false; }
    void hide()
    {
        g_open = false;
        g_shown = 0;
    }
    bool isOpen() { return g_open; }
    bool visible() { return g_ready && (g_open || g_shown > 0); }
    bool capturing() { return g_open && menuscreen::capturing(); }
    bool busy() { return g_open && menuscreen::busy(); }
    void setLists(const Lists &lists) { menuscreen::setLists(lists); }
    std::string textReport(const std::vector<ListRow> &rows, const std::vector<std::string> &words) { return menuscreen::textReport(rows, words); }
    std::string listText() { return menuscreen::listText(); }
    std::string takeRequest() { return menuscreen::takeRequest(); }
    Cue takeCue() { return menuscreen::takeCue(); }
    std::string describe() { return g_open ? menuscreen::describe() : "closed"; }

    const KitFrame *frame(int width, int height, double now, const Input &in)
    {
        if (!visible() || width <= 0 || height <= 0)
            return nullptr;
        const float dt = g_last > 0 ? float(std::clamp(now - g_last, 0.0, 0.1)) : 0.0f;
        g_last = now;
        const float step = std::min(dt, 1.0f / 30.0f); // a long frame (the first opening's) does not eat the way in
        if (!g_open)
            return leave(step);
        g_shown = std::min(1.0f, g_shown + step / kIn);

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
        nav.panel = g_panel.step(in.panel, now, false);
        nav.panX = in.panX;
        nav.panY = in.panY;
        nav.zoom = in.zoom;
        nav.stick = in.stick;
        nav.pressedKey = in.pressedKey;
        nav.anyHeld = in.anyHeld;
        nav.gamepad = in.gamepad;
        nav.keyName = in.keyName;

        render::fontsBeginFrame();
        render::beginFrame(float(width), float(height));
        ui::beginFrame(dt, now);
        const bool bound = menuscreen::capturing();
        const bool wasOverGame = menuscreen::overGame();
        const bool stay = menuscreen::draw({0, 0, float(width), float(height)}, nav, g_shown);
        if (bound && !menuscreen::capturing())
            ignoreHeld(); // the key just bound
        ui::endFrame();
        render::endFrame();
        if (!stay) // (that frame may be half drawn)
        {
            g_open = false;
            return leave(step);
        }

        render::GlyphAtlas &a = render::atlas;
        if (a.dirtyX0 < a.dirtyX1 && a.dirtyY0 < a.dirtyY1)
        {
            ++g_glyphVersion;
            const int part[4] = {std::max(a.dirtyX0, 0), std::max(a.dirtyY0, 0), std::min(a.dirtyX1, a.size), std::min(a.dirtyY1, a.size)};
            std::copy(std::begin(part), std::end(part), g_frame.glyphDirty);
            a.dirtyX0 = a.dirtyY0 = a.size;
            a.dirtyX1 = a.dirtyY1 = 0;
        }
        // the hub and a full page: the page is on top, and it is the one that fades
        const bool overGame = menuscreen::overGame();
        const std::vector<Instance> &laidOut = render::draw.instances;
        const uint32_t glyphs = a.generation;
        if (g_change < 1 && g_leavingGlyphs == glyphs)
        {
            g_change = std::min(1.0f, g_change + step / kPage);
            const float t = menuscreen::ease(g_change);
            g_mixed.clear();
            append(g_mixed, wasOverGame ? laidOut : g_leaving, 1, 0);
            append(g_mixed, wasOverGame ? g_leaving : laidOut, wasOverGame ? 1 - t : t, 0);
            give(g_mixed, menuscreen::ease(g_shown));
        }
        else
            give(laidOut, wasOverGame ? menuscreen::ease(g_shown) : 0);
        g_kept = laidOut;
        g_keptShown = g_shown;
        g_keptOverGame = wasOverGame;
        g_keptGlyphs = glyphs;
        if (overGame != wasOverGame) // the next frame is the other page's
        {
            g_leaving = laidOut;
            g_leavingGlyphs = glyphs;
            g_change = 0;
        }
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
        mappicture::give(g_frame);
        return &g_frame;
    }
}
