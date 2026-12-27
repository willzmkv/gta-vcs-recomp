// Host frames in step with the display's refreshes (docs/PERFORMANCE.md, 2026-12-26). A timer at the display's rate and the
// display itself are two clocks: they drift apart, and each time the moment a frame is handed over crosses the moment the
// system takes one, a frame is shown twice and another not at all. Where the driver tells when each frame reached the screen
// (VK_EXT_present_timing), the timer follows the refreshes instead: a whole number of them apart, at a fixed point between
// two. Which point is safe depends on the system's compositor and on how long a frame takes, so it is found: eight are
// tried, and one that shows frames unevenly is left for the one that did so least.
//
// The method - a grid of refreshes kept from the feedback, no lock on a variable refresh or on a rate that is not a whole
// number of refreshes - is PengVIn's (GPL-3.0, crates/pengvin-vk/src/pacing/schedule.rs), written anew here.
//
// No clock and no lock of its own: main thread, times in steady_clock nanoseconds.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>

namespace platform
{
    class DisplayPace
    {
    public:
        struct Counts
        {
            uint64_t frames = 0;  // told of
            uint64_t uneven = 0;  // shown sooner or later after the one before than they were handed over, or never
            uint64_t moves = 0;   // the point between two refreshes changed
            uint64_t shown = 0;   // reached the screen, `waited` ns in all after they were handed over
            uint64_t waited = 0;
        };

        void setOn(bool on)
        {
            if (on == m_on)
                return;
            m_on = on;
            m_settled = m_windowFrames = m_windowUneven = 0;
            m_counts = {};
        }
        bool on() const { return m_on; }

        // Counted with it off too, for comparing. A frame handed over at `queued` started going out at `shown` (0: it never did). `refresh`: the display's period, 0
        // when not known; `variable`: it refreshes when a frame comes.
        void frameShown(uint64_t queued, uint64_t shown, uint64_t refresh, bool variable)
        {
            if (refresh != m_refresh || variable != m_variable)
            {
                const Counts counts = m_counts;
                const bool on = m_on;
                *this = DisplayPace{};
                m_on = on;
                m_counts = counts;
                m_refresh = refresh;
                m_variable = variable;
            }
            ++m_counts.frames;
            bool uneven = !shown;
            if (shown)
            {
                m_lastTold = shown;
                ++m_counts.shown;
                m_counts.waited += shown > queued ? shown - queued : 0u;
                if (!m_refresh || m_variable)
                    return;
                follow(shown);
                if (m_prevShown && shown > m_prevShown && queued > m_prevQueued)
                    uneven = m_unshown || refreshes(shown - m_prevShown) != refreshes(queued - m_prevQueued);
                m_unshown = false;
                m_prevShown = shown;
                m_prevQueued = queued;
            }
            else
                m_unshown = true;
            m_counts.uneven += uneven ? 1u : 0u;
            if (m_settled >= kSettle)
                judge(uneven);
        }

        // When the host frame after the one at `last` starts, `period` being the rate asked for; 0: leave it to the timer.
        uint64_t next(uint64_t last, uint64_t period, uint64_t now)
        {
            const uint64_t n = lockedRefreshes(period);
            if (!n || !m_origin || !last || now > m_lastTold + kStaleNs)
            {
                m_settled = 0;
                return 0;
            }
            const int64_t r = static_cast<int64_t>(m_refresh);
            const uint64_t base = last + n * m_refresh;
            const int64_t off = nearest(static_cast<int64_t>(base) - static_cast<int64_t>(m_origin) - r * m_point / kPoints);
            m_settled = std::abs(off) * 16 < r ? m_settled + 1u : 0u;
            return static_cast<uint64_t>(static_cast<int64_t>(base) - std::clamp(off, -r / 32, r / 32)); // no step anyone sees
        }

