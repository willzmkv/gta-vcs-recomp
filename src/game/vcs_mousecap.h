// [vcs][sa] Mouse capture wish as a small pure state machine (header-only, tested in selftest.cpp).
//
// Releases capture cleanly on focus loss (Alt+Tab), menus (F2 / trainer / pause menu), or Escape.
// When mouse.recapture (VCS_MOUSE_RECAPTURE, default 1) is enabled:
//  - Capture released by focus loss or a menu automatically resumes once focus returns, no menu is up,
//    and no mouse button is currently held (preventing accidental gunfire on return).
//  - Capture released by Escape only auto-resumes if a menu actually opened afterward (e.g. Esc -> pause menu -> close);
//    an Esc that opened no menu keeps the cursor free until a left click.
// When recapture == false: every release requires an explicit left click to recapture.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace vcs::mousecap
{
    enum class Why : uint8_t
    {
        None,
        Click,  // taken: left click in focused window
        Auto,   // taken: release cause ended (recapture)
        Focus,  // let go: window lost keyboard focus
        Menu,   // let go: settings menu / trainer / pause menu
        Escape, // let go: Escape pressed
    };

    inline const char *whyName(Why w) noexcept
    {
        switch (w)
        {
        case Why::Click: return "click";
        case Why::Auto: return "auto";
        case Why::Focus: return "focus";
        case Why::Menu: return "menu";
        case Why::Escape: return "esc";
        default: return "none";
        }
    }

    struct In
    {
        bool focused = false;     // window has keyboard focus
        bool menu = false;        // settings menu, trainer, or pause menu has input
        bool hidden = false;      // hidden test run: never captured
        bool allowed = false;     // mouse camera / free aim / freecam wants capture
        bool escPressed = false;  // Escape went down this frame
        bool leftPressed = false; // left mouse button went down this frame
        bool buttonsHeld = false; // any mouse button is down now
        bool recapture = true;    // mouse.recapture (VCS_MOUSE_RECAPTURE)
        int64_t nowMs = 0;
    };

    struct Event
    {
        int64_t ms = 0;
        Why why = Why::None;
    };

    struct State
    {
        bool want = false;
        bool resume = true;    // start armed so a freshly focused game window captures cleanly once no menu is up
        bool needMenu = false; // (Escape) resume only after a menu actually showed
        uint32_t clicks = 0, autos = 0, releases = 0;
        uint32_t wheelIgnored = 0;
        Event ring[16]{};
        uint32_t n = 0;
    };

    inline void noteTransition(State &s, Why w, int64_t ms) noexcept { s.ring[s.n++ % 16u] = {ms, w}; }

    inline void captureStep(State &s, const In &in) noexcept
    {
        if (s.want)
        {
            const Why w = (!in.focused || in.hidden || !in.allowed) ? Why::Focus
                          : in.menu                                 ? Why::Menu
                          : in.escPressed                           ? Why::Escape
                                                                    : Why::None;
            if (w == Why::None)
                return;
            s.want = false;
            s.resume = in.recapture;
            s.needMenu = (w == Why::Escape);
            ++s.releases;
            noteTransition(s, w, in.nowMs);
            return;
        }
        if (in.menu)
            s.needMenu = false;
        if (!in.focused || in.menu || in.hidden || !in.allowed)
            return;
        if (in.leftPressed)
        {
            s.want = true;
            s.resume = false;
            s.needMenu = false;
            ++s.clicks;
            noteTransition(s, Why::Click, in.nowMs);
        }
        else if (s.resume && in.recapture && !s.needMenu && !in.buttonsHeld)
        {
            s.want = true;
            s.resume = false;
            ++s.autos;
            noteTransition(s, Why::Auto, in.nowMs);
        }
    }

    inline std::string captureLine(const State &s, bool captured, bool focused, bool menu, bool recapture, int64_t nowMs)
    {
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "want=%d captured=%d focused=%d menu=%d recapture=%d resume=%d need_menu=%d clicks=%u autos=%u "
                      "releases=%u wheel_ignored=%u last=",
                      s.want ? 1 : 0, captured ? 1 : 0, focused ? 1 : 0, menu ? 1 : 0, recapture ? 1 : 0,
                      s.resume ? 1 : 0, s.needMenu ? 1 : 0, s.clicks, s.autos, s.releases, s.wheelIgnored);
        std::string out = buf;
        const uint32_t count = s.n < 16u ? s.n : 16u;
        for (uint32_t i = 0; i < count; ++i)
        {
            const Event &e = s.ring[(s.n - count + i) % 16u];
            std::snprintf(buf, sizeof(buf), "%s%s@-%lldms", i ? "," : "", whyName(e.why),
                          static_cast<long long>(nowMs - e.ms));
            out += buf;
        }
        if (count == 0u)
            out += "-";
        return out;
    }
} // namespace vcs::mousecap
