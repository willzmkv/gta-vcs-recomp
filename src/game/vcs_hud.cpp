// VCS 2D at the RenderWare level (docs/NATIVE_PORT_ROADMAP.md milestone 3 step 2): the HUD, text, radar and menus as
// the game hands them to RenderWare's Im2D, before they become GS packets. See docs/game-internals.md 6f.
//
// Im2D (FUN_002fbe08 / FUN_002fbe68) takes 16-byte vertices: u, v (u16 fractions), RGBA (bytes), x, y (s16 pixels in
// 640x448), z (u32; the HUD's is 0xfffffe, the far plane). The game's 2D pass (FUN_0021f348) draws the sky and clouds,
// renders the radar map off screen, then calls CHud::Draw (FUN_0031c628), inside which every HUD element is drawn, then
// the message / text functions (FUN_001676c8, FUN_00396670 ...).
//
// HUD context: from CHud::Draw's entry to the end of the frame (the display-list kick). Inside it, primitives drawn with
// RenderWare's depth test off (RwRenderStateSet ZTESTENABLE = 0: the GS's ZTST ALWAYS) and not at the far plane get its
// z - the weapon icon comes through a sprite routine (0x3a07a8) at z 0x4dcc3, so the renderer's widescreen placement
// (far plane = HUD) left it out, at the 4:3 position on a 16:9 picture. Without a depth test the z changes nothing
// else; depth-tested HUD draws keep theirs (the radar map is masked to its circle by depth). VCS_HUD_RW=0 turns it off.
//
// Native HUD (docs/NATIVE_RENDERER.md "HUD layer"): the HUD context's primitives are collected per frame, grouped into
// elements and anchored (resolveAnchors); at the frame kick their vertex positions go to the renderer, which asks
// classify() about each 2D primitive it gets. Named ones are squeezed towards their anchor in widescreen (HUD "Screen
// edges"; otherwise all to the middle) and drawn over the picture at the window's size (VCS_HUD_NATIVE=0: into the
// frame buffer as before). VCS_TRACE_HUDKEY=<n> logs n primitives that were not found; VCS_TRACE_HUDANCHOR=<n> the
// elements and their anchors for n frames.
//
// VCS_TRACE_IM2D=<n>: log n Im2D calls (caller, primitive, vertex count, the first vertices' raw words) and markers at
// the 2D pass's calls (VCS_TRACE_IM2D_MARKERS=<1..6>), from 30 s on.
#include "game/vcs_hud.h"
#include "game/vcs_executions.h"
#include "game/vcs_splash.h"
#include "game/vcs_hook.h"

#include "game/vcs_trainer.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_hw.h"
#include "runtime/ps2_render_worker.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <unordered_map>
#include <vector>
#include "runtime/ps2_host_std.h"

namespace vcs
{
    namespace
    {
        constexpr uint32_t kIm2DRender = 0x002FBE08u;        // (prim, vertices, count): RwIm2DRenderPrimitive
        constexpr uint32_t kIm2DRenderIndexed = 0x002FBE68u; // (prim, vertices, count, indices, indexCount)
        constexpr uint32_t kHudDraw = 0x0031C628u;           // CHud::Draw
        constexpr uint32_t kHudAfterFade = 0x0031CA80u;      // CHud::DrawAfterFade (subtitles, mission titles over fades)
        constexpr uint32_t kHudZ = 0x00FFFFFEu;              // the HUD's Im2D z (the far plane)
        constexpr uint32_t kPacketEnd = 0x00520FA8u;         // the display list's write pointer (FUN_002FB690)
        constexpr uint32_t kRenderStateSet = 0x00175198u;    // RwRenderStateSet(state, value); 6 = rwRENDERSTATEZTESTENABLE

        PS2Runtime::RecompiledFunction g_origRender = nullptr, g_origRenderIndexed = nullptr, g_origHudDraw = nullptr,
                                       g_origHudAfterFade = nullptr, g_origRenderStateSet = nullptr;
        bool g_inHud = false;    // game thread
        bool g_inMenu = false;   // the frontend's draw (FUN_003b53f8) to the frame kick; game thread
        constexpr uint32_t kMenuDraw = 0x003B53F8u; // the frontend / pause menu's draw, called from FUN_0021f7d8
        PS2Runtime::RecompiledFunction g_origMenuDraw = nullptr;
        // the loading screen (FUN_0021E170, GTA's LoadingScreen: splash, text, progress bar, its own frame) to the frame
        // kick; laid out like a menu (game-internals.md 6f)
        constexpr uint32_t kLoadingScreen = 0x0021E170u;
        bool g_inLoading = false; // game thread
        PS2Runtime::RecompiledFunction g_origLoadingScreen = nullptr;
        bool g_zTest = true;     // RenderWare's ZTESTENABLE as the game last set it (off: the GS's ZTST ALWAYS)

        // What the HUD is drawing (game-internals.md 6f "Radar and text"), for the anchoring below. Set at the entry of
        // the routines (hooks work before the original only - AGENTS.md rule 2): the radar from its entry to the entry
        // of whatever CHud::Draw calls after it; a text line from the font's render to its glyph batch.
        constexpr uint32_t kRadarDraw = 0x00321500u;  // CHud's radar: map tiles (huge quads, scissored), ring, blips
        constexpr uint32_t kAfterRadar[] = {0x00113D50u, 0x00321758u, 0x002DFE10u}; // CHud::Draw's next call on each path
        constexpr uint32_t kFontRender = 0x00261BE8u; // font render(font, string, x, y, colour, rect, ...): every line
        constexpr uint32_t kGlyphBatch = 0x003DFE24u; // Im2D's return address in the font's glyph batch (FUN_003dfdd8)
        PS2Runtime::RecompiledFunction g_origRadarDraw = nullptr, g_origFontRender = nullptr;
        PS2Runtime::RecompiledFunction g_origAfterRadar[3] = {};
        bool g_inRadar = false;      // game thread
        bool g_textCentred = false;  // the line being printed is centred across the screen; game thread
        int g_traceAnchors = 0;      // VCS_TRACE_HUDANCHOR=<frames>

