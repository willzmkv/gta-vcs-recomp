// See brief_page.h. Up and down choose what is shown; the wheel, left and right and a gamepad's stick move the text, which
// starts at its end: the last thing said.
#include "menu/brief_page.h"

#include "menu/look.h"

#include <algorithm>
#include <cmath>
#include <string_view>

namespace menuscreen
{
    using vcs::menu::BriefLine;
    using vcs::menu::Cue;

    namespace
    {
        constexpr float kLeftX = 32, kLeftW = 475, kTop = 178, kRow = 68;
        constexpr float kTextX = 918, kTextW = 970, kTextH = 802; // units
        constexpr float kSize = 27, kStep = 38, kKeySize = 19;
        constexpr uint32_t kAmber = 0xFFC247;

        int g_filter = 0; // 0: all; else a BriefLine::Kind + 1
        float g_scroll = 0, g_scrollTo = 0, g_barY = -1;
        bool g_atEnd = true; // the text just came: at its last line

        bool shown(const BriefLine &l) { return !g_filter || int(l.kind) == g_filter - 1; }

        // a line leaving the page at its top or bottom fades instead of being cut
        struct Edge
        {
            explicit Edge(float y) { pushOpacity(core::clamp01(1 - std::max(kTop - y, y + kStep - kTop - kTextH) / (kStep * 0.5f))); }
            ~Edge() { popOpacity(); }
            Edge(const Edge &) = delete;
        };

        float keyWidth(std::string_view name) { return std::max(32.0f, width(kFontDisplay, kKeySize, name) + 18); }

        // `s` from (x, y) on, wrapped at the column's right edge, its first line after `tag`; the height it takes. Units.
        float flow(float y, std::string_view tag, core::Color tagColor, std::string_view s, core::Color color, bool draw)
        {
            const float top = y, right = kTextX + kTextW, space = width(kFontBody, kSize, "a a") - width(kFontBody, kSize, "aa");
            float x = kTextX;
            if (!tag.empty())
            {
                const float w = width(kFontSemibold, kSize - 2, tag);
                if (const Edge edge(y); draw)
                    text(kFontSemibold, kSize - 2, box(x, y, w + 4, kStep), tagColor, tag);
                x += w + space * 1.5f;
            }
            bool gap = false; // a space before what comes next
            for (size_t i = 0; i < s.size();)
            {
                if (s[i] == ' ' || s[i] == '\n')
                {
                    gap = true;
                    ++i;
                    continue;
                }
                const bool key = s[i] == vcs::menu::kControlFrom;
                size_t end = i + (key ? 1 : 0);
                while (end < s.size() && (key ? s[end] != vcs::menu::kControlTo : s[end] != ' ' && s[end] != '\n' && s[end] != vcs::menu::kControlFrom))
                    ++end;
                const std::string_view piece = s.substr(i + (key ? 1 : 0), end - i - (key ? 1 : 0));
                const float w = key ? keyWidth(piece) : width(kFontBody, kSize, piece);
                if (gap && x > kTextX)
                    x += space;
                if (x > kTextX && x + w > right)
                {
                    x = kTextX;
                    y += kStep;
                }
                const Edge edge(y);
                if (draw && key)
                {
                    const Rect r = box(x, y + kStep * 0.5f - 15, w, 30);
                    rect(r, rgb(kWhite, 240), Corners(u(5)));
                    text(kFontDisplay, kKeySize, r, rgb(kInk), piece, ui::Align::Centre);
                }
                else if (draw)
                    text(kFontBody, kSize, box(x, y, w + 4, kStep), color, piece);
                x += w;
                gap = false;
                i = end + (key ? 1 : 0);
            }
            return y + kStep - top;
        }

        // all of it from `y` on; its height
        float column(const std::vector<BriefLine> &lines, float y, bool draw)
        {
            const float top = y;
            const BriefLine *before = nullptr;
            for (const BriefLine &l : lines)
            {
                if (!shown(l))
                    continue;
                const bool dialogue = l.kind == BriefLine::Dialogue;
                const bool same = before && dialogue && before->kind == l.kind && before->speaker == l.speaker;
                if (before && !same)
                    y += 18;
                if (dialogue && !same)
                {
                    if (const Edge edge(y); draw)
                        text(kFontSemibold, 26, box(kTextX, y, kTextW, kStep), rgb(kPink), (l.speaker.empty() ? tr("Dialogue") : l.speaker) + ":");
                    y += kStep;
                }
                const float h = dialogue ? 0 : flow(y, l.kind == BriefLine::Help ? tr("[HELP]") : tr("[OBJECTIVE]"),
                                                    l.kind == BriefLine::Help ? rgb(kMuted) : rgb(kAmber), l.text, rgb(kWhite), false);
                const float height = dialogue ? flow(y, "", 0, l.text, rgb(kWhite), false) : h;
                if (draw && y + height > kTop && y < kTop + kTextH)
                    dialogue ? flow(y, "", 0, l.text, rgb(kWhite), true)
                             : flow(y, l.kind == BriefLine::Help ? tr("[HELP]") : tr("[OBJECTIVE]"),
                                    l.kind == BriefLine::Help ? rgb(kMuted) : rgb(kAmber), l.text, rgb(kWhite), true);
                y += height + 4;
                before = &l;
            }
            return y - top;
        }
    }

