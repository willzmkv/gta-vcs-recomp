// The loading screens in widescreen (docs/game-internals.md 6f "Loading screens").
//
// The disc's pictures are 4:3, their heads at the top edge and their logo in the corner: neither cut nor stretched do they
// fill a wide screen. A mod can bring wide ones (SPLASH/LOADSC0.png ...). While the game shows a loading screen that has
// one, the window shows it instead of the game's picture, as it does a movie (ps2ShowMovieFrame), with the game's progress
// bar; the game's own splash and bar are not drawn then, so nothing 4:3 is seen before or after. At 4:3, without such a
// mod, or with VCS_WIDE_SPLASH=0: the game's.
#include "game/vcs_splash.h"

#include "game/vcs_hook.h"
#include "render/presenter.h"
#include "runtime/ps2_present.h"
#include "util/env.h"

#include "../../third_party/stb/stb_image.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>

namespace vcs::splash
{
    namespace
    {
        constexpr uint32_t kSplashSprite = 0x003DFF20u; // a sprite over a rectangle; LoadingScreen's one call returns to:
        constexpr uint32_t kRaSplash = 0x0021E300u;
        constexpr uint32_t kProgressBar = 0x0021DFB0u; // (float progress 0..1), LoadingScreen's alone
        constexpr uint32_t kBarDone = 0x00488370u;     // what the bar's routine clears and sets again

        PS2Runtime::RecompiledFunction g_origSprite = nullptr, g_origBar = nullptr;

        std::mutex g_mutex; // g_files
        std::vector<PictureFile> g_files;

        // game thread
        std::string g_name;            // the picture the game last asked for
        bool g_showing = false;        // ours is in the window
        std::vector<uint8_t> g_canvas; // the wide picture, without the bar
        int g_width = 0, g_height = 0, g_artX = 0;
        float g_aspect = 0.0f;
        std::string g_canvasPath;

        std::string upper(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return s;
        }

        std::string pathOf(const std::string &name)
        {
            const std::lock_guard<std::mutex> lock(g_mutex);
            const PictureFile *best = nullptr;
            for (const PictureFile &f : g_files)
                if (f.name == name && (!best || f.priority >= best->priority))
                    best = &f;
            return best ? best->path : std::string();
        }

        // g_canvas for the picture and the screen's shape; false: none that can be shown
        bool prepare(const std::string &path, float aspect)
        {
            if (path == g_canvasPath && aspect == g_aspect)
                return !g_canvas.empty();
            g_canvasPath = path;
            g_aspect = aspect;
            g_canvas.clear();
            std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
            const std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            int w = 0, h = 0, channels = 0;
            stbi_uc *rgba = file.empty() ? nullptr : stbi_load_from_memory(file.data(), static_cast<int>(file.size()), &w, &h, &channels, 4);
            if (!rgba || h < 64 || h > 4320 || w > 8192)
            {
                std::fprintf(stderr, "[splash] %s cannot be shown: the game's picture instead\n", path.c_str());
                stbi_image_free(rgba);
                return false;
            }
            const std::vector<uint8_t> art(rgba, rgba + static_cast<size_t>(w) * h * 4u);
            stbi_image_free(rgba);
            g_height = h;
            if (!widen(art, w, h, aspect, g_canvas, g_width, g_artX))
                g_canvas.clear();
            return !g_canvas.empty();
        }

        // The game's bar (480x272 units over a 4:3 picture: 32,246 .. 147,254; a black edge and a shadow), as far below the
        // logo and as large on the screen as the game has it
        void show(float progress)
        {
            if (progress < 0.0f)
            {
                ps2ShowMovieFrame(g_canvas.data(), g_width, g_height, static_cast<float>(g_width) / g_height);
                return;
            }
            std::vector<uint8_t> picture = g_canvas;
            const float unitX = g_height * (4.0f / 3.0f) / 480.0f, unitY = g_height / 272.0f;
            const float left = g_artX + 0.029f * g_height; // the wide pictures' logo stands this much further in
            auto fill = [&](float x0, float y0, float x1, float y1, int r, int g, int b, int a) {
                const int l = std::clamp(static_cast<int>(std::lround(left + x0 * unitX)), 0, g_width);
                const int e = std::clamp(static_cast<int>(std::lround(left + x1 * unitX)), 0, g_width);
                for (int y = static_cast<int>(std::lround(y0 * unitY)); y < std::min(g_height, static_cast<int>(std::lround(y1 * unitY))); ++y)
                    for (int x = l; x < e; ++x)
                    {
                        uint8_t *p = picture.data() + (static_cast<size_t>(y) * g_width + x) * 4u;
                        p[0] = static_cast<uint8_t>((p[0] * (255 - a) + r * a) / 255);
                        p[1] = static_cast<uint8_t>((p[1] * (255 - a) + g * a) / 255);
                        p[2] = static_cast<uint8_t>((p[2] * (255 - a) + b * a) / 255);
                    }
            };
            fill(34, 248, 151, 258, 0, 0, 0, 204);
            fill(31, 245, 148, 255, 0, 0, 0, 255);
            fill(32, 246, 147, 254, 255, 255, 255, 255);
            fill(32, 246, 32 + 115 * std::min(progress, 1.0f), 254, 237, 130, 180, 255);
            ps2ShowMovieFrame(picture.data(), g_width, g_height, static_cast<float>(g_width) / g_height);
        }