        // The scope / camera / binocular mask (game-internals.md 6f "Scope mask"): the 2D pass FUN_0021f348 fills black
        // side bars rect(0, 240 - s1) and rect(240 + s1, 480) (s1 210: 30 units each) through FUN_003e0b10(rect, colour,
        // 1) - returns 0x21f6f0 / 0x21f728 -, before CHud::Draw draws the scope itself. In widescreen both the bars and the
        // scope are squeezed into the middle 4:3 and clipped there, so the 3D world showed in the strips beside it. The
        // bars are made to reach the screen edges: drawn unsqueezed (Stretch) from the edge to where the squeezed bar
        // ends. VCS_SCOPE_FILL=0: as before.
        constexpr uint32_t kRectFill = 0x003E0B10u;
        constexpr uint32_t kMaskLeftReturn = 0x0021F6F0u, kMaskRightReturn = 0x0021F728u;
        PS2Runtime::RecompiledFunction g_origRectFill = nullptr;
        std::atomic<float> g_squeeze{1.0f}; // the HUD's squeeze in widescreen ((4:3) / aspect; 1: none)
        bool g_maskBar = false;             // the next Im2D call is a mask bar (game thread)

        // The tunnel vision of GON_C3 "Purple Haze" (SET_TUNNEL_VISION_INTENSITY; game-internals.md 6f "Tunnel vision"):
        // CHud::Draw's first call, FUN_00323fe8, lays the haze over the picture as eight quarter-screen sprites (two
        // layers of four, through the sprite routine FUN_003dff80, whose Im2D call returns to 0x3dffc0 with its own
        // return address at sp + 8). Quarter screens are not full-width draws, so in widescreen they were grouped into
        // one HUD element - with every HUD element they touch - and kept at 4:3 in the middle: the haze left the sides
        // of the picture clear and pulled the clock and the weapon in from the screen edge (GitHub issue 93). They are a
        // screen effect: drawn unsqueezed and never grouped. VCS_HAZE_FILL=0: as before.
        constexpr uint32_t kSpriteUvReturn = 0x003DFFC0u;
        constexpr uint32_t kSpriteReturn = 0x003A07A8u;
        constexpr uint32_t kScopeDraw = 0x00323018u; // [kScopeDraw, kTunnelVision): scope / viewfinder (CHud::Draw)
        constexpr uint32_t kTunnelVision = 0x00323FE8u, kTunnelVisionEnd = 0x0032437Cu;
        bool g_hazeFill = true;
        bool g_scopeFill = true; // VCS_SCOPE_FILL=0 keeps scope mask side bars at 4:3
        bool g_scopeHud = true;  // VCS_SCOPE_HUD=0 keeps old Union-Find grouping on scope quads
        bool g_scopeRect = false; // the next Im2D call is a rectFill from FUN_00323018 (game thread)
        uint32_t guestCaller(const uint8_t *rdram, R5900Context *ctx, uint32_t spOff)
        {
            const uint32_t sp = GPR_U32(ctx, 29) & 0x01FFFFFFu;
            uint32_t caller = 0;
            if (sp + spOff + 4u <= 0x02000000u)
                std::memcpy(&caller, rdram + sp + spOff, 4);
            return caller;
        }

        // one window for all trace lines: from 30 s after the hooks went in, VCS_TRACE_IM2D lines in total
        auto g_traceStart = ps2x::hostNow();
        int g_traceLeft = 0;
        int g_traceDelay = 30; // VCS_TRACE_IM2D_DELAY=<s>
        bool traceNow()
        {
            if (g_traceLeft <= 0 || ps2x::hostNow() - g_traceStart < std::chrono::seconds(g_traceDelay))
                return false;
            --g_traceLeft;
            return true;
        }

        void trace(uint8_t *rdram, R5900Context *ctx, bool indexed)
        {
            if (!traceNow())
                return;
            const uint32_t verts = GPR_U32(ctx, 5) & PS2_RAM_MASK;
            std::fprintf(stderr, "[im2d] %s ra %08x prim %u n %u%s%s", indexed ? "idx" : "prim", GPR_U32(ctx, 31), GPR_U32(ctx, 4),
                         GPR_U32(ctx, 6), g_inHud ? " hud" : "", indexed ? "" : "\n");
            if (indexed)
                std::fprintf(stderr, " indices %u\n", GPR_U32(ctx, 8));
            // VCS_TRACE_IM2D_STACK=1: the return addresses on the guest stack (words in the code range right after a
            // JAL / JALR) - who called the 2D routine
            static const bool stack = std::getenv("VCS_TRACE_IM2D_STACK") != nullptr;
            if (stack)
            {
                const uint32_t sp = GPR_U32(ctx, 29) & PS2_RAM_MASK;
                std::fprintf(stderr, "[im2d]   stack:");
                for (uint32_t off = 0; off < 0x400u && sp + off + 4u <= PS2_RAM_SIZE; off += 4u)
                {
                    uint32_t w;
                    std::memcpy(&w, rdram + sp + off, 4);
                    if (w < 0x00100008u || w >= 0x00480000u || (w & 3u))
                        continue;
                    uint32_t call;
                    std::memcpy(&call, rdram + w - 8u, 4);
                    const bool jal = (call >> 26) == 0x03u, jalr = (call >> 26) == 0u && (call & 0x3Fu) == 0x09u;
                    if (jal || jalr)
                        std::fprintf(stderr, " +%x:%08x", off, w);
                }
                std::fprintf(stderr, "\n");
            }
            for (uint32_t q = 0; q < 4u; ++q)
            {
                uint32_t w[4];
                float f[4];
                std::memcpy(w, rdram + verts + q * 16u, 16);
                std::memcpy(f, w, 16);
                std::fprintf(stderr, "[im2d]   +%02x %08x %08x %08x %08x  (%g %g %g %g)\n", q * 16u, w[0], w[1], w[2], w[3], f[0], f[1],
                             f[2], f[3]);
            }
        }

        struct Marker
        {
            uint32_t address;
            const char *name;
            PS2Runtime::RecompiledFunction original;
        };
        Marker g_markers[] = {{0x001676C8u, "after1", nullptr}, {0x00396670u, "after2", nullptr}, {0x003AEE80u, "after3", nullptr},
                              {0x002A9708u, "after4", nullptr}, {0x0025CD98u, "after5", nullptr}};

        template <int I>
        PS2_GUEST_CC void marker(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (traceNow())
                std::fprintf(stderr, "[im2d] --- %s (%08x)\n", g_markers[I].name, g_markers[I].address);
            g_markers[I].original(rdram, ctx, runtime);
        }

