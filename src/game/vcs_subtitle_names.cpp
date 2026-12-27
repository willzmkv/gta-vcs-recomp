// See vcs_subtitle_names.h.
#include "game/vcs_subtitle_names.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_records.h"
#include "game/vcs_speakers.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>

namespace vcs::subnames
{
    namespace
    {
        using vcs_guest::rd32;

        // (CHud, text, big): the message's text into CHud +0x1C (256 UTF-16 units), its kind into +0x21C. A leaf, called every
        // frame, and only with what stands first in the message queue (FUN_003B10C8, and FUN_003AEE80 for all of the HUD)
        constexpr uint32_t kSetMessage = 0x0031D8A8u;
        constexpr uint32_t kQueue = 0x00741210u; // the first message: the text's address in the text table ... +0xC when it began
        constexpr uint32_t kTextTables = 0x0048A2A0u;
        constexpr uint32_t kHud = 0x0048F374u, kOptions = 0x0048F3D0u;
        constexpr uint32_t kRect = 0x0006F000u; // guest scratch: the higher place, four floats
        constexpr uint32_t kMessage = 0x1Cu, kMessageKind = 0x21Cu, kMessageSize = 256u;

        std::atomic<bool> g_on{false}, g_plain{false};
        PS2Runtime::RecompiledFunction g_orig = nullptr;

        // game thread
        bool g_shown = false;
        struct Line
        {
            uint32_t text = 0, began = 0, missionTexts = 0;
            std::string key, name;
        } g_line;

        // "Vic Vance" -> "Vic", as the characters call each other; Phil Collins whole, for Phil is Phil Cassidy
        std::string shortName(const std::string &name)
        {
            return name == "Phil Collins" ? name : name.substr(0, name.find(' '));
        }

        // The key is searched once a line: a mission's texts can come back at an address another one's had
        const std::string &nameNow(const uint8_t *ram)
        {
            const uint32_t text = rd32(ram, kQueue), began = rd32(ram, kQueue + 0xCu), mission = rd32(ram, rd32(ram, kTextTables) + 0x10u);
            if (text != g_line.text || began != g_line.began || mission != g_line.missionTexts)
            {
                g_line = {text, began, mission, text ? records::keyOf(ram, text) : std::string(), {}};
                if (const char *who = speakers::of(g_line.key))
                    g_line.name = shortName(who);
            }
            return g_line.name;
        }

        bool colourCode(char16_t c) { return c < 128 && c && std::strchr("Ybghlprtwy", static_cast<char>(c)); }

        // The message with its name: ~y~ (the game's pink, Brief's colour for it), then the line in its own white
        std::u16string withName(const std::string &name, const uint8_t *text, size_t room)
        {
            std::u16string body;
            for (size_t i = 0; i < room; ++i)
            {
                char16_t c;
                std::memcpy(&c, text + i * 2, 2);
                if (!c)
                    break;
                body += c;
            }
            if (body.empty())
                return {};
            if (g_plain.load(std::memory_order_relaxed))
                for (size_t i = 0; i + 2 < body.size();)
                    if (body[i] == u'~' && body[i + 2] == u'~' && colourCode(body[i + 1]))
                        body.erase(i, 3);
                    else
                        ++i;
            return u"~y~" + std::u16string(name.begin(), name.end()) + u": ~w~" + body;
        }

