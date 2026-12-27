// [gta-recomp] Hardware GS renderer (D3D11 through the RHI). See runtime/gs/gs_hw.h.
#include "runtime/ps2_pad.h" // [gta-recomp] the frame's input time
#include "runtime/ps2_present.h" // [gta-recomp] ps2NoteFramesTaken
#include "runtime/ps2_perf.h" // [gta-recomp]
#include "runtime/gs/gs_hw.h"
#include "gs_temporal.h" // [gta-recomp] FSR 3.1 / 4.1
#include "runtime/gs/ps2_gs_memory.h" // [gta-recomp] RectBlocks (lazy uploads)
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_draw_source.h" // [gta-recomp] DrawSources
#include "runtime/gs/gs_upload_cache.h" // [gta-recomp] SPSC lockstep upload cache

#include "runtime/ps2_control.h" // [gta-recomp] keys: physical or injected

#include "render/gs_shaders.h" // [gta-recomp] D3D11 (RHI) execution
#include "render/texture_replacements.h" // [gta-recomp] PCSX2-named PNG packs
#include "render/world_gpu_types.h" // [gta-recomp] WorldArena GPU types and allocators
#include "rhi/rhi.h"
#include "runtime/ps2_hle_survey.h"

#include <stddef.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem> // [gta-recomp] VCS_TEXTURE_DUMP
#include <thread>
#include <mutex>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cmath>  // [gta-recomp] libstdc++ (Linux) does not bring it in
#include "runtime/ps2_host_std.h"

namespace
{
    std::atomic<float> g_hudSqueeze{1.0f}; // [gta-recomp] gsHwSetHudSqueeze
    std::atomic<GSHwAnchorFn> g_hudClassifier{nullptr}; // [gta-recomp] gsHwSetHudClassifier
    std::atomic<bool> g_hudLayer{false};                // [gta-recomp] gsHwSetHudLayer
    std::atomic<GSHwGlyphFn> g_glyphClassifier{nullptr}; // [gta-recomp] gsHwSetGlyphClassifier
    // [gta-recomp] gsHwSetGlyphAtlas: the atlas the GS stage was handed last (that thread only) and its number
    struct GlyphAtlas
    {
        uint32_t w = 0, h = 0;
        std::shared_ptr<const std::vector<uint32_t>> pixels;
        uint64_t generation = 0;
    };
    GlyphAtlas g_glyphAtlas;
    std::atomic<uint64_t> g_glyphDraws{0};
    constexpr uint64_t kGlyphAtlasKey = 0xF1F1F1F100000000ull; // its texture key: no GS texture key has these high bits
    std::atomic<uint32_t> g_outputW{0}, g_outputH{0};   // [gta-recomp] gsHwSetOutputSize
    std::atomic<int> g_renderPct{100};                 // [gta-recomp][sa] gsHwSetRenderPercent (25..100)
    std::atomic<bool> g_displayAtFrame{false};          // [gta-recomp][sa] gsHwSetDisplayAtFrameSize
    std::atomic<int> g_temporal{0};                     // [gta-recomp] gsHwSetTemporalUpscaler
    std::atomic<float> g_temporalSharpness{0.8f};
    std::atomic<float> g_temporalRatio{1.5f};           // [gta-recomp] gsHwSetTemporalRatio
    std::atomic<int> g_temporalHave[2] = {-1, -1};      // gsHwTemporalAvailable(3), (4)
    std::mutex g_temporalReportMutex;
    std::string g_temporalReport = "no frame yet";
    std::mutex g_dropletsMutex;                         // [gta-recomp] gsHwSetDroplets
    std::vector<GSHwDroplet> g_droplets;
    std::atomic<float> g_aspectWidening{1.0f};          // [gta-recomp] gsHwSetAspectWidening
    std::atomic<uint32_t> g_frameW{0}, g_frameH{0};     // [gta-recomp] gsHwSetFrameSize
    struct TargetRole                                   // [gta-recomp] gsHwSetTargetRole
    {
        uint32_t fbp = 0, fbw = 0;
        const char *name = "";
        bool windowScale = false;
    };
    TargetRole g_targetRoles[16];
    std::atomic<uint32_t> g_targetRoleCount{0};
    const TargetRole *targetRole(uint32_t fbp, uint32_t fbw)
    {
        const uint32_t n = g_targetRoleCount.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n; ++i)
            if (g_targetRoles[i].fbp == fbp && (g_targetRoles[i].fbw == fbw || fbw == 0u))
                return &g_targetRoles[i];
        return nullptr;
    }
    struct TargetFilter                                 // [gta-recomp] gsHwSetTargetFilter
    {
        uint32_t fbp = 0, fbw = 0;
        std::atomic<int> mode{0};
    };
    TargetFilter g_targetFilters[4];
    std::atomic<uint32_t> g_targetFilterCount{0};
    std::mutex g_targetFilterMutex; // registration only (readers take the count)
    // the filter mode for draws into (fbp, fbw): 0 none, 1 always, 2 when the source is above 1x
    int targetFilter(uint32_t fbp, uint32_t fbw)
    {
        const uint32_t n = g_targetFilterCount.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n; ++i)
            if (g_targetFilters[i].fbp == fbp && g_targetFilters[i].fbw == fbw)
                return g_targetFilters[i].mode.load(std::memory_order_relaxed);
        return 0;
    }
    // [gta-recomp] any role at fbp (whatever its width) wants the window's scale
    bool windowScaleAt(uint32_t fbp)
    {
        const uint32_t n = g_targetRoleCount.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n; ++i)
            if (g_targetRoles[i].fbp == fbp && g_targetRoles[i].windowScale)
                return true;
        return false;
    }
}

namespace
{
    thread_local uint32_t t_uploadSourceAddress = 0, t_uploadSourceBytes = 0; // [gta-recomp] gsHwSetUploadSource
    std::mutex g_rasterTexturesMutex;                                       // [gta-recomp] guards g_rasterTextures across threads
    std::unordered_map<uint32_t, uint64_t> g_rasterTextures;                // [gta-recomp] raster address -> texture key
}

void gsHwSetUploadSource(uint32_t address, uint32_t bytes)
{
    t_uploadSourceAddress = address;
    t_uploadSourceBytes = bytes;
}

void gsHwTakeUploadSource(uint32_t &address, uint32_t &bytes)
{
    address = t_uploadSourceAddress;
    bytes = t_uploadSourceBytes;
    t_uploadSourceAddress = t_uploadSourceBytes = 0u;
}

uint64_t gsHwTextureForRaster(uint32_t address)
{
    std::lock_guard<std::mutex> lock(g_rasterTexturesMutex);
    const auto it = g_rasterTextures.find(address);
    return it != g_rasterTextures.end() ? it->second : 0u;
}

void gsHwSetTargetRole(uint32_t fbp, uint32_t fbw, const char *name, bool windowScale)
{
    const uint32_t n = g_targetRoleCount.load(std::memory_order_relaxed);
    if (n >= 16u)
        return;
    g_targetRoles[n] = {fbp, fbw, name ? name : "", windowScale};
    g_targetRoleCount.store(n + 1u, std::memory_order_release);
}

void gsHwSetTargetFilter(uint32_t fbp, uint32_t fbw, int mode)
{
    std::lock_guard<std::mutex> lock(g_targetFilterMutex);
    const uint32_t n = g_targetFilterCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
        if (g_targetFilters[i].fbp == fbp && g_targetFilters[i].fbw == fbw)
        {
            g_targetFilters[i].mode.store(mode, std::memory_order_relaxed);
            return;
        }
    if (n >= 4u)
        return;
    g_targetFilters[n].fbp = fbp;
    g_targetFilters[n].fbw = fbw;
    g_targetFilters[n].mode.store(mode, std::memory_order_relaxed);
    g_targetFilterCount.store(n + 1u, std::memory_order_release);
}

void gsHwSetFrameSize(uint32_t width, uint32_t height)
{
    g_frameW.store(width, std::memory_order_relaxed);
    g_frameH.store(height, std::memory_order_relaxed);
}
void gsHwSetRenderPercent(int percent)
{
    g_renderPct.store(std::clamp(percent, 25, 100), std::memory_order_relaxed);
}
int gsHwRenderPercent() { return g_renderPct.load(std::memory_order_relaxed); }
void gsHwSetDisplayAtFrameSize(bool on) { g_displayAtFrame.store(on, std::memory_order_relaxed); }
bool gsHwDisplayAtFrameSize() { return g_displayAtFrame.load(std::memory_order_relaxed); }
void gsHwSetTemporalUpscaler(int version) { g_temporal.store(version == 3 || version == 4 ? version : 0, std::memory_order_relaxed); }
int gsHwTemporalUpscaler() { return g_temporal.load(std::memory_order_relaxed); }
void gsHwSetTemporalRatio(float ratio) { g_temporalRatio.store(std::clamp(ratio, 1.0f, 3.0f), std::memory_order_relaxed); }
float gsHwTemporalRatio() { return g_temporalRatio.load(std::memory_order_relaxed); }
void gsHwFrameSize(uint32_t &width, uint32_t &height)
{
    width = g_frameW.load(std::memory_order_relaxed);
    height = g_frameH.load(std::memory_order_relaxed);
}
void gsHwSetTemporalSharpness(float sharpness) { g_temporalSharpness.store(std::clamp(sharpness, 0.0f, 1.0f), std::memory_order_relaxed); }
int gsHwTemporalAvailable(int version)
{
    return version == 3 || version == 4 ? g_temporalHave[version - 3].load(std::memory_order_relaxed) : 0;
}
std::string gsHwTemporalReport()
{
    std::lock_guard<std::mutex> lock(g_temporalReportMutex);
    return g_temporalReport;
}

void gsHwSetAspectWidening(float widening) { g_aspectWidening.store(widening, std::memory_order_relaxed); }

// [gta-recomp] gsHwShownInputNs (gs_hw.h)
static int64_t steadyNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow().time_since_epoch()).count();
}
// [gta-recomp] gsHwFrameBuildNs: input snapshot -> frame ready for the window (game, render worker, GS stage), the 95th
// percentile of the last 64 frames - the frame lead's estimate (docs/PERFORMANCE.md 19). GS stage thread writes.
static std::atomic<int64_t> g_frameBuildNs{0};
static void noteFrameBuild(int64_t inputNs, int64_t readyNs)
{
    static int64_t recent[64] = {};
    static uint32_t count = 0;
    if (inputNs <= 0 || readyNs <= inputNs || readyNs - inputNs > 200000000ll)
        return;
    recent[count++ % 64u] = readyNs - inputNs;
    const uint32_t n = std::min<uint32_t>(count, 64u);
    int64_t sorted[64];
    std::copy(recent, recent + n, sorted);
    std::nth_element(sorted, sorted + n * 95 / 100, sorted + n);
    g_frameBuildNs.store(sorted[n * 95 / 100], std::memory_order_relaxed);
}
int64_t gsHwFrameBuildNs() { return g_frameBuildNs.load(std::memory_order_relaxed); }

// PS2X_RHI_STATS=1: where a shown frame's input delay goes before the GPU, every 5 s (the RHI reports the total)
static void noteDelayStages(int64_t inputNs, int64_t queuedNs, int64_t takenNs)
{
    static const bool on = std::getenv("PS2X_RHI_STATS") != nullptr;
    static double toQueue = 0.0, inQueue = 0.0;
    static uint64_t n = 0;
    static int64_t last = takenNs;
    if (!on || inputNs <= 0 || queuedNs < inputNs || takenNs < queuedNs)
        return;
    toQueue += (queuedNs - inputNs) / 1e6;
    inQueue += (takenNs - queuedNs) / 1e6;
    ++n;
    if (takenNs - last >= 5000000000ll)
    {
        std::fprintf(stderr, "[gs-hw] input delay by stage: input -> queued %.1f ms (game, render worker, GS stage), queued -> taken %.1f ms\n",
                     toQueue / n, inQueue / n);
        toQueue = inQueue = 0.0;
        n = 0;
        last = takenNs;
    }
}
static std::atomic<int64_t> g_shownInputNs{0};
int64_t gsHwShownInputNs() { return g_shownInputNs.load(std::memory_order_relaxed); }

static std::atomic<bool> g_lastBatchBlank{false}; // [gta-recomp][sa] gsHwLastBatchBlank
bool gsHwLastBatchBlank() { return g_lastBatchBlank.load(std::memory_order_relaxed); }

// [gta-recomp] gsHwSetShowEveryFrame (gs_hw.h). PS2X_HW_QUEUE=<n> / PS2X_HW_BATCH_MAX=<n> (0: all) override either mode.
static std::atomic<bool> g_showEveryFrame{false};
void gsHwSetShowEveryFrame(bool on) { g_showEveryFrame.store(on, std::memory_order_relaxed); }

// [gta-recomp] gsHwSetTextureReplacements: the pack the GS stage takes at its next frame (generation: one per call)
static std::mutex g_packMutex;
static std::shared_ptr<render::TextureReplacements> g_pack;
static std::atomic<uint64_t> g_packGeneration{0};
void gsHwSetTextureReplacements(std::shared_ptr<render::TextureReplacements> pack)
{
    std::lock_guard<std::mutex> lock(g_packMutex);
    g_pack = std::move(pack);
    g_packGeneration.fetch_add(1, std::memory_order_release);
}
namespace
{
    size_t envCount(const char *name, size_t fallback)
    {
        const char *e = std::getenv(name);
        return e && *e ? std::strtoul(e, nullptr, 0) : fallback;
    }
    size_t frameQueueDepth()
    {
        static const size_t forced = envCount("PS2X_HW_QUEUE", 0u);
        return forced ? forced : (g_showEveryFrame.load(std::memory_order_relaxed) ? 1u : 3u);
    }
    size_t frameBatchMax() // 0: no limit
    {
        static const size_t forced = envCount("PS2X_HW_BATCH_MAX", ~size_t(0));
        return forced != ~size_t(0) ? forced : (g_showEveryFrame.load(std::memory_order_relaxed) ? 1u : 0u);
    }
}

void gsHwSetHudSqueeze(float factor) { g_hudSqueeze.store(factor, std::memory_order_relaxed); }
void gsHwSetHudClassifier(GSHwAnchorFn fn) { g_hudClassifier.store(fn, std::memory_order_relaxed); }
void gsHwSetHudLayer(bool on) { g_hudLayer.store(on, std::memory_order_relaxed); }
void gsHwSetGlyphClassifier(GSHwGlyphFn fn) { g_glyphClassifier.store(fn, std::memory_order_relaxed); }
void gsHwSetGlyphAtlas(uint32_t width, uint32_t height, std::shared_ptr<const std::vector<uint32_t>> pixels)
{
    g_glyphAtlas.w = width;
    g_glyphAtlas.h = height;
    g_glyphAtlas.pixels = std::move(pixels);
    ++g_glyphAtlas.generation;
}
uint64_t gsHwGlyphDraws() { return g_glyphDraws.load(std::memory_order_relaxed); }
void gsHwSetOutputSize(uint32_t width, uint32_t height)
{
    g_outputW.store(width, std::memory_order_relaxed);
    g_outputH.store(height, std::memory_order_relaxed);
}
void gsHwSetDroplets(const GSHwDroplet *drops, uint32_t count) // [gta-recomp]
{
    std::lock_guard<std::mutex> lock(g_dropletsMutex);
    if (!drops || !count)
        g_droplets.clear();
    else
        g_droplets.assign(drops, drops + count);
}

static std::atomic<bool> g_stochastic{false}; // [gta-recomp] Shader Stochastic (gs_draw.hlsl SAMPLE_MODE 7)
static std::atomic<uint64_t> g_stochasticDraws{0};
static std::atomic<uint64_t> g_stochasticTextures{0};
void gsHwSetStochastic(bool on) { g_stochastic.store(on, std::memory_order_relaxed); }
uint64_t gsHwStochasticDraws() { return g_stochasticDraws.load(std::memory_order_relaxed); }
uint64_t gsHwStochasticTextures() { return g_stochasticTextures.load(std::memory_order_relaxed); }

static std::atomic<bool> g_hizFreeze{[] {
    const char *e = std::getenv("PS2X_HIZ_FREEZE");
    return e && *e == '1';
}()};
void gsHwSetHiZFreeze(bool on) { g_hizFreeze.store(on, std::memory_order_relaxed); }
bool gsHwHiZFreeze() { return g_hizFreeze.load(std::memory_order_relaxed); }

// [gta-recomp] PS2X_HW_ATE_PRUNE=0 disables proving alpha test (GEQUAL/GREATER) always passes to elide AFAIL 2nd-pass draws (#113).
static bool atePrune()
{
    static const bool on = [] {
        const char *e = std::getenv("PS2X_HW_ATE_PRUNE");
        return !(e && e[0] == '0');
    }();
    return on;
}

static bool earlyStochasticEnabled()
{
    static const bool on = [] {
        const char *e = std::getenv("PS2X_HW_EARLY_STOCHASTIC");
        return !(e && e[0] == '0');
    }();
    return on;
}

static uint8_t computeMinAlpha(const std::vector<uint32_t> &pixels)
{
    if (pixels.empty())
        return 0u;
    uint32_t m = 255u;
    for (uint32_t px : pixels)
        m = std::min(m, px >> 24);
    return static_cast<uint8_t>(m);
}

// [gta-recomp] Classify decoded RGBA8 texture suitability for Deliot & Heitz stochastic tiling: must be opaque
// (>= 32x32, aspect <= 2:1, minA >= 110), textured (3 <= rgbStd < 50), seamlessly wrapping in U/V, and stationary
// across 8x8 blocks / 1D profiles / edge gradients (rejects signs, window grids, road stripes, and HUD icons).
static bool isStochasticSurface(const std::vector<uint32_t> &pixels, uint32_t w, uint32_t h)
{
    if (w < 32u || h < 32u || std::max(w, h) > 2u * std::min(w, h) || pixels.size() != size_t(w) * h)
        return false;
    const size_t n = size_t(w) * h;
    const uint8_t *rgba = reinterpret_cast<const uint8_t *>(pixels.data());
    uint8_t minA = 255u;
    double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumL = 0.0;
    std::vector<float> lum(n);
    for (size_t i = 0; i < n; ++i)
    {
        const uint8_t r = rgba[i * 4u + 0u], g = rgba[i * 4u + 1u], b = rgba[i * 4u + 2u], a = rgba[i * 4u + 3u];
        minA = std::min(minA, a);
        const float l = 0.299f * r + 0.587f * g + 0.114f * b;
        lum[i] = l;
        sumR += r;
        sumG += g;
        sumB += b;
        sumL += l;
    }
    if (minA < 110u) // PS2 opaque alpha is 128; PNG replacements are 255
        return false;
    const double meanR = sumR / n, meanG = sumG / n, meanB = sumB / n, meanL = sumL / n;
    double varRgb = 0.0, varL = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
        const double dr = rgba[i * 4u + 0u] - meanR, dg = rgba[i * 4u + 1u] - meanG, db = rgba[i * 4u + 2u] - meanB;
        const double dl = lum[i] - meanL;
        varRgb += dr * dr + dg * dg + db * db;
        varL += dl * dl;
    }
    const float rgbStd = std::sqrt(static_cast<float>(varRgb / (3.0 * n)));
    const float stdL = std::sqrt(static_cast<float>(varL / n));
    if (rgbStd < 3.0f || rgbStd >= 50.0f)
        return false;
    auto diffPx = [&](size_t i, size_t j) -> float {
        return (std::abs(int(rgba[i * 4u + 0u]) - int(rgba[j * 4u + 0u])) +
                std::abs(int(rgba[i * 4u + 1u]) - int(rgba[j * 4u + 1u])) +
                std::abs(int(rgba[i * 4u + 2u]) - int(rgba[j * 4u + 2u]))) *
               (1.0f / 3.0f);
    };
    double seamU = 0.0, seamV = 0.0;
    for (uint32_t y = 0; y < h; ++y)
        seamU += diffPx(size_t(y) * w, size_t(y) * w + (w - 1u));
    for (uint32_t x = 0; x < w; ++x)
        seamV += diffPx(x, size_t(h - 1u) * w + x);
    seamU /= h;
    seamV /= w;
    double iuSum = 0.0, ivSum = 0.0;
    uint32_t iCnt = 0u;
    for (uint32_t y = 0; y < h; y += 2u)
    {
        const uint32_t ny = (y + 1u) % h;
        for (uint32_t x = 0; x + 1u < w; x += 2u)
        {
            iuSum += diffPx(size_t(y) * w + x, size_t(y) * w + x + 1u);
            ivSum += diffPx(size_t(y) * w + x, size_t(ny) * w + x);
            ++iCnt;
        }
    }
    const float wu = static_cast<float>(seamU / std::max(iuSum / std::max(iCnt, 1u), 2.5));
    const float wv = static_cast<float>(seamV / std::max(ivSum / std::max(iCnt, 1u), 2.5));
    const float seamRel = static_cast<float>(std::max(seamU, seamV) / std::max(rgbStd, 1.0f));
    if (wu >= 1.70f || wv >= 1.70f || seamRel >= 1.55f)
        return false;

    std::vector<float> grads;
    grads.reserve(n);
    size_t flatCnt = 0u;
    for (uint32_t y = 0; y < h; ++y)
    {
        const uint32_t ny = (y + 1u) % h;
        for (uint32_t x = 0; x < w; ++x)
        {
            const uint32_t nx = (x + 1u) % w;
            const float d = 0.5f * (diffPx(size_t(y) * w + x, size_t(y) * w + nx) +
                                    diffPx(size_t(y) * w + x, size_t(ny) * w + x));
            grads.push_back(d);
            if (d < 2.0f)
                ++flatCnt;
        }
    }
    const size_t midIdx = grads.size() / 2u, p95Idx = grads.size() * 95u / 100u;
    std::nth_element(grads.begin(), grads.begin() + p95Idx, grads.end());
    const float gP95 = grads[p95Idx];
    std::nth_element(grads.begin(), grads.begin() + midIdx, grads.begin() + p95Idx);
    const float gMed = grads[midIdx];
    const float spike = gP95 / std::max(gMed, 0.5f);
    const float flatFrac = static_cast<float>(flatCnt) / static_cast<float>(grads.size());
    if (spike >= 4.5f || flatFrac >= 0.30f)
        return false;

    double ringSum = 0.0, ringSq = 0.0;
    size_t ringN = 0u;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            if (x < 2u || x + 2u >= w || y < 2u || y + 2u >= h)
            {
                const float v = lum[size_t(y) * w + x];
                ringSum += v;
                ringSq += double(v) * v;
                ++ringN;
            }
    const double ringMean = ringSum / ringN;
    const float ringStd = std::sqrt(static_cast<float>(std::max(0.0, ringSq / ringN - ringMean * ringMean)));
    if (ringStd / std::max(stdL, 1.0f) <= 0.48f)
        return false;

    const uint32_t bw = w / 8u, bh = h / 8u;
    float bMean[64], bStd[64];
    int k = 0, quietCnt = 0;
    double macroVar = 0.0;
    for (uint32_t by = 0; by < 8u; ++by)
        for (uint32_t bx = 0; bx < 8u; ++bx)
        {
            double s1 = 0.0, s2 = 0.0;
            const size_t cnt = size_t(bw) * bh;
            for (uint32_t y = by * bh; y < (by + 1u) * bh; ++y)
                for (uint32_t x = bx * bw; x < (bx + 1u) * bw; ++x)
                {
                    const float v = lum[size_t(y) * w + x];
                    s1 += v;
                    s2 += double(v) * v;
                }
            const float bm = static_cast<float>(s1 / cnt);
            const float bs = std::sqrt(static_cast<float>(std::max(0.0, s2 / cnt - double(bm) * bm)));
            bMean[k] = bm;
            bStd[k] = bs;
            macroVar += double(bm - meanL) * double(bm - meanL);
            if (bs < 1.2f)
                ++quietCnt;
            ++k;
        }
    std::sort(bStd, bStd + 64);
    const float m8 = std::sqrt(static_cast<float>(macroVar / 64.0)) / std::max(stdL, 1.0f);
    const float unif = bStd[57] / std::max((bStd[31] + bStd[32]) * 0.5f, 0.5f);
    const float quiet = quietCnt / 64.0f;
    if (m8 >= 0.72f || unif >= 2.00f || quiet >= 0.25f)
        return false;
    if (m8 >= 0.56f && spike >= 3.2f)
        return false;

    std::vector<float> colL(w, 0.0f), rowL(h, 0.0f);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
        {
            const float v = lum[size_t(y) * w + x];
            colL[x] += v;
            rowL[y] += v;
        }
    for (uint32_t x = 0; x < w; ++x)
        colL[x] /= h;
    for (uint32_t y = 0; y < h; ++y)
        rowL[y] /= w;
    double colVar = 0.0, rowVar = 0.0;
    float maxStep = 0.0f;
    for (uint32_t x = 0; x < w; ++x)
    {
        colVar += double(colL[x] - meanL) * double(colL[x] - meanL);
        maxStep = std::max(maxStep, std::abs(colL[x] - colL[(x + 1u) % w]));
    }
    for (uint32_t y = 0; y < h; ++y)
    {
        rowVar += double(rowL[y] - meanL) * double(rowL[y] - meanL);
        maxStep = std::max(maxStep, std::abs(rowL[y] - rowL[(y + 1u) % h]));
    }
    const float axisRatio = std::max(std::sqrt(static_cast<float>(colVar / w)), std::sqrt(static_cast<float>(rowVar / h))) /
                            std::max(stdL, 1.0f);
    if (axisRatio >= 0.55f || (maxStep / std::max(stdL, 1.0f)) >= 1.35f)
        return false;

    auto acPeak = [&](const std::vector<float> &arr) -> float {
        const uint32_t len = static_cast<uint32_t>(arr.size());
        double norm = 0.0;
        for (uint32_t idx = 0; idx < len; ++idx)
            norm += double(arr[idx] - meanL) * double(arr[idx] - meanL);
        if (norm < 1e-3)
            return 0.0f;
        float best = 0.0f;
        for (uint32_t lag = 5u; lag <= len / 2u; ++lag)
        {
            double dot = 0.0;
            for (uint32_t idx = 0; idx < len; ++idx)
                dot += double(arr[idx] - meanL) * double(arr[(idx + lag) % len] - meanL);
            best = std::max(best, static_cast<float>(dot / norm));
        }
        return best;
    };
    const float acC = acPeak(colL), acR = acPeak(rowL);
    return std::min(acC, acR) < 0.52f && std::max(acC, acR) < 0.85f;
}

GSHwOptions GSHwOptions::fromEnvironment()
{
    GSHwOptions o;
    if (const char *s = std::getenv("PS2X_HW_SCALE"))
    {
        // [gta-recomp] 0: the native frame (the picture's targets at the window's resolution, the rest at 1x)
        const int v = std::atoi(s);
        o.nativeFrame = v == 0 && s[0] == '0';
        o.scale = o.nativeFrame ? 1u : std::clamp<uint32_t>(static_cast<uint32_t>(v), 1u, 8u);
    }
    if (const char *s = std::getenv("PS2X_HW_MSAA")) // [gta-recomp] 2, 4, 8
    {
        const int v = std::atoi(s);
        o.msaa = v >= 8 ? 8u : v >= 4 ? 4u : v >= 2 ? 2u : 1u;
    }
    if (const char *s = std::getenv("PS2X_HW_ANISO")) // [gta-recomp] 2..16
        o.anisotropy = static_cast<uint32_t>(std::clamp(std::atoi(s), 0, 16));
    return o;
}

namespace
{
    // ------------------------------------------------------------------------------------------------------
    // Recorded data (game thread -> main thread)
    // ------------------------------------------------------------------------------------------------------
    struct HwVertex
    {
        float x, y, z;    // PS2 pixels in the target; depth 0..1
        float s, t, q;    // STQ, or U/V in texels with q = 1 (FST)
        uint8_t r, g, b, a;
        float fog;        // 0..1 (1 = no fog)
    };

    // Everything that selects GPU state for a draw. Compared bytewise to merge consecutive primitives.
    struct HwState
    {
        uint32_t fbp, fbw, fpsm, fbmsk;
        uint32_t zbp, zpsm;
        uint16_t scx0, scy0, scx1, scy1;
        uint8_t zte, ztst, zmsk, ate, atst, aref, afail, abe;
        uint8_t ba, bb, bc, bd, fix, tme, tfx, tcc;
        uint8_t fst, linear, wms, wmt, fge, fogR, fogG, fogB;
        uint8_t iip, mode, texIsRt, rtFull; // rtFull [gta-recomp]: 1 a render target read 1:1 (rtFullScale); 2 a
                                            // minifying copy into a filtered target (gsHwSetTargetFilter, markFiltered)
        uint8_t filterX4, filterY4;         // [gta-recomp] rtFull 2: one target pixel's footprint in source texels, x4
        uint16_t filterU, filterV;          // [gta-recomp] rtFull 2: the source's extent the copy reads (texels)
        uint8_t zFar, filterSpare;          // [gta-recomp][sa] zFar: every vertex at far plane; filterSpare: TEX1 bias + noMips (no padding: HwState is compared bytewise)
        uint16_t tw, th, minu, maxu, minv, maxv;
        uint32_t rtFbp;
        uint16_t rtOx, rtOy;
        uint64_t texKey;
    };
    static_assert(std::is_trivially_copyable_v<HwState>);
    static_assert(sizeof(HwState) == 96u);

    enum class CmdType : uint8_t
    {
        Draw,
        TexCreate,
        TexDelete,
        RtUpload,
        RtDrop,
        Clear,
        DepthFill,
        MeshCreate, // [gta-recomp] packet-level HLE (GSNativeDraw)
        MeshDelete,
        NativeDraw,
        HudDraw, // [gta-recomp] a DrawCmd for the native HUD layer (gsHwSetHudLayer)
    };

    struct Cmd
    {
        CmdType type;
        uint32_t index; // into the frame's typed array
    };

    struct DrawCmd
    {
        HwState s;
        uint32_t first, count;
        uint32_t source = 0u; // [gta-recomp] gsCurrentDrawSource() when recorded (DrawSources)
        // [gta-recomp] a HudDraw's widescreen squeeze, applied in the layer after its pixel snapping (appendHudDraw):
        // x' = pivot + (x - pivot) * squeeze in GS pixel-centre coordinates, the scissor alike (1 = none)
        float hudPivot = 0.0f, hudSqueeze = 1.0f;
        int16_t minVertAlpha = -1; // [gta-recomp] minimum vertex alpha across primitives when known (atePrune)
        bool exact = false; // [gta-recomp] kGSHwExactMark: not snapped
    };

    // [gta-recomp] A texture made on a helper thread (a free-threaded device: D3D11, Vulkan; HwBackend::makeTextureEarly): its
    // pixels go there, the texture comes back; the main thread takes it when it executes the TexCreate.
    struct EarlyTexture
    {
        uint32_t w = 0, h = 0;
        bool mipChain = false; // anisotropic filtering: buildMipChain there
        std::vector<uint32_t> pixels, mips;
        // [gta-recomp] deferred VRAM decode on helper thread (PS2X_HW_EARLY_DECODE)
        bool deferredDecode = false;
        GSDrawState decodeState{};
        bool hasPalette = false;
        uint32_t palette[256]{};
        std::vector<uint8_t> vramSlice;
        // [gta-recomp] a pack DDS/PNG made from its stored levels or pixels (levels: 1 without anisotropic filtering)
        std::shared_ptr<const render::ReplacementImage> replacement;
        uint32_t levels = 1;
        size_t bytes = 0;
        uint8_t minAlpha = 0;
        bool stochastic = false; // [gta-recomp] preserved across deferredDecode / helper jobs
        bool checkStochastic = false; // [gta-recomp] run isStochasticSurface on helper thread
        render::TextureHash128 hash{};
        uint32_t contentFormat = uint32_t(rhi::Format::RGBA8);
        uint32_t contentMips = 1u;
        bool hasHash = false;
        std::unique_ptr<rhi::Texture> made;
        std::atomic<bool> done{false};
    };

    struct TexCreate
    {
        uint64_t key;
        uint32_t w, h;
        std::vector<uint32_t> pixels;
        std::vector<uint32_t> mips; // [gta-recomp] anisotropic filtering: levels 1.. after each other (buildMipChain)
        std::shared_ptr<EarlyTexture> early; // [gta-recomp] being made on a helper thread (pixels moved there)
        std::shared_ptr<const render::ReplacementImage> replacement; // [gta-recomp] decoded asynchronously
        uint8_t minAlpha = 0;
        bool stochastic = false; // [gta-recomp] eligible for procedural stochastic tiling (isStochasticSurface)
    };

    // [gta-recomp] The levels of a texture: level 0 (pixels) then its mips, as createTextureLevels takes them.
    uint32_t mipLevels(const std::vector<uint32_t> &pixels, const std::vector<uint32_t> &mips, uint32_t w, uint32_t h,
                       const void *(&levels)[16])
    {
        uint32_t count = 0;
        levels[count++] = pixels.data();
        size_t at = 0;
        for (uint32_t lw = w, lh = h; (lw > 1u || lh > 1u) && count < 16u;)
        {
            lw = std::max(1u, lw >> 1), lh = std::max(1u, lh >> 1);
            levels[count++] = mips.data() + at;
            at += size_t(lw) * lh;
        }
        return count;
    }

    inline bool cutoutAlphaFix()
    {
        static const bool on = [] {
            const char *e = std::getenv("PS2X_HW_ALPHA_FIX");
            return !(e && e[0] == '0');
        }();
        return on;
    }

    // [gta-recomp] PS2/PSP foliage & fence cutouts often store black (0,0,0) in a==0 texels and premultiplied-over-black
    // RGB in semi-transparent edge texels (0 < a < 96), which creates black outlines under straight-alpha blending / bilinear
    // filtering and darkens/erodes mip chains. Dilate valid RGB into a==0 and lift black-matted edge texels (excluding
    // intentional black-outlined HUD/font textures) while keeping alpha unchanged. PS2X_HW_ALPHA_FIX=0 disables both.
    void dilateCutoutEdges(std::vector<uint32_t> &pixels, uint32_t w, uint32_t h)
    {
        if (!cutoutAlphaFix() || w < 16u || h < 16u || pixels.size() != size_t(w) * h)
            return;
        size_t a0 = 0, a0Blk = 0, core = 0, coreBlk = 0;
        uint64_t coreMaxSum = 0;
        for (uint32_t px : pixels)
        {
            const uint32_t r = px & 0xFFu, g = (px >> 8) & 0xFFu, b = (px >> 16) & 0xFFu, a = (px >> 24) & 0xFFu;
            const uint32_t mx = std::max({r, g, b});
            if (a == 0u)
            {
                ++a0;
                if (mx <= 4u)
                    ++a0Blk;
            }
            else if (a >= 96u)
            {
                ++core;
                if (mx <= 4u)
                    ++coreBlk;
                coreMaxSum += mx;
            }
        }
        if (a0 < 16u || core < 16u)
            return;

        const bool liftBlackFringe = (a0Blk * 4u >= a0 * 3u) && (coreMaxSum >= uint64_t(core) * 20u) && (coreBlk * 8u <= core);
        std::vector<uint32_t> src = pixels;
        if (liftBlackFringe)
        {
            for (int pass = 0; pass < 2; ++pass)
            {
                const uint32_t minSrcA = (pass == 0) ? 96u : 1u;
                for (uint32_t y = 0; y < h; ++y)
                {
                    for (uint32_t x = 0; x < w; ++x)
                    {
                        const uint32_t px = src[size_t(y) * w + x];
                        const uint32_t a = (px >> 24) & 0xFFu;
                        if (a == 0u || a >= 96u)
                            continue;
                        const uint32_t r = px & 0xFFu, g = (px >> 8) & 0xFFu, b = (px >> 16) & 0xFFu;
                        const uint32_t pmx = std::max({r, g, b});
                        if (pmx >= 32u)
                            continue;
                        uint32_t sumR = 0, sumG = 0, sumB = 0, cnt = 0, bestMax = 0;
                        bool adjBlackCore = false;
                        for (int dy = -1; dy <= 1 && !adjBlackCore; ++dy)
                        {
                            const int ny = static_cast<int>(y) + dy;
                            if (ny < 0 || ny >= static_cast<int>(h))
                                continue;
                            for (int dx = -1; dx <= 1; ++dx)
                            {
                                if (dx == 0 && dy == 0)
                                    continue;
                                const int nx = static_cast<int>(x) + dx;
                                if (nx < 0 || nx >= static_cast<int>(w))
                                    continue;
                                const uint32_t np = src[size_t(ny) * w + nx];
                                const uint32_t na = (np >> 24) & 0xFFu;
                                const uint32_t nr = np & 0xFFu, ng = (np >> 8) & 0xFFu, nb = (np >> 16) & 0xFFu;
                                const uint32_t nmx = std::max({nr, ng, nb});
                                if (na >= 96u && nmx <= 4u)
                                {
                                    adjBlackCore = true;
                                    break;
                                }
                                if (na >= minSrcA && nmx >= 20u)
                                {
                                    const uint32_t wt = (dx == 0 || dy == 0) ? 2u : 1u;
                                    sumR += nr * wt;
                                    sumG += ng * wt;
                                    sumB += nb * wt;
                                    cnt += wt;
                                    bestMax = std::max(bestMax, nmx);
                                }
                            }
                        }
                        if (!adjBlackCore && cnt > 0u && pmx * 2u < bestMax)
                        {
                            const uint32_t nr = (sumR + (cnt >> 1)) / cnt;
                            const uint32_t ng = (sumG + (cnt >> 1)) / cnt;
                            const uint32_t nb = (sumB + (cnt >> 1)) / cnt;
                            pixels[size_t(y) * w + x] = (a << 24) | (nb << 16) | (ng << 8) | nr;
                        }
                    }
                }
                src = pixels;
            }
        }

        std::vector<uint8_t> valid(pixels.size(), 0u);
        for (size_t i = 0; i < pixels.size(); ++i)
            valid[i] = ((pixels[i] >> 24) >= 16u) ? 1u : 0u;
        for (int pass = 0; pass < 2; ++pass)
        {
            std::vector<uint8_t> nextValid = valid;
            bool changed = false;
            for (uint32_t y = 0; y < h; ++y)
            {
                for (uint32_t x = 0; x < w; ++x)
                {
                    const size_t idx = size_t(y) * w + x;
                    if (valid[idx] || (src[idx] >> 24) != 0u)
                        continue;
                    uint32_t sumR = 0, sumG = 0, sumB = 0, wsum = 0;
                    for (int dy = -1; dy <= 1; ++dy)
                    {
                        const int ny = static_cast<int>(y) + dy;
                        if (ny < 0 || ny >= static_cast<int>(h))
                            continue;
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            if (dx == 0 && dy == 0)
                                continue;
                            const int nx = static_cast<int>(x) + dx;
                            if (nx < 0 || nx >= static_cast<int>(w))
                                continue;
                            const size_t nidx = size_t(ny) * w + nx;
                            if (!valid[nidx])
                                continue;
                            const uint32_t np = src[nidx];
                            const uint32_t wt = (dx == 0 || dy == 0) ? 2u : 1u;
                            sumR += (np & 0xFFu) * wt;
                            sumG += ((np >> 8) & 0xFFu) * wt;
                            sumB += ((np >> 16) & 0xFFu) * wt;
                            wsum += wt;
                        }
                    }
                    if (wsum > 0u)
                    {
                        const uint32_t nr = (sumR + (wsum >> 1)) / wsum;
                        const uint32_t ng = (sumG + (wsum >> 1)) / wsum;
                        const uint32_t nb = (sumB + (wsum >> 1)) / wsum;
                        pixels[idx] = (nb << 16) | (ng << 8) | nr;
                        nextValid[idx] = 1u;
                        changed = true;
                    }
                }
            }
            if (!changed)
                break;
            src = pixels;
            valid.swap(nextValid);
        }
    }

    // [gta-recomp] The mip chain of a w x h RGBA8 texture, levels 1.. down to 1x1 one after the other: each texel the
    // rounded mean of the 2x2 texels above it (edge texels repeated where a level is 1 wide or high) - what
    // GenerateMips / linear blits made on the GPU before, built on the GS stage instead (PERFORMANCE.md 21: a burst of new
    // textures was a burst of render-target textures and mip passes on the main thread). When PS2X_HW_ALPHA_FIX!=0 and
    // alpha varies across the 2x2 quad, RGB is alpha-weighted and cutout edge alpha is softly preserved against erosion.
    void buildMipChain(const std::vector<uint32_t> &base, uint32_t w, uint32_t h, std::vector<uint32_t> &out)
    {
        out.clear();
        size_t total = 0;
        for (uint32_t lw = w, lh = h; lw > 1u || lh > 1u;)
        {
            lw = std::max(1u, lw >> 1), lh = std::max(1u, lh >> 1);
            total += size_t(lw) * lh;
        }
        out.resize(total);
        const bool alphaAware = cutoutAlphaFix();
        const uint32_t *src = base.data();
        uint32_t *dst = out.data();
        for (uint32_t sw = w, sh = h; sw > 1u || sh > 1u;)
        {
            const uint32_t dw = std::max(1u, sw >> 1), dh = std::max(1u, sh >> 1);
            for (uint32_t y = 0; y < dh; ++y)
            {
                const uint32_t *r0 = src + size_t(std::min(2u * y, sh - 1u)) * sw;
                const uint32_t *r1 = src + size_t(std::min(2u * y + 1u, sh - 1u)) * sw;
                for (uint32_t x = 0; x < dw; ++x)
                {
                    const uint32_t x0 = std::min(2u * x, sw - 1u), x1 = std::min(2u * x + 1u, sw - 1u);
                    const uint32_t a = r0[x0], b = r0[x1], c = r1[x0], d = r1[x1];
                    const uint32_t aa = a >> 24, ab = b >> 24, ac = c >> 24, ad = d >> 24;
                    if (!alphaAware || (aa == ab && ab == ac && ac == ad))
                    {
                        // two channels at a time in 16-bit lanes: (a + b + c + d + 2) >> 2 per channel
                        const uint32_t lo = ((a & 0x00FF00FFu) + (b & 0x00FF00FFu) + (c & 0x00FF00FFu) + (d & 0x00FF00FFu) + 0x00020002u) >> 2;
                        const uint32_t hi = (((a >> 8) & 0x00FF00FFu) + ((b >> 8) & 0x00FF00FFu) + ((c >> 8) & 0x00FF00FFu) +
                                             ((d >> 8) & 0x00FF00FFu) + 0x00020002u) >> 2;
                        dst[size_t(y) * dw + x] = (lo & 0x00FF00FFu) | ((hi & 0x00FF00FFu) << 8);
                        continue;
                    }
                    const uint32_t sumA = aa + ab + ac + ad;
                    const uint32_t maxA = std::max({aa, ab, ac, ad});
                    const uint32_t minA = std::min({aa, ab, ac, ad});
                    uint32_t outA = (sumA + 2u) >> 2;
                    if (maxA >= 96u && minA <= 16u && outA >= 32u)
                        outA = (outA * 3u + maxA + 2u) >> 2;
                    uint32_t outR, outG, outB;
                    if (sumA > 0u)
                    {
                        const uint32_t half = sumA >> 1;
                        outR = (((a & 0xFFu) * aa + (b & 0xFFu) * ab + (c & 0xFFu) * ac + (d & 0xFFu) * ad) + half) / sumA;
                        outG = ((((a >> 8) & 0xFFu) * aa + ((b >> 8) & 0xFFu) * ab + ((c >> 8) & 0xFFu) * ac + ((d >> 8) & 0xFFu) * ad) + half) / sumA;
                        outB = ((((a >> 16) & 0xFFu) * aa + ((b >> 16) & 0xFFu) * ab + ((c >> 16) & 0xFFu) * ac + ((d >> 16) & 0xFFu) * ad) + half) / sumA;
                    }
                    else
                    {
                        outR = ((a & 0xFFu) + (b & 0xFFu) + (c & 0xFFu) + (d & 0xFFu) + 2u) >> 2;
                        outG = (((a >> 8) & 0xFFu) + ((b >> 8) & 0xFFu) + ((c >> 8) & 0xFFu) + ((d >> 8) & 0xFFu) + 2u) >> 2;
                        outB = (((a >> 16) & 0xFFu) + ((b >> 16) & 0xFFu) + ((c >> 16) & 0xFFu) + ((d >> 16) & 0xFFu) + 2u) >> 2;
                    }
                    dst[size_t(y) * dw + x] = (outA << 24) | (outB << 16) | (outG << 8) | outR;
                }
            }
            src = dst;
            dst += size_t(dw) * dh;
            sw = dw, sh = dh;
        }
    }

    struct RtUpload
    {
        uint32_t fbp, fbw, x, y, w, h;
        std::vector<uint32_t> pixels;
    };

    struct ClearCmd
    {
        HwState s; // target + scissor
        uint32_t rgba;
    };

    // [gta-recomp] A flat colour draw into the memory of a depth buffer, as a depth clear of the rows it covers.
    struct DepthFillCmd
    {
        uint32_t zbp, width, y0, y1; // depth-buffer pixels
        float value;                 // 0..1, same scale as HwVertex::z
    };

    // [gta-recomp] static vertex data of a native draw, kept on the GPU by content
    struct MeshCreate
    {
        uint64_t key = 0;
        uint32_t stride = 0, count = 0;
        uint32_t kind = 0; // GSNativeDraw::Kind
        int16_t minVertAlpha = -1;
        std::vector<uint8_t> bytes;
    };

    struct NativeDrawCmd
    {
        HwState s;
        uint64_t meshKey = 0;
        uint32_t kind = 0, drawCount = 0;
        bool transient = false;
        uint8_t constantCount = 124;
        uint32_t transientOffset = 0; // bytes into the frame's nativeBytes
        uint32_t instanceFirst = 0, instanceCount = 0; // [gta-recomp] instanced (vs_lit_inst): floats into nativeInstances
        float constants[128];         // the kind's constantCount + [124..127] = (XYOFFSET x, y in pixels, Z scale, 0)
    };

    struct Frame
    {
        std::vector<Cmd> cmds;
        std::vector<HwVertex> vertices;
        std::vector<DrawCmd> draws;
        std::vector<TexCreate> textures;
        std::vector<uint64_t> texDeletes;
        std::vector<RtUpload> rtUploads;
        std::vector<uint32_t> rtDrops;
        std::vector<ClearCmd> clears;
        std::vector<DepthFillCmd> depthFills;
        std::vector<MeshCreate> meshes;
        std::vector<uint64_t> meshDeletes;
        std::vector<NativeDrawCmd> nativeDraws;
        std::vector<uint8_t> nativeBytes; // transient native vertices
        std::vector<float> nativeInstances; // [gta-recomp] instanced native draws' per-instance rows
        uint64_t nativeVertices = 0;
        bool had3d = false; // [gta-recomp] any depth-tested or native draw (widescreen presentation)
        int64_t inputNs = 0; // [gta-recomp] the input snapshot the game read for this frame (gsHwShownInputNs)
        int64_t queuedNs = 0, takenNs = 0; // [gta-recomp] put in / taken from the queue (PS2X_RHI_STATS: input delay by stage)
        int64_t builtNs = 0; // [gta-recomp] the game finished recording it (before any queue wait): the motion blur's clock
        int8_t wide3d = -1; // [gta-recomp] recorded for a wide picture (frameWide): draws squeezed into the buffer; -1: not asked
        int8_t shown = -1;  // [gta-recomp] its shape, decided when executed (decideShape): 1 wide, 0 4:3
        bool menu = false;  // [gta-recomp] has primitives the classifier names as the game's menu (GSHwAnchorMenu)
        uint64_t privRegs[15]{};
        // Display from CPU VRAM when no render target holds the displayed buffer.
        std::vector<uint32_t> cpuDisplay;
        uint32_t cpuDisplayW = 0, cpuDisplayH = 0;
        bool displayFromRt = false;
        uint32_t displayFbp = 0, displayX = 0, displayY = 0, displayW = 0, displayH = 0;
    };

    // [gta-recomp] Draw sources (gsHwDrawSourceReport): per executed frame, what the native renderer drew (native draws,
    // HUD layer, native post-effect passes) and what was still drawn from GS primitives, by where their GIF packets came
    // from (runtime/gs/gs_draw_source.h: a VU1 program, a C++ reproduction of one, PATH2, PATH3). Totals go to the perf
    // counters; the per-kind table is kept once asked for. Main thread (the executor and the control channel).
    class DrawSources
    {
    public:
        DrawSources()
        {
            const char *e = std::getenv("PS2X_HW_DRAW_SOURCES");
            m_log = e && e[0] && e[0] != '0';
            m_table = m_log;
        }

        void gsDraw(const Frame &f, const DrawCmd &d)
        {
            const bool packed = gsDrawSourcePacked(d.source);
            if (packed) // recorded from whole packets, not through the GS front end
            {
                ++m_frame.packed;
                m_frame.packedVertices += d.count;
                if (d.s.ate && d.s.atst != 1u && d.s.afail != 0u)
                    ++m_frame.packedAfail;
            }
            else
            {
                ++m_frame.gs;
                m_frame.gsVertices += d.count;
                const uint32_t path = gsDrawSourcePath(d.source);
                ++(path == 1u ? (gsDrawSourceNative(d.source) ? m_frame.hle : m_frame.vu1) : path == 2u ? m_frame.path2 : m_frame.path3);
            }
            if (!m_table)
                return;
            const HwState &s = d.s;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            bool far = true;
            for (uint32_t i = 0; i < d.count; ++i)
            {
                const HwVertex &v = f.vertices[d.first + i];
                x0 = std::min(x0, v.x);
                x1 = std::max(x1, v.x);
                y0 = std::min(y0, v.y);
                y1 = std::max(y1, v.y);
                far = far && v.z >= 0.99999f;
            }
            // covers its whole scissor (screen effects, fades, copies)
            const bool full = x0 <= s.scx0 + 1.0f && x1 >= s.scx1 && y0 <= s.scy0 + 1.0f && y1 >= s.scy1;
            const uint64_t key = (uint64_t(gsDrawSourceProgram(d.source)) << 48) | (uint64_t(d.source & 7u) << 45) |
                                 (uint64_t(s.fbp & 0x1FFu) << 36) | (uint64_t(s.fbw & 0x3Fu) << 30) | (uint64_t(s.tme & 1u) << 29) |
                                 (uint64_t(s.texIsRt & 1u) << 28) | (uint64_t(s.mode & 3u) << 26) | (uint64_t(s.abe & 1u) << 25) |
                                 (uint64_t(s.zte & 1u) << 24) | (uint64_t(s.ztst & 3u) << 22) | (uint64_t(s.zmsk & 1u) << 21) |
                                 (uint64_t(s.fst & 1u) << 20) | (uint64_t(s.fge & 1u) << 19) | (uint64_t(s.ate & 1u) << 18) |
                                 (uint64_t(full) << 17) | (uint64_t(far) << 16) |
                                 (uint64_t((s.ba & 3u) | (s.bb & 3u) << 2 | (s.bc & 3u) << 4 | (s.bd & 3u) << 6) << 8);
            Kind &k = packed ? m_packedKinds[key] : m_kinds[key];
            ++k.draws;
            k.vertices += d.count;
            k.state = s;
        }
        void nativeDraw(const NativeDrawCmd &nd)
        {
            ++m_frame.native;
            if (nd.kind == GSNativeDraw::VcsWorld)
                ++m_frame.natWorld;
            else if (nd.instanceCount)
                ++m_frame.natLitInst, m_frame.natInstances += nd.instanceCount;
            else
                ++m_frame.natLit;
            if (nd.transient)
            {
                ++m_frame.natTransient;
                m_frame.natTransientVerts += nd.drawCount;
            }
            if (nd.s.ate && nd.s.atst != 1u && nd.s.afail != 0u)
                ++m_frame.natAfail;
        }
        void hudDraw() { ++m_frame.hud; }
        void postDraws(uint32_t n) { m_frame.post += n; }

        // end of an executed frame
        void endFrame()
        {
            using C = ps2perf::Counter;
            ps2perf::add(C::GsDraws, m_frame.gs);
            ps2perf::add(C::GsVertices, m_frame.gsVertices);
            ps2perf::add(C::GsVu1, m_frame.vu1);
            ps2perf::add(C::GsHle, m_frame.hle);
            ps2perf::add(C::GsPath2, m_frame.path2);
            ps2perf::add(C::GsPath3, m_frame.path3);
            ps2perf::add(C::NativeDraws, m_frame.native);
            ps2perf::add(C::HudDraws, m_frame.hud);
            ps2perf::add(C::PostDraws, m_frame.post);
            ps2perf::add(C::PackedDraws, m_frame.packed);
            ps2perf::add(C::PackedVertices, m_frame.packedVertices);
            m_sum.natWorld += m_frame.natWorld;
            m_sum.natLit += m_frame.natLit;
            m_sum.natLitInst += m_frame.natLitInst;
            m_sum.natInstances += m_frame.natInstances;
            m_sum.natTransient += m_frame.natTransient;
            m_sum.natTransientVerts += m_frame.natTransientVerts;
            m_sum.natAfail += m_frame.natAfail;
            m_sum.packedAfail += m_frame.packedAfail;
            m_frame = {};
            ++m_frames;
            if (m_log)
            {
                const auto now = ps2x::hostNow();
                if (now - m_lastLog >= std::chrono::seconds(5))
                {
                    m_lastLog = now;
                    std::fprintf(stderr, "%s", report(true).c_str());
                }
            }
        }

        std::string report(bool reset)
        {
            if (!m_table)
            {
                m_table = true;
                m_frames = 0;
                m_kinds.clear();
                m_packedKinds.clear();
                m_sum = {};
                return "[gsdraws] collecting from now\n";
            }
            std::vector<std::pair<uint64_t, Kind>> kinds(m_kinds.begin(), m_kinds.end());
            std::sort(kinds.begin(), kinds.end(), [](const auto &a, const auto &b) { return a.second.draws > b.second.draws; });
            std::vector<std::pair<uint64_t, Kind>> pKinds(m_packedKinds.begin(), m_packedKinds.end());
            std::sort(pKinds.begin(), pKinds.end(), [](const auto &a, const auto &b) { return a.second.draws > b.second.draws; });
            const double n = std::max<double>(1.0, static_cast<double>(m_frames));
            std::string out;
            char line[512];
            double draws = 0.0, vertices = 0.0, pDraws = 0.0, pVerts = 0.0;
            for (const auto &[key, k] : kinds)
            {
                draws += k.draws;
                vertices += k.vertices;
            }
            for (const auto &[key, k] : pKinds)
            {
                pDraws += k.draws;
                pVerts += k.vertices;
            }
            std::snprintf(line, sizeof(line),
                          "[gsdraws] %llu frames: %.1f GS-path, %.1f packed (%.0f v, %.1f afail), %.1f native (world %.1f, lit %.1f, inst %.1f [%.0f inst], trans %.1f [%.0f v], afail %.1f)\n",
                          static_cast<unsigned long long>(m_frames), draws / n, pDraws / n, pVerts / n, m_sum.packedAfail / n,
                          (m_sum.natWorld + m_sum.natLit + m_sum.natLitInst) / n, m_sum.natWorld / n, m_sum.natLit / n,
                          m_sum.natLitInst / n, m_sum.natInstances / n, m_sum.natTransient / n, m_sum.natTransientVerts / n,
                          m_sum.natAfail / n);
            out += line;
            auto appendList = [&](const char *tag, const std::vector<std::pair<uint64_t, Kind>> &list) {
                for (size_t idx = 0; idx < list.size() && idx < 16u; ++idx)
                {
                    const uint64_t key = list[idx].first;
                    const Kind &k = list[idx].second;
                    const uint32_t src = static_cast<uint32_t>(key >> 45) & 7u, prog = static_cast<uint32_t>(key >> 48);
                    char from[32];
                    if ((src & 3u) == 1u)
                        std::snprintf(from, sizeof(from), "%s:0x%04x", (src & 4u) ? "hle" : "vu1", prog);
                    else
                        std::snprintf(from, sizeof(from), "path%u", src & 3u);
                    const HwState &s = k.state;
                    static const char *const kModes[] = {"tri", "line", "point", "?"};
                    static const char *const kZtst[] = {"never", "always", "gequal", "greater"};
                    std::snprintf(line, sizeof(line),
                                  "%s %8.2f draws %9.1f verts  %-11s fb %3u/%-2u %-5s %s%s blend %s(%u%u%u%u) z %s%s%s%s%s%s%s\n",
                                  tag, k.draws / n, k.vertices / n, from, s.fbp, s.fbw, kModes[s.mode & 3u],
                                  s.tme ? (s.texIsRt ? "tex=rt" : "tex") : "flat", s.tme ? (s.fst ? " uv" : " stq") : "",
                                  s.abe ? "on" : "off", s.ba, s.bb, s.bc, s.bd, s.zte ? kZtst[s.ztst & 3u] : "off",
                                  s.zmsk ? " nowrite" : "", s.ate ? " atest" : "", s.fge ? " fog" : "",
                                  (key >> 17) & 1u ? " full" : "", (key >> 16) & 1u ? " far" : "",
                                  s.texIsRt ? (" rt=" + std::to_string(s.rtFbp)).c_str() : "");
                    out += line;
                }
            };
            appendList("[gsdraws]", kinds);
            appendList("[packeddraws]", pKinds);
            if (reset)
            {
                m_frames = 0;
                m_kinds.clear();
                m_packedKinds.clear();
                m_sum = {};
            }
            return out;
        }

    private:
        struct Kind
        {
            uint64_t draws = 0, vertices = 0;
            HwState state{}; // the latest draw's
        };
        struct Counts
        {
            uint64_t gs = 0, gsVertices = 0, vu1 = 0, hle = 0, path2 = 0, path3 = 0, native = 0, hud = 0, post = 0;
            uint64_t packed = 0, packedVertices = 0, packedAfail = 0;
            uint64_t natWorld = 0, natLit = 0, natLitInst = 0, natInstances = 0, natTransient = 0, natTransientVerts = 0, natAfail = 0;
        };
        Counts m_frame, m_sum{};
        uint64_t m_frames = 0;
        bool m_log = false, m_table = false;
        std::unordered_map<uint64_t, Kind> m_kinds, m_packedKinds;
        std::chrono::steady_clock::time_point m_lastLog = ps2x::hostNow();
    };

    std::mutex g_drawSourcesMutex;
    DrawSources g_drawSources; // guarded by g_drawSourcesMutex (the executor and gsHwDrawSourceReport)

    // [gta-recomp] The GS samples pixel X (coverage, colour, texture coordinates) at its integer position X; D3D at
    // X + 0.5. Draws move by half a pixel so each pixel samples where the GS would: without it a plain bilinear copy
    // (u = x + 0.5: texel X's centre on the GS) averaged texels X and X + 1, and VCS copies its frame every frame
    // (the shown picture, motion blur) - softer than the PS2 and shifted. PS2X_HW_PIXEL_CENTRE=0 = before.
    float gsPixelCentreOffset()
    {
        static const float offset = [] {
            const char *e = std::getenv("PS2X_HW_PIXEL_CENTRE");
            return (e && e[0] == '0') ? 0.0f : 0.5f;
        }();
        return offset;
    }

    // GS page geometry per PSM: 8 KiB pages.
    // [gta-recomp] PS2X_HW_LOG_DROPS, read once (it is tested per upload - thousands of times a second)
    bool logDrops()
    {
        static const bool on = std::getenv("PS2X_HW_LOG_DROPS") != nullptr;
        return on;
    }
    // [gta-recomp] PS2X_HW_RT_REUSE=0: render targets re-created as before - a new texture at every drop and growth, the
    // reflection map's FBP scaled by each draw's width (HwBackend::makeTarget, scaleFor)
    bool reuseTargets()
    {
        static const bool on = [] {
            const char *e = std::getenv("PS2X_HW_RT_REUSE");
            return !(e && e[0] == '0');
        }();
        return on;
    }
    // [gta-recomp] PS2X_GPU_TIMING (the RHI's GPU timer): a marker around each draw, named by its kind and target
    bool gpuTimingMarkers()
    {
        static const bool on = std::getenv("PS2X_GPU_TIMING") != nullptr;
        return on;
    }
    // [gta-recomp] PS2X_HW_EXEC_CACHE=0: disable RhiExecutor per-draw direct-mapped lookup caches and constant shadow buffers
    bool execCache()
    {
        static const bool on = [] {
            const char *e = std::getenv("PS2X_HW_EXEC_CACHE");
            return !(e && e[0] == '0');
        }();
        return on;
    }

    // [gta-recomp] PS2X_GPU_DRIVEN=0: disable GPU-driven WorldArena (defaults ON when RHI capabilities support it).
    static bool gpuDrivenWorldEnv()
    {
        static const bool on = [] {
            const char *e = std::getenv("PS2X_GPU_DRIVEN");
            return !(e && e[0] == '0');
        }();
        return on;
    }

    bool gpuDrivenWorld(const rhi::Device &dev)
    {
        if (!gpuDrivenWorldEnv())
            return false;
        const rhi::DeviceCapabilities caps = dev.capabilities();
        return caps.bindlessTextures && caps.compute && caps.indirectCount;
    }

    void pageSize(uint32_t psm, uint32_t &w, uint32_t &h)
    {
        switch (psm)
        {
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: w = 64; h = 64; break;
        case GS_PSM_T8: case GS_PSM_T8H: w = 128; h = 64; break;
        case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: w = 128; h = 128; break;
        default: w = 64; h = 32; break;
        }
        // T8H/T4HL/T4HH live in a CT32 layout
        if (psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)
        {
            w = 64;
            h = 32;
        }
    }

    // Pages [first, first+count) touched by a w x h rect at (x,y) of a buffer at `blockBase` (256-byte blocks).
    void pageRange(uint32_t blockBase, uint32_t bufWidth64, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   uint32_t &first, uint32_t &last)
    {
        uint32_t pw, ph;
        pageSize(psm, pw, ph);
        const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bufWidth64, 1u) * 64u + pw - 1u) / pw);
        const uint32_t basePage = blockBase / 32u;
        const uint32_t row0 = y / ph, row1 = (y + std::max<uint32_t>(h, 1u) - 1u) / ph;
        (void)x;
        (void)w;
        first = basePage + row0 * perRow;
        last = basePage + (row1 + 1u) * perRow + ((blockBase % 32u) ? 1u : 0u); // exclusive
    }

    uint64_t mix64(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return h * 0xFF51AFD7ED558CCDull;
    }

    // ------------------------------------------------------------------------------------------------------
    // [gta-recomp] Execution on the renderer's RHI device (main thread). Render targets keep PS2 rows top-down
    // (texture row = PS2 row); the vertex shader flips Y for D3D's NDC.
    // ------------------------------------------------------------------------------------------------------
    struct DrawConstants // render/shaders/gs_draw.hlsl, cbuffer Draw
    {
        float targetRtFix[4];
        int32_t tmeTfxTccFst[4];
        int32_t linearIipFgeAte[4];
        int32_t atstArefAfailRt[4];
        int32_t texSizeWrap[4];
        int32_t region[4];
        float rtOrigin[4];
        int32_t blendCPremul[4];
        float fogColor[4];
        float filterSize[4]; // [gta-recomp] a filtered read (sampleRtFiltered): footprint xy, source size zw (texels)
        float filterDest[4]; // [gta-recomp] xy: target scale; z: cutoutTwoPass ref; [sa] w: shadowZBias
        float dstScale[4];   // [gta-recomp][sa] xy: target scale; z: hardware sampler LOD bias (TEX1)
        float jitter[4];     // [gta-recomp] xy: the frame's sub-pixel offset for FSR 3.1 / 4.1, PS2 pixels
    };

    struct MotionConstants // [gta-recomp] render/shaders/motion.hlsl, cbuffer Motion
    {
        float cur[16];
        float prev[16];
        float view[4];
        float target[4];
    };

    struct QuadConstants // render/shaders/gs_util.hlsl, cbuffer Quad
    {
        float rect[4];
        float uvRect[4];
        float color[4];
        float params[4];
    };

    struct DropVertex // [gta-recomp] render/shaders/droplets.hlsl VSIn
    {
        float pos[2];
        float local[2];
        float uvRect[4];
        float props[4];
    };

    // GS blend (A - B) * C / 128 + D as a fixed-function blend (C from the shader's second output); false when not
    // expressible (drawn unblended).
    struct GsBlend
    {
        bool enable = false;
        rhi::BlendFactor src = rhi::BlendFactor::One;
        rhi::BlendFactor dst = rhi::BlendFactor::Zero;
        rhi::BlendOp op = rhi::BlendOp::Add;
        int premul = 0; // 0: none, 1: rgb *= C, 2: rgb *= 1 + C, 3: rgb = C, 4: rgb *= C/(1+C), 5: rgb = C * 2Cs
        bool pre = false; // [sa] a first pass Cd*(1+C) (premul 3, DstColor), then this blend: (Cd-Cs)*C + Cd
        bool post = false; // [sa] this blend, then Cd*(1+C): VCS_DARKEN_EXACT>=2
        rhi::BlendFactor srcAlpha = rhi::BlendFactor::One;
        rhi::BlendFactor dstAlpha = rhi::BlendFactor::Zero;
        bool cInAlpha = false; // the shader writes C into o0.a (DUAL_SOURCE=2 pixel shader)
        bool constant = false; // the blend uses the blend constant (singleSourceConstant)
    };

    inline bool usesSrc1(const GsBlend &b)
    {
        auto src1 = [](rhi::BlendFactor f) { return f == rhi::BlendFactor::Src1Alpha || f == rhi::BlendFactor::InvSrc1Alpha; };
        return b.enable && (src1(b.src) || src1(b.dst));
    }

    // [sa] Single-source fallback when dual-source blending is absent (PS2X_NO_DUAL_SOURCE=1).
    void toSingleSource(GsBlend &b, int bc)
    {
        if (!usesSrc1(b))
            return;
        using F = rhi::BlendFactor;
        const bool as = bc == 0;
        auto map = [as](F f) {
            if (f == F::Src1Alpha) return as ? F::SrcAlpha : F::Constant;
            if (f == F::InvSrc1Alpha) return as ? F::InvSrcAlpha : F::InvConstant;
            return f;
        };
        b.src = map(b.src);
        b.dst = map(b.dst);
        b.constant = true;
        if (as)
        {
            b.cInAlpha = true;
            b.srcAlpha = F::Constant;
            b.dstAlpha = F::Zero;
        }
    }

    void singleSourceConstant(int bc, uint32_t fix, float rgba[4])
    {
        const float c = bc == 2 ? std::min(static_cast<float>(fix) / 128.0f, 1.0f) : 1.0f;
        rgba[0] = rgba[1] = rgba[2] = c;
        rgba[3] = 128.0f / 255.0f;
    }

    bool gsBlend(const HwState &s, GsBlend &b)
    {
        using F = rhi::BlendFactor;
        using O = rhi::BlendOp;
        b = GsBlend{};
        if (!s.abe)
            return true;
        const int A = s.ba, B = s.bb, D = s.bd;
        O op = O::Add;
        F src = F::One, dst = F::Zero;
        if (A == B)
        {
            // (X - X) * C + D = D
            if (D == 0) { src = F::One; dst = F::Zero; }
            else if (D == 1) { src = F::Zero; dst = F::One; }
            else { src = F::Zero; dst = F::Zero; }
        }
        else if (A == 0 && B == 1)
        {
            if (D == 1) { src = F::Src1Alpha; dst = F::InvSrc1Alpha; }                          // Cs*C + Cd*(1-C)
            else if (D == 0) { b.premul = 2; op = O::Subtract; src = F::One; dst = F::Src1Alpha; } // Cs*(1+C) - Cd*C
            else { src = F::Src1Alpha; dst = F::Src1Alpha; op = O::Subtract; }                 // (Cs - Cd)*C
        }
        else if (A == 0 && B == 2)
        {
            b.premul = 1; // Cs*C + D
            src = F::One;
            dst = (D == 1) ? F::One : F::Zero;
            if (D == 0) { b.premul = 2; src = F::One; dst = F::Zero; }
        }
        else if (A == 1 && B == 0)
        {
            if (D == 0) { src = F::InvSrc1Alpha; dst = F::Src1Alpha; } // Cs*(1-C) + Cd*C
            else if (D == 1)
            {
                // [sa] (Cd-Cs)*C + Cd = Cd*(1+C) - Cs*C: 1 = Cd*(1+C) pre-pass then -Cs*C; 2 = post; 0 = Cd-Cs*C; -1 = off.
                static const int exact = [] { const char *e = std::getenv("VCS_DARKEN_EXACT"); return e ? std::atoi(e) : 1; }();
                if (exact < 0)
                    return false;
                if (exact >= 2)
                {
                    b.post = true;
                    b.premul = 4; // rgb *= C / (1+C)
                    op = O::ReverseSubtract; src = F::One; dst = F::One;
                }
                else
                {
                    b.pre = exact == 1;
                    op = O::ReverseSubtract; src = F::Src1Alpha; dst = F::One;
                }
            }
            else return false;
        }
        else if (A == 2 && B == 0)
        {
            b.premul = 1; // D - Cs*C
            if (D == 1) { op = O::ReverseSubtract; src = F::One; dst = F::One; }
            else { src = F::Zero; dst = F::Zero; }
        }
        else if (A == 2 && B == 1)
        {
            if (D == 1) { src = F::Zero; dst = F::InvSrc1Alpha; }                               // Cd*(1-C)
            else if (D == 0) { op = O::ReverseSubtract; src = F::One; dst = F::Src1Alpha; }       // Cs - Cd*C
            else return false;
        }
        else if (A == 1 && B == 2)
        {
            if (D == 0) { src = F::One; dst = F::Src1Alpha; }  // Cs + Cd*C
            else if (D == 2) { src = F::Zero; dst = F::Src1Alpha; } // Cd*C
            else if (D == 1)
            {
                // [sa] Cd*(1+C): 0 = unblended, 1 = Cd, 2 = Cd + Cs*C, 3 (default) = Cd*(1+C) via DstColor, 4 = modulated
                static const int mode = [] { const char *e = std::getenv("VCS_GRAIN_BLEND"); return e ? std::atoi(e) : 3; }();
                if (mode == 0)
                    return false;
                if (mode == 3) { b.premul = 3; src = F::DstColor; dst = F::One; }
                else if (mode == 4) { b.premul = 5; src = F::DstColor; dst = F::One; }
                else if (mode == 1) { src = F::Zero; dst = F::One; }
                else { b.premul = 1; src = F::One; dst = F::One; }
            }
            else return false;
        }
        else
        {
            return false;
        }
        b.enable = true;
        b.src = src;
        b.dst = dst;
        b.op = op;
        return true;
    }

    // F12 / PS2X_HW_DUMP: one line per draw of the dumped frame (state + bounds).
    void logDraw(const Frame &f, const DrawCmd &d)
    {
        const HwState &s = d.s;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f;
        uint32_t rgbaOr = 0, fogMin = 255;
        for (uint32_t i = 0; i < d.count; ++i)
        {
            const HwVertex &v = f.vertices[d.first + i];
            x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
            z0 = std::min(z0, v.z); z1 = std::max(z1, v.z);
            rgbaOr |= v.r | (v.g << 8) | (v.b << 16) | (uint32_t(v.a) << 24);
            fogMin = std::min<uint32_t>(fogMin, static_cast<uint32_t>(v.fog * 255.0f));
        }
        std::fprintf(stderr,
                     "[draw] n=%u fbp=%u zbp=%u zte=%u ztst=%u zmsk=%u tme=%u tex(psm? key=%llx %ux%u rt=%u) tfx=%u tcc=%u abe=%u blend=%u%u%u%u fix=%u ate=%u atst=%u aref=%u afail=%u fge=%u fogMin=%u fogCol=%u,%u,%u fbmsk=%x prim=%u iip=%u fst=%u lin=%u wrap=%u,%u bounds=(%.0f,%.0f)-(%.0f,%.0f) z=%.8f..%.8f rgbaOr=%08x sc=%u,%u-%u,%u\n",
                     d.count, s.fbp, s.zbp, s.zte, s.ztst, s.zmsk, s.tme, (unsigned long long)s.texKey, s.tw, s.th, s.texIsRt,
                     s.tfx, s.tcc, s.abe, s.ba, s.bb, s.bc, s.bd, s.fix, s.ate, s.atst, s.aref, s.afail, s.fge, fogMin,
                     s.fogR, s.fogG, s.fogB, s.fbmsk, s.mode, s.iip, s.fst, s.linear, s.wms, s.wmt, x0, y0, x1, y1, z0, z1, rgbaOr,
                     s.scx0, s.scy0, s.scx1, s.scy1);
        if (s.texIsRt) // [gta-recomp] which render target a frame copy / screen effect reads, and where in it
            std::fprintf(stderr, "[draw]   src rt fbp=%u at %u,%u tex %ux%u tbw? st=(%.1f,%.1f)\n", s.rtFbp, s.rtOx, s.rtOy, s.tw, s.th,
                         d.count ? f.vertices[d.first].s : 0.0f, d.count ? f.vertices[d.first].t : 0.0f);
        // PS2X_HW_DUMP_ALLVERTS=1: every vertex of every draw (post-effect strips)
        static const bool allVerts = std::getenv("PS2X_HW_DUMP_ALLVERTS") != nullptr;
        if (d.count <= 96 || s.texIsRt || allVerts) // [gta-recomp] small draws (overlays, fades) and copies: their vertices
            for (uint32_t i = 0; i < (allVerts ? d.count : std::min<uint32_t>(d.count, 96u)); ++i)
            {
                const HwVertex &v = f.vertices[d.first + i];
                std::fprintf(stderr, "[draw]   v%u (%.1f, %.1f, %.6f) rgba %02x %02x %02x %02x stq %.4f %.4f %.3f\n", i, v.x, v.y, v.z,
                             v.r, v.g, v.b, v.a, v.s, v.t, v.q);
            }
    }

    void writePpm(const std::string &path, const uint8_t *rgba, uint32_t w, uint32_t h)
    {
        if (FILE *f = std::fopen(path.c_str(), "wb"))
        {
            std::fprintf(f, "P6 %u %u 255 ", w, h);
            for (size_t i = 0; i < size_t(w) * h; ++i)
                std::fwrite(&rgba[i * 4u], 1, 3, f);
            std::fclose(f);
            std::fprintf(stderr, "[gs-hw] dumped %s (%ux%u)\n", path.c_str(), w, h);
        }
    }

    // [gta-recomp][sa] VCS_TEX1_MIPS=0 ignores TEX1 MXL/MMIN/K LOD selection; `tex1mips [0|1]` switches/queries live.
    static std::atomic<bool> &tex1MipsFlag()
    {
        static std::atomic<bool> flag{[] {
            const char *e = std::getenv("VCS_TEX1_MIPS");
            ps2control::addCommand("tex1mips", [](const std::string &args, ps2control::Reply reply) {
                if (!args.empty())
                    flag.store(args[0] != '0', std::memory_order_relaxed);
                reply(flag.load(std::memory_order_relaxed) ? "ok tex1mips on" : "ok tex1mips off");
            });
            return !(e && e[0] == '0');
        }()};
        return flag;
    }

    class RhiExecutor
    {
        struct ConstShadow // [gta-recomp] fixed shadow for updateConstants (no vector alloc/copy)
        {
            alignas(16) uint8_t data[512]{};
            size_t size = 0;
            bool valid = false;
        };

    public:
        RhiExecutor(rhi::Device &device, uint32_t scale, uint32_t msaa, uint32_t anisotropy)
            : m_dev(device), m_scale(scale), m_msaa(msaa), m_anisotropy(anisotropy > 1u ? anisotropy : 0u)
        {
            const render::GsShaders &sh = render::gsShaders(m_dev.backend()); // [gta-recomp] the device's backend (DXBC / SPIR-V)
            m_drawCb = m_dev.createBuffer({sizeof(DrawConstants), rhi::BufferUsage::Constant, true, "gs draw constants"});
            m_quadCb = m_dev.createBuffer({sizeof(QuadConstants), rhi::BufferUsage::Constant, true, "gs quad constants"});
            m_worldCb = m_dev.createBuffer({128u * sizeof(float), rhi::BufferUsage::Constant, true, "gs native draw constants"});
            m_instanceCb = m_dev.createBuffer({GSNativeDraw::kMaxInstances * GSNativeDraw::kInstanceFloats * sizeof(float),
                                               rhi::BufferUsage::Constant, true, "gs native instances"});
            m_point = m_dev.createSampler({rhi::Filter::Nearest, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
            m_linear = m_dev.createSampler({rhi::Filter::Linear, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
            m_linearRepeat = m_dev.createSampler({rhi::Filter::Linear, rhi::Wrap::Repeat, rhi::Wrap::Repeat});
            for (int u = 0; u < 2; ++u) // [gta-recomp] the GS bilinear's texels by Gather, per wrap mode (U, V: repeat / clamp)
                for (int v = 0; v < 2; ++v)
                    m_gatherSampler[u][v] = m_dev.createSampler({rhi::Filter::Nearest, u ? rhi::Wrap::Repeat : rhi::Wrap::Clamp,
                                                                 v ? rhi::Wrap::Repeat : rhi::Wrap::Clamp});
            if (m_anisotropy) // [gta-recomp] per wrap mode (U, V: repeat / clamp)
                for (int u = 0; u < 2; ++u)
                    for (int v = 0; v < 2; ++v)
                        m_anisoSampler[u][v] = m_dev.createSampler({rhi::Filter::Linear, u ? rhi::Wrap::Repeat : rhi::Wrap::Clamp,
                                                                    v ? rhi::Wrap::Repeat : rhi::Wrap::Clamp, m_anisotropy});
            rhi::PipelineDesc q;
            q.vertex = sh.quadVS;
            q.topology = rhi::Topology::TriangleStrip;
            q.pixel = sh.blitPS;
            q.name = "gs blit";
            m_blit = m_dev.createPipeline(q);
            q.pixel = sh.fillColorPS;
            q.name = "gs fill colour";
            m_fillColor = m_dev.createPipeline(q);
            q.pixel = sh.fillDepthPS;
            q.blend.writeMask = 0;
            q.depth = {true, true, rhi::Compare::Always};
            q.name = "gs fill depth";
            m_fillDepth = m_dev.createPipeline(q);
            if (sh.dropletsVS.data && sh.dropletsPS.data) // [gta-recomp] pre-HUD rain droplets
            {
                rhi::PipelineDesc dp;
                dp.vertex = sh.dropletsVS;
                dp.pixel = sh.dropletsPS;
                dp.topology = rhi::Topology::Triangles;
                dp.attributes = {
                    {"POSITION", 0, rhi::VertexFormat::Float2, static_cast<uint32_t>(offsetof(DropVertex, pos))},
                    {"TEXCOORD", 0, rhi::VertexFormat::Float2, static_cast<uint32_t>(offsetof(DropVertex, local))},
                    {"TEXCOORD", 1, rhi::VertexFormat::Float4, static_cast<uint32_t>(offsetof(DropVertex, uvRect))},
                    {"TEXCOORD", 2, rhi::VertexFormat::Float4, static_cast<uint32_t>(offsetof(DropVertex, props))},
                };
                dp.stride = sizeof(DropVertex);
                dp.blend.enable = true;
                dp.blend.srcColor = rhi::BlendFactor::SrcAlpha;
                dp.blend.dstColor = rhi::BlendFactor::InvSrcAlpha;
                dp.blend.srcAlpha = rhi::BlendFactor::Zero;
                dp.blend.dstAlpha = rhi::BlendFactor::One;
                dp.blend.writeMask = 0x7;
                dp.name = "gs droplets";
                m_droplets = m_dev.createPipeline(dp);
            }
            m_ready = m_drawCb && m_quadCb && m_worldCb && m_point && m_linear && m_linearRepeat && m_blit && m_fillColor &&
                      m_fillDepth;
            const char *noDual = std::getenv("PS2X_NO_DUAL_SOURCE");
            const bool forced = noDual && *noDual && *noDual != '0';
            m_dualSource = m_dev.dualSourceBlend() && !forced;
            if (!m_dualSource)
                std::fprintf(stderr, "[gs-hw] blend path: single-source (%s; As > 0x80 stored as 0x80 where C = As)\n",
                             forced ? "PS2X_NO_DUAL_SOURCE=1" : "the GPU has no dual-source blend");
            if (m_ready && gpuDrivenWorld(m_dev))
                initWorldArena();
        }

        ~RhiExecutor()
        {
            if (m_gpuWorldReady)
            {
                for (auto &kv : m_textures)
                    releaseTexEntry(kv.second);
                m_textures.clear();
                m_texDedup.clear();
                for (uint32_t s = 0u; s < 10u; ++s)
                    m_dev.setBindlessSampler(s, nullptr);
            }
        }

        bool ready() const { return m_ready; }

        // [gta-recomp] Native frame: the picture's targets at w x h (0: the integer scale like every other target)
        void setFrameSize(uint32_t w, uint32_t h)
        {
            m_frameScale = (w >= 64u && h >= 64u && w <= 8192u && h <= 8192u) ? Scale{w / 640.0f, h / 448.0f} : Scale{0.0f, 0.0f};
        }
        rhi::Device &device() { return m_dev; }
        rhi::Texture *display() const { return m_display.get(); }
        uint32_t displayWidth() const { return m_display ? m_display->desc().width : m_displayW * m_scale; }
        uint32_t displayHeight() const { return m_display ? m_display->desc().height : m_displayH * m_scale; }

        void execute(const Frame &f, bool logDraws)
        {
            m_execWide = f.shown != 0; // [gta-recomp] the shape the frame's drawing is for (shapeOf)
            temporalBegin(f);
            resetExecStateCache();
            if (m_gpuWorldReady)
            {
                ++m_arenaFrame;
                m_vbAlloc.reclaim(m_arenaFrame, 3u);
                m_ibAlloc.reclaim(m_arenaFrame, 3u);
                m_visAlloc.reclaim(m_arenaFrame, 3u);
                reclaimRetiredResources();
                m_frameChunkBase = 0u;
                m_arenaBatchPreparedUntil = 0u;
                m_preparedArenaCmds.clear();
                m_preparedArenaCmds.resize(f.nativeDraws.size());
                m_preparedArenaSubs.clear();
                m_frameWorldConsts.clear();
                m_frameHiZBuilt = false;
                m_frameHiZDepth = nullptr;
                m_instanceCbValid = false;
                prepareLitBatches(f);
                const bool freezeReq = gsHwHiZFreeze();
                if (!freezeReq)
                {
                    m_hizFrozenSnapValid = false;
                    m_hizFreezeCollecting = false;
                }
                else if (!m_hizFrozenSnapValid)
                {
                    m_hizFreezeCollecting = true;
                }
                trimBindlessPool();
            }
            static const bool uploadLog = std::getenv("PS2X_HW_UPLOAD_LOG") != nullptr;
            if (uploadLog)
            {
                static uint64_t frames = 0, vbBytes = 0, natBytes = 0, meshN = 0, meshBytes = 0, instN = 0, instBytes = 0;
                static auto since = ps2x::hostNow();
                ++frames;
                vbBytes += f.vertices.size() * sizeof(HwVertex);
                natBytes += f.nativeBytes.size();
                for (const MeshCreate &m : f.meshes)
                    if (!m.bytes.empty()) { ++meshN; meshBytes += m.bytes.size(); }
                for (const NativeDrawCmd &nd : f.nativeDraws)
                    if (nd.instanceCount)
                    {
                        ++instN;
                        instBytes += size_t(nd.instanceCount) * GSNativeDraw::instanceFloatsPerEntry(nd.kind) * sizeof(float);
                    }
                if (ps2x::hostNow() - since >= std::chrono::seconds(5))
                {
                    const double d = static_cast<double>(std::max<uint64_t>(1, frames));
                    std::fprintf(stderr, "[gs-upload] per frame: vb=%.0fKB nat=%.0fKB mesh=%.1f(%.0fKB) inst=%.1f(%.0fKB)\n",
                                 vbBytes / 1024.0 / d, natBytes / 1024.0 / d, meshN / d, meshBytes / 1024.0 / d,
                                 instN / d, instBytes / 1024.0 / d);
                    frames = vbBytes = natBytes = meshN = meshBytes = instN = instBytes = 0;
                    since = ps2x::hostNow();
                }
            }
            m_dev.pushMarker("gs frame");
            const size_t bytes = f.vertices.size() * sizeof(HwVertex);
            if (bytes)
            {
                if (!m_vb || m_vbCapacity < bytes)
                {
                    m_vbCapacity = std::max<size_t>(bytes + bytes / 2, 1u << 20);
                    m_vb = m_dev.createBuffer({m_vbCapacity, rhi::BufferUsage::Vertex, true, "gs vertices"});
                }
                m_dev.updateBuffer(*m_vb, f.vertices.data(), bytes);
            }
            if (!f.nativeBytes.empty())
            {
                if (!m_nativeVb || m_nativeVbCapacity < f.nativeBytes.size())
                {
                    m_nativeVbCapacity = std::max<size_t>(f.nativeBytes.size() + f.nativeBytes.size() / 2, 1u << 20);
                    m_nativeVb = m_dev.createBuffer({m_nativeVbCapacity, rhi::BufferUsage::Vertex, true, "gs native transient vertices"});
                }
                m_dev.updateBuffer(*m_nativeVb, f.nativeBytes.data(), f.nativeBytes.size());
            }
            std::lock_guard<std::mutex> sourcesLock(g_drawSourcesMutex); // [gta-recomp] DrawSources
            DrawSources &sources = g_drawSources;
            for (size_t ci = 0; ci < f.cmds.size(); ++ci)
            {
                const Cmd &c = f.cmds[ci];
                // [gta-recomp] VCS's bloom / trails chains as native passes (nativePost): the commands it took are done
                if (c.type == CmdType::Draw)
                    if (const size_t taken = nativePost(f, ci, logDraws))
                    {
                        uint32_t draws = 0;
                        for (size_t i = ci; i < ci + taken && i < f.cmds.size(); ++i)
                            draws += f.cmds[i].type == CmdType::Draw ? 1u : 0u;
                        sources.postDraws(draws);
                        ci += taken - 1;
                        continue;
                    }
                switch (c.type)
                {
                case CmdType::TexCreate:
                {
                    const TexCreate &t = f.textures[c.index];
                    rhi::TextureDesc d;
                    d.width = t.w;
                    d.height = t.h;
                    d.usage = rhi::UsageSampled;
                    d.name = t.replacement ? "replacement texture" : "gs texture"; // [gta-recomp]
                    d.mipLevels = m_anisotropy ? 0u : 1u; // [gta-recomp] anisotropic filtering samples a mip chain
                    const auto createStart = ps2x::hostNow(); // [gta-recomp] tex_create_us / tex_kb
                    if (auto prev = m_textures.find(t.key); prev != m_textures.end())
                    {
                        m_texCache.erase(t.key);
                        releaseTexEntry(prev->second);
                    }
                    uint8_t texMinA = 0;
                    bool texStoch = false;
                    auto expectedMips = [](uint32_t w, uint32_t h, uint32_t reqMips) -> uint32_t {
                        return reqMips ? reqMips : static_cast<uint32_t>(std::bit_width(std::max<uint32_t>(1u, std::max(w, h))));
                    };
                    if (t.early) // [gta-recomp] made on a helper thread (makeTextureEarly / makeReplacementEarly / makeDecodeEarly)
                    {
                        t.early->done.wait(false);
                        texMinA = t.early->minAlpha;
                        texStoch = t.early->stochastic;
                        TexDedupKey dk{t.w, t.h, t.early->contentFormat, t.early->contentMips, t.early->hash.lo, t.early->hash.hi};
                        if (!(t.early->hasHash && tryReuseDedupBacking(t.key, dk)))
                            installNewTexBacking(t.key, std::move(t.early->made), texStoch, texMinA, t.early->hasHash, dk);
                    }
                    else if (t.replacement && t.replacement->dds()) // [gta-recomp] a pack DDS: its levels as stored (level 0
                    {                                          // alone without anisotropic filtering, which reads mips)
                        const render::ReplacementImage &r = *t.replacement;
                        const void *levels[16];
                        const uint32_t n = m_anisotropy ? std::min<uint32_t>(uint32_t(r.levelOffsets.size()), 16u) : 1u;
                        for (uint32_t i = 0; i < n; ++i)
                            levels[i] = r.levels.data() + r.levelOffsets[i];
                        d.format = r.format;
                        texStoch = t.stochastic;
                        const bool hasHash = !r.levels.empty() && texDedupEnabled();
                        const render::TextureHash128 h = hasHash ? render::textureHash128(r.levels.data(), r.levels.size()) : render::TextureHash128{};
                        const TexDedupKey dk{t.w, t.h, uint32_t(r.format), n, h.lo, h.hi};
                        if (!(hasHash && tryReuseDedupBacking(t.key, dk)))
                        {
                            auto created = m_dev.createTextureLevels(d, levels, n);
                            if (!created)
                                std::fprintf(stderr, "[textures] texture %ux%u (format %u) not made\n", t.w, t.h, unsigned(r.format));
                            installNewTexBacking(t.key, std::move(created), texStoch, 0, hasHash, dk);
                        }
                    }
                    else if (t.replacement) // [gta-recomp] a pack PNG (decoded on the loader thread); mips by the GPU (d.mipLevels)
                    {
                        texMinA = t.minAlpha;
                        texStoch = t.stochastic;
                        const auto &px = t.replacement->pixels;
                        const bool hasHash = !px.empty() && texDedupEnabled();
                        const render::TextureHash128 h = hasHash ? render::textureHash128(px.data(), px.size() * 4u) : render::TextureHash128{};
                        const TexDedupKey dk{t.w, t.h, uint32_t(rhi::Format::RGBA8), expectedMips(t.w, t.h, d.mipLevels), h.lo, h.hi};
                        if (!(hasHash && tryReuseDedupBacking(t.key, dk)))
                            installNewTexBacking(t.key, m_dev.createTexture(d, px.data(), t.w * 4u), texStoch, texMinA, hasHash, dk);
                    }
                    else if (!t.mips.empty()) // [gta-recomp] the chain built on the GS stage: one plain creation (buildMipChain)
                    {
                        const void *levels[16];
                        texMinA = t.minAlpha;
                        texStoch = t.stochastic;
                        const uint32_t n = mipLevels(t.pixels, t.mips, t.w, t.h, levels);
                        const bool hasHash = !t.pixels.empty() && texDedupEnabled();
                        const render::TextureHash128 h = hasHash ? render::textureHash128(t.pixels.data(), t.pixels.size() * 4u) : render::TextureHash128{};
                        const TexDedupKey dk{t.w, t.h, uint32_t(rhi::Format::RGBA8), n, h.lo, h.hi};
                        if (!(hasHash && tryReuseDedupBacking(t.key, dk)))
                            installNewTexBacking(t.key, m_dev.createTextureLevels(d, levels, n), texStoch, texMinA, hasHash, dk);
                    }
                    else
                    {
                        texMinA = t.minAlpha;
                        texStoch = t.stochastic;
                        const bool hasHash = !t.pixels.empty() && texDedupEnabled();
                        const render::TextureHash128 h = hasHash ? render::textureHash128(t.pixels.data(), t.pixels.size() * 4u) : render::TextureHash128{};
                        const TexDedupKey dk{t.w, t.h, uint32_t(rhi::Format::RGBA8), expectedMips(t.w, t.h, d.mipLevels), h.lo, h.hi};
                        if (!(hasHash && tryReuseDedupBacking(t.key, dk)))
                            installNewTexBacking(t.key, m_dev.createTexture(d, t.pixels.data(), t.w * 4u), texStoch, texMinA, hasHash, dk);
                    }
                    {
                        TexEntry &e = m_textures[t.key];
                        TexBacking *b = e.backing.get();
                        m_texCache.put({t.key, b ? b->tex.get() : nullptr, b ? b->minAlpha : uint8_t(0),
                                        b ? b->stochastic : false, true, b ? b->bindlessSlot : 0u, b});
                    }
                    if (m_gpuWorldReady)
                        ++m_arenaTexGen;
                    ps2perf::add(ps2perf::Counter::TexCreateUs, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                                    ps2x::hostNow() - createStart).count()));
                    ps2perf::add(ps2perf::Counter::TexKBytes,
                                 ((t.early ? t.early->bytes : t.replacement ? t.replacement->gpuBytes(m_anisotropy != 0) : (t.pixels.size() + t.mips.size()) * 4u) + 1023u) / 1024u);
                    // [gta-recomp] the dump reads RGBA8 texels: a PNG's, or the GS's when they stayed here (not moved to a helper)
                    const std::vector<uint32_t> &texels = t.replacement ? t.replacement->pixels : t.pixels;
                    const uint32_t *pixels = texels.empty() ? nullptr : texels.data();
                    // [gta-recomp] PS2X_HW_DUMP_TEX=<key hex>: write that decoded texture (hw_tex_<key>.ppm, alpha dropped)
                    static const uint64_t dumpTex = std::getenv("PS2X_HW_DUMP_TEX") ? std::strtoull(std::getenv("PS2X_HW_DUMP_TEX"), nullptr, 16) : 0u;
                    if (dumpTex && t.key == dumpTex && pixels)
                    {
                        char name[64];
                        std::snprintf(name, sizeof(name), "hw_tex_%llx.ppm", static_cast<unsigned long long>(t.key));
                        writePpm(name, reinterpret_cast<const uint8_t *>(pixels), t.w, t.h);
                        std::vector<uint32_t> alpha(size_t(t.w) * t.h);
                        for (size_t i = 0; i < alpha.size(); ++i)
                            alpha[i] = (pixels[i] >> 24) * 0x010101u; // alpha as grey
                        std::snprintf(name, sizeof(name), "hw_tex_%llx_alpha.ppm", static_cast<unsigned long long>(t.key));
                        writePpm(name, reinterpret_cast<const uint8_t *>(alpha.data()), t.w, t.h);
                    }
                    break;
                }
                case CmdType::TexDelete:
                {
                    const auto deleteStart = ps2x::hostNow(); // [gta-recomp] tex_create_us: releases too
                    const uint64_t k = f.texDeletes[c.index];
                    auto it = m_textures.find(k);
                    if (it != m_textures.end())
                    {
                        releaseTexEntry(it->second);
                        m_textures.erase(it);
                    }
                    m_texCache.erase(k);
                    if (m_gpuWorldReady)
                        ++m_arenaTexGen;
                    ps2perf::add(ps2perf::Counter::TexCreateUs, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                                    ps2x::hostNow() - deleteStart).count()));
                    break;
                }
                case CmdType::RtDrop:
                    endPass();
                    dropRt(f.rtDrops[c.index]);
                    m_hud.erase(f.rtDrops[c.index]);
                    m_lastHudSceneFbp = ~0u;
                    break;
                case CmdType::RtUpload:
                    hudSceneDraw(f.rtUploads[c.index].fbp);
                    rtUpload(f.rtUploads[c.index]);
                    break;
                case CmdType::Clear:
                    hudSceneDraw(f.clears[c.index].s.fbp);
                    clear(f.clears[c.index]);
                    break;
                case CmdType::HudDraw:
                {
                    const DrawCmd &d = f.draws[c.index];
                    sources.hudDraw();
                    if (logDraws)
                    {
                        std::fprintf(stderr, "[draw] (hud layer)\n");
                        logDraw(f, d);
                    }
                    m_shapeOf[d.s.fbp] = m_execWide; // [gta-recomp] the pause menu draws only into the layer
                    m_lastHudSceneFbp = ~0u;
                    HudLayer &layer = m_hud[d.s.fbp];
                    if (layer.stale || layer.closed)
                    {
                        layer.vertices.clear();
                        layer.draws.clear();
                        layer.stale = layer.closed = false;
                    }
                    appendHudDraw(layer, f, d);
                    break;
                }
                case CmdType::DepthFill:
                    depthFill(f.depthFills[c.index], logDraws);
                    break;
                case CmdType::Draw:
                {
                    if (logDraws)
                        logDraw(f, f.draws[c.index]);
                    // [gta-recomp] PS2X_HW_SKIP=<mask> (diagnostics): 1 skips draws that sample a render target (frame
                    // copies, screen effects), 2 skips untextured full-screen draws, 4 skips everything but native draws
                    static const unsigned skip = std::getenv("PS2X_HW_SKIP") ? std::strtoul(std::getenv("PS2X_HW_SKIP"), nullptr, 0) : 0u;
                    const HwState &ds = f.draws[c.index].s;
                    hudOnDraw(ds);
                    if (skip && (((skip & 1u) && ds.texIsRt) || (skip & 4u)))
                        break;
                    sources.gsDraw(f, f.draws[c.index]);
                    const bool timed = gpuTimingMarkers();
                    if (timed)
                    {
                        char name[96];
                        std::snprintf(name, sizeof(name), "gs draw fbp %u%s%s tex %llx %ux%u", ds.fbp,
                                      ds.tme ? (ds.texIsRt ? " tex=rt" : " tex") : "", ds.abe ? " blend" : "",
                                      static_cast<unsigned long long>(ds.tme ? ds.texKey : 0u), ds.tw, ds.th);
                        m_dev.pushMarker(name);
                    }
                    // [sa] Self-feedback sprite chains (downsample / radiosity): split per 6-vertex sprite so each reads earlier sprites.
                    static const bool fbSplit = [] { const char *e = std::getenv("VCS_FEEDBACK_SPLIT"); return !(e && e[0] == '0'); }();
                    const DrawCmd &dc = f.draws[c.index];
                    if (fbSplit && ds.tme && ds.texIsRt && ds.rtFbp == ds.fbp && dc.count > 6u && dc.count % 6u == 0u)
                    {
                        for (uint32_t k = 0; k < dc.count; k += 6u)
                            draw(ds, dc.first + k, 6u, nullptr, nullptr, dc.minVertAlpha);
                    }
                    else
                    {
                        // the game clears the depth before its screen effects: the scene's is needed for the vectors
                        if (m_tScene.active && ds.fbp == m_tScene.fbp && ds.fbmsk == 0xFFFFFFFFu && ds.zte && ds.ztst == 1u && !ds.zmsk)
                            temporalVectors(f);
                        m_unjittered = m_tScene.active && coversScreen(f, dc);
                        draw(ds, dc.first, dc.count, nullptr, nullptr, dc.minVertAlpha);
                        m_unjittered = false;
                    }
                    if (timed)
                    {
                        endPass();
                        m_dev.popMarker();
                    }
                    // [gta-recomp] PS2X_HW_DUMP_STEPS=1: while draws are logged, write the target after every draw that
                    // covers the whole screen or reads a render target (where a frame goes black, step by step)
                    static const bool steps = std::getenv("PS2X_HW_DUMP_STEPS") != nullptr;
                    if (steps && logDraws)
                    {
                        const DrawCmd &dc = f.draws[c.index];
                        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                        for (uint32_t i = 0; i < dc.count; ++i)
                        {
                            const HwVertex &v = f.vertices[dc.first + i];
                            x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
                        }
                        const bool full = x0 <= 1.0f && x1 >= 639.0f && y0 <= 1.0f && y1 >= 447.0f;
                        auto it = m_rts.find(ds.fbp);
                        if ((full || ds.texIsRt) && it != m_rts.end())
                        {
                            endPass();
                            static int step = 0;
                            dumpTexture(readable(it->second), "step" + std::to_string(step++) + "_fbp" + std::to_string(ds.fbp));
                        }
                    }
                    break;
                }
                case CmdType::MeshCreate:
                {
                    const MeshCreate &m = f.meshes[c.index];
                    if (m.bytes.empty()) // [gta-recomp] a merged native group's mesh that was cached (nativeMerge)
                        break;
                    if ((m.kind == GSNativeDraw::VcsWorld && m.stride == 32u) || // [gta-recomp] FSR 3.1 / 4.1's movers
                        (m.kind == GSNativeDraw::VcsLit && m.stride == 48u))
                    {
                        gstemporal::Samples &sm = m_tSamples[m.key];
                        const size_t count = m.bytes.size() / m.stride;
                        for (size_t k = 0; count && k < 4u; ++k)
                            std::memcpy(sm.p[k], m.bytes.data() + (count - 1u) * k / 3u * m.stride, 12);
                    }
                    bool arenaResident = false;
                    if (m_gpuWorldReady && !arenaFallback() && m.kind == GSNativeDraw::VcsWorld && m.stride == 32u)
                    {
                        ingestWorldMesh(m);
                        arenaResident = (m_arenaMeshes.find(m.key) != m_arenaMeshes.end());
                    }
                    if (!arenaResident)
                    {
                        auto buf = m_dev.createBuffer({m.bytes.size(), rhi::BufferUsage::Vertex, false, "gs native mesh"}, m.bytes.data());
                        m_meshCache.put({m.key, buf.get(), m.minVertAlpha, true});
                        m_meshes[m.key] = {std::move(buf), m.minVertAlpha};
                    }
                    break;
                }
                case CmdType::MeshDelete:
                {
                    const uint64_t k = f.meshDeletes[c.index];
                    if (m_gpuWorldReady)
                    {
                        auto it = m_arenaMeshes.find(k);
                        if (it != m_arenaMeshes.end())
                        {
                            m_vbAlloc.deferFree(it->second.vbOffset, it->second.vbCount, m_arenaFrame);
                            m_ibAlloc.deferFree(it->second.ibOffset, it->second.ibCount, m_arenaFrame);
                            if (it->second.visSlot != ~0u)
                                m_visAlloc.deferFree(it->second.visSlot, 1u, m_arenaFrame);
                            m_arenaMeshes.erase(it);
                        }
                    }
                    m_meshes.erase(k);
                    m_meshCache.erase(k);
                    m_tSamples.erase(k); // (std::unordered_map: the others stay where they are)
                    break;
                }
                case CmdType::NativeDraw:
                {
                    const NativeDrawCmd &n = f.nativeDraws[c.index];
                    if (litBatchEnabled() && c.index < m_litBatchCmds.size() && m_litBatchCmds[c.index].skip)
                        break;
                    if (m_gpuWorldReady && !arenaFallback() && ci >= m_arenaBatchPreparedUntil)
                        prepareArenaBatch(f, ci);
                    if (m_indirectWorldReady && !arenaFallback() && indirectEnabled() && !logDraws && !gpuTimingMarkers() &&
                        tryExecuteIndirectWorldRun(f, ci, sources))
                        break;
                    if (logDraws)
                        std::fprintf(stderr,
                                     "[draw] native kind=%u n=%u mesh=%016llx fbp=%u zbp=%u tme=%u tex=%016llx %ux%u lin=%u wrap=%u,%u ate=%u atst=%u aref=%u afail=%u abe=%u blend=%u%u%u%u tcc=%u fge=%u zmsk=%u\n",
                                     n.kind, n.drawCount, (unsigned long long)n.meshKey, n.s.fbp, n.s.zbp, n.s.tme,
                                     (unsigned long long)n.s.texKey, n.s.tw, n.s.th, n.s.linear, n.s.wms, n.s.wmt, n.s.ate, n.s.atst,
                                     n.s.aref, n.s.afail, n.s.abe, n.s.ba, n.s.bb, n.s.bc, n.s.bd, n.s.tcc, n.s.fge, n.s.zmsk);
                    hudSceneDraw(n.s.fbp);
                    sources.nativeDraw(n);
                    const bool timed = gpuTimingMarkers();
                    if (timed)
                    {
                        char name[96];
                        std::snprintf(name, sizeof(name), "native kind %u fbp %u%s%s%s", n.kind, n.s.fbp, n.s.tme ? " tex" : "",
                                      n.s.abe ? " blend" : "", n.s.zte ? "" : " noz");
                        m_dev.pushMarker(name);
                    }
                    const PreparedArenaCmd *arenaCmd =
                        (m_gpuWorldReady && !arenaFallback() && n.kind == GSNativeDraw::VcsWorld && !n.transient &&
                         !n.s.texIsRt && c.index < m_preparedArenaCmds.size())
                            ? &m_preparedArenaCmds[c.index]
                            : nullptr;
                    if (arenaCmd && arenaCmd->subCount > 0u)
                    {
                        executeArenaNativeDraw(n.s, *arenaCmd);
                    }
                    else if (arenaCmd && arenaCmd->skipDegenerate)
                    {
                        // All triangles in this VcsWorld strip slice collapsed into degenerates (0 indices).
                    }
                    else
                    {
                        if (m_gpuWorldReady && n.kind == GSNativeDraw::VcsWorld)
                        {
                            ++m_arenaFallbackDraws;
                            const uint8_t reason =
                                (arenaCmd && arenaCmd->fallbackReason < 8u) ? arenaCmd->fallbackReason
                                : (c.index < m_preparedArenaCmds.size() && m_preparedArenaCmds[c.index].fallbackReason < 8u)
                                    ? m_preparedArenaCmds[c.index].fallbackReason
                                    : (n.transient ? uint8_t(1) : n.s.texIsRt ? uint8_t(2) : uint8_t(0));
                            ++m_arenaFallbackByReason[reason];
                        }
                        const LitBatchCmd *lb =
                            (litBatchEnabled() && c.index < m_litBatchCmds.size() && m_litBatchCmds[c.index].instCount > 0u)
                                ? &m_litBatchCmds[c.index]
                                : nullptr;
                        if (lb && m_instanceCb)
                        {
                            updateInstanceCb(m_litBatchInstances.data() + lb->instOffset,
                                             size_t(lb->instCount) * GSNativeDraw::kInstanceFloats);
                            NativeDrawCmd nInst = n;
                            nInst.s.mode = 5u;
                            nInst.instanceCount = lb->instCount;
                            draw(nInst.s, 0, n.drawCount, &nInst);
                        }
                        else
                        {
                            if (n.instanceCount && m_instanceCb)
                            {
                                const size_t floats = size_t(n.instanceCount) * GSNativeDraw::instanceFloatsPerEntry(n.kind);
                                updateInstanceCb(f.nativeInstances.data() + n.instanceFirst, floats);
                            }
                            draw(n.s, 0, n.drawCount, &n);
                        }
                    }
                    if (timed)
                    {
                        endPass();
                        m_dev.popMarker();
                    }
                    break;
                }
                }
            }
            sources.endFrame();
            endPass();
            temporalEnd(f);
            if (m_hizFreezeCollecting && m_frameHiZBuilt)
            {
                m_hizFrozenSnapValid = true;
                m_hizFreezeCollecting = false;
            }
            m_dev.popMarker();
            logArenaStatsIfEnabled();
        }

        void composeDisplay(const Frame &f)
        {
            m_displayW = f.displayW;
            m_displayH = f.displayH;
            uint32_t w = m_displayW * m_scale, h = m_displayH * m_scale;
            // [gta-recomp] native HUD layer: the picture at the output size (its aspect), the HUD drawn over it there
            const HudLayer *layer = nullptr;
            auto activeHudLayer = [&]() -> const HudLayer * {
                auto it = m_hud.find(f.displayFbp);
                if (f.displayFromRt && it != m_hud.end() && !it->second.stale && !it->second.draws.empty())
                    return &it->second;
                return nullptr;
            };
            // [gta-recomp][sa] Keep m_display at rendered size whenever render_pct < 100 or an upscaler is active so
            // Presenter runs EASU + RCAS from the true rendered image even when native HUD layer is active.
            const bool atRenderSize = !temporalWanted() && (g_renderPct.load(std::memory_order_relaxed) < 100 ||
                                                            g_displayAtFrame.load(std::memory_order_relaxed));
            if (atRenderSize && w && h)
            {
                auto rt = m_rts.find(f.displayFbp);
                if (f.displayFromRt && rt != m_rts.end())
                {
                    w = static_cast<uint32_t>(std::lround(m_displayW * rt->second.scale.x));
                    h = static_cast<uint32_t>(std::lround(m_displayH * rt->second.scale.y));
                }
                layer = activeHudLayer();
            }
            else if ((g_hudLayer.load(std::memory_order_relaxed) || m_frameScale.x > 0.0f || temporalWanted()) && w && h)
            {
                const auto [ow, oh] = outputSize();
                if (ow >= 64u && oh >= 64u && ow <= 8192u && oh <= 8192u)
                {
                    // never below the render targets' resolution (a small window; screenshots are taken larger)
                    const double up = std::max(1.0, static_cast<double>(h) / oh);
                    w = static_cast<uint32_t>(std::lround(ow * up));
                    h = static_cast<uint32_t>(std::lround(oh * up));
                }
                layer = activeHudLayer();
                static const bool rtLog = std::getenv("PS2X_HW_RT_LOG") != nullptr; // [gta-recomp] the targets, every 5 s
                static auto rtLast = ps2x::hostNow();
                if (rtLog && ps2x::hostNow() - rtLast > std::chrono::seconds(5))
                {
                    rtLast = ps2x::hostNow();
                    for (const auto &[fbp, rt] : m_rts)
                    {
                        const TargetRole *role = targetRole(fbp, 0u);
                        std::fprintf(stderr, "[gs-hw] target fbp %u: %ux%u PS2 pixels, %ux%u texels (scale %.2f x %.2f, %u samples)%s%s\n", fbp,
                                     rt.w, rt.h, rt.color ? rt.color->desc().width : 0u, rt.color ? rt.color->desc().height : 0u, rt.scale.x,
                                     rt.scale.y, rt.samples, role ? " - " : "", role ? role->name : "");
                    }
                }
                static const bool log = std::getenv("PS2X_HW_HUD_LOG") != nullptr; // the layers, every 2 s
                static auto last = ps2x::hostNow();
                if (log && ps2x::hostNow() - last > std::chrono::seconds(2))
                {
                    last = ps2x::hostNow();
                    std::string s;
                    for (const auto &[fbp, l] : m_hud)
                        s += " " + std::to_string(fbp) + (l.stale ? "(stale," : "(") + std::to_string(l.draws.size()) + " draws)";
                    std::fprintf(stderr, "[gs-hw] hud layer: display fbp %u at %u,%u fromRt %d, output %ux%u, layers:%s\n", f.displayFbp,
                                 f.displayX, f.displayY, f.displayFromRt ? 1 : 0, w, h, s.c_str());
                }
            }
            if (!w || !h)
                return;
            if (!m_display || m_display->desc().width != w || m_display->desc().height != h)
            {
                endPass();
                m_display = m_dev.createTexture({w, h, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "gs display"});
            }
            auto it = m_rts.find(f.displayFbp);
            if (f.displayFromRt && it != m_rts.end())
            {
                // the PS2 frame buffer's alpha is not shown: written as 1
                Rt &rt = it->second;
                rhi::Texture &shown = readable(rt);
                const float tw = static_cast<float>(shown.desc().width), th = static_cast<float>(shown.desc().height);
                const Scale rs = rt.scale;
                const float x0 = f.displayX * rs.x, y0 = f.displayY * rs.y;
                const float sw = m_displayW * rs.x, sh = m_displayH * rs.y;
                const bool scaled = std::fabs(w - sw) > 0.5f || std::fabs(h - sh) > 0.5f;
                if (rhi::Texture *up = temporalPicture(f.displayFbp)) // [gta-recomp] FSR 3.1 / 4.1: the same picture, enlarged
                    blit(*up, {f.displayX / 640.0f, f.displayY / 448.0f, (f.displayX + m_displayW) / 640.0f, (f.displayY + m_displayH) / 448.0f},
                         *m_display, 0, 0, w, h, up->desc().width != w || up->desc().height != h || m_displayW != 640u || m_displayH != 448u, true);
                else
                    blit(shown, {x0 / tw, y0 / th, (x0 + sw) / tw, (y0 + sh) / th}, *m_display, 0, 0, w, h, scaled, true);
                if (!f.menu) // [gta-recomp] lens droplets behind the native HUD layer (drawn on every VBlank, not just had3d frames)
                    drawDroplets(shown, {x0 / tw, y0 / th, (x0 + sw) / tw, (y0 + sh) / th}, *m_display, w, h);
                if (layer)
                    drawHudLayer(*layer, f.displayX, f.displayY);
            }
            else if (!f.cpuDisplay.empty())
            {
                static int logged = 0; // [gta-recomp] normal for uploaded images (loading screens), suspicious in play
                if (logged < 50 && f.had3d)
                {
                    ++logged;
                    std::fprintf(stderr, "[gs-hw] 3D frame displayed from CPU VRAM: fbp=%u fromRt=%d; targets:%s\n", f.displayFbp,
                                 f.displayFromRt ? 1 : 0, describeTargets().c_str());
                }
                auto tmp = m_dev.createTexture({f.cpuDisplayW, f.cpuDisplayH, rhi::Format::RGBA8, rhi::UsageSampled, "gs cpu display"},
                                               f.cpuDisplay.data(), f.cpuDisplayW * 4u);
                if (tmp)
                    blit(*tmp, {0.0f, 0.0f, 1.0f, 1.0f}, *m_display, 0, 0, w, h, true, true);
            }
            else
            {
                // [gta-recomp] nothing to show: a black frame. Logged - a candidate for the black-flash bug
                static int logged = 0;
                if (logged < 50)
                {
                    ++logged;
                    std::fprintf(stderr, "[gs-hw] display filled black: fbp=%u fromRt=%d %ux%u at %u,%u; targets:%s\n", f.displayFbp,
                                 f.displayFromRt ? 1 : 0, f.displayW, f.displayH, f.displayX, f.displayY, describeTargets().c_str());
                }
                fill(m_display.get(), nullptr, 0, 0, w, h, {0.0f, 0.0f, 0.0f, 1.0f}, 0.0f);
            }
            endPass();
        }

        // F12 / PS2X_HW_DUMP: render targets and the display as PPM files.
        void dump()
        {
            endPass();
            std::vector<uint8_t> px;
            for (auto &[fbp, rt] : m_rts)
                dumpTexture(readable(rt), "rt_" + std::to_string(fbp));
            if (m_display)
                dumpTexture(*m_display, "display");
        }

        std::string describeTargets() const
        {
            std::string s;
            for (const auto &[fbp, rt] : m_rts)
                s += " " + std::to_string(fbp) + "(" + std::to_string(rt.w) + "x" + std::to_string(rt.h) + ")";
            return s;
        }

    private:
        // [gta-recomp] target pixels per PS2 pixel: the integer internal scale, or for the picture's own targets in the
        // native frame the window's size over 640x448 (setFrameSize)
        struct Scale
        {
            float x = 1.0f, y = 1.0f;
            bool operator==(const Scale &o) const { return x == o.x && y == o.y; }
            bool operator!=(const Scale &o) const { return !(*this == o); }
        };
        struct Rt
        {
            std::unique_ptr<rhi::Texture> color;
            uint32_t w = 0, h = 0; // PS2 pixels
            Scale scale;
            uint32_t samples = 1;                    // [gta-recomp] MSAA (GSHwOptions::msaa)
            std::unique_ptr<rhi::Texture> resolved;  // multisampled: what reads see (readable)
            bool dirty = false;                      // multisampled: drawn since the last resolve
        };
        struct Depth
        {
            std::unique_ptr<rhi::Texture> tex;
            uint32_t w = 0, h = 0; // PS2 pixels
            Scale scale;
        };

        // the picture's targets (640 wide: the drawn frame, the shown copy, the Z buffer) take the native frame's scale;
        // [gta-recomp] so do the targets the game names windowScale (gsHwSetTargetRole: the reflection map), unless the GS
        // bloom draws into the same memory (its look is its 1x buffers). One scale per FBP (the GPU target is one per FBP):
        // the native bloom's write-back into FBP 420 at width 4 takes the reflection map's scale too - by its own width's
        // role it flipped the target between the two scales, a new texture and a rescaling blit each time, several times a
        // frame (PS2X_HW_RT_REUSE=0: by the draw's width as before)
        Scale scaleFor(uint32_t fbp, uint32_t fbw) const
        {
            if (m_frameScale.x > 0.0f && fbw == 10u)
                return m_frameScale;
            static const bool roles = [] {
                const char *e = std::getenv("PS2X_HW_REFLECTION_SCALE");
                return !(e && e[0] == '0');
            }();
            if (m_frameScale.x > 0.0f && roles && (postNative() & 1u))
            {
                if (reuseTargets() ? windowScaleAt(fbp) : [&] {
                        const TargetRole *r = targetRole(fbp, fbw);
                        return r && r->windowScale;
                    }())
                    return m_frameScale;
            }
            return {static_cast<float>(m_scale), static_cast<float>(m_scale)};
        }
        // [gta-recomp] MSAA (GSHwOptions::msaa): the picture's targets and their depth buffers are multisampled; reads
        // of such a target (render-target textures, copies, the display) see a resolved copy, made when it was drawn to
        // since the last read
        uint32_t samplesFor(uint32_t fbw) const { return fbw == 10u && !temporalWanted() ? m_msaa : 1u; }

        // ---- [gta-recomp] FSR 3.1 / 4.1 (rhi::Device::temporalUpscale; docs/NATIVE_RENDERER.md, "FSR 3.1 and 4.1") ------
        // The picture's 3D is drawn moved by a fraction of a pixel, another one each frame (jitterFor); when its frame is
        // executed, the camera's and the movers' motion (gs_temporal.h) are drawn into a target of vectors and the frame
        // goes through FSR at the output's size (temporalEnd). The game copies the finished picture into the shown buffer
        // at the start of its next frame: the enlarged one becomes the shown one then (temporalCopied) and composeDisplay
        // puts it, with the HUD layer, into the display.
        bool temporalWanted() const { return m_temporalVersion != 0; }

        // the size the picture is shown at. PS2X_HW_OUTPUT=WxH (testing): a full-screen window's whatever the window
        static std::pair<uint32_t, uint32_t> outputSize()
        {
            static const std::pair<uint32_t, uint32_t> forced = [] {
                unsigned fw = 0, fh = 0;
                if (const char *e = std::getenv("PS2X_HW_OUTPUT"))
                    if (std::sscanf(e, "%ux%u", &fw, &fh) != 2)
                        fw = fh = 0;
                return std::pair<uint32_t, uint32_t>(fw, fh);
            }();
            if (forced.first && forced.second)
                return forced;
            return {g_outputW.load(std::memory_order_relaxed), g_outputH.load(std::memory_order_relaxed)};
        }

        struct TemporalScene // the frame being executed
        {
            bool active = false;
            uint32_t fbp = 0, zbp = 0;
            uint32_t w = 0, h = 0, outW = 0, outH = 0; // the picture's pixels, the output's
            float jitterX = 0.0f, jitterY = 0.0f;      // pixels
            float jx = 0.0f, jy = 0.0f;                // PS2 pixels
            float mipBias = 0.0f;                      // the textures as sharp as the output needs them (AMD's advice)
        };

        void temporalBegin(const Frame &f)
        {
            for (int v = 3; v <= 4; ++v)
                if (g_temporal.load(std::memory_order_relaxed) && g_temporalHave[v - 3].load(std::memory_order_relaxed) < 0)
                    g_temporalHave[v - 3].store(
                        m_dev.temporalUpscalerAvailable(v == 4 ? rhi::TemporalUpscaler::Fsr4 : rhi::TemporalUpscaler::Fsr3) ? 1 : 0,
                        std::memory_order_relaxed);
            const int wanted = g_temporal.load(std::memory_order_relaxed);
            const int version = wanted && gsHwTemporalAvailable(wanted) == 1 ? wanted : 0;
            if (version != m_temporalVersion)
            {
                m_temporalVersion = version;
                // the depth buffers of the other way of drawing (its size, its samples) go: the game's clears would go on
                // filling them every frame, a multisampled one at the window's size beside FSR's small one
                endPass();
                for (const auto &[key, d] : m_depth)
                    dropRt(key & 0x3FFFFFFFu);
                m_depth.clear();
                invalidateTargetCache();
                m_tPending = m_tShown = -1;
                m_tPrev = {};
            }
            m_tScene = {};
            m_tVectors = {};
            if (!version)
                return;
            for (const NativeDrawCmd &d : f.nativeDraws)
                if (d.s.fbw == 10u && d.s.zte && !d.s.zmsk)
                {
                    m_tScene.fbp = d.s.fbp;
                    m_tScene.zbp = d.s.zbp;
                    m_tScene.active = true;
                    break;
                }
            if (!m_tScene.active)
                return;
            const Scale s = scaleFor(m_tScene.fbp, 10u);
            m_tScene.w = px(640.0f, s.x);
            m_tScene.h = px(448.0f, s.y);
            const auto [ow, oh] = outputSize();
            // (a window smaller than the picture: antialiasing only, as large as it is drawn)
            m_tScene.outW = std::clamp<uint32_t>(ow, m_tScene.w, std::max(8192u, m_tScene.w));
            m_tScene.outH = std::clamp<uint32_t>(oh, m_tScene.h, std::max(8192u, m_tScene.h));
            const float ratio = static_cast<float>(m_tScene.outW) / static_cast<float>(m_tScene.w);
            m_tScene.mipBias = -std::log2(ratio) - 1.0f;
            const uint32_t phases = std::max(8u, static_cast<uint32_t>(std::ceil(8.0f * ratio * ratio)));
            static const bool still = std::getenv("PS2X_FSR_NO_JITTER") != nullptr;
            const uint32_t i = 1u + m_tFrame++ % phases;
            m_tScene.jitterX = still ? 0.0f : gstemporal::halton(i, 2u) - 0.5f;
            m_tScene.jitterY = still ? 0.0f : gstemporal::halton(i, 3u) - 0.5f;
            m_tScene.jx = m_tScene.jitterX / s.x;
            m_tScene.jy = m_tScene.jitterY / s.y;
        }

        // the frame's jitter for a draw: the picture's 3D, not what covers the screen or copies a target pixel by pixel
        std::array<float, 2> jitterFor(const HwState &s, bool native) const
        {
            if (!m_tScene.active || m_unjittered || s.fbp != m_tScene.fbp || s.fbw != 10u || (s.texIsRt && (s.fst || s.ztst < 2u)) ||
                !(native || s.zte)) // (a render target read with a depth test: the reflection on car paint, over the paint)
                return {0.0f, 0.0f};
            return {m_tScene.jx, m_tScene.jy};
        }

        static bool coversScreen(const Frame &f, const DrawCmd &d)
        {
            if (d.count > 12u)
                return false;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (uint32_t i = 0; i < d.count; ++i)
            {
                const HwVertex &v = f.vertices[d.first + i];
                x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
            }
            return x0 <= 1.0f && x1 >= 639.0f && y0 <= 1.0f && y1 >= 447.0f;
        }

        // the finished picture copied into the shown buffer: its enlarged one is shown with it
        void temporalCopied(uint32_t from, uint32_t to)
        {
            if (m_tPending >= 0 && from == m_tPendingFbp)
            {
                m_tShown = m_tPending;
                m_tShownFbp = to;
            }
            else if (to == m_tShownFbp)
                m_tShown = -1;
        }

        // something drawn into a buffer whose picture was enlarged already: the enlarged one lacks it
        void temporalDrawn(uint32_t fbp)
        {
            if (m_tShown >= 0 && fbp == m_tShownFbp)
                m_tShown = -1;
            if (m_tPending >= 0 && fbp == m_tPendingFbp && !m_tScene.active)
                m_tPending = -1;
        }

        rhi::Texture *temporalPicture(uint32_t fbp) const
        {
            if (!temporalWanted())
                return nullptr;
            if (m_tShown >= 0 && fbp == m_tShownFbp)
                return m_tOut[m_tShown].get();
            return m_tPending >= 0 && fbp == m_tPendingFbp ? m_tOut[m_tPending].get() : nullptr;
        }

        struct TemporalDraws // a frame's native draws, for the next one
        {
            std::vector<gstemporal::WorldDraw> world;
            std::vector<gstemporal::Mover> movers;
            std::vector<float> positions; // the movers' vertices, 3 floats each
            int64_t builtNs = 0;
            bool valid = false;
        };

        void temporalGather(const Frame &f, TemporalDraws &out) const
        {
            out.world.clear();
            out.movers.clear();
            out.positions.clear();
            for (uint32_t i = 0; i < f.nativeDraws.size(); ++i)
            {
                const NativeDrawCmd &d = f.nativeDraws[i];
                if (d.s.fbp != m_tScene.fbp || d.s.fbw != 10u || d.s.zmsk || !d.s.zte || d.instanceCount || d.drawCount < 3u)
                    continue; // (what leaves no depth can't be told apart from what is behind it)
                if ((d.kind == GSNativeDraw::VcsWorld || d.kind == GSNativeDraw::VcsLit) && !d.transient)
                {
                    const gstemporal::Mat w = gstemporal::windowMatrix(d.constants);
                    if (d.kind == GSNativeDraw::VcsWorld) // (the camera is estimated from these: nearly all stand still)
                        out.world.push_back({d.meshKey, w});
                    if (const auto sm = m_tSamples.find(d.meshKey); sm != m_tSamples.end())
                    {
                        gstemporal::Mover m;
                        m.key = d.meshKey;
                        m.draw = i;
                        m.first = gstemporal::Mover::kRigid;
                        m.count = d.drawCount;
                        m.m = w;
                        m.lit = d.kind == GSNativeDraw::VcsLit;
                        m.at[0] = gstemporal::windowPoint(m.m, sm->second.p[0]);
                        m.at[1] = gstemporal::windowPoint(m.m, sm->second.p[2]);
                        out.movers.push_back(m);
                    }
                }
                else if (d.kind == GSNativeDraw::VcsLit && d.transient)
                {
                    const uint8_t *v = f.nativeBytes.data() + d.transientOffset;
                    if (d.transientOffset + size_t(d.drawCount) * 48u > f.nativeBytes.size())
                        continue;
                    gstemporal::Mover m;
                    m.key = gstemporal::litKey(v, d.drawCount, d.s.tme ? d.s.texKey : 0u);
                    m.draw = i;
                    m.first = static_cast<uint32_t>(out.positions.size() / 3u);
                    m.count = d.drawCount;
                    m.m = gstemporal::windowMatrix(d.constants);
                    m.lit = true;
                    out.positions.resize(out.positions.size() + size_t(d.drawCount) * 3u);
                    float *p = out.positions.data() + size_t(m.first) * 3u;
                    for (uint32_t k = 0; k < d.drawCount; ++k)
                        std::memcpy(p + size_t(k) * 3u, v + size_t(k) * 48u, 12);
                    m.at[0] = gstemporal::windowPoint(m.m, p);
                    m.at[1] = gstemporal::windowPoint(m.m, p + size_t(d.drawCount / 2u) * 3u);
                    out.movers.push_back(m);
                }
            }
            out.builtNs = f.builtNs;
            out.valid = true;
        }

        // The triangles the emulated VU1 drew into the scene with depth: car paint and its reflection
        void temporalGatherPlain(const Frame &f, TemporalDraws &out)
        {
            const gstemporal::Mat back = gstemporal::fromWindow(m_tView);
            const float a = static_cast<float>(m_tView.a), b = static_cast<float>(m_tView.b);
            for (uint32_t i = 0; i < f.draws.size(); ++i)
            {
                const DrawCmd &d = f.draws[i];
                if (d.s.fbp != m_tScene.fbp || d.s.fbw != 10u || d.s.zmsk || !d.s.zte || d.s.fst || d.s.mode != 0u ||
                    d.s.fbmsk == 0xFFFFFFFFu || d.count < 3u)
                    continue;
                const HwVertex *v = f.vertices.data() + d.first;
                gstemporal::Mover m;
                m.key = (d.s.texKey * 0x9E3779B97F4A7C15ull) ^ (uint64_t(d.count) << 1) ^ 1u;
                m.draw = i;
                m.first = static_cast<uint32_t>(out.positions.size() / 3u);
                m.count = d.count;
                m.plain = true;
                m.m = back;
                const size_t at = out.positions.size();
                out.positions.resize(at + size_t(d.count) * 3u);
                float *p = out.positions.data() + at;
                double sum[2] = {};
                bool ok = true;
                for (uint32_t k = 0; k < d.count && ok; ++k)
                {
                    const float off = v[k].z - a;
                    ok = off > b * 1e-4f && (!d.s.tme || std::fabs(v[k].q) > 1e-12f);
                    if (!ok)
                        break;
                    const float w = b / off;
                    p[k * 3u] = v[k].x * w;
                    p[k * 3u + 1u] = v[k].y * w;
                    p[k * 3u + 2u] = w;
                    if (d.s.tme)
                    {
                        sum[0] += v[k].s / v[k].q;
                        sum[1] += v[k].t / v[k].q;
                    }
                }
                if (!ok)
                {
                    out.positions.resize(at);
                    continue;
                }
                if (d.s.tme)
                {
                    m.uv[0] = v[0].s / v[0].q;
                    m.uv[1] = v[0].t / v[0].q;
                    m.uv[2] = static_cast<float>(sum[0] / d.count);
                    m.uv[3] = static_cast<float>(sum[1] / d.count);
                }
                m.at[0] = gstemporal::windowPoint(m.m, p);
                m.at[1] = gstemporal::windowPoint(m.m, p + size_t(d.count / 2u) * 3u);
                out.movers.push_back(m);
            }
        }

        bool temporalReady()
        {
            if (m_motionCamera && m_motionDepth && m_motionObject && m_motionTriangles && m_motionMesh && m_motionLitMesh && m_motionCb)
                return true;
            const render::GsShaders &sh = render::gsShaders(m_dev.backend());
            if (!sh.motionScreenVS.data)
                return false;
            rhi::PipelineDesc p;
            p.vertex = sh.motionScreenVS;
            p.pixel = sh.motionCameraPS;
            p.topology = rhi::Topology::TriangleStrip;
            p.blend.writeMask = 0x3;
            p.name = "gs motion camera";
            m_motionCamera = m_dev.createPipeline(p);
            p.pixel = sh.motionDepthPS;
            p.name = "gs upscaler depth";
            m_motionDepth = m_dev.createPipeline(p);
            p.vertex = sh.motionObjectVS;
            p.pixel = sh.motionObjectPS;
            p.attributes = {{"POSITION", 0, rhi::VertexFormat::Float3, 0}, {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12}};
            p.stride = 24;
            p.depthClip = false;
            p.name = "gs motion objects";
            m_motionObject = m_dev.createPipeline(p);
            p.topology = rhi::Topology::Triangles; // the emulated VU1's
            p.name = "gs motion triangles";
            m_motionTriangles = m_dev.createPipeline(p);
            p.topology = rhi::Topology::TriangleStrip;
            p.attributes = {{"POSITION", 0, rhi::VertexFormat::Float3, 0}, {"TEXCOORD", 0, rhi::VertexFormat::Float3, 0}};
            p.stride = 32; // the world's meshes: rigid, the same vertices in both frames
            p.name = "gs motion meshes";
            m_motionMesh = m_dev.createPipeline(p);
            p.stride = 48; // the lit ones
            p.name = "gs motion lit meshes";
            m_motionLitMesh = m_dev.createPipeline(p);
            m_motionCb = m_dev.createBuffer({sizeof(MotionConstants), rhi::BufferUsage::Constant, true, "gs motion constants"});
            return m_motionCamera && m_motionDepth && m_motionObject && m_motionTriangles && m_motionMesh && m_motionLitMesh && m_motionCb;
        }

        // The frame's vectors and depth for FSR, from the scene as it is drawn now: once a frame, before the game clears its
        // depth for the screen effects (or at its end). False: not this frame.
        bool temporalVectors(const Frame &f)
        {
            if (m_tVectors.done)
                return m_tVectors.ok;
            endPass();
            m_tVectors = {};
            m_tVectors.done = true;
            const auto start = ps2x::hostNow();
            const TemporalScene &t = m_tScene;
            const auto rt = m_rts.find(t.fbp);
            const Scale s = scaleFor(t.fbp, 10u);
            const bool frame = m_frameScale.x > 0.0f && s == m_frameScale;
            const auto dz = m_depth.find(t.zbp | (frame ? 0x80000000u : 0u));
            auto give = [&](const char *why) {
                m_tPending = -1;
                m_tPrev.valid = false;
                temporalReport(why);
                return false;
            };
            if (rt == m_rts.end() || !rt->second.color || dz == m_depth.end() || !dz->second.tex || rt->second.samples != 1u || !temporalReady())
                return give("the picture has no colour or depth target");
            Depth &depth = dz->second;
            if (!(depth.tex->desc().usage & rhi::UsageSampled)) // made before the upscaler was switched on: again next frame
            {
                invalidateTargetCache();
                m_depth.erase(dz);
                return give("depth not readable yet");
            }
            if (rt->second.color->desc().width < t.w || rt->second.color->desc().height < t.h || depth.tex->desc().width < t.w ||
                depth.tex->desc().height < t.h)
                return give("targets smaller than the picture");
            for (auto &out : m_tOut)
                if (!out || out->desc().width != t.outW || out->desc().height != t.outH)
                {
                    m_tShown = m_tPending = -1;
                    out = m_dev.createTexture({t.outW, t.outH, rhi::Format::RGBA8, rhi::UsageSampled | rhi::UsageStorage, "gs upscaled"});
                }
            if (!m_tMotion || m_tMotion->desc().width != t.w || m_tMotion->desc().height != t.h)
                m_tMotion = m_dev.createTexture({t.w, t.h, rhi::Format::RG16F, rhi::UsageSampled | rhi::UsageRenderTarget, "gs motion"});
            if (!m_tDepth || m_tDepth->desc().width != t.w || m_tDepth->desc().height != t.h)
                m_tDepth = m_dev.createTexture({t.w, t.h, rhi::Format::R32F, rhi::UsageSampled | rhi::UsageRenderTarget, "gs upscaler depth"});
            if (!m_tOut[0] || !m_tOut[1] || !m_tMotion || !m_tDepth)
                return give("no memory for its pictures");

            auto lap = [&, last = ps2x::hostNow()](double &ms) mutable {
                const auto now = ps2x::hostNow();
                ms = std::chrono::duration<double, std::milli>(now - last).count();
                last = now;
            };
            temporalGather(f, m_tCur);
            lap(m_tVectors.gatherMs);
            gstemporal::Camera cam;
            if (m_tPrev.valid)
                cam = gstemporal::Camera::estimate(m_tCur.world, m_tPrev.world);
            if (cam.view.valid)
                m_tView = cam.view;
            else if (!m_tCur.world.empty())
                if (const gstemporal::View v = gstemporal::viewOf(m_tCur.world[0].m, 224.0); v.valid)
                    m_tView = v;
            if (!m_tView.valid)
                return give("no view yet");
            for (const gstemporal::Mover &m : m_tCur.movers) // the angle: from a lit one (View)
                if (m.lit && m.first != gstemporal::Mover::kRigid) // (the cached ones are stored squeezed too)
                {
                    if (const gstemporal::View v = gstemporal::viewOf(m.m, 224.0); v.valid && v.fovY > 0.1 && v.fovY < 2.8)
                        m_tFovY = v.fovY;
                    break;
                }
            lap(m_tVectors.cameraMs);
            temporalGatherPlain(f, m_tCur);
            lap(m_tVectors.plainMs);
            m_tVectors.moving = temporalMotion(cam, s, *depth.tex);
            lap(m_tVectors.drawMs);
            m_tVectors.cam = cam;
            m_tVectors.cpuMs = std::chrono::duration<double, std::milli>(ps2x::hostNow() - start).count();
            m_tVectors.ok = true;
            return true;
        }

        void temporalEnd(const Frame &f)
        {
            if (!m_tScene.active || !temporalVectors(f))
                return;
            const TemporalScene &t = m_tScene;
            const gstemporal::Camera &cam = m_tVectors.cam;
            const auto rt = m_rts.find(t.fbp);
            const Scale s = scaleFor(t.fbp, 10u);
            if (rt == m_rts.end() || !rt->second.color || rt->second.color->desc().width < t.w || rt->second.color->desc().height < t.h)
                return;
            rhi::TemporalUpscaleDesc d;
            d.version = m_temporalVersion == 4 ? rhi::TemporalUpscaler::Fsr4 : rhi::TemporalUpscaler::Fsr3;
            d.color = rt->second.color.get();
            d.depth = m_tDepth.get();
            d.motion = m_tMotion.get();
            const int slot = m_tShown == 0 ? 1 : 0;
            d.output = m_tOut[slot].get();
            d.renderWidth = t.w;
            d.renderHeight = t.h;
            d.jitterX = t.jitterX;
            d.jitterY = t.jitterY;
            d.motionScaleX = s.x; // PS2 pixels to the picture's
            d.motionScaleY = s.y;
            d.sharpness = g_temporalSharpness.load(std::memory_order_relaxed);
            const double ms = m_tPrev.valid && f.builtNs > m_tPrev.builtNs ? (f.builtNs - m_tPrev.builtNs) / 1e6 : 16.7;
            d.frameMs = static_cast<float>(std::clamp(ms, 1.0, 100.0));
            d.cameraNear = kTemporalNear;
            d.cameraFar = kTemporalFar;
            d.cameraFovY = static_cast<float>(m_tFovY);
            d.reset = !cam.valid || cam.cut;
            static const bool view = [] {
                const char *e = std::getenv("PS2X_FSR_VIEW");
                return e && *e && *e != '0';
            }();
            d.debugView = view;
            temporalDump(*rt->second.color);
            const bool ok = m_dev.temporalUpscale(d);
            resetExecStateCache();
            m_tPending = ok ? slot : -1;
            m_tPendingFbp = t.fbp;
            std::swap(m_tCur, m_tPrev);
            m_tResets += d.reset ? 1u : 0u;
            ++m_tCount;
            if (!ok)
                return temporalReport("the upscaler refused the frame");
            const auto now = ps2x::hostNow();
            if (now - m_tReported > std::chrono::seconds(1))
            {
                m_tReported = now;
                uint32_t left = 0; // depth buffers of the picture without FSR, which the game's clears would go on filling
                for (const auto &[key, z] : m_depth)
                    left += z.tex && (z.tex->desc().samples > 1u || ((key & 0x80000000u) && z.scale != m_frameScale)) ? 1u : 0u;
                char b[512];
                std::snprintf(b, sizeof(b),
                              "FSR %d %ux%u -> %ux%u, %u full-size depth buffers left, camera %u/%u meshes agree (moved %.1f), objects %zu (%u moving), depth %.5f + %.5f / m, fov %.1f, "
                              "%llu resets in %llu frames, motion %.2f ms (gather %.2f, camera %.2f, triangles %.2f, match %.2f, rest %.2f)",
                              m_temporalVersion, t.w, t.h, t.outW, t.outH, left, cam.agreeing, cam.candidates, cam.moved, m_tPrev.movers.size(), m_tVectors.moving,
                              m_tView.a, m_tView.b, m_tFovY * 57.29578, (unsigned long long)m_tResets, (unsigned long long)m_tCount, m_tVectors.cpuMs, m_tVectors.gatherMs, m_tVectors.cameraMs, m_tVectors.plainMs, m_tVectors.matchMs,
                              m_tVectors.drawMs - m_tVectors.matchMs);
                temporalReport(b);
            }
        }

        // PS2X_FSR_DUMP=<folder>: every 40th frame's picture, the one before it and the vectors between them, as raw files
        // (tools/fsr_check.py moves the one by the vectors and compares)
        void temporalDump(rhi::Texture &color)
        {
            static const char *dir = std::getenv("PS2X_FSR_DUMP");
            if (!dir || !*dir || m_tCount % 40u < 38u)
                return;
            const bool last = m_tCount % 40u == 39u;
            const uint32_t w = m_tScene.w, h = m_tScene.h;
            std::vector<uint8_t> px(size_t(w) * h * 4u);
            auto write = [&](rhi::Texture &t, const char *what) {
                if (!m_dev.readTexture(t, 0, 0, w, h, px.data(), w * 4u))
                    return;
                char name[64];
                std::snprintf(name, sizeof(name), "/%06llu_%ux%u_%s.raw", (unsigned long long)(m_tCount / 40u), w, h, what);
                if (std::FILE *o = std::fopen((std::string(dir) + name).c_str(), "wb"))
                {
                    std::fwrite(px.data(), 1, px.size(), o);
                    std::fclose(o);
                }
            };
            write(color, last ? "now" : "then");
            if (last)
                write(*m_tMotion, "motion");
        }

        // a mesh's vertices on the GPU: a buffer of its own or its place in the arena (as draw() finds them)
        rhi::Buffer *worldMeshBuffer(uint64_t key, uint32_t &offset)
        {
            offset = 0u;
            if (const auto m = m_meshes.find(key); m != m_meshes.end())
                return m->second.buf.get();
            const auto a = m_arenaMeshes.find(key);
            if (a == m_arenaMeshes.end() || !a->second.vbCount || !m_worldVb)
                return nullptr;
            offset = a->second.vbOffset * 32u;
            return m_worldVb.get();
        }

        void temporalReport(const char *text)
        {
            std::lock_guard<std::mutex> lock(g_temporalReportMutex);
            if (g_temporalReport == text)
                return;
            g_temporalReport = text;
            static const bool log = std::getenv("PS2X_FSR_LOG") != nullptr;
            if (log)
                std::fprintf(stderr, "[gs-hw] upscaler: %s\n", text);
        }

        // The target of vectors: the static world by its depth, then what moved by itself. Returns how many of those.
        uint32_t temporalMotion(const gstemporal::Camera &cam, Scale s, rhi::Texture &depth)
        {
            endPass();
            rhi::PassDesc p;
            p.color = m_tMotion.get();
            p.clearColor = true;
            p.clearRgba[3] = 0.0f;
            p.name = "gs motion";
            const bool still = !cam.valid;
            uint32_t moving = 0;
            MotionConstants c{};
            c.view[0] = s.x;
            c.view[1] = s.y;
            c.view[2] = pixelCentreOffset() + m_tScene.jx;
            c.view[3] = pixelCentreOffset() + m_tScene.jy;
            c.target[0] = 2.0f * s.x / static_cast<float>(m_tScene.w);
            c.target[1] = 2.0f * s.y / static_cast<float>(m_tScene.h);
            c.target[2] = static_cast<float>(m_tView.depthAt(kTemporalFar * 0.5));
            // the movers' vertices with both frames' positions, before the pass (one buffer)
            struct Object
            {
                uint32_t first, count;
                const gstemporal::Mover *now, *then;
                rhi::Buffer *mesh = nullptr; // a rigid one's own vertices, at `first` bytes
            };
            m_tObjects.clear();
            std::vector<Object> objects;
            static const bool camOnly = std::getenv("PS2X_FSR_CAMERA_ONLY") != nullptr; // (diagnostics)
            if (!still && !camOnly)
            {
                const auto start = ps2x::hostNow();
                gstemporal::match(m_tCur.movers, m_tPrev.movers, cam.toPrev, m_tMatch);
                m_tVectors.matchMs = std::chrono::duration<double, std::milli>(ps2x::hostNow() - start).count();
                for (size_t i = 0; i < m_tCur.movers.size(); ++i)
                {
                    if (m_tMatch[i] < 0)
                        continue;
                    const gstemporal::Mover &now = m_tCur.movers[i], &then = m_tPrev.movers[static_cast<size_t>(m_tMatch[i])];
                    if (now.first == gstemporal::Mover::kRigid)
                    {
                        if (then.first != now.first)
                            continue;
                        const auto sm = m_tSamples.find(now.key);
                        if (sm == m_tSamples.end())
                            continue;
                        const gstemporal::Mat alone = cam.toPrev.mul(now.m);
                        double most = 0.0;
                        for (const auto &q : sm->second.p)
                        {
                            const gstemporal::Vec4 u = gstemporal::windowPoint(alone, q), v = gstemporal::windowPoint(then.m, q);
                            if (u.w > 0.1 && v.w > 0.1)
                                most = std::max(most, std::max(std::fabs(u.x - v.x), std::fabs(u.y - v.y)));
                        }
                        uint32_t offset = 0u;
                        rhi::Buffer *mesh = most < 0.05 ? nullptr : worldMeshBuffer(now.key, offset);
                        if (mesh)
                            objects.push_back({offset, now.count, &now, &then, mesh});
                        continue;
                    }
                    const float *a = m_tCur.positions.data() + size_t(now.first) * 3u;
                    const float *b = m_tPrev.positions.data() + size_t(then.first) * 3u;
                    // off by less than a twentieth of a PS2 pixel from the camera's motion: the static world's vectors do
                    const gstemporal::Mat still2 = cam.toPrev.mul(now.m);
                    double most = 0.0;
                    const uint32_t step = std::max(1u, now.count / 12u);
                    for (uint32_t k = 0; k < now.count; k += step)
                    {
                        const gstemporal::Vec4 u = gstemporal::windowPoint(still2, a + size_t(k) * 3u),
                                               v = gstemporal::windowPoint(then.m, b + size_t(k) * 3u);
                        if (u.w > 0.0 && v.w > 0.0)
                            most = std::max(most, std::max(std::fabs(u.x - v.x), std::fabs(u.y - v.y)));
                    }
                    if (most < 0.05)
                        continue;
                    objects.push_back({static_cast<uint32_t>(m_tObjects.size() / 6u), now.count, &now, &then, nullptr});
                    const size_t at = m_tObjects.size();
                    m_tObjects.resize(at + size_t(now.count) * 6u);
                    float *o = m_tObjects.data() + at;
                    for (uint32_t k = 0; k < now.count; ++k, a += 3, b += 3, o += 6)
                    {
                        std::memcpy(o, a, 12);
                        std::memcpy(o + 3, b, 12);
                    }
                }
                const size_t bytes = m_tObjects.size() * sizeof(float);
                if (bytes)
                {
                    if (!m_motionVb || m_motionVbCapacity < bytes)
                    {
                        m_motionVbCapacity = std::max<size_t>(bytes + bytes / 2, 1u << 20);
                        m_motionVb = m_dev.createBuffer({m_motionVbCapacity, rhi::BufferUsage::Vertex, true, "gs motion vertices"});
                    }
                    if (m_motionVb)
                        m_dev.updateBuffer(*m_motionVb, m_tObjects.data(), bytes);
                    else
                        std::erase_if(objects, [](const Object &o) { return !o.mesh; });
                }
            }
            m_dev.beginPass(p);
            if (!still)
            {
                m_dev.setScissor(0, 0, static_cast<int>(m_tScene.w), static_cast<int>(m_tScene.h));
                cam.toPrev.store(c.cur);
                m_dev.setPipeline(*m_motionCamera);
                m_dev.updateBuffer(*m_motionCb, &c, sizeof(c));
                m_dev.setConstants(0, *m_motionCb);
                m_dev.setTexture(0, &depth, m_point.get());
                m_dev.draw(4);
                if (!objects.empty())
                {
                    std::stable_partition(objects.begin(), objects.end(), [](const Object &o) { return !o.mesh; });
                    const rhi::Pipeline *bound = nullptr;
                    for (const Object &o : objects)
                    {
                        rhi::Pipeline *want = !o.mesh ? (o.now->plain ? m_motionTriangles.get() : m_motionObject.get()) : o.now->lit ? m_motionLitMesh.get() : m_motionMesh.get();
                        if (want != bound)
                        {
                            m_dev.setPipeline(*want);
                            if (!o.mesh)
                                m_dev.setVertexBuffer(*m_motionVb, 0);
                            bound = want;
                        }
                        if (o.mesh)
                            m_dev.setVertexBuffer(*o.mesh, o.first);
                        o.now->m.store(c.cur);
                        o.then->m.store(c.prev);
                        m_dev.updateBuffer(*m_motionCb, &c, sizeof(c));
                        m_dev.setConstants(0, *m_motionCb);
                        m_dev.draw(o.count, o.mesh ? 0u : o.first);
                    }
                }
                moving = static_cast<uint32_t>(objects.size());
                m_dev.setTexture(0, nullptr, nullptr);
            }
            m_dev.endPass();
            // the depth for FSR
            p.color = m_tDepth.get();
            p.name = "gs upscaler depth";
            m_dev.beginPass(p);
            c.cur[0] = static_cast<float>(m_tView.a);
            c.cur[1] = static_cast<float>(m_tView.b);
            c.cur[2] = kTemporalNear;
            c.cur[3] = kTemporalFar;
            m_dev.setPipeline(*m_motionDepth);
            m_dev.updateBuffer(*m_motionCb, &c, sizeof(c));
            m_dev.setConstants(0, *m_motionCb);
            m_dev.setTexture(0, &depth, m_point.get());
            m_dev.draw(4);
            m_dev.setTexture(0, nullptr, nullptr);
            m_dev.endPass();
            return moving;
        }

        int m_temporalVersion = 0; // 3, 4: on (asked for and available), 0: off
        TemporalScene m_tScene;
        bool m_unjittered = false; // the draw being made covers the screen
        uint32_t m_tFrame = 0;
        TemporalDraws m_tCur, m_tPrev;
        std::vector<int32_t> m_tMatch;
        std::vector<float> m_tObjects;
        struct TemporalVectors
        {
            bool done = false, ok = false;
            gstemporal::Camera cam;
            uint32_t moving = 0;
            double cpuMs = 0.0, gatherMs = 0.0, cameraMs = 0.0, plainMs = 0.0, matchMs = 0.0, drawMs = 0.0;
        } m_tVectors;
        gstemporal::View m_tView;
        double m_tFovY = 0.97; // 70 degrees across at 4:3
        static constexpr float kTemporalNear = 0.1f, kTemporalFar = 10000.0f; // metres: the planes of the depth FSR gets
        std::unique_ptr<rhi::Texture> m_tOut[2], m_tMotion, m_tDepth;
        int m_tPending = -1, m_tShown = -1;           // of m_tOut: the last frame's, the one of the shown buffer
        uint32_t m_tPendingFbp = 0, m_tShownFbp = ~0u; // the buffers they stand for
        std::unique_ptr<rhi::Pipeline> m_motionCamera, m_motionDepth, m_motionObject, m_motionTriangles, m_motionMesh, m_motionLitMesh;
        std::unordered_map<uint64_t, gstemporal::Samples> m_tSamples; // by mesh key, of the meshes on the GPU
        std::unique_ptr<rhi::Buffer> m_motionCb, m_motionVb;
        size_t m_motionVbCapacity = 0;
        uint64_t m_tResets = 0, m_tCount = 0;
        std::chrono::steady_clock::time_point m_tReported{};


        rhi::Texture &readable(Rt &rt)
        {
            if (rt.samples <= 1u)
                return *rt.color;
            const rhi::TextureDesc &cd = rt.color->desc();
            if (!rt.resolved || rt.resolved->desc().width != cd.width || rt.resolved->desc().height != cd.height)
            {
                endPass();
                rt.resolved = m_dev.createTexture({cd.width, cd.height, rhi::Format::RGBA8, rhi::UsageSampled | rhi::UsageRenderTarget,
                                                   "gs target resolved"});
                rt.dirty = true;
            }
            if (rt.dirty)
            {
                endPass();
                m_dev.resolveTexture(*rt.resolved, *rt.color);
                rt.dirty = false;
            }
            return *rt.resolved;
        }

        // a PS2 coordinate (an edge) in target pixels
        static uint32_t px(float v, float scale) { return static_cast<uint32_t>(std::max(0l, std::lround(v * scale))); }

        void dumpTexture(rhi::Texture &t, const std::string &name)
        {
            const uint32_t w = t.desc().width, h = t.desc().height;
            std::vector<uint8_t> px(size_t(w) * h * 4u);
            if (m_dev.readTexture(t, 0, 0, w, h, px.data()))
                writePpm("hw_" + name + ".ppm", px.data(), w, h);
        }

        void endPass()
        {
            if (m_inPass)
                m_dev.endPass();
            m_inPass = false;
            m_passColor = m_passDepth = nullptr;
        }

        // color null + depth: depth only
        void bindPass(rhi::Texture *color, rhi::Texture *depth)
        {
            if (m_inPass && color == m_passColor && depth == m_passDepth)
                return;
            endPass();
            rhi::PassDesc p;
            p.color = color;
            p.depth = depth;
            p.depthOnly = color == nullptr;
            m_dev.beginPass(p);
            m_inPass = true;
            m_passColor = color;
            m_passDepth = depth;
        }

        static void ndcRect(float x, float y, float w, float h, float targetW, float targetH, float out[4])
        {
            out[0] = x / targetW * 2.0f - 1.0f;
            out[1] = 1.0f - y / targetH * 2.0f;
            out[2] = (x + w) / targetW * 2.0f - 1.0f;
            out[3] = 1.0f - (y + h) / targetH * 2.0f;
        }

        // src (uv rect, 0..1) -> dst pixel rect, point or bilinear; opaque: alpha written as 1
        void blit(rhi::Texture &src, std::array<float, 4> uv, rhi::Texture &dst, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  bool linear, bool opaque)
        {
            bindPass(&dst, nullptr);
            QuadConstants q{};
            ndcRect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h),
                    static_cast<float>(dst.desc().width), static_cast<float>(dst.desc().height), q.rect);
            std::memcpy(q.uvRect, uv.data(), sizeof(q.uvRect));
            q.params[1] = opaque ? 1.0f : 0.0f;
            m_dev.setScissor(0, 0, static_cast<int>(dst.desc().width), static_cast<int>(dst.desc().height));
            m_dev.setPipeline(*m_blit);
            m_dev.updateBuffer(*m_quadCb, &q, sizeof(q));
            m_dev.setConstants(0, *m_quadCb);
            m_dev.setTexture(0, &src, linear ? m_linear.get() : m_point.get());
            m_dev.draw(4);
            m_dev.setTexture(0, nullptr, nullptr);
        }

        void drawDroplets(rhi::Texture &src, std::array<float, 4> uv, rhi::Texture &dst, uint32_t w, uint32_t h) // [gta-recomp]
        {
            if (!m_droplets || !w || !h)
                return;
            std::vector<GSHwDroplet> drops;
            {
                std::lock_guard<std::mutex> lock(g_dropletsMutex);
                if (g_droplets.empty())
                    return;
                drops = g_droplets;
            }
            const float fw = static_cast<float>(w), fh = static_cast<float>(h);
            const float aspectInv = fh / std::max(fw, 1.0f);
            const float uSpan = uv[2] - uv[0], vSpan = uv[3] - uv[1];
            m_dropVerts.clear();
            m_dropVerts.reserve(drops.size() * 6u);
            for (const GSHwDroplet &d : drops)
            {
                const float rxNorm = d.ry * aspectInv;
                const float ryNorm = d.ry;
                const float cx = d.x * 2.0f - 1.0f;
                const float cy = 1.0f - d.y * 2.0f;
                const float hx = rxNorm * 2.0f;
                const float hy = ryNorm * 2.0f;
                const float uCenter = uv[0] + d.x * uSpan;
                const float vCenter = uv[1] + d.y * vSpan;
                const float uAmp = rxNorm * uSpan * 0.78f;
                const float vAmp = ryNorm * vSpan * 0.78f;
                auto makeV = [&](float lx, float ly) -> DropVertex {
                    DropVertex v{};
                    v.pos[0] = cx + lx * hx;
                    v.pos[1] = cy - ly * hy;
                    v.local[0] = lx;
                    v.local[1] = ly;
                    v.uvRect[0] = uCenter;
                    v.uvRect[1] = vCenter;
                    v.uvRect[2] = uAmp;
                    v.uvRect[3] = vAmp;
                    v.props[0] = d.alpha;
                    v.props[1] = d.trail;
                    v.props[2] = d.seed;
                    v.props[3] = d.tint;
                    return v;
                };
                const DropVertex tl = makeV(-1.0f, -1.0f);
                const DropVertex tr = makeV(1.0f, -1.0f);
                const DropVertex bl = makeV(-1.0f, 1.0f);
                const DropVertex br = makeV(1.0f, 1.0f);
                m_dropVerts.push_back(tl);
                m_dropVerts.push_back(bl);
                m_dropVerts.push_back(tr);
                m_dropVerts.push_back(tr);
                m_dropVerts.push_back(bl);
                m_dropVerts.push_back(br);
            }
            if (m_dropVerts.empty())
                return;
            const size_t bytes = m_dropVerts.size() * sizeof(DropVertex);
            if (!m_dropVb || m_dropVbCapacity < bytes)
            {
                endPass();
                m_dropVbCapacity = std::max<size_t>(bytes + bytes / 2, 128u << 10);
                m_dropVb = m_dev.createBuffer({m_dropVbCapacity, rhi::BufferUsage::Vertex, true, "gs droplet vertices"});
            }
            if (!m_dropVb)
                return;
            m_dev.updateBuffer(*m_dropVb, m_dropVerts.data(), bytes);
            bindPass(&dst, nullptr);
            QuadConstants q{};
            std::memcpy(q.rect, uv.data(), sizeof(q.rect)); // uvBounds in droplets.hlsl
            q.uvRect[0] = 1.0f / std::max(static_cast<float>(src.desc().width), 1.0f);
            q.uvRect[1] = 1.0f / std::max(static_cast<float>(src.desc().height), 1.0f);
            q.uvRect[2] = fw / fh;
            m_dev.setScissor(0, 0, static_cast<int>(w), static_cast<int>(h));
            m_dev.setPipeline(*m_droplets);
            m_dev.updateBuffer(*m_quadCb, &q, sizeof(q));
            m_dev.setConstants(0, *m_quadCb);
            m_dev.setTexture(0, &src, m_linear.get());
            m_dev.setVertexBuffer(*m_dropVb, 0);
            m_dev.draw(static_cast<uint32_t>(m_dropVerts.size()));
            m_dev.setTexture(0, nullptr, nullptr);
        }

        // solid colour into `color`, or a depth value into `depth` (depth-only), inside a pixel rect
        void fill(rhi::Texture *color, rhi::Texture *depth, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::array<float, 4> rgba,
                  float depthValue)
        {
            if (depth && depth == m_frameHiZDepth)
            {
                m_frameHiZBuilt = false;
                m_frameHiZDepth = nullptr;
            }
            rhi::Texture *target = color ? color : depth;
            bindPass(color, color ? nullptr : depth);
            const int tw = static_cast<int>(target->desc().width), th = static_cast<int>(target->desc().height);
            const int x0 = std::min<int>(static_cast<int>(x), tw), y0 = std::min<int>(static_cast<int>(y), th);
            m_dev.setScissor(x0, y0, std::min<int>(static_cast<int>(w), tw - x0), std::min<int>(static_cast<int>(h), th - y0));
            QuadConstants q{};
            q.rect[0] = -1.0f; q.rect[1] = 1.0f; q.rect[2] = 1.0f; q.rect[3] = -1.0f;
            std::memcpy(q.color, rgba.data(), sizeof(q.color));
            q.params[0] = depthValue;
            m_dev.setPipeline(color ? *m_fillColor : *m_fillDepth);
            m_dev.updateBuffer(*m_quadCb, &q, sizeof(q));
            m_dev.setConstants(0, *m_quadCb);
            m_dev.draw(4);
        }

        std::unique_ptr<rhi::Texture> makeTarget(uint32_t w, uint32_t h, bool depth, Scale s, uint32_t samples = 1)
        {
            rhi::TextureDesc d;
            d.samples = samples;
            d.width = std::max(1u, px(static_cast<float>(w), s.x));
            d.height = std::max(1u, px(static_cast<float>(h), s.y));
            d.format = depth ? rhi::Format::D32F : rhi::Format::RGBA8;
            d.usage = depth ? (m_gpuWorldReady || temporalWanted() ? (rhi::UsageDepth | rhi::UsageSampled) : rhi::UsageDepth)
                            : (rhi::UsageRenderTarget | rhi::UsageSampled);
            d.name = depth ? "gs depth" : "gs target";
            // [gta-recomp] a colour target of this size given back by a drop or a growth (spareTarget), cleared below like
            // a new one: VCS drops its effect buffers every frame (a CLUT uploaded into them), and each re-creation was a
            // new texture of up to 1536x1536 at 3x
            std::unique_ptr<rhi::Texture> t;
            if (!depth && reuseTargets())
                for (auto it = m_spareTargets.begin(); it != m_spareTargets.end(); ++it)
                {
                    const rhi::TextureDesc &sd = (*it)->desc();
                    if (sd.width == d.width && sd.height == d.height && sd.samples == d.samples)
                    {
                        t = std::move(*it);
                        m_spareTargets.erase(it);
                        break;
                    }
                }
            if (!t)
                t = m_dev.createTexture(d);
            endPass();
            rhi::PassDesc p;
            p.name = "gs target clear";
            if (depth)
            {
                p.depth = t.get();
                p.depthOnly = true;
                p.clearDepth = true;
                p.clearDepthValue = 0.0f;
            }
            else
            {
                p.color = t.get();
                p.clearColor = true;
                p.clearRgba[3] = 0.0f;
            }
            m_dev.beginPass(p);
            m_dev.endPass();
            return t;
        }

        // grows the target to at least w x h (PS2 pixels) at scale s, keeping its contents (rescaled when s changed:
        // the native frame follows the window)
        void growRt(Rt &rt, uint32_t w, uint32_t h, Scale s, uint32_t samples)
        {
            if (rt.color && rt.w >= w && rt.h >= h && rt.scale == s && rt.samples == samples)
                return;
            invalidateTargetCache();
            Rt grown;
            grown.w = std::max(rt.w, w);
            grown.h = std::max(rt.h, h);
            grown.scale = s;
            grown.samples = samples;
            grown.color = makeTarget(grown.w, grown.h, false, s, samples);
            grown.dirty = true;
            if (rt.color && rt.scale == s && rt.samples == 1u && samples == 1u)
                m_dev.copyTexture(*grown.color, 0, 0, *rt.color, 0, 0, rt.color->desc().width, rt.color->desc().height);
            else if (rt.color)
            {
                const uint32_t ow = rt.color->desc().width, oh = rt.color->desc().height;
                rhi::Texture &old = readable(rt);
                const bool same = rt.scale == s;
                blit(old, {0.0f, 0.0f, 1.0f, 1.0f}, *grown.color, 0, 0, same ? ow : px(static_cast<float>(rt.w), s.x),
                     same ? oh : px(static_cast<float>(rt.h), s.y), !same, false);
            }
            spareTarget(std::move(rt.color)); // [gta-recomp] its texture for the next target of its size
            rt = std::move(grown);
        }

        Rt &rtFor(uint32_t fbp, uint32_t fbw, uint32_t minH)
        {
            Rt &rt = m_rts[fbp];
            uint32_t w = std::max<uint32_t>(fbw, 1u) * 64u, h = std::max<uint32_t>(minH, 512u);
            const Scale s = scaleFor(fbp, fbw);
            // [gta-recomp] re-made after a drop: at the size it had (the frame grows it there anyway, a copy at each step)
            if (!rt.color && reuseTargets())
                if (auto it = m_droppedSize.find(fbp); it != m_droppedSize.end() && it->second.scale == s)
                {
                    w = std::max(w, it->second.w);
                    h = std::max(h, it->second.h);
                }
            growRt(rt, w, h, s, samplesFor(fbw));
            return rt;
        }

        // [gta-recomp] a colour target no longer used (dropped, outgrown) kept for makeTarget; a few, the oldest let go
        void spareTarget(std::unique_ptr<rhi::Texture> t)
        {
            if (!t || !reuseTargets() || t->desc().format != rhi::Format::RGBA8)
                return;
            m_spareTargets.push_back(std::move(t));
            if (m_spareTargets.size() > 8u)
                m_spareTargets.erase(m_spareTargets.begin());
        }

        // [gta-recomp] a dropped target: its texture kept for reuse, its size remembered for its re-creation
        void dropRt(uint32_t fbp)
        {
            invalidateTargetCache();
            auto it = m_rts.find(fbp);
            if (it == m_rts.end())
                return;
            if (it->second.color)
                m_droppedSize[fbp] = {it->second.w, it->second.h, it->second.scale};
            spareTarget(std::move(it->second.color));
            m_rts.erase(it);
        }

        // grows (recreated, cleared to 0) to at least w x h at scale s; one depth buffer per scale (the picture's
        // targets and the effect buffers may share a Z address at different scales)
        Depth &depthFor(uint32_t zbp, uint32_t w, uint32_t h, Scale s, uint32_t samples)
        {
            const bool frame = m_frameScale.x > 0.0f && s == m_frameScale;
            Depth &d = m_depth[zbp | (frame ? 0x80000000u : 0u) | (samples > 1u ? 0x40000000u : 0u)];
            if (d.tex && d.w >= w && d.h >= h && d.scale == s)
                return d;
            invalidateTargetCache();
            d.w = std::max(d.w, w);
            d.h = std::max(d.h, h);
            d.scale = s;
            d.tex = makeTarget(d.w, d.h, true, s, samples);
            return d;
        }

        void rtUpload(const RtUpload &u)
        {
            Rt &rt = rtFor(u.fbp, u.fbw, u.y + u.h);
            rt.dirty = true;
            // uploaded at 1x, then drawn into the target at its scale
            auto tmp = m_dev.createTexture({u.w, u.h, rhi::Format::RGBA8, rhi::UsageSampled, "gs rt upload"}, u.pixels.data(), u.w * 4u);
            const Scale s = rt.scale;
            const uint32_t x0 = px(static_cast<float>(u.x), s.x), y0 = px(static_cast<float>(u.y), s.y);
            if (tmp)
                blit(*tmp, {0.0f, 0.0f, 1.0f, 1.0f}, *rt.color, x0, y0, px(static_cast<float>(u.x + u.w), s.x) - x0,
                     px(static_cast<float>(u.y + u.h), s.y) - y0, false, false);
        }

        void clear(const ClearCmd &cl)
        {
            Rt &rt = rtFor(cl.s.fbp, cl.s.fbw, cl.s.scy1 + 1u);
            rt.dirty = true;
            const std::array<float, 4> rgba = {(cl.rgba & 0xFF) / 255.0f, ((cl.rgba >> 8) & 0xFF) / 255.0f, ((cl.rgba >> 16) & 0xFF) / 255.0f,
                                               ((cl.rgba >> 24) & 0xFF) / 255.0f};
            const Scale s = rt.scale;
            const uint32_t x0 = px(cl.s.scx0, s.x), y0 = px(cl.s.scy0, s.y);
            fill(rt.color.get(), nullptr, x0, y0, px(cl.s.scx1 + 1.0f, s.x) - x0, px(cl.s.scy1 + 1.0f, s.y) - y0, rgba, 0.0f);
        }

        void depthFill(const DepthFillCmd &f, bool log)
        {
            for (auto &[key, d] : m_depth) // created (cleared) on first use
            {
                if ((key & 0x3FFFFFFFu) != f.zbp || !d.tex)
                    continue;
                const uint32_t y0 = px(static_cast<float>(f.y0), d.scale.y);
                fill(nullptr, d.tex.get(), 0, y0, px(static_cast<float>(f.width), d.scale.x), px(static_cast<float>(f.y1), d.scale.y) - y0,
                     {0, 0, 0, 0}, f.value);
            }
            if (log)
                std::fprintf(stderr, "[draw] depth fill zbp=%u rows %u..%u width %u value %.6f\n", f.zbp, f.y0, f.y1, f.width, f.value);
        }

        // [gta-recomp] The pixel shader variant for a draw's texture read (gs_draw.hlsl SAMPLE_MODE), from the constants the
        // full shader branches on - the same path, so the same pixels; only the path's code, so fewer registers.
        // PS2X_HW_SPECIALISE=0: the full shader for every draw but the Gather ones (as before 2026-10-30)
        static uint8_t drawSampleMode(const DrawConstants &c)
        {
            static const bool specialise = [] {
                const char *e = std::getenv("PS2X_HW_SPECIALISE");
                return !(e && e[0] == '0');
            }();
            const int linear = c.linearIipFgeAte[0];
            if (linear == 3)
                return 5;                   // Gather
            if (!specialise || linear == 4) // PS2X_HW_GATHER=verify needs the full shader
                return 0;
            if (linear == 5)
                return 7;                   // procedural stochastic hardware sampler
            if (c.tmeTfxTccFst[0] != 1)
                return 1;                   // no texture
            if (c.atstArefAfailRt[3] == 2)
                return 6;                   // a render target 1:1 at full resolution
            if (c.atstArefAfailRt[3] == 3)
                return 0;                   // [gta-recomp] a filtered copy (sampleRtFiltered): the full shader has it
            if (linear == 2)
                return 4;                   // the hardware sampler
            return linear == 0 ? 2 : 3;     // nearest / the GS's bilinear by four loads
        }

        // [gta-recomp] Does the GS pixel shader write the depth (SV_Depth)? A shader depth turns early depth rejection off:
        // every hidden pixel of the city's overdraw shaded and textured (on the laptop's HD 520 ~1.8 of ~10.7 ms of the
        // frame, PERFORMANCE.md 26). D3D / Vulkan take the 0..1 depth as given, so the rasterised value is the shader's
        // (the explicit write was GL's: its NDC lost the precision). PS2X_HW_SHADER_DEPTH=1 forces it; unset: off with
        // every backend. [gta-recomp] D3D11 too since 2026-11-04 (issue 4): on AMD (RX 6600, a Radeon iGPU) fire and
        // explosions - recorded sprites, depth tested against the native world - were hidden by everything but the
        // sky, as if their exported depth lost to any written one; NVIDIA and WARP drew them. The rasterised depth is
        // the plain path every driver takes, and better defined where the hardware clips a native triangle (its
        // noperspective depth attribute at the new vertices is the driver's choice)
        bool shaderDepth() const
        {
            static const int forced = [] {
                const char *e = std::getenv("PS2X_HW_SHADER_DEPTH");
                return e && *e ? (*e == '0' ? 0 : 1) : -1;
            }();
            return forced == 1;
        }

        static uint64_t drawPipelineKey(const GsBlend &b, uint8_t mask, bool depthTest, uint32_t ztst, bool zwrite,
                                        uint8_t mode, uint8_t sample, bool bindlessWorld, bool &outDual)
        {
            outDual = usesSrc1(b);
            return (b.enable ? 1ull : 0ull) | (uint64_t(static_cast<uint8_t>(b.src) & 0xFu) << 1) |
                   (uint64_t(static_cast<uint8_t>(b.dst) & 0xFu) << 5) | (uint64_t(static_cast<uint8_t>(b.op) & 7u) << 9) |
                   (uint64_t(mask & 0xFu) << 12) | ((depthTest ? 1ull : 0ull) << 16) | (uint64_t(ztst & 3u) << 17) |
                   ((zwrite ? 1ull : 0ull) << 19) | (uint64_t(mode & 7u) << 20) | ((outDual ? 1ull : 0ull) << 23) |
                   (uint64_t(sample & 7u) << 24) | ((bindlessWorld ? 1ull : 0ull) << 27) |
                   ((b.cInAlpha ? 1ull : 0ull) << 28) | (uint64_t(static_cast<uint8_t>(b.srcAlpha) & 0xFu) << 29) |
                   (uint64_t(static_cast<uint8_t>(b.dstAlpha) & 0xFu) << 33);
        }

        rhi::Pipeline &drawPipeline(const GsBlend &b, uint8_t mask, bool depthTest, uint32_t ztst, bool zwrite, uint8_t mode,
                                    uint8_t sample = 0, bool bindlessWorld = false)
        {
            bool dual = false;
            const uint64_t key = drawPipelineKey(b, mask, depthTest, ztst, zwrite, mode, sample, bindlessWorld, dual);
            PipeSlot &ps = m_pipeCache[(key ^ (key >> 12) ^ (key >> 28)) & 255u];
            if (execCache() && ps.valid && ps.key == key)
                return *ps.pipe;
            std::unique_ptr<rhi::Pipeline> &p = m_drawPipelines[key];
            if (!p)
            {
                const render::GsShaders &sh = render::gsShaders(m_dev.backend()); // [gta-recomp] the device's backend (DXBC / SPIR-V)
                rhi::PipelineDesc d;
                const uint32_t dualIdx = b.cInAlpha ? 2u : (dual ? 1u : 0u);
                // [gta-recomp] the pixel shader built for the draw's texture read (drawSampleMode)
                // [gta-recomp] ... and without the depth output where the rasterised depth does (shaderDepth)
                d.pixel = (shaderDepth() ? sh.drawPS : sh.drawPSNoDepth)[sample < render::GsShaders::kSampleModes ? sample : 0][dualIdx];
                if (mode == 4 || mode == 5)
                {
                    // [gta-recomp] native VCS lit model (GSNativeDraw::VcsLit): skinned on the CPU, lit / transformed here;
                    // mode 5 instanced (the distant proxies: per-instance matrices and lights, gs_draw.hlsl vs_lit_inst)
                    d.vertex = mode == 5 ? sh.litInstVS : sh.litVS;
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, 0},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12},
                        {"NORMAL", 0, rhi::VertexFormat::Float3, 24},
                    };
                    d.stride = 48;
                    d.topology = rhi::Topology::TriangleStrip;
                    d.depthClip = false;
                }
                else if (mode == 6)
                {
                    d.vertex = sh.skinnedVS;
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, 0},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12},
                        {"NORMAL", 0, rhi::VertexFormat::Float3, 24},
                        {"TEXCOORD", 1, rhi::VertexFormat::Float4, 36},
                        {"TEXCOORD", 2, rhi::VertexFormat::UInt1, 52},
                    };
                    d.stride = 56;
                    d.topology = rhi::Topology::TriangleStrip;
                    d.depthClip = false;
                }
                else if (bindlessWorld)
                {
                    // [gta-recomp] M2 GPU-driven WorldArena bindless pipeline (Set 1 textures/samplers + CHUNK_ID stream)
                    d.vertex = sh.worldArenaVS;
                    d.pixel = sh.worldArenaPS[sample < render::GsShaders::kSampleModes ? sample : 0][dualIdx][shaderDepth() ? 1 : 0];
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, 0, 0, false},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12, 0, false},
                        {"COLOR", 0, rhi::VertexFormat::UInt1, 24, 0, false},
                        {"CHUNK_ID", 0, rhi::VertexFormat::UInt1, 0, 1, true},
                    };
                    d.stride = 32;
                    d.instanceStride = 4;
                    d.topology = rhi::Topology::Triangles;
                    d.depthClip = false;
                    d.bindless = true;
                }
                else if (mode == 3)
                {
                    // [gta-recomp] native VCS world draw (GSNativeDraw::VcsWorld): 32-byte vertices, transformed on the GPU
                    d.vertex = sh.worldVS;
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, 0},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12},
                        {"COLOR", 0, rhi::VertexFormat::UInt1, 24},
                    };
                    d.stride = 32;
                    d.topology = rhi::Topology::TriangleStrip;
                    d.depthClip = false; // the PS2 clip planes come as clip distances
                }
                else
                {
                    d.vertex = sh.drawVS;
                    d.attributes = {
                        {"POSITION", 0, rhi::VertexFormat::Float3, static_cast<uint32_t>(offsetof(HwVertex, x))},
                        {"TEXCOORD", 0, rhi::VertexFormat::Float3, static_cast<uint32_t>(offsetof(HwVertex, s))},
                        {"COLOR", 0, rhi::VertexFormat::UByte4Norm, static_cast<uint32_t>(offsetof(HwVertex, r))},
                        {"TEXCOORD", 1, rhi::VertexFormat::Float1, static_cast<uint32_t>(offsetof(HwVertex, fog))},
                    };
                    d.stride = sizeof(HwVertex);
                    d.topology = mode == 1 ? rhi::Topology::Lines : mode == 2 ? rhi::Topology::Points : rhi::Topology::Triangles;
                }
                d.blend.enable = b.enable;
                d.blend.srcColor = b.src;
                d.blend.dstColor = b.dst;
                d.blend.colorOp = b.op;
                d.blend.srcAlpha = b.srcAlpha;
                d.blend.dstAlpha = b.dstAlpha;
                d.blend.writeMask = mask;
                d.depth.test = depthTest;
                d.depth.write = depthTest && zwrite;
                d.depth.func = ztst == 1 ? rhi::Compare::Always : ztst == 2 ? rhi::Compare::GreaterEqual : rhi::Compare::Greater;
                d.name = "gs draw";
                const auto made = ps2x::hostNow();
                p = m_dev.createPipeline(d);
                // [gta-recomp] PS2X_HW_LOG_PIPELINES=1: each draw pipeline as it is made, with the time it took (a first
                // use mid-game is a main-thread stall)
                static const bool logPipelines = std::getenv("PS2X_HW_LOG_PIPELINES") != nullptr;
                if (logPipelines)
                    std::fprintf(stderr, "[gs-hw] pipeline %016llx (sample %u, mode %u) made in %.2f ms, %zu so far\n",
                                 static_cast<unsigned long long>(key), sample, mode,
                                 std::chrono::duration<double, std::milli>(ps2x::hostNow() - made).count(),
                                 m_drawPipelines.size());
            }
            ps = {key, p.get(), true};
            return *p;
        }

        // [gta-recomp] Native HUD layer (gsHwSetHudLayer): per frame buffer, the HUD primitives of the latest frame drawn
        // into it, drawn over the displayed picture at its output size (composeDisplay). Any other drawing into the
        // buffer is the next frame's scene: the layer is stale, and the next HUD draw starts it afresh.
        struct HudLayer
        {
            std::vector<HwVertex> vertices;
            std::vector<DrawCmd> draws;
            bool stale = false;  // the buffer has new drawing: this HUD is gone
            bool closed = false; // copied out as a finished frame: still shown from the copy, the next HUD replaces it
        };
        struct LayerTarget // where draw() puts a HUD layer draw, or a native post-effect pass (see nativePost)
        {
            rhi::Texture *color = nullptr, *depth = nullptr; // null color: the draw's own render target
            float scaleX = 1.0f, scaleY = 1.0f; // target pixels per PS2 pixel
            int originX = 0, originY = 0;       // the PS2 pixel at the target's top-left (vertices come shifted by it)
            float scissorScaleX = 1.0f;         // the draw's scissor x in target units (a widened native buffer)
            float squeezePivot = 0.0f, squeeze = 1.0f; // a HUD layer draw's widescreen squeeze (DrawCmd::hudSqueeze)
            bool opaque = true;                 // alpha not written (the shown picture)
            rhi::Texture *texture = nullptr;    // read instead of the draw's texture, as a plain texture
            rhi::Texture *rtTexture = nullptr;  // read instead of render target s.rtFbp, as it (same scale): blurHistoryPick
            rhi::Buffer *vertices = nullptr;    // null: the HUD layer's
        };

        // A HUD draw into its layer. Textured quads (two triangles over one rectangle of a clamped texture) sample only
        // the texels inside their own rectangle (REGION_CLAMP): the HUD's fonts and icons are atlases with cells side by
        // side, and drawn larger than the PS2's 640x448 the pixels along a quad's edge sample within half a texel of
        // the cell border, where bilinear filtering pulls in the next cell's outline (lines under the clock's digits,
        // beside its colon). At 640x448 the PS2's samples stay further inside.
        // VCS_TRACE_RADAR: what the layer really draws of the radar's exact primitives (tools/radar_check.py): corners off the
        // whole pixels, and corners that are no longer where the game's packet put them (none may be)
        static void traceExact(const HudLayer &layer, size_t start, const HwVertex *from, uint32_t count)
        {
            static const bool on = std::getenv("VCS_TRACE_RADAR") != nullptr;
            if (!on)
                return;
            static uint64_t draws = 0, between = 0, moved = 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                const HwVertex &v = layer.vertices[start + i];
                const float x = v.x + 0.5f, y = v.y + 0.5f; // (the 2D pass's half pixel)
                between += x != std::floor(x) || y != std::floor(y);
                moved += v.x != from[i].x || v.y != from[i].y;
            }
            if (++draws % 500u == 0u)
                std::fprintf(stderr, "[radar] layer: %llu draws, %llu corners between pixels, %llu moved\n", (unsigned long long)draws,
                             (unsigned long long)between, (unsigned long long)moved);
        }

        void appendHudDraw(HudLayer &layer, const Frame &f, const DrawCmd &d)
        {
            const HwVertex *v = f.vertices.data() + d.first;
            const bool clampable = d.s.tme && !d.s.texIsRt && d.s.mode == 0 && d.s.wms == 1u && d.s.wmt == 1u && d.s.tw && d.s.th;
            auto add = [&](const HwState &s, const HwVertex *from, uint32_t count) {
                const size_t start = layer.vertices.size();
                layer.vertices.insert(layer.vertices.end(), from, from + count);
                const uint32_t kept = d.exact ? count : snapToPixels(layer.vertices, start, s.mode);
                layer.vertices.resize(start + kept);
                if (!kept)
                    return;
                if (d.exact && s.tme)
                    traceExact(layer, start, from, kept);
                const float squeeze = f.shown != 0 ? d.hudSqueeze : 1.0f; // [gta-recomp] a frame shown at 4:3: none
                if (squeeze != 1.0f)
                {
                    // widescreen: squeezed after the snap, so the pieces keep the 4:3 picture's pixel edges (the
                    // radar's mask and scissor meet), in the GS pixel-centre coordinates the scissor uses too (draw)
                    const float o = pixelCentreOffset();
                    for (size_t k = start; k < layer.vertices.size(); ++k)
                        layer.vertices[k].x = d.hudPivot + (layer.vertices[k].x + o - d.hudPivot) * squeeze - o;
                }
                const DrawCmd &last = layer.draws.empty() ? d : layer.draws.back();
                if (!layer.draws.empty() && std::memcmp(&last.s, &s, sizeof(HwState)) == 0 && last.hudPivot == d.hudPivot &&
                    last.hudSqueeze == squeeze && last.first + last.count == start)
                    layer.draws.back().count += kept;
                else
                    layer.draws.push_back({s, static_cast<uint32_t>(start), kept, d.source, d.hudPivot, squeeze});
            };
            if (!clampable)
            {
                add(d.s, v, d.count);
                return;
            }
            const float su = d.s.fst ? 1.0f : static_cast<float>(d.s.tw), sv = d.s.fst ? 1.0f : static_cast<float>(d.s.th);
            uint32_t i = 0;
            for (; i + 6u <= d.count; i += 6u)
            {
                // a quad: both triangles cover the same position and texel rectangle, no perspective
                float b[2][8];
                bool ok = true;
                for (int tri = 0; tri < 2 && ok; ++tri)
                {
                    float *r = b[tri];
                    r[0] = r[2] = r[4] = r[6] = 1e30f;
                    r[1] = r[3] = r[5] = r[7] = -1e30f;
                    for (int k = 0; k < 3; ++k)
                    {
                        const HwVertex &p = v[i + tri * 3 + k];
                        if (!d.s.fst && p.q != 1.0f)
                            ok = false;
                        const float vals[4] = {p.x, p.y, p.s * su, p.t * sv};
                        for (int c = 0; c < 4; ++c)
                        {
                            r[2 * c] = std::min(r[2 * c], vals[c]);
                            r[2 * c + 1] = std::max(r[2 * c + 1], vals[c]);
                        }
                    }
                }
                if (ok)
                    for (int c = 0; c < 8; ++c)
                        ok = ok && b[0][c] == b[1][c];
                if (!ok)
                {
                    add(d.s, v + i, 6u);
                    continue;
                }
                // texels whose centres lie inside the rectangle
                auto range = [](float lo, float hi, uint16_t size, uint16_t &mn, uint16_t &mx) {
                    int a = static_cast<int>(std::ceil(lo - 0.5f)), z = static_cast<int>(std::floor(hi - 0.5f));
                    if (a > z)
                        a = z = static_cast<int>(std::floor((lo + hi) * 0.5f));
                    mn = static_cast<uint16_t>(std::clamp(a, 0, size - 1));
                    mx = static_cast<uint16_t>(std::clamp(z, 0, size - 1));
                };
                HwState s = d.s;
                s.wms = s.wmt = 2u; // REGION_CLAMP
                range(b[0][4], b[0][5], s.tw, s.minu, s.maxu);
                range(b[0][6], b[0][7], s.th, s.minv, s.maxv);
                add(s, v + i, 6u);
            }
            if (i < d.count)
                add(d.s, v + i, d.count - i);
        }

        // The PS2 at 640x448 covers whole pixels: pixel X is drawn when its centre X + 0.5 is inside. Drawn larger, the
        // fraction of a pixel between an edge and the next pixel boundary gets pixels of its own, and the HUD's pieces
        // stop lining up: the radar map is scissored from pixel 27, the mask that hides its corners starts at x 27.4,
        // and at 1080p the map showed in a line of pixels between them. So the layer's vertices move to the pixel
        // boundaries the PS2's coverage gives (x' = ceil(x - 0.5)), each triangle's other values (STQ, colour, Z, fog)
        // re-evaluated there from the original triangle, so a covered pixel samples what it sampled before. Triangles
        // that cover nothing then are dropped. Returns the vertices kept from `start` on.
        static uint32_t snapToPixels(std::vector<HwVertex> &vs, size_t start, uint8_t mode)
        {
            // the first pixel an edge at x covers is ceil(x) on the GS (its pixels sample at integer positions); the
            // boundary of that pixel's area, in drawing coordinates, is half a pixel before it (pixelCentreOffset)
            const float o = pixelCentreOffset();
            auto snap = [o](float x) { return std::ceil(x - 0.5f + o) - o; };
            const uint32_t count = static_cast<uint32_t>(vs.size() - start);
            if (mode != 0 || count % 3u != 0u)
            {
                for (size_t i = start; i < vs.size(); ++i)
                {
                    vs[i].x = snap(vs[i].x);
                    vs[i].y = snap(vs[i].y);
                }
                return count;
            }
            size_t out = start;
            for (size_t i = start; i + 3 <= vs.size(); i += 3)
            {
                const HwVertex t[3] = {vs[i], vs[i + 1], vs[i + 2]};
                const double area = (double(t[1].x) - t[0].x) * (double(t[2].y) - t[0].y) - (double(t[2].x) - t[0].x) * (double(t[1].y) - t[0].y);
                float sx[3], sy[3];
                for (int k = 0; k < 3; ++k)
                {
                    sx[k] = snap(t[k].x);
                    sy[k] = snap(t[k].y);
                }
                const double snappedArea = (double(sx[1]) - sx[0]) * (double(sy[2]) - sy[0]) - (double(sx[2]) - sx[0]) * (double(sy[1]) - sy[0]);
                if (std::fabs(area) < 1e-6 || snappedArea == 0.0)
                    continue; // covers no pixel
                for (int k = 0; k < 3; ++k)
                {
                    // barycentric coordinates of the snapped position in the original triangle
                    const double px = sx[k] - t[0].x, py = sy[k] - t[0].y;
                    const double l1 = (px * (double(t[2].y) - t[0].y) - py * (double(t[2].x) - t[0].x)) / area;
                    const double l2 = (py * (double(t[1].x) - t[0].x) - px * (double(t[1].y) - t[0].y)) / area;
                    const double l0 = 1.0 - l1 - l2;
                    auto lerp3 = [&](float a, float b, float c) { return static_cast<float>(l0 * a + l1 * b + l2 * c); };
                    auto lerpByte = [&](uint8_t a, uint8_t b, uint8_t c) {
                        return static_cast<uint8_t>(std::clamp(std::lround(l0 * a + l1 * b + l2 * c), 0l, 255l));
                    };
                    HwVertex v = t[k];
                    v.x = sx[k];
                    v.y = sy[k];
                    v.z = std::clamp(lerp3(t[0].z, t[1].z, t[2].z), 0.0f, 1.0f);
                    v.s = lerp3(t[0].s, t[1].s, t[2].s);
                    v.t = lerp3(t[0].t, t[1].t, t[2].t);
                    v.q = lerp3(t[0].q, t[1].q, t[2].q);
                    v.r = lerpByte(t[0].r, t[1].r, t[2].r);
                    v.g = lerpByte(t[0].g, t[1].g, t[2].g);
                    v.b = lerpByte(t[0].b, t[1].b, t[2].b);
                    v.a = lerpByte(t[0].a, t[1].a, t[2].a);
                    v.fog = std::clamp(lerp3(t[0].fog, t[1].fog, t[2].fog), 0.0f, 1.0f);
                    vs[out + k] = v;
                }
                out += 3;
            }
            return static_cast<uint32_t>(out - start);
        }

        static float pixelCentreOffset() { return gsPixelCentreOffset(); }

        // ---- [gta-recomp] Native post effects (docs/NATIVE_RENDERER.md "Post effects") ----------------------------
        // VCS's bloom and trails are chains of draws through effect buffers inside VRAM (bloom: 256x256 at FBP 420 /
        // 452, trails: 512x512 at FBP 384; game-internals.md 6g). Recognised here, they run against buffers of our own
        // instead, with the same draws, shaders and blend states - so at 4:3 the result is the emulation's - and the
        // buffers widened by the display's widening w: positions in a buffer scale by w, texture coordinates into it
        // become u + (w - 1) * s * x (s: buffer texels per target unit at 4:3), so the bloom's +-1 texel taps and the
        // trails' warp offsets (in texels) cover the same distance on screen as at 4:3 instead of w times more.
        // PS2X_HW_POSTFX=0: the draws run as recorded; else the letters of those to run natively: b bloom, t trails,
        // c frame copies / motion blur (default all).
        static unsigned postNative() // bit 0 bloom, bit 1 trails, bit 2 frame copies
        {
            static const unsigned on = [] {
                const char *e = std::getenv("PS2X_HW_POSTFX");
                if (!e || !e[0])
                    return 7u;
                if (e[0] == '0')
                    return 0u;
                unsigned m = 0;
                for (const char *p = e; *p; ++p)
                    m |= *p == 'b' ? 1u : *p == 't' ? 2u : *p == 'c' ? 4u : 0u;
                return m;
            }();
            return on;
        }

        static bool blendIs(const HwState &s, unsigned a, unsigned b, unsigned c, unsigned d)
        {
            return s.abe && s.ba == a && s.bb == b && s.bc == c && s.bd == d;
        }

        const DrawCmd *drawAt(const Frame &f, size_t k) const
        {
            return k < f.cmds.size() && f.cmds[k].type == CmdType::Draw ? &f.draws[f.cmds[k].index] : nullptr;
        }

        struct PostItem
        {
            const DrawCmd *d;
            HwState s;              // the draw's state, texture size adjusted for a native buffer it reads
            uint32_t first;         // into m_postVerts
            rhi::Texture *target;   // a native buffer, or null: the draw's own render target
            rhi::Texture *texture;  // a native buffer read instead of the draw's texture, or null
        };

        // Adds a draw to the pass list: its vertices copied into m_postVerts, positions widened when it draws into a
        // native buffer, texture coordinates remapped when it reads one (texWBase: that buffer's width at 4:3).
        void postAdd(std::vector<PostItem> &items, const Frame &f, const DrawCmd *d, rhi::Texture *target, rhi::Texture *texture,
                     float w, float texWBase)
        {
            PostItem it{d, d->s, static_cast<uint32_t>(m_postVerts.size()), target, texture};
            const float targetUnits = static_cast<float>(d->s.fbw) * 64.0f; // target width at 4:3
            const float slope = texture ? texWBase / targetUnits : 0.0f;
            const float su = d->s.fst ? 1.0f : static_cast<float>(d->s.tw);
            if (texture)
            {
                it.s.tw = static_cast<uint16_t>(texture->desc().width);
                it.s.th = static_cast<uint16_t>(texture->desc().height);
            }
            for (uint32_t i = 0; i < d->count; ++i)
            {
                HwVertex v = f.vertices[d->first + i];
                if (texture)
                {
                    const float u = v.s / v.q * su + (w - 1.0f) * slope * v.x; // texels
                    v.s = d->s.fst ? u : u / static_cast<float>(it.s.tw) * v.q;
                    if (!d->s.fst)
                        v.t = v.t / v.q * static_cast<float>(d->s.th) / static_cast<float>(it.s.th) * v.q;
                }
                if (target)
                    v.x *= w;
                m_postVerts.push_back(v);
            }
            items.push_back(it);
        }

        rhi::Texture *postBuffer(std::unique_ptr<rhi::Texture> &t, uint32_t w, uint32_t h, const char *name)
        {
            if (!t || t->desc().width != w || t->desc().height != h)
            {
                endPass();
                t = m_dev.createTexture({w, h, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, name});
            }
            return t.get();
        }

        void postRun(const std::vector<PostItem> &items, float w, bool log, const char *what)
        {
            const size_t bytes = m_postVerts.size() * sizeof(HwVertex);
            if (!m_postVb || m_postVbCapacity < bytes)
            {
                m_postVbCapacity = std::max<size_t>(bytes + bytes / 2, 64u << 10);
                m_postVb = m_dev.createBuffer({m_postVbCapacity, rhi::BufferUsage::Vertex, true, "gs post vertices"});
            }
            if (!m_postVb)
                return;
            m_dev.updateBuffer(*m_postVb, m_postVerts.data(), bytes);
            m_dev.pushMarker(what);
            for (const PostItem &it : items)
            {
                hudSceneDraw(it.d->s.fbp);
                LayerTarget t;
                t.color = it.target;
                t.scissorScaleX = it.target ? w : 1.0f;
                t.opaque = false;
                t.texture = it.texture;
                t.vertices = m_postVb.get();
                draw(it.s, it.first, it.d->count, nullptr, &t);
            }
            m_dev.popMarker();
            if (log)
                std::fprintf(stderr, "[draw] native %s: %zu draws, widening %.3f\n", what, items.size(), w);
        }

        // what the recorded chain leaves in the effect buffers (VRAM) for later readers: the native buffer, squeezed
        void postWriteBack(rhi::Texture *native, uint32_t fbp, uint32_t fbw, uint32_t w, uint32_t h)
        {
            Rt &rt = rtFor(fbp, fbw, h);
            rt.dirty = true;
            blit(*native, {0.0f, 0.0f, 1.0f, 1.0f}, *rt.color, 0, 0, px(static_cast<float>(w), rt.scale.x), px(static_cast<float>(h), rt.scale.y),
                 false, false);
        }

        size_t nativePost(const Frame &f, size_t ci, bool log)
        {
            const unsigned on = postNative();
            if (on & 1u)
                if (const size_t n = nativeBloom(f, ci, log))
                    return n;
            if (on & 2u)
                if (const size_t n = nativeTrails(f, ci, log))
                    return n;
            return (on & 4u) ? nativeFrameCopy(f, ci, log) : 0u;
        }

        // [gta-recomp] The motion blur ("light trails", game-internals.md 6g) blends the previous shown picture into the
        // new one at FIX 16, once per frame: on the PS2 a ghost one frame - 33 ms - behind. Above 30 fps the same blend
        // per frame put the ghost a few ms behind, inside the object's own edge, and the trails were gone (144 fps: ~5x
        // shorter). The history keeps the finished pictures (each a copy of the frame target taken where the game copies
        // it into the shown buffer) with the time their frame was built; the blend reads the one nearest to a PS2 frame
        // before its own frame instead of the last one. Each kept picture holds its own blend, so the trail is the PS2's
        // at any frame rate: 12.5% at 33 ms, 1.6% at 66 ms. At 30 fps the nearest is the last picture: the shown buffer
        // is read as before. PS2X_HW_BLUR_HISTORY=0: the last picture at any frame rate (before 2026-11-13).
        static bool blurHistoryOn()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_BLUR_HISTORY");
                return !(e && e[0] == '0');
            }();
            return on;
        }
        static constexpr int64_t kPs2FrameNs = 33366667; // NTSC: two fields of 59.94 Hz

        struct BlurPicture
        {
            std::unique_ptr<rhi::Texture> tex;
            int64_t ns = 0; // when the frame that finished this picture was built; 0: free
            Scale scale;
        };

        // the frame target's finished picture (frame `src`, built at m_blurLastNs) kept, at the copy into the shown buffer
        void blurHistoryKeep(const Frame &f, Rt &src, uint32_t srcFbp, uint32_t shownFbp)
        {
            if (!blurHistoryOn() || f.builtNs <= 0)
                return;
            const int64_t pictureNs = m_blurLastNs;
            if (srcFbp != m_blurSrcFbp || shownFbp != m_blurShownFbp)
                for (BlurPicture &p : m_blurHistory) // another pair of buffers: start over
                    p.ns = 0;
            m_blurSrcFbp = srcFbp, m_blurShownFbp = shownFbp, m_blurLastNs = f.builtNs, m_blurShownNs = pictureNs;
            if (pictureNs <= 0)
                return;
            // the slot to fill: a free one, else the oldest. A picture more than a PS2 frame and a quarter older than this
            // one is never the nearest again (the next blends want a PS2 frame before frames newer than this): free
            BlurPicture *slot = nullptr;
            for (BlurPicture &p : m_blurHistory)
            {
                if (p.ns && pictureNs - p.ns > kPs2FrameNs + kPs2FrameNs / 4)
                    p.ns = 0;
                if (!slot || (slot->ns && (!p.ns || p.ns < slot->ns)))
                    slot = &p;
            }
            if (!slot || (slot->ns && m_blurHistory.size() < 24u)) // grows with the frame rate (144 fps: 6-7 in use)
                slot = &m_blurHistory.emplace_back();
            rhi::Texture &from = readable(src);
            const rhi::TextureDesc &d = from.desc();
            if (!slot->tex || slot->tex->desc().width != d.width || slot->tex->desc().height != d.height)
            {
                endPass();
                slot->tex = m_dev.createTexture({d.width, d.height, rhi::Format::RGBA8, rhi::UsageSampled, "gs blur history"});
                if (!slot->tex)
                {
                    slot->ns = 0;
                    return;
                }
            }
            endPass();
            m_dev.copyTexture(*slot->tex, 0, 0, from, 0, 0, d.width, d.height);
            slot->ns = pictureNs;
            slot->scale = src.scale;
        }

        // the kept picture for the blend of frame f reading the shown buffer: the one finished nearest to a PS2 frame
        // before f; null when that is the newest (the shown buffer holds it) or none fits
        rhi::Texture *blurHistoryPick(const Frame &f, const HwState &s, const Rt &shown)
        {
            if (!blurHistoryOn() || f.builtNs <= 0 || s.rtFbp != m_blurShownFbp || s.fbp != m_blurSrcFbp)
                return nullptr;
            const int64_t want = f.builtNs - kPs2FrameNs;
            const BlurPicture *best = nullptr;
            for (const BlurPicture &p : m_blurHistory)
                if (p.ns && p.tex && p.scale == shown.scale && p.ns < m_blurShownNs &&
                    (!best || std::llabs(p.ns - want) < std::llabs(best->ns - want)))
                    best = &p;
            // the shown buffer holds the picture finished at m_blurShownNs: read it (as before) unless an older one is nearer
            // At 30 fps and a little above (the shown picture 3/4 of a PS2 frame old or more) it is read as before; at a
            // 30 fps cap only a frame that comes early after a hitch (~1%) reads an older picture
            m_blurAgeNs = m_blurShownNs > 0 ? f.builtNs - m_blurShownNs : 0;
            if (!best || m_blurShownNs <= 0 || m_blurAgeNs >= kPs2FrameNs * 3 / 4 ||
                std::llabs(m_blurShownNs - want) <= std::llabs(best->ns - want))
                return nullptr;
            m_blurAgeNs = f.builtNs - best->ns;
            return best->tex.get();
        }

        // every 10 s: the blends, how many read the history, the ghost's mean age (the PS2: 33 ms)
        void blurHistoryStats(bool fromHistory)
        {
            ++m_blurBlends;
            m_blurFromHistory += fromHistory ? 1u : 0u;
            m_blurAgeSumMs += m_blurAgeNs / 1e6;
            const int64_t now = steadyNs();
            if (!m_blurStatsNs)
                m_blurStatsNs = now;
            if (now - m_blurStatsNs < 10'000'000'000ll)
                return;
            std::fprintf(stderr, "[gs-hw] motion blur: %llu blends, %llu from the history (%zu pictures kept), ghost %.1f ms behind\n",
                         (unsigned long long)m_blurBlends, (unsigned long long)m_blurFromHistory, m_blurHistory.size(),
                         m_blurAgeSumMs / static_cast<double>(m_blurBlends));
            m_blurBlends = m_blurFromHistory = 0;
            m_blurAgeSumMs = 0.0;
            m_blurStatsNs = now;
        }

        // Frame copy / motion blur: a full-screen 1:1 read of another 640-wide target, u = x + 0.5 (on the GS an exact
        // copy), which the game draws as 40 strips. A plain copy (the shown buffer) becomes a texture copy; a blended
        // one (motion blur: the previous picture at FIX 16, colour 127/128) one full-screen quad with the draw's state.
        size_t nativeFrameCopy(const Frame &f, size_t ci, bool log)
        {
            const DrawCmd *d = drawAt(f, ci);
            if (!d || d->count < 3u)
                return 0;
            const HwState &s = d->s;
            if (!s.tme || !s.texIsRt || s.rtFull != 1u || !s.fst || s.fbw != 10u || s.rtFbp == s.fbp || s.rtOx || s.rtOy || s.fbmsk ||
                s.mode != 0u || s.scx0 != 0u || s.scy0 != 0u || s.scx1 < 639u || s.scy1 < 447u)
                return 0;
            auto src = m_rts.find(s.rtFbp);
            if (src == m_rts.end() || !src->second.color)
                return 0;
            // the whole screen, texel = position + 0.5
            const HwVertex *v = f.vertices.data() + d->first;
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            bool mapped = true;
            for (uint32_t i = 0; i < d->count && mapped; ++i)
            {
                x0 = std::min(x0, v[i].x), x1 = std::max(x1, v[i].x), y0 = std::min(y0, v[i].y), y1 = std::max(y1, v[i].y);
                mapped = std::fabs(v[i].s - v[i].x - 0.5f) < 0.01f && std::fabs(v[i].t - v[i].y - 0.5f) < 0.01f &&
                         std::memcmp(&v[i].r, &v[0].r, 4) == 0;
            }
            if (!mapped || x0 > 0.0f || y0 > 0.0f || x1 < 640.0f || y1 < 448.0f)
                return 0;
            const bool decal = s.tfx == 1u && s.tcc;
            const bool plain = !s.abe && !s.ate && !s.fge && decal && (!s.zte || (s.ztst == 1u && s.zmsk));
            Rt &dst = rtFor(s.fbp, s.fbw, s.scy1 + 1u);
            hudOnDraw(s);
            if (plain)
            {
                blurHistoryKeep(f, src->second, s.rtFbp, s.fbp); // [gta-recomp] the finished picture, for the motion blur
                temporalCopied(s.rtFbp, s.fbp);
            }
            if (plain && dst.scale == src->second.scale && dst.samples == 1u) // a multisampled copy is drawn (below)
            {
                rhi::Texture &from = readable(src->second);
                endPass();
                const uint32_t w = std::min(px(640.0f, dst.scale.x), std::min(dst.color->desc().width, from.desc().width));
                const uint32_t h = std::min(px(448.0f, dst.scale.y), std::min(dst.color->desc().height, from.desc().height));
                m_dev.copyTexture(*dst.color, 0, 0, from, 0, 0, w, h);
                dst.dirty = true;
                if (log)
                    std::fprintf(stderr, "[draw] native frame copy %u -> %u\n", s.rtFbp, s.fbp);
                return 1;
            }
            // one quad over the screen with the draw's own state and colour
            m_postVerts.clear();
            const float xs[6] = {0, 640, 0, 640, 640, 0}, ys[6] = {0, 0, 448, 0, 448, 448};
            for (int i = 0; i < 6; ++i)
            {
                HwVertex q = v[0];
                q.x = xs[i], q.y = ys[i], q.s = xs[i] + 0.5f, q.t = ys[i] + 0.5f, q.q = 1.0f;
                m_postVerts.push_back(q);
            }
            const size_t bytes = m_postVerts.size() * sizeof(HwVertex);
            if (!m_postVb || m_postVbCapacity < bytes)
            {
                m_postVbCapacity = std::max<size_t>(bytes + bytes / 2, 64u << 10);
                m_postVb = m_dev.createBuffer({m_postVbCapacity, rhi::BufferUsage::Vertex, true, "gs post vertices"});
            }
            if (!m_postVb)
                return 0;
            m_dev.updateBuffer(*m_postVb, m_postVerts.data(), bytes);
            LayerTarget t;
            t.opaque = false;
            t.vertices = m_postVb.get();
            if (s.abe)
                t.rtTexture = blurHistoryPick(f, s, src->second); // [gta-recomp] a PS2 frame back, not one frame
            draw(s, 0u, 6u, nullptr, &t);
            if (log)
                std::fprintf(stderr, "[draw] native frame %s %u -> %u%s\n", s.abe ? "blend" : "copy (quad)", s.rtFbp, s.fbp,
                             t.rtTexture ? " (from the blur history)" : "");
            if (s.abe)
                blurHistoryStats(t.rtTexture != nullptr);
            return 1;
        }

        // Bloom: downsample the frame into a 256x256 buffer, subtract a threshold, n passes of a 4-tap cross blur
        // (ping-pong: clear, add the taps), added back into the frame.
        size_t nativeBloom(const Frame &f, size_t ci, bool log)
        {
            const DrawCmd *down = drawAt(f, ci);
            if (!down || !down->s.tme || !down->s.texIsRt || down->s.abe || down->s.fbw != 4u || down->s.rtFbp == down->s.fbp)
                return 0;
            const uint32_t frame = down->s.rtFbp, first = down->s.fbp;
            const DrawCmd *thr = drawAt(f, ci + 1);
            if (!thr || thr->s.fbp != first || thr->s.tme || !blendIs(thr->s, 2u, 0u, 2u, 1u))
                return 0;
            std::vector<std::pair<const DrawCmd *, const DrawCmd *>> passes; // (clear, taps)
            size_t k = ci + 2;
            uint32_t last = first;
            for (;;)
            {
                const DrawCmd *clr = drawAt(f, k), *taps = drawAt(f, k + 1);
                if (!clr || !taps || clr->s.tme || clr->s.fbw != 4u || !blendIs(clr->s, 0u, 2u, 2u, 2u))
                    break;
                if (taps->s.fbp != clr->s.fbp || !taps->s.tme || !taps->s.texIsRt || taps->s.rtFbp != last || !blendIs(taps->s, 0u, 2u, 2u, 1u))
                    break;
                passes.push_back({clr, taps});
                last = clr->s.fbp;
                k += 2;
            }
            const DrawCmd *add = drawAt(f, k);
            if (passes.empty() || !add || add->s.fbp != frame || !add->s.tme || !add->s.texIsRt || add->s.rtFbp != last ||
                !blendIs(add->s, 0u, 2u, 2u, 1u))
                return 0;
            const float w = std::max(1.0f, g_aspectWidening.load(std::memory_order_relaxed));
            const uint32_t bw = static_cast<uint32_t>(std::lround(256.0f * w)), bh = 256u;
            rhi::Texture *bufs[2] = {postBuffer(m_postBloom[0], bw, bh, "gs post bloom 0"), postBuffer(m_postBloom[1], bw, bh, "gs post bloom 1")};
            if (!bufs[0] || !bufs[1])
                return 0;
            const uint32_t other = passes[0].first->s.fbp == first ? passes[0].second->s.rtFbp : passes[0].first->s.fbp;
            auto buf = [&](uint32_t fbp) { return fbp == first ? bufs[0] : bufs[1]; };
            m_postVerts.clear();
            std::vector<PostItem> items;
            postAdd(items, f, down, buf(first), nullptr, w, 0.0f);
            postAdd(items, f, thr, buf(first), nullptr, w, 0.0f);
            for (const auto &[clr, taps] : passes)
            {
                postAdd(items, f, clr, buf(clr->s.fbp), nullptr, w, 0.0f);
                postAdd(items, f, taps, buf(taps->s.fbp), buf(taps->s.rtFbp), w, 256.0f);
            }
            postAdd(items, f, add, nullptr, buf(last), w, 256.0f);
            postRun(items, w, log, "bloom");
            postWriteBack(buf(first), first, 4u, 256u, 256u);
            if (other != first)
                postWriteBack(buf(other), other, 4u, 256u, 256u);
            return k + 1 - ci;
        }

        // Trails: downsample the frame into a 512x512 buffer, blend it back through warped strips (FIX ~8) and add it
        // with a tint.
        size_t nativeTrails(const Frame &f, size_t ci, bool log)
        {
            const DrawCmd *down = drawAt(f, ci);
            if (!down || !down->s.tme || !down->s.texIsRt || down->s.abe || down->s.fbw != 8u || down->s.rtFbp == down->s.fbp)
                return 0;
            const uint32_t frame = down->s.rtFbp, buffer = down->s.fbp;
            auto back = [&](const DrawCmd *d) { return d && d->s.fbp == frame && d->s.tme && d->s.texIsRt && d->s.rtFbp == buffer; };
            const DrawCmd *blend = drawAt(f, ci + 1);
            if (!back(blend) || !blendIs(blend->s, 0u, 1u, 2u, 1u))
                return 0;
            const DrawCmd *tint = drawAt(f, ci + 2);
            if (!back(tint) || !blendIs(tint->s, 0u, 2u, 2u, 1u))
                tint = nullptr;
            const float w = std::max(1.0f, g_aspectWidening.load(std::memory_order_relaxed));
            const uint32_t th = std::max<uint32_t>(down->s.scy1, 1u);
            rhi::Texture *t = postBuffer(m_postTrails, static_cast<uint32_t>(std::lround(512.0f * w)), th, "gs post trails");
            if (!t)
                return 0;
            m_postVerts.clear();
            std::vector<PostItem> items;
            postAdd(items, f, down, t, nullptr, w, 0.0f);
            postAdd(items, f, blend, nullptr, t, w, 512.0f);
            if (tint)
                postAdd(items, f, tint, nullptr, t, w, 512.0f);
            postRun(items, w, log, "trails");
            postWriteBack(t, buffer, 8u, 512u, th);
            return tint ? 3u : 2u;
        }

        // the HUD layers' bookkeeping for a draw into the frame's buffers: a new scene makes the target's layer stale; a
        // plain copy of another buffer takes its HUD along (VCS draws into one buffer and copies the finished frame into
        // the displayed one at the start of the next)
        void hudOnDraw(const HwState &ds)
        {
            hudSceneDraw(ds.fbp);
            if (ds.tme && ds.texIsRt && !ds.abe && ds.rtFbp != ds.fbp) // [gta-recomp] a copy takes its picture's shape along
                if (auto it = m_shapeOf.find(ds.rtFbp); it != m_shapeOf.end())
                    m_shapeOf[ds.fbp] = it->second;
            if (ds.tme && ds.texIsRt && !ds.abe && ds.rtFbp != ds.fbp && !m_hud.empty())
                if (auto it = m_hud.find(ds.rtFbp); it != m_hud.end() && !it->second.stale)
                {
                    it->second.closed = true; // the copied frame is finished: the next HUD draw starts afresh
                    HudLayer copy = it->second;
                    copy.closed = false;
                    m_hud[ds.fbp] = std::move(copy);
                }
        }

        void hudSceneDraw(uint32_t fbp)
        {
            if (execCache() && fbp == m_lastHudSceneFbp && m_execWide == m_lastHudSceneWide)
                return;
            m_lastHudSceneFbp = fbp;
            m_lastHudSceneWide = m_execWide;
            m_shapeOf[fbp] = m_execWide; // [gta-recomp] drawn for the executing frame's shape
            if (!m_hud.empty())
                if (auto it = m_hud.find(fbp); it != m_hud.end())
                    it->second.stale = true;
        }

        // the layer over m_display, which shows the buffer from PS2 pixel (displayX, displayY)
        void drawHudLayer(const HudLayer &layer, uint32_t displayX, uint32_t displayY)
        {
            const size_t bytes = layer.vertices.size() * sizeof(HwVertex);
            if (!bytes || !m_display)
                return;
            resetExecStateCache();
            const std::vector<HwVertex> *vertices = &layer.vertices;
            if (displayX || displayY)
            {
                m_hudShifted = layer.vertices;
                for (HwVertex &v : m_hudShifted)
                {
                    v.x -= static_cast<float>(displayX);
                    v.y -= static_cast<float>(displayY);
                }
                vertices = &m_hudShifted;
            }
            if (!m_hudVb || m_hudVbCapacity < bytes)
            {
                m_hudVbCapacity = std::max<size_t>(bytes + bytes / 2, 256u << 10);
                m_hudVb = m_dev.createBuffer({m_hudVbCapacity, rhi::BufferUsage::Vertex, true, "gs hud vertices"});
            }
            if (!m_hudVb)
                return;
            m_dev.updateBuffer(*m_hudVb, vertices->data(), bytes);
            const uint32_t w = m_display->desc().width, h = m_display->desc().height;
            if (!m_hudDepth || m_hudDepth->desc().width != w || m_hudDepth->desc().height != h)
            {
                endPass();
                m_hudDepth = m_dev.createTexture({w, h, rhi::Format::D32F, rhi::UsageDepth, "gs hud depth"});
            }
            if (!m_hudDepth)
                return;
            // the game clears Z to 0 just before its HUD (a full-screen Z-only draw); the HUD's depth tests start there
            fill(nullptr, m_hudDepth.get(), 0, 0, w, h, {0, 0, 0, 0}, 0.0f);
            LayerTarget t;
            t.color = m_display.get();
            t.depth = m_hudDepth.get();
            t.scaleX = static_cast<float>(w) / static_cast<float>(std::max(m_displayW, 1u));
            t.scaleY = static_cast<float>(h) / static_cast<float>(std::max(m_displayH, 1u));
            t.originX = static_cast<int>(displayX);
            t.originY = static_cast<int>(displayY);
            m_dev.pushMarker("gs hud layer");
            for (const DrawCmd &d : layer.draws)
            {
                t.squeezePivot = d.hudPivot;
                t.squeeze = d.hudSqueeze;
                draw(d.s, d.first, d.count, nullptr, &t);
            }
            m_dev.popMarker();
            endPass();
        }

        // [gta-recomp] A constant buffer written only when its contents change: consecutive draws often share them (a
        // model's meshes its world constants, a run of draws its draw state). Each write was a new slice and descriptor
        // push per draw on Vulkan and a Map(DISCARD) on D3D11, and on the GPU a constant reload (PERFORMANCE.md 26).
        // `last` holds what the buffer has now. PS2X_HW_CB_DEDUPE=0: every draw writes, as before; PS2X_HW_CB_LOG=1:
        // writes and skips every 5 s.
        void updateConstants(rhi::Buffer &buffer, const void *data, size_t size, ConstShadow &last, int which)
        {
            static const bool dedupe = [] {
                const char *e = std::getenv("PS2X_HW_CB_DEDUPE");
                return !(e && *e == '0');
            }();
            static const bool log = std::getenv("PS2X_HW_CB_LOG") != nullptr;
            const bool same = dedupe && last.valid && last.size == size && std::memcmp(last.data, data, size) == 0;
            if (log)
            {
                static uint64_t n[2][2] = {};
                static auto since = ps2x::hostNow();
                ++n[which][same ? 1 : 0];
                if (ps2x::hostNow() - since > std::chrono::seconds(5))
                {
                    since = ps2x::hostNow();
                    std::fprintf(stderr, "[gs-hw] constants: draw %llu written, %llu skipped; world %llu written, %llu skipped\n",
                                 (unsigned long long)n[0][0], (unsigned long long)n[0][1], (unsigned long long)n[1][0],
                                 (unsigned long long)n[1][1]);
                    std::memset(n, 0, sizeof(n));
                }
            }
            if (same)
                return;
            m_dev.updateBuffer(buffer, data, size);
            if (size <= sizeof(last.data))
            {
                std::memcpy(last.data, data, size);
                last.size = size;
                last.valid = true;
            }
            else
                last.valid = false;
        }

        void bindTargetForState(const HwState &s, const LayerTarget *layer, rhi::Texture *&colorTarget, rhi::Texture *&depthTarget,
                                float &targetW, float &targetH, Scale &targetScale)
        {
            const bool depthOn = s.zte != 0u && !(s.ztst == 1u && s.zmsk);
            const LayerTarget *target = layer && layer->color ? layer : nullptr;
            if (target)
            {
                colorTarget = target->color;
                depthTarget = depthOn ? target->depth : nullptr;
                targetW = static_cast<float>(target->color->desc().width) / target->scaleX;
                targetH = static_cast<float>(target->color->desc().height) / target->scaleY;
            }
            else if (execCache() && m_cachedRt && m_cachedRtFbp == s.fbp && m_cachedRtFbw == s.fbw &&
                     (s.scy1 + 1u) <= m_cachedRt->h && m_cachedDepthOn == depthOn && (!depthOn || m_cachedZbp == s.zbp))
            {
                m_cachedRt->dirty = true;
                colorTarget = m_cachedRt->color.get();
                depthTarget = m_cachedDepth ? m_cachedDepth->tex.get() : nullptr;
                targetW = static_cast<float>(m_cachedRt->w);
                targetH = static_cast<float>(m_cachedRt->h);
                targetScale = m_cachedRt->scale;
            }
            else
            {
                Rt &rt = rtFor(s.fbp, s.fbw, s.scy1 + 1u);
                Depth *depth = nullptr;
                if (depthOn)
                {
                    depth = &depthFor(s.zbp, rt.w, rt.h, rt.scale, rt.samples);
                    growRt(rt, depth->w, depth->h, rt.scale, rt.samples);
                }
                rt.dirty = true;
                colorTarget = rt.color.get();
                depthTarget = depth ? depth->tex.get() : nullptr;
                targetW = static_cast<float>(rt.w);
                targetH = static_cast<float>(rt.h);
                targetScale = rt.scale;
                m_cachedRtFbp = s.fbp;
                m_cachedRtFbw = s.fbw;
                m_cachedZbp = s.zbp;
                m_cachedDepthOn = depthOn;
                m_cachedRt = &rt;
                m_cachedDepth = depth;
            }
        }

        void computeScissorRect(const HwState &s, rhi::Texture *colorTarget, const Scale &targetScale, const LayerTarget *target,
                                int out[4]) const
        {
            const float o = pixelCentreOffset();
            const float sx = target ? target->scaleX : targetScale.x, sy = target ? target->scaleY : targetScale.y;
            const float ox = target ? static_cast<float>(target->originX) : 0.0f, oy = target ? static_cast<float>(target->originY) : 0.0f;
            const float scw = target ? target->scissorScaleX : 1.0f;
            const int tw = static_cast<int>(colorTarget->desc().width), th = static_cast<int>(colorTarget->desc().height);
            auto edge = [&](float e, float scale, float origin, int size) {
                return std::clamp(static_cast<int>(std::ceil((e + o - origin) * scale - 0.5f)), 0, size);
            };
            const float pv = target ? target->squeezePivot : 0.0f, sq = target ? target->squeeze : 1.0f;
            auto edgeX = [&](float e) { return sq == 1.0f ? e : pv + (e + o - pv) * sq - o; };
            const int x0 = edge(edgeX(s.scx0 * scw - o), sx, ox, tw), x1 = std::max(x0, edge(edgeX((s.scx1 + 1.0f) * scw - o), sx, ox, tw));
            const int y0 = edge(s.scy0 - o, sy, oy, th), y1 = std::max(y0, edge(s.scy1 + 1.0f - o, sy, oy, th));
            out[0] = x0;
            out[1] = y0;
            out[2] = x1 - x0;
            out[3] = y1 - y0;
        }

        void applyDrawScissor(const HwState &s, rhi::Texture *colorTarget, const Scale &targetScale, const LayerTarget *target)
        {
            int rect[4]{};
            computeScissorRect(s, colorTarget, targetScale, target, rect);
            m_dev.setScissor(rect[0], rect[1], rect[2], rect[3]);
        }

        struct TexDedupKey
        {
            uint32_t w = 0, h = 0, format = 0, mipLevels = 0;
            uint64_t hashLo = 0, hashHi = 0;
            bool operator==(const TexDedupKey &) const = default;
        };
        struct TexDedupHash
        {
            size_t operator()(const TexDedupKey &k) const
            {
                size_t h = size_t(k.hashLo ^ (k.hashHi * 0x9E3779B97F4A7C15ull));
                h ^= (size_t(k.w) << 16) ^ size_t(k.h) ^ (size_t(k.format) << 40) ^ (size_t(k.mipLevels) << 48);
                return h;
            }
        };
        struct TexBacking
        {
            std::unique_ptr<rhi::Texture> tex;
            bool stochastic = false;
            uint8_t minAlpha = 0;
            uint32_t bindlessSlot = 0;
            uint64_t lastBindlessFrame = 0;
            bool hasDedupKey = false;
            TexDedupKey dedupKey{};
        };
        struct TexEntry
        {
            std::shared_ptr<TexBacking> backing;
        };
        struct ArenaSubTmpl
        {
            DrawConstants c{};
            GsBlend blend{};
            uint8_t mask = 0;
            bool depthOn = false;
            uint32_t ztst = 0;
            bool zwrite = false;
            uint8_t sampleMode = 0;
            bool orderIndependent = false;
            uint8_t bc = 0, fix = 0;
        };
        struct ArenaMesh
        {
            uint32_t vbOffset = 0;
            uint32_t vbCount = 0;
            uint32_t ibOffset = 0;
            uint32_t ibCount = 0;
            uint32_t visSlot = ~0u;
            float aabbMin[3]{};
            float aabbMax[3]{};
            float boundingSphere[4]{};
            int16_t minVertAlpha = -1;
            uint64_t lastUsedFrame = 0;
            std::vector<uint32_t> prefixCounts;
            // [gta-recomp] E1 persistent chunk template cache
            bool tmplReady = false;
            uint64_t tmplTexGen = 0;
            uint32_t tmplDrawCount = 0;
            HwState tmplState{};
            float tmplCScaleW = 0.0f, tmplCBiasW = 0.0f, tmplCClampW = 0.0f;
            TexBacking *tmplBacking = nullptr;
            render::GpuChunkMeta tmplMeta{};
            uint8_t tmplSubCount = 0;
            ArenaSubTmpl tmplSubs[2]{};
        };
        struct ArenaSubDraw
        {
            uint32_t chunkId = 0;
            uint32_t visSlot = 0;
            GsBlend blend{};
            uint8_t mask = 0;
            bool depthOn = false;
            uint32_t ztst = 0;
            bool zwrite = false;
            uint8_t sampleMode = 0;
            bool orderIndependent = false; // [gta-recomp] zwrite + single-pass + opaque-equivalent alpha (>= 128)
            uint8_t bc = 0, fix = 0;
        };
        struct PreparedArenaCmd
        {
            uint32_t firstSub = 0, subCount = 0;
            uint32_t indexCount = 0, firstIndex = 0;
            int32_t baseVertex = 0;
            bool skipDegenerate = false;
            uint8_t fallbackReason = 0; // 1=transient, 2=rt, 3=noMesh, 4=noIdx, 5=noBindless, 6=capFail, 7=prePost
        };

        static bool arenaFallback()
        {
            static const bool off = std::getenv("PS2X_HW_ARENA_FALLBACK") && *std::getenv("PS2X_HW_ARENA_FALLBACK") == '1';
            return off;
        }
        static bool arenaPersistent()
        {
            static const bool on = !(std::getenv("PS2X_ARENA_PERSISTENT") && *std::getenv("PS2X_ARENA_PERSISTENT") == '0');
            return on;
        }
        // [gta-recomp] PS2X_ARENA_VERIFY=1: after each upload, count the chunks whose GPU copy is not what this frame draws
        // (a chunk drawn with the texture or the indices of the one that had its place before); must stay 0
        static bool arenaVerify()
        {
            static const bool on = std::getenv("PS2X_ARENA_VERIFY") && *std::getenv("PS2X_ARENA_VERIFY") == '1';
            return on;
        }
        uint64_t m_arenaStale = 0, m_arenaVerified = 0, m_arenaVerifyRuns = 0;
        void reportArenaVerify(size_t chunks)
        {
            m_arenaVerified += chunks;
            if (++m_arenaVerifyRuns % 2000u == 0u)
                std::fprintf(stderr, "[gs-hw] arena verify: %llu chunks, %llu stale after their upload\n",
                             (unsigned long long)m_arenaVerified, (unsigned long long)m_arenaStale);
        }
        static bool litBatchEnabled()
        {
            static const bool on = !(std::getenv("PS2X_LIT_BATCH") && *std::getenv("PS2X_LIT_BATCH") == '0');
            return on;
        }
        static bool indirectEnabled()
        {
            static const bool on = !(std::getenv("PS2X_HW_INDIRECT") && *std::getenv("PS2X_HW_INDIRECT") == '0');
            return on;
        }
        static bool gpuCullEnabled()
        {
            static const bool on = !(std::getenv("PS2X_GPU_CULL") && *std::getenv("PS2X_GPU_CULL") == '0');
            return on;
        }
        static bool arenaSpecialise()
        {
            static const bool on = !(std::getenv("PS2X_HW_ARENA_SPECIALISE") && *std::getenv("PS2X_HW_ARENA_SPECIALISE") == '0');
            return on;
        }
        static bool hizHalfEnabled()
        {
            static const bool on = !(std::getenv("PS2X_HIZ_HALF") && *std::getenv("PS2X_HIZ_HALF") == '0');
            return on;
        }
        static uint32_t minIndirectCmds()
        {
            static const uint32_t n = [] {
                if (const char *e = std::getenv("PS2X_HW_INDIRECT_MIN"))
                    if (const long v = std::atol(e); v >= 4)
                        return static_cast<uint32_t>(v);
                return 32u;
            }();
            return n;
        }
        static bool texDedupEnabled()
        {
            static const bool on = !(std::getenv("PS2X_HW_TEX_DEDUP") && *std::getenv("PS2X_HW_TEX_DEDUP") == '0');
            return on;
        }
        static uint32_t arenaIndexCountForDraw(const ArenaMesh &am, uint32_t drawCount)
        {
            if (drawCount == 0u || am.ibCount == 0u)
                return 0u;
            if (drawCount == am.vbCount)
                return am.ibCount;
            if (drawCount < am.prefixCounts.size())
                return am.prefixCounts[drawCount];
            return 0u;
        }

        struct ResolvedNonRtTex
        {
            rhi::Texture *tex = nullptr;
            uint8_t minAlpha = 0;
            bool stochastic = false;
            uint32_t bindlessSlot = 0;
            TexBacking *backing = nullptr;
        };

        ResolvedNonRtTex resolveNonRtTex(uint64_t texKey, bool needBindless)
        {
            ResolvedNonRtTex res;
            if (TexSlot *ts = execCache() ? m_texCache.find(texKey) : nullptr)
            {
                if (ts->backing)
                    ts->backing->lastBindlessFrame = m_arenaFrame;
                if (needBindless && ts->tex && ts->bindlessSlot == 0u && ts->backing)
                    ts->bindlessSlot = ensureBindlessSlot(*ts->backing);
                res.tex = ts->tex;
                res.minAlpha = ts->minAlpha;
                res.stochastic = ts->stochastic;
                res.bindlessSlot = ts->bindlessSlot;
                res.backing = ts->backing;
                return res;
            }
            TexBacking *backing = nullptr;
            if (auto it = m_textures.find(texKey); it != m_textures.end() && it->second.backing)
            {
                backing = it->second.backing.get();
                backing->lastBindlessFrame = m_arenaFrame;
                if (needBindless && backing->tex && backing->bindlessSlot == 0u)
                    (void)ensureBindlessSlot(*backing);
                res.tex = backing->tex.get();
                res.minAlpha = backing->minAlpha;
                res.stochastic = backing->stochastic;
                res.bindlessSlot = backing->bindlessSlot;
                res.backing = backing;
            }
            m_texCache.put({texKey, res.tex, res.minAlpha, res.stochastic, true, res.bindlessSlot, backing});
            return res;
        }

        uint32_t resolveSamplersAndFillConstants(const HwState &s, rhi::Texture *tex, bool texStochastic, const Scale &rtScale,
                                                 const Scale &targetScale, bool plainTexture, const LayerTarget *target,
                                                 bool nativeDraw /* [gta-recomp][sa] */, float targetW, float targetH,
                                                 DrawConstants &c, rhi::Sampler *&hwSampler)
        {
            c = {};
            c.targetRtFix[0] = targetW;
            c.targetRtFix[1] = targetH;
            c.targetRtFix[2] = rtScale.x;
            c.targetRtFix[3] = s.fix;
            c.tmeTfxTccFst[0] = s.tme;
            c.tmeTfxTccFst[1] = s.tfx;
            c.tmeTfxTccFst[2] = s.tcc;
            c.tmeTfxTccFst[3] = s.fst;
            c.linearIipFgeAte[0] = s.linear;
            const bool replacement = !s.texIsRt && !plainTexture && tex &&
                (s.texKey & 0xFFFFFFFF00000000ull) == render::TextureReplacements::key(0);
            // [gta-recomp][sa] VCS_ANISO_3D=0: anisotropic filtering for 2D/HUD too (before). Default: 3D draws only
            // (native meshes or Z-tested draws), keeping HUD/2D crisp via exact bilinear at level 0.
            static const bool aniso3dOnly = [] {
                const char *e = std::getenv("VCS_ANISO_3D");
                return !(e && e[0] == '0');
            }();
            const bool anisoDraw = !aniso3dOnly || nativeDraw || (s.zte && s.ztst >= 2u);
            hwSampler = nullptr;
            uint32_t samplerSlot = 0u;
            if (m_anisotropy && anisoDraw && s.tme && s.linear && !s.texIsRt && !plainTexture && tex && s.wms <= 1u && s.wmt <= 1u &&
                tex->desc().mipLevels != 1u)
            {
                const uint32_t u = s.wms == 0u ? 1u : 0u;
                const uint32_t v = s.wmt == 0u ? 1u : 0u;
                hwSampler = m_anisoSampler[u][v].get();
                if (hwSampler)
                {
                    c.linearIipFgeAte[0] = 2;
                    samplerSlot = 6u + (u ? 2u : 0u) + (v ? 1u : 0u);
                    // [gta-recomp][sa] VCS_TEX1_MIPS=0 ignores TEX1 MXL/MMIN/K LOD selection; `tex1mips 0|1` switches live.
                    if (!replacement && tex1MipsFlag().load(std::memory_order_relaxed))
                        c.dstScale[2] = gsFilterSpareToBias(s.filterSpare);
                    c.dstScale[2] += m_tScene.active ? m_tScene.mipBias : 0.0f; // [gta-recomp] FSR 3.1 / 4.1
                }
            }
            static const int gather = [] {
                const char *e = std::getenv("PS2X_HW_GATHER");
                return (e && e[0] == '0') ? 0 : (e && e[0] == 'v') ? 4 : 3;
            }();
            if (gather && !hwSampler && s.tme && s.linear && !s.texIsRt && !plainTexture && tex && s.wms <= 1u && s.wmt <= 1u &&
                tex->desc().mipLevels == 1u && tex->desc().width == s.tw && tex->desc().height == s.th && s.tw &&
                !(s.tw & (s.tw - 1u)) && s.th && !(s.th & (s.th - 1u)))
            {
                const uint32_t u = s.wms == 0u ? 1u : 0u;
                const uint32_t v = s.wmt == 0u ? 1u : 0u;
                hwSampler = m_gatherSampler[u][v].get();
                if (hwSampler)
                {
                    c.linearIipFgeAte[0] = gather;
                    samplerSlot = (u == 0u && v == 0u) ? 0u : (u == 0u && v == 1u) ? 3u : (u == 1u && v == 0u) ? 4u : 5u;
                }
            }
            static const bool stochasticEnvOff = [] {
                const char *e = std::getenv("PS2X_HW_STOCHASTIC");
                const char *v = std::getenv("VCS_STOCHASTIC");
                return (e && e[0] == '0') || (v && v[0] == '0');
            }();
            static const bool stochasticLog = std::getenv("PS2X_HW_STOCHASTIC_LOG") != nullptr;
            if (stochasticLog && g_stochastic.load(std::memory_order_relaxed) && s.tme && !s.texIsRt && !plainTexture && tex &&
                (s.mode == 3u || s.mode == 4u || s.mode == 5u || s.mode == 6u))
            {
                static std::unordered_set<uint64_t> seenLog;
                const uint64_t sig = s.texKey ^ (uint64_t(s.mode) << 40) ^ (uint64_t(s.wms) << 44) ^ (uint64_t(s.wmt) << 46) ^
                                     (uint64_t(s.ate) << 48) ^ (uint64_t(s.atst) << 49) ^ (uint64_t(s.linear) << 52) ^
                                     (uint64_t(texStochastic) << 53) ^ (uint64_t(s.abe) << 54) ^ (uint64_t(s.ba) << 55) ^
                                     (uint64_t(s.bb) << 57) ^ (uint64_t(s.bd) << 59);
                if (seenLog.size() < 80u && seenLog.insert(sig).second)
                    std::fprintf(stderr,
                                 "[stoch-log] mode=%u tex=%llx %ux%u mips=%u lin=%u abe=%u(%u,%u,%u,%u) wrap=%u,%u ate=%u atst=%u aref=%u stochTex=%u\n",
                                 s.mode, (unsigned long long)s.texKey, s.tw, s.th, tex->desc().mipLevels, s.linear, s.abe,
                                 s.ba, s.bb, s.bc, s.bd, s.wms, s.wmt, s.ate, s.atst, s.aref, texStochastic ? 1u : 0u);
            }
            if (!stochasticEnvOff && g_stochastic.load(std::memory_order_relaxed) && s.mode == 3u && s.tme && s.linear &&
                (!s.abe || (s.ba == 0u && s.bb == 1u && s.bd == 1u)) && !s.texIsRt && !plainTexture && tex &&
                s.wms == 0u && s.wmt == 0u && s.tw >= 32u && s.th >= 32u &&
                (!s.ate || s.atst <= 1u || s.atst == 5u || s.atst == 6u) && texStochastic)
            {
                const bool useAniso = m_anisoSampler[1][1] && tex->desc().mipLevels != 1u;
                rhi::Sampler *stSampler = useAniso ? m_anisoSampler[1][1].get() : m_linearRepeat.get();
                if (stSampler)
                {
                    hwSampler = stSampler;
                    c.linearIipFgeAte[0] = 5;
                    samplerSlot = useAniso ? 9u : 2u;
                    g_stochasticDraws.fetch_add(1, std::memory_order_relaxed);
                }
            }
            static const bool afLog = std::getenv("PS2X_HW_ANISO_LOG") != nullptr;
            if (afLog && s.tme && !s.texIsRt)
            {
                static uint64_t n[5] = {}, total = 0;
                ++n[c.linearIipFgeAte[0] == 2 ? 0 : c.linearIipFgeAte[0] >= 3 ? 4 : !s.linear ? 1 : (s.wms > 1u || s.wmt > 1u) ? 2 : 3];
                if (++total % 20000u == 0u)
                    std::fprintf(stderr, "[gs-hw] aniso: hw %llu, gather %llu, nearest %llu, region wrap %llu, other %llu\n",
                                 (unsigned long long)n[0], (unsigned long long)n[4], (unsigned long long)n[1], (unsigned long long)n[2],
                                 (unsigned long long)n[3]);
            }
            c.linearIipFgeAte[1] = s.iip;
            c.linearIipFgeAte[2] = s.fge;
            c.linearIipFgeAte[3] = s.ate;
            c.atstArefAfailRt[0] = s.atst;
            c.atstArefAfailRt[1] = s.aref;
            c.atstArefAfailRt[2] = 0;
            c.atstArefAfailRt[3] = (s.texIsRt && !plainTexture) ? (s.rtFull == 1u ? 2 : 1) : 0;
            if (s.texIsRt && !plainTexture && s.rtFull == 2u && tex)
            {
                const int mode = targetFilter(s.fbp, s.fbw);
                if (mode == 1 || (mode == 2 && rtScale.y > 1.001f))
                {
                    c.atstArefAfailRt[3] = 3;
                    c.filterSize[0] = s.filterX4 * 0.25f;
                    c.filterSize[1] = s.filterY4 * 0.25f;
                    c.filterSize[2] = s.filterU;
                    c.filterSize[3] = s.filterV;
                    c.filterDest[0] = targetScale.x;
                    c.filterDest[1] = targetScale.y;
                    if (!m_filterReported)
                    {
                        m_filterReported = true;
                        std::fprintf(stderr, "[gs-hw] filtered copy into fbp %u (fbw %u) from fbp %u at %.2fx%.2f, footprint %.2fx%.2f\n",
                                     s.fbp, s.fbw, s.rtFbp, rtScale.x, rtScale.y, c.filterSize[0], c.filterSize[1]);
                    }
                }
            }
            c.texSizeWrap[0] = s.tw;
            c.texSizeWrap[1] = s.th;
            c.texSizeWrap[2] = s.wms;
            c.texSizeWrap[3] = s.wmt;
            c.region[0] = s.minu;
            c.region[1] = s.maxu;
            c.region[2] = s.minv;
            c.region[3] = s.maxv;
            c.rtOrigin[0] = s.rtOx;
            c.rtOrigin[1] = s.rtOy;
            c.rtOrigin[2] = pixelCentreOffset();
            c.rtOrigin[3] = rtScale.y;
            if (replacement && !hwSampler)
            {
                c.atstArefAfailRt[3] = 2;
                c.targetRtFix[2] = float(tex->desc().width) / std::max<uint32_t>(s.tw, 1u);
                c.rtOrigin[0] = c.rtOrigin[1] = 0.0f;
                c.rtOrigin[3] = float(tex->desc().height) / std::max<uint32_t>(s.th, 1u);
            }
            c.fogColor[0] = s.fogR;
            c.fogColor[1] = s.fogG;
            c.fogColor[2] = s.fogB;
            (void)target;
            return samplerSlot;
        }

        void resolveAlphaAndBlend(const HwState &s, rhi::Texture *tex, uint8_t texMinAlpha, bool plainTexture,
                                  const LayerTarget *layer, const LayerTarget *target, const NativeDrawCmd *native,
                                  int meshMinVertA, int minVertAlpha, bool depthOn, DrawConstants &c, GsBlend &b,
                                  uint8_t &mask, bool &zwrite, bool &ate, uint8_t &afail, int *outFragMinA = nullptr)
        {
            if (!gsBlend(s, b))
            {
                b.enable = false;
                if (m_reportedBlend.insert(s.ba | (s.bb << 2) | (s.bd << 6)).second)
                    std::fprintf(stderr, "[gs-hw] unsupported blend A=%u B=%u C=%u D=%u (drawn opaque)\n", s.ba, s.bb, s.bc, s.bd);
            }
            c.blendCPremul[0] = s.bc;
            c.blendCPremul[1] = b.premul;

            const uint8_t mr = (s.fbmsk & 0xFFu) != 0xFFu, mg = (s.fbmsk & 0xFF00u) != 0xFF00u,
                          mb = (s.fbmsk & 0xFF0000u) != 0xFF0000u, ma = (s.fbmsk & 0xFF000000u) != 0xFF000000u;
            mask = static_cast<uint8_t>(mr | (mg << 1) | (mb << 2) | (ma << 3));
            if (layer && layer->opaque)
                mask &= 7u;
            zwrite = depthOn && !s.zmsk;
            ate = s.ate != 0u;
            afail = s.afail;
            int knownFragMinA = -1;
            if (!s.tme || (tex && !s.texIsRt && !plainTexture))
            {
                const int texMinA = s.tme ? static_cast<int>(texMinAlpha) : 255;
                int vertMinA = -1;
                if (native)
                {
                    if (s.mode == 4u || s.mode == 5u || s.mode == 6u)
                        vertMinA = std::clamp(static_cast<int>(std::floor(native->constants[84])), 0, 255);
                    else if (s.mode == 3u && meshMinVertA >= 0 && native->constants[31] >= 0.0f)
                        vertMinA = std::clamp(static_cast<int>(std::trunc(
                            std::min(native->constants[35] + native->constants[31] * static_cast<float>(meshMinVertA),
                                     native->constants[39]))), 0, 255);
                }
                else if (minVertAlpha >= 0)
                    vertMinA = minVertAlpha;
                if (vertMinA >= 0)
                {
                    int fragMinA = vertMinA;
                    if (s.tme && s.tcc)
                    {
                        if (s.tfx == 0u)
                            fragMinA = (texMinA * vertMinA) >> 7;
                        else if (s.tfx == 1u || s.tfx == 3u)
                            fragMinA = texMinA;
                        else
                            fragMinA = texMinA + vertMinA;
                    }
                    if (fragMinA > 255)
                        fragMinA = 255;
                    knownFragMinA = fragMinA;
                    if (atePrune() && ate && (s.atst == 5u || s.atst == 6u) &&
                        ((s.atst == 5u && fragMinA >= static_cast<int>(s.aref)) ||
                         (s.atst == 6u && fragMinA > static_cast<int>(s.aref))))
                    {
                        ate = false;
                        afail = 0u;
                        c.linearIipFgeAte[3] = 0;
                    }
                }
            }
            if (outFragMinA)
                *outFragMinA = knownFragMinA;
            static const bool cutoutTwoPass = [] {
                const char *e = std::getenv("PS2X_HW_CUTOUT_TWOPASS");
                return !(e && e[0] == '0');
            }();
            if (cutoutTwoPass && cutoutAlphaFix() && !layer && !target && s.fge && ate && (s.atst == 5u || s.atst == 6u) &&
                afail == 0u && s.aref < 112u && zwrite && s.abe && s.ba == 0u && s.bb == 1u && s.bd == 1u && s.tme &&
                s.tcc == 1u && tex && !s.texIsRt && !plainTexture && texMinAlpha < 96u)
            {
                const float minA = static_cast<float>(s.aref) + (s.atst == 6u ? 1.0f : 0.0f);
                c.atstArefAfailRt[0] = 5;
                c.atstArefAfailRt[1] = 112;
                c.filterDest[2] = minA;
                afail = 1u;
            }
        }

        static void fillWorldConstants(const NativeDrawCmd &n, const DrawConstants &c, render::GpuWorldConstants &wc)
        {
            std::memcpy(wc.nat, n.constants, sizeof(wc.nat));
            std::memcpy(wc.nat31, n.constants + 124, sizeof(wc.nat31));
            std::memcpy(wc.tmeTfxTccFst, c.tmeTfxTccFst, sizeof(wc.tmeTfxTccFst));
            std::memcpy(wc.linearIipFgeAte, c.linearIipFgeAte, sizeof(wc.linearIipFgeAte));
            std::memcpy(wc.atstArefAfailRt, c.atstArefAfailRt, sizeof(wc.atstArefAfailRt));
            std::memcpy(wc.texSizeWrap, c.texSizeWrap, sizeof(wc.texSizeWrap));
            std::memcpy(wc.region, c.region, sizeof(wc.region));
            std::memcpy(wc.blendCPremul, c.blendCPremul, sizeof(wc.blendCPremul));
            wc.texScaleFilter[0] = c.targetRtFix[2];
            wc.texScaleFilter[1] = c.rtOrigin[3];
            wc.texScaleFilter[2] = c.filterDest[2];
            wc.texScaleFilter[3] = c.targetRtFix[3];
            std::memcpy(wc.fogColor, c.fogColor, sizeof(wc.fogColor));
            wc.fogColor[3] = c.dstScale[2]; // [gta-recomp][sa] mipBias packed into unused fogColor.w (keeps 384-byte layout)
        }

        void prepareArenaBatch(const Frame &f, size_t startCi)
        {
            size_t endCi = startCi;
            while (endCi < f.cmds.size())
            {
                const CmdType t = f.cmds[endCi].type;
                if (t == CmdType::TexCreate || t == CmdType::TexDelete || t == CmdType::MeshCreate || t == CmdType::MeshDelete)
                    break;
                ++endCi;
            }
            m_batchMetaTmp.clear();
            m_batchConstTmp.clear();
            for (size_t k = startCi; k < endCi; ++k)
            {
                if (f.cmds[k].type != CmdType::NativeDraw)
                    continue;
                const uint32_t drawIdx = f.cmds[k].index;
                const NativeDrawCmd &n = f.nativeDraws[drawIdx];
                PreparedArenaCmd &pc = m_preparedArenaCmds[drawIdx];
                pc = {};
                if (n.kind != GSNativeDraw::VcsWorld || !n.drawCount)
                    continue;
                if (n.transient)
                {
                    pc.fallbackReason = 1u;
                    continue;
                }
                if (n.s.texIsRt)
                {
                    pc.fallbackReason = 2u;
                    continue;
                }
                auto amIt = m_arenaMeshes.find(n.meshKey);
                if (amIt == m_arenaMeshes.end())
                {
                    pc.fallbackReason = 3u;
                    continue;
                }
                ArenaMesh &am = amIt->second;
                am.lastUsedFrame = m_arenaFrame;
                const uint32_t idxCount = arenaIndexCountForDraw(am, n.drawCount);
                if (idxCount == 0u)
                {
                    if (am.ibCount == 0u || (!am.prefixCounts.empty() && n.drawCount < am.prefixCounts.size()))
                        pc.skipDegenerate = true;
                    else
                        pc.fallbackReason = 4u;
                    continue;
                }
                if (arenaPersistent() && am.tmplReady && am.tmplTexGen == m_arenaTexGen &&
                    am.tmplDrawCount == n.drawCount && am.tmplCScaleW == n.constants[31] &&
                    am.tmplCBiasW == n.constants[35] && am.tmplCClampW == n.constants[39] &&
                    std::memcmp(&am.tmplState, &n.s, sizeof(HwState)) == 0 &&
                    (!n.s.tme || (am.tmplBacking && am.tmplBacking->bindlessSlot == am.tmplMeta.texSlot &&
                                  am.tmplBacking->bindlessSlot != 0u)))
                {
                    if (am.tmplBacking)
                        am.tmplBacking->lastBindlessFrame = m_arenaFrame;
                    pc.firstIndex = am.tmplMeta.firstIndex;
                    pc.indexCount = am.tmplMeta.indexCount;
                    pc.baseVertex = am.tmplMeta.baseVertex;
                    pc.firstSub = static_cast<uint32_t>(m_preparedArenaSubs.size());
                    for (uint8_t si = 0; si < am.tmplSubCount; ++si)
                    {
                        const ArenaSubTmpl &st = am.tmplSubs[si];
                        const uint32_t chunkId = m_frameChunkBase + static_cast<uint32_t>(m_batchMetaTmp.size());
                        render::GpuWorldConstants wc{};
                        fillWorldConstants(n, st.c, wc);
                        m_batchMetaTmp.push_back(am.tmplMeta);
                        m_batchConstTmp.push_back(wc);
                        m_preparedArenaSubs.push_back({chunkId, am.visSlot, st.blend, st.mask, st.depthOn, st.ztst,
                                                       st.zwrite, st.sampleMode, st.orderIndependent, st.bc, st.fix});
                        ++pc.subCount;
                    }
                    continue;
                }
                ResolvedNonRtTex texInfo;
                if (n.s.tme)
                {
                    texInfo = resolveNonRtTex(n.s.texKey, true);
                    static const bool rejectNullTex = [] {
                        const char *e = std::getenv("PS2X_HW_ARENA_TEX_NULL_FALLBACK");
                        return !(e && e[0] == '0');
                    }();
                    if ((!texInfo.tex && rejectNullTex) || (texInfo.tex && texInfo.bindlessSlot == 0u))
                    {
                        // [gta-recomp] Null texture or exhausted Set 1 bindless heap -> safe draw fallback instead of slot 0 black dummy.
                        if (!texInfo.tex)
                            ++m_arenaFallbackTexNull;
                        else
                            ++m_arenaFallbackBindlessFull;
                        pc.fallbackReason = 5u;
                        continue;
                    }
                }
                const bool depthOn = n.s.zte != 0u && !(n.s.ztst == 1u && n.s.zmsk);
                DrawConstants c{};
                rhi::Sampler *hwSampler = nullptr;
                const uint32_t samplerSlot = resolveSamplersAndFillConstants(n.s, texInfo.tex, texInfo.stochastic, Scale{}, Scale{},
                                                                               false, nullptr, true, 0.0f, 0.0f, c, hwSampler);
                GsBlend b{};
                uint8_t mask = 0u, afail = 0u;
                bool zwrite = false, ate = false;
                int fragMinA = -1;
                resolveAlphaAndBlend(n.s, texInfo.tex, texInfo.minAlpha, false, nullptr, nullptr, &n, am.minVertAlpha, -1,
                                     depthOn, c, b, mask, zwrite, ate, afail, &fragMinA);
                if (b.enable && (b.pre || b.post))
                {
                    pc.fallbackReason = 7u;
                    continue;
                }

                render::GpuChunkMeta cm{};
                std::memcpy(cm.boundingSphere, am.boundingSphere, sizeof(cm.boundingSphere));
                std::memcpy(cm.aabbMin, am.aabbMin, sizeof(cm.aabbMin));
                std::memcpy(cm.aabbMax, am.aabbMax, sizeof(cm.aabbMax));
                cm.texSlot = texInfo.bindlessSlot;
                cm.samplerSlot = samplerSlot;
                cm.firstIndex = am.ibOffset;
                cm.indexCount = idxCount;
                cm.baseVertex = static_cast<int32_t>(am.vbOffset);
                cm.flags = (n.s.tme ? 1u : 0u) | (b.enable ? 0u : 2u) | ((ate && n.s.atst != 1u) ? 4u : 0u);

                pc.firstIndex = am.ibOffset;
                pc.indexCount = idxCount;
                pc.baseVertex = static_cast<int32_t>(am.vbOffset);
                pc.firstSub = static_cast<uint32_t>(m_preparedArenaSubs.size());

                ArenaSubTmpl tmplSubsTmp[2]{};
                uint8_t tmplSubCountTmp = 0u;
                const bool twoPassAfail = (ate && n.s.atst != 1u && afail != 0u);
                auto appendSub = [&](const DrawConstants &subC, GsBlend subB, uint8_t subMask, bool subZWrite) {
                    const uint32_t chunkId = m_frameChunkBase + static_cast<uint32_t>(m_batchMetaTmp.size());
                    render::GpuWorldConstants wc{};
                    fillWorldConstants(n, subC, wc);
                    m_batchMetaTmp.push_back(cm);
                    m_batchConstTmp.push_back(wc);
                    const uint8_t subSample = arenaSpecialise() ? drawSampleMode(subC) : 0u;
                    const bool blendOpaqueEquiv =
                        !subB.enable ||
                        (subB.op == rhi::BlendOp::Add &&
                         ((subB.src == rhi::BlendFactor::One && subB.dst == rhi::BlendFactor::Zero) ||
                          (subB.src == rhi::BlendFactor::Src1Alpha && subB.dst == rhi::BlendFactor::InvSrc1Alpha &&
                           ((n.s.bc == 0u && fragMinA >= 128) || (n.s.bc == 2u && n.s.fix >= 128u)))));
                    if (!m_dualSource)
                        toSingleSource(subB, n.s.bc);
                    const bool orderIndep = !twoPassAfail && subZWrite && blendOpaqueEquiv && ((subMask & 7u) == 7u) &&
                                            !(subB.constant && n.s.bc != 0u);
                    m_preparedArenaSubs.push_back(
                        {chunkId, am.visSlot, subB, subMask, depthOn, n.s.ztst, subZWrite, subSample, orderIndep, n.s.bc, n.s.fix});
                    if (tmplSubCountTmp < 2u)
                        tmplSubsTmp[tmplSubCountTmp++] = {subC, subB, subMask, depthOn, n.s.ztst, subZWrite, subSample, orderIndep, n.s.bc, n.s.fix};
                    ++pc.subCount;
                };

                if (twoPassAfail)
                {
                    appendSub(c, b, mask, zwrite);
                    c.atstArefAfailRt[2] = 1;
                    uint8_t failMask = mask;
                    bool failZWrite = zwrite;
                    if (afail == 1u) failZWrite = false;
                    else if (afail == 2u) failMask = 0u;
                    else { failMask = static_cast<uint8_t>(mask & 7u); failZWrite = false; }
                    appendSub(c, b, failMask, failZWrite);
                }
                else
                {
                    if (!(ate && n.s.atst != 1u))
                        c.linearIipFgeAte[3] = 0;
                    appendSub(c, b, mask, zwrite);
                }
                if (arenaPersistent() && tmplSubCountTmp > 0u)
                {
                    am.tmplReady = true;
                    am.tmplTexGen = m_arenaTexGen;
                    am.tmplDrawCount = n.drawCount;
                    am.tmplState = n.s;
                    am.tmplCScaleW = n.constants[31];
                    am.tmplCBiasW = n.constants[35];
                    am.tmplCClampW = n.constants[39];
                    am.tmplBacking = texInfo.backing;
                    am.tmplMeta = cm;
                    am.tmplSubCount = tmplSubCountTmp;
                    am.tmplSubs[0] = tmplSubsTmp[0];
                    am.tmplSubs[1] = tmplSubsTmp[1];
                }
            }
            if (!m_batchMetaTmp.empty())
            {
                const uint32_t totalNeeded = m_frameChunkBase + static_cast<uint32_t>(m_batchMetaTmp.size());
                endPass();
                if (ensureChunkCapacity(totalNeeded))
                {
                    if (arenaPersistent() && m_gpuChunkMetaShadow.size() >= totalNeeded && m_gpuChunkConstShadow.size() >= totalNeeded)
                    {
                        auto uploadDirtySpans = [&](rhi::Buffer &dstBuf, auto &shadowVec, const auto &srcVec) {
                            using ElemT = typename std::decay_t<decltype(srcVec)>::value_type;
                            const uint32_t n = static_cast<uint32_t>(srcVec.size());
                            const auto same = [&](uint32_t k) {
                                return std::memcmp(&shadowVec[m_frameChunkBase + k], &srcVec[k], sizeof(ElemT)) == 0;
                            };
                            render::forEachDirtySpan(n, 4u, same, [&](uint32_t first, uint32_t count) {
                                std::memcpy(&shadowVec[m_frameChunkBase + first], &srcVec[first], size_t(count) * sizeof(ElemT));
                                m_dev.updateBufferRegion(dstBuf, size_t(m_frameChunkBase + first) * sizeof(ElemT), &srcVec[first],
                                                         size_t(count) * sizeof(ElemT));
                            });
                            if (arenaVerify())
                                for (uint32_t k = 0u; k < n; ++k)
                                    m_arenaStale += same(k) ? 0u : 1u;
                        };
                        uploadDirtySpans(*m_chunkMetaBuf, m_gpuChunkMetaShadow, m_batchMetaTmp);
                        uploadDirtySpans(*m_chunkConstBuf, m_gpuChunkConstShadow, m_batchConstTmp);
                        if (arenaVerify())
                            reportArenaVerify(m_batchMetaTmp.size());
                    }
                    else
                    {
                        m_dev.updateBufferRegion(*m_chunkMetaBuf, size_t(m_frameChunkBase) * sizeof(render::GpuChunkMeta),
                                                 m_batchMetaTmp.data(), m_batchMetaTmp.size() * sizeof(render::GpuChunkMeta));
                        m_dev.updateBufferRegion(*m_chunkConstBuf, size_t(m_frameChunkBase) * sizeof(render::GpuWorldConstants),
                                                 m_batchConstTmp.data(), m_batchConstTmp.size() * sizeof(render::GpuWorldConstants));
                    }
                    m_frameWorldConsts.insert(m_frameWorldConsts.end(), m_batchConstTmp.begin(), m_batchConstTmp.end());
                    m_frameChunkBase = totalNeeded;
                }
                else
                {
                    for (size_t k = startCi; k < endCi; ++k)
                        if (f.cmds[k].type == CmdType::NativeDraw)
                        {
                            m_preparedArenaCmds[f.cmds[k].index] = {};
                            m_preparedArenaCmds[f.cmds[k].index].fallbackReason = 6u;
                        }
                }
            }
            m_arenaBatchPreparedUntil = endCi;
        }

        void executeArenaNativeDraw(const HwState &s, const PreparedArenaCmd &cmd)
        {
            rhi::Texture *colorTarget = nullptr, *depthTarget = nullptr;
            float targetW = 0.0f, targetH = 0.0f;
            Scale targetScale;
            bindTargetForState(s, nullptr, colorTarget, depthTarget, targetW, targetH, targetScale);
            bindPass(colorTarget, depthTarget);
            applyDrawScissor(s, colorTarget, targetScale, nullptr);

            const auto *lastDc = reinterpret_cast<const DrawConstants *>(m_drawCbLast.data);
            const float pco = pixelCentreOffset();
            const std::array<float, 2> jit = jitterFor(s, true);
            if (!m_drawCbLast.valid || m_drawCbLast.size != sizeof(DrawConstants) ||
                lastDc->targetRtFix[0] != targetW || lastDc->targetRtFix[1] != targetH || lastDc->rtOrigin[2] != pco ||
                lastDc->jitter[0] != jit[0] || lastDc->jitter[1] != jit[1])
            {
                DrawConstants dc{};
                dc.jitter[0] = jit[0];
                dc.jitter[1] = jit[1];
                dc.targetRtFix[0] = targetW;
                dc.targetRtFix[1] = targetH;
                dc.rtOrigin[2] = pco;
                updateConstants(*m_drawCb, &dc, sizeof(dc), m_drawCbLast, 0);
            }

            const uint64_t chunkMetaBytes = uint64_t(m_chunkCap) * sizeof(render::GpuChunkMeta);
            const uint64_t chunkConstBytes = uint64_t(m_chunkCap) * sizeof(render::GpuWorldConstants);
            for (uint32_t si = 0u; si < cmd.subCount; ++si)
            {
                const ArenaSubDraw &sub = m_preparedArenaSubs[cmd.firstSub + si];
                if (sub.blend.constant)
                {
                    float k[4];
                    singleSourceConstant(sub.bc, sub.fix, k);
                    m_dev.setBlendConstant(k);
                }
                m_dev.setPipeline(drawPipeline(sub.blend, sub.mask, sub.depthOn, sub.ztst, sub.zwrite, 3, sub.sampleMode, true));
                m_dev.setConstants(0, *m_drawCb);
                m_dev.setGraphicsStorageBuffer(0, m_chunkMetaBuf.get(), 0u, chunkMetaBytes);
                m_dev.setGraphicsStorageBuffer(1, m_chunkConstBuf.get(), 0u, chunkConstBytes);
                m_dev.setVertexBufferSlot(0, m_worldVb.get(), 0u, 32u);
                m_dev.setVertexBufferSlot(1, m_chunkIdVb.get(), 0u, 4u);
                m_dev.setIndexBuffer(*m_worldIb, true);
                m_dev.drawIndexedInstanced(cmd.indexCount, 1u, cmd.firstIndex, cmd.baseVertex, sub.chunkId);
                ++m_arenaDrawsExecuted;
            }
        }

        void retireResource(std::unique_ptr<rhi::Buffer> buf)
        {
            if (buf)
                m_retiredResources.push_back({m_arenaFrame, std::move(buf), nullptr});
        }

        void retireResource(std::unique_ptr<rhi::Texture> tex)
        {
            if (tex)
                m_retiredResources.push_back({m_arenaFrame, nullptr, std::move(tex)});
        }

        void reclaimRetiredResources()
        {
            std::erase_if(m_retiredResources, [&](const RetiredResource &r) {
                return m_arenaFrame >= r.frame + 3u;
            });
        }

        void clearComputeBindings()
        {
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                m_dev.setStorageTexture(i, nullptr, 0u, true);
                m_dev.setStorageTexture(i, nullptr, 0u, false);
                m_dev.setStorageBuffer(i, nullptr, true);
                m_dev.setStorageBuffer(i, nullptr, false);
            }
        }

        bool ensureHiZTex(uint32_t w, uint32_t h)
        {
            if (m_hizTex && m_hizW == w && m_hizH == h)
                return true;
            retireResource(std::move(m_hizTex));
            const uint32_t mips = render::calcMipLevels(w, h);
            auto tex = m_dev.createTexture(
                {w, h, rhi::Format::R32F, rhi::UsageSampled | rhi::UsageStorage, "world hiz", 1u, mips});
            if (!tex)
            {
                m_hizW = m_hizH = m_hizMips = 0u;
                return false;
            }
            m_hizTex = std::move(tex);
            m_hizW = w;
            m_hizH = h;
            m_hizMips = mips;
            return true;
        }

        bool ensureIndirectCandCapacity(uint32_t minCands)
        {
            if (minCands <= m_indirectCap && m_candBuf && m_indirectArgsBuf && m_visibleChunkIdsBuf && m_retryListBuf)
                return true;
            uint32_t newCap = std::max<uint32_t>(m_indirectCap ? m_indirectCap : 16384u, 16384u);
            while (newCap < minCands)
            {
                if (newCap > UINT32_MAX / 2u)
                    return false;
                newCap *= 2u;
            }
            auto cand = m_dev.createBuffer({size_t(newCap) * sizeof(render::GpuCullCandidate), rhi::BufferUsage::Storage,
                                            false, "world cull cands", sizeof(render::GpuCullCandidate)});
            auto args = m_dev.createBuffer({size_t(newCap) * sizeof(render::GpuDrawIndexedArgs),
                                            rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false,
                                            "world indirect args", sizeof(render::GpuDrawIndexedArgs)});
            auto vids = m_dev.createBuffer({size_t(newCap) * sizeof(uint32_t),
                                            rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false,
                                            "world visible ids", sizeof(uint32_t)});
            auto retry = m_dev.createBuffer({size_t(newCap + 1u) * sizeof(uint32_t), rhi::BufferUsage::Storage, false,
                                             "world cull retry", sizeof(uint32_t)});
            if (!cand || !args || !vids || !retry)
                return false;
            retireResource(std::move(m_candBuf));
            retireResource(std::move(m_indirectArgsBuf));
            retireResource(std::move(m_visibleChunkIdsBuf));
            retireResource(std::move(m_retryListBuf));
            m_candBuf = std::move(cand);
            m_indirectArgsBuf = std::move(args);
            m_visibleChunkIdsBuf = std::move(vids);
            m_retryListBuf = std::move(retry);
            m_indirectCap = newCap;
            return true;
        }

        bool ensureFrozenConstCapacity(uint32_t minChunks)
        {
            if (minChunks <= m_frozenConstCap && m_frozenConstBuf)
                return true;
            const uint32_t newCap = std::max(minChunks, m_chunkCap);
            auto buf = m_dev.createBuffer({size_t(newCap) * sizeof(render::GpuWorldConstants), rhi::BufferUsage::Storage,
                                           false, "world frozen consts", sizeof(render::GpuWorldConstants)});
            if (!buf)
                return false;
            retireResource(std::move(m_frozenConstBuf));
            m_frozenConstBuf = std::move(buf);
            m_frozenConstCap = newCap;
            return true;
        }

        bool buildHiZPyramid(rhi::Texture &depthTarget)
        {
            endPass();
            const uint32_t srcW = depthTarget.desc().width, srcH = depthTarget.desc().height;
            const bool halfHiZ = hizHalfEnabled() && srcW >= 64u && srcH >= 64u;
            const uint32_t w = halfHiZ ? std::max(1u, srcW >> 1u) : srcW;
            const uint32_t h = halfHiZ ? std::max(1u, srcH >> 1u) : srcH;
            if (!srcW || !srcH || !ensureHiZTex(w, h))
                return false;
            clearComputeBindings();
            const bool msaa = depthTarget.desc().samples > 1u;
            m_dev.setStorageTexture(msaa ? 1u : 0u, &depthTarget, ~0u, true);
            m_dev.setStorageTexture(0u, m_hizTex.get(), 0u, false);
            render::GpuHiZParams hp{srcW, srcH, w, h};
            m_dev.updateBuffer(*m_hizCb, &hp, sizeof(hp));
            m_dev.setComputePipeline((msaa ? m_csHiZMip0Msaa : m_csHiZMip0).get());
            m_dev.setComputeConstants(0u, m_hizCb.get());
            m_dev.dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
            // [gta-recomp] Ensure mip 0 / downsample / tail UAV writes are visible before subsequent reads.
            m_dev.uavBarrier(nullptr, m_hizTex.get());
            m_dev.setStorageTexture(0u, nullptr, 0u, true);
            m_dev.setStorageTexture(1u, nullptr, 0u, true);

            uint32_t mw = w, mh = h;
            for (uint32_t m = 0u; m + 1u < m_hizMips; ++m)
            {
                const uint32_t rem = m_hizMips - 1u - m;
                if (m_csHiZTail && mw <= 31u && mh <= 31u && rem >= 2u && rem <= 4u)
                {
                    render::GpuHiZParams thp{mw, mh, rem, 0u};
                    m_dev.updateBuffer(*m_hizCb, &thp, sizeof(thp));
                    m_dev.setStorageTexture(0u, m_hizTex.get(), m, true);
                    for (uint32_t k = 0u; k < 4u; ++k)
                    {
                        if (k < rem)
                            m_dev.setStorageTexture(k, m_hizTex.get(), m + 1u + k, false);
                        else
                            m_dev.setStorageTexture(k, nullptr, 0u, false);
                    }
                    m_dev.setComputePipeline(m_csHiZTail.get());
                    m_dev.setComputeConstants(0u, m_hizCb.get());
                    m_dev.dispatch(1u, 1u, 1u);
                    // [gta-recomp]
                    m_dev.uavBarrier(nullptr, m_hizTex.get());
                    break;
                }
                const uint32_t nw = std::max(1u, mw >> 1u), nh = std::max(1u, mh >> 1u);
                render::GpuHiZParams dhp{mw, mh, nw, nh};
                m_dev.updateBuffer(*m_hizCb, &dhp, sizeof(dhp));
                m_dev.setStorageTexture(0u, m_hizTex.get(), m, true);
                m_dev.setStorageTexture(0u, m_hizTex.get(), m + 1u, false);
                m_dev.setComputePipeline(m_csHiZDownsample.get());
                m_dev.setComputeConstants(0u, m_hizCb.get());
                m_dev.dispatch((nw + 7u) / 8u, (nh + 7u) / 8u, 1u);
                // [gta-recomp]
                m_dev.uavBarrier(nullptr, m_hizTex.get());
                mw = nw;
                mh = nh;
            }
            clearComputeBindings();
            return true;
        }

        void dispatchUpdateVis(uint32_t totalCands, render::GpuCullParams &cp, uint32_t flags)
        {
            cp.counts[2] = flags;
            m_dev.updateBuffer(*m_cullCb, &cp, sizeof(cp));
            m_dev.setComputePipeline(m_csUpdateVis.get());
            m_dev.setComputeConstants(0u, m_cullCb.get());
            m_dev.setStorageTexture(0u, m_hizTex.get(), ~0u, true);
            m_dev.setStorageBuffer(0u, m_chunkMetaBuf.get(), true);
            m_dev.setStorageBuffer(1u, m_chunkConstBuf.get(), true);
            m_dev.setStorageBuffer(2u, m_candBuf.get(), true);
            m_dev.setStorageBuffer(3u, m_retryListBuf.get(), true);
            m_dev.setStorageBuffer(0u, m_indirectArgsBuf.get(), false);
            m_dev.setStorageBuffer(1u, m_bucketCountBuf.get(), false);
            m_dev.setStorageBuffer(2u, m_visibleChunkIdsBuf.get(), false);
            m_dev.setStorageBuffer(3u, m_visHistoryBuf.get(), false);
            m_dev.dispatch((totalCands + 63u) / 64u, 1u, 1u);
            m_dev.uavBarrier(m_visHistoryBuf.get());
            clearComputeBindings();
        }

        struct IndirectBucket
        {
            uint64_t pipeKey = 0;
            rhi::Pipeline *pipe = nullptr;
            uint32_t count = 0;
            uint32_t argBase = 0;
            bool blendConstant = false;
        };

        void drawIndirectBuckets(rhi::Texture *colorTarget, rhi::Texture *depthTarget, const int scissor[4],
                                 const IndirectBucket *buckets, uint32_t bucketCount)
        {
            bindPass(colorTarget, depthTarget);
            m_dev.setScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
            const uint64_t chunkMetaBytes = uint64_t(m_chunkCap) * sizeof(render::GpuChunkMeta);
            const uint64_t chunkConstBytes = uint64_t(m_chunkCap) * sizeof(render::GpuWorldConstants);
            for (uint32_t b = 0u; b < bucketCount; ++b)
            {
                if (!buckets[b].count || !buckets[b].pipe)
                    continue;
                if (buckets[b].blendConstant)
                {
                    float k[4];
                    singleSourceConstant(0, 0, k);
                    m_dev.setBlendConstant(k);
                }
                m_dev.setPipeline(*buckets[b].pipe);
                m_dev.setConstants(0u, *m_drawCb);
                m_dev.setGraphicsStorageBuffer(0u, m_chunkMetaBuf.get(), 0u, chunkMetaBytes);
                m_dev.setGraphicsStorageBuffer(1u, m_chunkConstBuf.get(), 0u, chunkConstBytes);
                m_dev.setVertexBufferSlot(0u, m_worldVb.get(), 0u, 32u);
                m_dev.setVertexBufferSlot(1u, m_visibleChunkIdsBuf.get(), 0u, sizeof(uint32_t));
                m_dev.setIndexBuffer(*m_worldIb, true);
                m_dev.drawIndexedIndirectCount(*m_indirectArgsBuf, uint64_t(buckets[b].argBase) * sizeof(render::GpuDrawIndexedArgs),
                                               *m_bucketCountBuf, uint64_t(b) * sizeof(uint32_t), buckets[b].count,
                                               sizeof(render::GpuDrawIndexedArgs));
                ++m_indirectCalls;
            }
        }

        bool tryExecuteIndirectWorldRun(const Frame &f, size_t &ci, DrawSources &sources)
        {
            if (ci >= m_arenaBatchPreparedUntil || f.cmds[ci].type != CmdType::NativeDraw)
                return false;
            static const bool indirectAlpha = [] {
                const char *e = std::getenv("PS2X_HW_INDIRECT_ALPHA");
                return e && e[0] == '1';
            }();
            auto eligibleSub = [&](const PreparedArenaCmd &pc) -> bool {
                if (pc.subCount == 0u)
                    return false;
                if (indirectAlpha)
                    return true;
                // [gta-recomp] Keep blended (fragMinA < 128), non-zwrite, and multi-pass (afail / cutoutTwoPass)
                // draws out of 2-pass Hi-Z indirect buckets while keeping opaque-equivalent world geometry (As >= 1.0)
                // eligible for indirect GPU culling.
                if (pc.subCount != 1u || pc.firstSub >= m_preparedArenaSubs.size())
                    return false;
                return m_preparedArenaSubs[pc.firstSub].orderIndependent;
            };
            const uint32_t startIdx = f.cmds[ci].index;
            if (startIdx >= m_preparedArenaCmds.size())
                return false;
            const NativeDrawCmd &firstDraw = f.nativeDraws[startIdx];
            const PreparedArenaCmd &firstPc = m_preparedArenaCmds[startIdx];
            if (firstDraw.kind != GSNativeDraw::VcsWorld || firstDraw.transient || firstDraw.s.texIsRt ||
                !eligibleSub(firstPc))
                return false;

            IndirectBucket buckets[kMaxIndirectBuckets]{};
            uint32_t bucketCount = 0u;
            rhi::Texture *batchColor = nullptr, *batchDepth = nullptr;
            float batchW = 0.0f, batchH = 0.0f;
            Scale batchScale;
            int batchScissor[4]{};
            bool haveTarget = false;
            uint32_t activeCmds = 0u;
            m_candTmp.clear();

            size_t runEndCi = ci;
            for (size_t k = ci; k < m_arenaBatchPreparedUntil; ++k)
            {
                if (f.cmds[k].type != CmdType::NativeDraw)
                    break;
                const uint32_t drawIdx = f.cmds[k].index;
                if (drawIdx >= m_preparedArenaCmds.size())
                    break;
                const NativeDrawCmd &nk = f.nativeDraws[drawIdx];
                const PreparedArenaCmd &pk = m_preparedArenaCmds[drawIdx];
                if (nk.kind != GSNativeDraw::VcsWorld)
                    break;
                if (pk.skipDegenerate)
                {
                    runEndCi = k + 1u;
                    continue;
                }
                if (nk.transient || nk.s.texIsRt || !eligibleSub(pk))
                    break;

                rhi::Texture *cTgt = nullptr, *dTgt = nullptr;
                float tW = 0.0f, tH = 0.0f;
                Scale tScale;
                bindTargetForState(nk.s, nullptr, cTgt, dTgt, tW, tH, tScale);
                if (!cTgt)
                    break;
                int sc[4]{};
                computeScissorRect(nk.s, cTgt, tScale, nullptr, sc);
                if (!haveTarget)
                {
                    batchColor = cTgt;
                    batchDepth = dTgt;
                    batchW = tW;
                    batchH = tH;
                    batchScale = tScale;
                    std::memcpy(batchScissor, sc, sizeof(sc));
                    haveTarget = true;
                }
                else if (cTgt != batchColor || dTgt != batchDepth ||
                         std::memcmp(sc, batchScissor, sizeof(sc)) != 0 || tW != batchW || tH != batchH)
                {
                    break;
                }

                // Tentative bucket assignment across all sub-draws of command `k`; abort cleanly if > kMaxIndirectBuckets.
                uint32_t tempCounts[kMaxIndirectBuckets]{};
                for (uint32_t b = 0u; b < bucketCount; ++b)
                    tempCounts[b] = buckets[b].count;
                uint32_t tempNewBuckets = bucketCount;
                uint32_t subBuckets[4]{};
                bool fits = pk.subCount <= 4u;
                if (fits)
                {
                    for (uint32_t si = 0u; si < pk.subCount; ++si)
                    {
                        const ArenaSubDraw &sub = m_preparedArenaSubs[pk.firstSub + si];
                        bool dual = false;
                        const uint64_t key = drawPipelineKey(sub.blend, sub.mask, sub.depthOn, sub.ztst, sub.zwrite, 3,
                                                             sub.sampleMode, true, dual);
                        uint32_t found = kMaxIndirectBuckets;
                        for (uint32_t b = 0u; b < tempNewBuckets; ++b)
                        {
                            if (buckets[b].pipeKey == key)
                            {
                                found = b;
                                break;
                            }
                        }
                        if (found == kMaxIndirectBuckets)
                        {
                            if (tempNewBuckets >= kMaxIndirectBuckets)
                            {
                                fits = false;
                                break;
                            }
                            found = tempNewBuckets++;
                            buckets[found].pipeKey = key;
                            buckets[found].pipe = &drawPipeline(sub.blend, sub.mask, sub.depthOn, sub.ztst, sub.zwrite, 3,
                                                                sub.sampleMode, true);
                            buckets[found].blendConstant = sub.blend.constant;
                            tempCounts[found] = 0u;
                        }
                        ++tempCounts[found];
                        subBuckets[si] = found;
                    }
                }
                if (!fits)
                    break;

                bucketCount = tempNewBuckets;
                for (uint32_t b = 0u; b < bucketCount; ++b)
                    buckets[b].count = tempCounts[b];
                for (uint32_t si = 0u; si < pk.subCount; ++si)
                {
                    const ArenaSubDraw &sub = m_preparedArenaSubs[pk.firstSub + si];
                    m_candTmp.push_back({sub.chunkId, sub.visSlot, subBuckets[si], 0u});
                }
                ++activeCmds;
                runEndCi = k + 1u;
            }

            const uint32_t minCmds = minIndirectCmds();
            if (activeCmds < minCmds || m_candTmp.size() < minCmds)
                return false;

            const uint32_t totalCands = static_cast<uint32_t>(m_candTmp.size());
            endPass();
            if (!ensureIndirectCandCapacity(totalCands))
                return false;

            for (size_t k = ci; k < runEndCi; ++k)
            {
                const NativeDrawCmd &nk = f.nativeDraws[f.cmds[k].index];
                hudSceneDraw(nk.s.fbp);
                sources.nativeDraw(nk);
            }

            uint32_t argOffset = 0u;
            render::GpuCullParams cp{};
            for (uint32_t b = 0u; b < bucketCount; ++b)
            {
                buckets[b].argBase = argOffset;
                cp.bucketArgBase[b] = argOffset;
                argOffset += buckets[b].count;
            }

            const float pco = pixelCentreOffset();
            const std::array<float, 2> jit = jitterFor(f.nativeDraws[f.cmds[ci].index].s, true); // (one target per batch)
            const auto *lastDc = reinterpret_cast<const DrawConstants *>(m_drawCbLast.data);
            if (!m_drawCbLast.valid || m_drawCbLast.size != sizeof(DrawConstants) ||
                lastDc->targetRtFix[0] != batchW || lastDc->targetRtFix[1] != batchH || lastDc->rtOrigin[2] != pco ||
                lastDc->jitter[0] != jit[0] || lastDc->jitter[1] != jit[1])
            {
                DrawConstants dc{};
                dc.jitter[0] = jit[0];
                dc.jitter[1] = jit[1];
                dc.targetRtFix[0] = batchW;
                dc.targetRtFix[1] = batchH;
                dc.rtOrigin[2] = pco;
                updateConstants(*m_drawCb, &dc, sizeof(dc), m_drawCbLast, 0);
            }

            const bool enableHiZ = gpuCullEnabled() && batchDepth != nullptr;
            const bool useFrozen = m_hizFrozenSnapValid && gsHwHiZFreeze() && enableHiZ;
            const bool singlePassHiZ = !useFrozen && enableHiZ && m_frameHiZBuilt && batchDepth == m_frameHiZDepth;
            const bool twoPassHiZ = !useFrozen && enableHiZ && !singlePassHiZ;
            const bool hadHistBefore = m_hizEverValid;
            const bool bypassHist = twoPassHiZ && !hadHistBefore;

            const bool halfHiZ =
                enableHiZ && batchDepth && hizHalfEnabled() && batchDepth->desc().width >= 64u &&
                batchDepth->desc().height >= 64u;
            const uint32_t hizTexW = batchDepth ? (halfHiZ ? std::max(1u, batchDepth->desc().width >> 1u) : batchDepth->desc().width) : 1u;
            const uint32_t hizTexH = batchDepth ? (halfHiZ ? std::max(1u, batchDepth->desc().height >> 1u) : batchDepth->desc().height) : 1u;
            const uint32_t hizMips = enableHiZ ? render::calcMipLevels(hizTexW, hizTexH) : 1u;
            if (enableHiZ && !ensureHiZTex(hizTexW, hizTexH))
                return false;

            const uint32_t zeroCnt[kMaxIndirectBuckets]{};
            const uint32_t zeroRetry = 0u;
            m_dev.updateBufferRegion(*m_candBuf, 0u, m_candTmp.data(), totalCands * sizeof(render::GpuCullCandidate));
            m_dev.updateBufferRegion(*m_bucketCountBuf, 0u, zeroCnt, size_t(bucketCount) * sizeof(uint32_t));
            if (twoPassHiZ && !bypassHist)
                m_dev.updateBufferRegion(*m_retryListBuf, 0u, &zeroRetry, sizeof(zeroRetry));

            rhi::Buffer *cullConstSrc = m_chunkConstBuf.get();
            float cullTargetW = batchW, cullTargetH = batchH;
            if (useFrozen)
            {
                uint32_t minCid = UINT32_MAX, maxCid = 0u;
                for (const render::GpuCullCandidate &c : m_candTmp)
                {
                    minCid = std::min(minCid, c.chunkId);
                    maxCid = std::max(maxCid, c.chunkId);
                }
                const uint32_t span = (maxCid >= minCid) ? (maxCid - minCid + 1u) : 0u;
                if (span > 0u && ensureFrozenConstCapacity(maxCid + 1u))
                {
                    render::GpuWorldConstants deadWc{};
                    deadWc.nat[14][3] = -1.0f; // C.z=0, C.w=-1 -> cNear<0 & cFar<0 -> frustum reject new chunks
                    m_frozenBatchConstsTmp.assign(span, deadWc);
                    for (const render::GpuCullCandidate &c : m_candTmp)
                    {
                        if (c.visSlot < m_frozenSlotHas.size() && m_frozenSlotHas[c.visSlot])
                            m_frozenBatchConstsTmp[c.chunkId - minCid] = m_frozenSlotConsts[c.visSlot];
                    }
                    m_dev.updateBufferRegion(*m_frozenConstBuf, size_t(minCid) * sizeof(render::GpuWorldConstants),
                                             m_frozenBatchConstsTmp.data(),
                                             size_t(span) * sizeof(render::GpuWorldConstants));
                    cullConstSrc = m_frozenConstBuf.get();
                    cullTargetW = m_frozenTargetW;
                    cullTargetH = m_frozenTargetH;
                }
            }

            cp.screenParams[0] = cullTargetW;
            cp.screenParams[1] = cullTargetH;
            cp.screenParams[2] = pco;
            cp.hizDims[0] = float(hizTexW);
            cp.hizDims[1] = float(hizTexH);
            cp.hizDims[2] = float(hizMips - 1u);
            cp.hizDims[3] = 1e-4f;
            cp.counts[0] = totalCands;
            cp.counts[1] = m_indirectCap;
            cp.counts[2] = (enableHiZ ? 1u : 0u) | (bypassHist ? 2u : 0u) | (useFrozen ? 4u : 0u) | (singlePassHiZ ? 8u : 0u);
            cp.counts[3] = bucketCount;
            m_dev.updateBuffer(*m_cullCb, &cp, sizeof(cp));

            clearComputeBindings();
            m_dev.setComputePipeline(m_csCullPass1.get());
            m_dev.setComputeConstants(0u, m_cullCb.get());
            m_dev.setStorageTexture(0u, m_hizTex.get(), ~0u, true);
            m_dev.setStorageBuffer(0u, m_chunkMetaBuf.get(), true);
            m_dev.setStorageBuffer(1u, cullConstSrc, true);
            m_dev.setStorageBuffer(2u, m_candBuf.get(), true);
            m_dev.setStorageBuffer(3u, m_visHistoryBuf.get(), true);
            m_dev.setStorageBuffer(0u, m_indirectArgsBuf.get(), false);
            m_dev.setStorageBuffer(1u, m_bucketCountBuf.get(), false);
            m_dev.setStorageBuffer(2u, m_visibleChunkIdsBuf.get(), false);
            m_dev.setStorageBuffer(3u, m_retryListBuf.get(), false);
            m_dev.dispatch((totalCands + 63u) / 64u, 1u, 1u);
            m_dev.uavBarrier(m_indirectArgsBuf.get());
            m_dev.uavBarrier(m_bucketCountBuf.get());
            m_dev.uavBarrier(m_visibleChunkIdsBuf.get());
            if (twoPassHiZ && !bypassHist)
                m_dev.uavBarrier(m_retryListBuf.get());
            clearComputeBindings();

            drawIndirectBuckets(batchColor, batchDepth, batchScissor, buckets, bucketCount);

            if (twoPassHiZ && batchDepth && buildHiZPyramid(*batchDepth))
            {
                m_frameHiZBuilt = true;
                m_frameHiZDepth = batchDepth;
                m_hizEverValid = true;

                if (hadHistBefore)
                {
                    m_dev.updateBufferRegion(*m_bucketCountBuf, 0u, zeroCnt, size_t(bucketCount) * sizeof(uint32_t));
                    cp.counts[2] = 1u; // enableHiZ=1, bypassHist=0, singlePass=0
                    m_dev.updateBuffer(*m_cullCb, &cp, sizeof(cp));
                    m_dev.setComputePipeline(m_csCullPass2.get());
                    m_dev.setComputeConstants(0u, m_cullCb.get());
                    m_dev.setStorageTexture(0u, m_hizTex.get(), ~0u, true);
                    m_dev.setStorageBuffer(0u, m_chunkMetaBuf.get(), true);
                    m_dev.setStorageBuffer(1u, m_chunkConstBuf.get(), true);
                    m_dev.setStorageBuffer(2u, m_candBuf.get(), true);
                    m_dev.setStorageBuffer(3u, m_retryListBuf.get(), true);
                    m_dev.setStorageBuffer(0u, m_indirectArgsBuf.get(), false);
                    m_dev.setStorageBuffer(1u, m_bucketCountBuf.get(), false);
                    m_dev.setStorageBuffer(2u, m_visibleChunkIdsBuf.get(), false);
                    m_dev.setStorageBuffer(3u, m_visHistoryBuf.get(), false);
                    m_dev.dispatch((totalCands + 63u) / 64u, 1u, 1u);
                    m_dev.uavBarrier(m_indirectArgsBuf.get());
                    m_dev.uavBarrier(m_bucketCountBuf.get());
                    m_dev.uavBarrier(m_visibleChunkIdsBuf.get());
                    m_dev.uavBarrier(m_visHistoryBuf.get());
                    clearComputeBindings();
                }

                // Update persistent vis history for Pass 1 survivors (reads RW gVisHistory directly).
                dispatchUpdateVis(totalCands, cp, 1u | (bypassHist ? 2u : 0u));

                if (hadHistBefore)
                    drawIndirectBuckets(batchColor, batchDepth, batchScissor, buckets, bucketCount);
            }

            static const bool hizMultibatch = [] {
                const char *e = std::getenv("PS2X_HW_HIZ_MULTIBATCH");
                return !(e && e[0] == '0');
            }();
            bool singlePassUpdatedVis = false;
            if (singlePassHiZ && hizMultibatch && batchDepth && buildHiZPyramid(*batchDepth))
            {
                // [gta-recomp] Refresh Hi-Z and persistent visibility history for secondary indirect runs on the same
                // depth target even outside freeze collection so chunks never carry stale vis history across batches.
                dispatchUpdateVis(totalCands, cp, 1u | 2u);
                singlePassUpdatedVis = true;
            }

            if (m_hizFreezeCollecting && m_frameHiZBuilt)
            {
                if (singlePassHiZ && !singlePassUpdatedVis)
                {
                    endPass();
                    clearComputeBindings();
                    dispatchUpdateVis(totalCands, cp, 1u | 2u); // bypassHist=1 to record singlePassHiZ vis into history
                }
                if (m_frozenSlotHas.size() < m_visCapSlots)
                {
                    m_frozenSlotHas.resize(m_visCapSlots, 0u);
                    m_frozenSlotConsts.resize(m_visCapSlots);
                }
                for (const render::GpuCullCandidate &c : m_candTmp)
                {
                    if (c.visSlot < m_frozenSlotHas.size() && c.chunkId < m_frameWorldConsts.size())
                    {
                        m_frozenSlotConsts[c.visSlot] = m_frameWorldConsts[c.chunkId];
                        m_frozenSlotHas[c.visSlot] = 1u;
                    }
                }
                m_frozenTargetW = batchW;
                m_frozenTargetH = batchH;
            }

            m_arenaDrawsExecuted += totalCands;
            m_indirectSubs += totalCands;
            ++m_indirectBatches;
            resetExecStateCache();
            ci = runEndCi - 1u;
            return true;
        }

        void draw(const HwState &s, uint32_t first, uint32_t count, const NativeDrawCmd *native, const LayerTarget *layer = nullptr,
                  int minVertAlpha = -1)
        {
            rhi::Buffer *vertices = layer ? (layer->vertices ? layer->vertices : m_hudVb.get()) : m_vb.get();
            size_t vertexOffset = 0u;
            int meshMinVertA = -1;
            if (native && native->transient)
            {
                vertices = m_nativeVb.get();
                vertexOffset = native->transientOffset;
                if (vertices)
                    updateConstants(*m_worldCb, native->constants, sizeof(native->constants), m_worldCbLast, 1);
            }
            else if (native)
            {
                if (const MeshSlot *ms = execCache() ? m_meshCache.find(native->meshKey) : nullptr)
                {
                    vertices = ms->buf;
                    meshMinVertA = ms->minVertAlpha;
                }
                else if (auto mesh = m_meshes.find(native->meshKey); mesh != m_meshes.end())
                {
                    vertices = mesh->second.buf.get();
                    meshMinVertA = mesh->second.minVertAlpha;
                    m_meshCache.put({native->meshKey, vertices, static_cast<int16_t>(meshMinVertA), true});
                }
                else if (m_gpuWorldReady && native->kind == GSNativeDraw::VcsWorld)
                {
                    auto amIt = m_arenaMeshes.find(native->meshKey);
                    if (amIt != m_arenaMeshes.end() && amIt->second.vbCount > 0u && m_worldVb)
                    {
                        amIt->second.lastUsedFrame = m_arenaFrame;
                        vertices = m_worldVb.get();
                        vertexOffset = size_t(amIt->second.vbOffset) * 32u;
                        meshMinVertA = amIt->second.minVertAlpha;
                    }
                    else
                        vertices = nullptr;
                }
                else
                {
                    vertices = nullptr;
                    m_meshCache.put({native->meshKey, nullptr, -1, true});
                }
                if (vertices)
                    updateConstants(*m_worldCb, native->constants, sizeof(native->constants), m_worldCbLast, 1);
            }
            if (!count || !vertices)
                return;
            const bool depthOn = s.zte != 0u && !(s.ztst == 1u && s.zmsk);
            rhi::Texture *colorTarget = nullptr, *depthTarget = nullptr;
            float targetW = 0.0f, targetH = 0.0f; // PS2 pixels
            Scale targetScale;
            const LayerTarget *target = layer && layer->color ? layer : nullptr; // a target other than the draw's own
            bindTargetForState(s, layer, colorTarget, depthTarget, targetW, targetH, targetScale);

            // texture: decoded VRAM, another render target, or this target itself (sampled from a copy)
            rhi::Texture *tex = nullptr;
            uint8_t texMinAlpha = 0;
            bool texStochastic = false;
            Scale rtScale; // the render target read: its pixels per PS2 pixel
            const bool plainTexture = layer && layer->texture; // a native buffer, read like decoded VRAM
            if (s.tme && plainTexture)
                tex = layer->texture;
            else if (s.tme)
            {
                if (s.texIsRt)
                {
                    auto it = m_rts.find(s.rtFbp);
                    if (it != m_rts.end())
                    {
                        rtScale = it->second.scale;
                        if (layer && layer->rtTexture)
                            tex = layer->rtTexture; // [gta-recomp] an older copy of that target (blurHistoryPick)
                        else
                        {
                            tex = &readable(it->second); // multisampled: a resolved copy, not the bound target
                            if (s.rtFbp == s.fbp && it->second.samples <= 1u)
                                tex = feedbackCopy(*tex);
                        }
                    }
                }
                else
                {
                    const ResolvedNonRtTex res = resolveNonRtTex(s.texKey, false);
                    tex = res.tex;
                    texMinAlpha = res.minAlpha;
                    texStochastic = res.stochastic;
                }
            }

            bindPass(colorTarget, depthTarget);
            applyDrawScissor(s, colorTarget, targetScale, target);

            DrawConstants c{};
            rhi::Sampler *hwSampler = nullptr;
            (void)resolveSamplersAndFillConstants(s, tex, texStochastic, rtScale, targetScale, plainTexture, target,
                                                  native != nullptr, targetW, targetH, c, hwSampler);
            if (!layer)
            {
                const std::array<float, 2> jit = jitterFor(s, native != nullptr);
                c.jitter[0] = jit[0];
                c.jitter[1] = jit[1];
                temporalDrawn(s.fbp);
            }

            GsBlend b;
            uint8_t mask = 0u, afail = 0u;
            bool zwrite = false, ate = false;
            resolveAlphaAndBlend(s, tex, texMinAlpha, plainTexture, layer, target, native, meshMinVertA, minVertAlpha,
                                 depthOn, c, b, mask, zwrite, ate, afail);
            {
                // [sa] Projected shadows and decals (textured, blended, GEQUAL, no Z write): small Z24 offset on filterDest.w
                // except 2D at the far plane (s.zFar, where the radar's map tile sits 1 Z24 unit from its mask).
                static const float zb = [] { const char *e = std::getenv("VCS_SHADOW_ZBIAS"); return e ? static_cast<float>(std::atof(e)) : 128.0f; }();
                static const bool on2d = [] { const char *e = std::getenv("VCS_SHADOW_ZBIAS_2D"); return e && e[0] == '1'; }();
                if (zb != 0.0f && !native && s.zte && s.ztst == 2u && s.zmsk && s.tme && s.abe && (on2d || !s.zFar))
                    c.filterDest[3] = zb / 16777216.0f;
            }
            if (!m_dualSource)
            {
                toSingleSource(b, s.bc);
                if (b.constant)
                {
                    float k[4];
                    singleSourceConstant(s.bc, s.fix, k);
                    m_dev.setBlendConstant(k);
                }
            }

            // pass 1: pixels passing the alpha test (or all of them)
            auto submit = [&](rhi::Pipeline &pipeline)
            {
                m_dev.setPipeline(pipeline);
                m_dev.setVertexBuffer(*vertices, static_cast<uint32_t>(vertexOffset));
                updateConstants(*m_drawCb, &c, sizeof(c), m_drawCbLast, 0);
                m_dev.setConstants(0, *m_drawCb);
                if (native)
                    m_dev.setConstants(1, *m_worldCb);
                m_dev.setTexture(0, tex, hwSampler);
                if (native && native->instanceCount && s.mode == 5u) // [gta-recomp] one draw for all its instances (vs_lit_inst)
                    m_dev.drawInstanced(count, native->instanceCount, first);
                else
                    m_dev.draw(count, first);
            };
            auto submitBlended = [&](uint8_t m, bool zw)
            {
                if (b.pre && b.enable)
                {
                    GsBlend p = b;
                    p.pre = false;
                    p.premul = 3;
                    p.op = rhi::BlendOp::Add;
                    p.src = rhi::BlendFactor::DstColor;
                    p.dst = rhi::BlendFactor::One;
                    p.srcAlpha = rhi::BlendFactor::One;
                    p.dstAlpha = rhi::BlendFactor::Zero;
                    p.cInAlpha = false;
                    p.constant = false;
                    const int keep = c.blendCPremul[1];
                    c.blendCPremul[1] = 3;
                    submit(drawPipeline(p, m, depthOn, s.ztst, false, s.mode, drawSampleMode(c)));
                    c.blendCPremul[1] = keep;
                }
                if (b.post && b.enable)
                {
                    GsBlend p = b;
                    p.post = false;
                    submit(drawPipeline(p, m, depthOn, s.ztst, false, s.mode, drawSampleMode(c)));
                    GsBlend p2 = b;
                    p2.post = false;
                    p2.premul = 3;
                    p2.op = rhi::BlendOp::Add;
                    p2.src = rhi::BlendFactor::DstColor;
                    p2.dst = rhi::BlendFactor::One;
                    p2.srcAlpha = rhi::BlendFactor::One;
                    p2.dstAlpha = rhi::BlendFactor::Zero;
                    p2.cInAlpha = false;
                    p2.constant = false;
                    const int keep = c.blendCPremul[1];
                    c.blendCPremul[1] = 3;
                    submit(drawPipeline(p2, m, depthOn, s.ztst, zw, s.mode, drawSampleMode(c)));
                    c.blendCPremul[1] = keep;
                    return;
                }
                submit(drawPipeline(b, m, depthOn, s.ztst, zw, s.mode, drawSampleMode(c)));
            };
            if (ate && s.atst != 1u && afail != 0u)
            {
                // AFAIL other than KEEP: draw the passing pixels normally, the failing ones with the AFAIL mask
                submitBlended(mask, zwrite);
                c.atstArefAfailRt[2] = 1;
                if (afail == 1u) zwrite = false;                      // FB_ONLY
                else if (afail == 2u) mask = 0;                       // ZB_ONLY
                else { mask = static_cast<uint8_t>(mask & 7u); zwrite = false; } // RGB_ONLY
            }
            else if (!(ate && s.atst != 1u))
            {
                c.linearIipFgeAte[3] = 0; // no alpha test (ATST ALWAYS)
            }
            submitBlended(mask, zwrite);
        }

        // a draw that samples its own target reads a copy (D3D cannot sample a bound render target)
        rhi::Texture *feedbackCopy(rhi::Texture &target)
        {
            const rhi::TextureDesc &td = target.desc();
            if (!m_feedback || m_feedback->desc().width != td.width || m_feedback->desc().height != td.height)
                m_feedback = m_dev.createTexture({td.width, td.height, rhi::Format::RGBA8, rhi::UsageSampled, "gs feedback copy"});
            m_dev.copyTexture(*m_feedback, 0, 0, target, 0, 0, td.width, td.height);
            if (m_feedbackReported++ == 0)
                std::fprintf(stderr, "[gs-hw] a draw samples its own render target: reading a copy\n");
            return m_feedback.get();
        }

        rhi::Device &m_dev;
        uint32_t m_scale;
        bool m_ready = false;
        bool m_dualSource = true;
        std::unique_ptr<rhi::Buffer> m_vb, m_drawCb, m_quadCb, m_worldCb;
        std::unique_ptr<rhi::Buffer> m_instanceCb; // [gta-recomp] an instanced native draw's rows (gs_draw.hlsl b2)
        ConstShadow m_drawCbLast, m_worldCbLast; // [gta-recomp] updateConstants: what the two buffers hold
        std::vector<uint8_t> m_instanceCbLast;
        bool m_instanceCbValid = false;

        void updateInstanceCb(const float *data, size_t floats)
        {
            const size_t bytes = floats * sizeof(float);
            if (m_instanceCbValid && m_instanceCbLast.size() == bytes &&
                std::memcmp(m_instanceCbLast.data(), data, bytes) == 0)
                return;
            m_dev.updateBuffer(*m_instanceCb, data, bytes);
            m_dev.setConstants(2, *m_instanceCb);
            m_instanceCbLast.resize(bytes);
            std::memcpy(m_instanceCbLast.data(), data, bytes);
            m_instanceCbValid = true;
        }
        struct PipeSlot
        {
            uint64_t key = 0;
            rhi::Pipeline *pipe = nullptr;
            bool valid = false;
        };
        PipeSlot m_pipeCache[256]{};
        template <typename Slot, uint32_t Sets>
        struct Cache2Way // [gta-recomp] 2-way set-associative hot-path lookup (PS2X_HW_EXEC_CACHE=0 disables)
        {
            Slot sets[Sets][2]{};
            static uint32_t bucket(uint64_t k)
            {
                k ^= k >> 33;
                k *= 0xFF51AFD7ED558CCDull;
                return static_cast<uint32_t>(k >> 33) & (Sets - 1u);
            }
            Slot *find(uint64_t k)
            {
                Slot *s = sets[bucket(k)];
                if (s[0].valid && s[0].key == k)
                    return &s[0];
                if (s[1].valid && s[1].key == k)
                {
                    std::swap(s[0], s[1]);
                    return &s[0];
                }
                return nullptr;
            }
            void put(const Slot &v)
            {
                Slot *s = sets[bucket(v.key)];
                if (!(s[0].valid && s[0].key == v.key))
                    s[1] = s[0];
                s[0] = v;
            }
            void erase(uint64_t k)
            {
                Slot *s = sets[bucket(k)];
                if (s[0].valid && s[0].key == k)
                    s[0].valid = false;
                if (s[1].valid && s[1].key == k)
                    s[1].valid = false;
            }
            void clear()
            {
                for (uint32_t i = 0; i < Sets; ++i)
                {
                    sets[i][0].valid = false;
                    sets[i][1].valid = false;
                }
            }
        };
        struct MeshSlot
        {
            uint64_t key = 0;
            rhi::Buffer *buf = nullptr;
            int16_t minVertAlpha = -1;
            bool valid = false;
        };
        Cache2Way<MeshSlot, 8192u> m_meshCache;
        struct TexSlot
        {
            uint64_t key = 0;
            rhi::Texture *tex = nullptr;
            uint8_t minAlpha = 0;
            bool stochastic = false;
            bool valid = false;
            uint32_t bindlessSlot = 0;
            TexBacking *backing = nullptr;
        };
        Cache2Way<TexSlot, 4096u> m_texCache;
        uint32_t m_lastHudSceneFbp = ~0u;
        bool m_lastHudSceneWide = false;
        uint32_t m_cachedRtFbp = ~0u, m_cachedRtFbw = 0, m_cachedZbp = ~0u;
        bool m_cachedDepthOn = false;
        Rt *m_cachedRt = nullptr;
        Depth *m_cachedDepth = nullptr;
        void invalidateTargetCache()
        {
            m_cachedRt = nullptr;
            m_cachedDepth = nullptr;
        }
        void resetExecStateCache()
        {
            m_drawCbLast.valid = false;
            m_worldCbLast.valid = false;
            m_instanceCbValid = false;
            m_lastHudSceneFbp = ~0u;
            invalidateTargetCache();
        }
        struct MeshEntry
        {
            std::unique_ptr<rhi::Buffer> buf;
            int16_t minVertAlpha = -1;
        };
        std::unordered_map<uint64_t, MeshEntry> m_meshes; // native draws' vertex data
        std::unique_ptr<rhi::Buffer> m_nativeVb; // transient native vertices of the frame
        size_t m_nativeVbCapacity = 0;
        size_t m_vbCapacity = 0;
        std::unique_ptr<rhi::Sampler> m_point, m_linear, m_linearRepeat;
        uint32_t m_msaa = 1, m_anisotropy = 0;           // [gta-recomp] GSHwOptions
        std::unique_ptr<rhi::Sampler> m_anisoSampler[2][2]; // [gta-recomp] [U repeat][V repeat]
        std::unique_ptr<rhi::Sampler> m_gatherSampler[2][2]; // [gta-recomp] nearest, [U repeat][V repeat]: gs_draw.hlsl mode 3
        std::unique_ptr<rhi::Pipeline> m_blit, m_fillColor, m_fillDepth, m_droplets;
        std::unordered_map<uint64_t, std::unique_ptr<rhi::Pipeline>> m_drawPipelines;
        std::unordered_map<uint32_t, Rt> m_rts;
        std::vector<std::unique_ptr<rhi::Texture>> m_spareTargets; // [gta-recomp] spareTarget / makeTarget
        struct DroppedSize
        {
            uint32_t w = 0, h = 0;
            Scale scale;
        };
        std::unordered_map<uint32_t, DroppedSize> m_droppedSize; // [gta-recomp] dropRt / rtFor
        std::unordered_map<uint32_t, Depth> m_depth;
        std::unordered_map<uint64_t, TexEntry> m_textures;
        std::unordered_map<TexDedupKey, std::weak_ptr<TexBacking>, TexDedupHash> m_texDedup;

    public:
        static constexpr uint32_t kInitialWorldVbVerts = 1048576u;   // 32 MiB @ 32 B WorldIn stride
        static constexpr uint32_t kMaxWorldVbVerts = 8388608u;       // 256 MiB cap
        static constexpr uint32_t kInitialWorldIbIndices = 4194304u; // 16 MiB @ 4 B uint32 index
        static constexpr uint32_t kMaxWorldIbIndices = 33554432u;    // 128 MiB cap
        static constexpr uint32_t kInitialVisSlots = 16384u;
        static constexpr uint32_t kMaxVisSlots = 131072u;
        static constexpr uint32_t kMaxIndirectBuckets = 16u;

    private:

        void initIndirectAndHiZ()
        {
            const auto &caps = m_dev.capabilities();
            if (!caps.compute || !caps.indirectCount)
                return;
            const render::GsShaders &sh = render::gsShaders(m_dev.backend());
            if (!sh.hizMip0CS.data || !sh.hizMip0MsaaCS.data || !sh.hizDownsampleCS.data ||
                !sh.gpuCullPass1CS.data || !sh.gpuCullPass2CS.data || !sh.gpuUpdateVisCS.data)
                return;
            m_csHiZMip0 = m_dev.createComputePipeline({sh.hizMip0CS, "gs hiz mip0"});
            m_csHiZMip0Msaa = m_dev.createComputePipeline({sh.hizMip0MsaaCS, "gs hiz mip0 msaa"});
            m_csHiZDownsample = m_dev.createComputePipeline({sh.hizDownsampleCS, "gs hiz downsample"});
            if (sh.hizTailCS.data)
                m_csHiZTail = m_dev.createComputePipeline({sh.hizTailCS, "gs hiz tail"});
            m_csCullPass1 = m_dev.createComputePipeline({sh.gpuCullPass1CS, "gs gpu cull pass1"});
            m_csCullPass2 = m_dev.createComputePipeline({sh.gpuCullPass2CS, "gs gpu cull pass2"});
            m_csUpdateVis = m_dev.createComputePipeline({sh.gpuUpdateVisCS, "gs gpu update vis"});
            m_hizCb = m_dev.createBuffer({sizeof(render::GpuHiZParams), rhi::BufferUsage::Constant, true, "gs hiz cb"});
            m_cullCb = m_dev.createBuffer({sizeof(render::GpuCullParams), rhi::BufferUsage::Constant, true, "gs cull cb"});
            m_bucketCountBuf = m_dev.createBuffer({size_t(kMaxIndirectBuckets) * sizeof(uint32_t),
                                                   rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false,
                                                   "world bucket counts", sizeof(uint32_t)});
            std::vector<uint32_t> initVis(kInitialVisSlots, 1u);
            m_visHistoryBuf = m_dev.createBuffer({initVis.size() * sizeof(uint32_t), rhi::BufferUsage::Storage, false,
                                                  "world vis history", sizeof(uint32_t)},
                                                 initVis.data());
            if (m_visHistoryBuf)
            {
                m_visCapSlots = kInitialVisSlots;
                m_visAlloc.init(kInitialVisSlots);
            }
            const bool pipesOk = m_csHiZMip0 && m_csHiZMip0Msaa && m_csHiZDownsample && m_csCullPass1 && m_csCullPass2 &&
                                 m_csUpdateVis && m_hizCb && m_cullCb && m_bucketCountBuf && m_visHistoryBuf;
            if (pipesOk && ensureIndirectCandCapacity(16384u))
                m_indirectWorldReady = true;
            else
            {
                m_csHiZMip0.reset();
                m_csHiZMip0Msaa.reset();
                m_csHiZDownsample.reset();
                m_csHiZTail.reset();
                m_csCullPass1.reset();
                m_csCullPass2.reset();
                m_csUpdateVis.reset();
                m_hizCb.reset();
                m_cullCb.reset();
                m_bucketCountBuf.reset();
                m_visHistoryBuf.reset();
                m_visCapSlots = 0u;
                m_visAlloc.init(0u);
                m_indirectWorldReady = false;
            }
        }

        void initWorldArena()
        {
            m_worldVb = m_dev.createBuffer(
                {size_t(kInitialWorldVbVerts) * 32u, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false,
                 "world arena vb"});
            m_worldIb = m_dev.createBuffer(
                {size_t(kInitialWorldIbIndices) * sizeof(uint32_t), rhi::BufferUsage::Index | rhi::BufferUsage::Storage,
                 false, "world arena ib"});
            if (m_worldVb && m_worldIb)
            {
                m_worldVbCapVerts = kInitialWorldVbVerts;
                m_worldIbCapIndices = kInitialWorldIbIndices;
                m_vbAlloc.init(kInitialWorldVbVerts);
                m_ibAlloc.init(kInitialWorldIbIndices);
            }
            if (!m_anisotropy)
            {
                m_linearClampRepeat = m_dev.createSampler({rhi::Filter::Linear, rhi::Wrap::Clamp, rhi::Wrap::Repeat});
                m_linearRepeatClamp = m_dev.createSampler({rhi::Filter::Linear, rhi::Wrap::Repeat, rhi::Wrap::Clamp});
            }
            rhi::Sampler *bindlessSamplers[10] = {
                m_point.get(),
                m_linear.get(),
                m_linearRepeat.get(),
                m_gatherSampler[0][1].get(),
                m_gatherSampler[1][0].get(),
                m_gatherSampler[1][1].get(),
                m_anisotropy ? m_anisoSampler[0][0].get() : m_linear.get(),
                m_anisotropy ? m_anisoSampler[0][1].get() : m_linearClampRepeat.get(),
                m_anisotropy ? m_anisoSampler[1][0].get() : m_linearRepeatClamp.get(),
                m_anisotropy ? m_anisoSampler[1][1].get() : m_linearRepeat.get(),
            };
            const bool samplersOk = std::all_of(std::begin(bindlessSamplers), std::end(bindlessSamplers),
                                                [](rhi::Sampler *s) { return s != nullptr; });
            if (m_worldVb && m_worldIb && samplersOk && ensureChunkCapacity(4096u))
            {
                for (uint32_t s = 0u; s < 10u; ++s)
                    m_dev.setBindlessSampler(s, bindlessSamplers[s]);
                m_gpuWorldReady = true;
                if (indirectEnabled())
                    initIndirectAndHiZ();
            }
            else
            {
                m_worldVb.reset();
                m_worldIb.reset();
                m_chunkIdVb.reset();
                m_chunkMetaBuf.reset();
                m_chunkConstBuf.reset();
                m_linearClampRepeat.reset();
                m_linearRepeatClamp.reset();
                m_worldVbCapVerts = m_worldIbCapIndices = m_chunkCap = 0u;
                m_vbAlloc.init(0u);
                m_ibAlloc.init(0u);
                m_gpuWorldReady = false;
            }
        }

        bool ensureChunkCapacity(uint32_t minCap)
        {
            if (minCap <= m_chunkCap && m_chunkIdVb && m_chunkMetaBuf && m_chunkConstBuf)
                return true;
            uint32_t newCap = std::max<uint32_t>(m_chunkCap ? m_chunkCap : 4096u, 4096u);
            while (newCap < minCap)
            {
                if (newCap > UINT32_MAX / 2u)
                    return false;
                newCap *= 2u;
            }
            std::vector<uint32_t> ids(newCap);
            for (uint32_t i = 0u; i < newCap; ++i)
                ids[i] = i;
            auto newIdVb = m_dev.createBuffer(
                {size_t(newCap) * sizeof(uint32_t), rhi::BufferUsage::Vertex, false, "world chunk ids"}, ids.data());
            auto newMetaBuf = m_dev.createBuffer(
                {size_t(newCap) * sizeof(render::GpuChunkMeta), rhi::BufferUsage::Storage, false, "world chunk meta",
                 sizeof(render::GpuChunkMeta)});
            auto newConstBuf = m_dev.createBuffer(
                {size_t(newCap) * sizeof(render::GpuWorldConstants), rhi::BufferUsage::Storage, false, "world chunk consts",
                 sizeof(render::GpuWorldConstants)});
            if (!newIdVb || !newMetaBuf || !newConstBuf)
                return false;
            if (m_chunkCap > 0u && m_chunkMetaBuf && m_chunkConstBuf)
            {
                endPass();
                m_dev.copyBuffer(*newMetaBuf, 0u, *m_chunkMetaBuf, 0u, size_t(m_chunkCap) * sizeof(render::GpuChunkMeta));
                m_dev.copyBuffer(*newConstBuf, 0u, *m_chunkConstBuf, 0u, size_t(m_chunkCap) * sizeof(render::GpuWorldConstants));
            }
            m_chunkIdVb = std::move(newIdVb);
            m_chunkMetaBuf = std::move(newMetaBuf);
            m_chunkConstBuf = std::move(newConstBuf);
            m_chunkCap = newCap;
            m_gpuChunkMetaShadow.resize(newCap);
            m_gpuChunkConstShadow.resize(newCap);
            return true;
        }

        bool growArenaBuffer(std::unique_ptr<rhi::Buffer> &buf, uint32_t &capElems, render::ArenaFreeList &alloc,
                             uint32_t needed, uint32_t elemBytes, rhi::BufferUsage usage, uint32_t maxCap,
                             const char *debugName)
        {
            if (capElems == 0u || capElems >= maxCap)
                return false;
            const uint64_t trailing = alloc.trailingFreeCount();
            const uint64_t neededTail = needed > trailing ? (uint64_t(needed) - trailing) : 0ull;
            const uint64_t minTarget = uint64_t(capElems) + neededTail;
            if (minTarget > maxCap)
                return false;
            uint32_t newCap = capElems;
            while (uint64_t(newCap) < minTarget)
                newCap = (newCap <= maxCap / 2u) ? (newCap * 2u) : maxCap;
            auto newBuf = m_dev.createBuffer({size_t(newCap) * elemBytes, usage, false, debugName});
            if (!newBuf)
                return false;
            if (buf && capElems > 0u)
                m_dev.copyBuffer(*newBuf, 0u, *buf, 0u, size_t(capElems) * elemBytes);
            buf = std::move(newBuf);
            capElems = newCap;
            alloc.growCapacity(newCap);
            return true;
        }

        void ingestWorldMesh(const MeshCreate &m)
        {
            const uint32_t maxVerts = static_cast<uint32_t>(m.bytes.size() / 32u);
            const uint32_t vertCount = (m.count > 0u && m.count <= maxVerts) ? m.count : maxVerts;
            if (vertCount == 0u)
                return;
            if (auto prev = m_arenaMeshes.find(m.key); prev != m_arenaMeshes.end())
            {
                m_vbAlloc.deferFree(prev->second.vbOffset, prev->second.vbCount, m_arenaFrame);
                m_ibAlloc.deferFree(prev->second.ibOffset, prev->second.ibCount, m_arenaFrame);
                if (prev->second.visSlot != ~0u)
                    m_visAlloc.deferFree(prev->second.visSlot, 1u, m_arenaFrame);
                m_arenaMeshes.erase(prev);
            }
            std::vector<uint32_t> *prefixPtr = (vertCount <= 256u) ? &m_arenaTmpPrefix : nullptr;
            float aabbMin[3]{}, aabbMax[3]{}, sphere[4]{};
            render::buildWorldStripIndices(m.bytes.data(), vertCount, m_arenaTmpIndices, prefixPtr, aabbMin, aabbMax,
                                           sphere);

            ArenaMesh am;
            std::memcpy(am.aabbMin, aabbMin, sizeof(aabbMin));
            std::memcpy(am.aabbMax, aabbMax, sizeof(aabbMax));
            std::memcpy(am.boundingSphere, sphere, sizeof(sphere));
            am.minVertAlpha = m.minVertAlpha;
            am.lastUsedFrame = m_arenaFrame;
            if (prefixPtr)
                am.prefixCounts = *prefixPtr;

            if (m_arenaTmpIndices.empty())
            {
                m_arenaMeshes.emplace(m.key, std::move(am));
                return;
            }

            // [gta-recomp] copyBuffer / updateBufferRegion implicitly end any active backend render pass; keep
            // RhiExecutor::m_inPass synchronized so subsequent draws call beginPass() again instead of dropping.
            endPass();

            const uint32_t ibCount = static_cast<uint32_t>(m_arenaTmpIndices.size());
            uint32_t vbOffset = 0u;
            if (!m_vbAlloc.allocate(vertCount, vbOffset))
            {
                if (!growArenaBuffer(m_worldVb, m_worldVbCapVerts, m_vbAlloc, vertCount, 32u,
                                     rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, kMaxWorldVbVerts,
                                     "world arena vb") ||
                    !m_vbAlloc.allocate(vertCount, vbOffset))
                {
                    std::fprintf(stderr, "[gs-hw] world arena VB full (need %u verts, cap %u)\n", vertCount,
                                 m_worldVbCapVerts);
                    return;
                }
            }

            uint32_t ibOffset = 0u;
            if (!m_ibAlloc.allocate(ibCount, ibOffset))
            {
                if (!growArenaBuffer(m_worldIb, m_worldIbCapIndices, m_ibAlloc, ibCount, sizeof(uint32_t),
                                     rhi::BufferUsage::Index | rhi::BufferUsage::Storage, kMaxWorldIbIndices,
                                     "world arena ib") ||
                    !m_ibAlloc.allocate(ibCount, ibOffset))
                {
                    m_vbAlloc.deferFree(vbOffset, vertCount, m_arenaFrame);
                    std::fprintf(stderr, "[gs-hw] world arena IB full (need %u indices, cap %u)\n", ibCount,
                                 m_worldIbCapIndices);
                    return;
                }
            }

            uint32_t visSlot = ~0u;
            if (m_indirectWorldReady)
            {
                if (!m_visAlloc.allocate(1u, visSlot))
                {
                    if (!growArenaBuffer(m_visHistoryBuf, m_visCapSlots, m_visAlloc, 1u, sizeof(uint32_t),
                                         rhi::BufferUsage::Storage, kMaxVisSlots, "world vis history") ||
                        !m_visAlloc.allocate(1u, visSlot))
                    {
                        m_vbAlloc.deferFree(vbOffset, vertCount, m_arenaFrame);
                        m_ibAlloc.deferFree(ibOffset, ibCount, m_arenaFrame);
                        std::fprintf(stderr, "[gs-hw] world vis slots full (cap %u)\n", m_visCapSlots);
                        return;
                    }
                }
                const uint32_t one = 1u;
                m_dev.updateBufferRegion(*m_visHistoryBuf, size_t(visSlot) * sizeof(uint32_t), &one, sizeof(one));
            }

            m_dev.updateBufferRegion(*m_worldVb, size_t(vbOffset) * 32u, m.bytes.data(), size_t(vertCount) * 32u);
            m_dev.updateBufferRegion(*m_worldIb, size_t(ibOffset) * sizeof(uint32_t), m_arenaTmpIndices.data(),
                                     size_t(ibCount) * sizeof(uint32_t));
            am.vbOffset = vbOffset;
            am.vbCount = vertCount;
            am.ibOffset = ibOffset;
            am.ibCount = ibCount;
            am.visSlot = visSlot;
            m_arenaMeshes.emplace(m.key, std::move(am));
        }

        void releaseTexEntry(TexEntry &entry)
        {
            if (!entry.backing)
                return;
            if (entry.backing.use_count() == 1)
            {
                if (entry.backing->hasDedupKey)
                    m_texDedup.erase(entry.backing->dedupKey);
                if (entry.backing->bindlessSlot != 0u)
                {
                    m_dev.unregisterBindlessTexture(entry.backing->bindlessSlot);
                    if (m_activeBindlessCount > 0u)
                        --m_activeBindlessCount;
                    entry.backing->bindlessSlot = 0u;
                }
            }
            entry.backing.reset();
        }

        bool tryReuseDedupBacking(uint64_t texKey, const TexDedupKey &dk)
        {
            if (!texDedupEnabled())
                return false;
            auto it = m_texDedup.find(dk);
            if (it == m_texDedup.end())
                return false;
            std::shared_ptr<TexBacking> existing = it->second.lock();
            if (!existing || !existing->tex)
            {
                m_texDedup.erase(it);
                return false;
            }
            m_textures[texKey].backing = std::move(existing);
            ++m_texDedupHits;
            return true;
        }

        void installNewTexBacking(uint64_t texKey, std::unique_ptr<rhi::Texture> tex, bool stochastic, uint8_t minAlpha,
                                  bool hasHash, const TexDedupKey &dk)
        {
            auto backing = std::make_shared<TexBacking>();
            backing->tex = std::move(tex);
            backing->stochastic = stochastic;
            backing->minAlpha = minAlpha;
            backing->lastBindlessFrame = m_arenaFrame;
            if (hasHash && texDedupEnabled() && backing->tex)
            {
                TexDedupKey actual = dk;
                actual.format = uint32_t(backing->tex->desc().format);
                actual.mipLevels = backing->tex->desc().mipLevels;
                backing->hasDedupKey = true;
                backing->dedupKey = actual;
                m_texDedup[actual] = backing;
            }
            m_textures[texKey].backing = std::move(backing);
        }

        uint32_t ensureBindlessSlot(TexBacking &backing)
        {
            if (backing.bindlessSlot != 0u)
                return backing.bindlessSlot;
            if (!m_gpuWorldReady || !backing.tex)
                return 0u;
            const rhi::TextureDesc &td = backing.tex->desc();
            if ((td.usage & (rhi::UsageRenderTarget | rhi::UsageDepth)) != 0u || td.samples > 1u)
                return 0u;
            backing.bindlessSlot = m_dev.registerBindlessTexture(backing.tex.get(), nullptr);
            if (backing.bindlessSlot != 0u)
            {
                ++m_activeBindlessCount;
                backing.lastBindlessFrame = m_arenaFrame;
            }
            return backing.bindlessSlot;
        }

        uint32_t resolveBindlessTexSlot(uint64_t texKey)
        {
            if (!m_gpuWorldReady)
                return 0u;
            return resolveNonRtTex(texKey, true).bindlessSlot;
        }

        void trimBindlessPool()
        {
            static const bool trimOn = !(std::getenv("PS2X_HW_ARENA_TRIM") && *std::getenv("PS2X_HW_ARENA_TRIM") == '0');
            if (!trimOn || !m_gpuWorldReady)
                return;
            const uint32_t maxSlots = m_dev.capabilities().maxBindlessTextures;
            if (maxSlots == 0u || m_activeBindlessCount * 100u < uint64_t(maxSlots) * 80u)
                return;
            std::vector<TexBacking *> stale;
            stale.reserve(64u);
            for (const auto &kv : m_textures)
            {
                TexBacking *b = kv.second.backing.get();
                if (b && b->bindlessSlot != 0u && b->lastBindlessFrame + 300u < m_arenaFrame)
                    stale.push_back(b);
            }
            if (stale.empty())
                return;
            std::sort(stale.begin(), stale.end());
            stale.erase(std::unique(stale.begin(), stale.end()), stale.end());
            const size_t retireCount = std::min<size_t>(32u, stale.size());
            std::nth_element(stale.begin(), stale.begin() + static_cast<ptrdiff_t>(retireCount), stale.end(),
                             [](const TexBacking *a, const TexBacking *b) { return a->lastBindlessFrame < b->lastBindlessFrame; });
            bool retiredAny = false;
            for (size_t i = 0; i < retireCount; ++i)
            {
                TexBacking *b = stale[i];
                if (b->bindlessSlot != 0u)
                {
                    m_dev.unregisterBindlessTexture(b->bindlessSlot);
                    b->bindlessSlot = 0u;
                    if (m_activeBindlessCount > 0u)
                        --m_activeBindlessCount;
                    retiredAny = true;
                }
            }
            if (retiredAny)
            {
                m_texCache.clear();
                ++m_arenaTexGen;
            }
        }

        void logArenaStatsIfEnabled()
        {
            static const bool enabled = std::getenv("PS2X_HW_ARENA_STATS") && *std::getenv("PS2X_HW_ARENA_STATS") != '0';
            if (!enabled || !m_gpuWorldReady)
                return;
            static uint64_t logFrames = 0;
            static auto since = ps2x::hostNow();
            ++logFrames;
            if (ps2x::hostNow() - since < std::chrono::seconds(5))
                return;
            std::fprintf(stderr,
                         "[world-arena] frames=%llu arenaDraws=%llu indirectBatches=%llu indirectCalls=%llu indirectSubs=%llu "
                         "fallback=%llu(tr=%llu,rt=%llu,mesh=%llu,idx=%llu,tex=%llu[null=%llu,full=%llu],cap=%llu,pre=%llu) "
                         "frameChunks=%u chunksResident=%zu vb=%u/%u(%u%%) ib=%u/%u(%u%%) bindless=%u/%u texDedupHits=%llu\n",
                         static_cast<unsigned long long>(logFrames),
                         static_cast<unsigned long long>(m_arenaDrawsExecuted),
                         static_cast<unsigned long long>(m_indirectBatches),
                         static_cast<unsigned long long>(m_indirectCalls),
                         static_cast<unsigned long long>(m_indirectSubs),
                         static_cast<unsigned long long>(m_arenaFallbackDraws),
                         static_cast<unsigned long long>(m_arenaFallbackByReason[1]),
                         static_cast<unsigned long long>(m_arenaFallbackByReason[2]),
                         static_cast<unsigned long long>(m_arenaFallbackByReason[3]),
                         static_cast<unsigned long long>(m_arenaFallbackByReason[4]),
                         static_cast<unsigned long long>(m_arenaFallbackByReason[5]),
                         static_cast<unsigned long long>(m_arenaFallbackTexNull),
                         static_cast<unsigned long long>(m_arenaFallbackBindlessFull),
                         static_cast<unsigned long long>(m_arenaFallbackByReason[6]),
                         static_cast<unsigned long long>(m_arenaFallbackByReason[7]),
                         m_frameChunkBase, m_arenaMeshes.size(),
                         m_vbAlloc.allocatedCount(), m_vbAlloc.capacity(), m_vbAlloc.utilizationPercent(),
                         m_ibAlloc.allocatedCount(), m_ibAlloc.capacity(), m_ibAlloc.utilizationPercent(),
                         m_activeBindlessCount, m_dev.capabilities().maxBindlessTextures,
                         static_cast<unsigned long long>(m_texDedupHits));
            m_arenaDrawsExecuted = m_indirectBatches = m_indirectCalls = m_indirectSubs = m_arenaFallbackDraws = logFrames = 0u;
            m_arenaFallbackTexNull = m_arenaFallbackBindlessFull = 0u;
            std::memset(m_arenaFallbackByReason, 0, sizeof(m_arenaFallbackByReason));
            since = ps2x::hostNow();
        }

        struct RetiredResource
        {
            uint64_t frame = 0;
            std::unique_ptr<rhi::Buffer> buf;
            std::unique_ptr<rhi::Texture> tex;
        };

        bool m_gpuWorldReady = false;
        bool m_indirectWorldReady = false;
        std::unique_ptr<rhi::Buffer> m_worldVb, m_worldIb, m_chunkIdVb, m_chunkMetaBuf, m_chunkConstBuf;
        uint32_t m_worldVbCapVerts = 0, m_worldIbCapIndices = 0, m_chunkCap = 0;
        uint32_t m_activeBindlessCount = 0;
        render::ArenaFreeList m_vbAlloc, m_ibAlloc, m_visAlloc;
        uint64_t m_arenaFrame = 0;
        uint64_t m_arenaTexGen = 0;
        uint32_t m_frameChunkBase = 0;
        size_t m_arenaBatchPreparedUntil = 0;
        uint64_t m_arenaDrawsExecuted = 0, m_indirectBatches = 0, m_indirectCalls = 0, m_indirectSubs = 0;
        uint64_t m_arenaFallbackDraws = 0, m_texDedupHits = 0;
        uint64_t m_arenaFallbackByReason[8]{};
        uint64_t m_arenaFallbackTexNull = 0, m_arenaFallbackBindlessFull = 0;
        std::unordered_map<uint64_t, ArenaMesh> m_arenaMeshes;
        std::vector<render::GpuChunkMeta> m_batchMetaTmp, m_gpuChunkMetaShadow;
        std::vector<render::GpuWorldConstants> m_batchConstTmp, m_frameWorldConsts, m_gpuChunkConstShadow;
        struct LitBatchCmd
        {
            bool skip = false;
            uint32_t instOffset = 0;
            uint32_t instCount = 0;
        };
        std::vector<LitBatchCmd> m_litBatchCmds;
        std::vector<float> m_litBatchInstances;

        void prepareLitBatches(const Frame &f)
        {
            m_litBatchCmds.clear();
            m_litBatchInstances.clear();
            if (!litBatchEnabled() || f.nativeDraws.empty())
                return;
            m_litBatchCmds.resize(f.nativeDraws.size());

            auto isBatchableLit = [&](uint32_t drawIdx) -> bool {
                const NativeDrawCmd &n = f.nativeDraws[drawIdx];
                return n.kind == GSNativeDraw::VcsLit && !n.transient && n.instanceCount == 0u && n.drawCount > 0u &&
                       n.s.mode == 4u && m_meshes.find(n.meshKey) != m_meshes.end();
            };
            auto isOpaqueLit = [&](uint32_t drawIdx) -> bool {
                const NativeDrawCmd &n = f.nativeDraws[drawIdx];
                return !n.s.abe && !n.s.ate && n.s.zte && !n.s.zmsk && isBatchableLit(drawIdx);
            };
            auto appendInstRows = [&](const NativeDrawCmd &n) {
                const float *c = n.constants;
                m_litBatchInstances.insert(m_litBatchInstances.end(), c + 0, c + 16);
                m_litBatchInstances.insert(m_litBatchInstances.end(), c + 32, c + 48);
                m_litBatchInstances.insert(m_litBatchInstances.end(), c + 48, c + 60);
            };
            auto sharedConstsMatch = [](const NativeDrawCmd &a, const NativeDrawCmd &b) -> bool {
                return std::memcmp(a.constants + 16, b.constants + 16, 16 * sizeof(float)) == 0 &&
                       std::memcmp(a.constants + 60, b.constants + 60, 28 * sizeof(float)) == 0 &&
                       std::memcmp(a.constants + 124, b.constants + 124, 4 * sizeof(float)) == 0;
            };

            size_t i = 0;
            while (i < f.cmds.size())
            {
                if (f.cmds[i].type != CmdType::NativeDraw || !isBatchableLit(f.cmds[i].index))
                {
                    ++i;
                    continue;
                }
                if (isOpaqueLit(f.cmds[i].index))
                {
                    size_t runEnd = i + 1;
                    while (runEnd < f.cmds.size() && f.cmds[runEnd].type == CmdType::NativeDraw &&
                           isOpaqueLit(f.cmds[runEnd].index))
                        ++runEnd;
                    for (size_t a = i; a < runEnd; ++a)
                    {
                        const uint32_t firstIdx = f.cmds[a].index;
                        if (m_litBatchCmds[firstIdx].skip)
                            continue;
                        const NativeDrawCmd &first = f.nativeDraws[firstIdx];
                        static thread_local std::vector<uint32_t> groupIndices;
                        groupIndices.clear();
                        groupIndices.push_back(firstIdx);
                        for (size_t b = a + 1; b < runEnd && groupIndices.size() < GSNativeDraw::kMaxInstances; ++b)
                        {
                            const uint32_t curIdx = f.cmds[b].index;
                            if (m_litBatchCmds[curIdx].skip)
                                continue;
                            const NativeDrawCmd &cur = f.nativeDraws[curIdx];
                            if (cur.meshKey == first.meshKey && cur.drawCount == first.drawCount &&
                                std::memcmp(&cur.s, &first.s, sizeof(HwState)) == 0 && sharedConstsMatch(cur, first))
                            {
                                groupIndices.push_back(curIdx);
                            }
                        }
                        if (groupIndices.size() >= 2u)
                        {
                            const uint32_t offset = static_cast<uint32_t>(m_litBatchInstances.size());
                            for (size_t g = 0; g < groupIndices.size(); ++g)
                            {
                                const uint32_t idx = groupIndices[g];
                                appendInstRows(f.nativeDraws[idx]);
                                if (g > 0)
                                    m_litBatchCmds[idx].skip = true;
                            }
                            m_litBatchCmds[firstIdx].instOffset = offset;
                            m_litBatchCmds[firstIdx].instCount = static_cast<uint32_t>(groupIndices.size());
                        }
                    }
                    i = runEnd;
                    continue;
                }
                const uint32_t firstIdx = f.cmds[i].index;
                const NativeDrawCmd &first = f.nativeDraws[firstIdx];
                size_t j = i + 1;
                while (j < f.cmds.size() && (j - i) < GSNativeDraw::kMaxInstances)
                {
                    if (f.cmds[j].type != CmdType::NativeDraw)
                        break;
                    const uint32_t curIdx = f.cmds[j].index;
                    if (!isBatchableLit(curIdx))
                        break;
                    const NativeDrawCmd &cur = f.nativeDraws[curIdx];
                    if (cur.meshKey != first.meshKey || cur.drawCount != first.drawCount ||
                        std::memcmp(&cur.s, &first.s, sizeof(HwState)) != 0 || !sharedConstsMatch(cur, first))
                        break;
                    ++j;
                }
                const uint32_t count = static_cast<uint32_t>(j - i);
                if (count >= 2u)
                {
                    const uint32_t offset = static_cast<uint32_t>(m_litBatchInstances.size());
                    for (size_t k = i; k < j; ++k)
                    {
                        const uint32_t idx = f.cmds[k].index;
                        appendInstRows(f.nativeDraws[idx]);
                        if (k > i)
                            m_litBatchCmds[idx].skip = true;
                    }
                    m_litBatchCmds[firstIdx].instOffset = offset;
                    m_litBatchCmds[firstIdx].instCount = count;
                }
                i = j;
            }
        }
        std::vector<PreparedArenaCmd> m_preparedArenaCmds;
        std::vector<ArenaSubDraw> m_preparedArenaSubs;
        std::unique_ptr<rhi::Sampler> m_linearClampRepeat, m_linearRepeatClamp;
        std::vector<uint32_t> m_arenaTmpIndices, m_arenaTmpPrefix;
        std::unique_ptr<rhi::ComputePipeline> m_csHiZMip0, m_csHiZMip0Msaa, m_csHiZDownsample, m_csHiZTail;
        std::unique_ptr<rhi::ComputePipeline> m_csCullPass1, m_csCullPass2, m_csUpdateVis;
        std::unique_ptr<rhi::Texture> m_hizTex;
        uint32_t m_hizW = 0, m_hizH = 0, m_hizMips = 0;
        bool m_frameHiZBuilt = false, m_hizEverValid = false;
        rhi::Texture *m_frameHiZDepth = nullptr;
        std::unique_ptr<rhi::Buffer> m_hizCb, m_cullCb, m_candBuf, m_indirectArgsBuf, m_bucketCountBuf;
        std::unique_ptr<rhi::Buffer> m_visibleChunkIdsBuf, m_retryListBuf, m_visHistoryBuf, m_frozenConstBuf;
        uint32_t m_indirectCap = 0, m_visCapSlots = 0, m_frozenConstCap = 0;
        std::vector<render::GpuCullCandidate> m_candTmp;
        std::vector<render::GpuWorldConstants> m_frozenSlotConsts, m_frozenBatchConstsTmp;
        std::vector<uint8_t> m_frozenSlotHas;
        bool m_hizFreezeCollecting = false, m_hizFrozenSnapValid = false;
        float m_frozenTargetW = 0.0f, m_frozenTargetH = 0.0f;
        std::vector<RetiredResource> m_retiredResources;
        std::unique_ptr<rhi::Texture> m_display, m_feedback;
        std::unordered_map<uint32_t, HudLayer> m_hud; // [gta-recomp] native HUD layer per frame buffer
        // [gta-recomp] Per frame buffer, the shape (wide or 4:3) of the frame that last drew into it; a plain copy carries
        // it along like the HUD layer. VCS shows the previous frame (its finished picture is copied into the displayed
        // buffer at the start of the next), so the picture on screen at a switch is the other shape's.
        std::unordered_map<uint32_t, bool> m_shapeOf;
        bool m_execWide = true;

    public:
        bool shapeOf(uint32_t fbp, bool fallback) const
        {
            auto it = m_shapeOf.find(fbp);
            return it != m_shapeOf.end() ? it->second : fallback;
        }

    private:
        std::unique_ptr<rhi::Buffer> m_hudVb;
        std::vector<HwVertex> m_hudShifted;
        Scale m_frameScale{0.0f, 0.0f}; // [gta-recomp] the native frame's scale (x 0: off; setFrameSize)
        std::unique_ptr<rhi::Texture> m_postBloom[2], m_postTrails; // [gta-recomp] native post-effect buffers
        // [gta-recomp] the motion blur's frame history (blurHistoryKeep / blurHistoryPick)
        std::vector<BlurPicture> m_blurHistory;
        uint32_t m_blurSrcFbp = ~0u, m_blurShownFbp = ~0u;
        int64_t m_blurLastNs = 0, m_blurShownNs = 0, m_blurAgeNs = 0, m_blurStatsNs = 0;
        uint64_t m_blurBlends = 0, m_blurFromHistory = 0;
        double m_blurAgeSumMs = 0.0;
        std::unique_ptr<rhi::Buffer> m_postVb;
        size_t m_postVbCapacity = 0;
        std::vector<HwVertex> m_postVerts;
        std::unique_ptr<rhi::Buffer> m_dropVb;
        size_t m_dropVbCapacity = 0;
        std::vector<DropVertex> m_dropVerts;
        size_t m_hudVbCapacity = 0;
        std::unique_ptr<rhi::Texture> m_hudDepth;
        uint32_t m_displayW = 640, m_displayH = 448;
        std::unordered_set<uint32_t> m_reportedBlend;
        uint64_t m_feedbackReported = 0;
        bool m_filterReported = false; // [gta-recomp] the first filtered copy (gsHwSetTargetFilter) logged
        bool m_inPass = false;
        rhi::Texture *m_passColor = nullptr, *m_passDepth = nullptr;
    };

    class HwBackend;
    std::atomic<HwBackend *> g_activeHwBackend{nullptr};

    // ------------------------------------------------------------------------------------------------------
    class HwBackend final : public GSHwBackendHandle, public GSHwPresenter
    {
    public:
        explicit HwBackend(const GSHwOptions &o)
            : m_scale(o.scale), m_nativeFrame(o.nativeFrame), m_msaa(o.msaa), m_anisotropy(o.anisotropy)
        {
            m_frame = std::make_unique<Frame>();
            HwBackend *expectedNull = nullptr;
            m_isPrimaryBackend = g_activeHwBackend.compare_exchange_strong(expectedNull, this, std::memory_order_acq_rel);
            if (m_isPrimaryBackend)
            {
                g_lastBatchBlank.store(false, std::memory_order_relaxed);
                (void)tex1MipsFlag(); // [gta-recomp][sa] register control command before ps2control::start()
                auto &rc = ps2_upload_cache::receiverCache();
                rc.evictCtx = this;
                rc.onEvictGif = &HwBackend::onEvictPinnedGifSlot;
                rc.onEvictNative = &HwBackend::onEvictPinnedNativeSlot;
            }
        }
        ~HwBackend() override
        {
            if (m_isPrimaryBackend)
            {
                g_lastBatchBlank.store(false, std::memory_order_relaxed);
                HwBackend *expected = this;
                g_activeHwBackend.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
                ps2SetFramesQueued(0u);
                auto &rc = ps2_upload_cache::receiverCache();
                if (rc.evictCtx == this)
                {
                    rc.onEvictGif = nullptr;
                    rc.onEvictNative = nullptr;
                    rc.evictCtx = nullptr;
                }
            }
            stopTextureMakers();
        } // [gta-recomp]
        bool m_isPrimaryBackend = false;

        // ---- GSRasterBackend (game thread) ----------------------------------------------------------------
        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            m_cpu.Initialize(vram, vramSize);
            m_textureVram = vram; // [gta-recomp] read-only, after materializing queued texture uploads
        }
        // [gta-recomp] PS2X_HW_UPLOAD_FAST=0 restores the original upload/CLUT/memo bookkeeping; PS2X_HW_MESH_PROMOTE=0
        // creates static GPU buffers on the first sight of every mesh key.
        static bool fastUploadOpt()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_UPLOAD_FAST");
                return !(e && e[0] == '0');
            }();
            return on;
        }
        static bool meshPromoteOpt()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_MESH_PROMOTE");
                return !(e && e[0] == '0');
            }();
            return on;
        }
        static bool lazyMeshOpt()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_LAZY_MESH");
                const char *v = std::getenv("VCS_HLE_LAZY_MESH");
                return !(e && e[0] == '0') && !(v && v[0] == '0');
            }();
            return on;
        }
        void Reset() override
        {
            m_cpu.Reset();
            m_cpuTransferDirty = false;
            m_lastClut.valid = false;
            std::fill(m_blockLastWriter.begin(), m_blockLastWriter.end(), UINT64_MAX);
            std::fill(m_meshSeen.begin(), m_meshSeen.end(), 0ull);
        }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            if (batch.vertexCount == 0u)
                return;
            HwState s{};
            if (!buildState(batch, s))
                return;
            const uint8_t type = batch.state.prim.type;
            const auto &ctx = batch.state.context;
            const float ofx = ctx.xyoffset.ofx / 16.0f, ofy = ctx.xyoffset.ofy / 16.0f;
            const float zs = (ctx.zbuf.psm == GS_PSM_Z32) ? (1.0f / 4294967296.0f)
                           : (ctx.zbuf.psm == GS_PSM_Z16 || ctx.zbuf.psm == GS_PSM_Z16S) ? (1.0f / 65536.0f)
                                                                                         : (1.0f / 16777216.0f);
            auto mk = [&](const GSVertex &v) { return hwVertex(batch.state, v, ofx, ofy, zs); };
            HwVertex out[6];
            uint32_t n = 0;
            if (type == GS_PRIM_SPRITE && batch.vertexCount >= 2)
            {
                // Sprite: corners from v0/v1, everything else from v1.
                HwVertex a = mk(batch.vertices[0]), b = mk(batch.vertices[1]);
                HwVertex c = b, d = b;
                c.x = a.x; c.s = a.s; d.y = a.y; d.t = a.t;
                a.r = b.r; a.g = b.g; a.b = b.b; a.a = b.a; a.z = b.z; a.fog = b.fog; a.q = b.q;
                c.q = b.q; d.q = b.q;
                out[0] = a; out[1] = d; out[2] = c; out[3] = d; out[4] = b; out[5] = c;
                n = 6;
                s.mode = 0;
            }
            else if ((type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) && batch.vertexCount >= 2)
            {
                out[0] = mk(batch.vertices[0]);
                out[1] = mk(batch.vertices[1]);
                n = 2;
                s.mode = 1;
            }
            else if (type == GS_PRIM_POINT)
            {
                out[0] = mk(batch.vertices[0]);
                n = 1;
                s.mode = 2;
            }
            else if (batch.vertexCount >= 3)
            {
                out[0] = mk(batch.vertices[0]);
                out[1] = mk(batch.vertices[1]);
                out[2] = mk(batch.vertices[2]);
                n = 3;
                s.mode = 0;
            }
            if (!n)
                return;
            recordPrimitive(s, out, n, &batch, ofx, ofy, gsCurrentDrawSource(), true);
        }

        static float depthScale(const GSContext &ctx)
        {
            return (ctx.zbuf.psm == GS_PSM_Z32) ? (1.0f / 4294967296.0f)
                 : (ctx.zbuf.psm == GS_PSM_Z16 || ctx.zbuf.psm == GS_PSM_Z16S) ? (1.0f / 65536.0f)
                                                                               : (1.0f / 16777216.0f);
        }

        static HwVertex hwVertex(const GSDrawState &state, const GSVertex &v, float ofx, float ofy, float zs)
        {
            HwVertex h{};
            h.x = v.x - ofx;
            h.y = v.y - ofy;
            h.z = std::min(static_cast<float>(v.z * zs), 1.0f);
            if (state.prim.fst)
            {
                h.s = v.u / 16.0f;
                h.t = v.v / 16.0f;
                h.q = 1.0f;
            }
            else
            {
                h.s = v.s;
                h.t = v.t;
                h.q = v.q;
            }
            h.r = v.r; h.g = v.g; h.b = v.b; h.a = v.a;
            h.fog = v.fog / 255.0f;
            return h;
        }

        // [gta-recomp] A strip / fan / triangle list at once (GS::submitPackedKick, the C++ reproductions' packets): the
        // primitives Submit would get one vertex kick at a time, recorded by the same code (recordPrimitive) - same
        // vertices, state and merging. Not asked: the HUD classifier (3D packets are never HUD), and the depth buffer /
        // target bookkeeping runs once for the packet. Draws that could be depth fills go the per-vertex way.
        bool SubmitPacked(const GSDrawState &state, const GSVertex *vertices, const uint8_t *kick, uint32_t count) override
        {
            static const bool verify = std::getenv("PS2X_HW_PACKED_VERIFY") != nullptr;
            const bool handled = recordPacked(state, vertices, kick, count);
            if (verify && handled) // after the real recording: texture uploads stay in the real frame
                verifyPacked(state, vertices, kick, count);
            return handled;
        }

        // PS2X_HW_PACKED_VERIFY=1: the packet recorded both ways into scratch frames - packed, and one Submit per
        // primitive as the GS front end would - and every vertex with its draw state compared (the source tag aside)
        struct PackedCheck
        {
            uint64_t packets = 0, exact = 0, bad = 0, split = 0;
        } m_packedCheck;

        void verifyPacked(const GSDrawState &state, const GSVertex *vertices, const uint8_t *kick, uint32_t count)
        {
            std::unique_ptr<Frame> real = std::move(m_frame);
            m_frame = std::make_unique<Frame>();
            const bool handled = recordPacked(state, vertices, kick, count);
            std::unique_ptr<Frame> packed = std::move(m_frame);
            m_frame = std::make_unique<Frame>();
            const uint8_t type = state.prim.type;
            for (uint32_t i = 1; handled && (type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP) && i < count; ++i)
            {
                if ((type == GS_PRIM_LINE && i % 2u != 1u) || !kick[i])
                    continue;
                GSPrimitiveBatch batch{};
                batch.state = state;
                batch.vertexCount = 2;
                batch.vertices[0] = vertices[i - 1u];
                batch.vertices[1] = vertices[i];
                Submit(batch);
            }
            for (uint32_t i = 2; handled && type != GS_PRIM_LINE && type != GS_PRIM_LINESTRIP && i < count; ++i)
            {
                if ((type == GS_PRIM_TRIANGLE && i % 3u != 2u) || !kick[i])
                    continue;
                GSPrimitiveBatch batch{};
                batch.state = state;
                batch.vertexCount = 3;
                batch.vertices[0] = vertices[type == GS_PRIM_TRIFAN ? 0u : i - 2u];
                batch.vertices[1] = vertices[i - 1u];
                batch.vertices[2] = vertices[i];
                Submit(batch);
            }
            const std::unique_ptr<Frame> perVertex = std::move(m_frame);
            m_frame = std::move(real);
            if (!handled)
                return;
            const Frame &a = *packed, &b = *perVertex;
            // [gta-recomp] each vertex with its state and whether it went to the HUD layer (PATH2 packets are classified)
            const auto expand = [](const Frame &f) {
                std::vector<std::tuple<HwState, HwVertex, bool>> out;
                for (const Cmd &c : f.cmds)
                    if (c.type == CmdType::Draw || c.type == CmdType::HudDraw)
                    {
                        const DrawCmd &d = f.draws[c.index];
                        for (uint32_t k = 0; k < d.count; ++k)
                            out.push_back({d.s, f.vertices[d.first + k], c.type == CmdType::HudDraw});
                    }
                return out;
            };
            const auto drawCmds = [](const Frame &f) {
                return std::count_if(f.cmds.begin(), f.cmds.end(), [](const Cmd &c) { return c.type == CmdType::Draw || c.type == CmdType::HudDraw; });
            };
            const auto ea = expand(a), eb = expand(b);
            bool same = ea.size() == eb.size();
            for (size_t k = 0; same && k < ea.size(); ++k)
                same = std::memcmp(&std::get<0>(ea[k]), &std::get<0>(eb[k]), sizeof(HwState)) == 0 &&
                       std::memcmp(&std::get<1>(ea[k]), &std::get<1>(eb[k]), sizeof(HwVertex)) == 0 &&
                       std::get<2>(ea[k]) == std::get<2>(eb[k]);
            ++m_packedCheck.packets;
            (same ? m_packedCheck.exact : m_packedCheck.bad) += 1;
            if (same && drawCmds(a) != drawCmds(b)) // the same vertices and states, split into more draw calls
                ++m_packedCheck.split;
            if (!same && m_packedCheck.bad <= 8)
            {
                std::fprintf(stderr, "[gs-hw] packed draw differs: %zu / %zu vertices, %zu / %zu draw commands (prim %u, %u vertices, path %u)",
                             ea.size(), eb.size(), static_cast<size_t>(drawCmds(a)), static_cast<size_t>(drawCmds(b)), type, count, gsDrawSourcePath(gsCurrentDrawSource()));
                for (size_t k = 0; k < std::min(ea.size(), eb.size()); ++k)
                {
                    const bool st = std::memcmp(&std::get<0>(ea[k]), &std::get<0>(eb[k]), sizeof(HwState)) != 0;
                    const bool vx = std::memcmp(&std::get<1>(ea[k]), &std::get<1>(eb[k]), sizeof(HwVertex)) != 0;
                    const bool hud = std::get<2>(ea[k]) != std::get<2>(eb[k]);
                    if (!st && !vx && !hud)
                        continue;
                    std::fprintf(stderr, ": vertex %zu differs in%s%s%s, packed (%.3f, %.3f) hud %d, per vertex (%.3f, %.3f) hud %d", k,
                                 st ? " state" : "", vx ? " vertex" : "", hud ? " HUD layer" : "", std::get<1>(ea[k]).x,
                                 std::get<1>(ea[k]).y, int(std::get<2>(ea[k])), std::get<1>(eb[k]).x, std::get<1>(eb[k]).y,
                                 int(std::get<2>(eb[k])));
                    break;
                }
                std::fprintf(stderr, "\n");
            }
            if (m_packedCheck.packets % 20000u == 0u)
                std::fprintf(stderr, "[gs-hw] packed draws checked: %llu packets, %llu exact (%llu split differently), %llu differ\n",
                             (unsigned long long)m_packedCheck.packets, (unsigned long long)m_packedCheck.exact,
                             (unsigned long long)m_packedCheck.split, (unsigned long long)m_packedCheck.bad);
        }

        bool recordPacked(const GSDrawState &state, const GSVertex *vertices, const uint8_t *kick, uint32_t count)
        {
            const uint8_t type = state.prim.type;
            const bool lines = type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP; // [gta-recomp] Im2D's lines (FULLY_NATIVE.md 5e)
            if (type != GS_PRIM_TRIANGLE && type != GS_PRIM_TRISTRIP && type != GS_PRIM_TRIFAN && !lines)
                return false;
            GSPrimitiveBatch batch{};
            batch.state = state;
            HwState s{};
            if (!buildState(batch, s))
                return true; // ZTST NEVER: Submit draws nothing either
            if (lines) // as Submit draws a line: its two vertices, mode 1, one primitive at a time
            {
                const auto &lctx = state.context;
                const float lofx = lctx.xyoffset.ofx / 16.0f, lofy = lctx.xyoffset.ofy / 16.0f, lzs = depthScale(lctx);
                const uint32_t lsource = gsCurrentDrawSource() | kGsDrawSourcePacked;
                const bool lclassify = gsDrawSourcePath(lsource) == 2u;
                s.mode = 1;
                GSPrimitiveBatch prim{};
                prim.state = state;
                prim.vertexCount = 2;
                thread_local std::vector<HwVertex> lhv;
                lhv.resize(count);
                bool any = false;
                for (uint32_t i = 0; i < count; ++i)
                    lhv[i] = hwVertex(state, vertices[i], lofx, lofy, lzs);
                for (uint32_t i = 1; i < count; ++i)
                {
                    if ((type == GS_PRIM_LINE && i % 2u != 1u) || !kick[i])
                        continue;
                    HwVertex out[2] = {lhv[i - 1u], lhv[i]};
                    any = true;
                    if (lclassify)
                    {
                        prim.vertices[0] = vertices[i - 1u];
                        prim.vertices[1] = vertices[i];
                    }
                    recordPrimitive(s, out, 2u, lclassify ? &prim : nullptr, lofx, lofy, lsource, false);
                }
                if (any)
                {
                    if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                        noteDepthBuffer(s);
                    noteTarget(s.fbp, s.fbw, s.fpsm, lhv.data(), count, s.scy1);
                }
                return true;
            }
            if (!s.tme && !s.abe && s.fbmsk == 0u && depthBufferAt(s.fbp))
                return false;
            s.mode = 0;
            const auto &ctx = state.context;
            const float ofx = ctx.xyoffset.ofx / 16.0f, ofy = ctx.xyoffset.ofy / 16.0f, zs = depthScale(ctx);
            thread_local std::vector<HwVertex> hv;
            hv.resize(count);
            bool anyFar = false;
            bool allFar = count > 0u;
            for (uint32_t i = 0; i < count; ++i)
            {
                hv[i] = hwVertex(state, vertices[i], ofx, ofy, zs);
                const bool vFar = hv[i].z >= 0.99999f;
                anyFar |= vFar;
                allFar &= vFar;
            }
            const uint32_t source = gsCurrentDrawSource() | kGsDrawSourcePacked;
            // [gta-recomp] PATH2 (the game's Im2D: HUD, text, menus, sprites) is asked about by the HUD classifier, with each
            // primitive's GS vertices as the front end's Submit gives them; the VU1 reproductions' 3D packets are never HUD
            const bool classify = gsDrawSourcePath(source) == 2u;
            // [gta-recomp] The 3D packets (not PATH2, no render-target texture, no widescreen HUD squeeze to decide per
            // primitive): what recordPrimitive does per triangle - flat colour, the 3D flag - inline, then one state
            // check for the whole packet and its triangles appended at once (was a state copy + memcmp per triangle,
            // ~10% of the render worker in the city). The same draws and vertices as the per-primitive path.
            const bool wide = g_hudSqueeze.load(std::memory_order_relaxed) < 0.9999f && frameWide();
            static const bool widePacked3d = [] {
                const char *e = std::getenv("PS2X_HW_PACKED_3D_WIDE");
                return !(e && e[0] == '0');
            }();
            if (!classify && !s.texIsRt && !(wide && s.fbw == 10u && (!widePacked3d || anyFar)))
            {
                s.zFar = allFar ? 1u : 0u;
                Frame &f = *m_frame;
                const size_t firstVertex = f.vertices.size();
                const uint32_t maxVerts = (type == GS_PRIM_TRIANGLE) ? (count / 3u) * 3u : (count > 2u ? (count - 2u) * 3u : 0u);
                f.vertices.resize(firstVertex + maxVerts);
                HwVertex *dst = f.vertices.data() + firstVertex;
                const bool depthTested = s.zte && s.ztst >= 2u;
                const bool trackMinA = s.ate && (s.atst == 5u || s.atst == 6u) && s.afail != 0u;
                uint8_t minA = 255u;
                bool had3d = false;
                for (uint32_t i = 2; i < count; ++i)
                {
                    if ((type == GS_PRIM_TRIANGLE && i % 3u != 2u) || !kick[i])
                        continue;
                    const uint32_t a = type == GS_PRIM_TRIFAN ? 0u : i - 2u;
                    HwVertex v0 = hv[a], v1 = hv[i - 1u], v2 = hv[i];
                    if (!s.iip)
                    {
                        v0.r = v1.r = v2.r;
                        v0.g = v1.g = v2.g;
                        v0.b = v1.b = v2.b;
                        v0.a = v1.a = v2.a;
                    }
                    if (trackMinA)
                        minA = std::min(minA, std::min(v0.a, std::min(v1.a, v2.a)));
                    if (depthTested && !(v0.z >= 0.99999f && v1.z >= 0.99999f && v2.z >= 0.99999f))
                        had3d = true;
                    dst[0] = v0;
                    dst[1] = v1;
                    dst[2] = v2;
                    dst += 3;
                }
                const uint32_t added = static_cast<uint32_t>(dst - (f.vertices.data() + firstVertex));
                f.vertices.resize(firstVertex + added);
                if (added == 0u)
                    return true;
                if (had3d)
                    f.had3d = true;
                if (f.draws.empty() || f.cmds.empty() || f.cmds.back().type != CmdType::Draw || f.draws.back().source != source ||
                    std::memcmp(&f.draws.back().s, &s, sizeof(HwState)) != 0)
                {
                    f.cmds.push_back({CmdType::Draw, static_cast<uint32_t>(f.draws.size())});
                    f.draws.push_back({s, static_cast<uint32_t>(firstVertex), 0u, source, 0.0f, 1.0f,
                                       trackMinA ? static_cast<int16_t>(minA) : static_cast<int16_t>(-1)});
                }
                else
                {
                    DrawCmd &dc = f.draws.back();
                    dc.minVertAlpha = (trackMinA && dc.minVertAlpha >= 0)
                                          ? std::min<int16_t>(dc.minVertAlpha, static_cast<int16_t>(minA))
                                          : static_cast<int16_t>(-1);
                }
                f.draws.back().count += added;
                ps2hle::g_gsVerticesRecorded += added;
                if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                    noteDepthBuffer(s);
                noteTarget(s.fbp, s.fbw, s.fpsm, hv.data(), count, s.scy1);
                return true;
            }
            GSPrimitiveBatch prim{};
            prim.state = state;
            prim.vertexCount = 3;
            bool any = false;
            for (uint32_t i = 2; i < count; ++i)
            {
                if (type == GS_PRIM_TRIANGLE && i % 3u != 2u)
                    continue;
                if (!kick[i])
                    continue;
                const uint32_t a = type == GS_PRIM_TRIFAN ? 0u : i - 2u;
                HwVertex out[3] = {hv[a], hv[i - 1u], hv[i]};
                any = true;
                if (classify)
                {
                    prim.vertices[0] = vertices[a];
                    prim.vertices[1] = vertices[i - 1u];
                    prim.vertices[2] = vertices[i];
                }
                recordPrimitive(s, out, 3u, classify ? &prim : nullptr, ofx, ofy, source, false);
            }
            if (any)
            {
                if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                    noteDepthBuffer(s);
                noteTarget(s.fbp, s.fbw, s.fpsm, hv.data(), count, s.scy1);
            }
            return true;
        }

        void noteDepthBuffer(const HwState &s) // a depth buffer in real use (tested against)
        {
            DepthInfo &di = ensureDepthBuffer(s.zbp);
            di.zpsm = s.zpsm;
            di.fbw = s.fbw;
            di.height = std::max<uint32_t>(di.height, std::min<uint32_t>(s.scy1 + 1u, 1024u));
        }

        // One primitive's vertices (out, n) into the frame: flat colour, render-target sampling, the widescreen HUD
        // squeeze / native HUD layer (batch: the GS vertices for the HUD classifier; nullptr = not asked), then merged
        // into the current draw. bookkeeping: depth buffer and target size here (SubmitPacked does them per packet).
        // [gta-recomp] A glyph primitive (recordPrimitive): its texture is the glyph atlas - handed to the executor first
        // when it is new (a TexCreate under its own key, never evicted) -, its texture coordinates the glyph's cell,
        // bilinear and clamped; the colour white (the texture's own) or, for the text's drop shadow, black. The game's
        // blending, depth, scissor, alpha (fades) and the HUD layer stay as they were.
        void glyphDraw(HwState &s, HwVertex *out, uint32_t n, const GSHwGlyphHit &hit)
        {
            if (m_glyphGeneration != g_glyphAtlas.generation)
            {
                m_glyphGeneration = g_glyphAtlas.generation;
                TexCreate tc;
                tc.key = kGlyphAtlasKey;
                tc.w = g_glyphAtlas.w;
                tc.h = g_glyphAtlas.h;
                tc.pixels = *g_glyphAtlas.pixels;
                if (m_anisotropy > 1u) // the executor makes these textures with a mip chain (TexCreate)
                    buildMipChain(tc.pixels, tc.w, tc.h, tc.mips);
                Frame &f = *m_frame;
                f.cmds.push_back({CmdType::TexCreate, static_cast<uint32_t>(f.textures.size())});
                f.textures.push_back(std::move(tc));
            }
            s.texKey = kGlyphAtlasKey;
            s.tw = static_cast<uint16_t>(g_glyphAtlas.w);
            s.th = static_cast<uint16_t>(g_glyphAtlas.h);
            s.filterSpare = 0u; // [gta-recomp][sa] UI glyph atlas stays at mip 0
            s.fst = 0;
            s.tfx = 0; // modulate
            s.tcc = 1;
            s.linear = 1;
            s.wms = s.wmt = 1; // clamp
            s.minu = s.minv = 0;
            s.maxu = static_cast<uint16_t>(g_glyphAtlas.w - 1u);
            s.maxv = static_cast<uint16_t>(g_glyphAtlas.h - 1u);
            for (uint32_t i = 0; i < n; ++i)
            {
                out[i].s = hit.u[i];
                out[i].t = hit.v[i];
                out[i].q = 1.0f;
                out[i].x += hit.dx[i];
                if (hit.tint && hit.white && out[i].r + out[i].g + out[i].b > 3 * 48) // [gta-recomp] white text, dark shadow kept
                {
                    out[i].r = out[i].g = out[i].b = 128;
                    continue;
                }
                if (hit.tint) // (the subtitles' letters: the text's colour, its shadow's dark)
                    continue;
                const uint8_t c = hit.shadow ? 0u : 128u;
                out[i].r = out[i].g = out[i].b = c;
            }
            g_glyphDraws.fetch_add(1, std::memory_order_relaxed);
        }

        // [gta-recomp] Subtitle background (Enhancements > Subtitles): a dark translucent box behind each line of the
        // subtitles' letters (GSHwGlyphHit::box). The letters' extent is only known as they come, after the line's first
        // one, so each frame's lines are gathered and drawn under the next frame's first letter - with that letter's
        // state, layer and squeeze, so the box sits with the text (a new line shows its box one frame later). Each line
        // padded by a few PS2 pixels; neighbouring lines meet halfway (no darker overlap).
        struct SubLine
        {
            float x0, y0, x1, y1;
        };
        std::vector<SubLine> m_subLines, m_subLinesLast;
        uint64_t m_subLinesFrame = ~0ull;
        bool m_subBoxesDrawn = false;
        void subtitleBoxes(const HwState &letter, const HwVertex *out, uint32_t n, bool hud, float hudPivot, float hudSqueeze,
                           uint32_t source, uint8_t alpha)
        {
            if (m_subLinesFrame != m_frameIndex)
            {
                m_subLinesLast.swap(m_subLines);
                m_subLines.clear();
                m_subLinesFrame = m_frameIndex;
                m_subBoxesDrawn = false;
            }
            SubLine b{1e9f, 1e9f, -1e9f, -1e9f};
            for (uint32_t i = 0; i < n; ++i)
            {
                b.x0 = std::min(b.x0, out[i].x);
                b.x1 = std::max(b.x1, out[i].x);
                b.y0 = std::min(b.y0, out[i].y);
                b.y1 = std::max(b.y1, out[i].y);
            }
            const float cy = (b.y0 + b.y1) * 0.5f;
            bool merged = false;
            for (SubLine &l : m_subLines)
                if (cy > l.y0 && cy < l.y1) // the same line
                {
                    l.x0 = std::min(l.x0, b.x0);
                    l.x1 = std::max(l.x1, b.x1);
                    l.y0 = std::min(l.y0, b.y0);
                    l.y1 = std::max(l.y1, b.y1);
                    merged = true;
                    break;
                }
            if (!merged && m_subLines.size() < 16u)
                m_subLines.push_back(b);
            if (m_subBoxesDrawn || m_subLinesLast.empty())
                return;
            m_subBoxesDrawn = true;
            std::vector<SubLine> lines = m_subLinesLast;
            std::sort(lines.begin(), lines.end(), [](const SubLine &a, const SubLine &c) { return a.y0 < c.y0; });
            constexpr float pad = 4.0f;
            for (size_t k = 0; k + 1 < lines.size(); ++k)
                if (lines[k].y1 > lines[k + 1].y0) // overlapping cells: meet halfway
                    lines[k].y1 = lines[k + 1].y0 = (lines[k].y1 + lines[k + 1].y0) * 0.5f;
            HwState s = letter;
            s.tme = 0;
            s.texKey = 0;
            s.tw = s.th = 0;
            s.fst = 0;
            s.abe = 1;
            s.ba = 0; // (Cs - Cd) * As + Cd
            s.bb = 1;
            s.bc = 0;
            s.bd = 1;
            s.ate = 0;
            s.fge = 0;
            s.mode = 0;
            s.iip = 1;
            Frame &f = *m_frame;
            const CmdType cmdType = hud ? CmdType::HudDraw : CmdType::Draw;
            f.cmds.push_back({cmdType, static_cast<uint32_t>(f.draws.size())});
            f.draws.push_back({s, static_cast<uint32_t>(f.vertices.size()), 0u, source, hudPivot, hudSqueeze});
            for (const SubLine &l : lines)
            {
                const float x0 = l.x0 - pad, x1 = l.x1 + pad;
                const float y0 = lines.size() > 1 && &l != &lines.front() ? l.y0 : l.y0 - pad * 0.5f;
                const float y1 = lines.size() > 1 && &l != &lines.back() ? l.y1 : l.y1 + pad * 0.5f;
                HwVertex v{};
                v.z = out[0].z;
                v.q = 1.0f;
                v.a = alpha;
                v.fog = 1.0f;
                const float xs[6] = {x0, x1, x0, x1, x1, x0}, ys[6] = {y0, y0, y1, y0, y1, y1};
                for (int i = 0; i < 6; ++i)
                {
                    v.x = xs[i];
                    v.y = ys[i];
                    f.vertices.push_back(v);
                }
                f.draws.back().count += 6;
            }
        }

        void recordPrimitive(HwState s, HwVertex *out, uint32_t n, const GSPrimitiveBatch *batch, float ofx, float ofy,
                             uint32_t source, bool bookkeeping)
        {
            // [gta-recomp] kGSHwExactMark in Q (the radar's map and blips): the anchor, then the coordinates as they were
            bool exactQ = false;
            uint8_t exactAnchor = GSHwAnchorNone;
            if (n && out[0].q >= kGSHwExactMark && !s.fst && gsDrawSourcePath(source) == 2u &&
                std::all_of(out, out + n, [&](const HwVertex &v) { return v.q == out[0].q; }) && out[0].q < kGSHwExactMark + 256.0f)
            {
                exactQ = true;
                exactAnchor = static_cast<uint8_t>(out[0].q - kGSHwExactMark);
                for (uint32_t i = 0; i < n; ++i)
                {
                    out[i].s /= out[i].q;
                    out[i].t /= out[i].q;
                    out[i].q = 1.0f;
                }
            }
            // [gta-recomp] Sub-pixel 2D: RenderWare's Im2D takes whole PS2 pixels, so a small sprite steps a PS2 pixel at a
            // time - several screen pixels at a higher internal resolution (the far lamp coronas wandering as the camera
            // moved; src/game/vcs_world_hd_coronas.cpp). A vertex that carries its fraction (1/16 pixel) in the low bits
            // of its texture coordinates (1.15 in Im2D: s * 32768, bit 4 set in both as the mark, alpha 0x7F) gets it
            // back here; the coordinates move by under 1/1000 of the texture.
            if (gsDrawSourcePath(source) == 2u && !s.fst)
                for (uint32_t i = 0; i < n; ++i)
                {
                    if (out[i].a != 0x7Fu || out[i].q != 1.0f)
                        continue;
                    const int32_t us = static_cast<int32_t>(std::lround(out[i].s * 32768.0f)),
                                  ut = static_cast<int32_t>(std::lround(out[i].t * 32768.0f));
                    if (!(us & 0x10) || !(ut & 0x10))
                        continue;
                    out[i].x += static_cast<float>(us & 0xF) * 0.0625f;
                    out[i].y += static_cast<float>(ut & 0xF) * 0.0625f;
                }
            if (!s.iip) // [gta-recomp] flat: the GS colours with the last vertex; give every vertex that colour
                for (uint32_t i = 0; i + 1 < n; ++i)
                {
                    out[i].r = out[n - 1].r;
                    out[i].g = out[n - 1].g;
                    out[i].b = out[n - 1].b;
                    out[i].a = out[n - 1].a;
                }
            // [gta-recomp] a button prompt glyph (gsHwSetGlyphClassifier): the same primitive, drawn from the glyph atlas
            uint8_t subBox = 0; // a subtitle letter with a box behind its line (subtitleBoxes)
            if (batch && s.tme && !s.texIsRt && batch->vertexCount == n && n <= 8u && gsDrawSourcePath(source) == 2u)
                if (const GSHwGlyphFn glyph = g_glyphClassifier.load(std::memory_order_relaxed); glyph && g_glyphAtlas.pixels)
                {
                    float xy[2 * 8], uv[2 * 8];
                    for (uint32_t i = 0; i < n; ++i)
                    {
                        xy[2 * i] = batch->vertices[i].x - ofx;
                        xy[2 * i + 1] = batch->vertices[i].y - ofy;
                        const float q = s.fst || out[i].q == 0.0f ? 1.0f : out[i].q;
                        uv[2 * i] = s.fst ? out[i].s : out[i].s / q * static_cast<float>(s.tw);
                        uv[2 * i + 1] = s.fst ? out[i].t : out[i].t / q * static_cast<float>(s.th);
                    }
                    GSHwGlyphHit hit{};
                    if (glyph(xy, uv, n, hit))
                    {
                        glyphDraw(s, out, n, hit);
                        subBox = hit.box;
                    }
                }
            if (s.texIsRt && rtFullScale())
                s.rtFull = isOneToOne(s, out, n) ? 1u : 0u;
            if (s.texIsRt && s.rtFull == 0u && s.rtFbp != s.fbp && targetFilter(s.fbp, s.fbw) != 0)
                markFiltered(s, out, n);
            // [gta-recomp] VCS draws its HUD, text, radar and menus (RwIm2D) at the largest Z, whatever the depth test
            // (RenderWare keeps ZTE on: ZTE=0 is prohibited on the GS); projected sprites (clouds, coronas) take the
            // same path at their real depth.
            bool far = true;
            float x0 = out[0].x, x1 = out[0].x;
            for (uint32_t i = 0; i < n; ++i)
            {
                x0 = std::min(x0, out[i].x);
                x1 = std::max(x1, out[i].x);
                far = far && out[i].z >= 0.99999f; // the largest Z24 / Z32 value
            }
            s.zFar = far ? 1u : 0u; // [sa] no shadow Z offset for these (draw(): the radar's map tile vs its mask)
            // 3D (widescreen presentation): depth-tested, not at the far plane
            if (s.zte && s.ztst >= 2u && !far)
                m_frame->had3d = true;
            // widescreen: the HUD keeps its 4:3 shape in the middle (gsHwSetHudSqueeze) while the picture is shown
            // wide - draws at the far plane, except full-width ones (sky, fades) and the screen effects that sample the
            // frame (drawn in strips). The scissor goes with them (the radar and menu labels are clipped by it).
            // [gta-recomp] With a HUD classifier (gsHwSetHudClassifier) the game's own HUD primitives are squeezed towards their
            // element's anchor instead, whatever their depth.
            const float squeeze = g_hudSqueeze.load(std::memory_order_relaxed);
            const GSHwAnchorFn classify = g_hudClassifier.load(std::memory_order_relaxed);
            bool hud = false; // a HUD primitive for the native layer
            const bool exact = exactQ || (!s.tme && n && gsDrawSourcePath(source) == 2u && // [gta-recomp] kGSHwExactMark
                                          std::all_of(out, out + n, [](const HwVertex &v) { return v.s == kGSHwExactMark; }));
            float hudPivot = 0.0f, hudSqueeze = 1.0f; // its squeeze, applied in the layer (DrawCmd::hudSqueeze)
            // the classifier also names menus in frames without 3D (the pause menu); the squeeze is for 3D frames only.
            // [gta-recomp] A HUD layer draw records its squeeze in any widescreen frame and the layer applies it when the
            // frame turns out wide (decideShape); a draw squeezed into the buffer goes by the recording-time guess
            const bool widescreen = squeeze < 0.9999f;
            const bool wide = widescreen && frameWide();
            if ((wide || classify) && s.fbw == 10u)
            {
                uint8_t anchor = GSHwAnchorNone;
                // [gta-recomp] only PATH2 (the game's Im2D) is HUD: a 3D triangle whose corners happen to land on HUD vertex
                // positions was taken into the HUD layer and squeezed (seen at 16:9 with the per-vertex path)
                if (classify && batch && gsDrawSourcePath(source) == 2u)
                {
                    float xy[2 * 8];
                    const uint32_t count = std::min<uint32_t>(batch->vertexCount, 8u);
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        xy[2 * i] = batch->vertices[i].x - ofx;
                        xy[2 * i + 1] = batch->vertices[i].y - ofy;
                    }
                    anchor = exactQ ? exactAnchor : exact ? static_cast<uint8_t>(out[0].t) : classify(xy, count);
                    if (anchor & GSHwAnchorMenu) // [gta-recomp] the game's menu: the frame may switch to 4:3 at once
                    {
                        m_frame->menu = true;
                        anchor &= static_cast<uint8_t>(~GSHwAnchorMenu);
                    }
                    hud = anchor != GSHwAnchorNone && g_hudLayer.load(std::memory_order_relaxed);
                }
                if (anchor == GSHwAnchorNone && far && !s.texIsRt && !(x0 <= 1.0f && x1 >= 639.0f) && wide)
                    anchor = GSHwAnchorCentre;
                if (anchor != GSHwAnchorNone && anchor != GSHwAnchorStretch && (hud ? widescreen : wide))
                {
                    // x' = pivot + (x - pivot) * squeeze: the pivot stays where it is (an edge or the middle)
                    const float pivot = anchor == GSHwAnchorLeft ? 0.0f : anchor == GSHwAnchorRight ? 640.0f : 320.0f;
                    // [gta-recomp] the native layer squeezes after snapping to the PS2's pixels: squeezed first, a PS2 pixel
                    // spans several screen pixels (6 at 32:9) and the radar's scissor and corner mask rounded to different
                    // ones - a column of map beside the circle
                    if (hud)
                    {
                        hudPivot = pivot;
                        hudSqueeze = squeeze;
                    }
                    for (uint32_t i = 0; i < n && !hud; ++i)
                        out[i].x = pivot + (out[i].x - pivot) * squeeze;
                    if (!hud && (s.scx0 > 0u || s.scx1 < 639u))
                    {
                        // the squeezed scissor passes the pixels whose sample position falls in the squeezed span of
                        // the original pixels (GS: pixel X samples at X); outward rounding let the radar map show in
                        // a pixel column beside its corner mask
                        const float a = pivot + (s.scx0 - pivot) * squeeze, b = pivot + (s.scx1 + 1.0f - pivot) * squeeze;
                        const bool gs = gsPixelCentreOffset() > 0.0f;
                        s.scx0 = static_cast<uint16_t>(std::max(0.0f, gs ? std::ceil(a) : std::floor(a)));
                        s.scx1 = static_cast<uint16_t>(std::min(639.0f, std::ceil(b) - 1.0f));
                    }
                }
            }
            if (bookkeeping)
            {
                if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
                    noteDepthBuffer(s);
                if (batch && depthFill(*batch, s, out, n))
                    return;
                noteTarget(s.fbp, s.fbw, s.fpsm, out, n, s.scy1);
            }
            if (subBox)
                subtitleBoxes(s, out, n, hud, hudPivot, hudSqueeze, source, subBox);
            Frame &f = *m_frame;
            const CmdType cmdType = hud ? CmdType::HudDraw : CmdType::Draw;
            if (f.draws.empty() || f.cmds.empty() || f.cmds.back().type != cmdType || f.draws.back().source != source ||
                f.draws.back().hudPivot != hudPivot || f.draws.back().hudSqueeze != hudSqueeze || f.draws.back().exact != exact ||
                std::memcmp(&f.draws.back().s, &s, sizeof(HwState)) != 0)
            {
                f.cmds.push_back({cmdType, static_cast<uint32_t>(f.draws.size())});
                f.draws.push_back({s, static_cast<uint32_t>(f.vertices.size()), 0u, source, hudPivot, hudSqueeze, -1, exact});
            }
            f.vertices.insert(f.vertices.end(), out, out + n);
            f.draws.back().count += n;
            ps2hle::g_gsVerticesRecorded += n; // [gta-recomp] PS2X_HLE_SURVEY
        }

        // [gta-recomp] A render target read 1:1: one texel per pixel, no rotation (VCS's copies of its picture: the shown
        // buffer, the self-copy over the sky, motion blur). The shader then reads the target at its own resolution
        // (sampleRtFull) - otherwise every copy brought the picture back to 640x448 and a higher internal resolution
        // was lost. Resampling reads (the bloom and trails downsamples, their blends back) keep PS2-texel sampling, so
        // those effects look as at 640x448. PS2X_HW_RT_FULL=0 = PS2-texel sampling everywhere.
        static bool rtFullScale()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_RT_FULL");
                return !(e && e[0] == '0');
            }();
            return on;
        }

        static bool isOneToOne(const HwState &s, const HwVertex *v, uint32_t n)
        {
            if (n < 3u || s.mode != 0u)
                return false;
            const float su = s.fst ? 1.0f : static_cast<float>(s.tw), sv = s.fst ? 1.0f : static_cast<float>(s.th);
            auto u = [&](const HwVertex &p) { return p.s / p.q * su; };
            auto w = [&](const HwVertex &p) { return p.t / p.q * sv; };
            const double x1 = v[1].x - v[0].x, y1 = v[1].y - v[0].y, x2 = v[2].x - v[0].x, y2 = v[2].y - v[0].y;
            const double det = x1 * y2 - x2 * y1;
            if (std::fabs(det) < 1e-6)
                return false;
            const double u1 = u(v[1]) - u(v[0]), u2 = u(v[2]) - u(v[0]), v1 = w(v[1]) - w(v[0]), v2 = w(v[2]) - w(v[0]);
            const double dudx = (u1 * y2 - u2 * y1) / det, dudy = (u2 * x1 - u1 * x2) / det;
            const double dvdx = (v1 * y2 - v2 * y1) / det, dvdy = (v2 * x1 - v1 * x2) / det;
            constexpr double tol = 0.01; // the self-copy maps 448 rows to 450 texels (1.004)
            return std::fabs(dudx - 1.0) < tol && std::fabs(dvdy - 1.0) < tol && std::fabs(dudy) < tol && std::fabs(dvdx) < tol;
        }

        // [gta-recomp] A minifying, axis-aligned copy of another render target into a target named for filtering
        // (gsHwSetTargetFilter: VCS's reflection map, 640x448 onto 128x128): rtFull 2 with one target pixel's footprint
        // in source texels and the extent it reads. The executor's draw reads it filtered when the target's mode says so
        // (atstArefAfailRt.w 3); otherwise it is drawn as before.
        static void markFiltered(HwState &s, const HwVertex *v, uint32_t n)
        {
            if (n < 3u || s.mode != 0u)
                return;
            const float su = s.fst ? 1.0f : static_cast<float>(s.tw), sv = s.fst ? 1.0f : static_cast<float>(s.th);
            auto u = [&](const HwVertex &p) { return p.s / p.q * su; };
            auto w = [&](const HwVertex &p) { return p.t / p.q * sv; };
            const double x1 = v[1].x - v[0].x, y1 = v[1].y - v[0].y, x2 = v[2].x - v[0].x, y2 = v[2].y - v[0].y;
            const double det = x1 * y2 - x2 * y1;
            if (std::fabs(det) < 1e-6)
                return;
            const double u1 = u(v[1]) - u(v[0]), u2 = u(v[2]) - u(v[0]), v1 = w(v[1]) - w(v[0]), v2 = w(v[2]) - w(v[0]);
            const double dudx = (u1 * y2 - u2 * y1) / det, dudy = (u2 * x1 - u1 * x2) / det;
            const double dvdx = (v1 * y2 - v2 * y1) / det, dvdy = (v2 * x1 - v1 * x2) / det;
            if (std::fabs(dudy) > 0.01 || std::fabs(dvdx) > 0.01 || (std::fabs(dudx) < 1.5 && std::fabs(dvdy) < 1.5))
                return; // rotated, or not a reduction
            float umax = 0.0f, vmax = 0.0f;
            for (uint32_t i = 0; i < n; ++i)
            {
                umax = std::max(umax, u(v[i]));
                vmax = std::max(vmax, w(v[i]));
            }
            s.rtFull = 2u;
            s.filterX4 = static_cast<uint8_t>(std::clamp(std::lround(std::fabs(dudx) * 4.0), 1l, 255l));
            s.filterY4 = static_cast<uint8_t>(std::clamp(std::lround(std::fabs(dvdy) * 4.0), 1l, 255l));
            s.filterU = static_cast<uint16_t>(std::clamp(std::lround(umax), 1l, 2048l));
            s.filterV = static_cast<uint16_t>(std::clamp(std::lround(vmax), 1l, 2048l));
        }

        struct DepthInfo // [gta-recomp] depth buffers seen in use (see depthFill)
        {
            uint32_t zpsm = 0, fbw = 1, height = 1; // height: lowest scissor row + 1 of the draws using it
        };
        struct DepthEntry
        {
            uint32_t zbp = 0;
            DepthInfo info{};
        };

        // [gta-recomp] Games clear Z by drawing a flat colour sprite into the depth buffer's memory. VCS (Z24 640x448
        // at zbp 280) draws one 640x224 CT32 sprite with FBP = 280 and ZBP = 350, Z test ALWAYS, Z write on: the colour
        // write clears the first half of the Z buffer's pages, its own depth write (Z 0 at page 350 onwards) the second
        // half. Our depth buffers are GPU textures, not VRAM, so both writes become depth clears of the rows of the real
        // depth buffer whose pages they cover. Without this the bottom half of the Z buffer kept stale depth: the world
        // vanished wherever the camera had moved (ground and sky gone when driving, after camera cuts).
        bool depthFill(const GSPrimitiveBatch &batch, const HwState &s, const HwVertex *v, uint32_t n)
        {
            if (!depthBufferAt(s.fbp) || s.tme || s.abe || s.fbmsk != 0u)
                return false;
            if (s.fpsm != GS_PSM_CT32 && s.fpsm != GS_PSM_CT24 && s.fpsm != GS_PSM_CT16 && s.fpsm != GS_PSM_CT16S)
                return false;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (uint32_t i = 0; i < n; ++i)
            {
                x0 = std::min(x0, v[i].x);
                x1 = std::max(x1, v[i].x);
                y0 = std::min(y0, v[i].y);
                y1 = std::max(y1, v[i].y);
            }
            // VCS draws the clear as 40 narrow column strips; each clears whole rows here (the strips together
            // cover them anyway), so the x extent is not checked
            (void)x0;
            (void)x1;
            y0 = std::max(y0, static_cast<float>(s.scy0));
            y1 = std::min(y1, static_cast<float>(s.scy1) + 1.0f);
            if (y1 <= y0)
                return true;
            const GSVertex &last = batch.vertices[batch.vertexCount - 1u];
            const uint32_t rgba = last.r | (uint32_t(last.g) << 8) | (uint32_t(last.b) << 16) | (uint32_t(last.a) << 24);
            // the colour write
            fillDepthPages(s.fbp, s.fbw, s.fpsm, y0, y1, [&](uint32_t zpsm) {
                return (zpsm == GS_PSM_Z32) ? static_cast<float>(rgba / 4294967296.0)
                     : (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S) ? (rgba & 0xFFFFu) / 65536.0f
                                                                   : (rgba & 0xFFFFFFu) / 16777216.0f;
            });
            // the draw's own depth write, when it lands inside a depth buffer too
            if (s.zte && s.ztst == 1u && !s.zmsk)
            {
                const float z = v[n - 1u].z;
                fillDepthPages(s.zbp, s.fbw, s.zpsm, y0, y1, [&](uint32_t) { return z; });
            }
            return true;
        }

        // The depth buffer whose pages contain `page`, if any.
        const DepthEntry *depthBufferAt(uint32_t page) const
        {
            for (const DepthEntry &entry : m_depthBufs)
            {
                uint32_t zpw, zph;
                pageSize(entry.info.zpsm, zpw, zph);
                const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(entry.info.fbw, 1u) * 64u + zpw - 1u) / zpw);
                if (page >= entry.zbp && page < entry.zbp + perRow * ((entry.info.height + zph - 1u) / zph))
                    return &entry;
            }
            return nullptr;
        }

        // Rows y0..y1 of a buffer at `base` (width fbw, format psm) as a depth clear of the depth buffer holding them.
        template <typename ValueFn>
        void fillDepthPages(uint32_t base, uint32_t fbw, uint32_t psm, float y0, float y1, ValueFn value)
        {
            const DepthEntry *depth = depthBufferAt(base);
            if (!depth)
                return;
            const DepthInfo &di = depth->info;
            uint32_t pw, ph, zpw, zph;
            pageSize(psm, pw, ph);
            pageSize(di.zpsm, zpw, zph);
            const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(fbw, 1u) * 64u + pw - 1u) / pw);
            const uint32_t depthPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(di.fbw, 1u) * 64u + zpw - 1u) / zpw);
            const uint32_t pageFirst = base - depth->zbp + static_cast<uint32_t>(y0) / ph * perRow;
            const uint32_t pageLast = base - depth->zbp + (static_cast<uint32_t>(y1) + ph - 1u) / ph * perRow; // exclusive
            DepthFillCmd fill;
            fill.zbp = depth->zbp;
            fill.width = di.fbw * 64u;
            fill.y0 = pageFirst / depthPerRow * zph;
            fill.y1 = (pageLast + depthPerRow - 1u) / depthPerRow * zph;
            fill.value = value(di.zpsm);
            static int logged = 0;
            static const bool hwDebug = std::getenv("PS2X_HW_DEBUG") != nullptr; // [gta-recomp] read once
            if (hwDebug && logged++ < 8)
                std::fprintf(stderr, "[gs-hw] depth fill: base=%u fbw=%u psm=%u y=%.0f..%.0f -> zbp=%u zpsm=%u rows %u..%u value %f\n", base,
                             fbw, psm, y0, y1, fill.zbp, di.zpsm, fill.y0, fill.y1, fill.value);
            Frame &f = *m_frame;
            f.cmds.push_back({CmdType::DepthFill, static_cast<uint32_t>(f.depthFills.size())});
            f.depthFills.push_back(fill);
            static int extra = 0; // a clear is two fills per frame; more would be a misread draw
            if (f.depthFills.size() > 2u && hwDebug && extra++ < 20)
                std::fprintf(stderr, "[gs-hw] unexpected depth fill #%zu this frame: base=%u fbw=%u psm=%u rows %u..%u\n", f.depthFills.size(),
                             base, fbw, psm, fill.y0, fill.y1);
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && tex0.cld != 0u && m_loggedTransfers < 400u)
            {
                ++m_loggedTransfers;
                std::fprintf(stderr, "[gs-hw] clut cld=%u cbp=%u cpsm=%u csm=%u csa=%u psm=%u\n", tex0.cld, tex0.cbp, tex0.cpsm, tex0.csm,
                             tex0.csa, tex0.psm);
            }
            if (tex0.cld != 0u)
            {
                const int q = loadClutFromQueuedUpload(tex0, texclut);
                if (q == 2)
                    return; // [gta-recomp] unchanged CLUT repeat / CLD skip: version stays valid
                if (q == 1)
                {
                    ++m_texStateVersion;
                    return;
                }
            }
            m_lastClut.valid = false;
            if (tex0.cld != 0u)
            {
                const bool eightBit = tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T8H;
                if (materializeRectKeepTransfer(tex0.cpsm, tex0.cbp, 1u, 0u, 0u, eightBit ? 16u : 8u, eightBit ? 16u : 2u))
                    ++m_lazyWhy[0];
            }
            m_cpu.LoadClut(tex0, texclut);
            ++m_texStateVersion;
        }

        // [gta-recomp] docs/FULLY_NATIVE.md step 3c: a texture decoded on a cache miss from the queued upload that wrote it,
        // not from CPU VRAM. Each texel is read at its own VRAM address (GSMem::PixelBits) out of the upload's pixels at
        // theirs - the GS's own relation between the two formats, so a T8 texture the game sent as CT32 decodes too -
        // then converted as DecodeTexture does (CLUT / TEXA). Used when one queued upload is the latest writer of every
        // block the texture reads and holds every texel; otherwise VRAM as before. PS2X_HW_DECODE_FROM_UPLOAD=0: always
        // VRAM. PS2X_HW_DECODE_VERIFY=1: the VRAM decode runs as well and every pixel is compared.
        bool decodeFromQueuedUpload(const GSDrawState &d, std::vector<uint32_t> &out)
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_DECODE_FROM_UPLOAD");
                return !(e && e[0] == '0');
            }();
            static const bool verify = std::getenv("PS2X_HW_DECODE_VERIFY") != nullptr;
            if (!on || m_pendingUploads.empty())
                return false;
            const GSTex0Reg &t = d.context.tex0;
            const uint32_t w = d.textureWidth, h = d.textureHeight;
            m_scratchRead.clear();
            rectBlocks(t.psm, t.tbp0, t.tbw, 0u, 0u, w, h, m_scratchRead, nullptr);
            const PendingUpload *source = soleQueuedWriter(m_scratchRead);
            if (!source)
                return false;
            const GSTransferCommand &c = source->cmd;
            const uint32_t ubits = static_cast<uint32_t>(transferBitsPerPixel(c.bitbltbuf.dpsm));
            if (ubits != 32u && ubits != 16u && ubits != 8u && ubits != 4u)
                return false;
            const uint32_t uw = c.trxreg.rrw, uh = c.trxreg.rrh;
            // [gta-recomp] (2026-10-26) the upload wrote the texture in its own format, at its base, width and origin: the
            // texel at (x, y) is the upload's pixel at (x, y) - the swizzle maps both to the same VRAM bits - as long as no
            // row is wider than the buffer (where addresses alias). The texels straight from the pixels, without three
            // GSMem::PixelBits per texel (most of the GS stage's time in a texture-streaming burst). PS2X_HW_DECODE_FAST=0:
            // the general mapping always.
            static const bool fast = [] {
                const char *e = std::getenv("PS2X_HW_DECODE_FAST");
                return !(e && e[0] == '0');
            }();
            if (fast && c.bitbltbuf.dpsm == t.psm && c.bitbltbuf.dbp == t.tbp0 && c.bitbltbuf.dbw == t.tbw && c.trxpos.dsax == 0u &&
                c.trxpos.dsay == 0u && uw >= w && uh >= h && t.tbw != 0u && uw <= t.tbw * 64u &&
                static_cast<uint64_t>(uw) * uh * ubits <= static_cast<uint64_t>(source->sizeBytes) * 8u)
            {
                uint32_t width = 0, bit = 0;
                if (!GSMem::PixelBits(t.psm, t.tbp0, t.tbw, 0u, 0u, bit, width) || width != ubits)
                    goto general; // (a format whose texels are not the upload's whole pixels: P8H / P4HL / P4HH)
                thread_local std::vector<uint32_t> direct;
                direct.resize(static_cast<size_t>(w) * h);
                const uint8_t *px = uploadBytesPtr(*source);
                for (uint32_t y = 0; y < h; ++y)
                {
                    const size_t row = static_cast<size_t>(y) * uw;
                    uint32_t *o = direct.data() + static_cast<size_t>(y) * w;
                    if (ubits == 32u)
                        std::memcpy(o, px + row * 4u, static_cast<size_t>(w) * 4u);
                    else if (ubits == 16u)
                        for (uint32_t x = 0; x < w; ++x)
                        {
                            uint16_t v;
                            std::memcpy(&v, px + (row + x) * 2u, 2);
                            o[x] = v;
                        }
                    else if (ubits == 8u)
                        for (uint32_t x = 0; x < w; ++x)
                            o[x] = px[row + x];
                    else // 4 bits, low nibble first
                        for (uint32_t x = 0; x < w; ++x)
                            o[x] = (px[(row + x) >> 1] >> (((row + x) & 1u) * 4u)) & 0xFu;
                }
                m_cpu.DecodeTextureFromTexels(d, direct, out);
                ++m_decodeFromUpload;
                ++m_decodeFast;
                if (verify)
                {
                    std::vector<uint32_t> fromVram;
                    materializeRectKeepTransfer(t.psm, t.tbp0, t.tbw, 0u, 0u, w, h);
                    m_cpu.DecodeTexture(d, fromVram);
                    ++(fromVram == out ? m_decodeVerifySame : m_decodeVerifyDiffer);
                    if ((m_decodeVerifySame + m_decodeVerifyDiffer) % 500u == 0u)
                        std::fprintf(stderr, "[gs-hw] textures from upload checked: %llu the same as from VRAM, %llu differ\n",
                                     (unsigned long long)m_decodeVerifySame, (unsigned long long)m_decodeVerifyDiffer);
                }
                return true;
            }
        general:
            // the upload's pixels by VRAM address (in units of its own pixels)
            uint32_t lo = ~0u, hi = 0u;
            for (uint32_t pass = 0; pass < 2u; ++pass)
            {
                for (uint32_t v = 0; v < uh; ++v)
                    for (uint32_t u = 0; u < uw; ++u)
                    {
                        uint32_t bit = 0, width = 0;
                        if (!GSMem::PixelBits(c.bitbltbuf.dpsm, c.bitbltbuf.dbp, c.bitbltbuf.dbw, c.trxpos.dsax + u, c.trxpos.dsay + v, bit, width))
                            return false;
                        const uint32_t key = bit / ubits;
                        if (pass == 0u)
                        {
                            lo = std::min(lo, key);
                            hi = std::max(hi, key);
                        }
                        else
                            m_scratchPixelAt[key - lo] = static_cast<int32_t>(v * uw + u);
                    }
                if (pass == 0u)
                {
                    if (lo > hi || hi - lo > (64u << 20) / 4u)
                        return false;
                    m_scratchPixelAt.assign(hi - lo + 1u, -1);
                }
            }
            // each texel's bits out of the upload's pixel holding them
            thread_local std::vector<uint32_t> texels;
            texels.resize(static_cast<size_t>(w) * h);
            const uint8_t *bytes = uploadBytesPtr(*source);
            const size_t dataBits = source->sizeBytes * 8u;
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    uint32_t bit = 0, width = 0;
                    if (!GSMem::PixelBits(t.psm, t.tbp0, t.tbw, x, y, bit, width) || width > 32u)
                        return false;
                    const uint32_t key = bit / ubits, within = bit % ubits;
                    if (key < lo || key > hi || within + width > ubits || m_scratchPixelAt[key - lo] < 0)
                        return false; // a texel the upload does not hold
                    const size_t at = static_cast<size_t>(m_scratchPixelAt[key - lo]) * ubits + within;
                    if (at + width > dataBits)
                        return false;
                    uint64_t word = 0;
                    std::memcpy(&word, bytes + at / 8u, std::min<size_t>(8u, source->sizeBytes - at / 8u));
                    texels[static_cast<size_t>(y) * w + x] = static_cast<uint32_t>((word >> (at % 8u)) & ((width >= 32u) ? 0xFFFFFFFFull : ((1ull << width) - 1ull)));
                }
            m_cpu.DecodeTextureFromTexels(d, texels, out);
            ++m_decodeFromUpload;
            if (c.bitbltbuf.dpsm != t.psm)
                ++m_decodeCrossFormat;
            if (verify)
            {
                std::vector<uint32_t> fromVram;
                materializeRectKeepTransfer(t.psm, t.tbp0, t.tbw, 0u, 0u, w, h);
                m_cpu.DecodeTexture(d, fromVram);
                const bool same = fromVram == out;
                ++(same ? m_decodeVerifySame : m_decodeVerifyDiffer);
                if (!same && m_decodeVerifyDiffer <= 8u)
                {
                    size_t k = 0;
                    while (k < out.size() && k < fromVram.size() && out[k] == fromVram[k])
                        ++k;
                    std::fprintf(stderr, "[gs-hw] texture from upload differs: tbp %u tbw %u psm %u %ux%u from upload dpsm %u %ux%u at (%u, %u); "
                                         "first at texel %zu: %08x vs VRAM %08x\n", t.tbp0, t.tbw, t.psm, w, h, c.bitbltbuf.dpsm, uw, uh,
                                 c.trxpos.dsax, c.trxpos.dsay, k, k < out.size() ? out[k] : 0u, k < fromVram.size() ? fromVram[k] : 0u);
                }
                if ((m_decodeVerifySame + m_decodeVerifyDiffer) % 500u == 0u)
                    std::fprintf(stderr, "[gs-hw] textures from upload checked: %llu the same as from VRAM, %llu differ\n",
                                 (unsigned long long)m_decodeVerifySame, (unsigned long long)m_decodeVerifyDiffer);
            }
            return true;
        }

        // [gta-recomp] docs/FULLY_NATIVE.md step 3: a CLUT load reads its palette from the queued upload that wrote it - the
        // linear rectangle the game sent - instead of writing that upload (and every queued upload overlapping it) into
        // CPU VRAM to read it back. VCS uploads each texture's CLUT with the texture on every bind, so this was ~80% of
        // the swizzled VRAM writes while driving. Used when one queued whole upload at the CLUT's base, in its format,
        // is the latest writer of every block the load reads and covers the pixels it reads; otherwise VRAM as before.
        // PS2X_HW_CLUT_FROM_UPLOAD=0: always VRAM. PS2X_HW_CLUT_VERIFY=1: the VRAM load runs as well and the 512 CLUT
        // entries are compared.
        // Returns 0 if VRAM fallback is needed, 1 if loaded into CPU backend, 2 if skipped (unchanged / CLD skip).
        int loadClutFromQueuedUpload(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_CLUT_FROM_UPLOAD");
                return !(e && e[0] == '0');
            }();
            static const bool verify = std::getenv("PS2X_HW_CLUT_VERIFY") != nullptr;
            if (!on || m_pendingUploads.empty())
                return 0;
            const bool eightBit = tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T8H;
            const bool csm2 = tex0.csm != 0u;
            const uint32_t bw = csm2 ? std::max<uint32_t>(texclut.cbw, 1u) : 1u;
            const uint32_t x0 = csm2 ? texclut.cou * 16u : 0u, y0 = csm2 ? texclut.cov : 0u;
            const uint32_t w = csm2 ? (eightBit ? 256u : 16u) : (eightBit ? 16u : 8u), h = csm2 ? 1u : (eightBit ? 16u : 2u);
            m_scratchRead.clear();
            rectBlocks(tex0.cpsm, tex0.cbp, bw, x0, y0, w, h, m_scratchRead, nullptr);
            const PendingUpload *source = soleQueuedWriter(m_scratchRead);
            if (!source)
                return 0;
            const GSTransferCommand &c = source->cmd;
            if (c.bitbltbuf.dbp != tex0.cbp || c.bitbltbuf.dpsm != tex0.cpsm || c.trxpos.dsax != 0u || c.trxpos.dsay != 0u ||
                (c.bitbltbuf.dpsm != GS_PSM_CT32 && c.bitbltbuf.dpsm != GS_PSM_CT16))
                return 0;
            const uint32_t clutReg = csm2 ? (uint32_t(texclut.cbw & 0x3Fu) | (uint32_t(texclut.cou & 0x3Fu) << 6) |
                                             (uint32_t(texclut.cov & 0x7FFu) << 12))
                                          : 0u;
            if (fastUploadOpt() && !verify && m_lastClut.valid && source->dataHash != 0ull &&
                (tex0.cld == 1u || (m_lastClut.cld == tex0.cld && m_lastClut.cbp == tex0.cbp)) &&
                m_lastClut.dataHash == source->dataHash && m_lastClut.psm == tex0.psm && m_lastClut.cpsm == tex0.cpsm &&
                m_lastClut.csm == tex0.csm && m_lastClut.csa == tex0.csa && m_lastClut.clutReg == clutReg &&
                m_lastClut.rrw == c.trxreg.rrw && m_lastClut.rrh == c.trxreg.rrh)
            {
                ++m_clutFromUpload;
                ++m_clutSkipRepeat;
                return 2;
            }
            const int loaded = m_cpu.LoadClutFromRect(tex0, texclut, uploadBytesPtr(*source), c.trxreg.rrw, c.trxreg.rrh);
            if (loaded < 0)
            {
                m_lastClut.valid = false;
                return 0;
            }
            ++m_clutFromUpload;
            if (loaded == 0)
                return fastUploadOpt() ? 2 : 1;
            if (fastUploadOpt() && source->dataHash != 0ull)
            {
                m_lastClut.valid = true;
                m_lastClut.dataHash = source->dataHash;
                m_lastClut.psm = tex0.psm;
                m_lastClut.cbp = tex0.cbp;
                m_lastClut.cpsm = tex0.cpsm;
                m_lastClut.csm = tex0.csm;
                m_lastClut.csa = tex0.csa;
                m_lastClut.cld = tex0.cld;
                m_lastClut.clutReg = clutReg;
                m_lastClut.rrw = c.trxreg.rrw;
                m_lastClut.rrh = c.trxreg.rrh;
            }
            else
            {
                m_lastClut.valid = false;
            }
            if (verify && loaded > 0)
            {
                const std::array<uint16_t, 512> fromUpload = m_cpu.ClutEntries();
                materializeRectKeepTransfer(tex0.cpsm, tex0.cbp, bw, x0, y0, w, h);
                m_cpu.ReloadClutFromVram(tex0, texclut);
                const bool same = fromUpload == m_cpu.ClutEntries();
                ++(same ? m_clutVerifySame : m_clutVerifyDiffer);
                if (!same && m_clutVerifyDiffer <= 8u)
                    std::fprintf(stderr, "[gs-hw] clut from upload differs: cbp %u cpsm %u csm %u csa %u psm %u upload %ux%u\n", tex0.cbp,
                                 tex0.cpsm, tex0.csm, tex0.csa, tex0.psm, c.trxreg.rrw, c.trxreg.rrh);
                if ((m_clutVerifySame + m_clutVerifyDiffer) % 100000u == 0u)
                    std::fprintf(stderr, "[gs-hw] clut from upload checked: %llu the same as from VRAM, %llu differ\n",
                                 (unsigned long long)m_clutVerifySame, (unsigned long long)m_clutVerifyDiffer);
            }
            return 1;
        }

        void ensureCpuTransfer()
        {
            if (m_cpuTransferDirty)
            {
                m_cpu.BeginTransfer(m_transfer);
                m_cpuTransferDirty = false;
            }
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            if (command.direction != 0u) // local -> host / local -> local read VRAM right away
                materializeAll();
            m_transfer = command;
            // Defer m_cpu.BeginTransfer (mutex + state setup) for lazy host->local transfers until an actual CPU write runs.
            if (command.direction == 0u && lazyUploadsEnabled() && fastUploadOpt())
                m_cpuTransferDirty = true;
            else
            {
                m_cpu.BeginTransfer(command);
                m_cpuTransferDirty = false;
            }
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_loggedTransfers < 400u)
            {
                ++m_loggedTransfers;
                std::fprintf(stderr, "[gs-hw] transfer dir=%u sbp=%u sbw=%u spsm=%u ss=%u,%u -> dbp=%u dbw=%u dpsm=%u ds=%u,%u size=%ux%u\n",
                             command.direction, command.bitbltbuf.sbp, command.bitbltbuf.sbw, command.bitbltbuf.spsm,
                             command.trxpos.ssax, command.trxpos.ssay, command.bitbltbuf.dbp, command.bitbltbuf.dbw,
                             command.bitbltbuf.dpsm, command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw, command.trxreg.rrh);
            }
            if (command.direction == 2u) // local -> local: destination pages change
                touchTransferDest();
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_transfer.bitbltbuf.dbp >= 13584u && m_transfer.bitbltbuf.dbp < 13600u && m_loggedTransfers < 400u)
            {
                std::fprintf(stderr, "[gs-hw]   data %u bytes: %02x%02x%02x%02x %02x%02x%02x%02x\n", sizeBytes, data[0], data[1], data[2],
                             data[3], data[4], data[5], data[6], data[7]);
                static int dumpedCluts = 0;
                if (sizeBytes == 1024u && dumpedCluts < 8)
                {
                    char name[32];
                    std::snprintf(name, sizeof(name), "hw_clut%d.bin", dumpedCluts++);
                    if (FILE *f = std::fopen(name, "wb"))
                    {
                        std::fwrite(data, 1, sizeBytes, f);
                        std::fclose(f);
                    }
                }
            }
            if (debug && sizeBytes >= 65536u)
            {
                uint64_t h = 1469598103934665603ull;
                for (uint32_t i = 0; i < sizeBytes; ++i)
                    h = (h ^ data[i]) * 1099511628211ull;
                std::fprintf(stderr, "[gs-hw] upload %u bytes dpsm=%u fnv=%016llx first=%02x%02x%02x%02x%02x%02x%02x%02x\n", sizeBytes,
                             m_transfer.bitbltbuf.dpsm, static_cast<unsigned long long>(h), data[0], data[1], data[2], data[3], data[4],
                             data[5], data[6], data[7]);
                static int dumped = 0;
                if (dumped < 8 && sizeBytes == 262144u)
                {
                    char name[32];
                    std::snprintf(name, sizeof(name), "hw_upload%d.bin", dumped++);
                    if (FILE *f = std::fopen(name, "wb"))
                    {
                        std::fwrite(data, 1, sizeBytes, f);
                        std::fclose(f);
                    }
                }
            }
            // [gta-recomp] No data: VCS's upload header packet ends with the IMAGE tag and the pixels follow in the next DIRECT
            // (PS2Memory::submitVif1DirectData), so the front end hands over 0 bytes first. Nothing is written - and nothing
            // queued may be forced out or have its page generations bumped for it (it was ~240k forced writes / 5 s driving).
            if (sizeBytes == 0u)
                return;
            // [gta-recomp] the raster this upload sends (gsHwSetUploadSource), when its size says it is that one
            const uint32_t raster = t_uploadSourceBytes == sizeBytes ? t_uploadSourceAddress : 0u;
            t_uploadSourceBytes = 0u;
            // [gta-recomp] Games re-send the same textures every frame. A whole-transfer upload identical to the last
            // one to the same place, with nothing else written to those pages since, changes nothing: skip the
            // swizzled write and keep the page generations (so cached GPU textures stay valid).
            const GSTransferCommand &t = m_transfer;
            uint32_t first = 0, last = 0;
            pageRange(t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw, t.trxreg.rrh,
                      first, last);
            const uint64_t bitsPerPixel = transferBitsPerPixel(t.bitbltbuf.dpsm);
            const bool wholeTransfer = bitsPerPixel != 0u && last <= kPages &&
                                       static_cast<uint64_t>(t.trxreg.rrw) * t.trxreg.rrh * bitsPerPixel / 8u == sizeBytes;
            uint64_t uploadKey = 0, dataHash = 0;
            { // PS2X_HW_UPSTATS=1: upload kinds every 5 s
                static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                static uint64_t whole = 0, partial = 0, bytesWhole = 0, bytesPartial = 0;
                static auto last = ps2x::hostNow();
                if (stats)
                {
                    (wholeTransfer ? whole : partial) += 1;
                    (wholeTransfer ? bytesWhole : bytesPartial) += sizeBytes;
                    if (!wholeTransfer && partial < 20)
                        std::fprintf(stderr, "[upload] partial: %u bytes, rect %ux%u psm %u (expects %llu)\n", sizeBytes, t.trxreg.rrw,
                                     t.trxreg.rrh, t.bitbltbuf.dpsm,
                                     static_cast<unsigned long long>(uint64_t(t.trxreg.rrw) * t.trxreg.rrh * bitsPerPixel / 8u));
                    const auto now = ps2x::hostNow();
                    if (now - last > std::chrono::seconds(5))
                    {
                        last = now;
                        std::fprintf(stderr, "[upload] whole %llu (%llu KB) partial %llu (%llu KB) skipped %llu\n",
                                     (unsigned long long)whole, (unsigned long long)(bytesWhole >> 10), (unsigned long long)partial,
                                     (unsigned long long)(bytesPartial >> 10), (unsigned long long)m_skippedUploads);
                        whole = partial = bytesWhole = bytesPartial = 0;
                        m_skippedUploads = 0;
                    }
                }
            }
            uint32_t cachedSlot = UINT32_MAX, cachedOff = 0u;
            if (wholeTransfer)
            {
                if (const uint32_t sidx = ps2_upload_cache::t_activeGifSlot; sidx != UINT32_MAX)
                {
                    const auto &slot = ps2_upload_cache::receiverCache().gifSlots[sidx];
                    if (slot.valid && data >= slot.bytes.data() && data + sizeBytes <= slot.bytes.data() + slot.size)
                    {
                        cachedSlot = sidx;
                        cachedOff = static_cast<uint32_t>(data - slot.bytes.data());
                    }
                }
                uploadKey = mix64(mix64(0x51ull, t.bitbltbuf.dbp | (uint64_t(t.bitbltbuf.dbw) << 16) | (uint64_t(t.bitbltbuf.dpsm) << 24) |
                                                     (uint64_t(t.trxpos.dsax) << 32) | (uint64_t(t.trxpos.dsay) << 48)),
                                  t.trxreg.rrw | (uint64_t(t.trxreg.rrh) << 16) | (uint64_t(sizeBytes) << 32));
                if (cachedSlot != UINT32_MAX)
                {
                    auto &slot = ps2_upload_cache::receiverCache().gifSlots[cachedSlot];
                    if (slot.hasUploadHash && slot.uploadOff == cachedOff && slot.uploadSize == sizeBytes)
                        dataHash = slot.uploadHash;
                    else
                    {
                        dataHash = hashBytes(data, sizeBytes);
                        if (!slot.hasUploadHash)
                        {
                            slot.uploadHash = dataHash;
                            slot.uploadOff = cachedOff;
                            slot.uploadSize = sizeBytes;
                            slot.hasUploadHash = true;
                        }
                    }
                }
                else
                    dataHash = hashBytes(data, sizeBytes);
                if (fastUploadOpt())
                {
                    const UploadRecord &rec = m_fastUploads[(uploadKey ^ (uploadKey >> 16)) & (kUploadTableSize - 1u)];
                    if (rec.valid && rec.key == uploadKey && rec.hash == dataHash && rec.first == first && rec.pages == last - first &&
                        pagesUntouched(first, last, rec.writeSeq))
                    {
                        ++m_skippedUploads;
                        return;
                    }
                }
                else
                {
                    auto it = m_uploads.find(uploadKey);
                    if (it != m_uploads.end() && it->second.hash == dataHash && it->second.first == first &&
                        it->second.pages == last - first && pagesUntouched(first, last, it->second.writeSeq))
                    {
                        ++m_skippedUploads;
                        return;
                    }
                }
            }
            const uint32_t dpsm = t.bitbltbuf.dpsm;
            const bool overlapsRt = overlapsRenderTarget(first, last);
            if (wholeTransfer && sizeBytes != 0u && lazyUploadsEnabled() &&
                (dpsm == GS_PSM_T4 || dpsm == GS_PSM_T8 || dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT16) && !overlapsRt)
            {
                m_uploadRaster = raster;
                deferUpload(data, sizeBytes, dataHash, cachedSlot, cachedOff);
            }
            else
            {
                { // PS2X_HW_UPSTATS=1: why an upload is written straight away
                    static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                    if (stats)
                    {
                        static std::map<std::string, uint64_t> why;
                        static auto lastWhy = ps2x::hostNow();
                        char key[96];
                        std::snprintf(key, sizeof(key), "%s psm %u %ux%u %u bytes%s", !wholeTransfer ? "partial" : "whole", dpsm, t.trxreg.rrw, t.trxreg.rrh, sizeBytes,
                                      wholeTransfer && overlapsRt ? " over a render target" : "");
                        ++why[key];
                        if (ps2x::hostNow() - lastWhy > std::chrono::seconds(5))
                        {
                            lastWhy = ps2x::hostNow();
                            std::vector<std::pair<uint64_t, std::string>> top;
                            for (const auto &[k, n] : why)
                                top.push_back({n, k});
                            std::sort(top.rbegin(), top.rend());
                            for (size_t i = 0; i < top.size() && i < 8u; ++i)
                                std::fprintf(stderr, "[upload] direct %llu: %s\n", (unsigned long long)top[i].first, top[i].second.c_str());
                            why.clear();
                        }
                    }
                }
                if (prepareDirectUpload() && ++m_lazyWhy[2])
                    m_cpuTransferDirty = true; // replaying queued uploads replaced the CPU backend's transfer state
                ensureCpuTransfer();
                m_cpu.UploadImage(data, sizeBytes);
            }
            touchTransferDestRange(first, last, overlapsRt);
            if (wholeTransfer)
            {
                UploadInfo &info = m_uploadAt.get(t.bitbltbuf.dbp);
                // [gta-recomp][sa] Preserve the last (0,0) whole upload at dbp when a subsequent non-origin upload
                // overwrites the same base slot (e.g. CLUT/strip at nonzero offset), so textures reading intact (0,0)
                // pages still resolve by content. VCS_TEXKEY_ORIGIN=0 disables.
                if ((t.trxpos.dsax | t.trxpos.dsay) != 0u && info.x == 0u && info.y == 0u && info.w != 0u && originUploads())
                    m_uploadAtOrigin.get(t.bitbltbuf.dbp) = info;
                else if ((t.trxpos.dsax | t.trxpos.dsay) == 0u)
                    m_uploadAtOrigin.erase(t.bitbltbuf.dbp);
                info.hash = dataHash;
                info.raster = raster;
                info.dbw = t.bitbltbuf.dbw;
                info.dpsm = t.bitbltbuf.dpsm;
                info.x = t.trxpos.dsax;
                info.y = t.trxpos.dsay;
                info.w = t.trxreg.rrw;
                info.h = t.trxreg.rrh;
                info.first = first;
                info.pages = last - first;
                info.writeSeq = m_pageWriteSeq[first];
                if (fastUploadOpt())
                {
                    UploadRecord &rec = m_fastUploads[(uploadKey ^ (uploadKey >> 16)) & (kUploadTableSize - 1u)];
                    rec.valid = true;
                    rec.key = uploadKey;
                    rec.hash = dataHash;
                    rec.first = first;
                    rec.pages = last - first;
                    rec.writeSeq = info.writeSeq;
                }
                else
                {
                    if (m_uploads.size() > 4096u)
                        m_uploads.clear();
                    UploadRecord &rec = m_uploads[uploadKey];
                    rec.hash = dataHash;
                    rec.first = first;
                    rec.pages = last - first;
                    rec.writeSeq = info.writeSeq;
                }
            }
        }

        static uint64_t transferBitsPerPixel(uint32_t psm)
        {
            switch (psm)
            {
            case GS_PSM_CT32: case GS_PSM_Z32: return 32u;
            case GS_PSM_CT24: case GS_PSM_Z24: return 24u;
            case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: return 16u;
            case GS_PSM_T8: case GS_PSM_T8H: return 8u;
            case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: return 4u;
            default: return 0u;
            }
        }

        static uint64_t hashBytes(const uint8_t *data, uint32_t size)
        {
            // [gta-recomp] XXH3 (render::textureHash, the texture packs' hash; SIMD, ~10x the lanes below): every whole
            // upload is hashed to skip the ones the game sends again, and the hash was the largest part of UploadImage -
            // UploadImage 12% of the GS stage's time on the cruise (PERFORMANCE.md 42). The value only keys caches in
            // this backend. PS2X_HW_UPLOAD_HASH=lanes: the hash before.
            static const bool lanes = [] {
                const char *e = std::getenv("PS2X_HW_UPLOAD_HASH");
                return e && std::strcmp(e, "lanes") == 0;
            }();
            if (!lanes)
                return render::textureHash(data, size);
            // four independent lanes (one multiply chain was the cost of hashing every streamed upload)
            uint64_t h[4] = {0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
            uint32_t i = 0;
            for (; i + 32u <= size; i += 32u)
                for (int l = 0; l < 4; ++l)
                {
                    uint64_t v;
                    std::memcpy(&v, data + i + l * 8u, 8);
                    h[l] = (h[l] ^ (v * 0xBF58476D1CE4E5B9ull)) * 0x94D049BB133111EBull;
                    h[l] ^= h[l] >> 29;
                }
            for (; i + 8u <= size; i += 8u)
            {
                uint64_t v;
                std::memcpy(&v, data + i, 8);
                h[0] = (h[0] ^ (v * 0xBF58476D1CE4E5B9ull)) * 0x94D049BB133111EBull;
                h[0] ^= h[0] >> 29;
            }
            for (; i < size; ++i)
                h[0] = (h[0] ^ data[i]) * 0x100000001B3ull;
            return mix64(mix64(mix64(h[0], h[1]), h[2]), h[3]);
        }

        // [gta-recomp] queued uploads' data buffers, bucketed by size class so CLUTs never swap capacities with textures
        static constexpr size_t kUploadPoolBuckets = 9u;
        std::vector<std::vector<uint8_t>> m_uploadBufferPools[kUploadPoolBuckets];
        std::vector<std::vector<uint8_t>> m_uploadBufferPool;
        static size_t uploadPoolBucket(size_t bytes)
        {
            if (bytes <= 512u)
                return 0u;
            const unsigned w = std::bit_width(bytes - 1u);
            return w >= 17u ? 8u : size_t(w - 9u);
        }
        void takeUploadData(size_t sizeBytes, std::vector<uint8_t> &out)
        {
            if (fastUploadOpt())
            {
                const size_t b = uploadPoolBucket(sizeBytes);
                auto &pool = m_uploadBufferPools[b];
                if (b < 8u && !pool.empty())
                {
                    out = std::move(pool.back());
                    pool.pop_back();
                    return;
                }
                if (b == 8u)
                {
                    for (size_t i = pool.size(); i-- > 0;)
                        if (pool[i].capacity() >= sizeBytes)
                        {
                            out = std::move(pool[i]);
                            pool[i] = std::move(pool.back());
                            pool.pop_back();
                            return;
                        }
                }
                out.clear();
                if (b < 8u)
                    out.reserve(size_t(512u) << b);
                return;
            }
            if (!m_uploadBufferPool.empty())
            {
                out = std::move(m_uploadBufferPool.back());
                m_uploadBufferPool.pop_back();
            }
        }
        void recycleUploadData(std::vector<uint8_t> &data)
        {
            if (fastUploadOpt())
            {
                const size_t cap = data.capacity();
                if (cap >= 512u && cap <= (1u << 20))
                {
                    const unsigned w = std::bit_width(cap);
                    const size_t b = w >= 18u ? 8u : size_t(w - 10u); // guaranteed cap >= (512 << b) for b < 8
                    auto &pool = m_uploadBufferPools[b];
                    const size_t limit = (b == 8u) ? 16u : 64u;
                    if (pool.size() < limit)
                    {
                        data.clear();
                        pool.push_back(std::move(data));
                        return;
                    }
                }
                std::vector<uint8_t>().swap(data);
                return;
            }
            if (m_uploadBufferPool.size() < 256u && data.capacity() <= (1u << 20))
            {
                data.clear();
                m_uploadBufferPool.push_back(std::move(data));
            }
            std::vector<uint8_t>().swap(data);
        }

        void Flush() override { m_cpu.Flush(); }
        void TextureFlush() override { m_cpu.TextureFlush(); }
        void Sync(GSSyncReason reason) override { m_cpu.Sync(reason); }
        PresentationFrame Present(const GSPresentationRequest &request) override { return m_cpu.Present(request); }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            materializeAllKeepTransfer();
            HwState s{};
            s.fbp = context.frame.fbp;
            s.fbw = context.frame.fbw;
            s.fpsm = context.frame.psm;
            s.scx0 = context.scissor.x0;
            s.scy0 = context.scissor.y0;
            s.scx1 = context.scissor.x1;
            s.scy1 = context.scissor.y1;
            Frame &f = *m_frame;
            f.cmds.push_back({CmdType::Clear, static_cast<uint32_t>(f.clears.size())});
            f.clears.push_back({s, rgba});
            m_cpu.ClearFramebuffer(context, rgba);
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            materializeAllKeepTransfer();
            return m_cpu.ConsumeLocalToHostBytes(dst, maxBytes);
        }
        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            const_cast<HwBackend *>(this)->materializeAllKeepTransfer();
            return m_cpu.ReadVram(psm, base, bw, x, y);
        }
        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            materializeAllKeepTransfer();
            m_cpu.WriteVram(psm, base, bw, x, y, value);
        }
        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            const_cast<HwBackend *>(this)->materializeAllKeepTransfer();
            m_cpu.SnapshotVram(out);
        }
        GSTransferSnapshot GetTransferSnapshot() const override
        {
            const_cast<HwBackend *>(this)->materializeAllKeepTransfer();
            const_cast<HwBackend *>(this)->ensureCpuTransfer();
            return m_cpu.GetTransferSnapshot();
        }

        // ---- [gta-recomp] lazy texture uploads ---------------------------------------------------------------------
        // VCS re-sends its T4/T8 model textures into shared VRAM every frame (~20 MB/s). The GPU side finds them in
        // its content-keyed texture cache, so the swizzled copy in CPU VRAM is only needed when something reads those
        // bytes: a texture decode on a cache miss, a CLUT load, a readback, a local transfer, a clear. Whole T4/T8
        // uploads (not over a render target) are therefore queued and written into CPU VRAM - in order, together with
        // every earlier queued upload overlapping them - only when such a read touches their 256-byte blocks. Blocks,
        // not pages: VCS keeps each texture's CLUT in the same page. A queued upload whose blocks have all been
        // completely overwritten by later uploads is dropped (the steady state: the same slots refilled each frame).
        // PS2X_HW_LAZY_UPLOADS=0 writes every upload immediately (as before).
        static constexpr uint32_t kBlocks = 16384u; // 4 MiB / 256 B

        template <typename T, size_t InlineN>
        struct SmallInlineVec
        {
            T inlineData[InlineN]{};
            std::vector<T> extra;
            uint32_t count = 0;

            uint32_t size() const { return count; }
            bool empty() const { return count == 0u; }
            T operator[](uint32_t i) const { return i < InlineN ? inlineData[i] : extra[i - InlineN]; }
            void assign(const T *src, size_t n)
            {
                count = static_cast<uint32_t>(n);
                const size_t inl = std::min(n, InlineN);
                if (inl)
                    std::memcpy(inlineData, src, inl * sizeof(T));
                if (n > InlineN)
                    extra.assign(src + InlineN, src + n);
                else
                    extra.clear();
            }
        };

        template <typename T>
        struct PendingDeque
        {
            std::vector<T> ring;
            size_t head = 0, count = 0;

            bool empty() const { return count == 0u; }
            size_t size() const { return count; }
            T &front() { return ring[head]; }
            const T &front() const { return ring[head]; }
            T &operator[](size_t i) { return ring[(head + i) & (ring.size() - 1u)]; }
            const T &operator[](size_t i) const { return ring[(head + i) & (ring.size() - 1u)]; }
            void pop_front()
            {
                head = (head + 1u) & (ring.size() - 1u);
                --count;
            }
            T &emplaceBackReuse()
            {
                if (ring.empty())
                    ring.resize(2048u);
                else if (count == ring.size())
                {
                    std::vector<T> grown(ring.size() * 2u);
                    for (size_t i = 0; i < count; ++i)
                        grown[i] = std::move((*this)[i]);
                    ring.swap(grown);
                    head = 0u;
                }
                T &slot = ring[(head + count) & (ring.size() - 1u)];
                ++count;
                return slot;
            }
        };

        struct PendingUpload
        {
            GSTransferCommand cmd;
            std::vector<uint8_t> data;
            SmallInlineVec<uint16_t, 64> blocks; // touched (inline <= 64 blocks: zero heap alloc)
            uint64_t dataHash = 0;
            uint32_t live = 0;            // blocks not yet completely overwritten by a later upload
            bool done = false;            // written or dropped
            uint32_t takeStamp = 0;       // == m_wantGeneration: chosen by the current materializeBlocks
            uint32_t raster = 0;          // [gta-recomp] the game's raster it sends (step 3d), 0 unknown
            uint32_t sizeBytes = 0;
            uint32_t cacheSlot = UINT32_MAX;
            uint32_t cacheOff = 0;
        };
        const uint8_t *uploadBytesPtr(const PendingUpload &u) const
        {
            return (u.cacheSlot != UINT32_MAX) ? (ps2_upload_cache::receiverCache().gifSlots[u.cacheSlot].bytes.data() + u.cacheOff)
                                               : u.data.data();
        }
        static void onEvictPinnedGifSlot(void *ctx, uint32_t slotIdx, const uint8_t *oldBytes, uint32_t oldSize)
        {
            auto *self = static_cast<HwBackend *>(ctx);
            if (self->m_gifSlotPins[slotIdx] == 0u)
                return;
            for (size_t i = 0; i < self->m_pendingUploads.size(); ++i)
            {
                PendingUpload &u = self->m_pendingUploads[i];
                if (!u.done && u.cacheSlot == slotIdx)
                {
                    self->takeUploadData(u.sizeBytes, u.data);
                    if (u.cacheOff + u.sizeBytes <= oldSize)
                        u.data.assign(oldBytes + u.cacheOff, oldBytes + u.cacheOff + u.sizeBytes);
                    else
                        u.data.assign(u.sizeBytes, 0u);
                    u.cacheSlot = UINT32_MAX;
                    u.cacheOff = 0u;
                }
            }
            self->m_gifSlotPins[slotIdx] = 0u;
        }
        uint32_t m_uploadRaster = 0; // [gta-recomp] UploadImage -> deferUpload

        static bool lazyUploadsEnabled()
        {
            static const bool on = [] {
                const char *v = std::getenv("PS2X_HW_LAZY_UPLOADS");
                return !(v && v[0] == '0');
            }();
            return on;
        }

        void markRtPages(uint32_t fbp, uint32_t pageCount)
        {
            const uint32_t end = fbp + pageCount;
            if (end > kPages)
                m_rtOverflow = true;
            const uint32_t hi = std::min(end, kPages);
            for (uint32_t p = fbp; p < hi; ++p)
                m_rtPageMask[p >> 6u] |= (1ull << (p & 63u));
        }

        void rebuildRtPageMask()
        {
            m_rtPageMask.fill(0ull);
            m_rtOverflow = false;
            for (const auto &[fbp, rt] : m_rts)
                markRtPages(fbp, rt.pageRows * rt.fbw);
        }

        bool overlapsRenderTarget(uint32_t first, uint32_t last) const
        {
            const uint32_t hi = std::min(last, kPages);
            if (first < hi)
            {
                const uint32_t w0 = first >> 6u, w1 = (hi - 1u) >> 6u;
                const uint64_t m0 = (~0ull) << (first & 63u);
                const uint64_t m1 = (~0ull) >> (63u - ((hi - 1u) & 63u));
                if (w0 == w1)
                {
                    if (m_rtPageMask[w0] & (m0 & m1))
                        return true;
                }
                else
                {
                    if (m_rtPageMask[w0] & m0)
                        return true;
                    for (uint32_t w = w0 + 1u; w < w1; ++w)
                        if (m_rtPageMask[w])
                            return true;
                    if (m_rtPageMask[w1] & m1)
                        return true;
                }
            }
            if (!m_rtOverflow)
                return false;
            for (const auto &[fbp, rt] : m_rts)
                if (first < fbp + rt.pageRows * rt.fbw && last > fbp)
                    return true;
            return false;
        }

        // Blocks of a rectangle; formats RectBlocks does not know count as their whole pages.
        // Deduplicates touched blocks once on cache fill so deferUpload avoids vector copies and per-upload dedup.
        struct RectBlocksMemo
        {
            uint32_t psm = 0, bp = 0, bw = 0, x = 0, y = 0, w = 0, h = 0;
            bool valid = false;
            std::vector<uint16_t> touched, full;
        };
        std::array<RectBlocksMemo, 128u> m_rectBlocksMemo;

        const RectBlocksMemo &rectBlocksMemo(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            const uint32_t idx = (bp ^ (psm * 2654435761u) ^ (bw << 7) ^ (w << 3) ^ h ^ (x << 5) ^ (y << 9)) & 127u;
            RectBlocksMemo &memo = m_rectBlocksMemo[idx];
            if (memo.valid && memo.psm == psm && memo.bp == bp && memo.bw == bw && memo.x == x && memo.y == y && memo.w == w && memo.h == h)
                return memo;
            memo.psm = psm;
            memo.bp = bp;
            memo.bw = bw;
            memo.x = x;
            memo.y = y;
            memo.w = w;
            memo.h = h;
            memo.touched.clear();
            memo.full.clear();
            if (!GSMem::RectBlocks(psm, bp, bw, x, y, w, h, memo.touched, &memo.full))
            {
                uint32_t first, last;
                pageRange(bp, bw, psm, x, y, w, h, first, last);
                for (uint32_t pg = first; pg < last; ++pg)
                    for (uint32_t b = 0; b < 32u; ++b)
                        memo.touched.push_back(static_cast<uint16_t>(((pg * 32u) + b) % kBlocks));
            }
            if (++m_touchedGen == 0u)
            {
                std::fill(m_touchedStamp.begin(), m_touchedStamp.end(), 0u);
                m_touchedGen = 1u;
            }
            const uint32_t stamp = m_touchedGen;
            uint32_t uniq = 0;
            for (uint16_t b : memo.touched)
                if (m_touchedStamp[b] != stamp)
                {
                    m_touchedStamp[b] = stamp;
                    memo.touched[uniq++] = b;
                }
            memo.touched.resize(uniq);
            memo.valid = true;
            return memo;
        }

        void rectBlocks(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::vector<uint16_t> &touched,
                        std::vector<uint16_t> *full)
        {
            const RectBlocksMemo &memo = rectBlocksMemo(psm, bp, bw, x, y, w, h);
            touched.insert(touched.end(), memo.touched.begin(), memo.touched.end());
            if (full)
                full->insert(full->end(), memo.full.begin(), memo.full.end());
        }

        PendingUpload *pendingById(uint64_t id)
        {
            if (id < m_pendingFrontId || id - m_pendingFrontId >= m_pendingUploads.size())
                return nullptr;
            PendingUpload &u = m_pendingUploads[static_cast<size_t>(id - m_pendingFrontId)];
            return u.done ? nullptr : &u;
        }

        // [gta-recomp] The queued upload that is the latest writer of every one of these blocks, if one is (none: a block
        // was written before the queue, or its latest writers differ)
        const PendingUpload *soleQueuedWriter(const std::vector<uint16_t> &blocks)
        {
            const PendingUpload *source = nullptr;
            if (fastUploadOpt())
            {
                for (uint16_t b : blocks)
                {
                    if (!m_blockPending[b])
                        return nullptr;
                    const PendingUpload *latest = pendingById(m_blockLastWriter[b]);
                    if (!latest || (source && latest != source))
                        return nullptr;
                    source = latest;
                }
                return source;
            }
            for (uint16_t b : blocks)
            {
                const PendingUpload *latest = nullptr;
                uint64_t latestId = 0;
                for (uint64_t id : m_blockUploads[b])
                    if (const PendingUpload *u = pendingById(id); u && (!latest || id > latestId))
                    {
                        latest = u;
                        latestId = id;
                    }
                if (!latest || (source && latest != source))
                    return nullptr;
                source = latest;
            }
            return source;
        }

        void setPendingUploadPayload(PendingUpload &pu, const uint8_t *data, uint32_t sizeBytes, uint32_t cacheSlot, uint32_t cacheOff)
        {
            if (cacheSlot != UINT32_MAX)
            {
                pu.cacheSlot = cacheSlot;
                pu.cacheOff = cacheOff;
                ++m_gifSlotPins[cacheSlot];
                ++m_deferPinned;
            }
            else
            {
                pu.cacheSlot = UINT32_MAX;
                pu.cacheOff = 0u;
                takeUploadData(sizeBytes, pu.data);
                pu.data.assign(data, data + sizeBytes);
                ++m_deferCopied;
            }
        }

        void releasePendingUploadPayload(PendingUpload &u)
        {
            if (u.cacheSlot != UINT32_MAX)
            {
                --m_gifSlotPins[u.cacheSlot];
                u.cacheSlot = UINT32_MAX;
                u.cacheOff = 0u;
            }
            else
                recycleUploadData(u.data);
        }

        void retire(PendingUpload &u)
        {
            u.done = true;
            for (uint32_t bi = 0; bi < u.blocks.size(); ++bi)
                --m_blockPending[u.blocks[bi]];
            m_pendingBytes -= u.sizeBytes;
            releasePendingUploadPayload(u);
            while (!m_pendingUploads.empty() && m_pendingUploads.front().done)
            {
                m_pendingUploads.pop_front();
                ++m_pendingFrontId;
            }
        }

        void dropOverwrittenBlocks(const std::vector<uint16_t> &full)
        {
            for (uint16_t b : full)
            {
                const uint64_t sw = m_soleBlockWriter[b];
                if (sw == UINT64_MAX)
                    continue;
                if (sw != kMultiWriter)
                {
                    if (PendingUpload *old = pendingById(sw))
                        if (old->live && --old->live == 0u)
                        {
                            retire(*old);
                            ++m_lazyDropped;
                        }
                    m_soleBlockWriter[b] = UINT64_MAX;
                    continue;
                }
                for (uint64_t oldId : m_blockWriters[b])
                    if (PendingUpload *old = pendingById(oldId))
                        if (old->live && --old->live == 0u)
                        {
                            retire(*old);
                            ++m_lazyDropped;
                        }
                m_blockWriters[b].clear();
                m_soleBlockWriter[b] = UINT64_MAX;
            }
        }

        void deferUpload(const uint8_t *data, uint32_t sizeBytes, uint64_t dataHash = 0ull, uint32_t cacheSlot = UINT32_MAX,
                         uint32_t cacheOff = 0u)
        {
            const GSTransferCommand &t = m_transfer;
            const RectBlocksMemo &rm = rectBlocksMemo(t.bitbltbuf.dpsm, t.bitbltbuf.dbp, t.bitbltbuf.dbw,
                                                      t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw, t.trxreg.rrh);
            // Fast O(1) in-place replacement when overwriting the latest queued upload at back or same dbp with sole ownership.
            if (!m_pendingUploads.empty() && !rm.full.empty() && rm.full.size() == rm.touched.size())
            {
                auto tryReplace = [&](PendingUpload &prev) -> bool {
                    if (prev.done || prev.live != rm.touched.size() ||
                        prev.cmd.bitbltbuf.dbp != t.bitbltbuf.dbp || prev.cmd.bitbltbuf.dbw != t.bitbltbuf.dbw ||
                        prev.cmd.bitbltbuf.dpsm != t.bitbltbuf.dpsm || prev.cmd.trxpos.dsax != t.trxpos.dsax ||
                        prev.cmd.trxpos.dsay != t.trxpos.dsay || prev.cmd.trxreg.rrw != t.trxreg.rrw ||
                        prev.cmd.trxreg.rrh != t.trxreg.rrh)
                        return false;
                    releasePendingUploadPayload(prev);
                    setPendingUploadPayload(prev, data, sizeBytes, cacheSlot, cacheOff);
                    m_pendingBytes = m_pendingBytes - prev.sizeBytes + sizeBytes;
                    prev.sizeBytes = sizeBytes;
                    prev.cmd = t;
                    prev.raster = m_uploadRaster;
                    prev.dataHash = dataHash;
                    ++m_lazyDeferred;
                    ++m_lazyDropped;
                    reportLazyStats();
                    return true;
                };
                if (tryReplace(m_pendingUploads[m_pendingUploads.size() - 1u]))
                    return;
                static const bool lazyDbpReplace = [] {
                    const char *e = std::getenv("PS2X_HW_LAZY_DBP");
                    return !(e && e[0] == '0');
                }();
                if (lazyDbpReplace && t.bitbltbuf.dbp < kBlocks)
                {
                    const uint64_t prevId = m_dbpLastPending[t.bitbltbuf.dbp];
                    if (PendingUpload *prev = pendingById(prevId))
                    {
                        bool sole = true;
                        for (uint32_t bi = 0; bi < rm.touched.size() && sole; ++bi)
                            sole = m_soleBlockWriter[rm.touched[bi]] == prevId;
                        if (sole && tryReplace(*prev))
                            return;
                    }
                }
            }
            // blocks this upload overwrites completely: earlier queued writers of them lose those blocks
            dropOverwrittenBlocks(rm.full);
            const uint64_t id = m_pendingFrontId + m_pendingUploads.size();
            if (t.bitbltbuf.dbp < kBlocks)
                m_dbpLastPending[t.bitbltbuf.dbp] = (rm.full.size() == rm.touched.size()) ? id : UINT64_MAX;
            PendingUpload &pu = m_pendingUploads.emplaceBackReuse();
            pu.done = false;
            pu.takeStamp = 0u;
            pu.cmd = t;
            pu.raster = m_uploadRaster;
            pu.dataHash = dataHash;
            pu.sizeBytes = sizeBytes;
            setPendingUploadPayload(pu, data, sizeBytes, cacheSlot, cacheOff);
            pu.blocks.assign(rm.touched.data(), rm.touched.size());
            pu.live = pu.blocks.size();
            for (uint32_t bi = 0; bi < pu.blocks.size(); ++bi)
            {
                const uint16_t b = pu.blocks[bi];
                ++m_blockPending[b];
                m_blockLastWriter[b] = id;
                const uint64_t sw = m_soleBlockWriter[b];
                if (sw == UINT64_MAX)
                    m_soleBlockWriter[b] = id;
                else
                {
                    if (sw != kMultiWriter)
                    {
                        m_blockWriters[b].push_back(sw);
                        m_soleBlockWriter[b] = kMultiWriter;
                    }
                    m_blockWriters[b].push_back(id);
                }
                std::vector<uint64_t> &uploads = m_blockUploads[b];
                if (!uploads.empty() && !pendingById(uploads.back()))
                {
                    uploads.back() = id;
                }
                else
                {
                    if (uploads.size() >= 64u) // ids of written / dropped uploads leave when met; blocks nobody reads, here
                        uploads.erase(std::remove_if(uploads.begin(), uploads.end(), [this](uint64_t old) { return !pendingById(old); }),
                                      uploads.end());
                    uploads.push_back(id);
                }
            }
            m_pendingBytes += sizeBytes;
            ++m_lazyDeferred;
            if (m_pendingUploads.size() > 16384u || m_pendingBytes > (64u << 20))
                materializeAll(); // bounded memory; deferring carries on afterwards
            reportLazyStats();
        }

        // Writes the queued uploads touching `blocks` - and, to keep the order, every earlier queued upload overlapping
        // those - into CPU VRAM. True if anything was written.
        bool materializeBlocks(const std::vector<uint16_t> &blocks, bool all = false)
        {
            if (m_pendingBytes == 0u && m_pendingUploads.empty())
                return false;
            bool any = all;
            for (size_t i = 0; i < blocks.size() && !any; ++i)
                any = m_blockPending[blocks[i]] != 0u;
            if (!any)
                return false;
            // wanted blocks: m_wantStamp[b] == stamp (no 16 KB clear per call)
            if (++m_wantGeneration == 0u)
            {
                std::fill(m_wantStamp.begin(), m_wantStamp.end(), 0u);
                for (size_t ui = 0; ui < m_pendingUploads.size(); ++ui)
                    m_pendingUploads[ui].takeStamp = 0u;
                m_wantGeneration = 1u;
            }
            const uint32_t stamp = m_wantGeneration;
            // The queued uploads to write: those touching a wanted block, where the blocks of every upload taken are
            // wanted too (closure), written in queue order. PS2X_HW_LAZY_INDEX=0: found by rescanning the whole queue
            // until nothing changes (the original; quadratic in the queue, 8% of the game thread when driving)
            static const bool indexed = [] {
                const char *v = std::getenv("PS2X_HW_LAZY_INDEX");
                return !(v && *v == '0');
            }();
            std::vector<size_t> &takeList = m_scratchTakeList;
            takeList.clear();
            if (all)
            {
                for (size_t i = 0; i < m_pendingUploads.size(); ++i)
                    if (!m_pendingUploads[i].done)
                        takeList.push_back(i);
            }
            else if (indexed)
            {
                std::vector<uint16_t> &work = m_scratchWork;
                work.clear();
                auto want = [&](uint16_t b) {
                    if (m_wantStamp[b] == stamp)
                        return;
                    m_wantStamp[b] = stamp;
                    if (m_blockPending[b])
                        work.push_back(b);
                };
                for (uint16_t b : blocks)
                    want(b);
                while (!work.empty())
                {
                    const uint16_t b = work.back();
                    work.pop_back();
                    std::vector<uint64_t> &ids = m_blockUploads[b];
                    size_t kept = 0;
                    for (size_t k = 0; k < ids.size(); ++k)
                    {
                        PendingUpload *u = pendingById(ids[k]);
                        if (!u)
                            continue; // written or dropped: pruned
                        ids[kept++] = ids[k];
                        if (u->takeStamp == stamp)
                            continue;
                        u->takeStamp = stamp;
                        takeList.push_back(static_cast<size_t>(ids[k] - m_pendingFrontId));
                        for (uint32_t bi = 0; bi < u->blocks.size(); ++bi)
                            want(u->blocks[bi]);
                    }
                    ids.resize(kept);
                }
                std::sort(takeList.begin(), takeList.end());
            }
            else
            {
                auto wanted = [&](uint16_t b) { return m_wantStamp[b] == stamp; };
                for (uint16_t b : blocks)
                    m_wantStamp[b] = stamp;
                std::vector<uint8_t> &take = m_scratchTake;
                take.assign(m_pendingUploads.size(), 0u);
                for (bool changed = true; changed;)
                {
                    changed = false;
                    for (size_t i = 0; i < m_pendingUploads.size(); ++i)
                    {
                        const PendingUpload &u = m_pendingUploads[i];
                        if (take[i] || u.done)
                            continue;
                        bool hit = false;
                        for (uint32_t k = 0; k < u.blocks.size() && !hit; ++k)
                            hit = wanted(u.blocks[k]);
                        if (!hit)
                            continue;
                        take[i] = 1u;
                        changed = true;
                        for (uint32_t bi = 0; bi < u.blocks.size(); ++bi)
                            m_wantStamp[u.blocks[bi]] = stamp;
                    }
                }
                for (size_t i = 0; i < take.size(); ++i)
                    if (take[i])
                        takeList.push_back(i);
            }
            bool wrote = false;
            for (size_t i : takeList)
            {
                PendingUpload &u = m_pendingUploads[i];
                m_cpu.BeginTransfer(u.cmd);
                m_cpu.UploadImage(uploadBytesPtr(u), u.sizeBytes);
                u.done = true;
                for (uint32_t bi = 0; bi < u.blocks.size(); ++bi)
                    --m_blockPending[u.blocks[bi]];
                m_pendingBytes -= u.sizeBytes;
                if (u.cacheSlot != UINT32_MAX)
                {
                    --m_gifSlotPins[u.cacheSlot];
                    u.cacheSlot = UINT32_MAX;
                    u.cacheOff = 0u;
                }
                else
                    recycleUploadData(u.data);
                ++m_lazyWritten;
                wrote = true;
            }
            while (!m_pendingUploads.empty() && m_pendingUploads.front().done)
            {
                m_pendingUploads.pop_front();
                ++m_pendingFrontId;
            }
            return wrote;
        }

        // Before an upload that is written straight away: queued uploads it overwrites completely are dropped; queued
        // uploads it only partly overwrites, or that keep other live blocks, are written first (in order), so a later
        // write of theirs cannot land on top of this one. True if anything was written.
        bool prepareDirectUpload()
        {
            if (m_pendingUploads.empty())
                return false;
            const GSTransferCommand &t = m_transfer;
            const RectBlocksMemo &rm = rectBlocksMemo(t.bitbltbuf.dpsm, t.bitbltbuf.dbp, t.bitbltbuf.dbw,
                                                      t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw, t.trxreg.rrh);
            dropOverwrittenBlocks(rm.full);
            // whatever is still queued on these blocks (partly covered, or alive elsewhere) goes out first
            const bool wrote = materializeBlocks(rm.touched);
            for (uint16_t b : rm.touched)
                m_blockLastWriter[b] = UINT64_MAX;
            return wrote;
        }

        bool materializeRect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            if (m_pendingUploads.empty())
                return false;
            const RectBlocksMemo &rm = rectBlocksMemo(psm, bp, bw, x, y, w, h);
            return materializeBlocks(rm.touched);
        }

        bool materializeAll()
        {
            if (m_pendingUploads.empty())
                return false;
            static const std::vector<uint16_t> none;
            return materializeBlocks(none, true);
        }

        // Outside an upload: afterwards the CPU backend's transfer state is put back to the current transfer (an
        // upload that has not received its data yet - the usual case between GIF packets).
        bool materializeRectKeepTransfer(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            if (!materializeRect(psm, bp, bw, x, y, w, h))
                return false;
            if (m_transfer.direction == 0u)
                m_cpuTransferDirty = true;
            return true;
        }
        void materializeAllKeepTransfer()
        {
            if (materializeAll())
            {
                ++m_lazyWhy[3];
                if (m_transfer.direction == 0u)
                    m_cpuTransferDirty = true;
            }
        }

        void reportLazyStats()
        {
            static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
            static auto lastReport = ps2x::hostNow();
            if (!stats || ps2x::hostNow() - lastReport < std::chrono::seconds(5))
                return;
            lastReport = ps2x::hostNow();
            std::fprintf(stderr, "[upload] lazy: deferred %llu, written later %llu, made obsolete %llu, queued now %zu (%zu KB); forced by clut %llu, decode %llu, direct upload %llu, other %llu\n",
                         (unsigned long long)m_lazyDeferred, (unsigned long long)m_lazyWritten, (unsigned long long)m_lazyDropped,
                         m_pendingUploads.size(), m_pendingBytes >> 10, (unsigned long long)m_lazyWhy[0], (unsigned long long)m_lazyWhy[1],
                         (unsigned long long)m_lazyWhy[2], (unsigned long long)m_lazyWhy[3]);
            std::fprintf(stderr, "[upload] clut loads from the queued upload: %llu (%llu skipped repeat); textures decoded from it: %llu (%llu in another format, %llu straight from its pixels); from VRAM: %llu\n",
                         (unsigned long long)m_clutFromUpload, (unsigned long long)m_clutSkipRepeat,
                         (unsigned long long)m_decodeFromUpload, (unsigned long long)m_decodeCrossFormat,
                         (unsigned long long)m_decodeFast, (unsigned long long)m_decodeFromVram);
            size_t knownRasters = 0;
            {
                std::lock_guard<std::mutex> lock(g_rasterTexturesMutex);
                knownRasters = g_rasterTextures.size();
            }
            std::fprintf(stderr, "[upload] textures made: %llu named by their raster, %llu not (%zu rasters known)\n",
                         (unsigned long long)m_texNamed, (unsigned long long)m_texUnnamed, knownRasters);
            std::fprintf(stderr, "[upload] texture binds: %llu, %llu as the last one, %llu looked up (%llu found cached)\n",
                         (unsigned long long)m_bindCalls, (unsigned long long)m_bindRepeats, (unsigned long long)m_bindLookups,
                         (unsigned long long)m_bindLookupHits);
            std::fprintf(stderr, "[upload] texture binds from the memo: %llu (%llu misses)\n",
                         (unsigned long long)m_bindMemoHits, (unsigned long long)m_bindMemoMisses);
            std::fprintf(stderr, "[upload] meshes: hits %llu, promoted %llu, transientFirst %llu (world %llu, lit %llu), evicts %llu, cached %zu\n",
                         (unsigned long long)m_meshHits, (unsigned long long)m_meshPromoted,
                         (unsigned long long)m_meshTransientFirstSeen, (unsigned long long)m_meshWorldMiss,
                         (unsigned long long)m_meshLitMiss, (unsigned long long)m_meshEvicts, m_meshLru.size());
            const auto &sc = ps2_upload_cache::senderCache();
            std::fprintf(stderr, "[upload] cache: deferPinned %llu deferCopied %llu | img hit %llu miss %llu fb %llu | pkt hit %llu miss %llu fb %llu | nat hit %llu miss %llu skip %llu\n",
                         (unsigned long long)m_deferPinned, (unsigned long long)m_deferCopied,
                         (unsigned long long)sc.statImgHit, (unsigned long long)sc.statImgMiss, (unsigned long long)sc.statImgFallback,
                         (unsigned long long)sc.statPktHit, (unsigned long long)sc.statPktMiss, (unsigned long long)sc.statGifFallback,
                         (unsigned long long)sc.statNatHit, (unsigned long long)sc.statNatMiss, (unsigned long long)sc.statNatSkip);
            m_deferPinned = m_deferCopied = 0;
            m_clutSkipRepeat = 0;
            m_meshHits = m_meshPromoted = m_meshTransientFirstSeen = m_meshWorldMiss = m_meshLitMiss = m_meshEvicts = 0;
            m_bindMemoHits = m_bindMemoMisses = 0;
            m_texNamed = m_texUnnamed = 0;
            m_bindCalls = m_bindRepeats = m_bindLookups = m_bindLookupHits = 0;
            m_clutFromUpload = m_decodeFromUpload = m_decodeCrossFormat = m_decodeFromVram = m_decodeFast = 0;
            m_lazyDeferred = m_lazyWritten = m_lazyDropped = 0;
            for (uint64_t &w : m_lazyWhy)
                w = 0;
        }

        // ---- frame hand-over (game thread) -------------------------------------------------------------------
        // [gta-recomp] gsHwSetTextureReplacements: the old pack's textures go - TexDeletes in this frame's commands, after
        // the draws already recorded with them -, its lookups and the bind memos start again, and the new pack (or none)
        // takes over: the game's textures, or the new pack's, come back as they are bound.
        void switchTexturePack(uint64_t generation)
        {
            std::shared_ptr<render::TextureReplacements> pack;
            {
                std::lock_guard<std::mutex> lock(g_packMutex);
                pack = g_pack;
            }
            m_packGeneration = generation;
            Frame &f = *m_frame;
            size_t dropped = 0;
            for (auto it = m_texLru.begin(); it != m_texLru.end();)
            {
                if (!render::TextureReplacements::isKey(it->first))
                {
                    ++it;
                    continue;
                }
                f.cmds.push_back({CmdType::TexDelete, static_cast<uint32_t>(f.texDeletes.size())});
                f.texDeletes.push_back(it->first);
                it = m_texLru.erase(it);
                ++dropped;
            }
            {
                std::lock_guard<std::mutex> lock(g_rasterTexturesMutex);
                for (auto it = g_rasterTextures.begin(); it != g_rasterTextures.end();)
                    it = render::TextureReplacements::isKey(it->second) ? g_rasterTextures.erase(it) : std::next(it);
            }
            m_replacementAliases.clear();
            m_replacementSizes.clear();
            m_replacementStochastic.clear();
            m_pendingReplacementStochastic.clear();
            m_replacementBytes = 0;
            ++m_texStateVersion;
            ++m_texEvictions;
            m_bindCacheValid = false;
            m_replacements = pack ? std::move(pack)
                                  : std::make_shared<render::TextureReplacements>(std::vector<render::TextureReplacements::Source>{});
            m_replacements->setBlockCompression(m_blockCompression);
            m_replacements->setVideoMemory(m_videoMemory);
            std::fprintf(stderr, "[textures] pack switched: %zu replacement textures dropped\n", dropped);
        }

        void endFrame(const uint64_t (&privRegs)[15]) override
        {
            finishNativeGroup(); // [gta-recomp] the last native group's mesh (nativeMerge)
            if (const uint64_t generation = g_packGeneration.load(std::memory_order_acquire); generation != m_packGeneration)
                switchTexturePack(generation); // [gta-recomp]
            // [gta-recomp] Publish images in command order. Current draws still name their originals; future binds
            // use the shared replacement key. Invalidate both texture-bind memo paths when images become ready.
            auto ready = m_replacements->takeReady();
            if (!ready.empty())
            {
                for (auto &image : ready)
                {
                    const uint64_t key = render::TextureReplacements::key(image->id);
                    TexCreate t;
                    t.key = key; t.w = image->width; t.h = image->height;
                    static const bool earlyPng = [] {
                        const char *e = std::getenv("PS2X_HW_EARLY_PNG");
                        return !(e && *e == '0');
                    }();
                    if (!image->dds() && !image->pixels.empty())
                    {
                        if (!(earlyPng && earlyStochasticEnabled() && makeReplacementEarly(t, image, true)))
                        {
                            t.minAlpha = computeMinAlpha(image->pixels);
                            t.stochastic = isStochasticSurface(image->pixels, t.w, t.h);
                            if (earlyPng)
                                makeReplacementEarly(t, image, false);
                        }
                    }
                    else
                    {
                        if (auto sit = m_replacementStochastic.find(image->id); sit != m_replacementStochastic.end())
                            t.stochastic = sit->second;
                        else if (auto pit = m_pendingReplacementStochastic.find(image->id); pit != m_pendingReplacementStochastic.end())
                        {
                            pit->second->done.wait(false);
                            t.stochastic = pit->second->stochastic;
                            m_replacementStochastic[image->id] = t.stochastic;
                            m_pendingReplacementStochastic.erase(pit);
                        }
                        if (image->dds() || earlyPng)
                            makeReplacementEarly(t, image, false);
                    }
                    const size_t bytes = image->gpuBytes(m_anisotropy != 0); // [gta-recomp] a DDS's own size (block-compressed)
                    t.replacement = std::move(image);
                    m_frame->cmds.push_back({CmdType::TexCreate, uint32_t(m_frame->textures.size())});
                    m_frame->textures.push_back(std::move(t));
                    m_texLru[key] = m_frameIndex;
                    m_replacementBytes += bytes;
                    m_replacementSizes[key] = bytes;
                }
                ++m_texStateVersion; ++m_texEvictions;
                m_bindCacheValid = false;
            }
            if (m_replacementBytes > m_replacements->budget()) evictReplacements(); // [gta-recomp] over the packs' budget: their oldest only
            Frame &f = *m_frame;
            std::memcpy(f.privRegs, privRegs, sizeof(f.privRegs));
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_frameIndex >= 100u && m_frameIndex < 130u)
                std::fprintf(stderr, "[gs-hw] vblank %llu: draws=%zu dispfb1=%llx dispfb2=%llx last draw fbp=%u\n",
                             static_cast<unsigned long long>(m_frameIndex), f.draws.size(), static_cast<unsigned long long>(privRegs[7]),
                             static_cast<unsigned long long>(privRegs[9]), f.draws.empty() ? 9999u : f.draws.back().s.fbp);
            if (debug && m_frameIndex >= 100u && m_frameIndex < 104u)
                for (const DrawCmd &dc : f.draws)
                    std::fprintf(stderr, "[gs-hw]   draw fbp=%u fbw=%u psm=%u zbp=%u zte=%u n=%u mode=%u tme=%u rt=%u(%u @%u,%u) tex=%llx %ux%u tfx=%u abe=%u fbmsk=%x sc=%u,%u-%u,%u\n",
                                 dc.s.fbp, dc.s.fbw, dc.s.fpsm, dc.s.zbp, dc.s.zte, dc.count, dc.s.mode, dc.s.tme, dc.s.texIsRt,
                                 dc.s.rtFbp, dc.s.rtOx, dc.s.rtOy, static_cast<unsigned long long>(dc.s.texKey), dc.s.tw, dc.s.th,
                                 dc.s.tfx, dc.s.abe, dc.s.fbmsk, dc.s.scx0, dc.s.scy0, dc.s.scx1, dc.s.scy1);
            // Which buffer is displayed: circuit 1 if enabled, else 2.
            const uint64_t pmode = privRegs[0];
            const bool use1 = (pmode & 1u) != 0u || (pmode & 2u) == 0u;
            const uint64_t dispfb = use1 ? privRegs[7] : privRegs[9];
            const uint64_t display = use1 ? privRegs[8] : privRegs[10];
            const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
            const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
            const uint32_t psm = static_cast<uint32_t>((dispfb >> 15) & 0x1Fu);
            const uint32_t dbx = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
            const uint32_t dby = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
            const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0xFu) + 1u;
            const uint32_t magv = static_cast<uint32_t>((display >> 27) & 0x3u) + 1u;
            uint32_t w = (static_cast<uint32_t>((display >> 32) & 0xFFFu) + 1u) / magh;
            uint32_t h = (static_cast<uint32_t>((display >> 44) & 0x7FFu) + 1u) / magv;
            w = std::clamp<uint32_t>(w, 1u, 1024u);
            h = std::clamp<uint32_t>(h, 1u, 1024u);
            f.displayFbp = fbp;
            f.displayX = dbx;
            f.displayY = dby;
            f.displayW = w;
            f.displayH = h;
            f.displayFromRt = m_rts.count(fbp) != 0;
            if (!f.displayFromRt && display != 0u && fbw != 0u)
            {
                // Not drawn by the GPU this session: show what CPU VRAM holds (uploaded images).
                f.cpuDisplayW = w;
                f.cpuDisplayH = h;
                f.cpuDisplay.resize(static_cast<size_t>(w) * h);
                for (uint32_t y = 0; y < h; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                    {
                        uint32_t v = m_cpu.ReadVram(psm, fbp * 32u, fbw, dbx + x, dby + y);
                        if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
                            v = ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19);
                        f.cpuDisplay[static_cast<size_t>(y) * w + x] = v | 0xFF000000u;
                    }
            }
            ps2perf::add(ps2perf::Counter::Draws, f.draws.size() + f.nativeDraws.size()); // [gta-recomp] once per frame
            ps2perf::add(ps2perf::Counter::Vertices, f.vertices.size() + f.nativeVertices);
            ps2perf::add(ps2perf::Counter::TexUploads, f.textures.size());
            ++m_frameIndex;
            shrinkTargets(); // [gta-recomp]
            {
                m_frame->builtNs = steadyNs(); // [gta-recomp] the motion blur's frame history (blurHistoryPick)
                noteFrameBuild(m_frame->inputNs, m_frame->builtNs); // [gta-recomp] input -> ready (gsHwFrameBuildNs), before any queue wait
                std::unique_lock<std::mutex> lock(m_queueMutex);
                // Don't let the game run more than a few frames ahead of the main thread.
                const size_t depth = frameQueueDepth(); // [gta-recomp] gsHwSetShowEveryFrame
                ps2x::waitFor(m_queueCv, lock, std::chrono::milliseconds(100), [&] { return m_queue.size() < depth; });
                m_frame->inputNs = PSPadBackend::lastInputNs();
                m_frame->queuedNs = steadyNs();
                m_queue.push_back(std::move(m_frame));
                ps2SetFramesQueued(static_cast<uint32_t>(m_queue.size()));
            }
            m_queueCv.notify_all();
            m_frame = takeFreeFrame();
        }

        // [gta-recomp] Frames are recycled with their vectors' capacity: building each from empty vectors cost
        // reallocation copies on the game thread and page frees on the main thread (~10% of a busy frame).
        std::unique_ptr<Frame> takeFreeFrame()
        {
            std::unique_ptr<Frame> frame;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (!m_freeFrames.empty())
                {
                    frame = std::move(m_freeFrames.back());
                    m_freeFrames.pop_back();
                }
            }
            if (!frame)
                return std::make_unique<Frame>();
            Frame &f = *frame;
            f.cmds.clear();
            f.vertices.clear();
            f.draws.clear();
            f.textures.clear(); // owns pixel vectors; their memory goes with them
            f.texDeletes.clear();
            f.rtUploads.clear();
            f.rtDrops.clear();
            f.clears.clear();
            f.depthFills.clear();
            f.meshes.clear();
            f.meshDeletes.clear();
            f.nativeDraws.clear();
            f.nativeBytes.clear();
            f.nativeInstances.clear();
            f.nativeVertices = 0;
            f.had3d = false;
            f.wide3d = -1;
            f.shown = -1;
            f.menu = false;
            std::memset(f.privRegs, 0, sizeof(f.privRegs));
            f.cpuDisplay.clear();
            f.cpuDisplayW = f.cpuDisplayH = 0;
            f.displayFromRt = false;
            f.displayFbp = f.displayX = f.displayY = f.displayW = f.displayH = 0;
            return frame;
        }

        // [gta-recomp] packet-level HLE: a draw the GPU transforms (see GSNativeDraw)
        bool AcceptsNative(const GSNativeDraw &draw) const override
        {
            const bool validKind = (draw.kind == GSNativeDraw::VcsWorld || draw.kind == GSNativeDraw::VcsLit ||
                                    draw.kind == GSNativeDraw::VcsSkinned);
            const bool validInst =
                (draw.kind == GSNativeDraw::VcsSkinned)
                    ? (draw.instanceCount > 0u && draw.instanceCount <= GSNativeDraw::kMaxSkinBones)
                    : (!draw.instanceCount || (draw.kind == GSNativeDraw::VcsLit && draw.instanceCount <= GSNativeDraw::kMaxInstances));
            return validKind && draw.drawCount && draw.vertexCount && draw.constantCount <= 124u && validInst;
        }

        bool HasCachedMesh(uint64_t meshKey) const override
        {
            return lazyMeshOpt() && m_meshLru.find(meshKey) != m_meshLru.end() && !isMergeParticipant(meshKey);
        }

        bool SubmitNative(const GSDrawState &state, const GSNativeDraw &draw) override
        {
            if (!AcceptsNative(draw)) // (the only refusal: the GS stage relies on it)
                return false;
            GSPrimitiveBatch batch{};
            batch.state = state;
            HwState s{};
            if (!buildState(batch, s))
                return true; // ZTST NEVER: nothing drawn
            s.mode = (draw.kind == GSNativeDraw::VcsSkinned) ? 6
                   : (draw.kind == GSNativeDraw::VcsLit)     ? (draw.instanceCount ? 5 : 4)
                                                             : 3; // native strip kinds (pipeline / merge key only)
            if (s.zte && s.ztst != 1u && s.zbp != s.fbp)
            {
                DepthInfo &di = ensureDepthBuffer(s.zbp);
                di.zpsm = s.zpsm;
                di.fbw = s.fbw;
                di.height = std::max<uint32_t>(di.height, std::min<uint32_t>(s.scy1 + 1u, 1024u));
            }
            HwVertex extent{};
            extent.y = static_cast<float>(s.scy1); // the scissor bounds what the draw can touch
            noteTarget(s.fbp, s.fbw, s.fpsm, &extent, 1, s.scy1);
            Frame &f = *m_frame;
            NativeDrawCmd nd;
            nd.s = s;
            nd.meshKey = draw.meshKey;
            nd.kind = draw.kind;
            nd.drawCount = draw.drawCount;
            nd.transient = draw.transient;
            nd.constantCount = static_cast<uint8_t>(draw.constantCount);
            nd.transientOffset = 0;
            nd.instanceFirst = 0;
            nd.instanceCount = 0;
            std::memcpy(nd.constants, draw.constants, sizeof(float) * draw.constantCount);
            if (draw.instanceCount && draw.instances) // [gta-recomp] the instances' or skin bones' rows
            {
                nd.instanceFirst = static_cast<uint32_t>(f.nativeInstances.size());
                nd.instanceCount = draw.instanceCount;
                const size_t strideFloats =
                    (draw.kind == GSNativeDraw::VcsSkinned) ? 16u : GSNativeDraw::kInstanceFloats;
                f.nativeInstances.insert(f.nativeInstances.end(), draw.instances,
                                         draw.instances + size_t(draw.instanceCount) * strideFloats);
            }
            const float zs = (s.zpsm == GS_PSM_Z32) ? (1.0f / 4294967296.0f)
                           : (s.zpsm == GS_PSM_Z16 || s.zpsm == GS_PSM_Z16S) ? (1.0f / 65536.0f)
                                                                             : (1.0f / 16777216.0f);
            nd.constants[124] = state.context.xyoffset.ofx / 16.0f;
            nd.constants[125] = state.context.xyoffset.ofy / 16.0f;
            nd.constants[126] = zs;
            nd.constants[127] = 0.0f;
            f.nativeVertices += draw.drawCount;
            f.had3d = true;
            ps2hle::g_gsVerticesRecorded += draw.drawCount;
            if (!draw.vertices && !draw.transient)
            {
                auto lru = lazyMeshOpt() ? m_meshLru.find(draw.meshKey) : m_meshLru.end();
                if (lru == m_meshLru.end())
                    return false;
                finishNativeGroup();
                ++m_meshHits;
                lru->second.frame = m_frameIndex;
                f.cmds.push_back({CmdType::NativeDraw, static_cast<uint32_t>(f.nativeDraws.size())});
                f.nativeDraws.push_back(nd);
                m_group.frame = nullptr;
                return true;
            }
            if (!draw.vertices)
                return false;
            if (extendNativeGroup(f, nd, draw))
                return true;
            finishNativeGroup();
            // a new group: the draw as it is; while nothing else is recorded after it, the next draws of the same state
            // and constants join it (extendNativeGroup)
            NativeGroup &g = m_group;
            g.frame = &f;
            g.members = 1;
            g.key = draw.meshKey;
            g.stride = draw.vertexStride;
            g.kind = draw.kind;
            g.mesh = UINT32_MAX;
            if (draw.transient)
            {
                nd.transientOffset = static_cast<uint32_t>(f.nativeBytes.size());
                const auto *bytes = static_cast<const uint8_t *>(draw.vertices);
                f.nativeBytes.insert(f.nativeBytes.end(), bytes, bytes + size_t(draw.vertexStride) * draw.vertexCount);
            }
            else if (nativeMerge() && !draw.instanceCount)
            {
                const uint32_t nslot = ps2_upload_cache::t_activeNativeSlot;
                if (nslot != UINT32_MAX)
                {
                    g.deferred = true;
                    g.parts.clear();
                    g.parts.push_back({static_cast<const uint8_t *>(draw.vertices), draw.vertexCount, draw.drawCount, nslot});
                    g.bytes.clear();
                }
                else
                {
                    g.deferred = false;
                    // the mesh is made (or found cached) when the group is finished: its creation goes here, ahead of the draw
                    g.mesh = static_cast<uint32_t>(f.meshes.size());
                    f.cmds.push_back({CmdType::MeshCreate, g.mesh});
                    f.meshes.emplace_back();
                    const auto *bytes = static_cast<const uint8_t *>(draw.vertices);
                    g.bytes.assign(bytes, bytes + size_t(draw.vertexStride) * draw.vertexCount);
                }
            }
            else
                useMesh(f, draw.meshKey, draw.vertexStride, draw.kind, static_cast<const uint8_t *>(draw.vertices),
                        draw.vertexCount, UINT32_MAX, &nd);
            g.cmd = static_cast<uint32_t>(f.cmds.size());
            f.cmds.push_back({CmdType::NativeDraw, static_cast<uint32_t>(f.nativeDraws.size())});
            f.nativeDraws.push_back(nd);
            return true;
        }

        // [gta-recomp] Native draws merged (PERFORMANCE.md 32): consecutive native draws with the same state, kind and
        // constants - the VU1 batches of one mesh of one model, half of all native draws - become one draw, their strips
        // joined by two repeated vertices (degenerate triangles: the rasteriser does not cull, nothing is drawn by them).
        // Each draw went through the whole draw path and a driver call (on AMD's D3D11 driver ~40% of the main thread
        // with VC car mods). The joined mesh is cached by its parts' keys. PS2X_HW_NATIVE_MERGE=0: one draw per batch.
        static bool nativeMerge()
        {
            static const bool on = !(std::getenv("PS2X_HW_NATIVE_MERGE") && *std::getenv("PS2X_HW_NATIVE_MERGE") == '0');
            return on;
        }

        struct NativeGroupPart
        {
            const uint8_t *ptr = nullptr;
            uint32_t vertexCount = 0;
            uint32_t drawCount = 0;
            uint32_t slot = UINT32_MAX;
        };
        struct NativeGroup
        {
            Frame *frame = nullptr;
            uint32_t cmd = 0;             // the group's NativeDraw in frame->cmds
            uint32_t mesh = UINT32_MAX;   // its MeshCreate in frame->meshes (cached meshes: filled when finished)
            uint32_t members = 0, stride = 0, kind = 0;
            uint64_t key = 0;             // one member: its mesh key; more: theirs mixed
            bool deferred = false;        // [gta-recomp] vertices stay in NativeSlot until cache miss in finishNativeGroup
            std::vector<NativeGroupPart> parts;
            std::vector<uint8_t> bytes;   // cached meshes: the vertices (one member: all; more: the drawn strips joined)
        } m_group;

        void materializeGroupParts(NativeGroup &g)
        {
            if (!g.deferred)
                return;
            g.deferred = false;
            const size_t stride = g.stride;
            g.bytes.clear();
            if (g.parts.size() == 1u)
            {
                const auto &p0 = g.parts[0];
                g.bytes.assign(p0.ptr, p0.ptr + size_t(p0.vertexCount) * stride);
            }
            else if (!g.parts.empty())
            {
                size_t totalVerts = 0;
                for (size_t i = 0; i < g.parts.size(); ++i)
                    totalVerts += g.parts[i].drawCount + (i + 1u < g.parts.size() ? 2u : 0u);
                g.bytes.resize(totalVerts * stride);
                uint8_t *dst = g.bytes.data();
                for (size_t i = 0; i < g.parts.size(); ++i)
                {
                    const auto &part = g.parts[i];
                    const size_t partBytes = size_t(part.drawCount) * stride;
                    std::memcpy(dst, part.ptr, partBytes);
                    dst += partBytes;
                    if (i + 1u < g.parts.size())
                    {
                        const auto &next = g.parts[i + 1u];
                        std::memcpy(dst, part.ptr + size_t(part.drawCount - 1u) * stride, stride);
                        std::memcpy(dst + stride, next.ptr, stride);
                        dst += 2u * stride;
                    }
                }
            }
            g.parts.clear();
        }

        static void onEvictPinnedNativeSlot(void *ctx, uint32_t slotIdx)
        {
            auto *self = static_cast<HwBackend *>(ctx);
            NativeGroup &g = self->m_group;
            if (!g.frame || !g.deferred)
                return;
            for (const auto &p : g.parts)
            {
                if (p.slot == slotIdx)
                {
                    self->materializeGroupParts(g);
                    if (g.frame)
                    {
                        g.mesh = static_cast<uint32_t>(g.frame->meshes.size());
                        g.frame->cmds.insert(g.frame->cmds.begin() + g.cmd, {CmdType::MeshCreate, g.mesh});
                        g.frame->meshes.emplace_back();
                        ++g.cmd;
                    }
                    return;
                }
            }
        }

        bool tryFirstSeenTransient(Frame &f, NativeDrawCmd &nd, uint64_t key, const uint8_t *bytes, size_t byteSize)
        {
            if (!meshPromoteOpt() || !byteSize)
                return false;
            const uint64_t tag = key ? key : 0x9E3779B97F4A7C15ull;
            const size_t slot = (tag ^ (tag >> 17)) & (kMeshSeenSize - 1u);
            if (m_meshSeen[slot] == tag)
                return false; // seen before: promote to a persistent static mesh
            m_meshSeen[slot] = tag;
            ++m_meshTransientFirstSeen;
            ++(nd.kind == GSNativeDraw::VcsWorld ? m_meshWorldMiss : m_meshLitMiss);
            nd.transient = true;
            nd.transientOffset = static_cast<uint32_t>(f.nativeBytes.size());
            f.nativeBytes.insert(f.nativeBytes.end(), bytes, bytes + byteSize);
            return true;
        }

        // a mesh used by a draw: cached, or created ahead of it
        void useMesh(Frame &f, uint64_t key, uint32_t stride, uint32_t kind, const uint8_t *bytes, uint32_t count,
                     uint32_t slot = UINT32_MAX, NativeDrawCmd *nd = nullptr, std::vector<uint8_t> *moveBytes = nullptr)
        {
            auto lru = m_meshLru.find(key);
            if (lru != m_meshLru.end())
            {
                ++m_meshHits;
                lru->second.frame = m_frameIndex;
                return;
            }
            if (nd && tryFirstSeenTransient(f, *nd, key, bytes, size_t(stride) * count))
                return;
            MeshCreate mc;
            mc.key = key;
            mc.stride = stride;
            mc.count = count;
            mc.kind = kind;
            if (moveBytes)
                mc.bytes = std::move(*moveBytes);
            else
                mc.bytes.assign(bytes, bytes + size_t(stride) * count);
            if (stride == 32u && mc.bytes.size() >= 32u)
            {
                uint8_t minA = 255u;
                for (size_t i = 27u; i < mc.bytes.size(); i += 32u)
                    minA = std::min(minA, mc.bytes[i]);
                mc.minVertAlpha = static_cast<int16_t>(minA);
            }
            if (slot == UINT32_MAX)
            {
                f.cmds.push_back({CmdType::MeshCreate, static_cast<uint32_t>(f.meshes.size())});
                f.meshes.push_back(std::move(mc));
            }
            else
                f.meshes[slot] = std::move(mc);
            ++m_meshPromoted;
            const uint32_t worldVerts = (kind == GSNativeDraw::VcsWorld && stride == 32u) ? count : 0u;
            m_worldArenaVerts += worldVerts;
            m_meshLru[key] = {m_frameIndex, worldVerts};
            static const bool arenaTrim = !(std::getenv("PS2X_HW_ARENA_TRIM") && *std::getenv("PS2X_HW_ARENA_TRIM") == '0');
            if (m_meshLru.size() > maxMeshes())
                evictMeshes(false);
            else if (arenaTrim && m_worldArenaVerts * 100ull >= uint64_t(RhiExecutor::kMaxWorldVbVerts) * 85u)
                evictMeshes(true);
        }

        bool extendNativeGroup(Frame &f, const NativeDrawCmd &nd, const GSNativeDraw &draw)
        {
            NativeGroup &g = m_group;
            if (!nativeMerge() || g.frame != &f || g.cmd + 1u != f.cmds.size() || f.cmds.back().type != CmdType::NativeDraw ||
                g.stride != draw.vertexStride || !draw.drawCount || draw.vertexStride > 64u || draw.instanceCount)
                return false;
            NativeDrawCmd &p = f.nativeDraws[f.cmds.back().index];
            if (p.kind != nd.kind || p.transient != nd.transient || p.instanceCount ||
                p.constantCount != nd.constantCount || std::memcmp(&p.s, &nd.s, sizeof(HwState)) != 0 ||
                p.constants[124] != nd.constants[124] || p.constants[125] != nd.constants[125] || p.constants[126] != nd.constants[126] ||
                std::memcmp(p.constants, nd.constants, size_t(p.constantCount) * sizeof(float)) != 0 || !p.drawCount)
                return false;
            const size_t stride = g.stride;
            if (g.deferred)
            {
                const uint32_t nslot = ps2_upload_cache::t_activeNativeSlot;
                if (nslot != UINT32_MAX)
                {
                    g.parts.push_back({static_cast<const uint8_t *>(draw.vertices), draw.vertexCount, draw.drawCount, nslot});
                    if (g.members == 1u)
                    {
                        noteMergeParticipant(g.key);
                        g.key = mixMeshKey(0x4E4D45524745ull, g.key, p.drawCount);
                    }
                    noteMergeParticipant(draw.meshKey);
                    g.key = mixMeshKey(g.key, draw.meshKey, draw.drawCount);
                    ++g.members;
                    p.drawCount += 2u + draw.drawCount;
                    return true;
                }
                materializeGroupParts(g);
                g.mesh = static_cast<uint32_t>(f.meshes.size());
                f.cmds.insert(f.cmds.begin() + g.cmd, {CmdType::MeshCreate, g.mesh});
                f.meshes.emplace_back();
                ++g.cmd;
            }
            std::vector<uint8_t> &out = draw.transient ? f.nativeBytes : g.bytes;
            const size_t start = draw.transient ? p.transientOffset : 0u;
            out.resize(start + size_t(p.drawCount) * stride); // the strip drawn so far (a single member: all its vertices)
            const auto *bytes = static_cast<const uint8_t *>(draw.vertices);
            uint8_t lastVertex[64];
            std::memcpy(lastVertex, out.data() + out.size() - stride, stride); // (out may move as it grows)
            out.insert(out.end(), lastVertex, lastVertex + stride);
            out.insert(out.end(), bytes, bytes + stride);
            out.insert(out.end(), bytes, bytes + size_t(draw.drawCount) * stride);
            if (g.members == 1u)
            {
                noteMergeParticipant(g.key);
                g.key = mixMeshKey(0x4E4D45524745ull, g.key, p.drawCount);
            }
            noteMergeParticipant(draw.meshKey);
            g.key = mixMeshKey(g.key, draw.meshKey, draw.drawCount);
            ++g.members;
            p.drawCount += 2u + draw.drawCount;
            return true;
        }

        static uint64_t mixMeshKey(uint64_t a, uint64_t b, uint32_t n)
        {
            uint64_t x = a ^ (b + 0x9E3779B97F4A7C15ull + (a << 6) + (a >> 2)) ^ (uint64_t(n) << 32);
            x ^= x >> 31;
            x *= 0xBF58476D1CE4E5B9ull;
            return x ^ (x >> 29);
        }

        // the open group's mesh: cached, or its creation filled in ahead of its draw
        void finishNativeGroup()
        {
            NativeGroup &g = m_group;
            if (!g.frame || g.frame != m_frame.get())
            {
                g.frame = nullptr;
                return;
            }
            Frame &f = *g.frame;
            if (g.deferred)
            {
                NativeDrawCmd &d = f.nativeDraws[f.cmds[g.cmd].index];
                d.meshKey = g.key;
                static const bool pruneMerge = !(std::getenv("PS2X_HW_MERGE_PRUNE") && *std::getenv("PS2X_HW_MERGE_PRUNE") == '0');
                auto lru = pruneMerge ? m_meshLru.find(g.key) : m_meshLru.end();
                if (pruneMerge && lru != m_meshLru.end())
                {
                    ++m_meshHits;
                    lru->second.frame = m_frameIndex;
                    g.deferred = false;
                    g.parts.clear();
                    g.frame = nullptr;
                    return;
                }
                materializeGroupParts(g);
                if (!tryFirstSeenTransient(f, d, g.key, g.bytes.data(), g.bytes.size()))
                {
                    const uint32_t slot = static_cast<uint32_t>(f.meshes.size());
                    if (g.cmd + 1u == f.cmds.size())
                    {
                        f.cmds.push_back(f.cmds[g.cmd]);
                        f.cmds[g.cmd] = {CmdType::MeshCreate, slot};
                    }
                    else
                        f.cmds.insert(f.cmds.begin() + g.cmd, {CmdType::MeshCreate, slot});
                    f.meshes.emplace_back();
                    useMesh(f, g.key, g.stride, g.kind, g.bytes.data(), static_cast<uint32_t>(g.bytes.size() / g.stride), slot,
                            nullptr, &g.bytes);
                }
            }
            else if (g.mesh != UINT32_MAX)
            {
                NativeDrawCmd &d = f.nativeDraws[f.cmds[g.cmd].index];
                d.meshKey = g.key;
                static const bool pruneMerge = !(std::getenv("PS2X_HW_MERGE_PRUNE") && *std::getenv("PS2X_HW_MERGE_PRUNE") == '0');
                auto lru = pruneMerge ? m_meshLru.find(g.key) : m_meshLru.end();
                bool needMesh = true;
                if (pruneMerge && lru != m_meshLru.end())
                {
                    ++m_meshHits;
                    lru->second.frame = m_frameIndex;
                    needMesh = false;
                }
                else if (tryFirstSeenTransient(f, d, g.key, g.bytes.data(), g.bytes.size()))
                {
                    needMesh = false;
                }
                if (!needMesh)
                {
                    if (g.mesh + 1u == f.meshes.size() && g.cmd >= 1u && g.cmd + 1u == f.cmds.size() &&
                        f.cmds[g.cmd - 1u].type == CmdType::MeshCreate && f.cmds[g.cmd - 1u].index == g.mesh)
                    {
                        f.cmds[g.cmd - 1u] = f.cmds[g.cmd];
                        f.cmds.pop_back();
                        f.meshes.pop_back();
                    }
                }
                else
                {
                    useMesh(f, g.key, g.stride, g.kind, g.bytes.data(), static_cast<uint32_t>(g.bytes.size() / g.stride),
                            g.mesh, nullptr, &g.bytes);
                }
            }
            g.frame = nullptr;
        }

        void evictMeshes(bool gradualWorldTrim = false)
        {
            std::vector<std::pair<uint64_t, MeshLruEntry>> byAge;
            if (gradualWorldTrim)
            {
                byAge.reserve(m_meshLru.size());
                for (const auto &kv : m_meshLru)
                {
                    if (kv.second.worldVerts > 0u && kv.second.frame + 300u < m_frameIndex)
                        byAge.push_back(kv);
                }
                if (byAge.empty())
                    return;
            }
            else
            {
                ++m_meshEvicts;
                byAge.assign(m_meshLru.begin(), m_meshLru.end());
            }
            const size_t evictCount = gradualWorldTrim ? std::min<size_t>(32u, byAge.size()) : (byAge.size() / 4);
            if (evictCount > 0u && evictCount < byAge.size())
                std::nth_element(byAge.begin(), byAge.begin() + static_cast<ptrdiff_t>(evictCount), byAge.end(),
                                 [](const auto &a, const auto &b) { return a.second.frame < b.second.frame; });
            Frame &f = *m_frame;
            for (size_t i = 0; i < evictCount; ++i)
            {
                if (byAge[i].second.frame == m_frameIndex)
                    continue;
                const uint64_t key = byAge[i].first;
                if (m_worldArenaVerts >= byAge[i].second.worldVerts)
                    m_worldArenaVerts -= byAge[i].second.worldVerts;
                else
                    m_worldArenaVerts = 0u;
                f.cmds.push_back({CmdType::MeshDelete, static_cast<uint32_t>(f.meshDeletes.size())});
                f.meshDeletes.push_back(key);
                m_meshLru.erase(key);
                const uint64_t tag = key ? key : 0x9E3779B97F4A7C15ull;
                const size_t slot = (tag ^ (tag >> 17)) & (kMeshSeenSize - 1u);
                if (m_meshSeen[slot] == tag)
                    m_meshSeen[slot] = 0ull;
            }
        }

        GSHwPresenter &presenter() override { return *this; }

        // [gta-recomp] Helper thread count for early texture decoding & mip creation:
        // 1) PS2X_HW_TEXTURE_HELPERS=N (exact number: 0 = disabled, >0 = N threads)
        // 2) PS2X_HW_EARLY_TEXTURES: 0 off, 1 on; unset: on for D3D11/D3D12, and Vulkan when >= 6 HW threads (excludes 2-core HT)
        // 3) Auto-scaling: according to machine cores (hardware_concurrency), leaving cores for game & render threads.
        static uint32_t computeTextureHelpers(rhi::Backend backend)
        {
            if (const char *th = std::getenv("PS2X_HW_TEXTURE_HELPERS"))
            {
                int n = std::atoi(th);
                return n > 0 ? static_cast<uint32_t>(std::clamp(n, 1, 32)) : 0u;
            }
            static const int early = [] {
                const char *e = std::getenv("PS2X_HW_EARLY_TEXTURES");
                return e && *e ? (*e == '0' ? 0 : 1) : -1;
            }();
            const unsigned int hw = std::thread::hardware_concurrency();
            const bool earlyOn = early == 1 || (early < 0 && (backend == rhi::Backend::D3D11 || backend == rhi::Backend::D3D12 ||
                                                              (backend == rhi::Backend::Vulkan && hw >= 6u)));
            if (!earlyOn)
                return 0u;
            if (hw <= 2)
                return 1u;
            if (hw <= 4)
                return 2u;
            return std::clamp<uint32_t>(hw / 2, 2u, 8u);
        }

        // ---- GSHwPresenter (main thread) ---------------------------------------------------------------------
        bool executeAndGetDisplay(rhi::Device &device, rhi::Texture *&texture, uint32_t &width, uint32_t &height) override
        {
            if (!m_rhi)
            {
                m_rhi = std::make_unique<RhiExecutor>(device, m_scale, m_msaa, m_anisotropy);
                std::fprintf(stderr, m_rhi->ready() ? "[gs-hw] renderer ready (%s), scale %ux\n" : "[gs-hw] renderer failed (%s)\n",
                             device.adapterName().c_str(), m_scale);
            }
            if (!m_rhi->ready())
                return false;
            m_blockCompression = device.blockCompression(); // [gta-recomp] texture packs' block-compressed DDS
            m_replacements->setBlockCompression(m_blockCompression);
            m_videoMemory = device.videoMemory(); // [gta-recomp] the packs' cache sized by the card's memory
            m_replacements->setVideoMemory(m_videoMemory);
            // [gta-recomp] Texture helper threads: PS2X_HW_TEXTURE_HELPERS=N or PS2X_HW_EARLY_TEXTURES
            // Unset: auto-scaled to machine hardware concurrency (half of CPU cores, clamped to 2..8 on D3D11/D3D12)
            static const uint32_t helperCount = computeTextureHelpers(device.backend());
            m_helperThreads = helperCount;
            if (helperCount > 0 && !m_earlyDevice.load(std::memory_order_relaxed) && device.freeThreadedCreation())
            {
                m_earlyDevice.store(&device, std::memory_order_release);
                static bool logged = false;
                if (!logged)
                {
                    logged = true;
                    std::fprintf(stderr, "[gs-hw] early texture helpers: %u threads (hardware concurrency: %u)\n",
                                 helperCount, std::thread::hardware_concurrency());
                }
            }
            // [gta-recomp] the picture's targets follow the window (gsHwSetFrameSize); FSR 3.1 / 4.1's quality modes are
            // fractions of it too, so they do whatever the internal resolution is
            if (m_nativeFrame || gsHwTemporalUpscaler())
            {
                // PS2X_HW_FRAME=WxH (testing): a full-screen window's frame size whatever the window
                static const std::pair<uint32_t, uint32_t> forced = [] {
                    unsigned fw = 0, fh = 0;
                    if (const char *e = std::getenv("PS2X_HW_FRAME"))
                        if (std::sscanf(e, "%ux%u", &fw, &fh) != 2)
                            fw = fh = 0;
                    return std::pair<uint32_t, uint32_t>(fw, fh);
                }();
                if (forced.first)
                    m_rhi->setFrameSize(forced.first, forced.second);
                else
                    m_rhi->setFrameSize(g_frameW.load(std::memory_order_relaxed), g_frameH.load(std::memory_order_relaxed));
            }
            else
            {
                // [gta-recomp] an integer scale in widescreen: the picture's targets as many times wider as the view is
                // (gsHwSetAspectWidening), so the wider picture has the 4:3 picture's pixels per degree across instead
                // of 640 x scale stretched (2.67 times softer across than down at 32:9); at most 8192 wide.
                // PS2X_HW_WIDE_SCALE=0: every target at the plain integer scale (before 2026-10-27)
                static const bool wide = [] {
                    const char *e = std::getenv("PS2X_HW_WIDE_SCALE");
                    return !(e && e[0] == '0');
                }();
                const float r = g_aspectWidening.load(std::memory_order_relaxed);
                if (wide && r > 1.0001f)
                    m_rhi->setFrameSize(std::min<uint32_t>(8192u, static_cast<uint32_t>(std::lround(640.0 * m_scale * r))), 448u * m_scale);
                else
                    m_rhi->setFrameSize(0u, 0u);
            }
            std::deque<std::unique_ptr<Frame>> frames;
            {
                // [gta-recomp] frames per host frame (gsHwSetShowEveryFrame): all queued ones (the last shown), or one
                const size_t batchMax = frameBatchMax();
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (batchMax && m_queue.size() > batchMax)
                    for (size_t i = 0; i < batchMax; ++i)
                    {
                        frames.push_back(std::move(m_queue.front()));
                        m_queue.pop_front();
                    }
                else
                    frames.swap(m_queue);
                ps2SetFramesQueued(static_cast<uint32_t>(m_queue.size()));
            }
            m_queueCv.notify_all();
            ps2NoteFramesTaken(static_cast<uint32_t>(frames.size())); // [gta-recomp] frames on their way (ps2_present.h)
            const int64_t takenNs = steadyNs();
            if (!frames.empty())
            {
                // [gta-recomp] F12 (or PS2X_HW_DUMP=<frame>): list the next frame's draws and dump its targets. The key
                // only with PS2X_HW_DUMP_KEY=1: F12 is the screenshot / record key of Steam, Bandicam and others, and
                // a player pressing it got hundreds of [draw] lines and the targets as files (GitHub issue 89)
                static const long dumpAt = std::getenv("PS2X_HW_DUMP") ? std::atol(std::getenv("PS2X_HW_DUMP")) : -1;
                static const bool dumpKey = [] {
                    const char *e = std::getenv("PS2X_HW_DUMP_KEY");
                    return e && *e && *e != '0';
                }();
                const bool f12 = dumpKey && ps2control::keyDown(301 /* KEY_F12 */);
                if (f12 && !m_f12Down)
                    m_dumpPending = true;
                m_f12Down = f12;
                if (dumpAt >= 0 && !m_dumped && m_executedFrames + frames.size() >= static_cast<uint64_t>(dumpAt))
                    m_dumpPending = true;
                // the next batch that draws anything (the game draws in every other VBlank at 30 fps)
                const bool dumpNow = m_dumpPending &&
                                     std::any_of(frames.begin(), frames.end(), [](const auto &fr) { return !fr->cmds.empty(); });
                // PS2X_HW_DUMP_BATCHES=<n>: list the draws of n consecutive batches (a game frame's 3D and its
                // post-effect / HUD frame can arrive in different batches); the targets are written after the last
                static const int dumpBatches = std::max(1, std::getenv("PS2X_HW_DUMP_BATCHES") ? std::atoi(std::getenv("PS2X_HW_DUMP_BATCHES")) : 1);
                if (dumpNow)
                {
                    m_dumpPending = false;
                    m_dumpBatchesLeft = dumpBatches;
                }
                const bool logThis = m_dumpBatchesLeft > 0;
                const bool dumpTargets = logThis && m_dumpBatchesLeft == 1;
                for (auto &frame : frames)
                {
                    if (logThis)
                        std::fprintf(stderr, "[draw] --- frame (%zu draws, %zu native, 3d %d) ---\n", frame->draws.size(),
                                     frame->nativeDraws.size(), frame->had3d ? 1 : 0);
                    decideShape(*frame);
                    m_rhi->execute(*frame, logThis);
                }
                if (m_dumpBatchesLeft > 0)
                    --m_dumpBatchesLeft;
                // [gta-recomp][sa] Blank alternate VBlanks showing the exact same buffer and registers are copies.
                {
                    const Frame &l = *frames.back();
                    bool blank = m_haveLastShown && l.displayFromRt == m_lastShownFromRt &&
                                 l.displayFbp == m_lastShownDisp[0] && l.displayX == m_lastShownDisp[1] &&
                                 l.displayY == m_lastShownDisp[2] && l.displayW == m_lastShownDisp[3] &&
                                 l.displayH == m_lastShownDisp[4] &&
                                 std::memcmp(l.privRegs, m_lastShownRegs, sizeof(m_lastShownRegs)) == 0;
                    for (const auto &fr : frames)
                        blank = blank && frameDrewNothing(*fr);
                    g_lastBatchBlank.store(blank, std::memory_order_relaxed);
                    m_haveLastShown = true;
                    m_lastShownFromRt = l.displayFromRt;
                    m_lastShownDisp[0] = l.displayFbp;
                    m_lastShownDisp[1] = l.displayX;
                    m_lastShownDisp[2] = l.displayY;
                    m_lastShownDisp[3] = l.displayW;
                    m_lastShownDisp[4] = l.displayH;
                    std::memcpy(m_lastShownRegs, l.privRegs, sizeof(m_lastShownRegs));
                }
                m_rhi->composeDisplay(*frames.back());
                g_shownInputNs.store(frames.back()->inputNs, std::memory_order_relaxed); // [gta-recomp] gsHwShownInputNs
                noteDelayStages(frames.back()->inputNs, frames.back()->queuedNs, takenNs);
                // [gta-recomp] the shape on screen is the displayed picture's own (shapeOf), not the newest frame's
                {
                    const Frame &shown = *frames.back();
                    m_shownWide = shown.displayFromRt ? m_rhi->shapeOf(shown.displayFbp, shown.shown != 0) : shown.shown != 0;
                }
                {
                    // [gta-recomp] lastFrameInfo: per frame of the batch: draws / native draws / clears / rt drops,
                    // 3D, displayed buffer
                    std::string info = "batch " + std::to_string(frames.size()) + ":";
                    for (auto &fr : frames)
                    {
                        char b[192];
                        std::snprintf(b, sizeof(b), " [draws %zu native %zu clears %zu drops %zu 3d %d menu %d wide %d/%d disp fbp %u rt %d]",
                                      fr->draws.size(), fr->nativeDraws.size(), fr->clears.size(), fr->rtDrops.size(),
                                      fr->had3d ? 1 : 0, fr->menu ? 1 : 0, fr->wide3d, fr->shown, fr->displayFbp, fr->displayFromRt ? 1 : 0);
                        info += b;
                    }
                    std::lock_guard<std::mutex> lock(m_infoMutex);
                    m_lastInfo = std::move(info);
                }
                m_executedFrames += frames.size();
                if (dumpTargets)
                {
                    m_dumped = true;
                    m_rhi->dump();
                }
                static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
                if (debug)
                {
                    static auto since = ps2x::hostNow();
                    static uint64_t nFrames = 0, nDraws = 0, nVerts = 0, nTex = 0;
                    for (auto &fr : frames)
                    {
                        ++nFrames;
                        nDraws += fr->draws.size();
                        nVerts += fr->vertices.size();
                        nTex += fr->textures.size();
                    }
                    const auto now = ps2x::hostNow();
                    if (std::chrono::duration<double>(now - since).count() >= 1.0)
                    {
                        const Frame &l = *frames.back();
                        std::fprintf(stderr, "[gs-hw] %llu frames, %llu draws, %llu verts, %llu tex | display fbp=%u %ux%u at %u,%u fromRt=%d cpu=%zu | rts:%s",
                                     (unsigned long long)nFrames, (unsigned long long)nDraws, (unsigned long long)nVerts,
                                     (unsigned long long)nTex, l.displayFbp, l.displayW, l.displayH, l.displayX, l.displayY,
                                     l.displayFromRt ? 1 : 0, l.cpuDisplay.size(), m_rhi->describeTargets().c_str());
                        std::fprintf(stderr, " pmode=%llx dispfb1=%llx display1=%llx dispfb2=%llx display2=%llx\n",
                                     (unsigned long long)l.privRegs[0], (unsigned long long)l.privRegs[7], (unsigned long long)l.privRegs[8],
                                     (unsigned long long)l.privRegs[9], (unsigned long long)l.privRegs[10]);
                        nFrames = nDraws = nVerts = nTex = 0;
                        since = now;
                    }
                }
                std::lock_guard<std::mutex> lock(m_queueMutex);
                for (auto &frame : frames)
                    if (m_freeFrames.size() < 6u)
                        m_freeFrames.push_back(std::move(frame));
            }
            texture = m_rhi->display();
            if (!texture)
                return false;
            width = m_rhi->displayWidth();
            height = m_rhi->displayHeight();
            return true;
        }

    private:
        // ---- recording helpers (game thread) -----------------------------------------------------------------
        bool buildState(const GSPrimitiveBatch &batch, HwState &s)
        {
            const GSDrawState &d = batch.state;
            const GSContext &c = d.context;
            s.fbp = c.frame.fbp;
            s.fbw = std::max<uint32_t>(1u, c.frame.fbw);
            s.fpsm = c.frame.psm;
            s.fbmsk = c.frame.fbmsk;
            s.zbp = c.zbuf.zbp;
            s.zpsm = c.zbuf.psm;
            s.zmsk = c.zbuf.zmask ? 1u : 0u;
            s.scx0 = c.scissor.x0;
            s.scy0 = c.scissor.y0;
            s.scx1 = c.scissor.x1;
            s.scy1 = c.scissor.y1;
            const uint64_t test = c.test;
            s.ate = test & 1u;
            s.atst = (test >> 1) & 7u;
            s.aref = (test >> 4) & 0xFFu;
            s.afail = (test >> 12) & 3u;
            s.zte = (test >> 16) & 1u;
            s.ztst = (test >> 17) & 3u;
            if (s.zte && s.ztst == 0u)
                return false; // ZTST NEVER
            s.abe = d.prim.abe ? 1u : 0u;
            const uint64_t a = c.alpha;
            s.ba = a & 3u;
            s.bb = (a >> 2) & 3u;
            s.bc = (a >> 4) & 3u;
            s.bd = (a >> 6) & 3u;
            s.fix = (a >> 32) & 0xFFu;
            s.iip = d.prim.iip ? 1u : 0u;
            s.fge = d.prim.fge ? 1u : 0u;
            s.fogR = d.fogR;
            s.fogG = d.fogG;
            s.fogB = d.fogB;
            s.tme = d.prim.tme ? 1u : 0u;
            if (s.tme)
            {
                const GSTex0Reg &t = c.tex0;
                s.tfx = t.tfx;
                s.tcc = t.tcc;
                s.fst = d.prim.fst ? 1u : 0u;
                s.linear = d.linearFilter ? 1u : 0u;
                s.filterSpare = gsPackFilterSpare(d.noMips, d.mipK); // [gta-recomp][sa]
                s.tw = d.textureWidth;
                s.th = d.textureHeight;
                const uint64_t cl = c.clamp;
                s.wms = cl & 3u;
                s.wmt = (cl >> 2) & 3u;
                s.minu = (cl >> 4) & 0x3FFu;
                s.maxu = (cl >> 14) & 0x3FFu;
                s.minv = (cl >> 24) & 0x3FFu;
                s.maxv = (cl >> 34) & 0x3FFu;
                if (!bindTexture(d, s))
                    s.tme = 0u;
            }
            else
            {
                s.fst = d.prim.fst ? 1u : 0u;
            }
            return true;
        }

        // Texture source: a render target (GPU) or decoded CPU VRAM (cached).
        bool bindTexture(const GSDrawState &d, HwState &s)
        {
            // [gta-recomp] Consecutive primitives mostly use the same texture: reuse the last binding while the texture
            // registers and everything the key depends on (page generations, CLUT, render targets) are unchanged.
            // Recomputing it per primitive (page-generation hash, CLUT hash, cache lookup) was ~4% of a busy frame.
            const GSTex0Reg &t = d.context.tex0;
            TexBindInput in;
            std::memset(&in, 0, sizeof(in)); // compared bytewise, padding included
            in.version = m_texStateVersion;
            in.tbp0 = t.tbp0;
            in.cbp = t.cbp;
            in.tbw = t.tbw;
            in.psm = t.psm;
            in.cpsm = t.cpsm;
            in.csm = t.csm;
            in.csa = t.csa;
            in.ta0 = d.texa.ta0;
            in.ta1 = d.texa.ta1;
            in.aem = d.texa.aem ? 1u : 0u;
            in.w = d.textureWidth;
            in.h = d.textureHeight;
            ++m_bindCalls;
            if (m_bindCacheValid && std::memcmp(&in, &m_bindIn, sizeof(in)) == 0)
            {
                ++m_bindRepeats;
                s.texIsRt = m_bindOut.texIsRt;
                s.rtFbp = m_bindOut.rtFbp;
                s.rtOx = m_bindOut.rtOx;
                s.rtOy = m_bindOut.rtOy;
                s.texKey = m_bindOut.texKey;
                if (!s.texIsRt && m_bindTouchedFrame != m_frameIndex)
                {
                    touchTextureLru(s.texKey);
                    m_bindTouchedFrame = m_frameIndex;
                }
                return m_bindResult;
            }
            // [gta-recomp] Second level: recent bindings by their registers (the version left out), each valid while what
            // its result depends on is unchanged - the texture's VRAM page generations, the CLUT (paletted), the render
            // targets, the texture cache's evictions. VCS reloads a CLUT or uploads a texture before most draws, so the
            // version above changes all the time; ~840 binds a frame found their texture again through the full
            // lookup (four hash maps) at a busy city spot.
            TexBindInput memoIn = in;
            memoIn.version = 0;
            const bool paletted = t.psm == GS_PSM_T4 || t.psm == GS_PSM_T8 || t.psm == GS_PSM_T8H || t.psm == GS_PSM_T4HL ||
                                  t.psm == GS_PSM_T4HH;
            const uint64_t clutHash = paletted ? m_cpu.ClutHash(t) : 0ull;
            uint32_t first = 0, last = 0;
            pageRange(t.tbp0, t.tbw, t.psm, 0, 0, d.textureWidth, d.textureHeight, first, last);
            // [gta-recomp] Key m_bindMemo by upload content hash instead of volatile VRAM page generations when the
            // upload at tbp0 covers the texture intact (including T4 uploaded as CT16 and T8 as CT32; when not over a
            // render target), and use 4-way set-associative lookup to stop conflict thrash (#113).
            const bool directColor = t.psm == GS_PSM_CT32 || t.psm == GS_PSM_CT24 || t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S;
            bool contentDeps = false;
            uint64_t contentKeyHash = 0ull;
            if (fastUploadOpt() && !(directColor && overlapsRenderTarget(first, last)))
            {
                const ContentUploadMatch match = matchContentUpload(t, d.textureWidth, d.textureHeight, first, last, true);
                if (match.matched && match.upload)
                {
                    contentDeps = true;
                    contentKeyHash = contentUploadMix(0x1234567ull, match);
                }
            }
            uint64_t pagesHash = 0;
            if (!contentDeps)
                for (uint32_t p = first; p < last && p < kPages; ++p)
                    pagesHash = mix64(pagesHash, m_pageGen[p]);
            // [gta-recomp] Paletted textures (T4/T8) never read render targets, so RT churn does not invalidate them;
            // hashing deps into memoHash spreads shared staging VRAM slots across all 2048 4-way sets (#113).
            const uint64_t rtVer = (fastUploadOpt() && !directColor) ? 0ull : m_rtVersion;
            uint64_t deps = mix64(rtVer, m_texEvictions);
            if (paletted)
                deps = mix64(deps, clutHash);
            deps = mix64(deps, contentDeps ? contentKeyHash : pagesHash);
            uint64_t memoHash = 0x2545F4914F6CDD1Dull;
            {
                uint64_t words[4] = {};
                static_assert(sizeof(TexBindInput) <= sizeof(words));
                std::memcpy(words, &memoIn, sizeof(memoIn));
                for (uint64_t w : words)
                    memoHash = mix64(memoHash, w);
            }
            if (fastUploadOpt())
                memoHash = mix64(memoHash, deps);
            BindMemo *set = fastUploadOpt() ? &m_bindMemo[(memoHash & (kBindMemoSets - 1u)) * kBindMemoWays]
                                            : &m_bindMemo[memoHash & (kBindMemoSize - 1u)];
            const uint32_t ways = fastUploadOpt() ? kBindMemoWays : 1u;
            uint32_t victim = 0;
            for (uint32_t wi = 0; wi < ways; ++wi)
            {
                BindMemo &cand = set[wi];
                if (cand.valid && std::memcmp(&cand.in, &memoIn, sizeof(memoIn)) == 0 && cand.deps == deps)
                {
                    ++m_bindMemoHits;
                    s.texIsRt = cand.texIsRt;
                    s.rtFbp = cand.rtFbp;
                    s.rtOx = cand.rtOx;
                    s.rtOy = cand.rtOy;
                    s.texKey = cand.texKey;
                    if (!s.texIsRt && cand.touchedFrame != m_frameIndex)
                        touchTextureLru(s.texKey);
                    cand.touchedFrame = m_frameIndex;
                    m_bindIn = in;
                    m_bindOut = s;
                    m_bindResult = cand.result;
                    m_bindTouchedFrame = m_frameIndex;
                    m_bindCacheValid = true;
                    return cand.result;
                }
                if (!cand.valid)
                {
                    victim = wi;
                    break;
                }
                if (cand.touchedFrame < set[victim].touchedFrame)
                    victim = wi;
            }
            ++m_bindMemoMisses;
            const bool result = bindTextureUncached(d, s, clutHash);
            // the deps again: binding can create a texture (and evict others) or note a render target
            uint64_t afterPages = 0;
            if (!contentDeps)
                for (uint32_t p = first; p < last && p < kPages; ++p)
                    afterPages = mix64(afterPages, m_pageGen[p]);
            uint64_t after = mix64(rtVer, m_texEvictions);
            if (paletted)
                after = mix64(after, clutHash);
            after = mix64(after, contentDeps ? contentKeyHash : afterPages);
            BindMemo &memo = set[victim];
            memo.valid = true;
            memo.in = memoIn;
            memo.deps = after;
            memo.texIsRt = s.texIsRt;
            memo.rtFbp = s.rtFbp;
            memo.rtOx = s.rtOx;
            memo.rtOy = s.rtOy;
            memo.texKey = s.texKey;
            memo.result = result;
            memo.touchedFrame = m_frameIndex;
            m_bindIn = in;
            m_bindOut = s;
            m_bindResult = result;
            m_bindTouchedFrame = m_frameIndex;
            m_bindCacheValid = true;
            return result;
        }

        // [gta-recomp] PCSX2 HashTextureLevel: raw GS blocks in texture block order; sub-block textures and formats
        // occupying only part of a word are hashed as expanded indices/colours. Hash only on cache misses and only
        // for a format/size present in the pack. The original cache key remains independent of PCSX2's identity.
        bool appendReplacementHashLevel(const GSDrawState &d)
        {
            const auto &t = d.context.tex0;
            uint32_t bw = 8, bh = 8;
            switch (t.psm)
            {
            case GS_PSM_T4: bw = 32; bh = 16; break;
            case GS_PSM_T8: bw = 16; bh = 16; break;
            case GS_PSM_CT16: case GS_PSM_CT16S: bw = 16; break;
            case GS_PSM_CT32: case GS_PSM_CT24: case GS_PSM_T8H: case GS_PSM_T4HL: case GS_PSM_T4HH: break;
            default: return false;
            }
            materializeRectKeepTransfer(t.psm, t.tbp0, t.tbw, 0, 0, d.textureWidth, d.textureHeight);
            const bool indexed = t.psm == GS_PSM_T4 || t.psm == GS_PSM_T8 || t.psm == GS_PSM_T8H ||
                                 t.psm == GS_PSM_T4HL || t.psm == GS_PSM_T4HH;
            if (d.textureWidth < bw || d.textureHeight < bh || t.psm == GS_PSM_CT24 ||
                t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S ||
                t.psm == GS_PSM_T8H || t.psm == GS_PSM_T4HL || t.psm == GS_PSM_T4HH)
            {
                if (indexed)
                    for (uint32_t y = 0; y < d.textureHeight; ++y)
                        for (uint32_t x = 0; x < d.textureWidth; ++x)
                            m_replacementHashBytes.push_back(uint8_t(m_cpu.ReadVram(t.psm, t.tbp0, t.tbw, x, y)));
                else
                {
                    m_cpu.DecodeTexture(d, m_replacementScratch);
                    const auto *p = reinterpret_cast<const uint8_t *>(m_replacementScratch.data());
                    m_replacementHashBytes.insert(m_replacementHashBytes.end(), p, p + m_replacementScratch.size() * 4);
                }
                return true;
            }
            for (uint32_t y = 0; y < d.textureHeight; y += bh)
                for (uint32_t x = 0; x < d.textureWidth; x += bw)
                {
                    uint32_t bit = 0, width = 0;
                    if (!GSMem::PixelBits(t.psm, t.tbp0, t.tbw, x, y, bit, width)) return false;
                    const auto *p = m_textureVram + ((bit >> 11) * 256u);
                    m_replacementHashBytes.insert(m_replacementHashBytes.end(), p, p + 256);
                }
            return true;
        }

        // [gta-recomp] PCSX2's format bits of a texture (its file name's last field)
        static uint32_t replacementBits(const GSDrawState &d)
        {
            const auto &t = d.context.tex0;
            uint32_t bits = t.psm | (uint32_t(t.tw) << 6) | (uint32_t(t.th) << 10);
            if (t.psm == GS_PSM_CT24 || t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S)
                bits |= (uint32_t(d.texa.ta0) << 15) | (uint32_t(d.texa.aem) << 23) | (uint32_t(d.texa.ta1) << 24);
            return bits;
        }

        // [gta-recomp] PCSX2's palette hash: the loaded CLUT expanded (indexed formats; 0 for the others)
        uint64_t replacementPalette(const GSDrawState &d)
        {
            const auto &t = d.context.tex0;
            const bool four = t.psm == GS_PSM_T4 || t.psm == GS_PSM_T4HL || t.psm == GS_PSM_T4HH;
            if (!four && t.psm != GS_PSM_T8 && t.psm != GS_PSM_T8H)
                return 0;
            std::vector<uint32_t> indices(four ? 16 : 256);
            for (uint32_t i = 0; i < indices.size(); ++i) indices[i] = i;
            m_cpu.DecodeTextureFromTexels(d, indices, m_replacementScratch);
            return render::textureHash(m_replacementScratch.data(), m_replacementScratch.size() * 4);
        }

        // [gta-recomp] VCS_TEXTURE_DUMP=1 (docs/TEXTURE_PACKS.md): a texture the game decodes, once per name, as an
        // uncompressed DDS (RGBA8, the GS's alpha: 128 = opaque) under PCSX2's base-level name in the dump folder - what a
        // pack is made from (convert to BC7 / BC1 with texconv or Compressonator, keep the name, put it in replacements/).
        void dumpTexture(const GSDrawState &d, const std::vector<uint32_t> &pixels)
        {
            static const std::string folder = [] {
                const char *dir = std::getenv("VCS_TEXTURE_DUMP_DIR");
                return std::string(dir && *dir ? dir : "textures/SLUS-21590/dumps");
            }();
            const uint32_t w = d.textureWidth, h = d.textureHeight;
            if (!m_textureVram || pixels.size() != size_t(w) * h)
                return;
            const uint32_t bits = replacementBits(d);
            const uint64_t palette = replacementPalette(d);
            m_replacementHashBytes.clear();
            if (!appendReplacementHashLevel(d))
                return;
            const uint64_t hash = render::textureHash(m_replacementHashBytes.data(), m_replacementHashBytes.size());
            char name[64];
            if (palette)
                std::snprintf(name, sizeof(name), "%llx-%llx-%08x.dds", (unsigned long long)hash, (unsigned long long)palette, bits);
            else
                std::snprintf(name, sizeof(name), "%llx-%08x.dds", (unsigned long long)hash, bits);
            if (!m_texturesDumped.insert(name).second)
                return;
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::u8path(folder), ec);
            const std::filesystem::path path = std::filesystem::u8path(folder) / name;
            if (std::filesystem::exists(path, ec))
                return; // from an earlier run
            // DDS_HEADER: caps | height | width | pixel format | pitch; DDPF_RGB | DDPF_ALPHAPIXELS, RGBA masks
            uint32_t header[32] = {0x20534444u, 124u, 0x100Fu, h, w, w * 4u};
            header[19] = 32u;
            header[20] = 0x41u;
            header[22] = 32u;
            header[23] = 0x000000FFu;
            header[24] = 0x0000FF00u;
            header[25] = 0x00FF0000u;
            header[26] = 0xFF000000u;
            header[27] = 0x1000u; // DDSCAPS_TEXTURE
            if (FILE *f = std::fopen(path.string().c_str(), "wb"))
            {
                std::fwrite(header, 4, 32, f);
                std::fwrite(pixels.data(), 4, pixels.size(), f);
                std::fclose(f);
                if (m_texturesDumped.size() <= 20u || m_texturesDumped.size() % 100u == 0u)
                    std::fprintf(stderr, "[textures] dumped %s (%ux%u; %zu so far, %s)\n", name, w, h, m_texturesDumped.size(), folder.c_str());
            }
        }

        uint32_t findReplacement(const GSDrawState &d)
        {
            const uint32_t bits = replacementBits(d);
            if (!m_replacements->candidate(bits) || !m_textureVram) return 0;
            const uint64_t palette = replacementPalette(d);
            m_replacementHashBytes.clear();
            GSDrawState level = d;
            // Packs dumped with mipmapping disabled hash just level 0; enabled packs hash the mip chain too.
            const uint32_t levels = std::min<uint32_t>((d.context.tex1 >> 2) & 7u, 6u);
            for (uint32_t mip = 0; mip <= levels; ++mip)
            {
                if (mip)
                {
                    const uint64_t reg = mip <= 3 ? d.context.miptbp1 : d.context.miptbp2;
                    const uint32_t shift = ((mip - 1) % 3) * 20;
                    level.context.tex0.tbp0 = uint32_t((reg >> shift) & 0x3FFFu);
                    level.context.tex0.tbw = uint8_t((reg >> (shift + 14)) & 0x3Fu);
                    level.textureWidth = std::max<uint16_t>(1, d.textureWidth >> mip);
                    level.textureHeight = std::max<uint16_t>(1, d.textureHeight >> mip);
                }
                if (!appendReplacementHashLevel(level)) return 0;
                if (const uint32_t id = m_replacements->find(render::textureHash(m_replacementHashBytes.data(), m_replacementHashBytes.size()), palette, bits))
                    return id;
            }
            return 0;
        }

        bool bindTextureUncached(const GSDrawState &d, HwState &s, uint64_t clutHash)
        {
            const GSTex0Reg &t = d.context.tex0;
            const uint32_t texStart = t.tbp0 * 256u;
            static const bool zTex = [] {
                const char *e = std::getenv("PS2X_HW_Z_TEX");
                return !(e && e[0] == '0');
            }();
            if (t.psm == GS_PSM_CT32 || t.psm == GS_PSM_CT24 || t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S ||
                (zTex && (t.psm == GS_PSM_Z32 || t.psm == GS_PSM_Z24 || t.psm == GS_PSM_Z16 || t.psm == GS_PSM_Z16S)))
            {
                // Targets can overlap in VRAM (a 640x448 buffer's tail is the next buffer's head): use the target
                // whose base is the closest at or below the texture.
                const RtInfo *best = nullptr;
                uint32_t bestFbp = 0;
                for (const auto &[fbp, rt] : m_rts)
                {
                    const uint32_t rtStart = fbp * 8192u;
                    const uint32_t rtEnd = rtStart + rt.pageRows * rt.fbw * 8192u;
                    if (texStart >= rtStart && texStart < rtEnd && (!best || fbp > bestFbp))
                    {
                        best = &rt;
                        bestFbp = fbp;
                    }
                }
                if (best)
                {
                    const uint32_t page = (texStart - bestFbp * 8192u) / 8192u;
                    s.texIsRt = 1u;
                    s.rtFbp = bestFbp;
                    s.rtOx = static_cast<uint16_t>((page % best->fbw) * 64u);
                    s.rtOy = static_cast<uint16_t>((page / best->fbw) * 32u);
                    return true;
                }
            }
            uint32_t first, last;
            pageRange(t.tbp0, t.tbw, t.psm, 0, 0, d.textureWidth, d.textureHeight, first, last);
            const bool paletted = t.psm == GS_PSM_T4 || t.psm == GS_PSM_T8 || t.psm == GS_PSM_T8H || t.psm == GS_PSM_T4HL ||
                                  t.psm == GS_PSM_T4HH;
            // [gta-recomp][sa] Shared key-base hasher; contentBase omits t.tbp0 when VCS_TEXKEY_ANYADDR!=0 so streamed
            // textures moving across VRAM slots reuse their decoded GPU copy and replacement aliases.
            auto hashTexBase = [&](uint64_t seed, uint64_t tbpWord) {
                uint64_t h = mix64(seed, tbpWord | (uint64_t(t.tbw) << 16) | (uint64_t(t.psm) << 24) |
                                             (uint64_t(d.textureWidth) << 32) | (uint64_t(d.textureHeight) << 48));
                h = mix64(h, uint64_t(d.texa.ta0) | (uint64_t(d.texa.ta1) << 8) | (uint64_t(d.texa.aem) << 16));
                return paletted ? mix64(h, clutHash) : h;
            };
            const uint64_t rawKey = hashTexBase(0x1234567ull, t.tbp0);
            uint64_t key = rawKey;
            const uint64_t contentBase = texKeyAnyAddress() ? hashTexBase(0x1234567ull ^ 0xADD5ull, 0ull) : rawKey;
            const bool directColor = t.psm == GS_PSM_CT32 || t.psm == GS_PSM_CT24 || t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S;
            const bool allowCrossFormat = fastUploadOpt() && !(directColor && overlapsRenderTarget(first, last));
            const ContentUploadMatch match = matchContentUpload(t, d.textureWidth, d.textureHeight, first, last, allowCrossFormat);
            const bool contentKeyed = match.matched;
            uint32_t raster = match.raster;
            if (contentKeyed)
                key = contentUploadMix(contentBase, match);
            if (!raster && !m_pendingUploads.empty()) // [gta-recomp] step 3d: or the queued upload that wrote all its blocks
            {
                m_scratchRead.clear();
                rectBlocks(t.psm, t.tbp0, t.tbw, 0u, 0u, d.textureWidth, d.textureHeight, m_scratchRead, nullptr);
                if (const PendingUpload *w = soleQueuedWriter(m_scratchRead))
                    raster = w->raster;
            }
            if (!contentKeyed)
                for (uint32_t p = first; p < last && p < kPages; ++p)
                    key = mix64(key, m_pageGen[p]);
            s.texKey = key;
            // [gta-recomp] Cache both matches and misses under the existing content/invalidation key. All aliases of
            // one pack image share a single GPU texture. A streamed-out replacement is requested again on demand.
            uint32_t repId = 0u;
            if (m_replacements->candidate(t.psm | (uint32_t(t.tw) << 6) | (uint32_t(t.th) << 10)))
            {
                if (m_replacementAliases.size() >= 32768u) m_replacementAliases.clear();
                auto [alias, added] = m_replacementAliases.try_emplace(key, 0);
                if (added) alias->second = findReplacement(d);
                repId = alias->second;
                if (repId)
                {
                    const uint64_t replacementKey = render::TextureReplacements::key(repId);
                    if (auto cached = m_texLru.find(replacementKey); cached != m_texLru.end())
                    {
                        cached->second = m_frameIndex;
                        s.texKey = replacementKey;
                        if (raster)
                        {
                            std::lock_guard<std::mutex> lock(g_rasterTexturesMutex);
                            g_rasterTextures[raster] = replacementKey;
                        }
                        return true;
                    }
                    m_replacements->request(repId);
                }
            }
            if (raster) // [gta-recomp] step 3d: the texture by the raster it came from
            {
                std::lock_guard<std::mutex> lock(g_rasterTexturesMutex);
                g_rasterTextures[raster] = key;
            }
            ++m_bindLookups;
            auto it = m_texLru.find(key);
            if (it != m_texLru.end())
            {
                ++m_bindLookupHits;
                it->second = m_frameIndex;
                return true;
            }
            ++(raster ? m_texNamed : m_texUnnamed);
            {
                static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                static int logged = 0;
                if (stats && !raster && logged++ < 40)
                {
                    const UploadInfo *up = m_uploadAt.find(t.tbp0);
                    std::fprintf(stderr, "[upload] texture without a raster: tbp %u tbw %u psm %u %ux%u, %s\n", t.tbp0, t.tbw, t.psm, d.textureWidth,
                                 d.textureHeight, !contentKeyed ? (!up ? "no whole upload at its base" : "its upload's pages written since or not covering it")
                                                                : "its upload's source unknown");
                }
            }
            static const bool debug = std::getenv("PS2X_HW_DEBUG") != nullptr;
            if (debug && m_loggedTextures < 60u)
            {
                ++m_loggedTextures;
                std::fprintf(stderr, "[gs-hw] texture tbp=%u tbw=%u psm=%u %ux%u cbp=%u cpsm=%u csm=%u csa=%u tfx=%u\n", t.tbp0, t.tbw, t.psm,
                             d.textureWidth, d.textureHeight, t.cbp, t.cpsm, t.csm, t.csa, t.tfx);
            }
            Frame &f = *m_frame;
            TexCreate tc;
            tc.key = key;
            tc.w = d.textureWidth;
            tc.h = d.textureHeight;
            const auto decodeStart = ps2x::hostNow(); // [gta-recomp] tex_decode_us
            static const bool dump = std::getenv("VCS_TEXTURE_DUMP") && *std::getenv("VCS_TEXTURE_DUMP") == '1'; // [gta-recomp]
            static const bool dumpingTex = std::getenv("PS2X_HW_DUMP_TEX") != nullptr;
            static const bool cpuMips = [] {
                const char *e = std::getenv("PS2X_HW_CPU_MIPS");
                return !(e && *e == '0');
            }();
            const bool wantMipChain = m_anisotropy > 1u && cpuMips && tc.w <= 4096u && tc.h <= 4096u;
            bool queuedDecode = false;
            if (!decodeFromQueuedUpload(d, tc.pixels)) // [gta-recomp] step 3c
            {
                if (materializeRectKeepTransfer(t.psm, t.tbp0, t.tbw, 0u, 0u, d.textureWidth, d.textureHeight))
                    ++m_lazyWhy[1];
                if (!dump && !dumpingTex && (m_anisotropy <= 1u || cpuMips) && makeDecodeEarly(tc, d, wantMipChain))
                {
                    queuedDecode = true;
                    if (repId)
                        m_pendingReplacementStochastic[repId] = tc.early;
                }
                else
                {
                    m_cpu.DecodeTexture(d, tc.pixels);
                    ++m_decodeFromVram;
                    static const bool stats = std::getenv("PS2X_HW_UPSTATS") != nullptr;
                    static int logged = 0;
                    if (stats && logged++ < 12)
                        std::fprintf(stderr, "[upload] texture from VRAM: tbp %u tbw %u psm %u %ux%u (%s)\n", t.tbp0, t.tbw, t.psm, d.textureWidth,
                                     d.textureHeight, m_pendingUploads.empty() ? "nothing queued" : "not one queued upload's");
                }
            }
            if (!queuedDecode)
            {
                if (dump)
                    dumpTexture(d, tc.pixels);
                // [gta-recomp] anisotropic filtering samples a mip chain: built here, on the GS stage, not on the main thread's
                // GPU queue (PS2X_HW_CPU_MIPS=0: a render-target texture and GenerateMips each, as before)
                const bool mipChain = wantMipChain && tc.pixels.size() == size_t(tc.w) * tc.h;
                if (earlyStochasticEnabled() && makeTextureEarly(tc, mipChain, true))
                {
                    if (repId)
                        m_pendingReplacementStochastic[repId] = tc.early;
                }
                else
                {
                    // Compute minAlpha & stochastic suitability BEFORE makeTextureEarly moves tc.pixels to helper thread.
                    dilateCutoutEdges(tc.pixels, tc.w, tc.h);
                    tc.minAlpha = computeMinAlpha(tc.pixels);
                    tc.stochastic = isStochasticSurface(tc.pixels, tc.w, tc.h);
                    if (tc.stochastic)
                        g_stochasticTextures.fetch_add(1, std::memory_order_relaxed);
                    if (repId)
                        m_replacementStochastic[repId] = tc.stochastic;
                    if (!makeTextureEarly(tc, mipChain, false) && mipChain)
                        buildMipChain(tc.pixels, tc.w, tc.h, tc.mips);
                }
            }
            ps2perf::add(ps2perf::Counter::TexDecodeUs, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                            ps2x::hostNow() - decodeStart).count()));
            f.cmds.push_back({CmdType::TexCreate, static_cast<uint32_t>(f.textures.size())});
            f.textures.push_back(std::move(tc));
            m_texLru[key] = m_frameIndex;
            if (m_texLru.size() - m_replacementSizes.size() > maxTextures()) // [gta-recomp] the game's own, by count (a pack's: by bytes)
                evictTextures();
            return true;
        }

        void ensureMakersLocked(rhi::Device &dev)
        {
            if (m_makers.empty() && m_helperThreads > 0)
                for (uint32_t i = 0; i < m_helperThreads; ++i)
                    m_makers.emplace_back([this, &dev] { textureMaker(dev); });
        }

        // [gta-recomp] With a free-threaded device (D3D11, Vulkan) a new texture is made by helper threads, right after its decode:
        // the driver's creation and first upload ran on the main thread between its draws, and a burst of new textures
        // (driving into a new area: 100-600 in a frame) held the picture back there (PERFORMANCE.md 21, issue #29); made
        // on the GS stage itself, the burst held back the frame being built. The helpers make it - with its mip
        // chain for anisotropic filtering - while the GS stage goes on; the main thread takes it when it executes the
        // TexCreate (waiting only if it is not done yet). True when handed off (tc.pixels moved there).
        // Configurable via PS2X_HW_TEXTURE_HELPERS=N or PS2X_HW_EARLY_TEXTURES.
        bool makeTextureEarly(TexCreate &tc, bool mipChain, bool deferStochastic = false)
        {
            rhi::Device *dev = m_earlyDevice.load(std::memory_order_acquire);
            if (!dev || tc.pixels.size() != size_t(tc.w) * tc.h)
                return false;
            if (m_anisotropy > 1u && !mipChain)
                return false; // a chain by GenerateMips (PS2X_HW_CPU_MIPS=0): the immediate context, main thread only
            static const bool dumping = std::getenv("PS2X_HW_DUMP_TEX") != nullptr; // the executor writes t.pixels
            if (dumping)
                return false;
            auto job = std::make_shared<EarlyTexture>();
            job->w = tc.w;
            job->h = tc.h;
            job->mipChain = mipChain;
            job->minAlpha = tc.minAlpha;
            job->stochastic = tc.stochastic;
            job->checkStochastic = deferStochastic;
            job->pixels = std::move(tc.pixels);
            tc.pixels.clear();
            tc.early = job;
            {
                std::lock_guard<std::mutex> lock(m_makeMutex);
                ensureMakersLocked(*dev);
                m_makeQueue.push_back(std::move(job));
            }
            m_makeCv.notify_one();
            return true;
        }

        // [gta-recomp] Snapshot touched VRAM pages + CLUT so helper threads decode VRAM textures in parallel (#113).
        bool makeDecodeEarly(TexCreate &tc, const GSDrawState &d, bool mipChain)
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_EARLY_DECODE");
                return !(e && *e == '0');
            }();
            rhi::Device *dev = m_earlyDevice.load(std::memory_order_acquire);
            if (!on || !dev || !m_textureVram || (m_anisotropy > 1u && !mipChain))
                return false;
            static const bool dumping = std::getenv("PS2X_HW_DUMP_TEX") != nullptr;
            if (dumping)
                return false;
            const GSTex0Reg &t = d.context.tex0;
            uint32_t pw = 64u, ph = 32u;
            pageSize(t.psm, pw, ph);
            const uint32_t w = std::max<uint32_t>(d.textureWidth, 1u), h = std::max<uint32_t>(d.textureHeight, 1u);
            const uint32_t basePage = t.tbp0 / 32u;
            const uint32_t colPages = (w - 1u) / pw;
            const uint32_t rowPages = ((h - 1u) / ph) * ((uint32_t(t.tbw) * 64u) / pw);
            const uint32_t nominalPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(t.tbw, 1u) * 64u + pw - 1u) / pw);
            const uint32_t extra = (t.tbp0 % 32u) ? 2u : 1u;
            const uint32_t snapFirst = basePage;
            const uint32_t snapLast = std::max(basePage + rowPages + colPages + extra,
                                               basePage + ((h - 1u) / ph + 1u) * nominalPerRow + ((t.tbp0 % 32u) ? 1u : 0u));
            if (snapFirst >= snapLast || snapLast > kPages || (snapLast - snapFirst) > 64u)
                return false;

            auto job = std::make_shared<EarlyTexture>();
            job->w = tc.w;
            job->h = tc.h;
            job->mipChain = mipChain;
            job->deferredDecode = true;
            job->decodeState = d;
            job->decodeState.context.tex0.tbp0 = t.tbp0 - snapFirst * 32u;
            job->hasPalette = m_cpu.ComputePaletteTable(d, job->palette);
            job->vramSlice.assign(m_textureVram + snapFirst * 8192u, m_textureVram + snapLast * 8192u);

            // Check that ReadRectRGBA supports this format & bounds before handing off asynchronously.
            std::vector<uint32_t> dummy;
            static const bool verify = std::getenv("PS2X_HW_DECODE_VERIFY") != nullptr;
            if (verify)
            {
                if (!GSCpuBackend::DecodeTextureBuffer(job->decodeState, job->vramSlice.data(), job->vramSlice.size(), false,
                                                       job->hasPalette, job->palette, dummy))
                    return false;
                std::vector<uint32_t> ref;
                m_cpu.DecodeTexture(d, ref);
                ++(dummy == ref ? m_decodeVerifySame : m_decodeVerifyDiffer);
                if (dummy != ref && m_decodeVerifyDiffer <= 8u)
                    std::fprintf(stderr, "[gs-hw] early decode differs: tbp %u tbw %u psm %u %ux%u\n",
                                 t.tbp0, t.tbw, t.psm, tc.w, tc.h);
                if ((m_decodeVerifySame + m_decodeVerifyDiffer) % 500u == 0u)
                    std::fprintf(stderr, "[gs-hw] early decode checked: %llu same, %llu differ\n",
                                 (unsigned long long)m_decodeVerifySame, (unsigned long long)m_decodeVerifyDiffer);
            }
            else if (t.psm != GS_PSM_CT32 && t.psm != GS_PSM_CT24 && t.psm != GS_PSM_CT16 && t.psm != GS_PSM_CT16S &&
                     t.psm != GS_PSM_T8 && t.psm != GS_PSM_T8H && t.psm != GS_PSM_T4 && t.psm != GS_PSM_T4HL &&
                     t.psm != GS_PSM_T4HH && t.psm != GS_PSM_Z32 && t.psm != GS_PSM_Z24 && t.psm != GS_PSM_Z16 &&
                     t.psm != GS_PSM_Z16S)
                return false;

            ++m_decodeFromVram;
            tc.early = job;
            {
                std::lock_guard<std::mutex> lock(m_makeMutex);
                ensureMakersLocked(*dev);
                m_makeQueue.push_back(std::move(job));
            }
            m_makeCv.notify_one();
            return true;
        }

        // [gta-recomp] a pack DDS or PNG's creation handed to the helpers (makeTextureEarly); false when they do not run
        bool makeReplacementEarly(TexCreate &tc, const std::shared_ptr<const render::ReplacementImage> &image, bool deferStochastic = false)
        {
            rhi::Device *dev = m_earlyDevice.load(std::memory_order_acquire);
            if (!dev)
                return false;
            auto job = std::make_shared<EarlyTexture>();
            job->w = tc.w;
            job->h = tc.h;
            job->replacement = image;
            job->stochastic = tc.stochastic;
            job->checkStochastic = deferStochastic;
            job->levels = m_anisotropy ? 16u : 1u; // level 0 alone without anisotropic filtering, which reads mips
            tc.early = job;
            {
                std::lock_guard<std::mutex> lock(m_makeMutex);
                ensureMakersLocked(*dev);
                m_makeQueue.push_back(std::move(job));
            }
            m_makeCv.notify_one();
            return true;
        }

        void textureMaker(rhi::Device &dev)
        {
            for (;;)
            {
                std::shared_ptr<EarlyTexture> job;
                {
                    std::unique_lock<std::mutex> lock(m_makeMutex);
                    m_makeCv.wait(lock, [&] { return m_makeStop || !m_makeQueue.empty(); });
                    if (m_makeQueue.empty())
                        return;
                    job = std::move(m_makeQueue.front());
                    m_makeQueue.pop_front();
                }
                rhi::TextureDesc d;
                d.width = job->w;
                d.height = job->h;
                d.usage = rhi::UsageSampled;
                d.name = "gs texture";
                if (job->replacement) // [gta-recomp] a pack DDS (stored levels) or PNG (optional CPU mips -> createTextureLevels)
                {
                    const render::ReplacementImage &r = *job->replacement;
                    d.name = "replacement texture";
                    if (r.dds())
                    {
                        const void *levels[16];
                        const uint32_t n = std::min<uint32_t>(job->levels, std::min<uint32_t>(uint32_t(r.levelOffsets.size()), 16u));
                        for (uint32_t i = 0; i < n; ++i)
                            levels[i] = r.levels.data() + r.levelOffsets[i];
                        d.format = r.format;
                        job->made = dev.createTextureLevels(d, levels, n);
                        job->bytes = r.gpuBytes(n > 1u);
                        if (job->made && !r.levels.empty())
                        {
                            job->hash = render::textureHash128(r.levels.data(), r.levels.size());
                            job->contentFormat = uint32_t(job->made->desc().format);
                            job->contentMips = job->made->desc().mipLevels;
                            job->hasHash = true;
                        }
                    }
                    else
                    {
                        job->minAlpha = computeMinAlpha(r.pixels);
                        if (job->checkStochastic && job->minAlpha >= 110u)
                            job->stochastic = isStochasticSurface(r.pixels, job->w, job->h);
                        if (job->levels > 1u && r.pixels.size() == size_t(job->w) * job->h)
                        {
                            buildMipChain(r.pixels, job->w, job->h, job->mips);
                            const void *levels[16];
                            const uint32_t n = mipLevels(r.pixels, job->mips, job->w, job->h, levels);
                            job->made = dev.createTextureLevels(d, levels, n);
                            job->bytes = r.gpuBytes(true);
                            if (job->made && !r.pixels.empty())
                            {
                                job->hash = render::textureHash128(r.pixels.data(), r.pixels.size() * 4u);
                                job->contentFormat = uint32_t(job->made->desc().format);
                                job->contentMips = job->made->desc().mipLevels;
                                job->hasHash = true;
                            }
                            std::vector<uint32_t>().swap(job->mips);
                        }
                        else
                        {
                            d.mipLevels = 1;
                            job->made = dev.createTexture(d, r.pixels.data(), job->w * 4u);
                            job->bytes = r.gpuBytes(false);
                            if (job->made && !r.pixels.empty())
                            {
                                job->hash = render::textureHash128(r.pixels.data(), r.pixels.size() * 4u);
                                job->contentFormat = uint32_t(job->made->desc().format);
                                job->contentMips = job->made->desc().mipLevels;
                                job->hasHash = true;
                            }
                        }
                    }
                    if (!job->made)
                        std::fprintf(stderr, "[textures] texture %ux%u (format %u) not made\n", job->w, job->h, unsigned(d.format));
                    job->replacement.reset();
                    job->done.store(true, std::memory_order_release);
                    job->done.notify_all();
                    continue;
                }
                if (job->deferredDecode)
                {
                    if (!GSCpuBackend::DecodeTextureBuffer(job->decodeState, job->vramSlice.data(), job->vramSlice.size(), false,
                                                           job->hasPalette, job->palette, job->pixels))
                        std::fprintf(stderr, "[gs-hw] deferred texture decode failed %ux%u psm=%u\n",
                                     job->w, job->h, job->decodeState.context.tex0.psm);
                    std::vector<uint8_t>().swap(job->vramSlice);
                }
                if (job->deferredDecode || job->checkStochastic)
                {
                    dilateCutoutEdges(job->pixels, job->w, job->h);
                    job->minAlpha = computeMinAlpha(job->pixels);
                    job->stochastic = isStochasticSurface(job->pixels, job->w, job->h);
                    if (job->stochastic)
                        g_stochasticTextures.fetch_add(1, std::memory_order_relaxed);
                }
                if (job->mipChain && job->pixels.size() == size_t(job->w) * job->h)
                {
                    buildMipChain(job->pixels, job->w, job->h, job->mips);
                    const void *levels[16];
                    job->made = dev.createTextureLevels(d, levels, mipLevels(job->pixels, job->mips, job->w, job->h, levels));
                }
                else
                    job->made = dev.createTexture(d, job->pixels.data(), job->w * 4u);
                if (job->made && !job->pixels.empty())
                {
                    job->hash = render::textureHash128(job->pixels.data(), job->pixels.size() * 4u);
                    job->contentFormat = uint32_t(job->made->desc().format);
                    job->contentMips = job->made->desc().mipLevels;
                    job->hasHash = true;
                }
                job->bytes = (job->pixels.size() + job->mips.size()) * 4u;
                std::vector<uint32_t>().swap(job->pixels); // the memory back now, not when the frame is recycled
                std::vector<uint32_t>().swap(job->mips);
                job->done.store(true, std::memory_order_release);
                job->done.notify_all();
            }
        }

        void stopTextureMakers()
        {
            {
                std::lock_guard<std::mutex> lock(m_makeMutex);
                m_makeStop = true;
            }
            m_makeCv.notify_all();
            for (std::thread &t : m_makers)
                t.join();
            m_makers.clear();
        }

        void evictTextures()
        {
            ++m_texEvictions;
            m_texTouchMemo.fill({});
            std::vector<std::pair<uint64_t, uint64_t>> byAge(m_texLru.begin(), m_texLru.end());
            std::sort(byAge.begin(), byAge.end(), [](auto &a, auto &b) { return a.second < b.second; });
            Frame &f = *m_frame;
            // [gta-recomp] Evict by bytes as well as count. At 30 fps alternate VBlanks have no draws: protect the
            // two previous frames too, or a small budget evicts the entire active HUD on each empty VBlank.
            // (a pack's textures are left to evictReplacements, by their bytes: dropped here by count, they were read
            // from disk again at once - ~2.2 reads a texture over the cruise route whatever the pack's budget)
            for (size_t i = 0, dropped = 0; i < byAge.size() && dropped < byAge.size() / 4; ++i)
            {
                if (byAge[i].second + 2u >= m_frameIndex)
                    break;
                if (m_replacementSizes.count(byAge[i].first))
                    continue;
                dropTexture(f, byAge[i].first);
                ++dropped;
            }
        }

        void dropTexture(Frame &f, uint64_t key)
        {
            f.cmds.push_back({CmdType::TexDelete, static_cast<uint32_t>(f.texDeletes.size())});
            f.texDeletes.push_back(key);
            ++m_texStateVersion;
            TexTouchSlot &slot = m_texTouchMemo[(key ^ (key >> 16)) & 1023u];
            if (slot.key == key)
                slot = {};
            m_texLru.erase(key);
            if (auto size = m_replacementSizes.find(key); size != m_replacementSizes.end())
            {
                m_replacementBytes -= size->second;
                m_replacementSizes.erase(size);
            }
            m_replacementAliases.erase(key);
        }

        // [gta-recomp] Over the packs' budget: their least recently drawn textures only, down to 90 % of it. It evicted a
        // quarter of every texture (the game's own too) each time instead, and with a pack larger than its cache that
        // was every frame on a busy street: the pack's textures dropped and read again, the surfaces switching between
        // them and the game's (the player's flickering pavement and the frame rate there, 2026-11-17). The last two
        // frames' are kept, as evictTextures keeps them.
        void evictReplacements()
        {
            ++m_texEvictions;
            std::vector<std::pair<uint64_t, uint64_t>> byAge;
            byAge.reserve(m_replacementSizes.size());
            for (const auto &[key, bytes] : m_replacementSizes)
                if (auto lru = m_texLru.find(key); lru != m_texLru.end())
                    byAge.push_back({key, lru->second});
            std::sort(byAge.begin(), byAge.end(), [](auto &a, auto &b) { return a.second < b.second; });
            const size_t target = m_replacements->budget() / 10u * 9u;
            Frame &f = *m_frame;
            for (size_t i = 0; i < byAge.size() && m_replacementBytes > target; ++i)
            {
                if (byAge[i].second + 2u >= m_frameIndex)
                    break;
                dropTexture(f, byAge[i].first);
            }
        }

        // [gta-recomp] scissorMaxY: the GS writes nothing below the scissor, so a draw whose vertices reach further
        // (VCS's sky gradient goes to y 738 on a 448-line screen) must not grow the target past it. An oversized target
        // claims VRAM pages it never uses, and an upload there (the game puts a texture into the Z-buffer area at
        // night) dropped the whole picture: the evening black frames.
        void noteTarget(uint32_t fbp, uint32_t fbw, uint32_t psm, const HwVertex *v, uint32_t n, uint32_t scissorMaxY)
        {
            auto found = m_rts.find(fbp);
            if (found == m_rts.end())
            {
                ++m_texStateVersion; // a new render target: textures there now come from it
                ++m_rtVersion;
            }
            const uint32_t prevFbw = found != m_rts.end() ? found->second.fbw : 0u;
            RtInfo &rt = found != m_rts.end() ? found->second : m_rts[fbp];
            if (fbw > rt.fbw)
                ++m_rtVersion;
            rt.fbw = std::max(rt.fbw, fbw);
            rt.psm = psm;
            float maxY = 0.0f;
            for (uint32_t i = 0; i < n; ++i)
                maxY = std::max(maxY, v[i].y);
            maxY = std::min(maxY, static_cast<float>(scissorMaxY) + 1.0f); // vertex y is an edge: pixels up to maxY - 1
            uint32_t pw, ph;
            pageSize(psm, pw, ph);
            const uint32_t lastLine = static_cast<uint32_t>(std::max(maxY - 1.0f, 0.0f));
            const uint32_t rows = std::min<uint32_t>(32u, lastLine / ph + 1u);
            rt.recentRows = std::max(rt.recentRows, rows);
            if (rows > rt.pageRows)
            {
                ++m_texStateVersion;
                ++m_rtVersion;
                static int logged = 0;
                if (rows > 15u && logged < 40 && logDrops())
                {
                    ++logged;
                    std::fprintf(stderr, "[gs-hw] rt fbp=%u fbw=%u grows to %u page rows: draw of %u vertices, max y %.0f, scissor %u\n", fbp,
                                 fbw, rows, n, maxY, scissorMaxY);
                }
            }
            const uint32_t newRows = std::max(rt.pageRows, std::max<uint32_t>(rows, 1u));
            if (found == m_rts.end() || rt.fbw > prevFbw || newRows > rt.pageRows)
            {
                rt.pageRows = newRows;
                markRtPages(fbp, rt.pageRows * rt.fbw);
            }
        }

        void touchTransferDest()
        {
            const GSTransferCommand &t = m_transfer;
            uint32_t first, last;
            pageRange(t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw,
                      t.trxreg.rrh, first, last);
            touchTransferDestRange(first, last, overlapsRenderTarget(first, last));
        }

        void touchTransferDestRange(uint32_t first, uint32_t last, bool overlapsRt)
        {
            ++m_texStateVersion;
            const uint32_t hi = std::min(last, kPages);
            const uint64_t seq = ++m_writeSeq;
            for (uint32_t p = first; p < hi; ++p)
            {
                ++m_pageGen[p];
                m_pageWriteSeq[p] = seq;
            }
            if (!overlapsRt)
                return;
            const GSTransferCommand &t = m_transfer;
            std::vector<uint16_t> written; // [gta-recomp] blocks this upload wrote (for patchTarget), filled on demand
            bool writtenKnown = false;
            auto uploadBlocks = [&]() -> const std::vector<uint16_t> & {
                if (!writtenKnown)
                {
                    rectBlocks(t.bitbltbuf.dpsm, t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.trxpos.dsax, t.trxpos.dsay, t.trxreg.rrw,
                               t.trxreg.rrh, written, nullptr);
                    writtenKnown = true;
                }
                return written;
            };
            bool erasedRt = false;
            // An upload over a render target: copy the uploaded rect into it (same base), copy the blocks it wrote
            // (other base), or drop the target (formats without a block layout).
            for (auto it = m_rts.begin(); it != m_rts.end();)
            {
                const uint32_t rtFirst = it->first; // fbp is in 8 KiB pages already
                const uint32_t rtLast = it->first + it->second.pageRows * it->second.fbw;
                if (first < rtLast && last > rtFirst)
                {
                    Frame &f = *m_frame;
                    if (t.bitbltbuf.dbp == it->first * 32u && t.bitbltbuf.dbw == it->second.fbw && t.trxreg.rrw && t.trxreg.rrh)
                    {
                        RtUpload up;
                        up.fbp = it->first;
                        up.fbw = it->second.fbw;
                        up.x = t.trxpos.dsax;
                        up.y = t.trxpos.dsay;
                        up.w = std::min<uint32_t>(t.trxreg.rrw, 2048u);
                        up.h = std::min<uint32_t>(t.trxreg.rrh, 2048u);
                        up.pixels.resize(static_cast<size_t>(up.w) * up.h);
                        const uint32_t psm = it->second.psm;
                        for (uint32_t y = 0; y < up.h; ++y)
                            for (uint32_t x = 0; x < up.w; ++x)
                            {
                                uint32_t v = m_cpu.ReadVram(psm, it->first * 32u, up.fbw, up.x + x, up.y + y);
                                if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
                                    v = ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19) |
                                        ((v & 0x8000u) ? 0x80000000u : 0u);
                                up.pixels[static_cast<size_t>(y) * up.w + x] = v;
                            }
                        f.cmds.push_back({CmdType::RtUpload, static_cast<uint32_t>(f.rtUploads.size())});
                        f.rtUploads.push_back(std::move(up));
                        ++it;
                    }
                    else if (patchTargets() && patchTarget(it->first, it->second, uploadBlocks()))
                    {
                        ++it; // [gta-recomp] the written blocks were copied into the target
                    }
                    else
                    {
                        static int logged = 0; // [gta-recomp] which uploads drop render targets (evening black frames)
                        if (logged < 200 && logDrops())
                        {
                            ++logged;
                            std::fprintf(stderr,
                                         "[gs-hw] upload dbp=%u dbw=%u psm=%u %ux%u at %u,%u (pages %u-%u) drops rt fbp=%u fbw=%u rows=%u "
                                         "(pages %u-%u)\n",
                                         t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.trxreg.rrw, t.trxreg.rrh, t.trxpos.dsax,
                                         t.trxpos.dsay, first, last, it->first, it->second.fbw, it->second.pageRows, rtFirst, rtLast);
                        }
                        f.cmds.push_back({CmdType::RtDrop, static_cast<uint32_t>(f.rtDrops.size())});
                        f.rtDrops.push_back(it->first);
                        it = m_rts.erase(it);
                        erasedRt = true;
                        ++m_rtVersion;
                    }
                }
                else
                {
                    ++it;
                }
            }
            if (erasedRt)
                rebuildRtPageMask();
        }

        // ---- state --------------------------------------------------------------------------------------------
        struct RtInfo
        {
            uint32_t fbw = 1, psm = 0, pageRows = 1;
            uint32_t recentRows = 0; // [gta-recomp] rows drawn since the last trim (shrinkTargets)
        };

        // [gta-recomp] A target grows to the tallest draw ever made into it (VCS clears all of VRAM through FBP 0 at
        // boot: 1472 lines); every 300 frames trim each target to what was drawn in that time, so it stops claiming
        // pages other data lives in (an upload there would drop or rewrite it for nothing).
        void shrinkTargets()
        {
            if (m_frameIndex % 300u != 0u)
                return;
            bool shrunk = false;
            for (auto &[fbp, rt] : m_rts)
            {
                if (rt.recentRows && rt.recentRows < rt.pageRows)
                {
                    if (logDrops())
                        std::fprintf(stderr, "[gs-hw] rt fbp=%u trimmed %u -> %u page rows\n", fbp, rt.pageRows, rt.recentRows);
                    rt.pageRows = rt.recentRows;
                    shrunk = true;
                    ++m_texStateVersion;
                    ++m_rtVersion;
                }
                rt.recentRows = 0;
            }
            if (shrunk)
                rebuildRtPageMask();
        }

        // [gta-recomp] Block (8x8 / 16x8 pixels) position inside a page for each of its 32 blocks, per format; false for
        // formats GSMem::RectBlocks does not know.
        bool blockLayout(uint32_t psm, std::array<std::pair<uint8_t, uint8_t>, 32> &where, uint32_t &bw, uint32_t &bh)
        {
            uint32_t pw, ph;
            pageSize(psm, pw, ph);
            bw = pw / 8u;
            bh = ph / 4u;
            if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
            {
                bw = 16u;
                bh = 8u;
            }
            if (pw / bw * (ph / bh) != 32u)
                return false;
            std::vector<uint16_t> touched;
            for (uint32_t by = 0; by < ph / bh; ++by)
                for (uint32_t bx = 0; bx < pw / bw; ++bx)
                {
                    touched.clear();
                    if (!GSMem::RectBlocks(psm, 0u, pw / 64u, bx * bw, by * bh, bw, bh, touched, nullptr) || touched.size() != 1u ||
                        touched[0] >= 32u)
                        return false;
                    where[touched[0]] = {static_cast<uint8_t>(bx), static_cast<uint8_t>(by)};
                }
            return true;
        }

        // [gta-recomp] PS2X_HW_PATCH_TARGETS=1 turns patchTarget on. Off by default: VCS streams textures into the VRAM
        // around its bloom buffer (FBP 420) every frame - ~6000 small uploads a second - and patching each one costs
        // more than the game frame (3 fps). Doing it right needs lazy patching (dirty blocks resolved only when the
        // target is read); until then overlapped targets are dropped as before.
        static bool patchTargets()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_HW_PATCH_TARGETS");
                return e && *e && *e != '0';
            }();
            return on;
        }

        // [gta-recomp] An upload that overlaps a render target at another base: copy just the blocks it wrote into the
        // target (as the GS would - the rest of the target keeps what was drawn), read back from CPU VRAM in the
        // target's own layout. VCS puts a CLUT inside its bloom buffer and a texture in the Z-buffer area each frame;
        // dropping the whole target there lost the picture. False when the format is not supported (then drop).
        bool patchTarget(uint32_t fbp, const RtInfo &rt, const std::vector<uint16_t> &written)
        {
            std::array<std::pair<uint8_t, uint8_t>, 32> where{};
            uint32_t bw = 0, bh = 0, pw = 0, ph = 0;
            if (!blockLayout(rt.psm, where, bw, bh))
                return false;
            pageSize(rt.psm, pw, ph);
            const uint32_t firstBlock = fbp * 32u, lastBlock = (fbp + rt.pageRows * rt.fbw) * 32u;
            std::vector<uint32_t> perPage(rt.pageRows * rt.fbw, 0u); // bitmask of written blocks per target page
            uint32_t count = 0;
            for (uint16_t b : written)
                if (b >= firstBlock && b < lastBlock)
                {
                    perPage[(b - firstBlock) / 32u] |= 1u << ((b - firstBlock) % 32u);
                    ++count;
                }
            if (!count)
                return true;
            // Large overwrites (VCS: a 512x512 texture into the Z-buffer area every frame, seen through the Z-clear view
            // FBP 280) are dropped as before: reading them back per pixel cost ~200 ms a frame, and a target mostly
            // overwritten has little worth keeping. Small ones (a CLUT inside the bloom buffer) are patched.
            if (count > 256u)
                return false;
            static uint64_t patches = 0, blocks = 0;
            ++patches;
            blocks += count;
            if (logDrops() && (patches & (patches - 1)) == 0) // powers of two
                std::fprintf(stderr, "[gs-hw] patched %llu uploads into targets (%llu blocks; last: fbp %u, %u blocks)\n",
                             static_cast<unsigned long long>(patches), static_cast<unsigned long long>(blocks), fbp, count);
            Frame &f = *m_frame;
            auto emit = [&](uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
                RtUpload up;
                up.fbp = fbp;
                up.fbw = rt.fbw;
                up.x = x;
                up.y = y;
                up.w = w;
                up.h = h;
                up.pixels.resize(static_cast<size_t>(w) * h);
                for (uint32_t yy = 0; yy < h; ++yy)
                    for (uint32_t xx = 0; xx < w; ++xx)
                    {
                        uint32_t v = m_cpu.ReadVram(rt.psm, fbp * 32u, rt.fbw, x + xx, y + yy);
                        if (rt.psm == GS_PSM_CT16 || rt.psm == GS_PSM_CT16S)
                            v = ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19) |
                                ((v & 0x8000u) ? 0x80000000u : 0u);
                        up.pixels[static_cast<size_t>(yy) * w + xx] = v;
                    }
                f.cmds.push_back({CmdType::RtUpload, static_cast<uint32_t>(f.rtUploads.size())});
                f.rtUploads.push_back(std::move(up));
            };
            for (uint32_t pg = 0; pg < perPage.size(); ++pg)
            {
                const uint32_t mask = perPage[pg];
                if (!mask)
                    continue;
                const uint32_t px = (pg % rt.fbw) * pw, py = (pg / rt.fbw) * ph;
                if (mask == 0xFFFFFFFFu)
                {
                    emit(px, py, pw, ph);
                    continue;
                }
                for (uint32_t k = 0; k < 32u; ++k)
                    if (mask & (1u << k))
                        emit(px + where[k].first * bw, py + where[k].second * bh, bw, bh);
            }
            return true;
        }
        static constexpr uint32_t kPages = 512u; // 4 MiB / 8 KiB
        static constexpr size_t kMaxTextures = 3000u;
        static constexpr size_t kMaxMeshes = 12000u; // [gta-recomp] native draws' vertex data (~3-10 KB each)
        // [gta-recomp] HD World dense city views (radius 2-3) exceed 12k cached meshes & 3k textures; PS2X_HW_MAX_MESHES /
        // PS2X_HW_MAX_TEXTURES override the caps (#113, Rule 1 fallback: =12000 / =3000).
        static size_t maxTextures()
        {
            static const size_t limit = [] {
                if (const char *e = std::getenv("PS2X_HW_MAX_TEXTURES"))
                    if (const long v = std::atol(e); v > 0)
                        return static_cast<size_t>(v);
                return size_t(6000u);
            }();
            return limit;
        }
        static size_t maxMeshes()
        {
            static const size_t limit = [] {
                if (const char *e = std::getenv("PS2X_HW_MAX_MESHES"))
                    if (const long v = std::atol(e); v > 0)
                        return static_cast<size_t>(v);
                return size_t(32768u);
            }();
            return limit;
        }

        uint32_t m_scale;
        bool m_nativeFrame = false; // [gta-recomp] GSHwOptions::nativeFrame
        uint32_t m_msaa = 1, m_anisotropy = 0; // [gta-recomp] GSHwOptions
        uint32_t m_helperThreads = 0; // [gta-recomp] PS2X_HW_TEXTURE_HELPERS / PS2X_HW_EARLY_TEXTURES
        uint64_t m_glyphGeneration = 0;        // [gta-recomp] the glyph atlas the executor has (gsHwSetGlyphAtlas)
        std::atomic<rhi::Device *> m_earlyDevice{nullptr}; // [gta-recomp] makeTextureEarly: set by the main thread
        std::mutex m_makeMutex;                             // [gta-recomp] makeTextureEarly's helper threads
        std::condition_variable m_makeCv;
        std::deque<std::shared_ptr<EarlyTexture>> m_makeQueue;
        std::vector<std::thread> m_makers;
        bool m_makeStop = false;
        GSCpuBackend m_cpu;
        // [gta-recomp] Optional PCSX2 texture packs; none of these data are game assets. Never null: an empty pack until
        // gsHwSetTextureReplacements gives one (switchTexturePack)
        std::shared_ptr<render::TextureReplacements> m_replacements =
            std::make_shared<render::TextureReplacements>(std::vector<render::TextureReplacements::Source>{});
        uint64_t m_packGeneration = 0;
        bool m_blockCompression = true; // the device's, for every pack
        uint64_t m_videoMemory = 0;     // [gta-recomp] the device's memory (the packs' cache)
        uint8_t *m_textureVram = nullptr;
        std::vector<uint8_t> m_replacementHashBytes;
        std::vector<uint32_t> m_replacementScratch;
        std::unordered_set<std::string> m_texturesDumped; // [gta-recomp] VCS_TEXTURE_DUMP: names written this run
        std::unordered_map<uint64_t, uint32_t> m_replacementAliases;
        std::unordered_map<uint64_t, size_t> m_replacementSizes;
        std::unordered_map<uint32_t, bool> m_replacementStochastic;
        std::unordered_map<uint32_t, std::shared_ptr<EarlyTexture>> m_pendingReplacementStochastic;
        size_t m_replacementBytes = 0;
        GSTransferCommand m_transfer{};
        std::unique_ptr<Frame> m_frame;
        uint64_t m_frameIndex = 0;
        uint32_t m_pageGen[kPages]{};
        uint64_t m_pageWriteSeq[kPages]{};
        uint64_t m_writeSeq = 1ull;
        bool pagesUntouched(uint32_t first, uint32_t last, uint64_t seq) const
        {
            const uint32_t hi = std::min(last, kPages);
            for (uint32_t p = first; p < hi; ++p)
                if (m_pageWriteSeq[p] != seq)
                    return false;
            return true;
        }
        static constexpr size_t kUploadTableSize = 8192u;
        struct UploadRecord // [gta-recomp] last whole-transfer upload per destination (see UploadImage)
        {
            bool valid = false;
            uint32_t pages = 0;
            uint64_t key = 0;
            uint64_t hash = 0;
            uint32_t first = 0;
            uint64_t writeSeq = 0;
        };
        std::vector<UploadRecord> m_fastUploads = std::vector<UploadRecord>(kUploadTableSize);
        std::unordered_map<uint64_t, UploadRecord> m_uploads;
        struct UploadInfo // [gta-recomp] last whole upload per base pointer (content-keyed textures)
        {
            uint64_t hash = 0;
            uint64_t writeSeq = 0;
            uint32_t dbw = 0, dpsm = 0, x = 0, y = 0, w = 0, h = 0, first = 0, pages = 0;
            uint32_t raster = 0; // [gta-recomp] the game's raster it sent (RAM address), 0 unknown
            bool valid = false;
        };
        uint64_t m_texNamed = 0, m_texUnnamed = 0; // [gta-recomp] textures made, by whether their raster is known
        uint64_t m_bindCalls = 0, m_bindRepeats = 0, m_bindLookups = 0, m_bindLookupHits = 0; // [gta-recomp] PS2X_HW_UPSTATS
        struct UploadAtTable // [gta-recomp][sa] indexed lookup for latest/origin uploads by base pointer
        {
            std::vector<UploadInfo> flat = std::vector<UploadInfo>(kBlocks);
            std::unordered_map<uint32_t, UploadInfo> overflow;

            const UploadInfo *find(uint32_t bp) const
            {
                if (bp < kBlocks)
                    return flat[bp].valid ? &flat[bp] : nullptr;
                auto it = overflow.find(bp);
                return (it != overflow.end() && it->second.valid) ? &it->second : nullptr;
            }
            UploadInfo &get(uint32_t bp)
            {
                if (bp < kBlocks)
                {
                    flat[bp].valid = true;
                    return flat[bp];
                }
                UploadInfo &u = overflow[bp];
                u.valid = true;
                return u;
            }
            void erase(uint32_t bp)
            {
                if (bp < kBlocks)
                    flat[bp].valid = false;
                else
                    overflow.erase(bp);
            }
        };
        UploadAtTable m_uploadAt;
        UploadAtTable m_uploadAtOrigin; // [gta-recomp][sa] (0,0) upload displaced by a non-origin transfer at the same dbp

        static bool texKeyAnyAddress() // [gta-recomp][sa] VCS_TEXKEY_ANYADDR=0 restores tbp0 in content keys
        {
            static const bool on = [] {
                const char *e = std::getenv("VCS_TEXKEY_ANYADDR");
                return !(e && e[0] == '0');
            }();
            return on;
        }
        static bool originUploads() // [gta-recomp][sa] VCS_TEXKEY_ORIGIN=0 disables origin preservation
        {
            static const bool on = [] {
                const char *e = std::getenv("VCS_TEXKEY_ORIGIN");
                return !(e && e[0] == '0');
            }();
            return on;
        }

        struct ContentUploadMatch
        {
            bool exact = false;
            bool matched = false;
            uint32_t raster = 0;
            const UploadInfo *upload = nullptr;
        };

        ContentUploadMatch matchUploadCandidate(const UploadInfo *up, const GSTex0Reg &t, uint16_t texW, uint16_t texH,
                                                uint32_t first, uint32_t last, bool allowCrossFormat) const
        {
            ContentUploadMatch out{};
            if (!up)
                return out;
            const UploadInfo &u = *up;
            if (u.x != 0u || u.y != 0u || first < u.first || last > u.first + u.pages || !pagesUntouched(first, last, u.writeSeq))
                return out;
            out.raster = u.raster;
            if (u.dpsm == t.psm && u.dbw == t.tbw && u.w >= texW && u.h >= texH)
            {
                out.exact = true;
                out.matched = true;
                out.upload = up;
                return out;
            }
            if (!allowCrossFormat)
                return out;
            static const bool bindMemoBits = [] {
                const char *e = std::getenv("PS2X_HW_BINDMEMO_BITS");
                return !(e && e[0] == '0');
            }();
            const uint64_t uBits = uint64_t(u.w) * u.h * transferBitsPerPixel(u.dpsm);
            const uint64_t tBits = uint64_t(texW) * texH * transferBitsPerPixel(t.psm);
            if (!bindMemoBits || (tBits != 0u && uBits >= tBits))
            {
                out.exact = false;
                out.matched = true;
                out.upload = up;
            }
            return out;
        }

        ContentUploadMatch matchContentUpload(const GSTex0Reg &t, uint16_t texW, uint16_t texH, // [gta-recomp][sa]
                                                uint32_t first, uint32_t last, bool allowCrossFormat) const
        {
            ContentUploadMatch m = matchUploadCandidate(m_uploadAt.find(t.tbp0), t, texW, texH, first, last, allowCrossFormat);
            if (m.matched || !originUploads())
                return m;
            ContentUploadMatch orig = matchUploadCandidate(m_uploadAtOrigin.find(t.tbp0), t, texW, texH, first, last, allowCrossFormat);
            if (orig.raster && !m.raster)
                m.raster = orig.raster;
            if (orig.matched)
                return orig;
            return m;
        }

        static uint64_t contentUploadMix(uint64_t base, const ContentUploadMatch &m)
        {
            const UploadInfo &u = *m.upload;
            if (m.exact)
                return mix64(mix64(base ^ 0xC0FFEEull, u.hash), u.w | (uint64_t(u.h) << 16));
            return mix64(mix64(base ^ 0xC0FFEE77ull, u.hash),
                         u.dpsm | (uint64_t(u.dbw) << 8) | (uint64_t(u.w) << 16) | (uint64_t(u.h) << 32));
        }
        uint64_t m_skippedUploads = 0;
        std::unordered_map<uint64_t, uint64_t> m_texLru;  // key -> last frame used
        struct MeshLruEntry
        {
            uint64_t frame = 0;
            uint32_t worldVerts = 0;
        };
        std::unordered_map<uint64_t, MeshLruEntry> m_meshLru; // [gta-recomp] native draws' meshes: key -> last frame + world size
        uint64_t m_worldArenaVerts = 0;
        std::unordered_map<uint32_t, RtInfo> m_rts;       // fbp -> extent (game thread's view)
        std::array<uint64_t, kPages / 64u> m_rtPageMask{};
        bool m_rtOverflow = false;
        bool m_cpuTransferDirty = false;
        struct TexBindInput // [gta-recomp] bindTexture cache (see there)
        {
            uint64_t version;
            uint32_t tbp0, cbp;
            uint16_t w, h;
            uint8_t tbw, psm, cpsm, csm, csa, ta0, ta1, aem;
        };
        uint64_t m_texStateVersion = 1;
        TexBindInput m_bindIn{};
        HwState m_bindOut{};
        bool m_bindResult = false, m_bindCacheValid = false;
        uint64_t m_bindTouchedFrame = 0;
        struct BindMemo // [gta-recomp] bindTexture's second level
        {
            TexBindInput in{};
            uint64_t deps = 0, texKey = 0, touchedFrame = 0;
            uint32_t rtFbp = 0;
            uint16_t rtOx = 0, rtOy = 0;
            uint8_t texIsRt = 0;
            bool result = false, valid = false;
        };
        static constexpr size_t kBindMemoWays = 4u;
        static constexpr size_t kBindMemoSets = 2048u;
        static constexpr size_t kBindMemoSize = kBindMemoWays * kBindMemoSets;
        std::vector<BindMemo> m_bindMemo = std::vector<BindMemo>(kBindMemoSize);
        uint64_t m_rtVersion = 1;    // [gta-recomp] the render targets (m_rts) changed: bindTexture's memo
        uint64_t m_texEvictions = 0; // [gta-recomp] evictTextures ran: bindTexture's memo
        uint64_t m_bindMemoHits = 0, m_bindMemoMisses = 0;
        PendingDeque<PendingUpload> m_pendingUploads;     // [gta-recomp] lazy uploads, in submission order
        struct TexTouchSlot
        {
            uint64_t key = 0;
            uint64_t frame = 0;
        };
        std::array<TexTouchSlot, 1024u> m_texTouchMemo{};
        void touchTextureLru(uint64_t key)
        {
            if (m_frameIndex != 0ull)
            {
                TexTouchSlot &slot = m_texTouchMemo[(key ^ (key >> 16)) & 1023u];
                if (slot.key == key && slot.frame == m_frameIndex)
                    return;
                slot.key = key;
                slot.frame = m_frameIndex;
            }
            m_texLru[key] = m_frameIndex;
        }
        uint32_t m_gifSlotPins[ps2_upload_cache::kGifSlots]{};
        uint64_t m_deferPinned = 0, m_deferCopied = 0;
        uint64_t m_pendingFrontId = 0;                    // id of m_pendingUploads.front()
        std::vector<uint16_t> m_blockPending = std::vector<uint16_t>(kBlocks, 0u); // queued uploads touching each block
        std::vector<uint64_t> m_blockLastWriter = std::vector<uint64_t>(kBlocks, UINT64_MAX); // latest queued writer per block
        static constexpr uint64_t kMultiWriter = UINT64_MAX - 1ull;
        std::vector<uint64_t> m_soleBlockWriter = std::vector<uint64_t>(kBlocks, UINT64_MAX);
        std::vector<uint64_t> m_dbpLastPending = std::vector<uint64_t>(kBlocks, UINT64_MAX);
        std::vector<std::vector<uint64_t>> m_blockWriters = std::vector<std::vector<uint64_t>>(kBlocks); // their ids
        // ids of every queued upload touching each block, also after a later one overwrote it completely (m_blockWriters
        // forgets those) - materializeBlocks' index; ids of uploads no longer queued are pruned when met
        std::vector<std::vector<uint64_t>> m_blockUploads = std::vector<std::vector<uint64_t>>(kBlocks);
        std::vector<uint16_t> m_scratchWork;
        std::vector<size_t> m_scratchTakeList;
        std::vector<uint16_t> m_scratchRead;
        std::vector<uint32_t> m_touchedStamp = std::vector<uint32_t>(kBlocks, 0u);
        uint32_t m_touchedGen = 0;
        struct ClutRepeatState
        {
            bool valid = false;
            uint64_t dataHash = 0;
            uint32_t psm = 0, cbp = 0, cpsm = 0, csm = 0, csa = 0, cld = 0, clutReg = 0, rrw = 0, rrh = 0;
        } m_lastClut;
        static constexpr size_t kMeshSeenSize = 32768u;
        std::vector<uint64_t> m_meshSeen = std::vector<uint64_t>(kMeshSeenSize, 0ull);
        static constexpr size_t kMergeRingSize = 131072u; // power-of-two flat set replacing unordered_set node churn
        std::vector<uint64_t> m_mergeRing = std::vector<uint64_t>(kMergeRingSize, 0ull);
        size_t m_mergeRingCount = 0;
        bool m_mergeRingHasZero = false;
        bool isMergeParticipant(uint64_t key) const
        {
            if (key == 0ull)
                return m_mergeRingHasZero;
            size_t idx = static_cast<size_t>(mix64(key, 0ull) & (kMergeRingSize - 1u));
            while (const uint64_t cur = m_mergeRing[idx])
            {
                if (cur == key)
                    return true;
                idx = (idx + 1u) & (kMergeRingSize - 1u);
            }
            return false;
        }
        uint64_t m_lastMergeKey[2]{0ull, 0ull};
        uint32_t m_lastMergeKeyIdx = 0;
        void noteMergeParticipant(uint64_t key)
        {
            static const bool safeMergeRing = [] {
                const char *e = std::getenv("PS2X_HW_MERGE_RING_SAFE");
                return !(e && e[0] == '0');
            }();
            if (key == 0ull)
            {
                m_mergeRingHasZero = true;
                return;
            }
            if (key == m_lastMergeKey[0] || key == m_lastMergeKey[1])
                return;
            if (m_mergeRingCount >= 65536u)
            {
                if (safeMergeRing)
                {
                    // [gta-recomp] Keep merge-participant tracking for keys still resident in m_meshLru on rollover
                    // and reset the 2-entry fast cache so HasCachedMesh() never hits falsely on a merged part.
                    std::vector<uint64_t> keep;
                    keep.reserve(std::min<size_t>(m_meshLru.size(), 49152u));
                    for (const uint64_t k : m_mergeRing)
                    {
                        if (k != 0ull && m_meshLru.find(k) != m_meshLru.end())
                        {
                            keep.push_back(k);
                            if (keep.size() >= 49152u)
                                break;
                        }
                    }
                    const bool keepZero = m_mergeRingHasZero && m_meshLru.find(0ull) != m_meshLru.end();
                    std::fill(m_mergeRing.begin(), m_mergeRing.end(), 0ull);
                    m_mergeRingCount = 0;
                    m_mergeRingHasZero = keepZero;
                    m_lastMergeKey[0] = 0ull;
                    m_lastMergeKey[1] = 0ull;
                    for (const uint64_t k : keep)
                    {
                        size_t kIdx = static_cast<size_t>(mix64(k, 0ull) & (kMergeRingSize - 1u));
                        while (m_mergeRing[kIdx] != 0ull)
                            kIdx = (kIdx + 1u) & (kMergeRingSize - 1u);
                        m_mergeRing[kIdx] = k;
                        ++m_mergeRingCount;
                    }
                }
                else
                {
                    std::fill(m_mergeRing.begin(), m_mergeRing.end(), 0ull);
                    m_mergeRingCount = 0;
                    m_mergeRingHasZero = false;
                }
            }
            m_lastMergeKey[m_lastMergeKeyIdx] = key;
            m_lastMergeKeyIdx ^= 1u;
            size_t idx = static_cast<size_t>(mix64(key, 0ull) & (kMergeRingSize - 1u));
            while (const uint64_t cur = m_mergeRing[idx])
            {
                if (cur == key)
                    return;
                idx = (idx + 1u) & (kMergeRingSize - 1u);
            }
            m_mergeRing[idx] = key;
            ++m_mergeRingCount;
        }
        uint64_t m_clutSkipRepeat = 0;
        uint64_t m_meshHits = 0, m_meshPromoted = 0, m_meshTransientFirstSeen = 0, m_meshEvicts = 0;
        uint64_t m_meshWorldMiss = 0, m_meshLitMiss = 0;
        std::vector<uint32_t> m_wantStamp = std::vector<uint32_t>(kBlocks, 0u);
        uint32_t m_wantGeneration = 0;
        std::vector<uint8_t> m_scratchTake;
        size_t m_pendingBytes = 0;
        uint64_t m_lazyDeferred = 0, m_lazyWritten = 0, m_lazyDropped = 0;
        uint64_t m_clutFromUpload = 0, m_clutVerifySame = 0, m_clutVerifyDiffer = 0; // [gta-recomp] loadClutFromQueuedUpload
        uint64_t m_decodeFromUpload = 0, m_decodeVerifySame = 0, m_decodeVerifyDiffer = 0; // [gta-recomp] decodeFromQueuedUpload
        uint64_t m_decodeCrossFormat = 0, m_decodeFromVram = 0, m_decodeFast = 0;
        std::vector<int32_t> m_scratchPixelAt; // decodeFromQueuedUpload: upload pixel index by VRAM address
        uint64_t m_lazyWhy[4]{}; // what forced queued uploads out: clut load, texture decode, direct upload, other
        std::vector<DepthEntry> m_depthBufs; // zbp -> format / width (typically 1..4 entries)
        size_t m_lastDepthIdx = SIZE_MAX;
        DepthInfo &ensureDepthBuffer(uint32_t zbp)
        {
            if (m_lastDepthIdx < m_depthBufs.size() && m_depthBufs[m_lastDepthIdx].zbp == zbp)
                return m_depthBufs[m_lastDepthIdx].info;
            for (size_t i = 0; i < m_depthBufs.size(); ++i)
            {
                if (m_depthBufs[i].zbp == zbp)
                {
                    m_lastDepthIdx = i;
                    return m_depthBufs[i].info;
                }
            }
            m_lastDepthIdx = m_depthBufs.size();
            m_depthBufs.push_back({zbp, DepthInfo{}});
            return m_depthBufs.back().info;
        }

        std::mutex m_queueMutex;
        std::condition_variable m_queueCv;
        std::deque<std::unique_ptr<Frame>> m_queue;
        std::vector<std::unique_ptr<Frame>> m_freeFrames; // executed frames for reuse (m_queueMutex)

        // main thread
        std::unique_ptr<RhiExecutor> m_rhi; // [gta-recomp] the renderer (D3D11)
        uint64_t m_executedFrames = 0;
        uint32_t m_loggedTransfers = 0, m_loggedTextures = 0;
        bool m_dumped = false;
        bool m_f12Down = false; // [gta-recomp]
        bool m_dumpPending = false; // [gta-recomp] F12 / PS2X_HW_DUMP waiting for a frame with draws
        int m_dumpBatchesLeft = 0;  // [gta-recomp] PS2X_HW_DUMP_BATCHES
        uint32_t m_3dHistory = ~0u; // [gta-recomp] showing3d: had3d of the last 32 frames, newest in bit 0
        std::atomic<bool> m_showing3d{true}; // main thread writes, the game thread's Submit reads
        std::atomic<bool> m_shownWide{true}; // [gta-recomp] the displayed picture's shape: the presented one (showing3d)
        bool m_menuShown = false;            // [gta-recomp] 4:3 because of the game's menu (decideShape)
        bool m_everHad3d = false;            // [gta-recomp] gameplay / flyover 3D seen at least once (decideShape)
        // [gta-recomp][sa] gsHwLastBatchBlank: display state of the last executed batch
        bool m_haveLastShown = false;
        bool m_lastShownFromRt = false;
        uint32_t m_lastShownDisp[5]{};
        uint64_t m_lastShownRegs[15]{};

        static bool frameDrewNothing(const Frame &fr)
        {
            return fr.cmds.empty() && fr.draws.empty() && fr.nativeDraws.empty() && fr.clears.empty() &&
                   fr.depthFills.empty() && fr.rtUploads.empty() && fr.rtDrops.empty() && fr.textures.empty() &&
                   fr.cpuDisplay.empty();
        }

        // 3D or not over the last 32 frames (the game draws 3D in every other VBlank at 30 fps): 3D in 4 or more of them
        // shows 3D, none shows 2D, in between keeps the current shape (fades, loading flashes).
        // [gta-recomp] Decided per frame when it is executed, from all of it: the game's menu over no 3D (the pause menu)
        // is 4:3 at once, and the first 3D frame after it wide at once (half a second of the menu's backdrop stretched
        // on the way in and four frames of the game squashed into 4:3 on the way out before; PS2X_HW_MENU_SWITCH=0: the
        // history alone, as before).
        void decideShape(Frame &frame)
        {
            static const bool menuSwitch = [] {
                const char *e = std::getenv("PS2X_HW_MENU_SWITCH");
                return !(e && e[0] == '0');
            }();
            static const bool fadeShape = [] {
                const char *e = std::getenv("PS2X_HW_FADE_SHAPE");
                return !(e && e[0] == '0');
            }();
            if (frame.had3d)
                m_everHad3d = true;
            m_3dHistory = (m_3dHistory << 1) | (frame.had3d ? 1u : 0u);
            if (menuSwitch && frame.menu && !frame.had3d)
            {
                m_3dHistory = 0u;
                m_menuShown = true;
            }
            else if (frame.had3d && ((menuSwitch && m_menuShown) || (fadeShape && !m_showing3d)))
                m_3dHistory = ~0u;
            const int n = std::popcount(m_3dHistory);
            if (n >= 4)
            {
                m_showing3d = true;
                m_menuShown = false;
            }
            else if (n == 0)
            {
                // [gta-recomp] Gameplay transitions (interior doors, cutscene fades, side-mission starts such as
                // Vigilante) clear 3D for 1-2+ s without pause menu / loading screen; keep widescreen whenever 3D has
                // started and neither pause menu nor loading screen is open. PS2X_HW_FADE_SHAPE=0 restores the old check.
                if (!fadeShape || frame.menu || !m_everHad3d)
                    m_showing3d = false;
            }
            frame.shown = m_showing3d.load(std::memory_order_relaxed) ? 1 : 0;
        }

    public:
        bool showing3d() const override { return m_shownWide.load(std::memory_order_relaxed); }

        bool waitQueuedFrame(uint32_t maxWaitUs) override
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            if (!m_queue.empty())
                return true;
            if (maxWaitUs == 0u)
                return false;
            return ps2x::waitFor(m_queueCv, lock, std::chrono::microseconds(maxWaitUs), [&] { return !m_queue.empty(); });
        }

        // [gta-recomp] The recording side's guess whether the frame is shown wide, for the draws squeezed into the
        // buffer itself (the HUD layer's squeeze waits for decideShape): m_showing3d when the frame first asks, kept for
        // the whole frame.
        bool frameWide()
        {
            Frame &f = *m_frame;
            if (f.wide3d < 0)
                f.wide3d = m_showing3d.load(std::memory_order_relaxed) ? 1 : 0;
            return f.wide3d != 0;
        }
        std::string lastFrameInfo() const override
        {
            std::lock_guard<std::mutex> lock(m_infoMutex);
            return m_lastInfo;
        }
        mutable std::mutex m_infoMutex; // [gta-recomp] lastFrameInfo
        std::string m_lastInfo;
    };
}

std::unique_ptr<GSHwBackendHandle> makeHwRasterBackend(const GSHwOptions &options)
{
    return std::make_unique<HwBackend>(options);
}

std::string gsHwDrawSourceReport(bool reset) // [gta-recomp]
{
    std::lock_guard<std::mutex> lock(g_drawSourcesMutex);
    return g_drawSources.report(reset);
}

bool gsHwWaitQueuedFrame(uint32_t maxWaitUs)
{
    GSHwPresenter *hw = g_activeHwBackend.load(std::memory_order_acquire);
    return hw && hw->waitQueuedFrame(maxWaitUs);
}
