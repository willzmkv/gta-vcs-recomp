// See vcs_records.h.
#include "game/vcs_records.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_prompts.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>

namespace vcs::records
{
    namespace
    {
        using vcs_guest::rd16;
        using vcs_guest::rd32;
        using vcs_guest::rdf;

        constexpr uint32_t kStatLine = 0x0028B2C0u;      // (line): its name and value into the two buffers; past the last: their number
        constexpr uint32_t kScrollLine = 0x001574E0u;    // (scroll list item, line) -> the line's text; the item's +0xE0 is what it lists
        constexpr uint32_t kRatingNumber = 0x0028B0D0u;  // CStats' criminal rating
        constexpr uint32_t kFindText = 0x003FB1A8u;      // (text object, key) -> UTF-16
        constexpr uint32_t kText = 0x0048A2A0u;          // the text object; the routines make one when there is none
        constexpr uint32_t kName = 0x004FF3C8u, kValue = 0x004FF5C8u; // UTF-16, 256 each
        constexpr uint32_t kMessages = 0x0072CB70u;      // the previous briefs: 20 of 8 words, the newest first, a null text ends them
        constexpr uint32_t kRatingKeys = 0x004B0DE8u;    // "RATNG1".."RATNG52", 8 bytes each; below 0 "RATNG53".. in kBadRatingKeys
        constexpr uint32_t kBadRatingKeys = 0x004B0DC0u;
        constexpr uint32_t kBusted = 0x004CD398u, kPlayerInFocus = 0x004CD128u, kPlayerMoney = 0x004E49D0u, kPlayerSize = 400;
        constexpr uint32_t kProgress = 0x004CD18Cu, kProgressTotal = 0x004CD190u;
        constexpr uint32_t kReturnSentinel = 0x0000FFF0u; // no function there
        constexpr uint32_t kScrollKind = 0xE0u, kBriefKind = 3u, kItemSize = 0x100u;
        constexpr uint32_t kMaxLines = 400;

        std::atomic<bool> g_asked{false}, g_portuguese{false};
        std::mutex g_mutex;
        std::shared_ptr<const Snapshot> g_snapshot;

        // The game's UTF-16 to UTF-8: `~n~` is a new line, a control's token its name in brackets, the colours go.
        std::string textAt(const uint8_t *ram, uint32_t at)
        {
            std::string out;
            auto put = [&](uint32_t c) {
                if (c < 0x80)
                    out += static_cast<char>(c);
                else if (c < 0x800)
                    (out += static_cast<char>(0xC0 | (c >> 6))) += static_cast<char>(0x80 | (c & 0x3F));
                else
                    ((out += static_cast<char>(0xE0 | (c >> 12))) += static_cast<char>(0x80 | ((c >> 6) & 0x3F))) +=
                        static_cast<char>(0x80 | (c & 0x3F));
            };
            for (int n = 0; at && n < 256; ++n, at += 2)
            {
                const uint32_t c = rd16(ram, at);
                if (!c)
                    break;
                if (c == '~' && rd16(ram, at + 4) == '~')
                {
                    const uint32_t token = rd16(ram, at + 2);
                    if (token == 'n')
                        out += '\n';
                    else if (const std::string name = prompts::controlName(static_cast<char16_t>(token), g_portuguese); !name.empty())
                        out += "[" + name + "]";
                    n += 2;
                    at += 4;
                }
                else
                    put(c);
            }
            return out;
        }

        std::string trimmed(const std::string &s)
        {
            const size_t from = s.find_first_not_of(" \n"), to = s.find_last_not_of(" \n");
            return from == std::string::npos ? "" : s.substr(from, to - from + 1);
        }

        // One bounded call of a routine that only reads the game's state and writes text (DECISIONS.md, 2026-12-23).
        class Caller
        {
        public:
            Caller(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime) : m_ram(ram), m_ctx(ctx), m_runtime(runtime) {}

            bool operator()(uint32_t function, uint32_t a0, uint32_t a1, uint32_t &result)
            {
                const PS2Runtime::RecompiledFunction fn = m_runtime->lookupFunction(function);
                if (!fn || !m_ok)
                    return false;
                const R5900Context saved = *m_ctx;
                SET_GPR_U32(m_ctx, 29, item() - 0x40u);
                SET_GPR_U32(m_ctx, 4, a0);
                SET_GPR_U32(m_ctx, 5, a1);
                {
                    vcs_hook::CheckpointDefer defer;
                    m_ok = vcs_hook::callGuest(fn, function, kReturnSentinel, m_ram, m_ctx, m_runtime) ||
                           vcs_hook::finishGuestCall(kReturnSentinel, m_ram, m_ctx, m_runtime);
                }
                if (!m_ok && (g_checkpointUnwind || m_runtime->isStopRequested()))
                {
                    m_stopping = true;
                    return false;
                }
                result = GPR_U32(m_ctx, 2);
                *m_ctx = saved;
                return m_ok;
            }

