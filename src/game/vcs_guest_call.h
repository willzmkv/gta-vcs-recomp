// Calls of the game's own short routines from the frame kick, for what the global menu shows (vcs_records.cpp, vcs_map.cpp),
// and the game's texts as UTF-8.
#pragma once

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_prompts.h"

#include <cstdint>
#include <string>

namespace vcs::guestcall
{
    constexpr uint32_t kReturnSentinel = 0x0000FFF0u; // no function there
    constexpr uint32_t kItemSize = 0x100u;
    constexpr uint32_t kFindText = 0x003FB1A8u; // (text object, key) -> UTF-16
    constexpr uint32_t kText = 0x0048A2A0u;     // the text object; the routines make one when there is none

    // The game's UTF-16 to UTF-8: `~n~` is a new line, a control's token its name between `from` and `to`, the colours go.
    inline std::string textAt(const uint8_t *ram, uint32_t at, char from = '[', char to = ']')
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
            const uint32_t c = vcs_guest::rd16(ram, at);
            if (!c)
                break;
            if (c == '~' && vcs_guest::rd16(ram, at + 4) == '~')
            {
                const uint32_t token = vcs_guest::rd16(ram, at + 2);
                if (token == 'n')
                    out += '\n';
                else if (const std::string name = prompts::controlName(static_cast<char16_t>(token)); !name.empty())
                    out += from + name + to;
                n += 2;
                at += 4;
            }
            else
                put(c);
        }
        return out;
    }

    inline std::string trimmed(const std::string &s)
    {
        const size_t from = s.find_first_not_of(" \n"), to = s.find_last_not_of(" \n");
        return from == std::string::npos ? "" : s.substr(from, to - from + 1);
    }

    // One bounded call of a routine that never waits: it reads the game's state and writes a text or a table entry
    // (DECISIONS.md, 2026-12-23).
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

        // kItemSize bytes of the game's stack for what a routine is given (16-byte aligned)
        uint32_t item() const { return ((GPR_U32(m_ctx, 29) & 0x01FFFFFFu) - kItemSize - 0x40u) & ~0xFu; }
        // the text object is there, and the stack has room
        bool ready() const { return vcs_guest::rd32(m_ram, kText) && vcs_guest::inRam(item() - 0x4000u, 0x4000u + kItemSize); }
        bool stopping() const { return m_stopping; }

    private:
        uint8_t *m_ram;
        R5900Context *m_ctx;
        PS2Runtime *m_runtime;
        bool m_ok = true, m_stopping = false;
    };
}
