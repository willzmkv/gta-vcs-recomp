// What the menu kit (src/menu: the launcher's UI code built for the game) hands the renderer each frame: the draw list
// and the two atlases it samples. Plain data, so neither side sees the other's `render` / `platform` namespaces.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#include <memory>

namespace vcs::menu
{
    // One primitive, as launcher/render/draw.h's Instance (kit.cpp checks the size and offsets).
    struct KitInstance
    {
        float rect[4], uv[4], radii[4], clip[4];
        uint32_t color0, color1, border;
        uint32_t kind;
        float params[4];
    };
    static_assert(sizeof(KitInstance) == 96);

    struct MapPicture
    {
        int size = 0;
        std::vector<std::vector<uint8_t>> levels;
    };

    struct KitFrame
    {
        const KitInstance *instances = nullptr;
        size_t count = 0;
        float width = 0, height = 0; // the pixels the coordinates are in
        // glyph coverage, one byte a texel, size x size; a new generation: made again whole
        const uint8_t *glyphs = nullptr;
        int glyphSize = 0;
        uint32_t glyphGeneration = 0;
        uint64_t glyphVersion = 0; // one more with every frame that added glyphs
        int glyphDirty[4] = {};    // the part the last version changed: x0, y0, x1, y1
        // images, RGBA8 with premultiplied alpha
        const uint8_t *images = nullptr;
        int imageWidth = 0, imageHeight = 0;
        uint32_t imageGeneration = 0;
        // the map, square, the same format, each copy half the one before; none until it is read
        std::shared_ptr<const MapPicture> map;
        float blur = 0; // the game behind the menu: 0 sharp .. 1 blurred (between: coming in or going)
    };
}