        // ---- Per-element anchoring (widescreen, HUD "Screen edges"; see the top) ----
        enum class Part : uint8_t
        {
            Other,       // anchored by where its element sits
            Radar,       // always the left edge
            CentredText, // a line centred across the screen (subtitles, mission text, stunt results): always the middle
            MaskBar,     // a scope mask's side bar, widened to the screen edge: unsqueezed (Stretch)
            Screen,      // a piece of a screen effect (the tunnel vision's quarters): unsqueezed (Stretch)
            Scope,       // sniper / camera / binoculars scope (FUN_00323018): centred, never grouped with HUD
        };
        struct Prim
        {
            float x0, y0, x1, y1;        // bounding box, 640x448 pixels
            uint32_t firstKey, keyCount; // into g_primKeys
            bool menu = false;           // drawn by the frontend (stays in the middle)
            Part part = Part::Other;
        };
        std::atomic<bool> g_anchoring{false};            // HUD primitives are captured and classified (updateClassifier)
        std::atomic<bool> g_edges{false};                // anchored to the screen edges (else all to the middle)
        std::atomic<bool> g_hooked{false}, g_layer{false}; // the HUD context is known; the native HUD layer is on
        std::atomic<uint32_t> g_hudDraws{0};                // CHud::Draw calls let through (Hide HUD's check)
        std::vector<Prim> g_prims;                       // this frame's HUD primitives (one per Im2D call); game thread
        std::vector<uint32_t> g_primKeys;                // their vertex positions (positionKey)
        using AnchorMap = std::unordered_map<uint32_t, uint8_t>;
        // the kicked frame's vertex positions -> anchor: built here at the kick, handed to the GS side (the render worker,
        // runtime/ps2_render_worker.h) in order with the frame's display list, read there by classify
        std::shared_ptr<const AnchorMap> g_anchors = std::make_shared<AnchorMap>();
        int g_traceKeys = 0;                             // VCS_TRACE_HUDKEY=<n>

        uint32_t positionKey(int x, int y) { return uint32_t(uint16_t(x)) | (uint32_t(uint16_t(y)) << 16); } // whole pixels

        // Full-width Im2D drawn outside the HUD context - the sky's fill in the 2D pass when the camera looks up: one quad
        // on the screen's corners. classify() goes by positions only, and these are a fade's: while a cutscene faded in,
        // the sky was taken for the fade and moved into the HUD layer, and the sky stayed dark grey until the fade ended
        // (the intro's palms; the player's report, 2026-11-17; docs/game-internals.md 6f). Their positions are no anchors
        // in that frame: HUD primitives on them (the fade) are drawn into the frame, as VCS_HUD_NATIVE=0 draws them all.
        // VCS_HUD_SKY=0: as before (tools/cutscene_check.py's control).
        std::vector<uint32_t> g_otherKeys; // game thread

        void noteOther(const uint8_t *rdram, uint32_t verts, uint32_t n)
        {
            static const bool on = !(std::getenv("VCS_HUD_SKY") && *std::getenv("VCS_HUD_SKY") == '0'); // 0: as before
            if (!on)
                return;
            int16_t lo = 0x7FFF, hi = -0x7FFF;
            for (uint32_t i = 0; i < n; ++i)
            {
                int16_t x;
                std::memcpy(&x, rdram + verts + i * 16u + 8u, 2);
                lo = std::min(lo, x);
                hi = std::max(hi, x);
            }
            if (lo > 1 || hi < 639)
                return;
            // only its points on the screen's corners: all its points went in at first, and a HUD vertex that happened to
            // share one (a big cloud sprite's, the gradient's horizon) dropped out of the HUD layer for that frame - HUD
            // pieces and mission titles flicking back to their 4:3 places at random (the player's report, 2026-11-18)
            for (uint32_t i = 0; i < n && g_otherKeys.size() < 64u; ++i)
            {
                int16_t xy[2];
                std::memcpy(xy, rdram + verts + i * 16u + 8u, 4);
                const bool cornerX = xy[0] <= 1 || (xy[0] >= 639 && xy[0] <= 641);
                const bool cornerY = xy[1] <= 1 || (xy[1] >= 447 && xy[1] <= 449);
                if (cornerX && cornerY)
                    g_otherKeys.push_back(positionKey(xy[0], xy[1]));
            }
        }

        void capture(uint8_t *rdram, R5900Context *ctx)
        {
            const bool maskBar = g_maskBar;
            const bool scopeRect = g_scopeRect;
            g_maskBar = false;
            g_scopeRect = false;
            if (!g_anchoring.load(std::memory_order_relaxed) || g_prims.size() >= 8192u)
                return;
            const uint32_t verts = GPR_U32(ctx, 5) & PS2_RAM_MASK;
            const uint32_t n = GPR_U32(ctx, 6);
            if (n == 0u || n > 1024u || verts + n * 16u > PS2_RAM_SIZE)
                return;
            if (!(g_inHud || g_inMenu || g_inLoading || maskBar))
                return noteOther(rdram, verts, n);
            Prim p{1e9f, 1e9f, -1e9f, -1e9f, static_cast<uint32_t>(g_primKeys.size()), n, g_inMenu || g_inLoading};
            if (maskBar)
                p.part = Part::MaskBar;
            else if (scopeRect)
                p.part = Part::Scope;
            else if (GPR_U32(ctx, 31) == kSpriteUvReturn)
            {
                // the sprite routine's caller (its saved return address): tunnel vision or scope / viewfinder
                const uint32_t caller = guestCaller(rdram, ctx, 8u);
                if (g_hazeFill && caller >= kTunnelVision && caller < kTunnelVisionEnd)
                    p.part = Part::Screen;
                else if (g_scopeHud && caller >= kScopeDraw && caller < kTunnelVision)
                    p.part = Part::Scope;
            }
            else if (g_scopeHud && GPR_U32(ctx, 31) == kSpriteReturn)
            {
                const uint32_t caller = guestCaller(rdram, ctx, 0x98u);
                if (caller >= kScopeDraw && caller < kTunnelVision)
                    p.part = Part::Scope;
            }
            else if (GPR_U32(ctx, 31) == kGlyphBatch)
                p.part = g_textCentred ? Part::CentredText : Part::Other;
            else if (g_inRadar)
                p.part = Part::Radar;
            for (uint32_t i = 0; i < n; ++i)
            {
                int16_t xy[2];
                std::memcpy(xy, rdram + verts + i * 16u + 8u, 4);
                p.x0 = std::min<float>(p.x0, xy[0]);
                p.x1 = std::max<float>(p.x1, xy[0]);
                p.y0 = std::min<float>(p.y0, xy[1]);
                p.y1 = std::max<float>(p.y1, xy[1]);
                g_primKeys.push_back(positionKey(xy[0], xy[1]));
            }
            g_prims.push_back(p);
        }

