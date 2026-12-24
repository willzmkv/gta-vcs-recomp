// See vcs_records.h.
#include "game/vcs_records.h"

#include "game/vcs_guest.h"
#include "game/vcs_guest_call.h"
#include "game/vcs_hook.h"
#include "game/vcs_speakers.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace vcs::records
{
    namespace
    {
        using guestcall::Caller;
        using guestcall::kFindText;
        using guestcall::kItemSize;
        using guestcall::kText;
        using guestcall::trimmed;
        using vcs_guest::rd32;
        using vcs_guest::rdf;

        constexpr uint32_t kStatLine = 0x0028B2C0u;      // (line): its name and value into the two buffers; past the last: their number
        constexpr uint32_t kScrollLine = 0x001574E0u;    // (scroll list item, line) -> the line's text; the item's +0xE0 is what it lists
        constexpr uint32_t kRatingNumber = 0x0028B0D0u;  // CStats' criminal rating
        constexpr uint32_t kName = 0x004FF3C8u, kValue = 0x004FF5C8u; // UTF-16, 256 each
        constexpr uint32_t kMessages = 0x0072CB70u;      // the previous briefs: 20 of 8 words, the newest first, a null text ends them
        constexpr uint32_t kRatingKeys = 0x004B0DE8u;    // "RATNG1".."RATNG52", 8 bytes each; below 0 "RATNG53".. in kBadRatingKeys
        constexpr uint32_t kBadRatingKeys = 0x004B0DC0u;
        constexpr uint32_t kBusted = 0x004CD398u, kPlayerInFocus = 0x004CD128u, kPlayerMoney = 0x004E49D0u, kPlayerSize = 400;
        constexpr uint32_t kProgress = 0x004CD18Cu, kProgressTotal = 0x004CD190u;
        constexpr uint32_t kScrollKind = 0xE0u, kBriefKind = 3u;
        constexpr uint32_t kMaxLines = 400;

        std::atomic<bool> g_asked{false};
        std::mutex g_mutex;
        std::shared_ptr<const Snapshot> g_snapshot;

        using guestcall::textAt;

        // ---- the messages' kinds: who adds them (game-internals.md 6m) ----
        constexpr uint32_t kAddMessage = 0x003AF768u; // (text, six numbers, string): into the list
        constexpr uint32_t kSubtitle = 0x003AF160u;   // (text, time, ...): shown now, and added
        constexpr uint32_t kFromSpeech = 0x001C6F14u, kSpeechShown = 0x001C6EBCu; // return addresses: a mission's spoken line starts
        constexpr uint32_t kFromHelp = 0x0031C1E8u;                              // the help box
        PS2Runtime::RecompiledFunction g_origAdd = nullptr, g_origSubtitle = nullptr;
        std::unordered_map<uint32_t, Message::Kind> g_kinds; // by the text's address; game thread

        PS2_GUEST_CC void subtitle(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_kinds[GPR_U32(ctx, 4)] = GPR_U32(ctx, 31) == kSpeechShown ? Message::Dialogue : Message::Other;
            g_origSubtitle(ram, ctx, runtime);
        }
        // the key of a text of the game's, from the main table or the mission's: {entries, count}, 12 bytes each {text, key[8]}
        std::string keyOf(const uint8_t *ram, uint32_t text)
        {
            for (const uint32_t table : {rd32(ram, kText) + 0x10u, rd32(ram, kText)})
            {
                const uint32_t entries = rd32(ram, table), count = rd32(ram, table + 4u);
                if (count > 20000u || !vcs_guest::inRam(entries, count * 12u))
                    continue;
                for (uint32_t i = 0; i < count; ++i)
                    if (const uint32_t e = entries + i * 12u; rd32(ram, e) == text)
                    {
                        char key[9] = {};
                        std::memcpy(key, ram + (e & PS2_RAM_MASK) + 4u, 8);
                        return key;
                    }
            }
            return {};
        }

        PS2_GUEST_CC void addMessage(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t from = GPR_U32(ctx, 31);
            if (from != kSubtitle + 0xBCu) // (0x3AF21C: subtitle() above has it)
                g_kinds[GPR_U32(ctx, 4)] = from == kFromSpeech ? Message::Dialogue : from == kFromHelp ? Message::Help : Message::Other;
            static const bool log = std::getenv("VCS_BRIEF_LOG") != nullptr; // every message as it comes: who adds it, its key
            if (log)
                std::fprintf(stderr, "[brief] from 0x%x: %s kind %d\n", from, keyOf(ram, GPR_U32(ctx, 4)).c_str(), int(g_kinds[GPR_U32(ctx, 4)]));
            g_origAdd(ram, ctx, runtime);
        }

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
                Message m;
                if (m.text = trimmed(textAt(ram, text, '\x01', '\x02')); m.text.empty())
                    continue;
                const uint32_t source = rd32(ram, kMessages + i * 32);
                if (const auto kind = g_kinds.find(source); kind != g_kinds.end())
                    m.kind = kind->second;
                if (const char *speaker = m.kind == Message::Help ? nullptr : speakers::of(keyOf(ram, source)))
                {
                    m.kind = Message::Dialogue;
                    m.speaker = speaker;
                }
                out.messages.push_back(std::move(m));
            }
        }
    }

    void ask()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_snapshot.reset();
        g_asked = true;
    }

    std::shared_ptr<const Snapshot> snapshot()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_snapshot;
    }

    void install(PS2Runtime &runtime)
    {
        vcs_hook::replace(runtime, kAddMessage, &addMessage, g_origAdd, "records");
        vcs_hook::replace(runtime, kSubtitle, &subtitle, g_origSubtitle, "records");
    }

    bool onFrameKick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_asked.load(std::memory_order_relaxed) || !rdram || !ctx || !runtime)
            return true;
        g_asked = false;
        auto made = std::make_shared<Snapshot>();
        Caller call(rdram, ctx, runtime);
        if (call.ready())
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
