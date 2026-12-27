// See vcs_gps.h.
//
// The roads are the traffic's path nodes, all in memory at once (docs/game-internals.md 12i). The way starts on the road next to
// the player and ends on the one next to the target - the nearest piece of road, not the nearest node - and keeps to the
// traffic's direction where a road has lanes one way only. What the traffic is kept out of - the alleys behind the houses, yards,
// the beach - is for a start or an end that lies on it.
//
// The radar's line is drawn before its blip pass FUN_00113418: over the map, under the marks and the player's arrow. The game's
// 2D has whole pixels of 640x448, in which a turning line would shake; drawHudStrip (vcs_hud.h) keeps the fractions.
#include "game/vcs_gps.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_hud.h"
#include "game/vcs_map.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_host_std.h"
#include "settings/settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <mutex>
#include <queue>
#include <string>

namespace vcs::gps
{
    namespace
    {
        using menu::MapPoint;
        using vcs_guest::rd16;
        using vcs_guest::rd32;
        using vcs_guest::rd8;
        using vcs_guest::rdf;

        constexpr uint32_t kBlipPass = 0x00113418u; // (radar)
        constexpr uint32_t kPaths = 0x00487490u, kPathLinks = 0x7BA0u;
        constexpr uint32_t kArea = 0x00489F7Cu; // 0: outdoors
        constexpr uint32_t kOptions = 0x0048F3D0u, kRadarMiddle = 0x004D3E68u, kRadarSin = 0x004D3E70u, kRadarCos = 0x004D3E74u;
        constexpr uint32_t kScaleX = 0x0048A0D8u, kScaleY = 0x0048A0DCu; // the 2D's units (480x272) to pixels
        constexpr float kArrived = 20, kShortLeg = 15, kOffRoute = 30;  // metres
        constexpr float kOnRoad = 8, kStreetNear = 100, kLongAlley = 60, kEndNear = 80;
        constexpr uint32_t kOwnColour = 0xFF0000;                       // as the game paints the destination's mark

        enum Mode { Off, InVehicle, Always };
        std::atomic<int> g_mode{Off};
        PS2Runtime::RecompiledFunction g_orig = nullptr;

        // ---- the roads ------------------------------------------------------------------------------------------------
        struct Node
        {
            float x, y, z;
            uint32_t first, count;
            bool water, off, bridge; // off: a road the traffic is kept out of; bridge: between the islands (off as well)
        };
        struct Link
        {
            uint32_t to;
            float cost, length;
            bool against; // the traffic's direction
            bool closed;  // no street: an alley, a yard, the beach
        };
        struct Roads
        {
            std::vector<Node> nodes;
            std::vector<Link> links; // by Node::first
        };

        bool readRoads(const uint8_t *ram, Roads &out)
        {
            const uint32_t paths = rd32(ram, kPaths);
            if (!vcs_guest::inRam(paths, kPathLinks + 4))
                return false;
            const uint32_t nodes = rd32(ram, paths), lanes = rd32(ram, paths + 4), lanesOf = rd32(ram, paths + 8);
            const uint32_t count = rd32(ram, paths + 0x10), links = rd32(ram, paths + kPathLinks);
            if (!count || count > 0x3FFFu || !vcs_guest::inRam(nodes, count * 10))
                return false;
            out.nodes.resize(count);
            out.links.clear();
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t at = nodes + i * 10;
                const int z = int8_t(rd8(ram, at + 4)), flags = rd16(ram, at + 8);
                out.nodes[i] = {int16_t(rd16(ram, at)) * 0.125f, int16_t(rd16(ram, at + 2)) * 0.125f, float(z < 0 ? z - 100 : z),
                                rd16(ram, at + 6), uint32_t(flags & 0xF), (flags & 0x100) != 0, (flags & 0x20) != 0, (flags & 0x40) != 0};
            }
            for (Node &n : out.nodes)
            {
                const uint32_t from = n.first;
                n.first = uint32_t(out.links.size());
                for (uint32_t k = from; k < from + n.count; ++k)
                {
                    const uint32_t to = rd16(ram, links + k * 2) & 0x3FFF;
                    if (to >= count || n.water || out.nodes[to].water)
                        continue;
                    const Node &t = out.nodes[to];
                    const uint32_t lane = lanes + rd16(ram, lanesOf + k * 2) * 4u;
                    const uint32_t toItsNode = rd8(ram, lane + 2) & 7, back = rd8(ram, lane + 2) >> 3 & 7;
                    const bool itsNode = (rd16(ram, lane) & 0x3FFF) == to;
                    const bool against = !(itsNode ? toItsNode : back) && (itsNode ? back : toItsNode);
                    const float length = std::hypot(t.x - n.x, t.y - n.y);
                    const bool off = n.off || t.off, closed = off && !n.bridge && !t.bridge;
                    out.links.push_back({to, length * (against ? 8.0f : 1.0f) * (closed ? 20.0f : off ? 1.4f : 1.0f), length, against, closed});
                }
                n.count = uint32_t(out.links.size()) - n.first;
            }
            return !out.links.empty();
        }