        // The frame's HUD primitives grouped into elements (boxes closer than a word gap merge: a line of text, the
        // clock / weapon / money cluster), each anchored by where it sits on the 4:3 screen: the left or right edge when
        // it is off to that side, the middle otherwise; full-width draws (fades, letterbox bars) stretch. The radar and
        // centred text lines are known by who draws them and kept apart: the radar's map tiles reach far past its circle
        // (to x 410), so text near it merged with it and the pair flipped between the left edge and the middle as the
        // map turned - the text, and with it the radar, jumped across the screen.
        void resolveAnchors()
        {
            auto anchors = std::make_shared<AnchorMap>();
            const uint32_t n = static_cast<uint32_t>(g_prims.size());
            std::vector<uint32_t> parent(n), order(n);
            std::iota(parent.begin(), parent.end(), 0u);
            std::iota(order.begin(), order.end(), 0u);
            auto find = [&](uint32_t i) {
                while (parent[i] != i)
                    i = parent[i] = parent[parent[i]];
                return i;
            };
            auto full = [](const Prim &p) { return p.x0 <= 1.0f && p.x1 >= 639.0f; };
            // menus are laid out as a whole: never grouped with the HUD, never moved to an edge
            auto apart = [&](const Prim &p) { return full(p) || p.menu || p.part != Part::Other; };
            constexpr float gapX = 12.0f, gapY = 3.0f;
            std::sort(order.begin(), order.end(), [](uint32_t a, uint32_t b) { return g_prims[a].x0 < g_prims[b].x0; });
            for (uint32_t oi = 0; oi < n; ++oi)
            {
                const Prim &a = g_prims[order[oi]];
                if (apart(a))
                    continue;
                for (uint32_t oj = oi + 1; oj < n && g_prims[order[oj]].x0 <= a.x1 + gapX; ++oj)
                {
                    const Prim &b = g_prims[order[oj]];
                    if (apart(b) || b.y0 > a.y1 + gapY || a.y0 > b.y1 + gapY)
                        continue;
                    parent[find(order[oj])] = find(order[oi]);
                }
            }
            const bool edges = g_edges.load(std::memory_order_relaxed);
            std::vector<Prim> boxes(n, Prim{1e9f, 1e9f, -1e9f, -1e9f, 0u, 0u});
            for (uint32_t i = 0; i < n; ++i)
            {
                Prim &b = boxes[find(i)];
                b.x0 = std::min(b.x0, g_prims[i].x0);
                b.x1 = std::max(b.x1, g_prims[i].x1);
                b.y0 = std::min(b.y0, g_prims[i].y0);
                b.y1 = std::max(b.y1, g_prims[i].y1);
                b.keyCount += 1; // (prims in the element, for the trace)
            }
            const bool traceFrame = g_traceAnchors > 0 &&
                                    ps2x::hostNow() - g_traceStart >= std::chrono::seconds(g_traceDelay);
            if (traceFrame)
                std::fprintf(stderr, "[hud-anchor] frame (%d left)\n", --g_traceAnchors);
            for (uint32_t i = 0; i < n; ++i)
            {
                const Prim &p = g_prims[i];
                const Prim &b = boxes[find(i)];
                const float centre = (b.x0 + b.x1) * 0.5f;
                const uint8_t anchor = full(p) || p.part == Part::MaskBar || p.part == Part::Screen ? GSHwAnchorStretch
                                       : !edges || p.menu                            ? GSHwAnchorCentre
                                       : p.part == Part::Radar                       ? GSHwAnchorLeft
                                       : p.part == Part::CentredText || p.part == Part::Scope ? GSHwAnchorCentre
                                       : centre < 280.0f && b.x0 < 160.0f            ? GSHwAnchorLeft
                                       : centre > 360.0f && b.x1 > 480.0f            ? GSHwAnchorRight
                                                                                     : GSHwAnchorCentre;
                for (uint32_t k = 0; k < p.keyCount; ++k)
                {
                    const uint32_t key = g_primKeys[p.firstKey + k];
                    // (a scope's mask bars and the screen effects keep theirs: with the sky looking up they lost the
                    // corners and fell back to their 4:3 places - the world in the strips beside the sniper scope,
                    // regress.py scopemask; the sky's fill then goes to the layer as before, behind the mask)
                    if (p.part == Part::MaskBar || p.part == Part::Screen ||
                        std::find(g_otherKeys.begin(), g_otherKeys.end(), key) == g_otherKeys.end())
                        (*anchors)[key] = static_cast<uint8_t>(anchor | (p.menu ? GSHwAnchorMenu : 0u));
                }
                if (traceFrame && find(i) == i)
                    std::fprintf(stderr, "[hud-anchor]   x %4.0f..%4.0f y %4.0f..%4.0f prims %3u part %d%s -> %s\n", b.x0, b.x1,
                                 b.y0, b.y1, b.keyCount, static_cast<int>(p.part), p.menu ? " menu" : "",
                                 anchor == GSHwAnchorStretch ? "stretch"
                                 : anchor == GSHwAnchorLeft  ? "left"
                                 : anchor == GSHwAnchorRight ? "right"
                                                             : "centre");
            }
            g_prims.clear();
            g_primKeys.clear();
            g_otherKeys.clear();
            ps2_render_worker::post([anchors] { ps2_render_worker::runOnGsStage([anchors] { g_anchors = anchors; }); });
        }

        // gsHwSetHudClassifier: a primitive whose every vertex is a HUD vertex of the kicked frame takes its anchor
        uint8_t classify(const float *xy, uint32_t count)
        {
            const AnchorMap &anchors = *g_anchors;
            if (anchors.empty())
                return GSHwAnchorNone;
            // The GS sees the game's whole-pixel positions half a pixel up-left (the 2D drawing's pixel-centre bias) or
            // within a sixteenth of them: either rounding finds the pixel.
            uint8_t anchor = GSHwAnchorNone;
            for (uint32_t i = 0; i < count; ++i)
            {
                const float x = xy[2 * i], y = xy[2 * i + 1];
                const int xs[2] = {static_cast<int>(std::lround(x)), static_cast<int>(std::lround(x + 0.5f))};
                const int ys[2] = {static_cast<int>(std::lround(y)), static_cast<int>(std::lround(y + 0.5f))};
                auto it = anchors.end();
                for (int k = 0; k < 4 && it == anchors.end(); ++k)
                    it = anchors.find(positionKey(xs[k & 1], ys[k >> 1]));
                if (it == anchors.end())
                {
                    if (g_traceKeys > 0)
                    {
                        --g_traceKeys;
                        std::fprintf(stderr, "[hud-key] miss %.4f,%.4f (vertex %u of %u)\n", x, y, i, count);
                    }
                    return GSHwAnchorNone;
                }
                anchor = it->second;
            }
            return anchor;
        }

