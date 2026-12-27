// See gs_shaders.h. The headers come from src/render/CMakeLists.txt: DXBC from fxc (shaders/dxbc), SPIR-V from
// tools/hlsl_spirv.py (shaders/spirv).
#include "render/gs_shaders.h"

#if defined(VCS_HAVE_D3D11) || defined(VCS_HAVE_D3D12)
using BYTE = unsigned char; // fxc's /Fh headers declare `const BYTE name[]`
#include "dxbc/gs_draw_vs.h"
#include "dxbc/gs_world_vs.h"
#include "dxbc/gs_lit_vs.h"
#include "dxbc/gs_lit_inst_vs.h"
#include "dxbc/gs_skinned_vs.h"
#include "dxbc/gs_draw_ps0.h"
#include "dxbc/gs_draw_ps0_dual.h"
#include "dxbc/gs_draw_ps0_ca.h"
#include "dxbc/gs_draw_ps1.h"
#include "dxbc/gs_draw_ps1_dual.h"
#include "dxbc/gs_draw_ps1_ca.h"
#include "dxbc/gs_draw_ps2.h"
#include "dxbc/gs_draw_ps2_dual.h"
#include "dxbc/gs_draw_ps2_ca.h"
#include "dxbc/gs_draw_ps3.h"
#include "dxbc/gs_draw_ps3_dual.h"
#include "dxbc/gs_draw_ps3_ca.h"
#include "dxbc/gs_draw_ps4.h"
#include "dxbc/gs_draw_ps4_dual.h"
#include "dxbc/gs_draw_ps4_ca.h"
#include "dxbc/gs_draw_ps5.h"
#include "dxbc/gs_draw_ps5_dual.h"
#include "dxbc/gs_draw_ps5_ca.h"
#include "dxbc/gs_draw_ps6.h"
#include "dxbc/gs_draw_ps6_dual.h"
#include "dxbc/gs_draw_ps6_ca.h"
#include "dxbc/gs_draw_ps7.h"
#include "dxbc/gs_draw_ps7_dual.h"
#include "dxbc/gs_draw_ps7_ca.h"
#include "dxbc/gs_quad_vs.h"
#include "dxbc/gs_blit_ps.h"
#include "dxbc/gs_fill_color_ps.h"
#include "dxbc/gs_fill_depth_ps.h"
#include "dxbc/present_vs.h"
#include "dxbc/present_ps.h"
#include "dxbc/ui_vs.h"
#include "dxbc/ui_ps.h"
#include "dxbc/kit_vs.h"
#include "dxbc/kit_ps.h"
#include "dxbc/menu_blur_ps.h"
#include "dxbc/droplets_vs.h"
#include "dxbc/droplets_ps.h"
#include "dxbc/gs_draw_ps0_noz.h"
#include "dxbc/gs_draw_ps0_dual_noz.h"
#include "dxbc/gs_draw_ps0_ca_noz.h"
#include "dxbc/gs_draw_ps1_noz.h"
#include "dxbc/gs_draw_ps1_dual_noz.h"
#include "dxbc/gs_draw_ps1_ca_noz.h"
#include "dxbc/gs_draw_ps2_noz.h"
#include "dxbc/gs_draw_ps2_dual_noz.h"
#include "dxbc/gs_draw_ps2_ca_noz.h"
#include "dxbc/gs_draw_ps3_noz.h"
#include "dxbc/gs_draw_ps3_dual_noz.h"
#include "dxbc/gs_draw_ps3_ca_noz.h"
#include "dxbc/gs_draw_ps4_noz.h"
#include "dxbc/gs_draw_ps4_dual_noz.h"
#include "dxbc/gs_draw_ps4_ca_noz.h"
#include "dxbc/gs_draw_ps5_noz.h"
#include "dxbc/gs_draw_ps5_dual_noz.h"
#include "dxbc/gs_draw_ps5_ca_noz.h"
#include "dxbc/gs_draw_ps6_noz.h"
#include "dxbc/gs_draw_ps6_dual_noz.h"
#include "dxbc/gs_draw_ps6_ca_noz.h"
#include "dxbc/gs_draw_ps7_noz.h"
#include "dxbc/gs_draw_ps7_dual_noz.h"
#include "dxbc/gs_draw_ps7_ca_noz.h"
#include "dxbc/gpu_selftest_cs.h"
#include "dxbc/gpu_selftest_vs.h"
#include "dxbc/gpu_selftest_ps.h"
#include "dxbc/gs_world_arena_vs.h"
#include "dxbc/gs_world_arena_ps0.h"
#include "dxbc/gs_world_arena_ps0_dual.h"
#include "dxbc/gs_world_arena_ps0_ca.h"
#include "dxbc/gs_world_arena_ps0_noz.h"
#include "dxbc/gs_world_arena_ps0_dual_noz.h"
#include "dxbc/gs_world_arena_ps0_ca_noz.h"
#include "dxbc/gs_world_arena_ps1.h"
#include "dxbc/gs_world_arena_ps1_dual.h"
#include "dxbc/gs_world_arena_ps1_ca.h"
#include "dxbc/gs_world_arena_ps1_noz.h"
#include "dxbc/gs_world_arena_ps1_dual_noz.h"
#include "dxbc/gs_world_arena_ps1_ca_noz.h"
#include "dxbc/gs_world_arena_ps2.h"
#include "dxbc/gs_world_arena_ps2_dual.h"
#include "dxbc/gs_world_arena_ps2_ca.h"
#include "dxbc/gs_world_arena_ps2_noz.h"
#include "dxbc/gs_world_arena_ps2_dual_noz.h"
#include "dxbc/gs_world_arena_ps2_ca_noz.h"
#include "dxbc/gs_world_arena_ps3.h"
#include "dxbc/gs_world_arena_ps3_dual.h"
#include "dxbc/gs_world_arena_ps3_ca.h"
#include "dxbc/gs_world_arena_ps3_noz.h"
#include "dxbc/gs_world_arena_ps3_dual_noz.h"
#include "dxbc/gs_world_arena_ps3_ca_noz.h"
#include "dxbc/gs_world_arena_ps4.h"
#include "dxbc/gs_world_arena_ps4_dual.h"
#include "dxbc/gs_world_arena_ps4_ca.h"
#include "dxbc/gs_world_arena_ps4_noz.h"
#include "dxbc/gs_world_arena_ps4_dual_noz.h"
#include "dxbc/gs_world_arena_ps4_ca_noz.h"
#include "dxbc/gs_world_arena_ps5.h"
#include "dxbc/gs_world_arena_ps5_dual.h"
#include "dxbc/gs_world_arena_ps5_ca.h"
#include "dxbc/gs_world_arena_ps5_noz.h"
#include "dxbc/gs_world_arena_ps5_dual_noz.h"
#include "dxbc/gs_world_arena_ps5_ca_noz.h"
#include "dxbc/gs_world_arena_ps6.h"
#include "dxbc/gs_world_arena_ps6_dual.h"
#include "dxbc/gs_world_arena_ps6_ca.h"
#include "dxbc/gs_world_arena_ps6_noz.h"
#include "dxbc/gs_world_arena_ps6_dual_noz.h"
#include "dxbc/gs_world_arena_ps6_ca_noz.h"
#include "dxbc/gs_world_arena_ps7.h"
#include "dxbc/gs_world_arena_ps7_dual.h"
#include "dxbc/gs_world_arena_ps7_ca.h"
#include "dxbc/gs_world_arena_ps7_noz.h"
#include "dxbc/gs_world_arena_ps7_dual_noz.h"
#include "dxbc/gs_world_arena_ps7_ca_noz.h"
#include "dxbc/hiz_mip0_cs.h"
#include "dxbc/motion_screen_vs.h"
#include "dxbc/motion_camera_ps.h"
#include "dxbc/motion_depth_ps.h"
#include "dxbc/motion_object_vs.h"
#include "dxbc/motion_object_ps.h"
#include "dxbc/hiz_mip0_msaa_cs.h"
#include "dxbc/hiz_downsample_cs.h"
#include "dxbc/hiz_tail_cs.h"
#include "dxbc/gpu_cull_pass1_cs.h"
#include "dxbc/gpu_cull_pass2_cs.h"
#include "dxbc/gpu_update_vis_cs.h"
#endif
#if defined(VCS_HAVE_VULKAN)
#include "spirv/gs_draw_vs.h"
#include "spirv/gs_world_vs.h"
#include "spirv/gs_lit_vs.h"
#include "spirv/gs_lit_inst_vs.h"
#include "spirv/gs_skinned_vs.h"
#include "spirv/gs_draw_ps0.h"
#include "spirv/gs_draw_ps0_dual.h"
#include "spirv/gs_draw_ps0_ca.h"
#include "spirv/gs_draw_ps1.h"
#include "spirv/gs_draw_ps1_dual.h"
#include "spirv/gs_draw_ps1_ca.h"
#include "spirv/gs_draw_ps2.h"
#include "spirv/gs_draw_ps2_dual.h"
#include "spirv/gs_draw_ps2_ca.h"
#include "spirv/gs_draw_ps3.h"
#include "spirv/gs_draw_ps3_dual.h"
#include "spirv/gs_draw_ps3_ca.h"
#include "spirv/gs_draw_ps4.h"
#include "spirv/gs_draw_ps4_dual.h"
#include "spirv/gs_draw_ps4_ca.h"
#include "spirv/gs_draw_ps5.h"
#include "spirv/gs_draw_ps5_dual.h"
#include "spirv/gs_draw_ps5_ca.h"
#include "spirv/gs_draw_ps6.h"
#include "spirv/gs_draw_ps6_dual.h"
#include "spirv/gs_draw_ps6_ca.h"
#include "spirv/gs_draw_ps7.h"
#include "spirv/gs_draw_ps7_dual.h"
#include "spirv/gs_draw_ps7_ca.h"
#include "spirv/gs_quad_vs.h"
#include "spirv/gs_blit_ps.h"
#include "spirv/gs_fill_color_ps.h"
#include "spirv/gs_fill_depth_ps.h"
#include "spirv/present_vs.h"
#include "spirv/present_ps.h"
#include "spirv/ui_vs.h"
#include "spirv/ui_ps.h"
#include "spirv/kit_vs.h"
#include "spirv/kit_ps.h"
#include "spirv/menu_blur_ps.h"
#include "spirv/droplets_vs.h"
#include "spirv/droplets_ps.h"
#include "spirv/gs_draw_ps0_noz.h"
#include "spirv/gs_draw_ps0_dual_noz.h"
#include "spirv/gs_draw_ps0_ca_noz.h"
#include "spirv/gs_draw_ps1_noz.h"
#include "spirv/gs_draw_ps1_dual_noz.h"
#include "spirv/gs_draw_ps1_ca_noz.h"
#include "spirv/gs_draw_ps2_noz.h"
#include "spirv/gs_draw_ps2_dual_noz.h"
#include "spirv/gs_draw_ps2_ca_noz.h"
#include "spirv/gs_draw_ps3_noz.h"
#include "spirv/gs_draw_ps3_dual_noz.h"
#include "spirv/gs_draw_ps3_ca_noz.h"
#include "spirv/gs_draw_ps4_noz.h"
#include "spirv/gs_draw_ps4_dual_noz.h"
#include "spirv/gs_draw_ps4_ca_noz.h"
#include "spirv/gs_draw_ps5_noz.h"
#include "spirv/gs_draw_ps5_dual_noz.h"
#include "spirv/gs_draw_ps5_ca_noz.h"
#include "spirv/gs_draw_ps6_noz.h"
#include "spirv/gs_draw_ps6_dual_noz.h"
#include "spirv/gs_draw_ps6_ca_noz.h"
#include "spirv/gs_draw_ps7_noz.h"
#include "spirv/gs_draw_ps7_dual_noz.h"
#include "spirv/gs_draw_ps7_ca_noz.h"
#include "spirv/gpu_selftest_cs.h"
#include "spirv/gpu_selftest_vs.h"
#include "spirv/gpu_selftest_ps.h"
#include "spirv/gs_world_arena_vs.h"
#include "spirv/gs_world_arena_ps0.h"
#include "spirv/gs_world_arena_ps0_dual.h"
#include "spirv/gs_world_arena_ps0_ca.h"
#include "spirv/gs_world_arena_ps0_noz.h"
#include "spirv/gs_world_arena_ps0_dual_noz.h"
#include "spirv/gs_world_arena_ps0_ca_noz.h"
#include "spirv/gs_world_arena_ps1.h"
#include "spirv/gs_world_arena_ps1_dual.h"
#include "spirv/gs_world_arena_ps1_ca.h"
#include "spirv/gs_world_arena_ps1_noz.h"
#include "spirv/gs_world_arena_ps1_dual_noz.h"
#include "spirv/gs_world_arena_ps1_ca_noz.h"
#include "spirv/gs_world_arena_ps2.h"
#include "spirv/gs_world_arena_ps2_dual.h"
#include "spirv/gs_world_arena_ps2_ca.h"
#include "spirv/gs_world_arena_ps2_noz.h"
#include "spirv/gs_world_arena_ps2_dual_noz.h"
#include "spirv/gs_world_arena_ps2_ca_noz.h"
#include "spirv/gs_world_arena_ps3.h"
#include "spirv/gs_world_arena_ps3_dual.h"
#include "spirv/gs_world_arena_ps3_ca.h"
#include "spirv/gs_world_arena_ps3_noz.h"
#include "spirv/gs_world_arena_ps3_dual_noz.h"
#include "spirv/gs_world_arena_ps3_ca_noz.h"
#include "spirv/gs_world_arena_ps4.h"
#include "spirv/gs_world_arena_ps4_dual.h"
#include "spirv/gs_world_arena_ps4_ca.h"
#include "spirv/gs_world_arena_ps4_noz.h"
#include "spirv/gs_world_arena_ps4_dual_noz.h"
#include "spirv/gs_world_arena_ps4_ca_noz.h"
#include "spirv/gs_world_arena_ps5.h"
#include "spirv/gs_world_arena_ps5_dual.h"
#include "spirv/gs_world_arena_ps5_ca.h"
#include "spirv/gs_world_arena_ps5_noz.h"
#include "spirv/gs_world_arena_ps5_dual_noz.h"
#include "spirv/gs_world_arena_ps5_ca_noz.h"
#include "spirv/gs_world_arena_ps6.h"
#include "spirv/gs_world_arena_ps6_dual.h"
#include "spirv/gs_world_arena_ps6_ca.h"
#include "spirv/gs_world_arena_ps6_noz.h"
#include "spirv/gs_world_arena_ps6_dual_noz.h"
#include "spirv/gs_world_arena_ps6_ca_noz.h"
#include "spirv/gs_world_arena_ps7.h"
#include "spirv/gs_world_arena_ps7_dual.h"
#include "spirv/gs_world_arena_ps7_ca.h"
#include "spirv/gs_world_arena_ps7_noz.h"
#include "spirv/gs_world_arena_ps7_dual_noz.h"
#include "spirv/gs_world_arena_ps7_ca_noz.h"
#include "spirv/hiz_mip0_cs.h"
#include "spirv/motion_screen_vs.h"
#include "spirv/motion_camera_ps.h"
#include "spirv/motion_depth_ps.h"
#include "spirv/motion_object_vs.h"
#include "spirv/motion_object_ps.h"
#include "spirv/hiz_mip0_msaa_cs.h"
#include "spirv/hiz_downsample_cs.h"
#include "spirv/hiz_tail_cs.h"
#include "spirv/gpu_cull_pass1_cs.h"
#include "spirv/gpu_cull_pass2_cs.h"
#include "spirv/gpu_update_vis_cs.h"
#endif

