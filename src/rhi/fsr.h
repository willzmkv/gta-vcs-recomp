// AMD FSR 3.1 and FSR 4.1 upscaling (Device::temporalUpscale), through AMD's signed DLLs (third_party/fidelityfx):
// what the Vulkan and D3D12 backends share. The DLLs are loaded at the first question about them - on x86-64 Linux by the
// port's own loader (rhi/pe_loader.h); without them, or on a card they do not support, the upscalers are just not
// available. Internal to src/rhi.
#pragma once

#include "rhi/pe_loader.h"
#include "rhi/rhi.h"

// AMD's header marks its functions __declspec(dllexport) on every system; off Windows clang refuses the word. Nothing is
// linked against them (fsr.cpp takes them from the DLL), so it is left out there and the header stays AMD's own.
#ifndef _WIN32
#define __declspec(attribute)
#endif
#include "fidelityfx/api/include/ffx_api.h"
#ifndef _WIN32
#undef __declspec
#endif
#include "fidelityfx/api/include/ffx_api_types.h"

#include <functional>
#include <string>

namespace rhi::fsr
{
#ifdef RHI_HAVE_PE_LOADER // AMD's functions, under the convention the DLL was built for
    using CreateContext = RHI_MS_ABI ffxReturnCode_t (*)(ffxContext *, ffxCreateContextDescHeader *, const ffxAllocationCallbacks *);
    using DestroyContext = RHI_MS_ABI ffxReturnCode_t (*)(ffxContext *, const ffxAllocationCallbacks *);
    using Query = RHI_MS_ABI ffxReturnCode_t (*)(ffxContext *, ffxQueryDescHeader *);
    using Dispatch = RHI_MS_ABI ffxReturnCode_t (*)(ffxContext *, const ffxDispatchDescHeader *);
    using Imports = pe::Resolver;
#else
    using CreateContext = PfnFfxCreateContext;
    using DestroyContext = PfnFfxDestroyContext;
    using Query = PfnFfxQuery;
    using Dispatch = PfnFfxDispatch;
    using Imports = void *(*)(const char *name);
#endif

    // One of these per device, on its owner's thread.
    class Upscaler
    {
    public:
        // `loader`: the API's DLL beside the game ("amd_fidelityfx_loader_vk.dll"); `device`: what the version query takes
        // (VkDeviceContext * / ID3D12Device *); `backend`: the backend's create description, kept by the caller; `imports`:
        // off Windows, the graphics API's functions for the DLL
        Upscaler(const wchar_t *loader, void *device, ffxCreateContextDescHeader *backend, Imports imports = nullptr)
            : m_loader(loader), m_device(device), m_backend(backend), m_imports(imports)
        {
        }

        bool available(TemporalUpscaler version);
        // The context for the description's version and sizes, made when they change; `idle`: called before one the GPU may
        // still be using is destroyed.
        bool prepare(const TemporalUpscaleDesc &d, const std::function<void()> &idle);
        // Records the upscaling into `commands`. The images: the caller put them in the states they name.
        bool record(void *commands, const TemporalUpscaleDesc &d, const FfxApiResource &color, const FfxApiResource &depth,
                    const FfxApiResource &motion, const FfxApiResource &output);
        void destroy(); // the GPU is idle

    private:
        void load();

        const wchar_t *m_loader;
        void *m_device;
        ffxCreateContextDescHeader *m_backend;
        Imports m_imports;
        bool m_loaded = false;
        CreateContext m_create = nullptr;
        DestroyContext m_destroy = nullptr;
        Query m_query = nullptr;
        Dispatch m_dispatch = nullptr;
        uint64_t m_ids[2] = {}; // per TemporalUpscaler: the provider's version id, 0 = not available
        std::string m_names[2];
        ffxContext m_context = nullptr;
        TemporalUpscaler m_version = TemporalUpscaler::Fsr3;
        uint32_t m_renderW = 0, m_renderH = 0, m_outputW = 0, m_outputH = 0;
        bool m_failed = false; // this version at these sizes: not tried again every frame
        bool m_first = false;
    };
}
