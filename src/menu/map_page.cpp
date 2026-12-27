// See map_page.h. The city is the player's texture pack's pause map, or the disc's (tools/menu_map.py), over the menu's own
// ground: its water is clear. Everything on it is placed by toPixel(), world metres to pixels.
//
// The mouse drags and its wheel zooms where it points; a click sets the destination there. With keys or a gamepad the
// crosshair in the middle does. Up and down go through the legend, left and right from one of its places to the next.
#include "menu/map_page.h"

#include "menu/look.h"
#include "menu/map_picture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace menuscreen
{
    using vcs::menu::MapEmpire;
    using vcs::menu::MapMark;
    using vcs::menu::MapSnapshot;

    namespace
    {
        // where the pause menu's map lies in the world: u = x * kScale + kLeft, v = kTop - y * kScale, the picture 0..1
        // (fitted to the radar's tiles, which are exactly 4000 metres wide; tools/menu_map.py has the same)
        constexpr float kScale = 0.00027482f, kLeft = 0.61511f, kTop = 0.46507f;
        constexpr float kWorld = 2000;                               // the view's middle stays this near the world's
        constexpr float kFar = 0.235f, kNear = 1.25f, kFirst = 0.62f;  // units a metre
        constexpr float kBarH = 116, kMidX = 960, kMidY = 582;       // units: the bar over the page; the view's middle
        constexpr float kLegendX = 32, kLegendY = 146, kLegendW = 460, kLegendRow = 46, kLegendH = 836;
        constexpr float kPi = 3.14159265f;

        struct Point
        {
            float x = 0, y = 0;
        };

        // the view, and where it is going
        Point g_at, g_to;
        float g_zoom = kFirst, g_zoomTo = kFirst;
        bool g_held = false;    // a zoom keeps g_heldAt under g_heldPixel
        float g_still = 1;      // 0: the view moves; 1: it rests, and the icons lie on whole pixels
        Point g_heldAt, g_heldPixel;
        bool g_placed = false;  // around the player already
        bool g_mouse = false;   // the mouse points; else the crosshair
        bool g_pressed = false, g_dragging = false;
        Point g_press, g_last;
        bool g_legend = true;
        float g_legendIn = 1, g_legendScroll = 0;
        int g_row = -1;         // of the legend; -1: none, the player moves the map
        int g_place = 0;        // of the row's places, the one shown
        std::string g_zone;
        std::shared_ptr<const MapSnapshot> g_map;

        constexpr Point kCity{-430, -122}; // the land's middle

        Point toPixel(Point w) { return {ux(kMidX) + u((w.x - g_at.x) * g_zoom), uy(kMidY) - u((w.y - g_at.y) * g_zoom)}; }
        Point toWorld(Point p) { return {g_at.x + (p.x - ux(kMidX)) / u(g_zoom), g_at.y - (p.y - uy(kMidY)) / u(g_zoom)}; }

        void moveTo(Point w, bool now = false)
        {
            g_to = {std::clamp(w.x, -kWorld, kWorld), std::clamp(w.y, -kWorld, kWorld)};
            g_held = false;
            if (now)
                g_at = g_to;
        }

        void zoomBy(float factor, Point pixel)
        {
            const bool whole = factor < 1 && g_zoomTo * factor <= kFar;
            g_zoomTo = std::clamp(g_zoomTo * factor, kFar, kNear);
            if (whole) // the farthest there is: all of the city, in the middle
            {
                moveTo(kCity);
                return;
            }
            g_heldAt = toWorld(pixel); // anew each time: the pointer may have moved since the notch before
            g_heldPixel = pixel;
            g_held = true;
        }

        // ---- marks ----------------------------------------------------------------------------------------------------
        // the game's radar icons (docs/game-internals.md 6m), with their outlines; r: units
        void icon(Point p, float r, int sprite, uint32_t tint = kWhite)
        {
            // whole pixels are sharper, but while the view moves they would make each icon tremble against the city
            auto settled = [](float v) { return v + (std::round(v) - v) * g_still; };
            const float s = settled(u(r * 2));
            mapIcon({settled(p.x - s * 0.5f), settled(p.y - s * 0.5f), s, s}, sprite, rgb(tint));
        }
        constexpr int kTargetIcon = 16, kArrowIcon = 21;
        constexpr uint32_t kTargetColor = 0xFF0000; // the game paints it so

        void shape(Point p, float r, int level, core::Color color)
        {
            const float s = u(r), d = level < 0 ? -1.0f : 1.0f;
            if (level)
            {
                // (a triangle: a quadrilateral with a corner in the middle of its base)
                const float c[8] = {p.x, p.y - d * s, p.x + s, p.y + d * s * 0.72f, p.x, p.y + d * s * 0.72f, p.x - s, p.y + d * s * 0.72f};
                quad(c, color);
            }
            else
            {
                rect({p.x - s * 0.86f, p.y - s * 0.86f, s * 1.72f, s * 1.72f}, color);
            }
        }

        void coloured(Point p, float r, const MapMark &m)
        {
            shape(p, r + (m.level ? 5.0f : 3.0f), m.level, rgb(0x000000));
            shape(p, r, m.level, rgb(m.color));
        }

        void player(const MapSnapshot &map)
        {
            const Point p = toPixel({map.playerX, map.playerY});
            // a slow pulse shows where it is
            const float t = float(std::fmod(ui::state.time, 2.0) / 2.0);
            circle(p.x, p.y, u(16 + 34 * t), rgb(kPink, uint8_t(90 * (1 - t))));
            ui::keepAnimating();
            // the game's arrow, one of eight: up, then clockwise
            const int way = int(std::lround(std::atan2(map.forwardX, map.forwardY) / (kPi / 4))) & 7;
            icon(p, 27, kArrowIcon + way);
        }

        // ---- the picture ----------------------------------------------------------------------------------------------
        void city()
        {
            if (!mappicture::size())
                return;
            const Point a = toPixel({-kLeft / kScale, kTop / kScale}), b = toPixel({(1 - kLeft) / kScale, (kTop - 1) / kScale});
            mapPicture({a.x, a.y, b.x - a.x, b.y - a.y}, mappicture::size());
        }

        void routes(const MapSnapshot &map)
        {
            for (int pass = 0; pass < 2; ++pass) // the dark edges first: roads two routes share stay clean
                for (const auto &route : map.routes)
                {
                    const float w = u(std::clamp(5.0f + g_zoom * 5.0f, 6.0f, 11.0f) + (pass ? 0.0f : 5.0f));
                    const core::Color color = rgb(pass ? route.color : 0x000000);
                    for (size_t i = 0; i < route.points.size(); ++i)
                    {
                        const Point b = toPixel({route.points[i].x, route.points[i].y});
                        circle(b.x, b.y, w * 0.5f, color);
                        if (!i)
                            continue;
                        const Point a = toPixel({route.points[i - 1].x, route.points[i - 1].y});
                        line(a.x, a.y, b.x, b.y, w, color);
                    }
                }
        }

        // ---- the legend -----------------------------------------------------------------------------------------------
        struct Row
        {
            enum Kind { Collectables, Empires, Marks } kind;
            std::string name, value;
            const MapMark *mark = nullptr; // the first one
            std::vector<Point> places;     // the nearest to the player first
        };

        std::vector<Row> legendRows(const MapSnapshot &map)
        {
            std::vector<Row> rows;
            const char *off = tr("Hidden");
            if (map.kinds.size() == 3)
                rows.push_back({Row::Collectables, tr("Collectables"), map.kind < 0 ? off : map.kinds[size_t(map.kind)]});
            for (const auto &p : map.places)
                rows.back().places.push_back({p.x, p.y});
            if (!map.empires.empty())
            {
                rows.push_back({Row::Empires, tr("Empires"), map.empiresShown ? tr("Shown") : off});
                if (map.empiresShown)
                    for (const MapEmpire &e : map.empires)
                        rows.back().places.push_back({e.x, e.y});
            }
            const size_t first = rows.size();
            for (const MapMark &m : map.marks)
            {
                auto same = [&](const Row &r) { return r.mark && r.mark->sprite == m.sprite && r.mark->target == m.target && r.name == m.name && (m.sprite || r.mark->color == m.color); };
                auto it = std::find_if(rows.begin() + std::ptrdiff_t(first), rows.end(), same);
                if (it == rows.end())
                    it = rows.insert(rows.end(), {Row::Marks, m.name, "", &m});
                it->places.push_back({m.x, m.y});
            }
            for (Row &r : rows)
            {
                std::stable_sort(r.places.begin(), r.places.end(), [&](Point a, Point b) {
                    return std::hypot(a.x - map.playerX, a.y - map.playerY) < std::hypot(b.x - map.playerX, b.y - map.playerY);
                });
                if (r.kind == Row::Marks && r.places.size() > 1)
                    r.value = std::to_string(r.places.size());
            }
            return rows;
        }

        void showPlace(const Row &row, int place)
        {
            if (row.places.empty())
                return;
            g_place = (place + int(row.places.size())) % int(row.places.size());
            moveTo(row.places[size_t(g_place)]);
            g_zoomTo = std::max(g_zoomTo, 0.8f);
        }

        void change(const MapSnapshot &map, const Row &row, int way, vcs::menu::MapSource &source)
        {
            if (row.kind == Row::Collectables)
                source.showKind((map.kind + 1 + way + 4) % 4 - 1);
            else if (row.kind == Row::Empires)
                source.showEmpires(!map.empiresShown);
        }

        Rect legendBox() { return box(kLegendX - 520 * (1 - g_legendIn), kLegendY, kLegendW, kLegendH); }

        void legend(const MapSnapshot &map, const std::vector<Row> &rows, vcs::menu::MapSource &source, bool pointing)
        {
            if (g_legendIn <= 0.01f || rows.empty())
                return;
            const float height = std::min(kLegendH, 58 + float(rows.size()) * kLegendRow + 12);
            pushOpacity(g_legendIn);
            pushOffset(whole(u(-520 * (1 - g_legendIn))), 0);
            rect(box(kLegendX, kLegendY, kLegendW, height), rgb(kPanel, 222), Corners(u(6)));
            text(kFontDisplay, 25, box(kLegendX + 20, kLegendY + 6, 340, 48), rgb(kWhite), tr("LEGEND"));
            const float room = height - 58 - 12, most = std::max(0.0f, float(rows.size()) * kLegendRow - room);
            if (g_row >= 0)
                g_legendScroll = std::clamp(g_legendScroll, float(g_row + 1) * kLegendRow - room, float(g_row) * kLegendRow);
            if (pointing && platform::input.wheel != 0)
                g_legendScroll -= platform::input.wheel * kLegendRow;
            g_legendScroll = std::clamp(g_legendScroll, 0.0f, most);
            const Rect list = box(kLegendX, kLegendY + 58, kLegendW, room);
            pushClip(list);
            for (int i = 0; i < int(rows.size()); ++i)
            {
                const Row &row = rows[size_t(i)];
                const float y = kLegendY + 58 + float(i) * kLegendRow - g_legendScroll;
                const Rect r = box(kLegendX + 8, y, kLegendW - 16, kLegendRow);
                if (y > kLegendY + height || y + kLegendRow < kLegendY + 58)
                    continue;
                const bool on = i == g_row, over = pointing && hovered(r) && hovered(list);
                if (on)
                    selection(r);
                else if (over)
                    rect(r, rgb(kWhite, 22));
                const Point c{ux(kLegendX + 38), uy(y + kLegendRow * 0.5f)};
                if (row.kind == Row::Collectables)
                    icon(c, 16, map.kind < 0 ? 50 : map.kindSprite);
                else if (row.kind == Row::Empires)
                    icon(c, 16, 29);
                else if (row.mark->sprite)
                    icon(c, 16, row.mark->sprite, row.mark->sprite == kTargetIcon ? kTargetColor : kWhite);
                else
                    coloured(c, 9, *row.mark);
                const core::Color ink = rgb(on ? kInk : kWhite), dim = on ? rgb(kInk, 190) : rgb(kMuted);
                const float end = kLegendX + kLegendW - 22, w = row.value.empty() ? 0 : std::min(width(kFontBody, 21, row.value), 215.0f);
                text(kFontBody, 23, box(kLegendX + 68, y, end - w - 10 - kLegendX - 68, kLegendRow), ink, row.name);
                text(kFontBody, 21, box(end - w - 4, y, w + 4, kLegendRow), dim, row.value, ui::Align::Right);
                if (over && platform::input.pressed[platform::kMouseLeft])
                {
                    if (row.kind != Row::Marks)
                    {
                        g_row = i;
                        change(map, row, 1, source);
                    }
                    else
                    {
                        const bool again = g_row == i;
                        g_row = i;
                        showPlace(row, again ? g_place + 1 : 0);
                    }
                }
            }
            popClip();
            popOffset();
            popOpacity();
        }

        // ---- what is under the pointer --------------------------------------------------------------------------------
        void note(Point p, float above, const std::string &name)
        {
            if (name.empty())
                return;
            const float w = u(width(kFontSemibold, 23, name) + 28), h = u(38);
            const float x = std::clamp(p.x - w * 0.5f, ux(12), ux(1908) - w), y = std::max(p.y - u(above) - h, uy(kBarH + 6));
            rect({x, y, w, h}, rgb(kInk, 236), Corners(u(6)));
            text(kFontSemibold, 23, {x, y, w, h}, rgb(kWhite), name, ui::Align::Centre);
        }

        void empireCard(Point p, const MapSnapshot &map, const MapEmpire &e)
        {
            const std::string *values[3] = {&e.owner, &e.size, &e.business};
            float labels = 0, texts = 0;
            for (int i = 0; i < 3; ++i)
            {
                labels = std::max(labels, width(kFontBody, 22, map.empireLabels[i]));
                texts = std::max(texts, width(kFontSemibold, 22, *values[i]));
            }
            const float w = u(labels + texts + 60), h = u(3 * 34 + 24);
            float x = p.x + u(34), y = p.y - h * 0.5f;
            if (x + w > ux(1908))
                x = p.x - u(34) - w;
            y = std::clamp(y, uy(kBarH + 8), uy(1000) - h);
            rect({x, y, w, h}, rgb(kInk, 238), Corners(u(6)));
            rect({x, y, u(4), h}, rgb(e.color), Corners(u(2)));
            for (int i = 0; i < 3; ++i)
            {
                const float line = y + u(12 + 34 * float(i));
                text(kFontBody, 22, {x + u(20), line, u(labels + 4), u(34)}, rgb(kMuted), map.empireLabels[i]);
                text(kFontSemibold, 22, {x + u(40 + labels), line, u(texts + 8), u(34)}, rgb(kWhite), *values[i]);
            }
        }

        void empire(Point p, float r, const MapEmpire &e)
        {
            if (e.attacked)
            {
                const float t = float(std::fmod(ui::state.time, 1.2) / 1.2);
                circle(p.x, p.y, u(r + 26 * t), rgb(0xFF484D, uint8_t(150 * (1 - t))));
            }
            icon(p, r + 2, e.sprite, e.color);
            const Rect bar{p.x + u(r + 5), p.y - u(r), u(5), u(r * 2)};
            rect({bar.x - u(1.5f), bar.y - u(1.5f), bar.w + u(3), bar.h + u(3)}, rgb(kInk), Corners(u(3)));
            rect({bar.x, bar.y + bar.h * (1 - e.health), bar.w, bar.h * e.health}, rgb(0xFF484D), Corners(u(2)));
        }
    }

    bool mapReady() { return mappicture::exists(); }

    void mapOpened(vcs::menu::MapSource *source)
    {
        g_map.reset();
        g_placed = g_pressed = g_dragging = g_held = g_mouse = false;
        g_row = -1;
        g_place = 0;
        g_legendScroll = 0;
        g_zone.clear();
        if (source)
            source->opened();
    }

    bool mapPage(Rect window, const Nav &nav, vcs::menu::MapSource *source, float enter)
    {
        if (!source)
            return !nav.back;
        if (std::shared_ptr<const MapSnapshot> now = source->now())
            g_map = std::move(now);
        static const MapSnapshot kEmpty;
        const MapSnapshot &map = g_map ? *g_map : kEmpty;
        if (g_map && !g_placed) // it comes in towards the player
        {
            g_placed = true;
            moveTo({map.playerX, map.playerY}, true);
            g_zoomTo = std::max(g_zoomTo, kFirst);
            g_zoom = g_zoomTo * 0.72f;
        }
        const std::vector<Row> rows = legendRows(map);
        g_row = std::min(g_row, int(rows.size()) - 1);

        // ---- what the player does ----
        const platform::Input &in = platform::input;
        const float dt = ui::state.dt;
        const Point mouse{in.mouseX, in.mouseY}, middle{ux(kMidX), uy(kMidY)};
        const float legendH = std::min(kLegendH, 58 + float(rows.size()) * kLegendRow + 12);
        const Rect legendRect = legendBox();
        const bool overLegend = g_legend && !rows.empty() && hovered({legendRect.x, legendRect.y, legendRect.w, u(legendH)});
        const bool overMap = in.mouseInside && !overLegend && in.mouseY > uy(kBarH) && in.mouseY < uy(1004);
        if (in.mouseMoved || in.pressed[platform::kMouseLeft] || in.wheel != 0)
            g_mouse = in.mouseInside;
        bool chosen = nav.accept;
        if (in.pressed[platform::kMouseLeft] && overMap)
        {
            g_pressed = true;
            g_dragging = false;
            g_press = g_last = mouse;
        }
        if (g_pressed && in.down[platform::kMouseLeft])
        {
            if (std::hypot(mouse.x - g_press.x, mouse.y - g_press.y) > std::max(4.0f, u(5)))
            {
                g_dragging = true;
                g_row = -1;
            }
            if (g_dragging)
            {
                moveTo({g_at.x - (mouse.x - g_last.x) / u(g_zoom), g_at.y + (mouse.y - g_last.y) / u(g_zoom)}, true);
                g_last = mouse;
            }
        }
        if (g_pressed && !in.down[platform::kMouseLeft])
        {
            if (!g_dragging && overMap)
            {
                chosen = true;
                g_row = -1;
            }
            g_pressed = g_dragging = false;
        }
        if (in.wheel != 0 && overMap)
            zoomBy(std::pow(1.28f, in.wheel), mouse);
        if (nav.zoom != 0)
            zoomBy(std::exp(nav.zoom * 1.9f * dt), g_mouse && overMap ? mouse : middle);
        if (nav.panX != 0 || nav.panY != 0)
        {
            g_mouse = false;
            g_row = -1;
            const float speed = 900 / g_zoom * dt;
            moveTo({g_to.x + nav.panX * speed, g_to.y - nav.panY * speed});
        }
        if (!nav.stick && !rows.empty())
        {
            if ((nav.up || nav.down) && g_legend)
            {
                const int n = int(rows.size());
                g_row = g_row < 0 ? (nav.down ? 0 : n - 1) : (g_row + (nav.down ? 1 : n - 1)) % n;
                g_place = 0;
                g_mouse = false;
                cue(vcs::menu::Cue::Move);
                if (rows[size_t(g_row)].kind == Row::Marks)
                    showPlace(rows[size_t(g_row)], 0);
            }
            if ((nav.left || nav.right) && g_row >= 0)
            {
                g_mouse = false;
                cue(rows[size_t(g_row)].kind == Row::Marks ? vcs::menu::Cue::Move : vcs::menu::Cue::Confirm);
                if (rows[size_t(g_row)].kind == Row::Marks)
                    showPlace(rows[size_t(g_row)], g_place + (nav.right ? 1 : -1));
                else
                    change(map, rows[size_t(g_row)], nav.right ? 1 : -1, *source);
            }
        }

        // ---- the view ----
        ui::animate(g_legendIn, g_legend ? 1.0f : 0.0f, 14.0f);
        const Point from = g_at;
        const float fromZoom = g_zoom;
        // by its logarithm, until a corner of the window is a small part of a pixel from its place
        const float left = std::log(g_zoomTo / g_zoom);
        if (ui::state.motion <= 0 || std::fabs(left) < 0.0001f)
            g_zoom = g_zoomTo;
        else
        {
            g_zoom *= std::exp(left * (1 - std::exp(-13.0f * dt)));
            ui::keepAnimating();
        }
        if (g_held)
        {
            const Point under = toWorld(g_heldPixel);
            moveTo({g_at.x + g_heldAt.x - under.x, g_at.y + g_heldAt.y - under.y}, true);
            g_held = g_zoom != g_zoomTo; // (moveTo let go of it)
        }
        else
        {
            const float close = 0.05f / g_zoom; // units: there
            for (auto [at, to] : {std::pair{&g_at.x, g_to.x}, std::pair{&g_at.y, g_to.y}})
                if (std::fabs(to - *at) > close)
                {
                    *at += (to - *at) * (1 - std::exp(-13.0f * dt));
                    ui::keepAnimating();
                }
                else
                    *at = to;
        }

        if (g_dragging || g_zoom != fromZoom || g_at.x != from.x || g_at.y != from.y)
            g_still = 0;
        else
            ui::animate(g_still, 1.0f, 12.0f);

        // ---- the picture, the marks ----
        pushClip({window.x, uy(kBarH), window.w, window.bottom() - uy(kBarH)});
        city();
        const Point pointer = g_mouse ? mouse : middle;
        const bool points = !g_mouse || overMap;
        const float scale = std::clamp(0.72f + g_zoom * 0.32f, 0.8f, 1.12f);
        const MapMark *under = nullptr, *target = nullptr;
        const MapEmpire *underEmpire = nullptr;
        const vcs::menu::MapPoint *underPlace = nullptr;
        float nearest = u(24);
        auto pointsAt = [&](Point p) {
            const float d = std::hypot(p.x - pointer.x, p.y - pointer.y);
            if (!points || d > nearest)
                return false;
            nearest = d;
            return true;
        };
        pushOpacity(enter);
        routes(map);
        for (const vcs::menu::MapPoint &c : map.places)
        {
            const Point p = toPixel({c.x, c.y});
            icon(p, 18 * scale, map.kindSprite);
            if (pointsAt(p))
                underPlace = &c;
        }
        if (map.empiresShown)
            for (const MapEmpire &e : map.empires)
            {
                const Point p = toPixel({e.x, e.y});
                empire(p, 16 * scale, e);
                if (pointsAt(p))
                    underEmpire = &e;
            }
        for (const MapMark &m : map.marks)
        {
            if (m.target)
            {
                target = &m;
                continue;
            }
            const Point p = toPixel({m.x, m.y});
            m.sprite ? icon(p, 20 * scale, m.sprite, m.sprite == kTargetIcon ? kTargetColor : kWhite) : coloured(p, 12 * scale, m);
            if (pointsAt(p))
            {
                under = &m;
                underEmpire = nullptr;
                underPlace = nullptr;
            }
        }
        if (map.player)
            player(map);
        if (target)
        {
            const Point p = toPixel({target->x, target->y});
            icon(p, 20 * scale, kTargetIcon, kTargetColor);
            if (pointsAt(p))
                under = target;
        }
        const Point self = toPixel({map.playerX, map.playerY});
        if (!g_mouse && !(map.player && std::hypot(self.x - middle.x, self.y - middle.y) < u(6))) // the crosshair, not over the player's own mark
        {
            const float gap = u(9), reach = u(25), w = u(2.5f);
            for (int i = 0; i < 4; ++i)
            {
                const float dx = i == 0 ? 1.0f : i == 1 ? -1.0f : 0.0f, dy = i == 2 ? 1.0f : i == 3 ? -1.0f : 0.0f;
                line(middle.x + dx * gap, middle.y + dy * gap, middle.x + dx * reach, middle.y + dy * reach, w + u(3), rgb(kInk, 200));
                line(middle.x + dx * gap, middle.y + dy * gap, middle.x + dx * reach, middle.y + dy * reach, w, rgb(kWhite));
            }
        }
        if (under)
            note(toPixel({under->x, under->y}), 28, under->name);
        else if (underEmpire)
            empireCard(toPixel({underEmpire->x, underEmpire->y}), map, *underEmpire);
        else if (underPlace && map.kind >= 0)
            note(toPixel({underPlace->x, underPlace->y}), 26, map.kinds[size_t(map.kind)]);
        popOpacity();

        // ---- the place's name, over a shade ----
        gradient({window.x, uy(930), window.w, uy(1010) - uy(930)}, rgb(kBar, 0), rgb(kBar, 225));
        rect({window.x, uy(1010), window.w, window.bottom() - uy(1010)}, rgb(kBar, 225));
        if (g_map && points)
        {
            const Point w = toWorld(pointer);
            g_zone = map.zoneAt(w.x, w.y);
        }
        text(kFontDisplay, 38, box(32, 1006, 760, 60), rgb(kWhite), upper(g_zone));
        popClip();
        legend(map, rows, *source, overLegend);

        // ---- the footer ----
        const bool option = g_row >= 0 && rows[size_t(g_row)].kind != Row::Marks;
        const bool remove = !option && target && under == target;
        const int hit = footer({{option ? tr("CHANGE") : remove ? tr("REMOVE DESTINATION") : tr("SET DESTINATION"), "ENTER", "A"},
                                {"ZOOM", "+ -", "LT RT"},
                                {tr("MY POSITION"), "R", "Y"},
                                {tr("LEGEND"), "TAB", "X"},
                                {tr("BACK"), "ESC", "B"}});
        if (hit == 0)
            chosen = true;
        if (chosen && g_map)
            cue(vcs::menu::Cue::Confirm);
        if (chosen && option)
            change(map, rows[size_t(g_row)], 1, *source);
        else if (chosen && remove)
            source->clearTarget();
        else if (chosen && g_map)
        {
            const Point w = toWorld(points ? pointer : middle);
            if (std::fabs(w.x) <= kWorld && std::fabs(w.y) <= kWorld)
                under ? source->setTarget(under->x, under->y) : source->setTarget(w.x, w.y);
        }
        if (hit == 1)
            zoomBy(g_zoomTo >= kNear * 0.98f ? kFar / kNear : 1.6f, middle);
        if ((nav.reset || hit == 2) && map.player)
        {
            g_row = -1;
            moveTo({map.playerX, map.playerY});
        }
        if (nav.panel || hit == 3)
        {
            g_legend = !g_legend;
            g_row = -1;
            cue(vcs::menu::Cue::Confirm);
        }
        return !nav.back && hit != 4 && !in.pressed[platform::kMouseRight];
    }

    std::string mapDescribe()
    {
        char s[500];
        const MapMark *target = nullptr;
        if (g_map)
            for (const MapMark &m : g_map->marks)
                if (m.target)
                    target = &m;
        std::string route = "none"; // the destination's: its ends
        if (g_map && !g_map->routes.empty() && g_map->routes.back().points.size() > 1)
        {
            const auto &p = g_map->routes.back().points;
            route = std::to_string(p.size());
            for (const auto &e : {p.front(), p.back()})
                route += "," + std::to_string(int(std::lround(e.x))) + "," + std::to_string(int(std::lround(e.y)));
        }
        std::snprintf(s, sizeof(s), " ready=%d x=%.2f y=%.2f zoom=%.5f row=%d legend=%d marks=%zu places=%zu kind=%d empires=%zu shown=%d routes=%zu route=%s target=%s player=%.0f,%.0f zone=\"%s\"",
                      g_map ? 1 : 0, g_at.x, g_at.y, g_zoom, g_row, g_legend, g_map ? g_map->marks.size() : 0, g_map ? g_map->places.size() : 0,
                      g_map ? g_map->kind : -1, g_map ? g_map->empires.size() : 0, g_map && g_map->empiresShown,
                      g_map ? g_map->routes.size() : 0, route.c_str(),
                      target ? (std::to_string(int(std::lround(target->x))) + "," + std::to_string(int(std::lround(target->y)))).c_str() : "none",
                      g_map ? g_map->playerX : 0, g_map ? g_map->playerY : 0, g_zone.c_str());
        return s;
    }

    std::string mapList(vcs::menu::MapSource *source)
    {
        std::string out;
        if (const std::shared_ptr<const MapSnapshot> map = source ? source->now() : nullptr)
            for (const MapMark &m : map->marks)
            {
                char s[64];
                std::snprintf(s, sizeof(s), "\t%d %.1f %.1f %06X", m.sprite, m.x, m.y, m.color);
                out += (out.empty() ? "" : " | ") + m.name + s;
            }
        return out;
    }
}
