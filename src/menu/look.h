// What the menu's pages share (screen.cpp, map_page.cpp): the colours, the layout's units, the texts and the footer.
#pragma once

#include "core/math.h"
#include "menu/language.h"
#include "menu/menu.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/font.h"
#include "ui/ui.h"
#include "ui/widgets.h"

#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace menuscreen
{
    using namespace render;
    using core::Rect;
    using core::rgb;

    constexpr uint32_t kDusk = 0x3D0A52, kNight = 0x14021F, kGlow = 0xC23A8C, // the ground: top, bottom, top right
                       kPalms = 0x16031F, kPanel = 0x13041C, kBar = 0x10031A, kWhite = 0xFFFFFF, kInk = 0x1D0A28,
                       kPink = 0xFF5FA8, kPinkHi = 0xFF8CC2, kCyan = 0x2BD0D6, kDim = 0xE9D9EE, kMuted = 0xB99CC4,
                       kPillOff = 0x47265A;


    extern float g_unit, g_ox, g_oy; // pixels per unit; the layout's left and top edges
    extern bool g_gamepad;           // whose buttons the footer names

    inline float u(float v) { return v * g_unit; }
    inline float ux(float v) { return g_ox + v * g_unit; }
    inline float uy(float v) { return g_oy + v * g_unit; }
    inline Rect box(float x, float y, float w, float h) { return {ux(x), uy(y), u(w), u(h)}; }

    // what slides moves by whole pixels: a glyph is drawn anew for every quarter of one
    inline float whole(float pixels) { return std::round(pixels); }

    using vcs::menu::local;
    using vcs::menu::tr;
    std::string upper(std::string s); // capitals: ASCII and Latin-1's accents

    void text(Font font, float size, Rect r, core::Color color, std::string_view s, ui::Align a = ui::Align::Left);
    float width(Font font, float size, std::string_view s); // units

    inline bool hovered(Rect r) { return ui::mouseOver(r); }
    inline bool clicked(Rect r) { return hovered(r) && platform::input.pressed[platform::kMouseLeft]; }
    inline bool rightClicked(Rect r) { return hovered(r) && platform::input.pressed[platform::kMouseRight]; }

    void cue(vcs::menu::Cue what); // the game's menu sound for it (menu.h)

    void selection(Rect r, float alpha = 1); // the row chosen: white fading out

    // a key or button as the footer shows it; returns its width in units
    float keycap(float right, float cy, const char *key, const char *button);
    struct Prompt
    {
        const char *label, *key, *button;
    };
    // bottom right, the last one at the edge; the index of the one clicked, or -1
    int footer(const std::vector<Prompt> &prompts);
}
