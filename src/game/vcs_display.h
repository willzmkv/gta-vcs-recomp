// VCS display settings applied to the game: Hor+ widescreen through the camera's view window (see vcs_display.cpp).
#pragma once

#include <cstdint>

class PS2Runtime;

namespace vcs
{
    // r = display aspect / (4:3): 1 = the original view, 4/3 = 16:9 Hor+. Any thread; applies at the next view-window set.
    void setAspectWidening(float r);
    float aspectWidening();

    // What a corona's half width is multiplied by so its glow stays round in Hor+: 1 / aspectWidening(), exactly 1 at 4:3
    // or with VCS_CORONA_ASPECT=0. For the game's own coronas (hooked here) and the far lamps' (vcs_world_hd_coronas.cpp).
    float coronaWidthFactor();

    // Car reflections (no setting: Auto, main.cpp; VCS_REFLECTIONS for one run): how the reflection map (FBP 420, 128 wide) reads the frame. 0 Original (the GS's four
    // bilinear taps per map texel), 1 Smooth (a filter over each texel's whole footprint), 2 Auto (Smooth above 1x
    // internal resolution, Original at 1x). docs/game-internals.md 6g. Any thread, any time.
    void setReflectionFilter(int mode);

    // Game thread, before CCamera::IsSphereVisible (FUN_003816F8) runs on this camera: widens its side planes to the
    // Hor+ view. Called by the display hooks' wrapper, and by any other wrapper of that function.
    void prepareSphereTest(uint8_t *rdram, uint32_t camera);

    // At start-up (applyVcs): wraps the view-window setter and the sphere test.
    void installDisplayHooks(PS2Runtime &runtime);

    // Game thread, once per game frame: keeps the game's own (anamorphic) widescreen preference off (VCS_WIDESCREEN=1
    // forces it on, =game leaves it to the game).
    void applyDisplay(uint8_t *rdram);

    // Display > Cutscene black bars: the letterbox the game draws over cutscenes (FUN_002804C8). Any thread.
    void setCutsceneBars(bool on);

    // Display > Cutscene framing: PS2 (true) keeps the 4:3 width while the camera's cinematic widescreen is on (Vert-,
    // no bars over it), Wide the Hor+ view. Any thread.
    void setCutsceneFraming(bool ps2);

    // The Moon's corners in the GS's sixteenths of a 640x448 pixel: the same width and height wherever its middle is.
    struct MoonCorners
    {
        int32_t x0, y0, x1, y1;
    };
    MoonCorners moonCorners(float x, float y, float halfW, float halfH);
}