    void briefOpened(vcs::menu::BriefSource *source)
    {
        if (source)
            source->opened();
        g_filter = 0;
        g_barY = -1;
        g_atEnd = true;
    }

    bool briefPage(const Nav &nav, vcs::menu::BriefSource *source, float enter)
    {
        const platform::Input &in = platform::input;
        pushOpacity(enter);
        pushOffset(whole(u((1 - enter) * -26)), 0);

        // ---- what is shown ----
        const char *names[] = {tr("All"), tr("Dialogue"), tr("Help text"), tr("Mission objective")};
        const int before = g_filter;
        if (!nav.stick && nav.up)
            g_filter = (g_filter + 3) % 4;
        if (!nav.stick && nav.down)
            g_filter = (g_filter + 1) % 4;
        for (int i = 0; i < 4; ++i)
        {
            const Rect r = box(kLeftX, kTop + float(i) * kRow, kLeftW, kRow);
            if ((in.mouseMoved && hovered(r)) || clicked(r))
                g_filter = i;
        }
        if (g_filter != before)
        {
            cue(Cue::Move);
            g_atEnd = true;
        }
        const float to = kTop + float(g_filter) * kRow;
        if (g_barY < 0)
            g_barY = to;
        ui::animate(g_barY, to, 26.0f);
        selection(box(kLeftX, g_barY, kLeftW, kRow));
        for (int i = 0; i < 4; ++i)
        {
            const float y = kTop + float(i) * kRow;
            text(kFontBody, 29, box(kLeftX + 18, y, kLeftW - 24, kRow), rgb(i == g_filter ? kInk : kWhite), names[i]);
            if (i != g_filter)
                rect({ux(kLeftX), uy(y + kRow - 1), u(kLeftW), std::max(1.0f, u(1.5f))}, rgb(kWhite, 30));
        }

        // ---- the messages ----
        if (source && !source->waiting())
        {
            const std::vector<BriefLine> &lines = source->lines();
            if (std::none_of(lines.begin(), lines.end(), shown))
                ui::paragraph(kFontBody, u(28), box(kTextX, kTop, kTextW, 200), rgb(kDim),
                              lines.empty() ? tr("No messages yet. What is said in the missions shows up here.") : tr("No messages of this kind."), 1.32f);
            else
            {
                const Rect view = box(kTextX, kTop, kTextW + 32, kTextH);
                const float height = column(lines, 0, false), most = std::max(0.0f, height - kTextH);
                if (in.wheel != 0)
                    g_scrollTo -= in.wheel * 110;
                if (nav.left || nav.right)
                    g_scrollTo += nav.right ? 420.0f : -420.0f;
                if (nav.stick)
                    g_scrollTo -= nav.panY * 1100 * ui::state.dt;
                g_scrollTo = std::clamp(g_scrollTo, 0.0f, most);
                if (g_atEnd)
                    g_scroll = g_scrollTo = most;
                g_atEnd = false;
                ui::animate(g_scroll, g_scrollTo, 20.0f);
                pushClip(view);
                column(lines, kTop - whole(u(g_scroll)) / g_unit, true);
                popClip();
                if (most > 0) // a thin mark of where it is
                {
                    const float part = kTextH / height;
                    rect(box(kTextX + kTextW + 14, kTop + g_scroll / height * kTextH, 4, kTextH * part), rgb(kWhite, 70), Corners(u(2)));
                }
            }
        }
        popOffset();
        popOpacity();
        return !nav.back && footer({{tr("BACK"), "ESC", "B"}}) != 0 && !in.pressed[platform::kMouseRight];
    }

    std::string briefDescribe() { return " filter=" + std::to_string(g_filter) + " scroll=" + std::to_string(int(g_scroll)); }

    std::string briefList(vcs::menu::BriefSource *source)
    {
        std::string out;
        if (!source || source->waiting())
            return out;
        static constexpr const char *kKinds[] = {"dialogue", "help", "objective"};
        for (const BriefLine &l : source->lines())
        {
            if (!shown(l))
                continue;
            std::string s = l.text;
            for (char &c : s)
                c = c == vcs::menu::kControlFrom ? '[' : c == vcs::menu::kControlTo ? ']' : c;
            out += (out.empty() ? "" : " | ") + s + "\t" + kKinds[l.kind] + ":" + l.speaker;
        }
        return out;
    }
}
