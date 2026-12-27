// The global menu's map: what the game gives it and what it asks back (game/vcs_map.h). World coordinates, metres. The
// picture itself is made from the player's disc (tools/menu_map.py).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vcs::menu
{
    struct MapMark
    {
        int sprite = 0;     // the game's radar icon; 0: a coloured one
        uint32_t color = 0; // 0xRRGGBB, of a coloured one
        int level = 0;      // of a coloured one: 1 above the player, -1 below
        float x = 0, y = 0;
        bool target = false; // the player's own destination
        std::string name;
    };

    struct MapPoint
    {
        float x = 0, y = 0;
    };

    struct MapRoute // along the roads, from the player
    {
        uint32_t color = 0; // 0xRRGGBB
        std::vector<MapPoint> points;
    };

    struct MapEmpire // a business of the empire map
    {
        float x = 0, y = 0;
        int sprite = 0;
        uint32_t color = 0;
        float health = 0;
        bool attacked = false;
        std::string owner, size, business;
    };

    struct MapZone
    {
        float low[3] = {}, high[3] = {};
        int type = 0, child = -1, next = -1;
        std::string name;
    };

    struct MapSnapshot
    {
        bool player = false;
        float playerX = 0, playerY = 0, forwardX = 0, forwardY = 1;
        std::vector<MapMark> marks; // in the order they are painted
        std::vector<MapRoute> routes;
        // the collectables whose places the player has found out: the kind shown (-1: none), the kinds' names, the places
        int kind = -1;
        std::vector<std::string> kinds;
        int kindSprite = 0;
        std::vector<MapPoint> places;
        std::vector<MapEmpire> empires;
        bool empiresShown = false; // (empty: the story has not come to them)
        std::string empireLabels[3]; // owner, size, business
        std::vector<MapZone> zones;  // [0]: the city
        std::string city;

        const std::string &zoneAt(float x, float y) const;
    };

    class MapSource
    {
    public:
        virtual ~MapSource() = default;
        virtual void opened() = 0;                               // read anew
        virtual std::shared_ptr<const MapSnapshot> now() = 0;    // null until the game has answered
        virtual void setTarget(float x, float y) = 0;            // in place of the one there is
        virtual void clearTarget() = 0;
        virtual void showKind(int kind) = 0;                     // -1: none
        virtual void showEmpires(bool on) = 0;
    };
}