        struct Place // on a road: `along` 0..1 from node a to node b
        {
            uint32_t a = 0, b = 0;
            float along = 0, x = 0, y = 0;
            const Link *there = nullptr, *back = nullptr; // a to b, b to a
            float off = 0;                                // how far from what it was looked for
        };

        // Roads run over each other: a height difference counts for more than the way across. A destination of the player's has
        // no height (0), a mark may have none yet (-100). The nearest first; then those up to `more` metres farther (an avenue's
        // other side). Streets only, unless the place is on a closed road (not with `streets`) or no street is near.
        std::vector<Place> roadsNear(const Roads &roads, float x, float y, float z, float more, bool streets)
        {
            std::vector<Place> out;
            const bool height = std::fabs(z) > 0.5f && z > -99;
            float bests[2] = {1e30f, 1e30f}; // streets, closed roads
            for (uint32_t i = 0; i < roads.nodes.size(); ++i)
            {
                const Node &a = roads.nodes[i];
                for (uint32_t k = a.first; k < a.first + a.count; ++k)
                {
                    const Link &link = roads.links[k];
                    if (link.to < i)
                        continue; // (each road is there from both its ends)
                    const Node &b = roads.nodes[link.to];
                    const float dx = b.x - a.x, dy = b.y - a.y, square = dx * dx + dy * dy;
                    const float t = square > 0 ? std::clamp(((x - a.x) * dx + (y - a.y) * dy) / square, 0.0f, 1.0f) : 0.0f;
                    const float px = a.x + dx * t, py = a.y + dy * t;
                    const float up = height ? std::max(0.0f, std::fabs(a.z + (b.z - a.z) * t - z) - 2) * 10 : 0.0f;
                    const float d = (px - x) * (px - x) + (py - y) * (py - y) + up * up;
                    float &best = bests[link.closed];
                    if (const float off = std::sqrt(d); off <= best + more)
                    {
                        best = std::min(best, off);
                        out.push_back({i, link.to, t, px, py, &link, nullptr, off});
                    }
                }
            }
            const bool closed = bests[1] < bests[0] && ((bests[1] <= kOnRoad && !streets) || bests[0] > kStreetNear);
            const float best = bests[closed];
            std::erase_if(out, [&](const Place &p) { return p.there->closed != closed; });
            std::sort(out.begin(), out.end(), [](const Place &a, const Place &b) { return a.off < b.off; });
            while (!out.empty() && out.back().off > best + more)
                out.pop_back();
            for (Place &p : out)
                for (uint32_t k = roads.nodes[p.b].first, e = k + roads.nodes[p.b].count; k < e; ++k)
                    if (roads.links[k].to == p.a)
                        p.back = &roads.links[k];
            return out;
        }

        struct Way
        {
            std::vector<MapPoint> points;
            float length = 0, against = 0, closed = 0; // metres; closed: on roads that are no street
            bool arrives = false;
        };

