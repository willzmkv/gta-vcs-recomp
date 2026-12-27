// See vcs_subtitle_names.h.
#include "game/vcs_subtitle_names.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_records.h"
#include "game/vcs_speakers.h"
#include "ps2_runtime_macros.h"

#include <atomic>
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

    void install(PS2Runtime &runtime) { vcs_hook::replace(runtime, kSetMessage, &setMessage, g_orig, "subnames"); }
}
