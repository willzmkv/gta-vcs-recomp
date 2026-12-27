// A small loader for one Windows DLL on x86-64 Linux: maps the PE image, binds its imports to host functions and gives
// each calling thread the Windows thread block the code reads through GS. Made for AMD's FSR upscaler (rhi/fsr.cpp), which
// AMD ships only as a Windows DLL: it computes and calls Vulkan, and needs little else of Windows. Not a general loader:
// what the DLL imports is listed in pe_loader.cpp, and a DLL that imports anything else is refused. The idea and the list
// of what FSR needs come from PengVIn (GPL-3.0), which runs the same DLL this way.
#pragma once

#if defined(__linux__) && defined(__x86_64__)
#define RHI_HAVE_PE_LOADER 1

#include <string>
#include <type_traits>

#define RHI_MS_ABI __attribute__((ms_abi))

namespace rhi::pe
{
    // The host function for an import the loader does not know itself (vulkan-1.dll's), or for a name the DLL looks up in
    // gdi32.dll while it runs; null when there is none. It has the ms_abi.
    using Resolver = void *(*)(const char *name);

    // Maps `path`, binds it and runs its entry point. One image per process; stays loaded.
    bool load(const char *path, Resolver resolver, std::string &error);
    void *symbol(const char *name); // an export of the loaded image, or null

    // Runs `body` (which calls into the image) with the thread block in place. False when the image threw a C++ exception
    // or gave up (abort, a failed check): the call is left at once, nothing it held is released, and the image must not be
    // called again. `why` says what happened.
    bool guarded(void (*body)(void *), void *context, std::string &why);

    template <class F>
    bool guarded(F &&body, std::string &why)
    {
        return guarded([](void *f) { (*static_cast<std::remove_reference_t<F> *>(f))(); }, &body, why);
    }
}
#endif
