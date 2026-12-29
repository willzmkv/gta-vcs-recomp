// [vcs][sa] Dear ImGui renderer for Lua script HUD overlays (see game/vcs_lua_hud.h).
#include "game/vcs_lua_hud.h"

#include "game/vcs_hud_parts.h"

#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture
#include "../../third_party/stb/stb_image.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>

namespace vcs::luahud
{
    namespace
    {
        constexpr size_t kMaxImages = 128u, kMaxFonts = 16u;
        constexpr std::streamoff kMaxFontBytes = 4 * 1024 * 1024;

        std::vector<unsigned char> readAll(const std::string &file, std::streamoff most)
        {
            std::ifstream in(std::filesystem::path(reinterpret_cast<const char8_t *>(file.c_str())), std::ios::binary | std::ios::ate);
            const std::streamoff size = in ? static_cast<std::streamoff>(in.tellg()) : 0;
            std::vector<unsigned char> bytes;
            if (size <= 0 || size > most)
                return bytes;
            bytes.resize(static_cast<size_t>(size));
            in.seekg(0);
            if (!in.read(reinterpret_cast<char *>(bytes.data()), size))
                bytes.clear();
            return bytes;
        }

        // shortcut: pictures and fonts stay until the game closes, up to the limits above; a changed file needs a restart.
        ImTextureData *picture(const std::string &file)
        {
            static std::map<std::string, std::unique_ptr<ImTextureData>> pictures;
            if (const auto it = pictures.find(file); it != pictures.end())
                return it->second.get();
            if (pictures.size() >= kMaxImages)
                return nullptr;
            std::unique_ptr<ImTextureData> &made = pictures[file];
            const std::vector<unsigned char> bytes = readAll(file, kMaxImageBytes);
            int w = 0, h = 0, channels = 0;
            if (bytes.empty() || !stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels) ||
                w > kMaxImageSide || h > kMaxImageSide)
                return nullptr;
            stbi_uc *rgba = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
            if (!rgba)
                return nullptr;
            made = std::make_unique<ImTextureData>();
            made->Create(ImTextureFormat_RGBA32, w, h);
            made->UseColors = true;
            std::memcpy(made->Pixels, rgba, static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
            stbi_image_free(rgba);
            ImGui::RegisterUserTexture(made.get());
            return made.get();
        }

        // stb_truetype trusts its file: at least every table has to lie inside it.
        bool wholeFont(const std::vector<unsigned char> &b)
        {
            const auto be = [&](size_t at, int n) {
                uint32_t v = 0;
                while (n-- > 0)
                    v = v << 8 | b[at++];
                return v;
            };
            if (b.size() < 12u || (be(0, 4) != 0x00010000u && be(0, 4) != 0x4F54544Fu))
                return false;
            const size_t tables = be(4, 2);
            if (tables == 0 || 12u + tables * 16u > b.size())
                return false;
            for (size_t i = 0; i < tables; ++i)
                if (static_cast<uint64_t>(be(20u + i * 16u, 4)) + be(24u + i * 16u, 4) > b.size())
                    return false;
            return true;
        }

        ImFont *fontOf(const std::string &file)
        {
            static std::map<std::string, ImFont *> fonts;
            if (file.empty())
                return ImGui::GetFont();
            if (const auto it = fonts.find(file); it != fonts.end())
                return it->second ? it->second : ImGui::GetFont();
            if (fonts.size() >= kMaxFonts)
                return ImGui::GetFont();
            ImFont *&font = fonts[file];
            const std::vector<unsigned char> bytes = readAll(file, kMaxFontBytes);
            if (wholeFont(bytes))
            {
                ImFontConfig config;
                config.Flags |= ImFontFlags_NoLoadError;
                void *owned = IM_ALLOC(bytes.size()); // the atlas's from here on
                std::memcpy(owned, bytes.data(), bytes.size());
                font = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(owned, static_cast<int>(bytes.size()), 32.0f, &config);
            }
            if (!font)
                std::fprintf(stderr, "[lua] font not usable: %s\n", file.c_str());
            return font ? font : ImGui::GetFont();
        }
    } // namespace

    Model &sharedModel()
    {
        static Model g_model;
        return g_model;
    }