            // room on the game's stack for a scroll list's item
            uint32_t item() const { return ((GPR_U32(m_ctx, 29) & 0x01FFFFFFu) - kItemSize - 0x40u) & ~0xFu; }
            bool stopping() const { return m_stopping; }

        private:
            uint8_t *m_ram;
            R5900Context *m_ctx;
            PS2Runtime *m_runtime;
            bool m_ok = true, m_stopping = false;
        };

        // FUN_0028A6B0, which gives the key as a string object of the game's
        uint32_t ratingKey(const uint8_t *ram, int32_t rating)
        {
            if (rating < 0)
                return kBadRatingKeys + 8u * (rating < -5999 ? 4 : rating < -3999 ? 3 : rating < -1999 ? 2 : rating < -499 ? 1 : 0);
            static constexpr int32_t kBelow[] = {20,    50,    75,    100,   120,   150,   200,   240,    270,    300,    335,    370,    400,
                                                 450,   500,   550,   600,   610,   650,   700,   850,    1000,   1005,   1150,   1300,   1500,
                                                 1700,  2000,  2100,  2300,  2500,  2750,  3000,  3500,   4000,   5000,   7500,   10000,  20000,
                                                 30000, 40000, 50000, 65000, 80000, 100000, 150000, 200000, 300000, 375000, 500000, 1000000};
            uint32_t n = uint32_t(std::upper_bound(std::begin(kBelow), std::end(kBelow), rating) - std::begin(kBelow));
            if (n == 24 && int32_t(rd32(ram, kBusted)) < 1)
                n = 23;
            if (n == std::size(kBelow) && int32_t(rd32(ram, kPlayerMoney + ram[kPlayerInFocus] * kPlayerSize)) < 10000001)
                --n;
            return kRatingKeys + 8u * n;
        }

        void readStats(Snapshot &out, uint8_t *ram, Caller &call)
        {
            const float total = rdf(ram, kProgressTotal);
            out.complete = total != 0 ? std::clamp(rdf(ram, kProgress) * 100.0f / total, 0.0f, 100.0f) : 0.0f;
            uint32_t rating = 0, text = 0, lines = 0, unused = 0;
            if (call(kRatingNumber, 0, 0, rating) && call(kFindText, rd32(ram, kText), ratingKey(ram, int32_t(rating)), text))
                out.rating = trimmed(textAt(ram, text));
            if (!call(kStatLine, 0x7FFFFFFFu, 0, lines))
                return;
            bool joined = false; // the line before has its value on this one
            for (uint32_t i = 0; i < std::min(lines, kMaxLines); ++i)
            {
                std::memset(ram + kName, 0, 2);
                std::memset(ram + kValue, 0, 2);
                if (!call(kStatLine, i, 0, unused))
                    return;
                const std::string name = textAt(ram, kName);
                Stat s{trimmed(name), trimmed(textAt(ram, kValue)), !name.empty() && name[0] == ' '};
                if (s.name.empty() && joined)
                    out.stats.back().value = s.value;
                else if (!s.name.empty() || !s.value.empty())
                    out.stats.push_back(s);
                joined = !s.name.empty() && s.value.empty();
            }
        }

        void readMessages(Snapshot &out, uint8_t *ram, Caller &call)
        {
            uint32_t count = 0;
            while (count < 20 && rd32(ram, kMessages + count * 32))
                ++count;
            const uint32_t item = call.item();
            std::memset(ram + item, 0, kItemSize);
            vcs_guest::wr32(ram, item + kScrollKind, kBriefKind);
            for (uint32_t i = 0; i < count; ++i)
            {
                uint32_t text = 0;
                if (!call(kScrollLine, item, count - 1 - i, text)) // (its line 0 is the oldest)
                    return;
                if (std::string s = trimmed(textAt(ram, text)); !s.empty())
                    out.messages.push_back(std::move(s));
            }
        }
    }

    void ask(bool portuguese)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_snapshot.reset();
        g_portuguese = portuguese;
        g_asked = true;
    }

    std::shared_ptr<const Snapshot> snapshot()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_snapshot;
    }

    bool onFrameKick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_asked.load(std::memory_order_relaxed) || !rdram || !ctx || !runtime)
            return true;
        g_asked = false;
        auto made = std::make_shared<Snapshot>();
        Caller call(rdram, ctx, runtime);
        if (rd32(rdram, kText) && vcs_guest::inRam(call.item() - 0x4000u, 0x4000u + kItemSize))
        {
            readMessages(*made, rdram, call);
            readStats(*made, rdram, call);
        }
        if (call.stopping())
            return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_asked) // asked again meanwhile: the next frame's
            g_snapshot = std::move(made);
        return true;
    }
}