        Way findWay(const Roads &roads, const map::Trip &trip, float x, float y, float z, bool streets = false)
        {
            Way way;
            const std::vector<Place> starts = roadsNear(roads, trip.x, trip.y, trip.z, 0, streets),
                                     ends = roadsNear(roads, x, y, z, 22, streets);
            if (starts.empty() || ends.empty())
                return way;
            const Place &from = starts.front();
            const uint32_t n = uint32_t(roads.nodes.size());
            constexpr float kNone = 1e30f;
            std::vector<float> cost(n, kNone);
            std::vector<int32_t> before(n, -1);
            using Item = std::pair<float, uint32_t>;
            std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
            const Node &a = roads.nodes[from.a], &b = roads.nodes[from.b];
            // in a vehicle, setting off backwards costs a turn
            const float ahead = trip.vehicle ? (b.x - a.x) * trip.forwardX + (b.y - a.y) * trip.forwardY : 0.0f;
            const float costB = from.there->cost * (1 - from.along) + (ahead < 0 ? 40.0f : 0.0f);
            const float costA = (from.back ? from.back->cost : from.there->length) * from.along + (ahead > 0 ? 40.0f : 0.0f);
            cost[from.a] = costA;
            cost[from.b] = std::min(cost[from.b], costB);
            open.push({cost[from.a], from.a});
            open.push({cost[from.b], from.b});
            uint32_t nearest = from.a;
            float nearestD = kNone;
            while (!open.empty())
            {
                const auto [c, at] = open.top();
                open.pop();
                if (c > cost[at])
                    continue;
                const Node &node = roads.nodes[at];
                const bool street = std::any_of(roads.links.begin() + node.first, roads.links.begin() + node.first + node.count,
                                                [](const Link &l) { return !l.closed; });
                if (const float d = std::hypot(node.x - x, node.y - y); street && d < nearestD)
                {
                    nearestD = d;
                    nearest = at;
                }
                for (uint32_t k = node.first; k < node.first + node.count; ++k)
                {
                    const Link &link = roads.links[k];
                    if (c + link.cost < cost[link.to])
                    {
                        cost[link.to] = c + link.cost;
                        before[link.to] = int32_t(at);
                        open.push({cost[link.to], link.to});
                    }
                }
            }
            Place to = ends.front();
            float best = kNone;
            uint32_t last = nearest; // (another part of the map: as near as the roads go)
            bool direct = false;
            for (const Place &end : ends)
            {
                auto offer = [&](float c, uint32_t node, bool same) {
                    c += (end.off - ends.front().off) * 2;
                    if (c >= best)
                        return;
                    best = c;
                    to = end;
                    last = node;
                    direct = same;
                };
                if (cost[end.a] < kNone)
                    offer(cost[end.a] + end.there->cost * end.along, end.a, false);
                if (cost[end.b] < kNone)
                    offer(cost[end.b] + (end.back ? end.back->cost : end.there->length) * (1 - end.along), end.b, false);
                if (const float part = end.along - from.along; from.a == end.a && from.b == end.b) // on the same piece of road
                    offer(part >= 0 ? from.there->cost * part + (ahead < 0 ? 40.0f : 0.0f)
                                    : -part * (from.back ? from.back->cost : from.there->length) + (ahead > 0 ? 40.0f : 0.0f), end.a, true);
            }
            way.arrives = best < kNone;
            if (std::hypot(from.x - trip.x, from.y - trip.y) <= kShortLeg)
                way.points.push_back({trip.x, trip.y});
            way.points.push_back({from.x, from.y});
            if (!direct)
            {
                std::vector<uint32_t> nodes;
                for (int32_t at = int32_t(last); at >= 0; at = before[size_t(at)])
                    nodes.push_back(uint32_t(at));
                std::reverse(nodes.begin(), nodes.end());
                for (size_t i = 0; i < nodes.size(); ++i)
                {
                    const Node &node = roads.nodes[nodes[i]];
                    way.points.push_back({node.x, node.y});
                    if (i)
                        for (uint32_t k = roads.nodes[nodes[i - 1]].first, e = k + roads.nodes[nodes[i - 1]].count; k < e; ++k)
                            if (roads.links[k].to == nodes[i])
                            {
                                way.against += roads.links[k].against ? roads.links[k].length : 0;
                                way.closed += roads.links[k].closed ? roads.links[k].length : 0;
                            }
                }
            }
            if (way.arrives)
            {
                way.points.push_back({to.x, to.y});
                if (std::hypot(to.x - x, to.y - y) <= kOnRoad) // (farther, the line would run into the houses)
                    way.points.push_back({x, y});
            }
            for (size_t i = 1; i < way.points.size(); ++i)
                way.length += std::hypot(way.points[i].x - way.points[i - 1].x, way.points[i].y - way.points[i - 1].y);
            if (!streets && (!way.arrives || way.closed > kLongAlley)) // a long way between houses: from and to the street beside them
                if (Way other = findWay(roads, trip, x, y, z, true); other.arrives && (!way.arrives || other.closed < way.closed))
                    return other;
            return way;
        }

