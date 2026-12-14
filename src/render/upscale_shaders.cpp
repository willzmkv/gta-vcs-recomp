// [gta-recomp][sa] Compiled spatial upscaler shaders (shaders/upscale.hlsl -> DXBC / SPIR-V).
#include "render/upscaler.h"

#if defined(VCS_HAVE_D3D11) || defined(VCS_HAVE_D3D12)
using BYTE = unsigned char;
#include "dxbc/upscale_vs.h"
#include "dxbc/upscale_easu_ps.h"
#include "dxbc/upscale_rcas_ps.h"
#endif
#if defined(VCS_HAVE_VULKAN)
#include "spirv/upscale_vs.h"
#include "spirv/upscale_easu_ps.h"
#include "spirv/upscale_rcas_ps.h"
#endif

namespace render::upscale
{
    const Shaders &shaders(rhi::Backend backend)
    {
#if defined(VCS_HAVE_D3D11) || defined(VCS_HAVE_D3D12)
        static const Shaders dxbc{{kUpscaleVS, sizeof(kUpscaleVS)},
                                  {kUpscaleEasuPS, sizeof(kUpscaleEasuPS)},
                                  {kUpscaleRcasPS, sizeof(kUpscaleRcasPS)}};
        if (backend == rhi::Backend::D3D11 || backend == rhi::Backend::D3D12)
            return dxbc;
#endif
#if defined(VCS_HAVE_VULKAN)
        static const Shaders spirv{{kUpscaleVS_spv, sizeof(kUpscaleVS_spv)},
                                   {kUpscaleEasuPS_spv, sizeof(kUpscaleEasuPS_spv)},
                                   {kUpscaleRcasPS_spv, sizeof(kUpscaleRcasPS_spv)}};
        if (backend == rhi::Backend::Vulkan)
            return spirv;
#endif
        (void)backend;
        static const Shaders none{};
        return none;
    }
}