        // HUD primitives are classified for the renderer while there is a use for it: the native layer or edge anchoring
        void updateClassifier()
        {
            const bool on = g_hooked.load(std::memory_order_relaxed) &&
                            (g_layer.load(std::memory_order_relaxed) || g_edges.load(std::memory_order_relaxed));
            g_anchoring.store(on, std::memory_order_relaxed);
            gsHwSetHudClassifier(on ? &classify : nullptr);
        }

        // HUD context: everything but the far plane moved onto it (see the top)
        void toHudPlane(uint8_t *rdram, R5900Context *ctx)
        {
            if (!g_inHud || g_zTest) // depth-tested HUD draws keep their z (the radar is masked to its circle by depth)
                return;
            const uint32_t verts = GPR_U32(ctx, 5) & PS2_RAM_MASK;
            const uint32_t n = GPR_U32(ctx, 6);
            if (n == 0u || n > 1024u || verts + n * 16u > PS2_RAM_SIZE)
                return;
            for (uint32_t i = 0; i < n; ++i)
            {
                uint8_t *z = rdram + verts + i * 16u + 12u;
                uint32_t v;
                std::memcpy(&v, z, 4);
                if (v != kHudZ)
                    std::memcpy(z, &kHudZ, 4);
            }
        }

        // The radar's map and blips in sixteenths of a pixel (docs/game-internals.md 6f). The game works out where they go
        // in floats (FUN_00114758) and Im2D keeps whole pixels of 640x448, each corner cut on its own: while the map turned
        // and slid under the player its tiles stepped a PS2 pixel at a time (four or more screen pixels) and changed shape.
        // The corners' floats are known where the vertices are written; the packet Im2D has just written gets them.
        // VCS_RADAR_EXACT=0: whole pixels, as the PS2.
        bool g_radarExact = false;
        PS2Runtime::RecompiledFunction g_origSpriteRect = nullptr, g_origSpriteQuad = nullptr;
        constexpr uint32_t kSpriteRect = 0x003E0198u; // (float rect[4], four colours, scale to 640x448): the four vertices
        constexpr uint32_t kSpriteQuad = 0x003E0368u; // the same from four corners in f12..f19, scaled already
        constexpr uint32_t kTileReturn = 0x00117620u; // FUN_001171A8, a map tile: its corners at sp + 0x80
        constexpr uint32_t kSpriteReturns[] = {0x003E0018u, 0x003DFF64u, 0x003E0094u, 0x003E0164u}; // CSprite2d's draws
        constexpr uint32_t kRadarCode = 0x00110000u, kRadarCodeEnd = 0x00118000u; // CRadar: the blips' callers (not the disc's)
        struct SpriteCorners
        {
            bool set = false;
            float xy[8];
        } g_sprite; // game thread: of the last sprite written on the radar

