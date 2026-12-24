// See look.h.
#include "menu/look.h"

#include <algorithm>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#endif

namespace menuscreen
{
    float g_unit = 1, g_ox = 0, g_oy = 0;
    bool g_gamepad = false;

    bool portuguese()
    {
        static const bool pt = [] {
            if (const char *e = std::getenv("VCS_MENU_LANG"); e && *e)
                return e[0] == 'p' || e[0] == 'P';
#ifdef _WIN32
            return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE;
#else
            const char *lang = std::getenv("LANG");
            return lang && lang[0] == 'p' && lang[1] == 't';
#endif
        }();
        return pt;
    }

    std::string upper(std::string s)
    {
        for (size_t i = 0; i < s.size(); ++i)
        {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c >= 'a' && c <= 'z')
                s[i] = char(c - 32);
            else if (c == 0xC3 && i + 1 < s.size())
            {
                const unsigned char d = static_cast<unsigned char>(s[++i]);
                if (d >= 0xA0 && d <= 0xBE && d != 0xB7)
                    s[i] = char(d - 0x20);
            }
        }
        return s;
    }

    void text(Font font, float size, Rect r, core::Color color, std::string_view s, ui::Align a)
    {
        ui::label(font, u(size), r, color, s, a);
    }
    float width(Font font, float size, std::string_view s) { return measure(font, u(size), s) / g_unit; }


    void selection(Rect r, float alpha)
    {
        gradient(r, rgb(kWhite, uint8_t(246 * alpha)), rgb(kWhite, uint8_t(112 * alpha)), {}, Gradient::Horizontal);
    }

    float keycap(float right, float cy, const char *key, const char *button)
    {
        const char *name = g_gamepad ? button : key;
        const float w = g_gamepad && std::char_traits<char>::length(name) == 1 ? 30.0f : std::max(30.0f, width(kFontDisplay, 17, name) + 14);
        const Rect r = box(right - w, cy - 15, w, 30);
        rect(r, rgb(kWhite, 240), Corners(u(g_gamepad ? 15.0f : 5.0f)));
        text(kFontDisplay, 17, r, rgb(kInk), name, ui::Align::Centre);
        return w;
    }

    int footer(const std::vector<Prompt> &prompts)
    {
        float x = 1862;
        int hit = -1;
        for (size_t i = prompts.size(); i-- > 0;)
        {
            const Prompt &p = prompts[i];
            const float end = x;
            x -= keycap(x, 1036, p.key, p.button) + 14;
            const float w = width(kFontDisplay, 25, p.label);
            const Rect all = box(x - w, 1012, end - x + w, 48);
            text(kFontDisplay, 25, box(x - w, 1012, w + 4, 48), rgb(hovered(all) ? kPinkHi : kWhite), p.label);
            if (clicked(all))
                hit = int(i);
            x -= w + 34;
        }
        return hit;
    }
}
