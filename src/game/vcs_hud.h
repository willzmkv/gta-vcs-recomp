// VCS 2D at the RenderWare level (vcs_hud.cpp).
#pragma once

#include <cstdint>
#include <vector>

class PS2Runtime;
struct R5900Context;

namespace vcs
{
    void installHudHooks(PS2Runtime &runtime);
    void onFrameKick(); // the frame's display list goes out: the HUD context ends
    // Widescreen, HUD "Screen edges": each HUD element squeezed towards the screen edge it sits near (any thread)
    void setHudAnchoring(bool on);
    // Widescreen: the HUD's squeeze ((4:3) / aspect; 1 = none, HUD "Stretch"), for the scope mask's side bars (any thread)
    void setHudSqueeze(float factor);
    // Triangle strips on the radar (`menu`: on the game's own pause map), one colour a vertex, drawn now, where the game draws
    // its 2D: positions in pixels of the 640x448 picture, kept to sixteenths. Game thread, from a hook; changes ctx.
    struct HudVertex
    {
        float x, y;
        uint8_t r, g, b, a; // a: 255 opaque
    };
    void drawHudStrips(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const std::vector<std::vector<HudVertex>> &strips, bool menu);
    // An Im2D packet's vertices moved to `xy` (pixels of 640x448, kept to sixteenths), marked for the renderer (kGSHwExactMark)
    bool placeExact(uint8_t *rdram, uint32_t end, const float *xy, uint32_t n, uint8_t anchor);
    uint32_t hudDrawCount(); // CHud::Draw calls drawn so far (the trainer's Hide HUD skips them)
}
