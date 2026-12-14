// [gta-recomp][sa] Portable FSR 1 (EASU + RCAS) spatial upscaler (render/upscaler.h).
#include "render/upscaler.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

namespace render::upscale
{
    namespace
    {
        struct Params
        {
            float rect[4];
            float scale[4];
            int32_t srcMax[2];
            int32_t dstOffset[2];
            float rcasSharp;
            float rcasDamping;
            float exposureGain;
            float pad;
        };
        static_assert(sizeof(Params) == 64, "upscale.hlsl Params layout mismatch");

        std::atomic<int> g_mode{static_cast<int>(Mode::Off)};
        std::atomic<float> g_sharpness{0.8f};

        struct SlotState
        {
            std::unique_ptr<rhi::Texture> easuOut;
            std::unique_ptr<rhi::Buffer> easuParams, rcasParams;
            std::atomic<bool> running{false};
            std::atomic<int> inW{0}, inH{0}, outW{0}, outH{0};
            std::atomic<uint64_t> runs{0};

            void reset()
            {
                easuOut.reset();
                easuParams.reset();
                rcasParams.reset();
                running.store(false, std::memory_order_relaxed);
                inW.store(0, std::memory_order_relaxed);
                inH.store(0, std::memory_order_relaxed);
                outW.store(0, std::memory_order_relaxed);
                outH.store(0, std::memory_order_relaxed);
                runs.store(0, std::memory_order_relaxed);
            }
        };
        constexpr size_t kSlots = 2;
        SlotState g_slots[kSlots];
        std::unique_ptr<rhi::Pipeline> g_easu, g_rcas;
        rhi::Device *g_device = nullptr;
        bool g_pipelinesFailed = false;

        size_t slotIndex(Slot slot)
        {
            const size_t idx = static_cast<size_t>(slot);
            return idx < kSlots ? idx : 0u;
        }

        void fillQuadNdc(float (&rect)[4], int x, int y, int w, int h, int targetW, int targetH)
        {
            rect[0] = static_cast<float>(x) / targetW * 2.0f - 1.0f;
            rect[1] = 1.0f - static_cast<float>(y) / targetH * 2.0f;
            rect[2] = static_cast<float>(x + w) / targetW * 2.0f - 1.0f;
            rect[3] = 1.0f - static_cast<float>(y + h) / targetH * 2.0f;
        }

        void submitPass(rhi::Device &device, rhi::Pipeline &pipe, rhi::Buffer &cb, rhi::Texture &source)
        {
            device.setPipeline(pipe);
            device.setConstants(0, cb);
            device.setTexture(0, &source, nullptr);
            device.draw(4);
            device.setTexture(0, nullptr, nullptr);
        }

        bool ensurePipelines(rhi::Device &device)
        {
            if (g_device != &device)
            {
                shutdown();
                g_device = &device;
            }
            if (g_easu && g_rcas)
                return true;
            if (g_pipelinesFailed)
                return false;
            const Shaders &s = shaders(device.backend());
            if (!s.vs.data || !s.easuPS.data || !s.rcasPS.data)
            {
                g_pipelinesFailed = true;
                return false;
            }
            rhi::PipelineDesc pd{};
            pd.vertex = s.vs;
            pd.topology = rhi::Topology::TriangleStrip;
            pd.pixel = s.easuPS;
            pd.name = "upscale easu";
            g_easu = device.createPipeline(pd);
            pd.pixel = s.rcasPS;
            pd.name = "upscale rcas";
            g_rcas = device.createPipeline(pd);
            if (!g_easu || !g_rcas)
            {
                std::fprintf(stderr, "[upscale] pipeline creation failed on %s: falling back to bilinear\n",
                             rhi::backendName(device.backend()));
                g_easu.reset();
                g_rcas.reset();
                g_pipelinesFailed = true;
                return false;
            }
            return true;
        }

        std::unique_ptr<rhi::Buffer> &ensureParams(rhi::Device &device, std::unique_ptr<rhi::Buffer> &buf)
        {
            if (!buf)
                buf = device.createBuffer({sizeof(Params), rhi::BufferUsage::Constant, true, "upscale params"});
            return buf;
        }

        bool runEasu(rhi::Device &device, SlotState &slot, rhi::Texture &source, int srcW, int srcH, int outW, int outH)
        {
            if (!slot.easuOut || slot.easuOut->desc().width != static_cast<uint32_t>(outW) ||
                slot.easuOut->desc().height != static_cast<uint32_t>(outH))
            {
                rhi::TextureDesc td{};
                td.width = static_cast<uint32_t>(outW);
                td.height = static_cast<uint32_t>(outH);
                td.usage = rhi::UsageRenderTarget | rhi::UsageSampled;
                td.name = "upscale easu";
                slot.easuOut = device.createTexture(td);
                if (!slot.easuOut)
                    return false;
            }
            auto &cb = ensureParams(device, slot.easuParams);
            if (!cb)
                return false;
            Params p{};
            p.rect[0] = -1.0f;
            p.rect[1] = 1.0f;
            p.rect[2] = 1.0f;
            p.rect[3] = -1.0f;
            p.scale[0] = static_cast<float>(srcW) / static_cast<float>(outW);
            p.scale[1] = static_cast<float>(srcH) / static_cast<float>(outH);
            p.scale[2] = 0.5f * p.scale[0] - 0.5f;
            p.scale[3] = 0.5f * p.scale[1] - 0.5f;
            p.srcMax[0] = srcW - 1;
            p.srcMax[1] = srcH - 1;
            p.exposureGain = 1.0f;
            device.updateBuffer(*cb, &p, sizeof(p));

            rhi::PassDesc pass{};
            pass.color = slot.easuOut.get();
            pass.name = "upscale easu";
            device.beginPass(pass);
            submitPass(device, *g_easu, *cb, source);
            device.endPass();
            return true;
        }
    } // namespace