    void draw(uint32_t gameFrame, uint64_t hostMs, int hudLayout)
    {
        const ImGuiViewport *vp = ImGui::GetMainViewport();
        if (!vp || vp->Size.x <= 1.0f || vp->Size.y <= 1.0f)
            return;
        ImDrawList *dl = ImGui::GetForegroundDrawList();
        ImFont *const standard = ImGui::GetFont();
        ImFont *font = standard;
        if (!dl || !font)
            return;
        const float sx0 = vp->Pos.x, sy0 = vp->Pos.y;
        const float sx1 = sx0 + vp->Size.x, sy1 = sy0 + vp->Size.y;

        auto drawTextShadowed = [&](float x, float y, float sz, ImU32 col, const std::string &text, uint8_t align,
                                    float wrapPx, bool shadow) {
            const ImVec2 ext = font->CalcTextSizeA(sz, wrapPx > 0.0f ? wrapPx : FLT_MAX, wrapPx, text.c_str());
            float dx = x;
            if (align == AlignCentre)
                dx -= ext.x * 0.5f;
            else if (align == AlignRight)
                dx -= ext.x;
            if (shadow)
            {
                const float off = std::max(1.0f, sz * 0.07f);
                const uint32_t a = (col >> 24) & 0xFFu;
                dl->AddText(font, sz, ImVec2(dx + off, y + off), IM_COL32(0, 0, 0, (a * 190u) / 255u), text.c_str(),
                            nullptr, wrapPx);
            }
            dl->AddText(font, sz, ImVec2(dx, y), col, text.c_str(), nullptr, wrapPx);
        };

        sharedModel().forEach(
            gameFrame, hostMs,
            [&](const Item &it) {
                const Box box = boxFor(sx0, sy0, sx1, sy1, hudLayout, it.anchor);
                const ImU32 col = IM_COL32(it.r, it.g, it.b, it.a);
                if (it.kind == Item::Rect)
                {
                    const float x0 = mapX(box, it.x);
                    const float y0 = mapY(box, it.y);
                    const float x1 = mapX(box, it.x + it.w);
                    const float y1 = mapY(box, it.y + it.h);
                    const float rnd = mapSize(box, it.round);
                    if (it.size > 0.0f)
                        dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), col, rnd, 0, std::max(1.0f, mapSize(box, it.size)));
                    else
                        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col, rnd);
                }
                else if (it.kind == Item::Circle)
                {
                    const ImVec2 centre(mapX(box, it.x), mapY(box, it.y));
                    if (it.size > 0.0f)
                        dl->AddCircle(centre, mapSize(box, it.w), col, 0, std::max(1.0f, mapSize(box, it.size)));
                    else
                        dl->AddCircleFilled(centre, mapSize(box, it.w), col);
                }
                else if (it.kind == Item::Poly)
                {
                    std::vector<ImVec2> at;
                    for (size_t i = 0; i + 1 < it.points.size(); i += 2)
                        at.emplace_back(mapX(box, it.points[i]), mapY(box, it.points[i + 1]));
                    if (it.size > 0.0f)
                        dl->AddPolyline(at.data(), static_cast<int>(at.size()), col, ImDrawFlags_Closed,
                                        std::max(1.0f, mapSize(box, it.size)));
                    else
                        dl->AddConcavePolyFilled(at.data(), static_cast<int>(at.size()), col);
                }
                else if (it.kind == Item::Image)
                {
                    if (ImTextureData *tex = picture(it.file))
                        dl->AddImage(tex->GetTexRef(), ImVec2(mapX(box, it.x), mapY(box, it.y)),
                                     ImVec2(mapX(box, it.x + it.w), mapY(box, it.y + it.h)), ImVec2(0, 0), ImVec2(1, 1), col);
                }
                else
                {
                    font = fontOf(it.file);
                    const float x = mapX(box, it.x);
                    const float y = mapY(box, it.y);
                    const float sz = std::max(8.0f, mapSize(box, it.size));
                    const float wrap = it.w > 0.0f ? (it.w * box.w / kW) : 0.0f;
                    drawTextShadowed(x, y, sz, col, it.text, it.align, wrap, it.shadow);
                    font = standard;
                }
            },
            [&](const Message &m, uint64_t ageMs) {
                if (m.text.empty())
                    return;
                float alpha = 1.0f;
                if (m.ms > 400 && ageMs + 250 > m.ms)
                    alpha = std::clamp(static_cast<float>(m.ms - ageMs) / 250.0f, 0.0f, 1.0f);
                const uint8_t a = static_cast<uint8_t>(alpha * 255.0f);
                if (m.kind == Message::Help)
                {
                    const Box box = boxFor(sx0, sy0, sx1, sy1, hudLayout, AnchorLeft);
                    const float sz = std::max(14.0f, mapSize(box, 14.0f));
                    const float pad = sz * 0.55f;
                    const float maxW = std::min(box.w * 0.42f, 360.0f);
                    const ImVec2 ext = font->CalcTextSizeA(sz, maxW, maxW, m.text.c_str());
                    const float x0 = mapX(box, 26.0f), y0 = mapY(box, 26.0f);
                    dl->AddRectFilled(ImVec2(x0 - pad, y0 - pad), ImVec2(x0 + ext.x + pad, y0 + ext.y + pad),
                                      IM_COL32(10, 12, 18, static_cast<int>(a * 0.78f)), 6.0f);
                    drawTextShadowed(x0, y0, sz, IM_COL32(235, 240, 245, a), m.text, AlignLeft, maxW, true);
                }
                else if (m.kind == Message::Big)
                {
                    const Box box = boxFor(sx0, sy0, sx1, sy1, hudLayout, AnchorCentre);
                    const float sz = std::max(24.0f, mapSize(box, 30.0f));
                    drawTextShadowed(mapX(box, kW * 0.5f), mapY(box, kH * 0.36f), sz, IM_COL32(255, 224, 128, a), m.text,
                                     AlignCentre, box.w * 0.85f, true);
                }
                else
                {
                    const Box box = boxFor(sx0, sy0, sx1, sy1, hudLayout, AnchorCentre);
                    const float sz = std::max(16.0f, mapSize(box, 18.0f));
                    drawTextShadowed(mapX(box, kW * 0.5f), mapY(box, kH * 0.84f), sz, IM_COL32(250, 250, 250, a), m.text,
                                     AlignCentre, box.w * 0.85f, true);
                }
            },
            [&](const MenuOverlay &menu) {
                const Box box = boxFor(sx0, sy0, sx1, sy1, hudLayout, AnchorLeft);
                const float sz = std::max(14.0f, mapSize(box, 14.5f));
                const float lineH = sz * 1.45f;
                const float w = std::max(220.0f, box.w * 0.34f);
                const float x0 = mapX(box, 28.0f);
                const float y0 = mapY(box, 42.0f);
                const float pad = sz * 0.6f;
                const float h = pad * 2.0f + lineH * (1.2f + static_cast<float>(menu.entries.size()));
                dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + w, y0 + h), IM_COL32(14, 16, 24, 215), 6.0f);
                dl->AddRect(ImVec2(x0, y0), ImVec2(x0 + w, y0 + h), IM_COL32(240, 120, 190, 190), 6.0f, 0, 1.5f);
                drawTextShadowed(x0 + pad, y0 + pad * 0.7f, sz * 1.1f, IM_COL32(255, 160, 215, 255), menu.title, AlignLeft,
                                 0.0f, true);
                float cy = y0 + pad + lineH * 1.15f;
                for (const MenuEntry &e : menu.entries)
                {
                    if (e.selected)
                        dl->AddRectFilled(ImVec2(x0 + 4.0f, cy - 2.0f), ImVec2(x0 + w - 4.0f, cy + lineH - 4.0f),
                                          IM_COL32(235, 95, 175, 110), 4.0f);
                    drawTextShadowed(x0 + pad, cy, sz, e.selected ? IM_COL32(255, 255, 255, 255) : IM_COL32(215, 220, 230, 240),
                                     e.label, AlignLeft, 0.0f, true);
                    if (!e.value.empty())
                        drawTextShadowed(x0 + w - pad, cy, sz, IM_COL32(180, 240, 255, 255), e.value, AlignRight, 0.0f,
                                         true);
                    cy += lineH;
                }
            },
            hudparts::gameHudShown());
    }
} // namespace vcs::luahud
