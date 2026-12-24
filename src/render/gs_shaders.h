// Compiled shaders of the presenter (shaders/present.hlsl) and the HW GS renderer (shaders/gs_draw.hlsl,
// shaders/gs_util.hlsl) for an RHI backend.
#pragma once

#include "rhi/rhi.h"

namespace render
{
    struct GsShaders
    {
        rhi::ShaderCode drawVS;
        rhi::ShaderCode worldVS;      // native VCS world draws
        rhi::ShaderCode litVS;        // native VCS lit / skinned models
        static constexpr int kSampleModes = 8;
        // [SAMPLE_MODE][dual]: the GS pixel shader built for one way of reading the texture (gs_draw.hlsl; 0: every way,
        // chosen per draw); dual: + the blend factor as the second output (Src1Alpha blending)
        rhi::ShaderCode drawPS[kSampleModes][3];
        rhi::ShaderCode quadVS;
        rhi::ShaderCode blitPS;
        rhi::ShaderCode fillColorPS;
        rhi::ShaderCode fillDepthPS;
        rhi::ShaderCode presentVS;    // the window's picture (render/presenter.cpp)
        rhi::ShaderCode presentPS;
        rhi::ShaderCode uiVS;         // Dear ImGui through the RHI (render/ui_renderer.cpp)
        rhi::ShaderCode uiPS;
        rhi::ShaderCode kitVS;        // the global menu (render/kit_renderer.cpp)
        rhi::ShaderCode kitPS;
        rhi::ShaderCode menuBlurPS;   // the game behind it (render/presenter.cpp)
        // drawPS without the depth output (SHADER_DEPTH=0): the rasterised depth, early depth rejection on
        rhi::ShaderCode drawPSNoDepth[kSampleModes][3];
        rhi::ShaderCode litInstVS;    // litVS instanced: per-instance matrices and lights (the distant proxies)
        rhi::ShaderCode dropletsVS;   // pre-HUD screen-space lens water droplets (gs_hw.cpp)
        rhi::ShaderCode dropletsPS;
        rhi::ShaderCode gpuSelfTestCS; // M1 compute->indirect GPU self-test (shaders/gpu_selftest.hlsl)
        rhi::ShaderCode gpuSelfTestVS;
        rhi::ShaderCode gpuSelfTestPS;
        rhi::ShaderCode worldArenaVS;     // M2 WorldArena bindless vertex shader (shaders/gs_draw.hlsl)
        rhi::ShaderCode worldArenaPS[kSampleModes][3][2]; // M2 WorldArena bindless PS: [SAMPLE_MODE][dual][shaderDepth]
        rhi::ShaderCode hizMip0CS;        // M3 Hi-Z depth -> mip0 compute (shaders/hiz_downsample.hlsl)
        rhi::ShaderCode hizMip0MsaaCS;    // M3 MSAA depth -> min mip0 compute
        rhi::ShaderCode hizDownsampleCS;  // M3 conservative Reversed-Z min4 mip reduction
        rhi::ShaderCode hizTailCS;        // M3 single-workgroup tail reduction (<= 4 remaining mips)
        rhi::ShaderCode gpuCullPass1CS;   // M3 Pass 1 frustum + temporal history cull (shaders/gpu_cull.hlsl)
        rhi::ShaderCode gpuCullPass2CS;   // M3 Pass 2 disocclusion re-test vs fresh Hi-Z
        rhi::ShaderCode gpuUpdateVisCS;   // M3 update persistent visibility history vs Frame N Hi-Z
        rhi::ShaderCode skinnedVS;        // Frente E GPU skinning (VcsSkinned)
        rhi::ShaderCode motionScreenVS;   // FSR 3.1 / 4.1's motion vectors (shaders/motion.hlsl)
        rhi::ShaderCode motionCameraPS;
        rhi::ShaderCode motionDepthPS;
        rhi::ShaderCode motionObjectVS;
        rhi::ShaderCode motionObjectPS;
    };

    // The backend's shaders (empty for the null backend, which never runs them).
    const GsShaders &gsShaders(rhi::Backend backend);
}
