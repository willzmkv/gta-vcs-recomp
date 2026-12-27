#include "rhi/fsr.h"

#include "fidelityfx/upscalers/include/ffx_upscale.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(RHI_HAVE_PE_LOADER)
#include <unistd.h>
#endif

namespace rhi::fsr
{
    namespace
    {
        bool debugOn() // PS2X_FSR_DEBUG=1: the runtime checks what it is given and says what looks wrong
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_FSR_DEBUG");
                return e && *e && *e != '0';
            }();
            return on;
        }

#ifdef RHI_HAVE_PE_LOADER
        RHI_MS_ABI void message(uint32_t type, const char16_t *text)
        {
            std::string s;
            for (; text && *text; ++text)
                s += *text < 0x80 ? static_cast<char>(*text) : '?';
            std::fprintf(stderr, "[fsr] %s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", s.c_str());
        }

        // A call into the DLL. One it could not finish (rhi/pe_loader.h) is the last: what it held is lost with it.
        template <class F, class... A>
        uint32_t call(F function, A... a)
        {
            static bool lost = false;
            uint32_t r = FFX_API_RETURN_ERROR;
            if (lost)
                return r;
            std::string why;
            if (!pe::guarded([&] { r = function(a...); }, why))
            {
                std::fprintf(stderr, "[fsr] AMD's DLL gave up (%s): FSR 3.1 / 4.1 off until the game starts again\n", why.c_str());
                lost = true;
                return FFX_API_RETURN_ERROR;
            }
            return r;
        }
#else
        void message(uint32_t type, const wchar_t *text)
        {
            std::fprintf(stderr, "[fsr] %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", text ? text : L"");
        }

        template <class F, class... A>
        uint32_t call(F function, A... a)
        {
            return function(a...);
        }
#endif
    }

    void Upscaler::load()
    {
        if (m_loaded)
            return;
        m_loaded = true;
#ifdef _WIN32
        // from the game's own folder only
        wchar_t path[32768];
        const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        if (!n || n >= std::size(path))
            return;
        wchar_t *slash = std::wcsrchr(path, L'\\');
        if (!slash || size_t(slash + 1 - path) + std::wcslen(m_loader) >= std::size(path))
            return;
        std::wcscpy(slash + 1, m_loader);
        const HMODULE dll = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!dll)
        {
            std::fprintf(stderr, "[fsr] FSR 3.1 / 4.1 not available: %ls not loaded (error %lu)\n", m_loader, GetLastError());
            return;
        }
        auto get = [&](const char *name) { return reinterpret_cast<void *>(GetProcAddress(dll, name)); };
        m_create = reinterpret_cast<PfnFfxCreateContext>(get("ffxCreateContext"));
        m_destroy = reinterpret_cast<PfnFfxDestroyContext>(get("ffxDestroyContext"));
        m_query = reinterpret_cast<PfnFfxQuery>(get("ffxQuery"));
        m_dispatch = reinterpret_cast<PfnFfxDispatch>(get("ffxDispatch"));
#elif defined(RHI_HAVE_PE_LOADER)
        char exe[4096];
        const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe);
        if (n <= 0 || n >= static_cast<ssize_t>(sizeof exe))
            return;
        std::string path(exe, static_cast<size_t>(n));
        path.resize(path.rfind('/') + 1); // from the game's own folder only
        for (const wchar_t *c = m_loader; *c; ++c)
            path += static_cast<char>(*c);
        static bool tried = false, loaded = false; // the image outlives a device
        if (!tried)
        {
            tried = true;
            std::string error;
            loaded = pe::load(path.c_str(), m_imports, error);
            if (!loaded)
                std::fprintf(stderr, "[fsr] FSR 3.1 / 4.1 not available: %s: %s\n", path.c_str(), error.c_str());
        }
        if (!loaded)
            return;
        m_create = reinterpret_cast<CreateContext>(pe::symbol("ffxCreateContext"));
        m_destroy = reinterpret_cast<DestroyContext>(pe::symbol("ffxDestroyContext"));
        m_query = reinterpret_cast<Query>(pe::symbol("ffxQuery"));
        m_dispatch = reinterpret_cast<Dispatch>(pe::symbol("ffxDispatch"));
