// The global menu's screens, in the style of the user's Liberty City Stories menu (their choice, 2026-12-23), whose layout
// is GTA VI's: a hub panel over the blurred game, then full pages on a diagonal dusk with slanted tabs, a list whose
// selection is white fading out, and the help on the right. The colours are Vice City Stories': its pause menu's purple,
// pink and cyan, and that menu's own palms behind everything (out of the player's disc, tools/menu_art.py).
//
// Laid out in units of a 1920x1080 picture (u(), ux(), uy()), centred on other shapes. Settings shows the settings registry
// (settings/settings.h), one tab per registry page. The pages of later phases of the plan (issues #49-#52) say so.
#include "menu/screen.h"

#include "platform/platform.h"
#include "render/draw.h"
#include "render/font.h"
#include "settings/settings.h"
#include "ui/theme.h"
#include "ui/ui.h"
#include "ui/widgets.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace menuscreen
{
    using namespace render;
    using core::Rect;
    using core::rgb;

    namespace
    {
        constexpr uint32_t kDusk = 0x3D0A52, kNight = 0x14021F, kGlow = 0xC23A8C, // the ground: top, bottom, top right
                           kPalms = 0x16031F, kPanel = 0x13041C, kBar = 0x10031A, kWhite = 0xFFFFFF, kInk = 0x1D0A28,
                           kPink = 0xFF5FA8, kPinkHi = 0xFF8CC2, kCyan = 0x2BD0D6, kDim = 0xE9D9EE, kMuted = 0xB99CC4,
                           kPillOff = 0x47265A;

        constexpr float kPalmsReach = 4; // tools/menu_art.py, REACH

        enum Page { kHub, kGame, kMap, kBrief, kStats, kSettings, kMods, kTrainer, kQuit, kPageCount };
        constexpr const char *kPageIds[kPageCount] = {"hub", "game", "map", "brief", "stats", "settings", "mods", "trainer", "quit"};

        float g_unit = 1, g_ox = 0, g_oy = 0; // pixels per unit; the layout's left and top edges
        int g_page = kHub;
        int g_hubRow = 0, g_tab = 0, g_row = 0;
        float g_scroll = 0, g_scrollTo = 0; // units
        float g_bar = -1;                   // the selection's y, eased (units; -1: jump there)
        float g_enter = 0;                  // 0..1: the page just came in
        std::string g_dragging;             // the slider the mouse holds
        std::string g_confirm;              // the action that waits for its second press
        std::string g_request;              // takeRequest
        bool g_gamepad = false;
        const char *(*g_keyName)(int) = nullptr;

        float u(float v) { return v * g_unit; }
        float ux(float v) { return g_ox + v * g_unit; }
        float uy(float v) { return g_oy + v * g_unit; }
        Rect box(float x, float y, float w, float h) { return {ux(x), uy(y), u(w), u(h)}; }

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
        const char *tr(const char *pt, const char *en) { return portuguese() ? pt : en; }

        // capitals: ASCII and Latin-1's accents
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

        void text(Font font, float size, Rect r, core::Color color, std::string_view s, ui::Align a = ui::Align::Left)
        {
            ui::label(font, u(size), r, color, s, a);
        }
        float width(Font font, float size, std::string_view s) { return measure(font, u(size), s) / g_unit; } // units

        bool hovered(Rect r) { return ui::mouseOver(r); }
        bool clicked(Rect r) { return hovered(r) && platform::input.pressed[platform::kMouseLeft]; }

        void go(int page)
        {
            g_page = page;
            g_tab = g_row = 0;
            g_scroll = g_scrollTo = 0;
            g_bar = -1;
            g_enter = 0;
            g_confirm.clear();
            g_dragging.clear();
        }

        // What changes with the page or the tab slides in; the titles and tabs over it stay where they are.
        struct Entering
        {
            Entering()
            {
                pushOpacity(g_enter);
                pushOffset(u((1 - g_enter) * -26), 0);
            }
            ~Entering()
            {
                popOffset();
                popOpacity();
            }
            Entering(const Entering &) = delete;
        };

        // ---- the shared look ------------------------------------------------------------------------------------------
        void backdrop(Rect window)
        {
            gradient(window, rgb(kDusk), rgb(kNight));
            // the glow, its middle past the top right corner
            const float s = window.h;
            shadow({window.right() - s * 0.42f, window.y - s * 0.28f, s * 0.9f, s * 0.8f}, rgb(kGlow, 205), s * 0.30f, s * 0.4f);
            if (const ImageEntry &palms = imageInfo(ImageId::MenuBackdrop); palms.valid)
            {
                // as wide as the window, or as tall: always covering it, held to the right edge and the bottom
                const float w = std::max(window.w, window.h * 16.0f / 9.0f), h = w * 9.0f / 16.0f;
                imageShape({window.right() - w, window.bottom() - h, w, h}, ImageId::MenuBackdrop, kPalmsReach * 2, rgb(kPalms, 165));
            }
        }

        void selection(Rect r, float alpha = 1)
        {
            gradient(r, rgb(kWhite, uint8_t(246 * alpha)), rgb(kWhite, uint8_t(112 * alpha)), {}, Gradient::Horizontal);
        }

        void separator(float x, float y, float w) { rect({ux(x), uy(y), u(w), std::max(1.0f, u(1.5f))}, rgb(kWhite, 30)); }

        // the selection glides to the row it belongs to
        float glide(float y)
        {
            if (g_bar < 0)
                g_bar = y;
            ui::animate(g_bar, y, 26.0f);
            return g_bar;
        }

        // a key or button as the footer shows it; returns its width in units
        float keycap(float right, float cy, const char *key, const char *button)
        {
            const char *name = g_gamepad ? button : key;
            const float w = g_gamepad && std::char_traits<char>::length(name) == 1 ? 30.0f : std::max(30.0f, width(kFontDisplay, 17, name) + 14);
            const Rect r = box(right - w, cy - 15, w, 30);
            rect(r, rgb(kWhite, 240), Corners(u(g_gamepad ? 15.0f : 5.0f)));
            text(kFontDisplay, 17, r, rgb(kInk), name, ui::Align::Centre);
            return w;
        }

        struct Prompt
        {
            const char *label, *key, *button;
        };
        // bottom right, the last one at the edge; the index of the one clicked, or -1
        int footer(std::initializer_list<Prompt> prompts)
        {
            float x = 1862;
            int hit = -1;
            for (size_t i = prompts.size(); i-- > 0;)
            {
                const Prompt &p = prompts.begin()[i];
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

        void title(const char *crumb, const char *name)
        {
            if (crumb)
                text(kFontDisplay, 28, box(32, 28, 900, 44), rgb(kDim, 160), crumb);
            text(kFontDisplay, crumb ? 46.0f : 38.0f, box(32, crumb ? 78.0f : 26.0f, 900, crumb ? 64.0f : 56.0f), rgb(kWhite), name);
        }

        // GTA VI's tabs: slanted chips, the one shown white. Returns the tab clicked, or -1.
        int chips(const std::vector<std::string> &names, int active)
        {
            const float y = 90, h = 44, gap = 8, left = 82, pad = 21;
            std::vector<float> w(names.size());
            float total = 0;
            for (size_t i = 0; i < names.size(); ++i)
                total += (w[i] = width(kFontDisplay, 25, names[i]) + pad * 2) + (i ? gap : 0);
            const float room = 1920 - left * 2;
            float x = left;
            if (total > room) // too many: the shown one stays in view
            {
                float at = 0;
                for (int i = 0; i < active; ++i)
                    at += w[size_t(i)] + gap;
                x -= std::clamp(at + w[size_t(active)] * 0.5f - room * 0.5f, 0.0f, total - room);
            }
            keycap(left - 18, y + h * 0.5f, "Q", "LB");
            int hit = -1;
            pushClip(box(left - 8, y - 2, room + 16, h + 4));
            for (size_t i = 0; i < names.size(); ++i)
            {
                const Rect r = box(x, y, w[i], h);
                const float k = u(7);
                const float corners[8] = {r.x + k, r.y, r.right() + k, r.y, r.right() - k, r.bottom(), r.x - k, r.bottom()};
                const bool on = int(i) == active, over = hovered(r);
                if (on)
                    quad(corners, rgb(kWhite, 247));
                else
                {
                    quad(corners, rgb(kWhite, over ? 34 : 12));
                    for (int c = 0; c < 4; ++c)
                        line(corners[c * 2], corners[c * 2 + 1], corners[(c * 2 + 2) % 8], corners[(c * 2 + 3) % 8],
                             std::max(1.0f, u(1.3f)), rgb(kWhite, over ? 140 : 72));
                }
                text(kFontDisplay, 25, r, rgb(on ? kInk : kWhite), names[i], ui::Align::Centre);
                if (clicked(r))
                    hit = int(i);
                x += w[i] + gap;
            }
            popClip();
            keycap(std::min(x + 40, 1920 - 26.0f), y + h * 0.5f, "E", "RB");
            return hit;
        }

        void helpColumn(const std::string &name, const std::string &help)
        {
            text(kFontDisplay, 34, box(1180, 194, 690, 52), rgb(kWhite), upper(name));
            gradient(box(1180, 256, 690, 3), rgb(kPink), rgb(kPink, 0), {}, Gradient::Horizontal);
            ui::paragraph(kFontBody, u(28), box(1180, 280, 690, 520), rgb(kDim), help, 1.32f);
        }

        // ---- the settings -------------------------------------------------------------------------------------------
        std::vector<std::string> settingsTabs() // the registry's pages; Mods has a page of its own
        {
            std::vector<std::string> out;
            for (const std::string &p : settings::pages())
                if (p != "Mods")
                    out.push_back(p);
            return out;
        }

        std::string tabName(const std::string &page)
        {
            static const struct
            {
                const char *en, *pt;
            } names[] = {{"Display", "Tela"},           {"Graphics", "Gráficos"},     {"Audio", "Áudio"},         {"Game", "Jogo"},
                         {"Keyboard", "Teclado"},       {"Gamepad", "Controle"},      {"Keyboard & mouse", "Teclado e mouse"},
                         {"Enhancements", "Melhorias"}, {"Advanced", "Avançado"},     {"Debug", "Depuração"}};
            if (portuguese())
                for (const auto &n : names)
                    if (page == n.en)
                        return upper(n.pt);
            return upper(page);
        }

        std::vector<const settings::Spec *> rowsOf(const std::string &page)
        {
            std::vector<const settings::Spec *> out;
            for (const settings::Spec &s : settings::all())
                if (s.page == page && !s.hidden)
                    out.push_back(&s);
            return out;
        }

        bool locked(const settings::Spec &s) { return s.locked && s.locked(); }
        bool editable(const settings::Spec &s) { return !locked(s) && !settings::overridden(s.key); }
        int shownValue(const settings::Spec &s) { return locked(s) ? s.lockedValue : settings::value(s.key); }

        int choiceIndex(const settings::Spec &s, int value)
        {
            for (size_t i = 0; i < s.choices.size(); ++i)
                if (s.choices[i].value == value)
                    return int(i);
            return -1;
        }

        std::string valueText(const settings::Spec &s)
        {
            const int v = shownValue(s);
            if (s.type == settings::Type::Choice)
            {
                const int i = choiceIndex(s, v);
                return i >= 0 ? s.choices[size_t(i)].label : std::to_string(v);
            }
            if (s.type == settings::Type::Key)
            {
                auto name = [](int key) { return key && g_keyName ? std::string(g_keyName(key)) : std::string(); };
                std::string keys = name(v);
                if (!s.partner.empty()) // the same control's second key
                    if (const std::string second = name(settings::value(s.partner)); !second.empty())
                        keys += (keys.empty() ? "" : "  /  ") + second;
                return keys.empty() ? "-" : keys;
            }
            if (s.format.empty())
                return std::to_string(v);
            char buf[64];
            std::snprintf(buf, sizeof(buf), s.format.c_str(), v);
            return buf;
        }

        void step(const settings::Spec &s, int dir)
        {
            if (!editable(s))
                return;
            const int v = settings::value(s.key);
            if (s.type == settings::Type::Toggle)
                settings::set(s.key, v ? 0 : 1);
            else if (s.type == settings::Type::Choice && !s.choices.empty())
            {
                const int n = int(s.choices.size()), i = std::max(0, choiceIndex(s, v));
                settings::set(s.key, s.choices[size_t((i + dir + n) % n)].value);
            }
            else if (s.type == settings::Type::Integer)
                settings::set(s.key, std::clamp(v + dir * std::max(1, (s.max - s.min) / 40), s.min, s.max));
        }

        void activate(const settings::Spec &s)
        {
            if (s.type != settings::Type::Action)
                return step(s, 1);
            if (s.confirm && g_confirm != s.key)
            {
                g_confirm = s.key;
                return;
            }
            g_confirm.clear();
            if (s.onChange)
                s.onChange(0);
        }

        constexpr float kListX = 32, kListW = 936, kListTop = 196, kListH = 658, kRowH = 82, kHeadH = 66;

        void chevron(float x, float cy, bool right, core::Color color)
        {
            const float s = u(7.5f), d = right ? 1.0f : -1.0f, cx = ux(x), w = std::max(1.5f, u(2.6f));
            line(cx - d * s * 0.5f, cy - s, cx + d * s * 0.5f, cy, w, color);
            line(cx + d * s * 0.5f, cy, cx - d * s * 0.5f, cy + s, w, color);
        }

        void settingRow(const settings::Spec &s, float y, bool selected)
        {
            const Rect r = box(kListX, y, kListW, kRowH);
            const float cy = r.y + r.h * 0.5f, right = kListX + kListW - 18;
            const core::Color ink = rgb(selected ? kInk : kWhite), soft = selected ? rgb(kInk, 165) : rgb(kMuted);
            pushOpacity(editable(s) || s.type == settings::Type::Key ? 1.0f : 0.45f);
            text(kFontBody, 29, box(kListX + 18, y, kListW * 0.58f, kRowH), ink, s.label);
            switch (s.type)
            {
            case settings::Type::Toggle:
            {
                const float target = shownValue(s) ? 1.0f : 0.0f;
                ui::Widget &anim = ui::widget(ui::id(s.key));
                if (anim.fresh)
                    anim.t = target;
                ui::animate(anim.t, target, 20.0f);
                const Rect pill = box(right - 62, y + kRowH * 0.5f - 15, 62, 30);
                rectEx(pill, rgb(target > 0 ? kPink : selected ? 0xB9A9C2 : kPillOff), rgb(target > 0 ? kPink : selected ? 0xB9A9C2 : kPillOff),
                       Corners(pill.h * 0.5f), target > 0 ? rgb(kPinkHi) : selected ? rgb(kInk, 120) : rgb(kWhite, 130), std::max(1.0f, u(1.5f)));
                circle(pill.x + pill.h * 0.5f + (pill.w - pill.h) * anim.t, cy, pill.h * 0.36f, rgb(kWhite));
                text(kFontBody, 27, box(right - 262, y, 182, kRowH), ink, target > 0 ? tr("Sim", "On") : tr("Não", "Off"), ui::Align::Right);
                if (clicked(r))
                    step(s, 1);
                break;
            }
            case settings::Type::Integer:
            {
                const Rect track = box(right - 300, y + kRowH * 0.5f - 4, 200, 8), grab = {track.x - u(14), r.y, track.w + u(28), r.h};
                if (editable(s) && clicked(grab))
                    g_dragging = s.key;
                if (g_dragging == s.key && s.max > s.min)
                {
                    const float t = core::clamp01((platform::input.mouseX - track.x) / track.w);
                    if (const int v = s.min + int(std::lround(t * float(s.max - s.min))); v != settings::value(s.key))
                        settings::set(s.key, v);
                }
                const float t = s.max > s.min ? core::clamp01(float(shownValue(s) - s.min) / float(s.max - s.min)) : 0.0f;
                rect(track, selected ? rgb(kInk, 70) : rgb(kWhite, 50), Corners(track.h * 0.5f));
                rect({track.x, track.y, track.w * t, track.h}, rgb(kPink), Corners(track.h * 0.5f));
                rect({track.x + track.w * t - u(3), cy - u(13), u(6), u(26)}, ink, Corners(u(3)));
                text(kFontBody, 27, box(right - 90, y, 90, kRowH), ink, valueText(s), ui::Align::Right);
                break;
            }
            case settings::Type::Choice:
            {
                chevron(right - 4, cy, true, ink);
                chevron(right - 34, cy, false, ink);
                const std::string count = std::to_string(std::max(0, choiceIndex(s, shownValue(s))) + 1) + " / " + std::to_string(s.choices.size());
                const float cw = width(kFontBody, 27, count);
                text(kFontBody, 27, box(right - 58 - cw, y, cw + 2, kRowH), soft, count);
                text(kFontBody, 27, box(right - 58 - cw - 16 - 400, y, 400, kRowH), ink, valueText(s), ui::Align::Right);
                if (clicked(r))
                    step(s, platform::input.mouseX < ux(right - 19) && platform::input.mouseX > ux(right - 48) ? -1 : 1);
                break;
            }
            case settings::Type::Key: // (binding a key here comes with phase 2)
                text(kFontBody, 27, box(right - 420, y, 420, kRowH), ink, valueText(s), ui::Align::Right);
                break;
            case settings::Type::Action:
                text(kFontDisplay, 24, box(right - 420, y, 420, kRowH), selected ? ink : rgb(kPinkHi),
                     upper(g_confirm == s.key ? tr("Tem certeza?", "Are you sure?") : !s.button.empty() ? s.button : tr("Aplicar", "Apply")),
                     ui::Align::Right);
                if (clicked(r))
                    activate(s);
                break;
            }
            popOpacity();
        }

        void settingsList(const std::string &page, const Nav &nav)
        {
            const Entering entering;
            const std::vector<const settings::Spec *> rows = rowsOf(page);
            const int n = int(rows.size());
            if (n == 0)
            {
                text(kFontBody, 28, box(kListX, kListTop, 900, kRowH), rgb(kDim), tr("Nada por aqui.", "Nothing here."));
                return;
            }
            // each row's place, a heading before each section's first
            std::vector<float> at(rows.size());
            float y = 0;
            for (size_t i = 0; i < rows.size(); ++i)
            {
                if (!rows[i]->section.empty() && (i == 0 || rows[i]->section != rows[i - 1]->section))
                    y += kHeadH + (i ? 10 : 0);
                at[i] = y;
                y += kRowH;
            }
            const float most = std::max(0.0f, y - kListH);

            g_row = std::clamp(g_row, 0, n - 1);
            const int before = g_row;
            if (nav.up)
                g_row = g_row > 0 ? g_row - 1 : n - 1;
            if (nav.down)
                g_row = g_row < n - 1 ? g_row + 1 : 0;
            if (g_row != before)
            {
                g_confirm.clear();
                const bool heads = g_row == 0 || rows[size_t(g_row)]->section != rows[size_t(g_row) - 1]->section;
                g_scrollTo = std::clamp(g_scrollTo, at[size_t(g_row)] + kRowH - kListH, at[size_t(g_row)] - (heads ? kHeadH : 0));
            }
            if (nav.left)
                step(*rows[size_t(g_row)], -1);
            if (nav.right)
                step(*rows[size_t(g_row)], 1);
            if (nav.accept)
                activate(*rows[size_t(g_row)]);

            const Rect view = box(kListX, kListTop, kListW, kListH);
            if (hovered(view) && platform::input.wheel != 0)
                g_scrollTo -= platform::input.wheel * kRowH * 1.5f;
            g_scrollTo = std::clamp(g_scrollTo, 0.0f, most);
            ui::animate(g_scroll, g_scrollTo, 20.0f);

            pushClip(view);
            if (platform::input.mouseMoved && hovered(view) && g_dragging.empty())
                for (int i = 0; i < n; ++i)
                    if (hovered(box(kListX, kListTop + at[size_t(i)] - g_scroll, kListW, kRowH)))
                        g_row = i;
            selection(box(kListX, kListTop + glide(at[size_t(g_row)]) - g_scroll, kListW, kRowH));
            for (int i = 0; i < n; ++i)
            {
                const settings::Spec &s = *rows[size_t(i)];
                const float ry = kListTop + at[size_t(i)] - g_scroll;
                if (!s.section.empty() && (i == 0 || s.section != rows[size_t(i) - 1]->section) && ry > kListTop - 8 && ry - kHeadH < kListTop + kListH)
                    text(kFontDisplay, 31, box(kListX, ry - kHeadH, kListW, kHeadH - 6), rgb(kWhite), upper(s.section));
                if (ry + kRowH <= kListTop || ry >= kListTop + kListH)
                    continue;
                settingRow(s, ry, i == g_row);
                if (i != g_row)
                    separator(kListX, ry + kRowH - 1, kListW);
            }
            popClip();

            rect(box(982, kListTop, 3, kListH), rgb(kWhite, 38));
            if (most > 0)
                rect(box(980, kListTop + (kListH - kListH * kListH / y) * g_scroll / most, 7, kListH * kListH / y), rgb(kPink), Corners(u(3.5f)));
            const std::string total = "  /  " + std::to_string(n), cur = std::to_string(g_row + 1);
            text(kFontBody, 27, box(kListX, 874, 80, 44), rgb(kWhite), cur);
            text(kFontBody, 27, box(kListX + width(kFontBody, 27, cur), 874, 200, 44), rgb(kMuted), total);

            const settings::Spec &s = *rows[size_t(g_row)];
            std::string help = s.help;
            if (locked(s) && !s.lockedNote.empty())
                help += (help.empty() ? "" : " ") + s.lockedNote;
            if (settings::changedSinceStart(s.key) && s.apply == settings::Apply::Restart)
                help += tr(" Vale depois de reiniciar o jogo.", " Applies after the game restarts.");
            helpColumn(s.label, help);
        }

        // ---- the hub --------------------------------------------------------------------------------------------------
        void mapGlyph(float cx, float cy, float size, core::Color color) // a folded map
        {
            const float w = size * 0.92f / 3, h = size * 0.8f, lift = h * 0.14f, gap = size * 0.05f;
            for (int i = 0; i < 3; ++i)
            {
                const float a = cx + (float(i) - 1.5f) * w + (i ? gap : 0), b = cx + (float(i) - 0.5f) * w;
                const float l = i == 1 ? 0 : lift, r = i == 1 ? lift : 0, top = cy - h * 0.5f, bottom = cy + h * 0.5f - lift;
                const float c[8] = {a, top + l, b, top + r, b, bottom + r, a, bottom + l};
                quad(c, color);
            }
        }

        struct HubItem
        {
            int page;
            const char *name;
            char32_t icon; // 0: the map
        };

        void panel(Rect window)
        {
            rect({window.x, window.y, ux(544) - window.x, window.h}, rgb(kPanel, 232));
            rect({ux(544), window.y, std::max(1.0f, u(1.5f)), window.h}, rgb(kWhite, 20));
        }

        // rows in the hub's panel; true: the selected one was chosen
        bool panelRows(int count, int &row, float pitch, const Nav &nav)
        {
            if (nav.up)
                row = (row + count - 1) % count;
            if (nav.down)
                row = (row + 1) % count;
            bool chosen = nav.accept || nav.right;
            for (int i = 0; i < count; ++i)
            {
                const Rect r = box(32, 216 + float(i) * pitch, 478, kRowH);
                if (platform::input.mouseMoved && hovered(r))
                    row = i;
                if (clicked(r))
                {
                    row = i;
                    chosen = true;
                }
            }
            selection(box(32, glide(216 + float(row) * pitch), 478, kRowH));
            return chosen;
        }

        bool hub(Rect window, const Nav &nav) // false: back to the game
        {
            const HubItem items[] = {{kMap, tr("Mapa", "Map"), 0},
                                     {kGame, tr("Jogo", "Game"), theme::icon::kSave},
                                     {kSettings, tr("Configurações", "Settings"), theme::icon::kSettings},
                                     {kMods, "Mods", theme::icon::kMod},
                                     {kTrainer, "Trainer", theme::icon::kCrossedTools},
                                     {kQuit, tr("Sair do jogo", "Quit game"), theme::icon::kClose}};
            panel(window);
            if (const ImageEntry &logo = imageInfo(ImageId::GameLogo); logo.valid)
                image(box(32, 34, 158 * logo.aspect, 158), ImageId::GameLogo);
            const bool chosen = panelRows(int(std::size(items)), g_hubRow, 93, nav);
            for (int i = 0; i < int(std::size(items)); ++i)
            {
                const float y = 216 + float(i) * 93, cy = uy(y + kRowH * 0.5f);
                const core::Color ink = rgb(i == g_hubRow ? kInk : kWhite);
                if (items[i].icon)
                    drawIcon(kFontIcons, u(32), ux(64), cy, ink, items[i].icon);
                else
                    mapGlyph(ux(64), cy, u(31), ink);
                text(kFontBody, 30, box(94, y, 400, kRowH), ink, items[i].name);
            }
            const int hit = footer({{tr("SELECIONAR", "SELECT"), "ENTER", "A"}, {tr("CONTINUAR", "RESUME"), "ESC", "B"}});
            if (chosen || hit == 0)
            {
                // the pages of phases 3 to 5: the game's own until then
                const int page = items[g_hubRow].page;
                if (page == kMap || page == kGame)
                {
                    g_request = page == kMap ? "tab:Map_t" : "tab:Game_t";
                    return false;
                }
                go(page);
            }
            return !nav.back && hit != 1;
        }

        void soon(const char *what)
        {
            const Entering entering;
            text(kFontBody, 29, box(kListX, kListTop, 1100, kRowH), rgb(kDim), what);
        }

        void gamePanel(Rect window, const Nav &nav)
        {
            panel(window);
            title(nullptr, tr("JOGO", "GAME"));
            const Entering entering;
            const char *items[] = {tr("Salvar jogo", "Save game"), tr("Carregar um jogo", "Load a game"), tr("Iniciar um novo jogo", "Start a new game")};
            panelRows(3, g_row, kRowH, nav);
            for (int i = 0; i < 3; ++i)
            {
                const float y = 216 + float(i) * kRowH;
                text(kFontBody, 30, box(50, y, 440, kRowH), rgb(i == g_row ? kInk : kWhite, 150), items[i]);
                if (i != g_row)
                    separator(32, y + kRowH - 1, 478);
            }
            ui::paragraph(kFontBody, u(24), box(32, 940, 478, 90), rgb(kMuted), tr("Entram na fase 3 do menu.", "They come with the menu's phase 3."), 1.3f);
        }

        // the bar over Map, Brief and Stats
        void mapBar(Rect window, const Nav &nav)
        {
            rect({window.x, window.y, window.w, uy(116) - window.y}, rgb(kBar, 225));
            const char *names[] = {tr("MAPA", "MAP"), tr("RESUMO", "BRIEF"), tr("PROGRESSO", "PROGRESS")};
            float w[3], total = 0;
            for (int i = 0; i < 3; ++i)
                total += (w[i] = width(kFontDisplay, 36, names[i])) + (i ? 46 : 0);
            float x = 960 - total * 0.5f;
            keycap(x - 38, 60, "Q", "LB");
            for (int i = 0; i < 3; ++i)
            {
                const bool on = g_page == kMap + i;
                const Rect r = box(x - 12, 24, w[i] + 24, 72);
                text(kFontDisplay, 36, r, rgb(on ? kPink : hovered(r) ? kPinkHi : kWhite), names[i], ui::Align::Centre);
                if (on)
                    rect(box(x + w[i] * 0.12f, 88, w[i] * 0.76f, 3), rgb(kPink));
                if (clicked(r) && !on)
                    go(kMap + i);
                x += w[i] + 46;
            }
            keycap(x + 22, 60, "E", "RB");
            if (nav.previous || nav.next)
                go(kMap + (g_page - kMap + (nav.next ? 1 : 2)) % 3);
        }
    }

    void reset(const std::string &page)
    {
        settings::refresh();
        const size_t colon = page.find(':');
        const std::string id = page.substr(0, colon);
        go(kHub);
        g_hubRow = 0;
        for (int i = 0; i < kPageCount; ++i)
            if (id == kPageIds[i])
                go(i);
        if (colon != std::string::npos)
        {
            const std::vector<std::string> names = settingsTabs();
            for (size_t i = 0; i < names.size(); ++i)
                if (names[i] == page.substr(colon + 1))
                    g_tab = int(i);
        }
    }

    std::string takeRequest() { return std::exchange(g_request, {}); }

    float blur() { return g_page == kHub || g_page == kGame || g_page == kQuit ? 1.0f : 0.0f; }

    bool draw(Rect window, const Nav &nav)
    {
        g_unit = std::min(window.w / 1920.0f, window.h / 1080.0f);
        g_ox = (window.w - 1920.0f * g_unit) * 0.5f;
        g_oy = (window.h - 1080.0f * g_unit) * 0.5f;
        g_gamepad = nav.gamepad;
        g_keyName = nav.keyName;
        if (!platform::input.down[platform::kMouseLeft])
            g_dragging.clear();
        ui::animate(g_enter, 1.0f, 14.0f);

        if (g_page == kHub)
            return hub(window, nav);

        Nav keys = nav;
        const int shown = g_page;
        const bool overGame = blur() > 0;
        if (!overGame)
            backdrop(window);
        switch (g_page)
        {
        case kSettings:
        {
            const std::vector<std::string> names = settingsTabs();
            if (names.empty())
                break;
            const int n = int(names.size());
            g_tab = std::clamp(g_tab, 0, n - 1);
            int to = nav.previous || nav.next ? (g_tab + (nav.next ? 1 : n - 1)) % n : -1;
            title(nullptr, tr("CONFIGURAÇÕES", "SETTINGS"));
            std::vector<std::string> shownNames;
            for (const std::string &p : names)
                shownNames.push_back(tabName(p));
            if (const int hit = chips(shownNames, g_tab); hit >= 0)
                to = hit;
            if (to >= 0 && to != g_tab)
            {
                go(kSettings);
                g_tab = to;
                keys = {};
            }
            settingsList(names[size_t(g_tab)], keys);
            break;
        }
        case kMods:
            title(nullptr, "MODS");
            settingsList("Mods", keys);
            break;
        case kTrainer:
            title(nullptr, "TRAINER");
            soon(tr("O trainer entra na fase 2 do menu. Por enquanto, F5.", "The trainer comes with the menu's phase 2. For now, F5."));
            break;
        case kMap:
        case kBrief:
        case kStats:
            mapBar(window, nav);
            soon(shown == kMap ? tr("O mapa entra na fase 5 do menu.", "The map comes with the menu's phase 5.")
                               : tr("Esta página entra na fase 4 do menu.", "This page comes with the menu's phase 4."));
            break;
        case kGame: gamePanel(window, nav); break;
        case kQuit:
            panel(window);
            title(nullptr, tr("SAIR DO JOGO", "QUIT GAME"));
            ui::paragraph(kFontBody, u(28), box(32, 216, 478, 300), rgb(kDim),
                          tr("Entra na fase 3 do menu. Por enquanto, feche a janela.", "It comes with the menu's phase 3. For now, close the window."), 1.32f);
            break;
        default: break;
        }
        const int hit = footer({{tr("VOLTAR", "BACK"), "ESC", "B"}});
        if (g_page == shown && (nav.back || hit == 0))
            go(kHub);
        return true;
    }

    std::string describe()
    {
        std::string out = std::string("page=") + kPageIds[g_page];
        if (g_page == kHub)
            return out + " row=" + std::to_string(g_hubRow);
        const std::vector<std::string> names = settingsTabs();
        const std::string page = g_page == kMods ? "Mods" : g_page == kSettings && g_tab < int(names.size()) ? names[size_t(g_tab)] : "";
        if (!page.empty())
        {
            const auto rows = rowsOf(page);
            out += " tab=\"" + page + "\" rows=" + std::to_string(rows.size()) + " row=" + std::to_string(g_row);
            if (g_row < int(rows.size()))
                out += " key=" + rows[size_t(g_row)]->key + " value=" + std::to_string(settings::value(rows[size_t(g_row)]->key));
        }
        return out;
    }
}
