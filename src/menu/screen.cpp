// The global menu's screens, in the style of the user's Liberty City Stories menu (their choice, 2026-12-23), whose layout
// is GTA VI's: a hub panel over the blurred game, then full pages on a diagonal dusk with slanted tabs, a list whose
// selection is white fading out, and the help on the right. The colours are Vice City Stories': its pause menu's purple,
// pink and cyan, and that menu's own palms behind everything (out of the player's disc, tools/menu_art.py).
//
// Laid out in units of a 1920x1080 picture (u(), ux(), uy()), centred on other shapes. Settings shows the settings registry
// (settings/settings.h), one tab per registry page. The pages of later phases of the plan (issues #50-#52) say so. The
// trainer and the mods' own settings are lists the game gives (list.h).
#include "menu/screen.h"

#include "platform/platform.h"
#include "render/draw.h"
#include "render/font.h"
#include "settings/keybind.h"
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
    using vcs::menu::ListRow;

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
        double g_confirmUntil = 0;
        std::string g_capture;              // the key being bound: its setting, or "#row" of a list; empty: none
        bool g_captureArmed = false;
        std::string g_refusal;              // why the last key was not bound
        int g_slot = 0;                     // the key shown second in its row
        bool g_revealRow = false;           // the list scrolls to its row at once
        vcs::menu::Lists g_lists;

        vcs::menu::ListSource *source() // of the page shown; null: not a list of the game's
        {
            return g_page == kTrainer ? g_lists.trainer : g_page == kGame ? g_lists.game : g_page == kQuit ? g_lists.quit
                   : g_page == kBrief ? g_lists.brief : g_page == kStats ? g_lists.stats
                   : g_page == kMods && g_tab ? g_lists.modSettings : nullptr;
        }
        std::string g_request;              // takeRequest
        bool g_gamepad = false;
        const char *(*g_keyName)(int) = nullptr;

        float u(float v) { return v * g_unit; }
        float ux(float v) { return g_ox + v * g_unit; }
        float uy(float v) { return g_oy + v * g_unit; }
        Rect box(float x, float y, float w, float h) { return {ux(x), uy(y), u(w), u(h)}; }

        // what slides moves by whole pixels: a glyph is drawn anew for every quarter of one
        float whole(float pixels) { return std::round(pixels); }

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
        bool rightClicked(Rect r) { return hovered(r) && platform::input.pressed[platform::kMouseRight]; }

        void confirm(const std::string &what)
        {
            g_confirm = what;
            g_confirmUntil = ui::state.wall + 3;
        }
        bool confirming(const std::string &what) { return g_confirm == what && ui::state.wall < g_confirmUntil; }

        void turnPage(int row) // the list shows something else, from this row on
        {
            g_row = row;
            g_slot = 0;
            g_scroll = g_scrollTo = 0;
            g_bar = -1;
            g_enter = 0;
            g_revealRow = true;
            g_confirm.clear();
            g_dragging.clear();
            g_capture.clear();
            g_refusal.clear();
        }

        void go(int page)
        {
            g_page = page;
            g_tab = 0;
            if (vcs::menu::ListSource *list = source())
                list->opened();
            turnPage(0);
        }

        // What changes with the page or the tab slides in; the titles and tabs over it stay where they are.
        struct Entering
        {
            Entering()
            {
                pushOpacity(g_enter);
                pushOffset(whole(u((1 - g_enter) * -26)), 0);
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
            const float h = ui::paragraph(kFontBody, u(28), box(1180, 280, 690, 520), rgb(kDim), help, 1.32f);
            if (!g_refusal.empty())
                ui::paragraph(kFontBody, u(28), {ux(1180), uy(280) + h + u(24), u(690), u(200)}, rgb(kPinkHi), g_refusal, 1.32f);
        }

        void factsColumn(const std::vector<vcs::menu::ListFact> &facts)
        {
            float y = 194;
            for (const vcs::menu::ListFact &f : facts)
            {
                text(kFontDisplay, 34, box(1180, y, 690, 52), rgb(kWhite), f.title);
                gradient(box(1180, y + 62, 690, 3), rgb(kPink), rgb(kPink, 0), {}, Gradient::Horizontal);
                y += 86;
                y += f.big ? ui::paragraph(kFontDisplay, u(64), box(1180, y, 690, 240), rgb(kPinkHi), f.text, 1.15f) / g_unit + 10
                           : ui::paragraph(kFontBody, u(30), box(1180, y, 690, 520), rgb(kWhite), f.text, 1.4f) / g_unit;
                if (f.part >= 0)
                {
                    rect(box(1180, y + 8, 690, 8), rgb(kWhite, 40), Corners(u(4)));
                    if (f.part > 0)
                        rect(box(1180, y + 8, std::max(8.0f, 690 * std::min(f.part, 1.0f)), 8), rgb(kPink), Corners(u(4)));
                    y += 24;
                }
                y += 56;
            }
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
            {
                const int span = s.max - s.min; // (whole fives, so that a round value stays in reach)
                settings::set(s.key, std::clamp(v + dir * (span < 100 ? 1 : std::max(1, span / 200) * 5), s.min, s.max));
            }
        }

        void activate(const settings::Spec &s)
        {
            if (s.type != settings::Type::Action)
                return step(s, 1);
            if (s.confirm && !confirming(s.key))
                return confirm(s.key);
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

        void pill(float right, float y, bool on, bool selected, std::string_view key, bool words)
        {
            const core::Color ink = rgb(selected ? kInk : kWhite);
            const float target = on ? 1.0f : 0.0f;
            ui::Widget &anim = ui::widget(ui::id(key));
            if (anim.fresh)
                anim.t = target;
            ui::animate(anim.t, target, 20.0f);
            const Rect r = box(right - 62, y + kRowH * 0.5f - 15, 62, 30);
            const core::Color fill = rgb(on ? kPink : selected ? 0xB9A9C2 : kPillOff);
            rectEx(r, fill, fill, Corners(r.h * 0.5f), on ? rgb(kPinkHi) : selected ? rgb(kInk, 120) : rgb(kWhite, 130), std::max(1.0f, u(1.5f)));
            circle(r.x + r.h * 0.5f + (r.w - r.h) * anim.t, r.y + r.h * 0.5f, r.h * 0.36f, rgb(kWhite));
            if (words)
                text(kFontBody, 27, box(right - 262, y, 182, kRowH), ink, on ? tr("Sim", "On") : tr("Não", "Off"), ui::Align::Right);
        }

        // the track, 200 wide, `room` before the right edge for the value
        void slider(const settings::Spec &s, float right, float room, float y, bool selected, bool enabled)
        {
            const core::Color ink = rgb(selected ? kInk : kWhite);
            const Rect track = box(right - room - 210, y + kRowH * 0.5f - 4, 200, 8), grab = {track.x - u(14), uy(y), track.w + u(28), u(kRowH)};
            if (enabled && clicked(grab))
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
            rect({track.x + track.w * t - u(3), uy(y + kRowH * 0.5f) - u(13), u(6), u(26)}, ink, Corners(u(3)));
            text(kFontBody, 27, box(right - room, y, room, kRowH), ink, valueText(s), ui::Align::Right);
        }

        // ---- a key being bound: the next one pressed is for it (menu.h, capturing) ----
        std::string keyLabel(int key) { return key && g_keyName ? g_keyName(key) : "-"; }

        void capture(const std::string &what)
        {
            g_capture = what;
            g_captureArmed = false;
            g_refusal.clear();
        }

        // `take`: gives the key away; false: not one it can be, the next is waited for
        template <class Take> void captureStep(const Nav &nav, Take take)
        {
            if (nav.back)
                g_capture.clear();
            else if (!g_captureArmed)
                g_captureArmed = !nav.anyHeld; // the click / Enter that started it is let go first
            else if (nav.pressedKey && take(nav.pressedKey))
                g_capture.clear();
        }

        constexpr float kSlotW = 196, kSlotGap = 12, kPriorityW = 172; // the words beside a mod's slider

        // a key in its box; true: clicked
        bool keySlot(float right, float y, const std::string &name, bool capturing, bool current, bool selected)
        {
            const Rect r = box(right - kSlotW, y + 15, kSlotW, kRowH - 30);
            const core::Color ink = rgb(selected ? kInk : kWhite);
            if (capturing)
                rect(r, rgb(kPink), Corners(u(5)));
            else
                rectEx(r, selected ? rgb(kInk, current ? 40 : 12) : rgb(kWhite, 14), selected ? rgb(kInk, current ? 40 : 12) : rgb(kWhite, 14),
                       Corners(u(5)), selected ? rgb(kInk, current ? 230 : 90) : rgb(kWhite, 70), std::max(1.0f, u(current ? 2.5f : 1.3f)));
            text(kFontBody, capturing ? 22.0f : 25.0f, {r.x + u(8), r.y, r.w - u(16), r.h}, capturing ? rgb(kWhite) : ink,
                 capturing ? tr("Aperte uma tecla", "Press a key") : name, ui::Align::Centre);
            return clicked(r);
        }

        const settings::Spec *second(const settings::Spec &s) // the setting drawn in this row beside it
        {
            return s.partner.empty() ? nullptr : settings::find(s.partner);
        }
        bool hasSlider(const settings::Spec &s) // a mod: its switch and its priority
        {
            const settings::Spec *p = second(s);
            return s.type == settings::Type::Toggle && p && p->type == settings::Type::Integer;
        }
        const settings::Spec &slotSpec(const settings::Spec &s, int slot)
        {
            const settings::Spec *p = second(s);
            return slot && p ? *p : s;
        }
        void clearKey(const settings::Spec &s)
        {
            if (s.optional && !settings::overridden(s.key))
                settings::set(s.key, 0);
        }

        void settingRow(const settings::Spec &s, float y, bool selected)
        {
            const Rect r = box(kListX, y, kListW, kRowH);
            const float cy = r.y + r.h * 0.5f, right = kListX + kListW - 18;
            const core::Color ink = rgb(selected ? kInk : kWhite), soft = selected ? rgb(kInk, 165) : rgb(kMuted);
            pushOpacity(editable(s) ? 1.0f : 0.45f);
            const float room = s.type == settings::Type::Key && second(s) ? 470.0f : hasSlider(s) ? 400.0f : kListW * 0.58f;
            text(kFontBody, 29, box(kListX + 18, y, room, kRowH), ink, s.label);
            if (s.apply == settings::Apply::Restart && settings::changedSinceStart(s.key))
                text(kFontBody, 34, box(kListX + 26 + std::min(width(kFontBody, 29, s.label), room - 24), y, 24, kRowH), rgb(selected ? 0xC0247A : kPink), "*");
            switch (s.type)
            {
            case settings::Type::Toggle:
            {
                const bool on = shownValue(s) != 0;
                pill(right, y, on, selected, s.key, !hasSlider(s));
                if (hasSlider(s))
                {
                    const settings::Spec &p = *second(s);
                    pushOpacity(on ? 1.0f : 0.4f);
                    slider(p, right - 84, kPriorityW, y, selected, on && editable(p));
                    popOpacity();
                    if (clicked(r) && g_dragging.empty() && !(on && platform::input.mouseX > ux(right - 84 - kPriorityW - 240) && platform::input.mouseX < ux(right - 74)))
                        step(s, 1);
                }
                else if (clicked(r))
                    step(s, 1);
                break;
            }
            case settings::Type::Integer: slider(s, right, 90, y, selected, editable(s)); break;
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
            case settings::Type::Key:
            {
                const int slots = second(s) ? 2 : 1;
                for (int k = 0; k < slots; ++k)
                {
                    const settings::Spec &key = slotSpec(s, k);
                    const float edge = right - float(slots - 1 - k) * (kSlotW + kSlotGap);
                    const bool here = selected && g_slot == k;
                    if (keySlot(edge, y, keyLabel(settings::value(key.key)), g_capture == key.key, here, selected) && g_capture.empty() && editable(key))
                    {
                        g_slot = k;
                        capture(key.key);
                    }
                    if (g_capture.empty() && rightClicked(box(edge - kSlotW, y, kSlotW, kRowH)))
                        clearKey(key);
                }
                break;
            }
            case settings::Type::Action:
                text(kFontDisplay, 24, box(right - 420, y, 420, kRowH), selected ? ink : rgb(kPinkHi),
                     upper(confirming(s.key) ? tr("Tem certeza?", "Are you sure?") : !s.button.empty() ? s.button : tr("Aplicar", "Apply")),
                     ui::Align::Right);
                if (clicked(r))
                    activate(s);
                break;
            }
            popOpacity();
        }

        // ---- a scrolling list ----
        struct Layout
        {
            std::vector<float> at;   // each row's place
            std::vector<bool> heads; // it stands under a heading
            float height = 0;
            float most() const { return std::max(0.0f, height - kListH); }
        };
        template <class Section> Layout layoutOf(int n, Section section)
        {
            Layout l;
            for (int i = 0; i < n; ++i)
            {
                l.heads.push_back(!section(i).empty() && (i == 0 || section(i) != section(i - 1)));
                if (l.heads.back())
                    l.height += kHeadH + (i ? 10 : 0);
                l.at.push_back(l.height);
                l.height += kRowH;
            }
            return l;
        }

        void reveal(const Layout &l)
        {
            const size_t row = size_t(g_row);
            g_scrollTo = std::clamp(g_scrollTo, l.at[row] + kRowH - kListH, l.at[row] - (l.heads[row] ? kHeadH : 0));
        }

        void moveIn(const Layout &l, const Nav &nav)
        {
            const int n = int(l.at.size()), before = g_row = std::clamp(g_row, 0, n - 1);
            if (nav.up)
                g_row = g_row > 0 ? g_row - 1 : n - 1;
            if (nav.down)
                g_row = g_row < n - 1 ? g_row + 1 : 0;
            if (g_row != before)
            {
                g_confirm.clear();
                g_refusal.clear();
                reveal(l);
            }
        }

        template <class Section, class Row> void drawList(const Layout &l, Section section, Row row)
        {
            const int n = int(l.at.size());
            const Rect view = box(kListX, kListTop, kListW, kListH);
            if (hovered(view) && platform::input.wheel != 0 && g_capture.empty())
                g_scrollTo -= platform::input.wheel * kRowH * 1.5f;
            g_scrollTo = std::clamp(g_scrollTo, 0.0f, l.most());
            ui::animate(g_scroll, g_scrollTo, 20.0f);

            pushClip(view);
            if (platform::input.mouseMoved && hovered(view) && g_dragging.empty() && g_capture.empty())
                for (int i = 0; i < n; ++i)
                    if (i != g_row && hovered(box(kListX, kListTop + l.at[size_t(i)] - g_scroll, kListW, kRowH)))
                    {
                        g_row = i;
                        g_confirm.clear();
                        g_refusal.clear();
                    }
            selection(box(kListX, kListTop + glide(l.at[size_t(g_row)]) - g_scroll, kListW, kRowH));
            for (int i = 0; i < n; ++i)
            {
                const float ry = kListTop + l.at[size_t(i)] - g_scroll;
                if (l.heads[size_t(i)] && ry > kListTop - 8 && ry - kHeadH < kListTop + kListH)
                    text(kFontDisplay, 31, box(kListX, ry - kHeadH, kListW, kHeadH - 6), rgb(kWhite), upper(section(i)));
                if (ry + kRowH <= kListTop || ry >= kListTop + kListH)
                    continue;
                row(i, ry, i == g_row);
                if (i != g_row)
                    separator(kListX, ry + kRowH - 1, kListW);
            }
            popClip();

            rect(box(982, kListTop, 3, kListH), rgb(kWhite, 38));
            if (l.most() > 0)
                rect(box(980, kListTop + (kListH - kListH * kListH / l.height) * g_scroll / l.most(), 7, kListH * kListH / l.height), rgb(kPink), Corners(u(3.5f)));
            const std::string total = "  /  " + std::to_string(n), cur = std::to_string(g_row + 1);
            text(kFontBody, 27, box(kListX, 874, 80, 44), rgb(kWhite), cur);
            text(kFontBody, 27, box(kListX + width(kFontBody, 27, cur), 874, 200, 44), rgb(kMuted), total);
        }

        void nothingHere() { text(kFontBody, 28, box(kListX, kListTop, 900, kRowH), rgb(kDim), tr("Nada por aqui.", "Nothing here.")); }

        void resetPage(const std::string &page)
        {
            for (const settings::Spec &s : settings::all()) // (partners too)
                if (s.page == page && s.type != settings::Type::Action)
                    settings::set(s.key, s.defaultValue);
        }

        void settingsList(const std::string &page, const Nav &pressed)
        {
            const Entering entering;
            const std::vector<const settings::Spec *> rows = rowsOf(page);
            if (rows.empty())
                return nothingHere();
            auto section = [&](int i) -> const std::string & { return rows[size_t(i)]->section; };
            const Layout l = layoutOf(int(rows.size()), section);

            Nav nav = pressed;
            if (const settings::Spec *s = settings::find(g_capture))
            {
                captureStep(nav, [&](int key) {
                    key = settings::bindableKey(*s, key);
                    if (key)
                        settings::bindKey(*s, key, g_refusal);
                    return key != 0;
                });
                nav = {};
            }
            const int before = g_row;
            moveIn(l, nav);
            const settings::Spec &s = *rows[size_t(g_row)];
            const bool keys = s.type == settings::Type::Key;
            if (g_row != before || !keys || !second(s))
                g_slot = 0;
            if (keys)
            {
                if (second(s) && (nav.left || nav.right))
                    g_slot = nav.right;
                if (nav.accept && editable(slotSpec(s, g_slot)))
                    capture(slotSpec(s, g_slot).key);
                if (nav.clear)
                    clearKey(slotSpec(s, g_slot));
            }
            else
            {
                const settings::Spec &sideways = hasSlider(s) && settings::value(s.key) ? *second(s) : s;
                if (nav.left)
                    step(sideways, -1);
                if (nav.right)
                    step(sideways, 1);
                if (nav.accept)
                    activate(s);
            }

            drawList(l, section, [&](int i, float y, bool selected) { settingRow(*rows[size_t(i)], y, selected); });

            const settings::Spec &now = *rows[size_t(g_row)];
            std::string help = now.help;
            auto add = [&help](const std::string &more) { help += (help.empty() ? "" : " ") + more; };
            if (now.apply == settings::Apply::Restart)
                add(settings::changedSinceStart(now.key) ? tr("* Mudou: vale depois de reiniciar o jogo.", "* Changed: applies after the game restarts.")
                                                         : tr("Vale depois de reiniciar o jogo.", "Applies after the game restarts."));
            if (settings::overridden(now.key))
                add(std::string(tr("Travado: a variável de ambiente ", "Locked: the environment variable ")) + now.env +
                    tr(" decide nesta execução.", " sets it for this run."));
            else if (locked(now) && !now.lockedNote.empty())
                add(now.lockedNote);
            if (now.type == settings::Type::Key)
                add(now.optional ? tr("Escolha e aperte uma tecla, um botão do mouse ou gire a roda.", "Select it, then press a key or mouse button or turn the wheel.")
                                 : tr("Escolha e aperte uma tecla.", "Select it, then press a key."));
            helpColumn(now.label, help);
        }

        // ---- the game's own lists: the trainer, the mods' settings (list.h) ----
        void listRow(const ListRow &row, int index, float y, bool selected, const std::string &page)
        {
            const float right = kListX + kListW - 18, cy = uy(y + kRowH * 0.5f);
            const core::Color ink = rgb(selected ? kInk : kWhite);
            pushOpacity(row.enabled ? 1.0f : 0.45f);
            if (row.kind == ListRow::Heading)
                return text(kFontDisplay, 30, box(kListX + 18, y, kListW - 60, kRowH), selected ? ink : rgb(kPink), upper(row.label)), popOpacity();
            const float room = row.kind == ListRow::Info ? kListW - 60 - (row.value.empty() ? 0 : width(kFontBody, 27, row.value))
                               : row.kind == ListRow::Action && row.value.empty() ? kListW - 60 : kListW * 0.58f;
            text(kFontBody, 29, box(kListX + 18, y, room, kRowH), ink, row.label);
            switch (row.kind)
            {
            case ListRow::On:
            case ListRow::Off: pill(right, y, row.kind == ListRow::On, selected, page + row.section + row.label, true); break;
            case ListRow::Choice:
                chevron(right - 4, cy, true, ink);
                chevron(right - 34, cy, false, ink);
                text(kFontBody, 27, box(right - 58 - 420, y, 420, kRowH), ink, row.value, ui::Align::Right);
                break;
            case ListRow::Opens: chevron(right - 4, cy, true, ink); break;
            case ListRow::Info: text(kFontBody, 27, box(right - 600, y, 600, kRowH), ink, row.value, ui::Align::Right); break;
            case ListRow::Heading: break;
            case ListRow::Key: keySlot(right, y, row.value, g_capture == "#" + std::to_string(index), selected, selected); break;
            case ListRow::Action: text(kFontBody, 26, box(right - 360, y, 360, kRowH), selected ? rgb(kInk, 190) : rgb(kMuted), row.value, ui::Align::Right); break;
            }
            popOpacity();
        }

        bool gameList(vcs::menu::ListSource &source, const Nav &pressed) // false: back to the game
        {
            const Entering entering;
            const std::string before = source.title();
            const int step = source.step();
            std::vector<ListRow> rows = source.rows();
            if (source.finished())
                return false;
            if (source.title() != before || source.step() != step) // it went on by itself
                turnPage(source.row());
            if (rows.empty())
            {
                if (source.waiting())
                    return true;
                if (const std::string why = source.nothing(); !why.empty())
                    ui::paragraph(kFontBody, u(28), box(kListX, kListTop + 20, 900, 200), rgb(kDim), why, 1.32f);
                else
                    nothingHere();
                return true;
            }
            auto section = [&](int i) -> const std::string & { return rows[size_t(i)].section; };
            const Layout l = layoutOf(int(rows.size()), section);
            Nav nav = pressed;
            if (!g_capture.empty())
            {
                captureStep(nav, [&](int key) {
                    source.bind(std::atoi(g_capture.c_str() + 1), key);
                    return true;
                });
                nav = {};
            }
            if (std::exchange(g_revealRow, false)) // back from a page: where it was opened
            {
                g_row = std::clamp(g_row, 0, int(rows.size()) - 1);
                reveal(l);
                g_scroll = g_scrollTo = std::clamp(g_scrollTo, 0.0f, l.most());
            }
            moveIn(l, nav);
            if (source.busy())
                nav = {};
            const std::string page = source.title();
            int chosen = nav.accept ? g_row : -1, changed = nav.left || nav.right ? g_row : -1, way = nav.right ? 1 : -1;
            drawList(l, section, [&](int i, float y, bool selected) {
                listRow(rows[size_t(i)], i, y, selected, page);
                if (!clicked(box(kListX, y, kListW, kRowH)) || !g_capture.empty() || source.busy())
                    return;
                const float right = kListX + kListW - 18, x = platform::input.mouseX;
                if (rows[size_t(i)].kind == ListRow::Choice && x > ux(right - 48))
                {
                    changed = i;
                    way = x > ux(right - 19) ? 1 : -1;
                }
                else
                    chosen = i;
            });
            if (const std::vector<vcs::menu::ListFact> facts = source.facts(g_row); !facts.empty())
                factsColumn(facts);
            else
                helpColumn(rows[size_t(g_row)].label, rows[size_t(g_row)].help);
            if (changed >= 0 && rows[size_t(changed)].enabled)
                source.change(changed, way);
            if (chosen < 0 || !rows[size_t(chosen)].enabled)
                return true;
            if (rows[size_t(chosen)].kind == ListRow::Key)
            {
                capture("#" + std::to_string(chosen));
                return true;
            }
            const int at = source.step();
            const bool leave = source.select(chosen);
            if (source.title() != page || source.step() != at)
                turnPage(source.row());
            return !leave;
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

        constexpr float kPanelRight = 544;
        void panel(Rect window)
        {
            rect({window.x, window.y, ux(kPanelRight) - window.x, window.h}, rgb(kPanel, 232));
            rect({ux(kPanelRight), window.y, std::max(1.0f, u(1.5f)), window.h}, rgb(kWhite, 20));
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

        bool hub(Rect window, const Nav &nav, float shown) // false: back to the game
        {
            const HubItem items[] = {{kMap, tr("Mapa", "Map"), 0},
                                     {kGame, tr("Jogo", "Game"), theme::icon::kSave},
                                     {kSettings, tr("Configurações", "Settings"), theme::icon::kSettings},
                                     {kMods, "Mods", theme::icon::kMod},
                                     {kTrainer, "Trainer", theme::icon::kCrossedTools},
                                     {kQuit, tr("Sair do jogo", "Quit game"), theme::icon::kClose}};
            pushOffset(panelSlide(shown), 0);
            panel(window);
            if (const ImageEntry &logo = imageInfo(ImageId::GameLogo); logo.valid)
                image(box(32, 34, 158 * logo.aspect, 158), ImageId::GameLogo);
            const bool chosen = panelRows(int(std::size(items)), g_hubRow, 93, nav);
            for (int i = 0; i < int(std::size(items)); ++i)
            {
                const float y = 216 + float(i) * 93, cy = uy(y + kRowH * 0.5f);
                const core::Color ink = rgb(i == g_hubRow ? kInk : kWhite);
                const float in = ease((shown - 0.08f * float(i)) / 0.5f);
                pushOpacity(in);
                pushOffset(whole(u(-36) * (1 - in)), 0);
                if (items[i].icon)
                    drawIcon(kFontIcons, u(32), ux(64), cy, ink, items[i].icon);
                else
                    mapGlyph(ux(64), cy, u(31), ink);
                text(kFontBody, 30, box(94, y, 400, kRowH), ink, items[i].name);
                popOffset();
                popOpacity();
            }
            popOffset();
            const int hit = footer({{tr("SELECIONAR", "SELECT"), "ENTER", "A"}, {tr("CONTINUAR", "RESUME"), "ESC", "B"}});
            if (chosen || hit == 0)
            {
                // the map: the game's own until phase 5
                const int page = items[g_hubRow].page;
                if (page == kMap)
                {
                    g_request = "tab:Map_t";
                    return false;
                }
                go(page);
            }
            return !nav.back && hit != 1 && !platform::input.pressed[platform::kMouseRight];
        }

        // the registry's page shown, if any
        std::string settingsPage()
        {
            const std::vector<std::string> names = settingsTabs();
            return g_page == kMods && g_tab == 0 ? "Mods" : g_page == kSettings && g_tab < int(names.size()) ? names[size_t(g_tab)] : "";
        }

        void soon(const char *what)
        {
            const Entering entering;
            text(kFontBody, 29, box(kListX, kListTop, 1100, kRowH), rgb(kDim), what);
        }

        // the bar over Map, Brief and Stats
        bool mapBar(Rect window, const Nav &nav) // false: to the game's own map
        {
            rect({window.x, window.y, window.w, uy(116) - window.y}, rgb(kBar, 225));
            const char *names[] = {tr("MAPA", "MAP"), tr("RESUMO", "BRIEF"), tr("PROGRESSO", "PROGRESS")};
            float w[3], total = 0;
            for (int i = 0; i < 3; ++i)
                total += (w[i] = width(kFontDisplay, 36, names[i])) + (i ? 46 : 0);
            float x = 960 - total * 0.5f;
            int to = -1;
            keycap(x - 38, 60, "Q", "LB");
            for (int i = 0; i < 3; ++i)
            {
                const bool on = g_page == kMap + i;
                const Rect r = box(x - 12, 24, w[i] + 24, 72);
                text(kFontDisplay, 36, r, rgb(on ? kPink : hovered(r) ? kPinkHi : kWhite), names[i], ui::Align::Centre);
                if (on)
                    rect(box(x + w[i] * 0.12f, 88, w[i] * 0.76f, 3), rgb(kPink));
                if (clicked(r) && !on)
                    to = kMap + i;
                x += w[i] + 46;
            }
            keycap(x + 22, 60, "E", "RB");
            if (nav.previous || nav.next)
                to = kMap + (g_page - kMap + (nav.next ? 1 : 2)) % 3;
            if (to == kMap) // until phase 5
            {
                g_request = "tab:Map_t";
                return false;
            }
            if (to >= 0)
                go(to);
            return true;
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

    void setLists(const vcs::menu::Lists &lists) { g_lists = lists; }
    bool busy()
    {
        vcs::menu::ListSource *list = source();
        return list && list->busy();
    }
    bool capturing() { return !g_capture.empty(); }
    std::string takeRequest() { return std::exchange(g_request, {}); }

    bool overGame() { return g_page == kHub; }
    float ease(float t)
    {
        t = std::clamp(t, 0.0f, 1.0f);
        return t * t * (3 - 2 * t);
    }
    float panelSlide(float shown)
    {
        const float left = 1 - std::clamp(shown, 0.0f, 1.0f);
        return whole(u(-120) * left * left * left); // (it arrives slowly)
    }
    float panelRight() { return ux(kPanelRight) + u(2); }

    bool draw(Rect window, const Nav &nav, float shown)
    {
        g_unit = std::min(window.w / 1920.0f, window.h / 1080.0f);
        g_ox = (window.w - 1920.0f * g_unit) * 0.5f;
        g_oy = (window.h - 1080.0f * g_unit) * 0.5f;
        g_gamepad = nav.gamepad;
        g_keyName = nav.keyName;
        if (!platform::input.down[platform::kMouseLeft])
            g_dragging.clear();
        ui::animate(g_enter, 1.0f, 14.0f);

        // the menu coming in: all of it fades; the hub's panel also slides, its rows one after the other
        struct Shown
        {
            explicit Shown(float t) { pushOpacity(ease(t)); }
            ~Shown() { popOpacity(); }
            Shown(const Shown &) = delete;
        } const fade(shown);
        if (g_page == kHub)
            return hub(window, nav, shown);

        Nav keys = nav;
        const int before = g_page;
        const bool wasCapturing = capturing();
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
            int to = !wasCapturing && (nav.previous || nav.next) ? (g_tab + (nav.next ? 1 : n - 1)) % n : -1;
            title(nullptr, tr("CONFIGURAÇÕES", "SETTINGS"));
            std::vector<std::string> shownNames;
            for (const std::string &p : names)
                shownNames.push_back(tabName(p));
            if (const int hit = chips(shownNames, g_tab); hit >= 0 && !wasCapturing)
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
        {
            title(nullptr, "MODS");
            // the mods' own settings, when any has some, are its second tab
            const bool own = g_lists.modSettings && !g_lists.modSettings->rows().empty();
            g_tab = own ? std::clamp(g_tab, 0, 1) : 0;
            int to = own && !wasCapturing && (nav.previous || nav.next) ? 1 - g_tab : -1;
            if (own)
                if (const int hit = chips({"MODS", tr("AJUSTES DOS MODS", "MOD SETTINGS")}, g_tab); hit >= 0 && !wasCapturing)
                    to = hit;
            if (to >= 0 && to != g_tab)
            {
                go(kMods);
                g_tab = to;
                keys = {};
            }
            if (g_tab)
                gameList(*g_lists.modSettings, keys);
            else
                settingsList("Mods", keys);
            break;
        }
        case kTrainer:
        case kGame:
        case kQuit:
        {
            vcs::menu::ListSource *list = source();
            if (!list)
                break;
            const char *name = g_page == kTrainer ? "TRAINER" : g_page == kGame ? tr("JOGO", "GAME") : tr("SAIR DO JOGO", "QUIT GAME");
            const std::string page = list->title();
            page.empty() ? title(nullptr, name) : title(name, page.c_str());
            if (!gameList(*list, keys))
                return false;
            break;
        }
        case kMap:
        case kBrief:
        case kStats:
            if (!mapBar(window, nav))
                return false;
            if (g_page != before)
                return true;
            if (before == kMap)
                soon(tr("O mapa entra na fase 5 do menu.", "The map comes with the menu's phase 5."));
            else if (vcs::menu::ListSource *list = source())
                gameList(*list, keys);
            break;
        default: break;
        }
        if (g_page != before || busy())
            return true;
        const std::string page = settingsPage();
        const std::vector<const settings::Spec *> rows = rowsOf(page);
        const settings::Spec *row = g_row < int(rows.size()) ? rows[size_t(g_row)] : nullptr;
        const bool capture = capturing(), key = row && row->type == settings::Type::Key;
        enum { kBack, kReset, kClear, kBind };
        std::vector<Prompt> prompts;
        std::vector<int> does;
        auto prompt = [&](int what, Prompt p) {
            does.push_back(what);
            prompts.push_back(p);
        };
        if (!capture && key)
            prompt(kBind, {tr("TROCAR TECLA", "BIND"), "ENTER", "A"});
        if (!capture && key && slotSpec(*row, g_slot).optional)
            prompt(kClear, {tr("LIMPAR", "CLEAR"), "DEL", "X"});
        if (!capture && !rows.empty())
            prompt(kReset, {confirming("#reset") ? tr("RESTAURAR TUDO?", "RESET ALL OF IT?") : tr("RESTAURAR PÁGINA", "RESET PAGE"), "R", "Y"});
        prompt(kBack, {capture ? tr("CANCELAR", "CANCEL") : tr("VOLTAR", "BACK"), "ESC", "B"});
        const int hit = footer(prompts), what = hit >= 0 ? does[size_t(hit)] : -1;
        if (wasCapturing) // that press was for the key
        {
            if (what == kBack && capture)
                g_capture.clear();
            return true;
        }
        if (capture)
            return true;
        if (what == kBind && editable(slotSpec(*row, g_slot)))
            menuscreen::capture(slotSpec(*row, g_slot).key);
        if (what == kClear)
            clearKey(slotSpec(*row, g_slot));
        if (!rows.empty() && (nav.reset || what == kReset))
        {
            if (confirming("#reset"))
            {
                resetPage(page);
                g_confirm.clear();
            }
            else
                confirm("#reset");
        }
        const bool overKey = key && hovered(box(kListX, kListTop, kListW, kListH)); // there the right button clears
        if (nav.back || what == kBack || (platform::input.pressed[platform::kMouseRight] && !overKey))
        {
            if (vcs::menu::ListSource *list = source(); list && list->back())
                turnPage(list->row());
            else
                go(kHub);
        }
        return true;
    }

    std::string listText()
    {
        std::string out;
        if (vcs::menu::ListSource *list = source())
            for (const ListRow &row : list->rows())
                out += (out.empty() ? "" : " | ") + row.label + "\t" + row.value;
        return out;
    }

    std::string describe()
    {
        std::string out = std::string("page=") + kPageIds[g_page];
        if (g_page == kHub)
            return out + " row=" + std::to_string(g_hubRow);
        const std::string page = settingsPage();
        if (vcs::menu::ListSource *source = menuscreen::source())
        {
            const std::vector<ListRow> rows = source->rows();
            out += " tab=\"" + source->title() + "\" rows=" + std::to_string(rows.size()) + " row=" + std::to_string(g_row);
            if (g_row < int(rows.size()))
                out += " kind=" + std::to_string(rows[size_t(g_row)].kind) + " value=\"" + rows[size_t(g_row)].value + "\" label=\"" +
                       rows[size_t(g_row)].label + "\"";
        }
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