namespace render
{
    const GsShaders &gsShaders(rhi::Backend backend)
    {
#if defined(VCS_HAVE_D3D11) || defined(VCS_HAVE_D3D12)
        static const GsShaders dxbc{
            {kGsDrawVS, sizeof(kGsDrawVS)},
            {kGsWorldVS, sizeof(kGsWorldVS)},
            {kGsLitVS, sizeof(kGsLitVS)},
            {
                {{kGsDrawPS0, sizeof(kGsDrawPS0)}, {kGsDrawPS0Dual, sizeof(kGsDrawPS0Dual)}, {kGsDrawPS0CA, sizeof(kGsDrawPS0CA)}},
                {{kGsDrawPS1, sizeof(kGsDrawPS1)}, {kGsDrawPS1Dual, sizeof(kGsDrawPS1Dual)}, {kGsDrawPS1CA, sizeof(kGsDrawPS1CA)}},
                {{kGsDrawPS2, sizeof(kGsDrawPS2)}, {kGsDrawPS2Dual, sizeof(kGsDrawPS2Dual)}, {kGsDrawPS2CA, sizeof(kGsDrawPS2CA)}},
                {{kGsDrawPS3, sizeof(kGsDrawPS3)}, {kGsDrawPS3Dual, sizeof(kGsDrawPS3Dual)}, {kGsDrawPS3CA, sizeof(kGsDrawPS3CA)}},
                {{kGsDrawPS4, sizeof(kGsDrawPS4)}, {kGsDrawPS4Dual, sizeof(kGsDrawPS4Dual)}, {kGsDrawPS4CA, sizeof(kGsDrawPS4CA)}},
                {{kGsDrawPS5, sizeof(kGsDrawPS5)}, {kGsDrawPS5Dual, sizeof(kGsDrawPS5Dual)}, {kGsDrawPS5CA, sizeof(kGsDrawPS5CA)}},
                {{kGsDrawPS6, sizeof(kGsDrawPS6)}, {kGsDrawPS6Dual, sizeof(kGsDrawPS6Dual)}, {kGsDrawPS6CA, sizeof(kGsDrawPS6CA)}},
                {{kGsDrawPS7, sizeof(kGsDrawPS7)}, {kGsDrawPS7Dual, sizeof(kGsDrawPS7Dual)}, {kGsDrawPS7CA, sizeof(kGsDrawPS7CA)}},
            },
            {kGsQuadVS, sizeof(kGsQuadVS)},
            {kGsBlitPS, sizeof(kGsBlitPS)},
            {kGsFillColorPS, sizeof(kGsFillColorPS)},
            {kGsFillDepthPS, sizeof(kGsFillDepthPS)},
            {kPresentVS, sizeof(kPresentVS)},
            {kPresentPS, sizeof(kPresentPS)},
            {kUiVS, sizeof(kUiVS)},
            {kUiPS, sizeof(kUiPS)},
            {kKitVS, sizeof(kKitVS)},
            {kKitPS, sizeof(kKitPS)},
            {kMenuBlurPS, sizeof(kMenuBlurPS)},
            {
                {{kGsDrawPS0NoZ, sizeof(kGsDrawPS0NoZ)}, {kGsDrawPS0DualNoZ, sizeof(kGsDrawPS0DualNoZ)}, {kGsDrawPS0CANoZ, sizeof(kGsDrawPS0CANoZ)}},
                {{kGsDrawPS1NoZ, sizeof(kGsDrawPS1NoZ)}, {kGsDrawPS1DualNoZ, sizeof(kGsDrawPS1DualNoZ)}, {kGsDrawPS1CANoZ, sizeof(kGsDrawPS1CANoZ)}},
                {{kGsDrawPS2NoZ, sizeof(kGsDrawPS2NoZ)}, {kGsDrawPS2DualNoZ, sizeof(kGsDrawPS2DualNoZ)}, {kGsDrawPS2CANoZ, sizeof(kGsDrawPS2CANoZ)}},
                {{kGsDrawPS3NoZ, sizeof(kGsDrawPS3NoZ)}, {kGsDrawPS3DualNoZ, sizeof(kGsDrawPS3DualNoZ)}, {kGsDrawPS3CANoZ, sizeof(kGsDrawPS3CANoZ)}},
                {{kGsDrawPS4NoZ, sizeof(kGsDrawPS4NoZ)}, {kGsDrawPS4DualNoZ, sizeof(kGsDrawPS4DualNoZ)}, {kGsDrawPS4CANoZ, sizeof(kGsDrawPS4CANoZ)}},
                {{kGsDrawPS5NoZ, sizeof(kGsDrawPS5NoZ)}, {kGsDrawPS5DualNoZ, sizeof(kGsDrawPS5DualNoZ)}, {kGsDrawPS5CANoZ, sizeof(kGsDrawPS5CANoZ)}},
                {{kGsDrawPS6NoZ, sizeof(kGsDrawPS6NoZ)}, {kGsDrawPS6DualNoZ, sizeof(kGsDrawPS6DualNoZ)}, {kGsDrawPS6CANoZ, sizeof(kGsDrawPS6CANoZ)}},
                {{kGsDrawPS7NoZ, sizeof(kGsDrawPS7NoZ)}, {kGsDrawPS7DualNoZ, sizeof(kGsDrawPS7DualNoZ)}, {kGsDrawPS7CANoZ, sizeof(kGsDrawPS7CANoZ)}},
            },
            {kGsLitInstVS, sizeof(kGsLitInstVS)},
            {kDropletsVS, sizeof(kDropletsVS)},
            {kDropletsPS, sizeof(kDropletsPS)},
            {kGpuSelfTestCS, sizeof(kGpuSelfTestCS)},
            {kGpuSelfTestVS, sizeof(kGpuSelfTestVS)},
            {kGpuSelfTestPS, sizeof(kGpuSelfTestPS)},
            {kGsWorldArenaVS, sizeof(kGsWorldArenaVS)},
            {
                {{{kGsWorldArenaPS0NoZ, sizeof(kGsWorldArenaPS0NoZ)}, {kGsWorldArenaPS0, sizeof(kGsWorldArenaPS0)}},
                 {{kGsWorldArenaPS0DualNoZ, sizeof(kGsWorldArenaPS0DualNoZ)}, {kGsWorldArenaPS0Dual, sizeof(kGsWorldArenaPS0Dual)}},
                 {{kGsWorldArenaPS0CANoZ, sizeof(kGsWorldArenaPS0CANoZ)}, {kGsWorldArenaPS0CA, sizeof(kGsWorldArenaPS0CA)}}},
                {{{kGsWorldArenaPS1NoZ, sizeof(kGsWorldArenaPS1NoZ)}, {kGsWorldArenaPS1, sizeof(kGsWorldArenaPS1)}},
                 {{kGsWorldArenaPS1DualNoZ, sizeof(kGsWorldArenaPS1DualNoZ)}, {kGsWorldArenaPS1Dual, sizeof(kGsWorldArenaPS1Dual)}},
                 {{kGsWorldArenaPS1CANoZ, sizeof(kGsWorldArenaPS1CANoZ)}, {kGsWorldArenaPS1CA, sizeof(kGsWorldArenaPS1CA)}}},
                {{{kGsWorldArenaPS2NoZ, sizeof(kGsWorldArenaPS2NoZ)}, {kGsWorldArenaPS2, sizeof(kGsWorldArenaPS2)}},
                 {{kGsWorldArenaPS2DualNoZ, sizeof(kGsWorldArenaPS2DualNoZ)}, {kGsWorldArenaPS2Dual, sizeof(kGsWorldArenaPS2Dual)}},
                 {{kGsWorldArenaPS2CANoZ, sizeof(kGsWorldArenaPS2CANoZ)}, {kGsWorldArenaPS2CA, sizeof(kGsWorldArenaPS2CA)}}},
                {{{kGsWorldArenaPS3NoZ, sizeof(kGsWorldArenaPS3NoZ)}, {kGsWorldArenaPS3, sizeof(kGsWorldArenaPS3)}},
                 {{kGsWorldArenaPS3DualNoZ, sizeof(kGsWorldArenaPS3DualNoZ)}, {kGsWorldArenaPS3Dual, sizeof(kGsWorldArenaPS3Dual)}},
                 {{kGsWorldArenaPS3CANoZ, sizeof(kGsWorldArenaPS3CANoZ)}, {kGsWorldArenaPS3CA, sizeof(kGsWorldArenaPS3CA)}}},
                {{{kGsWorldArenaPS4NoZ, sizeof(kGsWorldArenaPS4NoZ)}, {kGsWorldArenaPS4, sizeof(kGsWorldArenaPS4)}},
                 {{kGsWorldArenaPS4DualNoZ, sizeof(kGsWorldArenaPS4DualNoZ)}, {kGsWorldArenaPS4Dual, sizeof(kGsWorldArenaPS4Dual)}},
                 {{kGsWorldArenaPS4CANoZ, sizeof(kGsWorldArenaPS4CANoZ)}, {kGsWorldArenaPS4CA, sizeof(kGsWorldArenaPS4CA)}}},
                {{{kGsWorldArenaPS5NoZ, sizeof(kGsWorldArenaPS5NoZ)}, {kGsWorldArenaPS5, sizeof(kGsWorldArenaPS5)}},
                 {{kGsWorldArenaPS5DualNoZ, sizeof(kGsWorldArenaPS5DualNoZ)}, {kGsWorldArenaPS5Dual, sizeof(kGsWorldArenaPS5Dual)}},
                 {{kGsWorldArenaPS5CANoZ, sizeof(kGsWorldArenaPS5CANoZ)}, {kGsWorldArenaPS5CA, sizeof(kGsWorldArenaPS5CA)}}},
                {{{kGsWorldArenaPS6NoZ, sizeof(kGsWorldArenaPS6NoZ)}, {kGsWorldArenaPS6, sizeof(kGsWorldArenaPS6)}},
                 {{kGsWorldArenaPS6DualNoZ, sizeof(kGsWorldArenaPS6DualNoZ)}, {kGsWorldArenaPS6Dual, sizeof(kGsWorldArenaPS6Dual)}},
                 {{kGsWorldArenaPS6CANoZ, sizeof(kGsWorldArenaPS6CANoZ)}, {kGsWorldArenaPS6CA, sizeof(kGsWorldArenaPS6CA)}}},
                {{{kGsWorldArenaPS7NoZ, sizeof(kGsWorldArenaPS7NoZ)}, {kGsWorldArenaPS7, sizeof(kGsWorldArenaPS7)}},
                 {{kGsWorldArenaPS7DualNoZ, sizeof(kGsWorldArenaPS7DualNoZ)}, {kGsWorldArenaPS7Dual, sizeof(kGsWorldArenaPS7Dual)}},
                 {{kGsWorldArenaPS7CANoZ, sizeof(kGsWorldArenaPS7CANoZ)}, {kGsWorldArenaPS7CA, sizeof(kGsWorldArenaPS7CA)}}},
            },
            {kHiZMip0CS, sizeof(kHiZMip0CS)},
            {kHiZMip0MsaaCS, sizeof(kHiZMip0MsaaCS)},
            {kHiZDownsampleCS, sizeof(kHiZDownsampleCS)},
            {kHiZTailCS, sizeof(kHiZTailCS)},
            {kGpuCullPass1CS, sizeof(kGpuCullPass1CS)},
            {kGpuCullPass2CS, sizeof(kGpuCullPass2CS)},
            {kGpuUpdateVisCS, sizeof(kGpuUpdateVisCS)},
            {kGsSkinnedVS, sizeof(kGsSkinnedVS)},
            {kMotionScreenVS, sizeof(kMotionScreenVS)},
            {kMotionCameraPS, sizeof(kMotionCameraPS)},
            {kMotionDepthPS, sizeof(kMotionDepthPS)},
            {kMotionObjectVS, sizeof(kMotionObjectVS)},
            {kMotionObjectPS, sizeof(kMotionObjectPS)},
        };
        if (backend == rhi::Backend::D3D11 || backend == rhi::Backend::D3D12) // (DXBC runs on D3D12 as it is)
            return dxbc;
#endif
#if defined(VCS_HAVE_VULKAN)
        static const GsShaders spirv{
            {kGsDrawVS_spv, sizeof(kGsDrawVS_spv)},
            {kGsWorldVS_spv, sizeof(kGsWorldVS_spv)},
            {kGsLitVS_spv, sizeof(kGsLitVS_spv)},
            {
                {{kGsDrawPS0_spv, sizeof(kGsDrawPS0_spv)}, {kGsDrawPS0Dual_spv, sizeof(kGsDrawPS0Dual_spv)}, {kGsDrawPS0CA_spv, sizeof(kGsDrawPS0CA_spv)}},
                {{kGsDrawPS1_spv, sizeof(kGsDrawPS1_spv)}, {kGsDrawPS1Dual_spv, sizeof(kGsDrawPS1Dual_spv)}, {kGsDrawPS1CA_spv, sizeof(kGsDrawPS1CA_spv)}},
                {{kGsDrawPS2_spv, sizeof(kGsDrawPS2_spv)}, {kGsDrawPS2Dual_spv, sizeof(kGsDrawPS2Dual_spv)}, {kGsDrawPS2CA_spv, sizeof(kGsDrawPS2CA_spv)}},
                {{kGsDrawPS3_spv, sizeof(kGsDrawPS3_spv)}, {kGsDrawPS3Dual_spv, sizeof(kGsDrawPS3Dual_spv)}, {kGsDrawPS3CA_spv, sizeof(kGsDrawPS3CA_spv)}},
                {{kGsDrawPS4_spv, sizeof(kGsDrawPS4_spv)}, {kGsDrawPS4Dual_spv, sizeof(kGsDrawPS4Dual_spv)}, {kGsDrawPS4CA_spv, sizeof(kGsDrawPS4CA_spv)}},
                {{kGsDrawPS5_spv, sizeof(kGsDrawPS5_spv)}, {kGsDrawPS5Dual_spv, sizeof(kGsDrawPS5Dual_spv)}, {kGsDrawPS5CA_spv, sizeof(kGsDrawPS5CA_spv)}},
                {{kGsDrawPS6_spv, sizeof(kGsDrawPS6_spv)}, {kGsDrawPS6Dual_spv, sizeof(kGsDrawPS6Dual_spv)}, {kGsDrawPS6CA_spv, sizeof(kGsDrawPS6CA_spv)}},
                {{kGsDrawPS7_spv, sizeof(kGsDrawPS7_spv)}, {kGsDrawPS7Dual_spv, sizeof(kGsDrawPS7Dual_spv)}, {kGsDrawPS7CA_spv, sizeof(kGsDrawPS7CA_spv)}},
            },
            {kGsQuadVS_spv, sizeof(kGsQuadVS_spv)},
            {kGsBlitPS_spv, sizeof(kGsBlitPS_spv)},
            {kGsFillColorPS_spv, sizeof(kGsFillColorPS_spv)},
            {kGsFillDepthPS_spv, sizeof(kGsFillDepthPS_spv)},
            {kPresentVS_spv, sizeof(kPresentVS_spv)},
            {kPresentPS_spv, sizeof(kPresentPS_spv)},
            {kUiVS_spv, sizeof(kUiVS_spv)},
            {kUiPS_spv, sizeof(kUiPS_spv)},
            {kKitVS_spv, sizeof(kKitVS_spv)},
            {kKitPS_spv, sizeof(kKitPS_spv)},
            {kMenuBlurPS_spv, sizeof(kMenuBlurPS_spv)},
            {
                {{kGsDrawPS0NoZ_spv, sizeof(kGsDrawPS0NoZ_spv)}, {kGsDrawPS0DualNoZ_spv, sizeof(kGsDrawPS0DualNoZ_spv)}, {kGsDrawPS0CANoZ_spv, sizeof(kGsDrawPS0CANoZ_spv)}},
                {{kGsDrawPS1NoZ_spv, sizeof(kGsDrawPS1NoZ_spv)}, {kGsDrawPS1DualNoZ_spv, sizeof(kGsDrawPS1DualNoZ_spv)}, {kGsDrawPS1CANoZ_spv, sizeof(kGsDrawPS1CANoZ_spv)}},
                {{kGsDrawPS2NoZ_spv, sizeof(kGsDrawPS2NoZ_spv)}, {kGsDrawPS2DualNoZ_spv, sizeof(kGsDrawPS2DualNoZ_spv)}, {kGsDrawPS2CANoZ_spv, sizeof(kGsDrawPS2CANoZ_spv)}},
                {{kGsDrawPS3NoZ_spv, sizeof(kGsDrawPS3NoZ_spv)}, {kGsDrawPS3DualNoZ_spv, sizeof(kGsDrawPS3DualNoZ_spv)}, {kGsDrawPS3CANoZ_spv, sizeof(kGsDrawPS3CANoZ_spv)}},
                {{kGsDrawPS4NoZ_spv, sizeof(kGsDrawPS4NoZ_spv)}, {kGsDrawPS4DualNoZ_spv, sizeof(kGsDrawPS4DualNoZ_spv)}, {kGsDrawPS4CANoZ_spv, sizeof(kGsDrawPS4CANoZ_spv)}},
                {{kGsDrawPS5NoZ_spv, sizeof(kGsDrawPS5NoZ_spv)}, {kGsDrawPS5DualNoZ_spv, sizeof(kGsDrawPS5DualNoZ_spv)}, {kGsDrawPS5CANoZ_spv, sizeof(kGsDrawPS5CANoZ_spv)}},
                {{kGsDrawPS6NoZ_spv, sizeof(kGsDrawPS6NoZ_spv)}, {kGsDrawPS6DualNoZ_spv, sizeof(kGsDrawPS6DualNoZ_spv)}, {kGsDrawPS6CANoZ_spv, sizeof(kGsDrawPS6CANoZ_spv)}},
                {{kGsDrawPS7NoZ_spv, sizeof(kGsDrawPS7NoZ_spv)}, {kGsDrawPS7DualNoZ_spv, sizeof(kGsDrawPS7DualNoZ_spv)}, {kGsDrawPS7CANoZ_spv, sizeof(kGsDrawPS7CANoZ_spv)}},
            },
            {kGsLitInstVS_spv, sizeof(kGsLitInstVS_spv)},
            {kDropletsVS_spv, sizeof(kDropletsVS_spv)},
            {kDropletsPS_spv, sizeof(kDropletsPS_spv)},
            {kGpuSelfTestCS_spv, sizeof(kGpuSelfTestCS_spv)},
            {kGpuSelfTestVS_spv, sizeof(kGpuSelfTestVS_spv)},
            {kGpuSelfTestPS_spv, sizeof(kGpuSelfTestPS_spv)},
            {kGsWorldArenaVS_spv, sizeof(kGsWorldArenaVS_spv)},
            {
                {{{kGsWorldArenaPS0NoZ_spv, sizeof(kGsWorldArenaPS0NoZ_spv)}, {kGsWorldArenaPS0_spv, sizeof(kGsWorldArenaPS0_spv)}},
                 {{kGsWorldArenaPS0DualNoZ_spv, sizeof(kGsWorldArenaPS0DualNoZ_spv)}, {kGsWorldArenaPS0Dual_spv, sizeof(kGsWorldArenaPS0Dual_spv)}},
                 {{kGsWorldArenaPS0CANoZ_spv, sizeof(kGsWorldArenaPS0CANoZ_spv)}, {kGsWorldArenaPS0CA_spv, sizeof(kGsWorldArenaPS0CA_spv)}}},
                {{{kGsWorldArenaPS1NoZ_spv, sizeof(kGsWorldArenaPS1NoZ_spv)}, {kGsWorldArenaPS1_spv, sizeof(kGsWorldArenaPS1_spv)}},
                 {{kGsWorldArenaPS1DualNoZ_spv, sizeof(kGsWorldArenaPS1DualNoZ_spv)}, {kGsWorldArenaPS1Dual_spv, sizeof(kGsWorldArenaPS1Dual_spv)}},
                 {{kGsWorldArenaPS1CANoZ_spv, sizeof(kGsWorldArenaPS1CANoZ_spv)}, {kGsWorldArenaPS1CA_spv, sizeof(kGsWorldArenaPS1CA_spv)}}},
                {{{kGsWorldArenaPS2NoZ_spv, sizeof(kGsWorldArenaPS2NoZ_spv)}, {kGsWorldArenaPS2_spv, sizeof(kGsWorldArenaPS2_spv)}},
                 {{kGsWorldArenaPS2DualNoZ_spv, sizeof(kGsWorldArenaPS2DualNoZ_spv)}, {kGsWorldArenaPS2Dual_spv, sizeof(kGsWorldArenaPS2Dual_spv)}},
                 {{kGsWorldArenaPS2CANoZ_spv, sizeof(kGsWorldArenaPS2CANoZ_spv)}, {kGsWorldArenaPS2CA_spv, sizeof(kGsWorldArenaPS2CA_spv)}}},
                {{{kGsWorldArenaPS3NoZ_spv, sizeof(kGsWorldArenaPS3NoZ_spv)}, {kGsWorldArenaPS3_spv, sizeof(kGsWorldArenaPS3_spv)}},
                 {{kGsWorldArenaPS3DualNoZ_spv, sizeof(kGsWorldArenaPS3DualNoZ_spv)}, {kGsWorldArenaPS3Dual_spv, sizeof(kGsWorldArenaPS3Dual_spv)}},
                 {{kGsWorldArenaPS3CANoZ_spv, sizeof(kGsWorldArenaPS3CANoZ_spv)}, {kGsWorldArenaPS3CA_spv, sizeof(kGsWorldArenaPS3CA_spv)}}},
                {{{kGsWorldArenaPS4NoZ_spv, sizeof(kGsWorldArenaPS4NoZ_spv)}, {kGsWorldArenaPS4_spv, sizeof(kGsWorldArenaPS4_spv)}},
                 {{kGsWorldArenaPS4DualNoZ_spv, sizeof(kGsWorldArenaPS4DualNoZ_spv)}, {kGsWorldArenaPS4Dual_spv, sizeof(kGsWorldArenaPS4Dual_spv)}},
                 {{kGsWorldArenaPS4CANoZ_spv, sizeof(kGsWorldArenaPS4CANoZ_spv)}, {kGsWorldArenaPS4CA_spv, sizeof(kGsWorldArenaPS4CA_spv)}}},
                {{{kGsWorldArenaPS5NoZ_spv, sizeof(kGsWorldArenaPS5NoZ_spv)}, {kGsWorldArenaPS5_spv, sizeof(kGsWorldArenaPS5_spv)}},
                 {{kGsWorldArenaPS5DualNoZ_spv, sizeof(kGsWorldArenaPS5DualNoZ_spv)}, {kGsWorldArenaPS5Dual_spv, sizeof(kGsWorldArenaPS5Dual_spv)}},
                 {{kGsWorldArenaPS5CANoZ_spv, sizeof(kGsWorldArenaPS5CANoZ_spv)}, {kGsWorldArenaPS5CA_spv, sizeof(kGsWorldArenaPS5CA_spv)}}},
                {{{kGsWorldArenaPS6NoZ_spv, sizeof(kGsWorldArenaPS6NoZ_spv)}, {kGsWorldArenaPS6_spv, sizeof(kGsWorldArenaPS6_spv)}},
                 {{kGsWorldArenaPS6DualNoZ_spv, sizeof(kGsWorldArenaPS6DualNoZ_spv)}, {kGsWorldArenaPS6Dual_spv, sizeof(kGsWorldArenaPS6Dual_spv)}},
                 {{kGsWorldArenaPS6CANoZ_spv, sizeof(kGsWorldArenaPS6CANoZ_spv)}, {kGsWorldArenaPS6CA_spv, sizeof(kGsWorldArenaPS6CA_spv)}}},
                {{{kGsWorldArenaPS7NoZ_spv, sizeof(kGsWorldArenaPS7NoZ_spv)}, {kGsWorldArenaPS7_spv, sizeof(kGsWorldArenaPS7_spv)}},
                 {{kGsWorldArenaPS7DualNoZ_spv, sizeof(kGsWorldArenaPS7DualNoZ_spv)}, {kGsWorldArenaPS7Dual_spv, sizeof(kGsWorldArenaPS7Dual_spv)}},
                 {{kGsWorldArenaPS7CANoZ_spv, sizeof(kGsWorldArenaPS7CANoZ_spv)}, {kGsWorldArenaPS7CA_spv, sizeof(kGsWorldArenaPS7CA_spv)}}},
            },
            {kHiZMip0CS_spv, sizeof(kHiZMip0CS_spv)},
            {kHiZMip0MsaaCS_spv, sizeof(kHiZMip0MsaaCS_spv)},
            {kHiZDownsampleCS_spv, sizeof(kHiZDownsampleCS_spv)},
            {kHiZTailCS_spv, sizeof(kHiZTailCS_spv)},
            {kGpuCullPass1CS_spv, sizeof(kGpuCullPass1CS_spv)},
            {kGpuCullPass2CS_spv, sizeof(kGpuCullPass2CS_spv)},
            {kGpuUpdateVisCS_spv, sizeof(kGpuUpdateVisCS_spv)},
            {kGsSkinnedVS_spv, sizeof(kGsSkinnedVS_spv)},
            {kMotionScreenVS_spv, sizeof(kMotionScreenVS_spv)},
            {kMotionCameraPS_spv, sizeof(kMotionCameraPS_spv)},
            {kMotionDepthPS_spv, sizeof(kMotionDepthPS_spv)},
            {kMotionObjectVS_spv, sizeof(kMotionObjectVS_spv)},
            {kMotionObjectPS_spv, sizeof(kMotionObjectPS_spv)},
        };
        if (backend == rhi::Backend::Vulkan)
            return spirv;
#endif
        (void)backend;
        static const GsShaders none{};
        return none;
    }
}