        // ---- where to -------------------------------------------------------------------------------------------------
        // Marks that no road leads to the right side of; found by olaftnt.
        struct End
        {
            float x, y, radius, toX, toY, toZ;
        };
        constexpr End kEnds[] = {{-1648.87f, -261.00f, 25, -1733.14f, -314.18f, 14.71f}}; // Soldier: the barracks, a walled yard

        // The player's own destination, and one of the mission's marks: the nearest, but not another at every step.
        void choose(const map::Trip &trip, const map::Goal *&own, const map::Goal *&mission, uint32_t &kept)
        {
            float best = 1e30f, keptD = 1e30f;
            const map::Goal *keptGoal = nullptr;
            for (const map::Goal &g : trip.goals)
            {
                const float d = std::hypot(g.x - trip.x, g.y - trip.y);
                if (g.own)
                {
                    own = &g;
                    continue;
                }
                if (d < best)
                {
                    best = d;
                    mission = &g;
                }
                if (g.mark == kept)
                {
                    keptD = d;
                    keptGoal = &g;
                }
            }
            if (keptGoal && keptD * 0.75f < best)
                mission = keptGoal;
            kept = mission ? mission->mark : ~0u;
        }

        Way wayTo(const Roads &roads, const map::Trip &trip, const map::Goal &g)
        {
            for (const End &e : kEnds)
                if (!g.own && std::hypot(g.x - e.x, g.y - e.y) <= e.radius)
                    return findWay(roads, trip, e.toX, e.toY, e.toZ);
            return findWay(roads, trip, g.x, g.y, g.z);
        }

        // ---- the radar ------------------------------------------------------------------------------------------------
        struct Shown // game thread
        {
            bool have = false;
            uint32_t mark = 0;
            float x = 0, y = 0;
            std::chrono::steady_clock::time_point at{};
            Way way;
        };
        Shown g_own, g_mission;
        uint32_t g_kept = ~0u;
        std::mutex g_mutex;
        std::string g_said[2] = {"none", "none"}; // for the `gps` command

        // the way's part still ahead: from the place on it nearest to the player. Returns how far off it they are.
        float ahead(const Way &way, const map::Trip &trip, std::vector<MapPoint> &out)
        {
            float best = 1e30f;
            size_t at = 0;
            MapPoint on;
            for (size_t i = 0; i + 1 < way.points.size() && i < 16; ++i)
            {
                const MapPoint a = way.points[i], b = way.points[i + 1];
                const float dx = b.x - a.x, dy = b.y - a.y, square = dx * dx + dy * dy;
                const float t = square > 0 ? std::clamp(((trip.x - a.x) * dx + (trip.y - a.y) * dy) / square, 0.0f, 1.0f) : 0.0f;
                const MapPoint p{a.x + dx * t, a.y + dy * t};
                if (const float d = std::hypot(p.x - trip.x, p.y - trip.y); d < best)
                {
                    best = d;
                    at = i;
                    on = p;
                }
            }
            out.clear();
            if (best >= 1e30f)
                return best;
            out.push_back(best <= kShortLeg ? MapPoint{trip.x, trip.y} : on);
            if (best > 1 && best <= kShortLeg)
                out.push_back(on);
            out.insert(out.end(), way.points.begin() + std::ptrdiff_t(at) + 1, way.points.end());
            return best;
        }