        PS2_GUEST_CC void spriteRect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_sprite.set = false;
            const uint32_t at = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            if (g_inRadar && at + 16u <= PS2_RAM_SIZE)
            {
                float r[4], scale[2] = {1.0f, 1.0f};
                std::memcpy(r, rdram + at, sizeof(r));
                if (GPR_U32(ctx, 9))
                    std::memcpy(scale, rdram + 0x0048A0D8u, sizeof(scale));
                const float x0 = r[0] * scale[0], x1 = r[2] * scale[0], top = r[3] * scale[1], low = r[1] * scale[1];
                g_sprite = {true, {x0, top, x1, top, x1, low, x0, low}};
            }
            g_origSpriteRect(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void spriteQuad(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_sprite.set = g_inRadar;
            if (g_inRadar)
            {
                constexpr int kFirst[4] = {16, 18, 14, 12}; // the vertices' order
                for (int i = 0; i < 4; ++i)
                {
                    g_sprite.xy[2 * i] = ctx->f[kFirst[i]];
                    g_sprite.xy[2 * i + 1] = ctx->f[kFirst[i] + 1];
                }
            }
            g_origSpriteQuad(rdram, ctx, runtime);
        }

        // The corners of the primitive about to be drawn, when it is the radar's and they are the vertices' own
        bool radarCorners(const uint8_t *rdram, R5900Context *ctx, float *xy)
        {
            const uint32_t ra = GPR_U32(ctx, 31), verts = GPR_U32(ctx, 5) & PS2_RAM_MASK;
            if (GPR_U32(ctx, 4) != 5u || GPR_U32(ctx, 6) != 4u || verts + 64u > PS2_RAM_SIZE)
                return false;
            const bool sprite = g_sprite.set;
            g_sprite.set = false;
            const char *what = "tile";
            if (ra == kTileReturn)
            {
                const uint32_t at = (GPR_U32(ctx, 29) & PS2_RAM_MASK) + 0x80u;
                if (at + 32u > PS2_RAM_SIZE)
                    return false;
                std::memcpy(xy, rdram + at, 32);
            }
            else
            {
                const uint32_t caller = guestCaller(rdram, ctx, 8u);
                if (!sprite || caller < kRadarCode || caller >= kRadarCodeEnd ||
                    std::find(std::begin(kSpriteReturns), std::end(kSpriteReturns), ra) == std::end(kSpriteReturns))
                    return false;
                std::memcpy(xy, g_sprite.xy, 32);
                what = "blip";
            }
            int16_t whole[8];
            bool same = true;
            for (int i = 0; i < 4; ++i)
                std::memcpy(whole + 2 * i, rdram + verts + i * 16u + 8u, 4);
            for (int i = 0; i < 8; ++i)
                same = same && std::fabs(xy[i]) < 1500.0f && std::fabs(xy[i] - static_cast<float>(whole[i])) < 1.01f;
            static int traceLeft = std::getenv("VCS_TRACE_RADAR") ? std::atoi(std::getenv("VCS_TRACE_RADAR")) : 0;
            if (traceLeft > 0)
            {
                --traceLeft;
                std::fprintf(stderr, "[radar] %u %s %06x whole %d,%d %d,%d %d,%d %d,%d exact %.4f,%.4f %.4f,%.4f %.4f,%.4f %.4f,%.4f%s\n",
                             g_hudDraws.load(std::memory_order_relaxed), what, ra, whole[0], whole[1], whole[2], whole[3], whole[4],
                             whole[5], whole[6], whole[7], xy[0], xy[1], xy[2], xy[3], xy[4], xy[5], xy[6], xy[7],
                             same ? "" : " DIFFERENT");
            }
            return same;
        }

        PS2_GUEST_CC void im2dRender(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            trace(rdram, ctx, false);
            capture(rdram, ctx);
            toHudPlane(rdram, ctx);
            float xy[8];
            if (g_radarExact && g_inRadar && radarCorners(rdram, ctx, xy))
            {
                // a leaf that writes one packet (as drawHudStrips calls it), returning where it would: cut short, it goes on
                // without us and the primitive keeps its whole pixels
                vcs_hook::CheckpointDefer defer;
                const uint32_t ra = GPR_U32(ctx, 31);
                bool placed = vcs_hook::callGuest(g_origRender, kIm2DRender, ra, rdram, ctx, runtime);
                if (placed)
                {
                    uint32_t end;
                    std::memcpy(&end, rdram + kPacketEnd, 4);
                    placed = placeExact(rdram, end & PS2_RAM_MASK, xy, 4u,
                                        g_edges.load(std::memory_order_relaxed) ? GSHwAnchorLeft : GSHwAnchorCentre);
                }
                static const bool tracing = std::getenv("VCS_TRACE_RADAR") != nullptr;
                if (!placed && tracing && !runtime->isStopRequested()) // (the frame the game is closed in is cut short)
                    std::fprintf(stderr, "[radar] a packet not placed\n");
                return;
            }
            g_origRender(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void im2dRenderIndexed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            trace(rdram, ctx, true);
            capture(rdram, ctx);
            toHudPlane(rdram, ctx);
            g_origRenderIndexed(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void renderStateSet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 4) == 6u)
                g_zTest = GPR_U32(ctx, 5) != 0u;
            g_origRenderStateSet(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void hudDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (vcs::trainer::toggle(vcs::trainer::HideHud) || vcs::executions::playing()) // the trainer's Hide HUD: none of it this frame
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_hudDraws.fetch_add(1, std::memory_order_relaxed);
            if (!g_hooked) // VCS_HUD_RW=0: only for Hide HUD
                return g_origHudDraw(rdram, ctx, runtime);
            if (traceNow())
                std::fprintf(stderr, "[im2d] --- hud (%08x)\n", kHudDraw);
            g_inHud = true;
            g_inRadar = false;
            g_origHudDraw(rdram, ctx, runtime);
        }

        // CHud::DrawAfterFade runs even when CHud::Draw is skipped (fade-out and cutscene entry);
        // keep subtitles and mission titles in the 16:9 HUD bucket rather than 4:3 centre fallback.
        PS2_GUEST_CC void hudAfterFade(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_hooked && !g_inMenu && !g_inLoading)
            {
                if (traceNow() && !g_inHud)
                    std::fprintf(stderr, "[im2d] --- hud-after-fade (%08x)\n", kHudAfterFade);
                g_inHud = true;
                g_inRadar = false;
            }
            return g_origHudAfterFade(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void radarDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_inRadar = true;
            g_origRadarDraw(rdram, ctx, runtime);
        }

        template <int I>
        PS2_GUEST_CC void afterRadar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_inRadar = false;
            g_origAfterRadar[I](rdram, ctx, runtime);
        }

        // The font's justify (font + 0x28; game-internals.md 6f): bit 1 left, 2 centred, 4 right in the rect
        // (left, bottom, right, top floats, in the PSP's 480-wide units). A line centred in a rect at least half the
        // screen wide is centred across the screen (subtitles and mission text: 24..456); narrow centred rects belong to
        // their element (the ammo count under the weapon icon: 411..462). The stunt results are centred in 116..456,
        // right of the middle to clear the 4:3 radar; with the radar at the screen edge they go to the middle too.
        PS2_GUEST_CC void fontRender(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t font = GPR_U32(ctx, 4) & PS2_RAM_MASK, rect = GPR_U32(ctx, 9) & PS2_RAM_MASK;
            g_textCentred = false;
            if (font + 0x2Cu <= PS2_RAM_SIZE && rect + 16u <= PS2_RAM_SIZE)
            {
                uint32_t justify;
                float r[4];
                std::memcpy(&justify, rdram + font + 0x28u, 4);
                std::memcpy(r, rdram + rect, 16);
                g_textCentred = !(justify & 1u) && (justify & 2u) && r[2] - r[0] >= 240.0f;
                // the rect itself moves (the glyphs are scissored to it); it is the caller's (the font's global rect
                // or the drop shadow's copy), and moving it again finds it centred already
                const float shift = 240.0f - (r[0] + r[2]) * 0.5f;
                if (g_textCentred && g_inHud && !g_inMenu && !g_inLoading && g_edges.load(std::memory_order_relaxed) &&
                    std::fabs(shift) >= 0.5f)
                {
                    const float moved[2] = {r[0] + shift, r[2] + shift};
                    std::memcpy(rdram + rect, &moved[0], 4);
                    std::memcpy(rdram + rect + 8u, &moved[1], 4);
                }
                if (g_traceAnchors > 0 && (g_inHud || g_inMenu) &&
                    ps2x::hostNow() - g_traceStart >= std::chrono::seconds(g_traceDelay))
                    std::fprintf(stderr, "[hud-anchor]   text justify %#x rect %.0f..%.0f%s\n", justify, r[0], r[2],
                                 g_textCentred ? " centred" : "");
            }
            g_origFontRender(rdram, ctx, runtime);
        }

        // FUN_003e0b10(rect a0: left, bottom, right, top floats in 480x272 units; colour a1; a2): the scope mask's side
        // bars (see the top) widened. A squeezed element at x lands at 240 + (x - 240) s of the unsqueezed frame, so the
        // left bar becomes 0 .. 240 + (right - 240) s and the right one 240 + (left - 240) s .. 480, drawn unsqueezed:
        // black from the screen edge to where the squeezed bar (and the scope next to it) begins.
        PS2_GUEST_CC void rectFill(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            const float s = g_squeeze.load(std::memory_order_relaxed);
            const uint32_t rect = GPR_U32(ctx, 4) & 0x01FFFFFFu;
            if (g_scopeFill && (ra == kMaskLeftReturn || ra == kMaskRightReturn) && s < 0.999f &&
                g_anchoring.load(std::memory_order_relaxed) && rect + 16u <= 0x02000000u)
            {
                float r[4];
                std::memcpy(r, rdram + rect, 16);
                if (ra == kMaskLeftReturn)
                {
                    r[0] = 0.0f;
                    r[2] = 240.0f + (r[2] - 240.0f) * s;
                }
                else
                {
                    r[0] = 240.0f + (r[0] - 240.0f) * s;
                    r[2] = 480.0f;
                }
                std::memcpy(rdram + rect, r, 16); // the caller's rect on its stack, rebuilt before each fill
                g_maskBar = true;
            }
            else if (g_scopeHud && ra >= kScopeDraw && ra < kTunnelVision)
                g_scopeRect = true;
            g_origRectFill(rdram, ctx, runtime);
            g_scopeRect = false;
        }

        PS2_GUEST_CC void menuDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (traceNow())
                std::fprintf(stderr, "[im2d] --- menu (%08x)\n", kMenuDraw);
            g_inMenu = true;
            g_origMenuDraw(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void loadingScreen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (traceNow())
                std::fprintf(stderr, "[im2d] --- loading screen (%08x)\n", kLoadingScreen);
            g_inLoading = true;
            splash::onLoadingScreen(rdram, ctx); // a wide picture in its place (vcs_splash.cpp)
            g_origLoadingScreen(rdram, ctx, runtime);
        }
    }

