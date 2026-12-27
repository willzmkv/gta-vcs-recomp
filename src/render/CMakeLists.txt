# Renderer pieces on top of the RHI: the window presenter and the HW GS renderer's shaders (docs/NATIVE_RENDERER.md).
# One HLSL source per shader, compiled at build time into headers for each backend that is built:
#   D3D11 / D3D12: DXBC from D3DCompile (tools/hlsl_dxbc.py) -> shaders/dxbc/<header>, array <name>
#   Vulkan: SPIR-V from glslang (tools/hlsl_spirv.py) -> shaders/spirv/<header>, array <name>_spv
set(VCS_SHADER_OUT "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${VCS_SHADER_OUT}/dxbc" "${VCS_SHADER_OUT}/spirv")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
# D3D11: Windows' own d3dcompiler_47.dll through tools/hlsl_dxbc.py, the same DXBC as the SDK's fxc (checked
# byte for byte; DECISIONS.md 2026-11-03) - no Windows SDK. VCS_DXBC_CHECK_FXC=<fxc.exe> compares every shader with
# that fxc's output and fails on a difference.
set(VCS_DXBC_CHECK_FXC "" CACHE FILEPATH "fxc.exe to compare tools/hlsl_dxbc.py's DXBC with (empty: no check)")
if(VCS_RHI_VULKAN)
    find_program(VCS_GLSLANG NAMES glslangValidator glslang HINTS "$ENV{VULKAN_SDK}/bin")
    if(NOT VCS_GLSLANG)
        message(FATAL_ERROR "glslangValidator not found (Vulkan shaders): install glslang-tools (Debian / Ubuntu), "
                            "glslang (Fedora / Arch) or the Vulkan SDK - docs/LINUX.md")
    endif()
endif()