        // How many refreshes `period` is, within a 64th of one - the same rate on two clocks, or 60 and 59.94, not a cap set
        // a little under the display's; 0 when it is not (or the refresh varies)
        uint64_t lockedRefreshes(uint64_t period) const
        {
            if (!m_on || !m_refresh || variable() || !period)
                return 0;
            const uint64_t n = (period + m_refresh / 2) / m_refresh, whole = n * m_refresh;
            const uint64_t apart = whole > period ? whole - period : period - whole;
            return n && apart * 64 <= m_refresh ? n : 0;
        }

        const Counts &counts() const { return m_counts; }
        uint64_t refresh() const { return m_refresh; }
        bool variable() const { return m_variable || m_foundVariable; }
        int point() const { return m_point; }

        static constexpr int kPoints = 8;

    private:
        static constexpr uint64_t kStaleNs = 250'000'000; // nothing told for so long (window hidden, a load): the timer alone
        static constexpr uint32_t kSettle = 16;           // frames at the point before it is judged: those before are still shown
        static constexpr uint32_t kWindow = 64;           // frames a point is judged by
        static constexpr uint32_t kUnevenMost = 2;        // of them, before another point is tried
        static constexpr uint32_t kOutliers = 8;          // refreshes off the grid in a row before it is taken anew

        // `t` less the nearest whole number of refreshes: -r/2 .. r/2
        int64_t nearest(int64_t t) const
        {
            const int64_t r = static_cast<int64_t>(m_refresh);
            t %= r;
            return t >= r / 2 ? t - r : t < -(r / 2) ? t + r : t;
        }
        uint64_t refreshes(uint64_t ns) const { return (ns + m_refresh / 2) / m_refresh; }

        // The grid of refreshes follows the display's clock
        void follow(uint64_t shown)
        {
            if (!m_origin)
            {
                m_origin = shown;
                return;
            }
            const int64_t off = nearest(static_cast<int64_t>(shown) - static_cast<int64_t>(m_origin));
            const bool outlier = std::abs(off) * 8 > static_cast<int64_t>(m_refresh);
            // a quarter of the frames between two refreshes: a display said to be fixed that is not (or whose times are
            // not to be relied on). Until its refresh changes.
            m_offGrid += outlier ? 1u : 0u;
            if (++m_followed >= kWindow)
            {
                m_foundVariable = m_foundVariable || m_offGrid * 4u >= kWindow;
                m_followed = m_offGrid = 0;
            }
            if (outlier)
            {
                if (++m_outliers >= kOutliers)
                {
                    m_origin = shown;
                    m_outliers = 0;
                }
                return;
            }
            m_outliers = 0;
            // the refresh just told of, not the first one: `refresh` is rounded, and the error would grow with the distance
            m_origin = static_cast<uint64_t>(static_cast<int64_t>(shown) - off + off / 4);
        }

        void judge(bool uneven)
        {
            m_windowUneven += uneven ? 1u : 0u;
            if (++m_windowFrames < kWindow)
                return;
            const uint32_t bad = m_windowUneven;
            m_windowFrames = m_windowUneven = 0;
            for (uint32_t &b : m_bad)
                b -= b / 4; // a point found bad in a heavy scene is not bad for ever
            m_bad[static_cast<size_t>(m_point)] = bad;
            if (bad < kUnevenMost)
                return;
            int best = m_point;
            for (int k = 1; k < kPoints; ++k) // far from the bad one first
                if (const int p = (m_point + k * 3) % kPoints; m_bad[static_cast<size_t>(p)] + 1u < m_bad[static_cast<size_t>(best)])
                    best = p;
            if (best == m_point)
                return;
            m_point = best;
            m_settled = 0;
            ++m_counts.moves;
        }

        bool m_on = false, m_variable = false, m_foundVariable = false, m_unshown = false;
        uint64_t m_refresh = 0, m_origin = 0, m_lastTold = 0, m_prevShown = 0, m_prevQueued = 0;
        uint32_t m_outliers = 0, m_followed = 0, m_offGrid = 0, m_settled = 0, m_windowFrames = 0, m_windowUneven = 0;
        int m_point = 2; // of kPoints, after a refresh
        std::array<uint32_t, kPoints> m_bad{};
        Counts m_counts;
    };
}