    void onFrameKick()
    {
        if (traceNow())
            std::fprintf(stderr, "[im2d] --- frame kick\n");
        g_inHud = false;
        g_inMenu = false;
        splash::onFrameKick(g_inLoading);
        g_inLoading = false;
        g_inRadar = false;
        g_textCentred = false;
        if (g_anchoring.load(std::memory_order_relaxed))
            resolveAnchors(); // the display list goes to the GS from here on
    }

    // The Im2D packet that ends at `end` (FUN_002FB690: CNT + DIRECT, a GIFtag, then ST + Q, RGBAQ, XYZ2 a vertex): its
    // vertices at `xy`, kept to sixteenths, and in Q the mark that keeps them so in the HUD layer and names their anchor
    bool placeExact(uint8_t *rdram, uint32_t end, const float *xy, uint32_t n, uint8_t anchor)
    {
        const uint32_t bytes = (2u + 3u * n) * 16u, at = end - bytes;
        uint32_t tag[5];
        if (end < bytes || end > PS2_RAM_SIZE)
            return false;
        std::memcpy(tag, rdram + at, sizeof(tag));
        if (tag[0] != (0x10000000u | (3u * n + 1u)) || tag[3] != (0x50000000u | (3u * n + 1u)) || tag[4] != (0x8000u | n))
            return false;
        const float mark = kGSHwExactMark + static_cast<float>(anchor);
        for (uint32_t i = 0; i < n; ++i)
        {
            float stq[3];
            std::memcpy(stq, rdram + at + 32u + i * 48u, sizeof(stq));
            const float marked[3] = {stq[0] * mark, stq[1] * mark, mark};
            const int32_t at16[2] = {static_cast<int32_t>(std::lround(xy[2 * i] * 16.0f)) + 0x6C0 * 16 - 8,
                                     static_cast<int32_t>(std::lround(xy[2 * i + 1] * 16.0f)) + 0x720 * 16 - 8};
            std::memcpy(rdram + at + 32u + i * 48u, marked, sizeof(marked));
            std::memcpy(rdram + at + 64u + i * 48u, at16, sizeof(at16));
        }
        return true;
    }

    void drawHudStrips(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const std::vector<std::vector<HudVertex>> &strips, bool menu)
    {
        constexpr uint32_t kVertices = 0x00062000u, kMost = 240u; // guest scratch (0x60000.. aim, prompts; 0x64000.. fonts)
        constexpr uint32_t kReturn = 0x0000FFF0u;
        if (!g_origRender || !g_origRenderStateSet)
            return;
        vcs_hook::CheckpointDefer defer;
        const R5900Context saved = *ctx;
        auto call = [&](PS2Runtime::RecompiledFunction fn, uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2) {
            *ctx = saved;
            SET_GPR_U32(ctx, 4, a0);
            SET_GPR_U32(ctx, 5, a1);
            SET_GPR_U32(ctx, 6, a2);
            return vcs_hook::callGuest(fn, entry, kReturn, rdram, ctx, runtime) || vcs_hook::finishGuestCall(kReturn, rdram, ctx, runtime);
        };
        // no texture, no depth, blended by the vertices' alpha, each vertex its colour
        for (const auto &[state, value] : {std::pair{1u, 0u}, {4u, 0u}, {6u, 0u}, {7u, 2u}, {8u, 5u}, {9u, 6u}, {10u, 1u}})
            if (!call(&renderStateSet, kRenderStateSet, state, value, 0))
                return;
        const float anchor = static_cast<float>(menu ? GSHwAnchorCentre | GSHwAnchorMenu
                                                : g_edges.load(std::memory_order_relaxed) ? GSHwAnchorLeft : GSHwAnchorCentre);
        for (const std::vector<HudVertex> &strip : strips)
            for (size_t from = 0; from + 2 < strip.size(); from += kMost - 2) // (an even step: the same way round)
            {
                const uint32_t n = static_cast<uint32_t>(std::min<size_t>(kMost, strip.size() - from));
                std::memset(rdram + kVertices, 0, n * 16u);
                for (uint32_t i = 0; i < n; ++i)
                {
                    const HudVertex &v = strip[from + i];
                    std::memcpy(rdram + kVertices + i * 16u + 4u, &v.r, 4);
                    std::memcpy(rdram + kVertices + i * 16u + 12u, &kHudZ, 4);
                }
                if (!call(g_origRender, kIm2DRender, 4u, kVertices, n)) // 4: a strip (a list goes out as quads)
                    return;
                // the packet just written (FUN_002FB690): the places in sixteenths, and in ST, which no texture uses, the
                // mark that keeps them so in the HUD layer and names their anchor
                uint32_t end;
                std::memcpy(&end, rdram + kPacketEnd, 4);
                end &= PS2_RAM_MASK;
                const uint32_t bytes = (2u + 3u * n) * 16u, at = end - bytes;
                uint32_t tag[5];
                if (end < bytes || end > PS2_RAM_SIZE)
                    return;
                std::memcpy(tag, rdram + at, sizeof(tag));
                if (tag[0] != (0x10000000u | (3u * n + 1u)) || tag[4] != (0x8000u | n))
                    return;
                for (uint32_t i = 0; i < n; ++i)
                {
                    const HudVertex &v = strip[from + i];
                    const float st[2] = {kGSHwExactMark, anchor};
                    const int32_t xy[2] = {static_cast<int32_t>(std::lround(std::clamp(v.x, -1000.0f, 2000.0f) * 16.0f)) + 0x6C0 * 16 - 8,
                                           static_cast<int32_t>(std::lround(std::clamp(v.y, -1000.0f, 2000.0f) * 16.0f)) + 0x720 * 16 - 8};
                    std::memcpy(rdram + at + 32u + i * 48u, st, sizeof(st));
                    // (the colours too: the game halves them as for a texture)
                    const uint32_t rgba[4] = {v.r, v.g, v.b, (v.a * 128u + 127u) / 255u};
                    std::memcpy(rdram + at + 48u + i * 48u, rgba, sizeof(rgba));
                    std::memcpy(rdram + at + 64u + i * 48u, xy, sizeof(xy));
                }
            }
    }