#endif
        if (!m_create || !m_destroy || !m_query || !m_dispatch)
            return;
        uint64_t count = 0;
        ffxQueryDescGetVersions q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        q.device = m_device;
        q.outputCount = &count;
        if (call(m_query, nullptr, &q.header) != FFX_API_RETURN_OK || !count)
            return;
        std::vector<uint64_t> ids(count);
        std::vector<const char *> names(count, nullptr);
        q.versionIds = ids.data();
        q.versionNames = names.data();
        if (call(m_query, nullptr, &q.header) != FFX_API_RETURN_OK)
            return;
        std::string all;
        for (size_t i = 0; i < count && i < ids.size(); ++i) // newest first; the card's driver may add its own
        {
            if (!names[i])
                continue;
            all += std::string(all.empty() ? "" : ", ") + names[i];
            const int slot = std::strncmp(names[i], "4.", 2) == 0 ? 1 : std::strncmp(names[i], "3.1", 3) == 0 ? 0 : -1;
            if (slot >= 0 && !m_ids[slot])
            {
                m_ids[slot] = ids[i];
                m_names[slot] = names[i];
            }
        }
        std::fprintf(stderr, "[fsr] versions on this card: %s\n", all.c_str());
    }

    bool Upscaler::available(TemporalUpscaler version)
    {
        load();
        return m_ids[static_cast<size_t>(version)] != 0u;
    }

    bool Upscaler::prepare(const TemporalUpscaleDesc &d, const std::function<void()> &idle)
    {
        if (!d.color || !d.depth || !d.motion || !d.output || !available(d.version))
            return false;
        const uint32_t ow = d.output->desc().width, oh = d.output->desc().height;
        if (!d.renderWidth || !d.renderHeight || d.renderWidth > ow || d.renderHeight > oh) // it only enlarges
            return false;
        if (m_version == d.version && m_renderW == d.renderWidth && m_renderH == d.renderHeight && m_outputW == ow && m_outputH == oh)
            return m_context != nullptr && !m_failed;
        if (m_context)
        {
            idle();
            destroy();
        }
        m_version = d.version;
        m_renderW = d.renderWidth, m_renderH = d.renderHeight, m_outputW = ow, m_outputH = oh;
        ffxCreateContextDescUpscaleVersion api{};
        api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        api.header.pNext = m_backend;
        api.version = FFX_UPSCALER_VERSION;
        ffxOverrideVersion version{};
        version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        version.header.pNext = &api.header;
        version.versionId = m_ids[static_cast<size_t>(d.version)];
        ffxCreateContextDescUpscale c{};
        c.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        c.header.pNext = &version.header;
        // the GS's colours are what a TV shows (gamma), its depth is larger nearer
        c.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
                  (d.debugView ? FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION : 0) | (debugOn() ? FFX_UPSCALE_ENABLE_DEBUG_CHECKING : 0);
        c.maxRenderSize = {d.renderWidth, d.renderHeight};
        c.maxUpscaleSize = {ow, oh};
        c.fpMessage = debugOn() ? reinterpret_cast<decltype(c.fpMessage)>(&message) : nullptr;
        const uint32_t r = call(m_create, &m_context, &c.header, nullptr);
        m_failed = r != FFX_API_RETURN_OK;
        m_first = !m_failed;
        if (m_failed)
            m_context = nullptr;
        std::fprintf(stderr, "[fsr] FSR %s %ux%u -> %ux%u%s", m_names[static_cast<size_t>(d.version)].c_str(), d.renderWidth,
                     d.renderHeight, ow, oh, m_failed ? "" : "\n");
        if (m_failed)
            std::fprintf(stderr, ": not created (error %u)\n", r);
        return !m_failed;
    }

    bool Upscaler::record(void *commands, const TemporalUpscaleDesc &d, const FfxApiResource &color, const FfxApiResource &depth,
                          const FfxApiResource &motion, const FfxApiResource &output)
    {
        if (!m_context || m_failed)
            return false;
        ffxDispatchDescUpscale u{};
        u.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        u.commandList = commands;
        u.color = color;
        u.depth = depth;
        u.motionVectors = motion;
        u.output = output;
        u.jitterOffset = {d.jitterX, d.jitterY};
        u.motionVectorScale = {d.motionScaleX, d.motionScaleY};
        u.renderSize = {d.renderWidth, d.renderHeight};
        u.upscaleSize = {m_outputW, m_outputH};
        u.enableSharpening = d.sharpness > 0.0f;
        u.sharpness = d.sharpness;
        u.frameTimeDelta = d.frameMs;
        u.preExposure = 1.0f;
        u.reset = d.reset || m_first;
        u.cameraNear = d.cameraNear;
        u.cameraFar = d.cameraFar;
        u.cameraFovAngleVertical = d.cameraFovY;
        u.viewSpaceToMetersFactor = 1.0f;
        u.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB | (d.debugView ? FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW : 0);
        const auto start = std::chrono::steady_clock::now();
        const uint32_t r = call(m_dispatch, &m_context, &u.header);
        if (m_first) // FSR 4's shaders are compiled at its first use on a card: seconds, once (the driver keeps them)
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (ms > 100.0)
                std::fprintf(stderr, "[fsr] first use: %.0f ms\n", ms);
        }
        m_first = false;
        if (r != FFX_API_RETURN_OK)
        {
            std::fprintf(stderr, "[fsr] upscaling failed (error %u): off until the size or the version changes\n", r);
            m_failed = true;
        }
        return !m_failed;
    }

    void Upscaler::destroy()
    {
        if (m_context && m_destroy)
            call(m_destroy, &m_context, nullptr);
        m_context = nullptr;
        m_renderW = m_renderH = m_outputW = m_outputH = 0;
        m_failed = false;
    }
}
