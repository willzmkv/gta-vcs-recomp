// [vcs][sa] Responsive layout metrics for Global Menu 2.0.0 (Master Plan Task 5.6, #48-#53).
// Pure math over viewport dimensions (zero ImGui dependency; headless-testable).
#pragma once

#include <algorithm>
#include <cmath>

namespace ui
{
    struct MenuFit
    {
        float panelW = 860.0f;
        float panelH = 600.0f;
        float scale = 1.0f;
        float rowHeight = 32.0f;
        float sidebarW = 200.0f;
        float helpCardH = 74.0f;
        int columns = 2; // 1 on narrow viewports (< 760 px), 2 on standard/wide
        bool compact = false;

        static MenuFit compute(float viewW, float viewH, bool touchOrGamepad = false) noexcept
        {
            MenuFit f;
            const float w = std::max(320.0f, viewW);
            const float h = std::max(240.0f, viewH);
            f.scale = std::clamp(std::min(w / 1280.0f, h / 720.0f), 0.75f, 2.0f);
            f.compact = (w < 760.0f || h < 480.0f);
            f.columns = f.compact ? 1 : 2;
            const float margin = f.compact ? 16.0f : 40.0f * f.scale;
            f.panelW = std::clamp(w - margin * 2.0f, 300.0f, 1180.0f * f.scale);
            f.panelH = std::clamp(h - margin * 2.0f, 220.0f, 780.0f * f.scale);
            f.rowHeight = std::round((touchOrGamepad ? 38.0f : 30.0f) * f.scale);
            f.sidebarW = f.compact ? 0.0f : std::round(std::clamp(f.panelW * 0.22f, 160.0f, 260.0f * f.scale));
            f.helpCardH = std::round((f.compact ? 64.0f : 78.0f) * f.scale);
            return f;
        }
    };
} // namespace ui
