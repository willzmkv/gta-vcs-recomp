// [gta-recomp][sa] Portable spatial upscaler (FSR 1-style EASU + RCAS) in the window presenter.
// Off by default (Mode::Off): bilinear presentation as before.
#pragma once

#include "rhi/rhi.h"

#include <string>

namespace render::upscale
{
    enum class Mode : int
    {
        Off = 0,
        Fsr1 = 1,
    };

    enum class Slot : int
    {
        Window = 0,
        Capture = 1,
    };

    struct Shaders
    {
        rhi::ShaderCode vs;
        rhi::ShaderCode easuPS;
        rhi::ShaderCode rcasPS;
    };
    const Shaders &shaders(rhi::Backend backend);

    void setMode(Mode mode);
    Mode mode();
    void setSharpness(float sharpness);
    float sharpness();

    // Prepared output of stage 1 (EASU), ready for stage 2 (RCAS) inside the target pass.
    struct Prepared
    {
        rhi::Texture *texture = nullptr;
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        Slot slot = Slot::Window;
    };

    // Run stage 1 (EASU) into a scratch RT (outWidth x outHeight) when Mode::Fsr1 is active and enlarging both axes.
    // Returns false when bypassed (Off, mixed/non-enlarging axes, or pipeline/RT failure).
    bool prepare(rhi::Device &device, rhi::Texture &source, int srcWidth, int srcHeight, int outX, int outY, int outWidth,
                 int outHeight, Slot slot, Prepared &out);

    // Run stage 2 (RCAS) inside the currently bound pass onto `p` inside `targetWidth x targetHeight`.
    void draw(rhi::Device &device, const Prepared &p, int targetWidth, int targetHeight, float exposure = 1.0f);

    // Release owned RHI resources before destroying the RHI device.
    void shutdown();

    // Diagnostic summary line for the control channel (`upscale` command).
    std::string report(const std::string &extra = {});
}
