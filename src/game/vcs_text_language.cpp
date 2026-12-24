// See vcs_text_language.h.
#include "game/vcs_text_language.h"

#include "game/vcs_guest.h"
#include "menu/language.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace vcs::textlanguage
{
    namespace
    {
        using namespace vcs_guest;
        using vcs::menu::Language;
        constexpr uint32_t kTextTable = 0x0048A2A0u; // {entries, count, ...}; an entry: text, key[8], sorted by key
        std::atomic<int> g_language{-1};

        // a text of the table in Latin-1 small letters, "" when it has none
        std::string text(const uint8_t *ram, uint32_t entries, uint32_t count, const char *key)
        {
            uint32_t lo = 0, hi = count;
            while (lo < hi)
            {
                const uint32_t mid = (lo + hi) / 2, entry = entries + mid * 12u;
                const int c = std::strncmp(reinterpret_cast<const char *>(ram + entry + 4u), key, 8);
                if (c == 0)
                {
                    std::string s;
                    uint32_t at = rd32(ram, entry);
                    for (int n = 0; n < 16 && inRam(at, 2); ++n, at += 2)
                    {
                        const uint32_t ch = rd16(ram, at);
                        if (!ch)
                            break;
                        s += static_cast<char>((ch >= 'A' && ch <= 'Z') || (ch >= 0xC0 && ch <= 0xDE) ? ch + 32 : ch);
                    }
                    return s;
                }
                (c < 0 ? lo : hi) = c < 0 ? mid + 1 : mid;
            }
            return {};
        }

        int read(const uint8_t *ram)
        {
            const uint32_t table = rd32(ram, kTextTable);
            if (!table || !inRam(table, 8))
                return -1;
            const uint32_t entries = rd32(ram, table), count = rd32(ram, table + 4);
            if (!entries || !count || count > 20000 || !inRam(entries, count * 12u))
                return -1;
            // yes / sim / oui / ja / sì / sí: the last two by the word for a map
            const std::string yes = text(ram, entries, count, "FEM_YES");
            if (yes == "yes")
                return int(Language::English);
            if (yes == "sim")
                return int(Language::Portuguese);
            if (yes == "oui")
                return int(Language::French);
            if (yes == "ja")
                return int(Language::German);
            if (yes.size() == 2 && yes[0] == 's')
                return int(text(ram, entries, count, "FEB_MAP") == "mappa" ? Language::Italian : Language::Spanish);
            return -1;
        }
    }

    void onFrameKick(const uint8_t *rdram)
    {
        static uint32_t frame = 0;
        if (!rdram || frame++ % 16u)
            return;
        const int now = read(rdram);
        if (now >= 0 && g_language.exchange(now, std::memory_order_relaxed) != now) // (none while a text is being read)
            std::fprintf(stderr, "[gmenu] the game's text is in \"%s\"\n", vcs::menu::languageName(Language(now)));
    }

    int current() { return g_language.load(std::memory_order_relaxed); }
}
