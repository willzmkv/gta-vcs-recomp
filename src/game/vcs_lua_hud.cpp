// [vcs][sa] Dear ImGui renderer for Lua script HUD overlays (see game/vcs_lua_hud.h).
#include "game/vcs_lua_hud.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace vcs::luahud
{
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
        ImFont *font = ImGui::GetFont();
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
                else
                {
                    const float x = mapX(box, it.x);
                    const float y = mapY(box, it.y);
                    const float sz = std::max(8.0f, mapSize(box, it.size));
                    const float wrap = it.w > 0.0f ? (it.w * box.w / kW) : 0.0f;
                    drawTextShadowed(x, y, sz, col, it.text, it.align, wrap, it.shadow);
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
            });
    }
} // namespace vcs::luahud