        void refresh(const uint8_t *ram, Shown &s, const map::Trip &trip, const map::Goal *goal, std::vector<MapPoint> &points)
        {
            points.clear();
            std::string said = "none";
            const auto now = ps2x::hostNow();
            if (!goal || std::hypot(goal->x - trip.x, goal->y - trip.y) < kArrived)
                s.have = false;
            else
            {
                const auto since = now - s.at;
                const bool moved = !s.have || s.mark != goal->mark || std::hypot(goal->x - s.x, goal->y - s.y) > 5;
                const bool lost = !moved && ahead(s.way, trip, points) > kOffRoute;
                if (moved ? !s.have || since > std::chrono::milliseconds(200) : since > std::chrono::milliseconds(lost ? 200 : 1000))
                {
                    Roads roads;
                    s.way = readRoads(ram, roads) ? wayTo(roads, trip, *goal) : Way{};
                    s.have = true;
                    s.mark = goal->mark;
                    s.x = goal->x;
                    s.y = goal->y;
                    s.at = now;
                    char text[240];
                    const MapPoint first = s.way.points.empty() ? MapPoint{} : s.way.points.front();
                    const MapPoint last = s.way.points.empty() ? MapPoint{} : s.way.points.back();
                    std::snprintf(text, sizeof(text), "points=%zu length=%.0f against=%.0f closed=%.0f arrives=%d from=%.1f,%.1f to=%.1f,%.1f goal=%.1f,%.1f",
                                  s.way.points.size(), s.way.length, s.way.against, s.way.closed, s.way.arrives, first.x, first.y, last.x, last.y,
                                  goal->x, goal->y);
                    said = text;
                }
                else
                    said.clear(); // as before
                ahead(s.way, trip, points);
            }
            if (!said.empty())
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_said[&s == &g_mission] = std::move(said);
            }
        }

        // The part of a-b in the circle of radius r about 0, 0; false: none.
        bool inCircle(MapPoint &a, MapPoint &b, float r)
        {
            const float dx = b.x - a.x, dy = b.y - a.y, A = dx * dx + dy * dy, B = a.x * dx + a.y * dy, C = a.x * a.x + a.y * a.y - r * r;
            const float root = B * B - A * C;
            if (A < 1e-12f || root <= 0)
                return false;
            const float s = std::sqrt(root), t0 = std::max(0.0f, (-B - s) / A), t1 = std::min(1.0f, (-B + s) / A);
            if (t0 >= t1)
                return false;
            const MapPoint o = a;
            a = {o.x + dx * t0, o.y + dy * t0};
            b = {o.x + dx * t1, o.y + dy * t1};
            return true;
        }

        // A line through `p` (pixels of the 640x448 picture), `half` thick to each side with an edge fading over `soft`: three
        // bands of a strip, their joints on the corners' bisectors.
        void addLine(std::vector<std::vector<HudVertex>> &strips, const std::vector<MapPoint> &p, float half, float soft, uint32_t colour, float alpha)
        {
            constexpr float kSquare = 448.0f / 480.0f; // a pixel's width in its heights, shown at 4:3
            const size_t n = p.size();
            if (n < 2)
                return;
            std::vector<MapPoint> across(n);
            for (size_t i = 0; i < n; ++i)
            {
                auto normal = [&](size_t from) {
                    const float dx = (p[from + 1].x - p[from].x) * kSquare, dy = p[from + 1].y - p[from].y, d = std::max(1e-6f, std::hypot(dx, dy));
                    return MapPoint{-dy / d, dx / d};
                };
                const MapPoint a = normal(i ? i - 1 : 0), b = normal(i + 1 < n ? i : n - 2);
                MapPoint m{a.x + b.x, a.y + b.y};
                const float d = std::hypot(m.x, m.y);
                m = d < 0.05f ? b : MapPoint{m.x / d, m.y / d};
                const float longer = std::min(1.6f, 1 / std::max(0.1f, m.x * b.x + m.y * b.y)); // (a hairpin's corner is cut)
                across[i] = {m.x * longer / kSquare, m.y * longer};
            }
            const uint8_t r = uint8_t(colour >> 16), g = uint8_t(colour >> 8), b = uint8_t(colour), full = uint8_t(std::lround(255 * alpha));
            const float at[4] = {-half - soft, -half, half, half + soft};
            const uint8_t alphas[4] = {0, full, full, 0};
            for (int band = 0; band < 3; ++band)
            {
                std::vector<HudVertex> strip;
                for (size_t i = 0; i < n; ++i)
                    for (int side = band; side < band + 2; ++side)
                        strip.push_back({p[i].x + across[i].x * at[side], p[i].y + across[i].y * at[side], r, g, b, alphas[side]});
                strips.push_back(std::move(strip));
            }
        }

        void drawOn(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime, uint32_t radar)
        {
            const int mode = g_mode.load(std::memory_order_relaxed);
            if (mode == Off || !vcs_guest::inRam(radar, 0x1B10u) || rd32(ram, kArea))
                return;
            const bool pause = rd8(ram, radar + 0x1AD9u) != 0; // the game's own pause map
            const map::Trip trip = map::trip(ram);
            if (!trip.player || (mode == InVehicle && !trip.vehicle && !pause))
                return;
            const map::Goal *own = nullptr, *mission = nullptr;
            choose(trip, own, mission, g_kept);
            std::vector<MapPoint> points[2];
            refresh(ram, g_mission, trip, mission, points[0]);
            refresh(ram, g_own, trip, own, points[1]);

            const float range = rdf(ram, radar + 0x1AC8u), sx = rdf(ram, kScaleX), sy = rdf(ram, kScaleY);
            const float midX = rdf(ram, kRadarMiddle), midY = rdf(ram, kRadarMiddle + 4), sine = rdf(ram, kRadarSin), cosine = rdf(ram, kRadarCos);
            const bool wide = rd32(ram, rd32(ram, kOptions) + 0x30u) != 0; // the game's own 16:9
            if (!(range > 1) || !(sx > 0.1f) || !(sy > 0.1f))
                return;
            auto pixel = [&](MapPoint p) { // FUN_00114758
                if (pause)
                {
                    const float zoom = rdf(ram, radar + 0x1AE4u) * 0.56f;
                    return MapPoint{(rdf(ram, radar + 0x1ADCu) + (p.x + 0.42561f) * zoom * (wide ? 1.0f : 4.0f / 3.0f)) * sx,
                                    (rdf(ram, radar + 0x1AE0u) - (p.y + 0.1166f) * zoom) * sy};
                }
                const float w = wide ? 48.0f : 64.0f;
                return MapPoint{(28 + w * 0.5f * (1 + p.x)) * sx, (204 + 24 * (1 - p.y)) * sy};
            };
            const float alpha = pause ? 1.0f : float(rd8(ram, radar + 0x1AD0u)) / 255.0f;
            std::vector<std::vector<HudVertex>> strips;
            for (int i = 0; i < 2; ++i)
            {
                std::vector<std::vector<MapPoint>> lines(1); // its pieces inside the circle
                for (size_t k = 0; k + 1 < points[i].size(); ++k)
                {
                    auto toRadar = [&](MapPoint w) { // FUN_00114C98
                        const float x = (w.x - midX) / range, y = (w.y - midY) / range;
                        return MapPoint{cosine * x + sine * y, cosine * y - sine * x};
                    };
                    MapPoint a = toRadar(points[i][k]), b = toRadar(points[i][k + 1]);
                    const MapPoint wanted = b;
                    if ((!pause && !inCircle(a, b, 0.965f)) || std::hypot(b.x - a.x, b.y - a.y) < 1e-4f)
                        continue;
                    const MapPoint pa = pixel(a), pb = pixel(b);
                    if (lines.back().empty())
                        lines.back().push_back(pa);
                    else if (std::hypot(lines.back().back().x - pa.x, lines.back().back().y - pa.y) > 0.3f)
                        lines.push_back({pa});
                    lines.back().push_back(pb);
                    if (b.x != wanted.x || b.y != wanted.y)
                        lines.emplace_back();
                }
                const uint32_t colour = i ? kOwnColour : mission ? mission->color : 0;
                for (const auto &line : lines)
                    addLine(strips, line, 1.9f, 0.35f, 0x000000, alpha * 0.75f);
                for (const auto &line : lines)
                    addLine(strips, line, 1.15f, 0.3f, colour, alpha);
            }
            if (!strips.empty())
                drawHudStrips(ram, ctx, runtime, strips, pause);
        }

        PS2_GUEST_CC void blipPass(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const R5900Context saved = *ctx;
            drawOn(ram, ctx, runtime, GPR_U32(ctx, 4));
            if (g_checkpointUnwind || runtime->isStopRequested())
                return;
            *ctx = saved;
            g_orig(ram, ctx, runtime);
        }
    }

    std::vector<menu::MapRoute> routes(uint8_t *ram)
    {
        std::vector<menu::MapRoute> out;
        Roads roads;
        if (g_mode.load(std::memory_order_relaxed) == Off || rd32(ram, kArea))
            return out;
        const map::Trip trip = map::trip(ram);
        if (!trip.player || trip.goals.empty() || !readRoads(ram, roads))
            return out;
        const map::Goal *own = nullptr, *mission = nullptr;
        uint32_t kept = g_kept;
        choose(trip, own, mission, kept);
        for (const map::Goal *g : {mission, own})
            if (g && std::hypot(g->x - trip.x, g->y - trip.y) >= kArrived)
                out.push_back({g->own ? kOwnColour : g->color, wayTo(roads, trip, *g).points});
        return out;
    }

    bool arrived(const uint8_t *ram)
    {
        // The destinations the player has been away from, and from the way's end: one set right here is no arrival yet.
        static uint32_t left = 0, leftEnd = 0;
        if (g_mode.load(std::memory_order_relaxed) == Off || rd32(ram, kArea))
            return false;
        const map::Trip trip = map::trip(const_cast<uint8_t *>(ram));
        const auto own = std::find_if(trip.goals.begin(), trip.goals.end(), [](const map::Goal &g) { return g.own; });
        if (!trip.player || own == trip.goals.end())
            return false;
        const bool there = std::hypot(own->x - trip.x, own->y - trip.y) < kArrived;
        if (!there)
            left = own->mark;
        bool atEnd = false;
        if (g_own.have && g_own.mark == own->mark && g_own.way.arrives) // off the road: where the way ends, unless that is far from it
        {
            const MapPoint end = g_own.way.points.back();
            atEnd = std::hypot(end.x - trip.x, end.y - trip.y) < kArrived;
            if (!atEnd)
                leftEnd = own->mark;
            atEnd = atEnd && std::hypot(end.x - own->x, end.y - own->y) < kEndNear;
        }
        return (there && left == own->mark) || (atEnd && leftEnd == own->mark);
    }

    void registerSettings()
    {
        settings::Spec s;
        s.key = "enhance.gps_route";
        s.page = "Enhancements";
        s.section = "Radar";
        s.label = "GPS route";
        s.help = "A line along the roads to the destination you set on the map and to the mission's mark, on the radar and the "
                 "map. In a vehicle: on the radar only while you are in one. The destination is taken off when you get there.";
        s.type = settings::Type::Choice;
        s.choices = {{"Off", Off}, {"In a vehicle", InVehicle}, {"Always", Always}};
        s.defaultValue = Off;
        s.env = "VCS_GPS";
        s.onChange = [](int v) { g_mode.store(v, std::memory_order_relaxed); };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        vcs_hook::replace(runtime, kBlipPass, &blipPass, g_orig, "gps");
        // gps -> ok own <the way or none> | mission <the way or none>: as last worked out for the radar
        ps2control::addCommand("gps", [](const std::string &, ps2control::Reply reply) {
            std::lock_guard<std::mutex> lock(g_mutex);
            reply("ok own " + g_said[0] + " | mission " + g_said[1]);
        });
    }
}