        // The rows FUN_00262818 breaks a text into, `width` across: a word goes on the next row when it would pass the edge; a
        // letter's advance is rounded up to a whole unit
        int rowsOf(const uint8_t *ram, uint32_t font, uint32_t text, float left, float right)
        {
            const uint32_t options = rd32(ram, kOptions);
            const float scale = vcs_guest::rdf(ram, font + 0x20u) * (options && rd32(ram, options + 0x30u) ? 0.75f : 1.0f);
            const uint32_t letters = rd32(ram, font + 8u), count = rd32(ram, font) & 0xFFFFu, line = rd32(ram, font + 4u);
            const bool proportional = rd32(ram, font + 0x24u) != 0u;
            const auto at = [&](uint32_t a) { return rd32(ram, a & ~3u) >> ((a & 2u) * 8u) & 0xFFFFu; };
            const auto advance = [&](uint32_t c) {
                for (uint32_t i = 0; i < count; ++i)
                    if (const uint32_t e = letters + i * 14u; at(e + 8u) == c)
                        return static_cast<int>(std::ceil((proportional ? static_cast<int16_t>(at(e + 2u)) : static_cast<int>(line & 0xFFFFu)) * scale));
                return 0;
            };
            const int edge = static_cast<int>(right) - static_cast<int>(left);
            int rows = 1, row = 0, word = 0;
            const auto endWord = [&] {
                if (row > 0 && row + word > edge)
                {
                    ++rows;
                    row = 0;
                }
                row += word;
                word = 0;
            };
            for (uint32_t i = 0; i < kMessageSize; ++i)
            {
                const uint32_t c = at(text + i * 2u);
                if (!c)
                    break;
                if (c == u'~' && i + 2u < kMessageSize && at(text + i * 2u + 4u) == u'~')
                {
                    if (at(text + i * 2u + 2u) == u'n')
                    {
                        endWord();
                        ++rows;
                        row = 0;
                    }
                    i += 2u;
                }
                else if (c == u' ')
                {
                    endWord();
                    row += advance(c);
                }
                else
                    word += advance(c);
            }
            endWord();
            return rows;
        }

        PS2_GUEST_CC void setMessage(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_shown = false;
            const uint32_t hud = GPR_U32(ctx, 4), text = GPR_U32(ctx, 5);
            if (g_on.load(std::memory_order_relaxed) && vcs_guest::inRamMasked(text, kMessageSize * 2u) &&
                vcs_guest::inRamMasked(hud, kMessageKind + 1u))
                if (const std::string &name = nameNow(ram); !name.empty())
                {
                    const std::u16string line = withName(name, ram + (text & PS2_RAM_MASK), kMessageSize);
                    if (!line.empty() && line.size() < kMessageSize) // (longer: the line whole rather than the name)
                    {
                        uint8_t *to = ram + (hud & PS2_RAM_MASK);
                        std::memcpy(to + kMessage, line.c_str(), (line.size() + 1u) * 2u);
                        to[kMessageKind] = static_cast<uint8_t>(GPR_U32(ctx, 6));
                        g_shown = true;
                        ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                }
            g_orig(ram, ctx, runtime);
        }
    }

    void setOn(bool on) { g_on.store(on, std::memory_order_relaxed); }
    void setPlainLines(bool on) { g_plain.store(on, std::memory_order_relaxed); }
    bool shown() { return g_shown; }

    void beforeText(uint8_t *ram, R5900Context *ctx)
    {
        // render(font, string, x, y, colour, rect, wrap, shadow); the message is set from its rect's top (+0xC) down
        const uint32_t font = GPR_U32(ctx, 4), text = GPR_U32(ctx, 5), rect = GPR_U32(ctx, 9);
        if (!g_shown || text != rd32(ram, kHud) + kMessage)
            return;
        const float left = vcs_guest::rdf(ram, rect), bottom = vcs_guest::rdf(ram, rect + 4u), right = vcs_guest::rdf(ram, rect + 8u),
                    top = vcs_guest::rdf(ram, rect + 0xCu);
        const float height = std::ceil(static_cast<float>(rd32(ram, font + 4u) >> 16) * vcs_guest::rdf(ram, font + 0x20u));
        const float over = std::min(top, top + static_cast<float>(rowsOf(ram, font, text, left, right)) * height - bottom);
        if (!(over > 0.0f))
            return;
        const float higher[4] = {left, bottom, right, top - over}; // (the glyphs are cut at the rect: its bottom stays)
        std::memcpy(ram + kRect, higher, sizeof(higher));
        SET_GPR_U32(ctx, 9, kRect);
    }

    void install(PS2Runtime &runtime) { vcs_hook::replace(runtime, kSetMessage, &setMessage, g_orig, "subnames"); }
}
