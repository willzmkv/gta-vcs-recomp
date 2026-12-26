// See presenter.h.
#include "render/presenter.h"

#include "platform/platform.h"
#include "render/gs_shaders.h"
#include "render/ui_renderer.h"
#include "render/upscaler.h"
#include "rhi/rhi.h"

#include "render/kit_renderer.h"

#include "imgui.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace present
{
    namespace
    {
        struct Params
        {
            float rect[4];  // NDC left, top, right, bottom
            float uvMax[2];
            float exposure; // 1.0 = original; post-process exposure multiplier
            float pad;
        };

        std::unique_ptr<rhi::Device> g_device;
        std::unique_ptr<rhi::Pipeline> g_pipeline;
        std::unique_ptr<rhi::Buffer> g_params;
        std::unique_ptr<rhi::Sampler> g_nearest, g_linear;
        std::unique_ptr<rhi::Texture> g_captureTarget;
        std::unique_ptr<rhi::Texture> g_grabTarget; // present::grab (gameplay recording)
        std::unique_ptr<rhi::Texture> g_lumaTarget; // frameLuma
        std::vector<uint8_t> g_captureRgba;
        const void *g_captureHidden = nullptr;
        FrameHook g_frameHook = nullptr;
        // Dear ImGui: the backend's own renderer (D3D11) or render::UiRenderer through the RHI (Vulkan)
        std::unique_ptr<render::UiRenderer> g_ui;
        std::unique_ptr<render::KitRenderer> g_kit;       // the global menu (setMenuFrame)
        const vcs::menu::KitFrame *g_menuFrame = nullptr;
        std::unique_ptr<rhi::Pipeline> g_blurPipeline; // the game blurred behind it (blurBehindMenu)
        std::shared_ptr<rhi::Texture> g_blurTargets[2];

        void uiRender(ImDrawData *data)
        {
            if (g_ui)
                g_ui->render(data);
            else
                g_device->uiRender(data);
        }

        std::atomic<float> g_displayAspect{4.0f / 3.0f};
        int g_backendSetting = -1; // rhi::Backend; -1: the default
        std::atomic<bool> g_postProcessEnabled{false};
        std::atomic<int> g_exposurePercent{100};
        int g_gpuSetting = 0;      // an rhi::Gpu id (0: the fastest card)

        rhi::Backend chooseBackend()
        {
            rhi::Backend b = rhi::defaultBackend();
            const char *env = std::getenv("VCS_RHI");
            if (env && *env)
            {
                if (!rhi::backendFromName(env, b))
                    std::fprintf(stderr, "[present] VCS_RHI=%s not understood (d3d11, vulkan or null)\n", env);
            }
            else if (g_backendSetting >= 0)
                b = static_cast<rhi::Backend>(g_backendSetting);
            if (!rhi::backendBuilt(b))
            {
                std::fprintf(stderr, "[present] the %s renderer is not part of this build: %s\n", rhi::backendName(b),
                             rhi::backendName(rhi::defaultBackend()));
                b = rhi::defaultBackend();
            }
            return b;
        }

        // [gta-recomp][sa] Prepare stage 1 (EASU) before the target pass if upscaling applies to this frame.
        void prepareUpscale(const Picture &picture, int srcWidth, int srcHeight, float aspect, int targetWidth, int targetHeight,
                            float frameAspect, render::upscale::Slot slot, render::upscale::Prepared &up)
        {
            up = render::upscale::Prepared{};
            if (!picture.texture || srcWidth <= 0 || srcHeight <= 0 || targetWidth <= 0 || targetHeight <= 0 || aspect <= 0.0f)
                return;
            float x0 = 0.0f, y0 = 0.0f, w = 0.0f, h = 0.0f;
            fitRect(aspect, frameAspect, static_cast<float>(targetWidth), static_cast<float>(targetHeight), x0, y0, w, h);
            const int x = static_cast<int>(std::lround(x0));
            const int y = static_cast<int>(std::lround(y0));
            const int ow = std::min(static_cast<int>(std::lround(w)), targetWidth - x);
            const int oh = std::min(static_cast<int>(std::lround(h)), targetHeight - y);
            render::upscale::prepare(*g_device, *picture.texture, srcWidth, srcHeight, x, y, ow, oh, slot, up);
        }

        // The bound pass's target is targetWidth x targetHeight; the src region is shown at display aspect `aspect`
        // inside the game's frame (fitRect)
        void drawPicture(const Picture &picture, int srcWidth, int srcHeight, float aspect, int targetWidth, int targetHeight,
                         float frameAspect = 0.0f, const render::upscale::Prepared *up = nullptr, bool exposed = false,
                         float opacity = 1.0f)
        {
            if (!picture.texture || srcWidth <= 0 || srcHeight <= 0 || targetWidth <= 0 || targetHeight <= 0 || aspect <= 0.0f)
                return;
            const float exposure = !exposed && g_postProcessEnabled.load(std::memory_order_relaxed)
                                       ? static_cast<float>(g_exposurePercent.load(std::memory_order_relaxed)) / 100.0f
                                       : 1.0f;
            if (up && up->texture)
            {
                render::upscale::draw(*g_device, *up, targetWidth, targetHeight, exposure);
                return;
            }
            float x0 = 0.0f, y0 = 0.0f, w = 0.0f, h = 0.0f;
            fitRect(aspect, frameAspect, static_cast<float>(targetWidth), static_cast<float>(targetHeight), x0, y0, w, h);
            auto ndcX = [&](float px) { return px / targetWidth * 2.0f - 1.0f; };
            auto ndcY = [&](float py) { return 1.0f - py / targetHeight * 2.0f; };
            const rhi::TextureDesc &td = picture.texture->desc();
            const Params params{{ndcX(x0), ndcY(y0), ndcX(x0 + w), ndcY(y0 + h)},
                                {static_cast<float>(srcWidth) / td.width, static_cast<float>(srcHeight) / td.height},
                                exposure,
                                1.0f - opacity};
            g_device->updateBuffer(*g_params, &params, sizeof(params));
            g_device->setPipeline(*g_pipeline);
            g_device->setConstants(0, *g_params);
            g_device->setTexture(0, picture.texture.get(), picture.linear ? g_linear.get() : g_nearest.get());
            g_device->draw(4);
            g_device->setTexture(0, nullptr, nullptr);
        }
    }

    void setBackend(int backend) { g_backendSetting = backend; }

    void setGpu(int id) { g_gpuSetting = id; }

    int backend() { return static_cast<int>(g_device ? g_device->backend() : chooseBackend()); }

    bool backendNeedsVulkanWindow() { return chooseBackend() == rhi::Backend::Vulkan; }

    void setPostProcessEnabled(bool on) { g_postProcessEnabled.store(on, std::memory_order_relaxed); }
    void setExposurePercent(int percent) { g_exposurePercent.store(percent, std::memory_order_relaxed); }
    bool postProcessEnabled() { return g_postProcessEnabled.load(std::memory_order_relaxed); }
    int exposurePercent() { return g_exposurePercent.load(std::memory_order_relaxed); }

    bool init(int width, int height)
    {
        rhi::DeviceDesc desc;
        desc.backend = chooseBackend();
        desc.gpu = g_gpuSetting;
        desc.nativeWindow = platform::nativeWindow();
        desc.vulkan.instanceExtensions = platform::vulkanInstanceExtensions;
        desc.vulkan.createSurface = platform::vulkanCreateSurface;
        desc.offscreen = platform::windowHidden();
        desc.width = static_cast<uint32_t>(std::max(width, 1));
        desc.height = static_cast<uint32_t>(std::max(height, 1));
        // the API's validation layer: D3D11 debug layer (Graphics Tools), Vulkan's Khronos layer
        const char *debug = std::getenv("PS2X_RHI_DEBUG");
        if (!debug || !*debug)
            debug = std::getenv("PS2X_D3D_DEBUG");
        desc.debug = debug && *debug && *debug != '0';
        std::string error;
        g_device = rhi::createDevice(desc, error);
        if (!g_device && desc.backend == rhi::Backend::D3D12 && rhi::backendBuilt(rhi::Backend::D3D11))
        {
            // no D3D12 device (an old driver, a GPU without it): D3D11, the reference, for this run
            std::fprintf(stderr, "[present] D3D12: %s - D3D11 instead\n", error.c_str());
            desc.backend = rhi::Backend::D3D11;
            g_device = rhi::createDevice(desc, error);
        }
        if (!g_device)
        {
            std::fprintf(stderr, "[present] %s: %s\n", rhi::backendName(desc.backend), error.c_str());
            return false;
        }
        std::fprintf(stderr, "[present] %s on %s\n", rhi::backendName(g_device->backend()), g_device->adapterName().c_str());

        const render::GsShaders &shaders = render::gsShaders(g_device->backend());
        rhi::PipelineDesc pd;
        pd.vertex = shaders.presentVS;
        pd.pixel = shaders.presentPS;
        pd.topology = rhi::Topology::TriangleStrip;
        // alpha-blended over black, as raylib's DrawTexturePro did
        pd.blend.enable = true;
        pd.blend.srcColor = pd.blend.srcAlpha = rhi::BlendFactor::SrcAlpha;
        pd.blend.dstColor = pd.blend.dstAlpha = rhi::BlendFactor::InvSrcAlpha;
        pd.name = "present";
        g_pipeline = g_device->createPipeline(pd);
        g_params = g_device->createBuffer({sizeof(Params), rhi::BufferUsage::Constant, true, "present params"});
        g_nearest = g_device->createSampler({rhi::Filter::Nearest, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
        g_linear = g_device->createSampler({rhi::Filter::Linear, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
        if (!g_pipeline || !g_params || !g_nearest || !g_linear)
        {
            std::fprintf(stderr, "[present] could not create the present pipeline\n");
            return false;
        }
        if (!g_device->uiInit())
        {
            g_ui = std::make_unique<render::UiRenderer>();
            if (!g_ui->init(*g_device))
            {
                std::fprintf(stderr, "[present] Dear ImGui renderer failed\n");
                g_ui.reset();
            }
        }
        return true;
    }

    void shutdown()
    {
        render::upscale::shutdown();
        if (g_ui)
            g_ui->shutdown();
        g_ui.reset();
        g_menuFrame = nullptr;
        g_kit.reset();
        g_blurPipeline.reset();
        g_blurTargets[0].reset();
        g_blurTargets[1].reset();
        g_captureTarget.reset();
        g_grabTarget.reset();
        g_lumaTarget.reset();
        g_captureHidden = nullptr;
        g_frameHook = nullptr;
        g_pipeline.reset();
        g_params.reset();
        g_nearest.reset();
        g_linear.reset();
        g_device.reset();
    }

    rhi::Device *device() { return g_device.get(); }

    Picture createPicture(int width, int height, bool linear)
    {
        Picture p;
        rhi::TextureDesc desc;
        desc.width = static_cast<uint32_t>(std::max(width, 1));
        desc.height = static_cast<uint32_t>(std::max(height, 1));
        desc.usage = rhi::UsageSampled | rhi::UsageDynamic;
        desc.name = "picture";
        p.texture = g_device->createTexture(desc);
        p.width = width;
        p.height = height;
        p.linear = linear;
        return p;
    }

    void updatePicture(const Picture &picture, const void *rgba)
    {
        if (picture.texture)
            g_device->updateTexture(*picture.texture, 0, 0, static_cast<uint32_t>(picture.width), static_cast<uint32_t>(picture.height),
                                    rgba);
    }

    void beginFrame()
    {
        if (!g_ui)
            g_device->uiNewFrame();
    }

    void setDisplayAspect(float aspect) { g_displayAspect.store(aspect, std::memory_order_relaxed); }

    float displayAspect(bool showing3d) { return showing3d ? g_displayAspect.load(std::memory_order_relaxed) : 4.0f / 3.0f; }

    void fitRect(float aspect, float frameAspect, float width, float height, float &x0, float &y0, float &w, float &h)
    {
        // the frame: the target letterboxed at the game's aspect
        float fw = width, fh = height;
        if (frameAspect > 0.0f)
        {
            fh = fw / frameAspect;
            if (fh > height)
            {
                fh = height;
                fw = fh * frameAspect;
            }
        }
        // the picture: letterboxed in the frame
        w = fw;
        h = aspect > 0.0f ? w / aspect : fh;
        if (h > fh)
        {
            h = fh;
            w = h * aspect;
        }
        x0 = (width - w) * 0.5f;
        y0 = (height - h) * 0.5f;
    }

    void setMenuFrame(const vcs::menu::KitFrame *frame) { g_menuFrame = frame; }

    // the menu's textures and buffers, before the pass it is drawn in
    static bool prepareMenu()
    {
        if (!g_menuFrame)
            return false;
        if (!g_kit)
            g_kit = std::make_unique<render::KitRenderer>();
        return g_kit->prepare(*g_device, *g_menuFrame);
    }

    // The game's picture small and blurred, for the menu's pages that let it show; true: drawBlurred() over the picture, in
    // the target's pass. Before that pass.
    static bool blurBehindMenu(const Picture &picture, int srcWidth, int srcHeight, float aspect, int width, int height, float frameAspect)
    {
        if (!g_menuFrame || g_menuFrame->blur <= 0.0f || !picture.texture || width <= 0 || height <= 0)
            return false;
        const uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, 360));
        const uint32_t w = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(h) * width / height)));
        if (!g_blurPipeline)
        {
            const render::GsShaders &shaders = render::gsShaders(g_device->backend());
            rhi::PipelineDesc pd;
            pd.vertex = shaders.presentVS;
            pd.pixel = shaders.menuBlurPS;
            pd.topology = rhi::Topology::TriangleStrip;
            pd.name = "menu blur";
            g_blurPipeline = g_device->createPipeline(pd);
        }
        for (std::shared_ptr<rhi::Texture> &t : g_blurTargets)
            if (!t || t->desc().width != w || t->desc().height != h)
            {
                rhi::TextureDesc desc;
                desc.width = w;
                desc.height = h;
                desc.usage = rhi::UsageRenderTarget | rhi::UsageSampled;
                desc.name = "menu blur";
                t = g_device->createTexture(desc);
            }
        if (!g_blurPipeline || !g_blurTargets[0] || !g_blurTargets[1])
            return false;
        rhi::PassDesc pass;
        pass.color = g_blurTargets[0].get();
        pass.clearColor = true;
        pass.name = "menu blur";
        g_device->beginPass(pass);
        Picture smooth = picture;
        smooth.linear = true;
        drawPicture(smooth, srcWidth, srcHeight, aspect, static_cast<int>(w), static_cast<int>(h), frameAspect);
        g_device->endPass();
        for (int i = 0; i < 4; ++i) // across, down, then both again wider
        {
            const float reach = (0.4f + 0.6f * std::min(g_menuFrame->blur, 1.0f)) * (i < 2 ? 1.0f : 2.0f);
            pass.color = g_blurTargets[(i + 1) & 1].get();
            g_device->beginPass(pass);
            const Params params{{-1.0f, 1.0f, 1.0f, -1.0f}, {1.0f, 1.0f}, (i & 1) ? 0.0f : reach / static_cast<float>(w),
                                (i & 1) ? reach / static_cast<float>(h) : 0.0f};
            g_device->updateBuffer(*g_params, &params, sizeof(params));
            g_device->setPipeline(*g_blurPipeline);
            g_device->setConstants(0, *g_params);
            g_device->setTexture(0, g_blurTargets[i & 1].get(), g_linear.get());
            g_device->draw(4);
            g_device->setTexture(0, nullptr, nullptr);
            g_device->endPass();
        }
        return true;
    }

    // Over the sharp picture, which shows through while the blur comes in or goes: the blurred one is a small copy, so
    // changing one for the other would be seen however little it is blurred.
    static void drawBlurred(int width, int height)
    {
        const Picture blurred{g_blurTargets[0], width, height, true};
        const rhi::TextureDesc &td = g_blurTargets[0]->desc();
        drawPicture(blurred, static_cast<int>(td.width), static_cast<int>(td.height), static_cast<float>(width) / static_cast<float>(height),
                    width, height, 0.0f, nullptr, true, std::min(1.0f, g_menuFrame->blur * 1.5f));
    }

    void drawWindow(const Picture &picture, int srcWidth, int srcHeight, float aspect, int windowWidth, int windowHeight,
                    float frameAspect)
    {
        if (windowWidth > 0 && windowHeight > 0)
            g_device->resize(static_cast<uint32_t>(windowWidth), static_cast<uint32_t>(windowHeight));
        uint32_t w = 0, h = 0;
        g_device->backbufferSize(w, h);
        render::upscale::Prepared up;
        prepareUpscale(picture, srcWidth, srcHeight, aspect, static_cast<int>(w), static_cast<int>(h), frameAspect,
                       render::upscale::Slot::Window, up);
        const bool menu = prepareMenu();
        const bool blurred =
            menu && blurBehindMenu(picture, srcWidth, srcHeight, aspect, static_cast<int>(w), static_cast<int>(h), frameAspect);
        rhi::PassDesc pass;
        pass.clearColor = true;
        pass.name = "window";
        g_device->beginPass(pass);
        drawPicture(picture, srcWidth, srcHeight, aspect, static_cast<int>(w), static_cast<int>(h), frameAspect, &up);
        if (blurred)
            drawBlurred(static_cast<int>(w), static_cast<int>(h));
        if (menu)
            g_kit->draw(*g_device, *g_menuFrame, static_cast<float>(w), static_cast<float>(h));
        uiRender(ImGui::GetDrawData());
        g_device->endPass();
        if (g_frameHook)
            g_frameHook(picture, srcWidth, srcHeight, aspect, frameAspect);
    }

    rhi::Device::PresentMode g_presentMode = rhi::Device::PresentMode::Immediate;

    void setPresentMode(int mode) { g_presentMode = static_cast<rhi::Device::PresentMode>(mode); }
    int presentMode() { return static_cast<int>(g_presentMode); }

    void present()
    {
        g_device->present(g_presentMode);
        static std::vector<rhi::Device::ShownFrame> shown;
        g_device->takeShownFrames(shown);
        if (g_presentMode == rhi::Device::PresentMode::Tearing)
            return; // shown at once, mid-refresh: nothing to be in step with
        for (const rhi::Device::ShownFrame &f : shown)
            platform::displayShown(f.queued, f.shown, f.refresh, f.variable);
    }

    namespace
    {
        bool g_antiLag = false;
    }
    void setAntiLag(bool on) { g_antiLag = on; }
    bool antiLag() { return g_antiLag && g_device && g_device->antiLagOffered(); }
    void frameStart()
    {
        if (!g_device)
            return;
        static bool told = false; // the choice reaches the device here: settings are read before there is one
        if (told != antiLag())
            g_device->setAntiLag(told = antiLag());
        g_device->frameStart();
    }

    void setFrameInputTime(int64_t steadyNs) { g_device->setFrameInputTime(steadyNs); }

    bool frameLuma(const Picture &picture, int srcWidth, int srcHeight, float &mean)
    {
        constexpr int kW = 32, kH = 24;
        if (!picture.texture || srcWidth <= 0 || srcHeight <= 0)
            return false;
        if (!g_lumaTarget)
        {
            rhi::TextureDesc desc;
            desc.width = kW;
            desc.height = kH;
            desc.usage = rhi::UsageRenderTarget | rhi::UsageSampled;
            desc.name = "luma probe";
            g_lumaTarget = g_device->createTexture(desc);
            if (!g_lumaTarget)
                return false;
        }
        rhi::PassDesc pass;
        pass.color = g_lumaTarget.get();
        pass.clearColor = true;
        pass.name = "luma probe";
        g_device->beginPass(pass);
        drawPicture(picture, srcWidth, srcHeight, static_cast<float>(kW) / kH, kW, kH);
        g_device->endPass();
        uint8_t rgba[kW * kH * 4];
        if (!g_device->readTexture(*g_lumaTarget, 0, 0, kW, kH, rgba))
            return false;
        // the middle cells only (20%..80% across, 25%..80% down): the HUD stays out
        double sum = 0.0;
        int n = 0;
        for (int y = kH / 4; y < kH * 4 / 5; ++y)
            for (int x = kW / 5; x < kW * 4 / 5; ++x, ++n)
            {
                const uint8_t *px = rgba + (y * kW + x) * 4;
                sum += 0.299 * px[0] + 0.587 * px[1] + 0.114 * px[2];
            }
        mean = static_cast<float>(sum / n);
        return true;
    }

    namespace
    {
        bool renderCapture(std::unique_ptr<rhi::Texture> &target, const char *name, const Picture &picture, int srcWidth,
                           int srcHeight, float aspect, int width, int height, float frameAspect)
        {
            if (width <= 0 || height <= 0)
                return false;
            if (!target || target->desc().width != static_cast<uint32_t>(width) ||
                target->desc().height != static_cast<uint32_t>(height))
            {
                rhi::TextureDesc desc;
                desc.width = static_cast<uint32_t>(width);
                desc.height = static_cast<uint32_t>(height);
                desc.usage = rhi::UsageRenderTarget | rhi::UsageSampled;
                desc.name = name;
                target = g_device->createTexture(desc);
                if (!target)
                    return false;
            }
            render::upscale::Prepared up;
            prepareUpscale(picture, srcWidth, srcHeight, aspect, width, height, frameAspect, render::upscale::Slot::Capture, up);
            const bool menu = prepareMenu();
            const bool blurred = menu && blurBehindMenu(picture, srcWidth, srcHeight, aspect, width, height, frameAspect);
            rhi::PassDesc pass;
            pass.color = target.get();
            pass.clearColor = true;
            pass.name = name;
            g_device->beginPass(pass);
            drawPicture(picture, srcWidth, srcHeight, aspect, width, height, frameAspect, &up);
            if (blurred)
                drawBlurred(width, height);
            if (menu)
                g_kit->draw(*g_device, *g_menuFrame, static_cast<float>(width), static_cast<float>(height));
            if (ImDrawData *data = ImGui::GetDrawData(); data && data->Valid && data->DisplaySize.x > 0.0f && data->DisplaySize.y > 0.0f)
            {
                ImDrawData scaled = *data; // the window's UI, stretched to the capture size
                scaled.FramebufferScale = ImVec2(width / data->DisplaySize.x, height / data->DisplaySize.y);
                if (g_captureHidden)
                {
                    for (int i = 0; i < scaled.CmdLists.Size; ++i)
                        if (scaled.CmdLists[i] == g_captureHidden)
                        {
                            scaled.TotalVtxCount -= scaled.CmdLists[i]->VtxBuffer.Size;
                            scaled.TotalIdxCount -= scaled.CmdLists[i]->IdxBuffer.Size;
                            scaled.CmdLists.erase(scaled.CmdLists.Data + i);
                            scaled.CmdListsCount = scaled.CmdLists.Size;
                            break;
                        }
                }
                uiRender(&scaled);
            }
            g_device->endPass();
            return true;
        }
    } // namespace

    void setCaptureHiddenList(const void *drawList) { g_captureHidden = drawList; }
    void setFrameHook(FrameHook hook) { g_frameHook = hook; }

    std::shared_ptr<rhi::Readback> grab(const Picture &picture, int srcWidth, int srcHeight, float aspect, int width, int height,
                                        float frameAspect)
    {
        if (!renderCapture(g_grabTarget, "record", picture, srcWidth, srcHeight, aspect, width, height, frameAspect))
            return nullptr;
        return g_device->readTextureAsync(*g_grabTarget, 0, 0, static_cast<uint32_t>(width), static_cast<uint32_t>(height));
    }

    bool capture(const Picture &picture, int srcWidth, int srcHeight, float aspect, int width, int height, std::vector<uint8_t> &rgb,
                 float frameAspect)
    {
        if (!renderCapture(g_captureTarget, "capture", picture, srcWidth, srcHeight, aspect, width, height, frameAspect))
            return false;
        g_captureRgba.resize(static_cast<size_t>(width) * height * 4);
        if (!g_device->readTexture(*g_captureTarget, 0, 0, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                                   g_captureRgba.data()))
            return false;
        rgb.resize(static_cast<size_t>(width) * height * 3);
        for (size_t i = 0, n = static_cast<size_t>(width) * height; i < n; ++i)
        {
            rgb[i * 3 + 0] = g_captureRgba[i * 4 + 0];
            rgb[i * 3 + 1] = g_captureRgba[i * 4 + 1];
            rgb[i * 3 + 2] = g_captureRgba[i * 4 + 2];
        }
        return true;
    }
}