        void end()
        {
            if (!g_showing)
                return;
            g_showing = false;
            ps2EndMovieFrames();
            std::vector<uint8_t>().swap(g_canvas);
            g_canvasPath.clear();
        }

        PS2_GUEST_CC void sprite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_showing && GPR_U32(ctx, 31) == kRaSplash) // the 4:3 picture: the screen stays as cleared, black
            {
                ctx->pc = kRaSplash;
                return;
            }
            g_origSprite(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void progressBar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_showing)
            {
                show(std::max(0.0f, ctx->f[12]));
                const uint32_t done = 1u;
                std::memcpy(rdram + kBarDone, &done, 4);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_origBar(rdram, ctx, runtime);
        }
    }

    bool widen(const std::vector<uint8_t> &rgba, int width, int height, float aspect, std::vector<uint8_t> &out, int &outWidth, int &artX)
    {
        if (width < 16 || height < 1 || rgba.size() < static_cast<size_t>(width) * height * 4u || aspect <= 1.34f)
            return false;
        outWidth = std::min(16384, static_cast<int>(std::lround(height * aspect)));
        out.assign(static_cast<size_t>(outWidth) * height * 4u, 0u);
        auto pixel = [&](int x, int y) { return rgba.data() + (static_cast<size_t>(y) * width + x) * 4u; };
        // an edge is plain when a row's colour hardly differs from the next one's all the way down (a flat colour, a gradient)
        auto plain = [&](int x) {
            for (int y = 1; y < height; ++y)
                for (int c = 0; c < 3; ++c)
                    if (std::abs(pixel(x, y)[c] - pixel(x, y - 1)[c]) > 20)
                        return false;
            return true;
        };
        const bool leftPlain = plain(0), rightPlain = plain(width - 1);
        const int room = outWidth - width;
        if (room <= 0) // cut: a third at the left, where the logo is
            artX = room / 3;
        else // at the right where the left can go on, so that the logo and the bar stay in one place from picture to picture
            artX = leftPlain ? room : rightPlain ? 0 : room / 2;
        for (int y = 0; y < height; ++y)
        {
            uint8_t *row = out.data() + static_cast<size_t>(y) * outWidth * 4u;
            const int from = std::max(0, artX), to = std::min(outWidth, artX + width);
            std::memcpy(row + from * 4, pixel(from - artX, y), static_cast<size_t>(to - from) * 4u);
            if (leftPlain)
                for (int x = 0; x < from; ++x)
                    std::memcpy(row + x * 4, pixel(0, y), 4);
            if (rightPlain)
                for (int x = to; x < outWidth; ++x)
                    std::memcpy(row + x * 4, pixel(width - 1, y), 4);
            for (int x = 0; x < outWidth; ++x)
                row[x * 4 + 3] = 255;
        }
        return true;
    }

    void setPictures(std::vector<PictureFile> files)
    {
        for (PictureFile &f : files)
            f.name = upper(f.name);
        const std::lock_guard<std::mutex> lock(g_mutex);
        g_files = std::move(files);
    }

    void onLoadingScreen(uint8_t *rdram, R5900Context *ctx)
    {
        if (!g_origSprite || !g_origBar)
            return;
        // this message has the game draw the bar without the picture (the PSP's multiplayer; no call seen to pass it)
        const uint32_t message = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        if (message && message < 0x02000000u - 32u && std::memcmp(rdram + message, "MULTI GAME", 11) == 0)
        {
            end();
            return;
        }
        if (const uint32_t name = GPR_U32(ctx, 6) & 0x1FFFFFFFu; name && name < 0x02000000u - 32u) // none: the picture shown last
        {
            const char *text = reinterpret_cast<const char *>(rdram + name);
            g_name = upper(std::string(text, strnlen(text, 31)));
        }
        const std::string path = pathOf(g_name);
        const float aspect = present::displayAspect(true);
        if (path.empty() || aspect <= 1.34f || !prepare(path, aspect))
        {
            end();
            return;
        }
        if (!g_showing)
            std::fprintf(stderr, "[splash] %s: %dx%d from %s\n", g_name.c_str(), g_width, g_height, path.c_str());
        g_showing = true;
        if (!GPR_U32(ctx, 4)) // no message: no bar follows
            show(-1.0f);
    }

    void onFrameKick(bool loading)
    {
        if (!loading)
            end();
    }

    void install(PS2Runtime &runtime)
    {
        if (const char *off = std::getenv("VCS_WIDE_SPLASH"); off && *off == '0')
            return;
        if (vcs_hook::replace(runtime, kSplashSprite, &sprite, g_origSprite, "splash"))
            vcs_hook::replace(runtime, kProgressBar, &progressBar, g_origBar, "splash");
    }
}