    void setMode(Mode mode)
    {
        g_mode.store(static_cast<int>(mode), std::memory_order_relaxed);
        if (mode != Mode::Fsr1)
        {
            for (SlotState &s : g_slots)
                s.running.store(false, std::memory_order_relaxed);
        }
    }
    Mode mode() { return static_cast<Mode>(g_mode.load(std::memory_order_relaxed)); }
    void setSharpness(float s) { g_sharpness.store(std::clamp(s, 0.0f, 1.0f), std::memory_order_relaxed); }
    float sharpness() { return g_sharpness.load(std::memory_order_relaxed); }

    bool prepare(rhi::Device &device, rhi::Texture &source, int srcW, int srcH, int outX, int outY, int outW, int outH,
                 Slot slotId, Prepared &out)
    {
        out = Prepared{};
        SlotState &slot = g_slots[slotIndex(slotId)];
        // Bypass unless both axes are genuinely enlarged (> 1%), avoiding EASU artifacts on mixed-axis downscales.
        const bool noUpscale = outW <= srcW + srcW / 100 || outH <= srcH + srcH / 100;
        if (mode() != Mode::Fsr1 || srcW <= 0 || srcH <= 0 || outW < 2 || outH < 2 || outW > 16384 || outH > 16384 ||
            noUpscale || !ensurePipelines(device) || !runEasu(device, slot, source, srcW, srcH, outW, outH))
        {
            slot.running.store(false, std::memory_order_relaxed);
            return false;
        }
        if (slotId == Slot::Window && (!slot.running.load(std::memory_order_relaxed) ||
                                       slot.inW.load(std::memory_order_relaxed) != srcW ||
                                       slot.inH.load(std::memory_order_relaxed) != srcH ||
                                       slot.outW.load(std::memory_order_relaxed) != outW ||
                                       slot.outH.load(std::memory_order_relaxed) != outH))
        {
            std::fprintf(stderr, "[upscale] window: fsr1 %dx%d -> %dx%d (x%.2f)\n",
                         srcW, srcH, outW, outH, static_cast<double>(outH) / srcH);
        }
        slot.running.store(true, std::memory_order_relaxed);
        slot.inW.store(srcW, std::memory_order_relaxed);
        slot.inH.store(srcH, std::memory_order_relaxed);
        slot.outW.store(outW, std::memory_order_relaxed);
        slot.outH.store(outH, std::memory_order_relaxed);
        slot.runs.fetch_add(1u, std::memory_order_relaxed);
        out.texture = slot.easuOut.get();
        out.x = outX;
        out.y = outY;
        out.width = outW;
        out.height = outH;
        out.slot = slotId;
        return true;
    }

    void draw(rhi::Device &device, const Prepared &p, int targetW, int targetH, float exposure)
    {
        if (!p.texture || !g_rcas || targetW <= 0 || targetH <= 0)
            return;
        SlotState &slot = g_slots[slotIndex(p.slot)];
        auto &cb = ensureParams(device, slot.rcasParams);
        if (!cb)
            return;
        Params c{};
        fillQuadNdc(c.rect, p.x, p.y, p.width, p.height, targetW, targetH);
        c.srcMax[0] = p.width - 1;
        c.srcMax[1] = p.height - 1;
        c.dstOffset[0] = p.x;
        c.dstOffset[1] = p.y;
        const float s = sharpness();
        c.rcasSharp = s > 0.0f ? std::exp2(-2.0f * (1.0f - s)) : 0.0f;
        c.rcasDamping = 1.0f;
        c.exposureGain = exposure * exposure;
        device.updateBuffer(*cb, &c, sizeof(c));
        submitPass(device, *g_rcas, *cb, *p.texture);
    }

    void shutdown()
    {
        for (SlotState &s : g_slots)
            s.reset();
        g_easu.reset();
        g_rcas.reset();
        g_device = nullptr;
        g_pipelinesFailed = false;
    }

    std::string report(const std::string &extra)
    {
        const SlotState &w = g_slots[slotIndex(Slot::Window)];
        char buf[256];
        const char *modeName = mode() == Mode::Fsr1 ? "fsr1" : "off";
        const char *runName = w.running.load(std::memory_order_relaxed) ? "fsr1" : "off";
        const int inW = w.inW.load(std::memory_order_relaxed);
        const int inH = w.inH.load(std::memory_order_relaxed);
        const int outW = w.outW.load(std::memory_order_relaxed);
        const int outH = w.outH.load(std::memory_order_relaxed);
        const unsigned long long runs = static_cast<unsigned long long>(w.runs.load(std::memory_order_relaxed));
        std::snprintf(buf, sizeof(buf), "ok kind=%s running=%s in=%dx%d out=%dx%d scale=%.3f sharpness=%.2f runs=%llu%s",
                      modeName, runName, inW, inH, outW, outH,
                      inH > 0 ? static_cast<double>(outH) / inH : 0.0,
                      static_cast<double>(sharpness()), runs, extra.c_str());
        return buf;
    }
}
