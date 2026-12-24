// See vcs_saves.h. The file: "<slot> <mission>", 98,304 bytes, characters a host name cannot hold as %XX; its header from
// +0xF0 on, eight 32-bit words: a flag, the seconds, the minutes, the hour (of 12: the flag is 1 after noon), the day, the
// month and the year (game-internals.md 10b).
#include "game/vcs_saves.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <system_error>
#include <tuple>

namespace vcs::saves
{
    namespace
    {
        namespace fs = std::filesystem;
        fs::path g_card;

        // the host's name for it -> the card's bytes (Latin-1, as far as its letters go) -> UTF-8
        std::string decoded(const std::string &host)
        {
            std::string out;
            for (size_t i = 0; i < host.size(); ++i)
            {
                unsigned c = static_cast<unsigned char>(host[i]);
                unsigned hex = 0;
                if (c == '%' && i + 2 < host.size() && std::sscanf(host.c_str() + i + 1, "%2x", &hex) == 1)
                {
                    c = hex;
                    i += 2;
                }
                if (c < 0x80)
                    out += static_cast<char>(c);
                else
                {
                    out += static_cast<char>(0xC0 | (c >> 6));
                    out += static_cast<char>(0x80 | (c & 0x3F));
                }
            }
            return out;
        }
    }

    void setCard(const fs::path &mcRoot) { g_card = mcRoot; }

    std::array<Slot, 8> slots()
    {
        std::array<Slot, 8> out;
        std::array<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>, 8> newest{};
        std::error_code ec;
        for (fs::directory_iterator it(g_card / "BASLUS-21590GTA40001", ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code e;
            const std::u8string u8 = it->path().filename().u8string();
            const std::string name(u8.begin(), u8.end());
            if (name.size() < 3 || name[0] < '1' || name[0] > '8' || name[1] != ' ' || it->file_size(e) <= 0x17FFFu || e)
                continue; // (the size the game asks for)
            uint8_t header[0x10C] = {};
            std::ifstream file(it->path(), std::ios::binary);
            if (!file.read(reinterpret_cast<char *>(header), sizeof(header)) || std::memcmp(header, "SIMP", 4) != 0)
                continue;
            uint32_t w[7];
            std::memcpy(w, header + 0xF0, sizeof(w));
            const uint32_t hour = w[3] % 12u + (w[0] ? 12u : 0u);
            const std::tuple when{w[6], w[5], w[4], hour, w[2], w[1]};
            const size_t slot = static_cast<size_t>(name[0] - '1');
            if (out[slot].used && when <= newest[slot])
                continue;
            newest[slot] = when;
            Slot &s = out[slot];
            s.used = true;
            s.name = decoded(name.substr(2));
            char date[40];
            std::snprintf(date, sizeof(date), "%04u-%02u-%02u  %02u:%02u", w[6] % 10000u, w[5] % 100u, w[4] % 100u, hour, w[2] % 100u);
            s.date = date;
            s.written = static_cast<int64_t>(it->last_write_time(e).time_since_epoch().count());
        }
        return out;
    }
}
