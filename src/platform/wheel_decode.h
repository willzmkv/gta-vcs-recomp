// [vcs][sa] Mouse wheel events -> whole wheel notches (header-only, no SDL: tested in selftest.cpp).
//
// Two things plain "round y away from zero" got wrong:
//  1. Shift + notched wheel on macOS (and some drivers) moves deltaY into deltaX while Shift is held (y == 0, x = -delta).
//     shiftX: with Shift held and y == 0, treat -x as the vertical wheel delta.
//  2. Touchpads / smooth wheels send many small fractional deltas per swipe; rounding each up turns one swipe into
//     many notches. accumulate: the first delta of a gesture emits one notch immediately (responsive light touch),
//     then accumulates fractional travel and emits one notch per whole 1.0. Whole deltas bypass gesture state.
#pragma once

#include <cmath>
#include <cstdint>

namespace wheeldecode
{
    constexpr uint64_t kGestureGapNs = 250000000ull; // a pause this long (or a direction change) starts a new gesture

    struct Decoder
    {
        float acc = 0.0f;    // fractional travel not yet given out as a notch (sign of the gesture)
        int lastSign = 0;    // direction of the last fractional delta
        uint64_t lastNs = 0; // time of the last fractional delta

        // Notches for one wheel event: positive = wheel up (away from the user), negative = down.
        // x / y as SDL gives them, flipped = SDL_MOUSEWHEEL_FLIPPED, shiftHeld = either Shift down.
        int decode(float x, float y, bool flipped, bool shiftHeld, uint64_t nowNs, bool shiftX, bool accumulate) noexcept
        {
            float v = y;
            if (shiftX && shiftHeld && std::fabs(y) < 1e-6f && std::fabs(x) > 1e-6f)
                v = -x;
            if (flipped)
                v = -v;
            if (!accumulate) // legacy decode: every nonzero event is at least one notch
                return static_cast<int>(v > 0.0f ? std::ceil(v - 0.01f) : std::floor(v + 0.01f));
            if (std::fabs(v) < 1e-6f)
                return 0;
            const float whole = std::round(v);
            if (std::fabs(v - whole) < 0.01f) // notched wheel: whole notches, no gesture state
            {
                acc = 0.0f;
                lastSign = 0;
                return static_cast<int>(whole);
            }
            const int s = v > 0.0f ? 1 : -1;
            int out = 0;
            if (s != lastSign || nowNs < lastNs || (nowNs - lastNs) > kGestureGapNs)
            {
                out = s; // new gesture: one notch at once, the next after a whole 1.0 more
                acc = v - static_cast<float>(s);
            }
            else
            {
                acc += v;
            }
            while (acc * static_cast<float>(s) >= 1.0f)
            {
                out += s;
                acc -= static_cast<float>(s);
            }
            lastSign = s;
            lastNs = nowNs;
            return out;
        }
    };
} // namespace wheeldecode
