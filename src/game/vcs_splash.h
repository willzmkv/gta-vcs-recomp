// The loading screens in widescreen: a mod's wide pictures in place of the game's 4:3 ones (vcs_splash.cpp).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

class PS2Runtime;
struct R5900Context;

namespace vcs::splash
{
    // `SPLASH/<the disc's name>.png` of a mod (LOADSC0..11): any size, its shape is the file's
    struct PictureFile
    {
        std::string name, path;
        int priority = 50;
    };
    void setPictures(std::vector<PictureFile> files); // the mods on now; the next loading screen has them. Main thread

    void install(PS2Runtime &runtime);
    // Game thread: at LoadingScreen's entry; at a frame's kick (`loading`: the frame was a loading screen's)
    void onLoadingScreen(uint8_t *rdram, R5900Context *ctx);
    void onFrameKick(bool loading);

    // An RGBA picture made as wide as `aspect` (width / height) at its own height, nothing stretched: a wider one is cut at
    // the sides, a narrower one gets its background on - its edge's colours where an edge is plain, else black. artX: where
    // the picture's left edge came to be. False: no picture, or no wider than 4:3 wanted.
    bool widen(const std::vector<uint8_t> &rgba, int width, int height, float aspect, std::vector<uint8_t> &out, int &outWidth, int &artX);
}