    uint32_t hudDrawCount() { return g_hudDraws.load(std::memory_order_relaxed); }

    void setHudAnchoring(bool on)
    {
        g_edges.store(on, std::memory_order_relaxed);
        updateClassifier();
    }

    void setHudSqueeze(float factor) { g_squeeze.store(factor, std::memory_order_relaxed); }

    void installHudHooks(PS2Runtime &runtime)
    {
        const char *rw = std::getenv("VCS_HUD_RW");
        const bool on = !(rw && rw[0] == '0');
        if (const char *keys = std::getenv("VCS_TRACE_HUDKEY"))
            g_traceKeys = std::atoi(keys);
        if (const char *frames = std::getenv("VCS_TRACE_HUDANCHOR"))
            g_traceAnchors = std::atoi(frames);
        const char *traceEnv = std::getenv("VCS_TRACE_IM2D");
        g_traceStart = ps2x::hostNow();
        if (const char *delay = std::getenv("VCS_TRACE_IM2D_DELAY")) // (VCS_TRACE_HUDANCHOR's too)
            g_traceDelay = std::atoi(delay);
        g_origHudDraw = runtime.lookupFunction(kHudDraw);
        if (g_origHudDraw) // (the trainer's Hide HUD needs it in any case)
            runtime.replaceFunction(kHudDraw, &hudDraw);
        if (!on && !traceEnv)
            return;
        if (traceEnv)
            g_traceLeft = std::atoi(traceEnv);
        g_origRender = runtime.lookupFunction(kIm2DRender);
        g_origRenderIndexed = runtime.lookupFunction(kIm2DRenderIndexed);
        g_origRenderStateSet = runtime.lookupFunction(kRenderStateSet);
        if (!g_origRender || !g_origRenderIndexed || !g_origHudDraw || !g_origRenderStateSet)
            return;
        runtime.replaceFunction(kRenderStateSet, &renderStateSet);
        runtime.replaceFunction(kIm2DRender, &im2dRender);
        runtime.replaceFunction(kIm2DRenderIndexed, &im2dRenderIndexed);
        const char *afterFadeEnv = std::getenv("VCS_HUD_AFTER_FADE");
        if (!(afterFadeEnv && afterFadeEnv[0] == '0'))
        {
            g_origHudAfterFade = runtime.lookupFunction(kHudAfterFade);
            if (g_origHudAfterFade)
                runtime.replaceFunction(kHudAfterFade, &hudAfterFade);
        }
        if (on)
        {
            const char *menus = std::getenv("VCS_MENU_NATIVE"); // 0: menus drawn into the frame buffer as before
            g_origMenuDraw = runtime.lookupFunction(kMenuDraw);
            if (g_origMenuDraw && !(menus && menus[0] == '0'))
                runtime.replaceFunction(kMenuDraw, &menuDraw);
            const char *loading = std::getenv("VCS_LOADING_NATIVE"); // 0: loading screens drawn into the frame buffer
            g_origLoadingScreen = runtime.lookupFunction(kLoadingScreen);
            if (g_origLoadingScreen && !(loading && loading[0] == '0'))
                runtime.replaceFunction(kLoadingScreen, &loadingScreen);
            // the radar and centred text, known by who draws them (resolveAnchors)
            const PS2Runtime::RecompiledFunction after[] = {&afterRadar<0>, &afterRadar<1>, &afterRadar<2>};
            bool parts = (g_origRadarDraw = runtime.lookupFunction(kRadarDraw)) != nullptr &&
                         (g_origFontRender = runtime.lookupFunction(kFontRender)) != nullptr;
            for (int i = 0; i < 3; ++i)
                parts = parts && (g_origAfterRadar[i] = runtime.lookupFunction(kAfterRadar[i])) != nullptr;
            if (parts)
            {
                runtime.replaceFunction(kRadarDraw, &radarDraw);
                runtime.replaceFunction(kFontRender, &fontRender);
                const char *exact = std::getenv("VCS_RADAR_EXACT");
                g_radarExact = !(exact && exact[0] == '0') &&
                               vcs_hook::replace(runtime, kSpriteRect, &spriteRect, g_origSpriteRect, "hud") &&
                               vcs_hook::replace(runtime, kSpriteQuad, &spriteQuad, g_origSpriteQuad, "hud");
                for (int i = 0; i < 3; ++i)
                    runtime.replaceFunction(kAfterRadar[i], after[i]);
            }
            // the scope mask's side bars to the screen edges (the frontend's hook of the same routine chains onto this)
            const char *fill = std::getenv("VCS_SCOPE_FILL");
            g_scopeFill = !(fill && fill[0] == '0');
            const char *scopeHud = std::getenv("VCS_SCOPE_HUD");
            g_scopeHud = !(scopeHud && scopeHud[0] == '0');
            if ((g_scopeFill || g_scopeHud) && (g_origRectFill = runtime.lookupFunction(kRectFill)) != nullptr)
                runtime.replaceFunction(kRectFill, &rectFill);
            const char *haze = std::getenv("VCS_HAZE_FILL"); // the tunnel vision across the whole picture (see the top)
            g_hazeFill = !(haze && haze[0] == '0');
            const char *native = std::getenv("VCS_HUD_NATIVE");
            g_layer = !(native && native[0] == '0');
            g_hooked = true;
            gsHwSetHudLayer(g_layer);
            updateClassifier();
        }
        const PS2Runtime::RecompiledFunction markers[] = {&marker<0>, &marker<1>, &marker<2>, &marker<3>, &marker<4>};
        const int markerCount = std::getenv("VCS_TRACE_IM2D_MARKERS") ? std::atoi(std::getenv("VCS_TRACE_IM2D_MARKERS")) : 0;
        for (int i = 0; i < markerCount && i < 5; ++i)
        {
            g_markers[i].original = runtime.lookupFunction(g_markers[i].address);
            if (g_markers[i].original)
                runtime.replaceFunction(g_markers[i].address, markers[i]);
        }
    }
}