set(VCS_SHADER_HEADERS "")
# vcs_shader(<file.hlsl> <entry> <profile> <array name> <output header> [STAGE comp|vert|frag] [SM 5_0|5_1] [NAME=VALUE defines...])
function(vcs_shader source entry profile name header)
    cmake_parse_arguments(PARSE_ARGV 5 VCS "" "STAGE;SM" "")
    if(VCS_KEYWORDS_MISSING_VALUES)
        message(FATAL_ERROR "vcs_shader(${source} ${entry}): missing value for ${VCS_KEYWORDS_MISSING_VALUES}")
    endif()
    if(NOT profile MATCHES "^(cs|vs|ps)_([0-9]+_[0-9]+)$")
        message(FATAL_ERROR "vcs_shader(${source} ${entry}): invalid HLSL profile '${profile}' (expected cs|vs|ps_<major>_<minor>)")
    endif()
    set(_profile_kind "${CMAKE_MATCH_1}")
    set(_sm "${CMAKE_MATCH_2}")
    if(DEFINED VCS_SM)
        if(NOT VCS_SM MATCHES "^[0-9]+_[0-9]+$")
            message(FATAL_ERROR "vcs_shader(${source} ${entry}): invalid SM '${VCS_SM}' (expected <major>_<minor>)")
        endif()
        set(_sm "${VCS_SM}")
    endif()
    set(src "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
    if(DEFINED VCS_STAGE)
        set(stage "${VCS_STAGE}")
    elseif(_profile_kind STREQUAL "vs")
        set(stage vert)
    elseif(_profile_kind STREQUAL "cs")
        set(stage comp)
    else()
        set(stage frag)
    endif()
    if(stage STREQUAL "comp")
        set(_dx_kind cs)
    elseif(stage STREQUAL "vert")
        set(_dx_kind vs)
    elseif(stage STREQUAL "frag")
        set(_dx_kind ps)
    else()
        message(FATAL_ERROR "vcs_shader(${source} ${entry}): invalid STAGE '${stage}' (expected comp, vert, or frag)")
    endif()
    set(dx_profile "${_dx_kind}_${_sm}")
    set(defines "")
    foreach(d IN LISTS VCS_UNPARSED_ARGUMENTS)
        list(APPEND defines -D ${d})
    endforeach()
    if(VCS_RHI_D3D11 OR (WIN32 AND VCS_RHI_D3D12))
        set(out "${VCS_SHADER_OUT}/dxbc/${header}")
        set(check "")
        if(VCS_DXBC_CHECK_FXC)
            set(check --check-fxc "${VCS_DXBC_CHECK_FXC}")
        endif()
        add_custom_command(
            OUTPUT "${out}"
            COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/hlsl_dxbc.py" --profile ${dx_profile}
                    --entry ${entry} --name ${name} --out "${out}" ${defines} ${check} "${src}"
            DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/tools/hlsl_dxbc.py"
            COMMENT "hlsl_dxbc ${source} ${entry}"
            VERBATIM)
        list(APPEND VCS_SHADER_HEADERS "${out}")
    endif()
    if(VCS_RHI_VULKAN)
        set(out "${VCS_SHADER_OUT}/spirv/${header}")
        add_custom_command(
            OUTPUT "${out}"
            COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/hlsl_spirv.py" --glslang "${VCS_GLSLANG}"
                    --stage ${stage} --entry ${entry} --name ${name}_spv --out "${out}" ${defines} "${src}"
            DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/tools/hlsl_spirv.py"
            COMMENT "glslang ${source} ${entry}"
            VERBATIM)
        list(APPEND VCS_SHADER_HEADERS "${out}")
    endif()
    set(VCS_SHADER_HEADERS ${VCS_SHADER_HEADERS} PARENT_SCOPE)
endfunction()
vcs_shader(shaders/present.hlsl vs_main vs_5_0 kPresentVS present_vs.h)
vcs_shader(shaders/present.hlsl ps_main ps_5_0 kPresentPS present_ps.h)
vcs_shader(shaders/upscale.hlsl vs_main vs_5_0 kUpscaleVS upscale_vs.h)
vcs_shader(shaders/upscale.hlsl ps_easu ps_5_0 kUpscaleEasuPS upscale_easu_ps.h)
vcs_shader(shaders/upscale.hlsl ps_rcas ps_5_0 kUpscaleRcasPS upscale_rcas_ps.h)
vcs_shader(shaders/gs_draw.hlsl vs_main vs_5_0 kGsDrawVS gs_draw_vs.h)
vcs_shader(shaders/gs_draw.hlsl vs_world vs_5_0 kGsWorldVS gs_world_vs.h)
vcs_shader(shaders/gs_draw.hlsl vs_lit vs_5_0 kGsLitVS gs_lit_vs.h)
vcs_shader(shaders/gs_draw.hlsl vs_lit_inst vs_5_0 kGsLitInstVS gs_lit_inst_vs.h)
vcs_shader(shaders/gs_draw.hlsl vs_skinned vs_5_0 kGsSkinnedVS gs_skinned_vs.h)
vcs_shader(shaders/gs_draw.hlsl vs_world_arena vs_5_1 kGsWorldArenaVS gs_world_arena_vs.h BINDLESS_WORLD=1)
foreach(mode RANGE 0 7)
    vcs_shader(shaders/gs_draw.hlsl ps_world_arena ps_5_1 kGsWorldArenaPS${mode} gs_world_arena_ps${mode}.h BINDLESS_WORLD=1 DUAL_SOURCE=0 SAMPLE_MODE=${mode})
    vcs_shader(shaders/gs_draw.hlsl ps_world_arena ps_5_1 kGsWorldArenaPS${mode}Dual gs_world_arena_ps${mode}_dual.h BINDLESS_WORLD=1 DUAL_SOURCE=1 SAMPLE_MODE=${mode})
    vcs_shader(shaders/gs_draw.hlsl ps_world_arena ps_5_1 kGsWorldArenaPS${mode}CA gs_world_arena_ps${mode}_ca.h BINDLESS_WORLD=1 DUAL_SOURCE=2 SAMPLE_MODE=${mode})
    vcs_shader(shaders/gs_draw.hlsl ps_world_arena ps_5_1 kGsWorldArenaPS${mode}NoZ gs_world_arena_ps${mode}_noz.h BINDLESS_WORLD=1 DUAL_SOURCE=0 SAMPLE_MODE=${mode} SHADER_DEPTH=0)
    vcs_shader(shaders/gs_draw.hlsl ps_world_arena ps_5_1 kGsWorldArenaPS${mode}DualNoZ gs_world_arena_ps${mode}_dual_noz.h BINDLESS_WORLD=1 DUAL_SOURCE=1 SAMPLE_MODE=${mode} SHADER_DEPTH=0)
    vcs_shader(shaders/gs_draw.hlsl ps_world_arena ps_5_1 kGsWorldArenaPS${mode}CANoZ gs_world_arena_ps${mode}_ca_noz.h BINDLESS_WORLD=1 DUAL_SOURCE=2 SAMPLE_MODE=${mode} SHADER_DEPTH=0)
endforeach()
# the GS pixel shader per texture read (SAMPLE_MODE 0..7, gs_draw.hlsl) and with / without the dual-source output
foreach(mode RANGE 0 7)
    vcs_shader(shaders/gs_draw.hlsl ps_main ps_5_0 kGsDrawPS${mode} gs_draw_ps${mode}.h DUAL_SOURCE=0 SAMPLE_MODE=${mode})
    vcs_shader(shaders/gs_draw.hlsl ps_main ps_5_0 kGsDrawPS${mode}Dual gs_draw_ps${mode}_dual.h DUAL_SOURCE=1 SAMPLE_MODE=${mode})
    vcs_shader(shaders/gs_draw.hlsl ps_main ps_5_0 kGsDrawPS${mode}CA gs_draw_ps${mode}_ca.h DUAL_SOURCE=2 SAMPLE_MODE=${mode})
    # ... and without writing the depth (SHADER_DEPTH=0: early depth rejection; docs/PERFORMANCE.md 26)
    vcs_shader(shaders/gs_draw.hlsl ps_main ps_5_0 kGsDrawPS${mode}NoZ gs_draw_ps${mode}_noz.h DUAL_SOURCE=0 SAMPLE_MODE=${mode} SHADER_DEPTH=0)
    vcs_shader(shaders/gs_draw.hlsl ps_main ps_5_0 kGsDrawPS${mode}DualNoZ gs_draw_ps${mode}_dual_noz.h DUAL_SOURCE=1 SAMPLE_MODE=${mode} SHADER_DEPTH=0)
    vcs_shader(shaders/gs_draw.hlsl ps_main ps_5_0 kGsDrawPS${mode}CANoZ gs_draw_ps${mode}_ca_noz.h DUAL_SOURCE=2 SAMPLE_MODE=${mode} SHADER_DEPTH=0)
endforeach()
vcs_shader(shaders/gs_util.hlsl vs_main vs_5_0 kGsQuadVS gs_quad_vs.h)
vcs_shader(shaders/gs_util.hlsl ps_blit ps_5_0 kGsBlitPS gs_blit_ps.h)
vcs_shader(shaders/gs_util.hlsl ps_fill_color ps_5_0 kGsFillColorPS gs_fill_color_ps.h)
vcs_shader(shaders/gs_util.hlsl ps_fill_depth ps_5_0 kGsFillDepthPS gs_fill_depth_ps.h)
vcs_shader(shaders/ui.hlsl vs_main vs_5_0 kUiVS ui_vs.h)
vcs_shader(shaders/ui.hlsl ps_main ps_5_0 kUiPS ui_ps.h)
vcs_shader(shaders/menu_blur.hlsl ps_main ps_5_0 kMenuBlurPS menu_blur_ps.h)
vcs_shader(../../launcher/render/d3d11/ui.hlsl vs_main vs_5_0 kKitVS kit_vs.h VCS_GAME=1)
vcs_shader(../../launcher/render/d3d11/ui.hlsl ps_main ps_5_0 kKitPS kit_ps.h VCS_GAME=1)
vcs_shader(shaders/droplets.hlsl vs_main vs_5_0 kDropletsVS droplets_vs.h)
vcs_shader(shaders/droplets.hlsl ps_main ps_5_0 kDropletsPS droplets_ps.h)
foreach(m "vs_screen vs_5_0 kMotionScreenVS motion_screen_vs.h" "ps_camera ps_5_0 kMotionCameraPS motion_camera_ps.h"
          "ps_depth ps_5_0 kMotionDepthPS motion_depth_ps.h"
          "vs_object vs_5_0 kMotionObjectVS motion_object_vs.h" "ps_object ps_5_0 kMotionObjectPS motion_object_ps.h")
    separate_arguments(m)
    vcs_shader(shaders/motion.hlsl ${m})
endforeach()
vcs_shader(shaders/gpu_selftest.hlsl cs_selftest cs_5_1 kGpuSelfTestCS gpu_selftest_cs.h)
vcs_shader(shaders/gpu_selftest.hlsl vs_selftest vs_5_1 kGpuSelfTestVS gpu_selftest_vs.h)
vcs_shader(shaders/gpu_selftest.hlsl ps_selftest ps_5_1 kGpuSelfTestPS gpu_selftest_ps.h)
vcs_shader(shaders/hiz_downsample.hlsl cs_hiz_mip0 cs_5_1 kHiZMip0CS hiz_mip0_cs.h)
vcs_shader(shaders/hiz_downsample.hlsl cs_hiz_mip0_msaa cs_5_1 kHiZMip0MsaaCS hiz_mip0_msaa_cs.h)
vcs_shader(shaders/hiz_downsample.hlsl cs_hiz_downsample cs_5_1 kHiZDownsampleCS hiz_downsample_cs.h)
vcs_shader(shaders/hiz_downsample.hlsl cs_hiz_tail cs_5_1 kHiZTailCS hiz_tail_cs.h)
vcs_shader(shaders/gpu_cull.hlsl cs_cull_pass1 cs_5_1 kGpuCullPass1CS gpu_cull_pass1_cs.h)
vcs_shader(shaders/gpu_cull.hlsl cs_cull_pass2 cs_5_1 kGpuCullPass2CS gpu_cull_pass2_cs.h)
vcs_shader(shaders/gpu_cull.hlsl cs_update_vis cs_5_1 kGpuUpdateVisCS gpu_update_vis_cs.h)

add_library(vcs_render STATIC
    presenter.cpp
    gs_shaders.cpp
    upscaler.cpp
    upscale_shaders.cpp
    ui_renderer.cpp
    kit_renderer.cpp
    texture_replacements.cpp
    ${VCS_SHADER_HEADERS}
)
target_include_directories(vcs_render PUBLIC "${CMAKE_SOURCE_DIR}/src" PRIVATE "${VCS_SHADER_OUT}")
target_link_libraries(vcs_render PUBLIC vcs_rhi vcs_platform imgui)
