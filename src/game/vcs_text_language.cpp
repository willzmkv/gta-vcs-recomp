// See vcs_text_language.h.
#include "game/vcs_text_language.h"

#include "game/vcs_guest.h"
#include "game/vcs_gxt.h"
#include "game/vcs_hook.h"
#include "menu/language.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_disc_image.h"
#include "settings/settings.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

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

        // ---- the language chosen --------------------------------------------------------------------------------------
        constexpr const char *kSetting = "game.language";
        enum Choice { Automatic, English, Portuguese, French, German, Italian, Spanish }; // vcs.ini and the launcher have the numbers

        constexpr uint32_t kPreference = 0x004CD17Cu;  // which file the text comes from: 0 ENGLISH, FRENCH, GERMAN, ITALIAN, 4 SPANISH
        constexpr uint32_t kReadText = 0x003FA960u;    // (text object): MAIN
        constexpr uint32_t kReadMission = 0x003FADB0u; // (text object, name): a mission's
        constexpr uint32_t kSwitch = 0x002AF4E8u;      // (menu object, language): the pause menu's own change of language
        constexpr uint32_t kPadRead = 0x00449488u;     // scePadRead, once a frame, before the game does anything in it
        // The menu object only lends its byte +0x4C, the language it shows. Not that object: the end of a buffer only the
        // statistics' values are written to (vcs_records.cpp).
        constexpr uint32_t kMenuObject = 0x004FF6C8u, kShown = 0x4Cu;

        PS2Runtime::RecompiledFunction g_origReadText = nullptr, g_origReadMission = nullptr, g_origPadRead = nullptr;
        std::atomic<bool> g_reload{false};
        std::atomic<uint32_t> g_own{0}; // the game's own preference, for Automatic
        std::mutex g_mutex;
        std::string g_ready, g_read; // the files' state, and the one the text in memory was read in
        bool g_everRead = false;

        int choice() { return settings::value(kSetting); }
        uint32_t fileFor(int c) { return c == Automatic ? g_own.load() : c >= French ? uint32_t(c - French + 1) : 0u; }

        // what the disc's file for English holds
        struct Disc
        {
            bool known = false, english = true, portuguese = false;
        };
        Disc disc()
        {
            static std::mutex mutex;
            static Disc d;
            std::lock_guard<std::mutex> lock(mutex);
            if (!d.known && ps2_disc::image())
            {
                d.known = true;
                gxt::File file;
                if (gxt::parse(gxt::readDisc("ENGLISH.GXT"), file))
                    if (const auto yes = file[0].second.find("FEM_YES"); yes != file[0].second.end())
                    {
                        std::u16string t = yes->second;
                        for (char16_t &c : t)
                            c = c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c;
                        d.english = t == u"yes";
                        d.portuguese = t == u"sim";
                    }
                if (!d.english)
                    std::fprintf(stderr, "[language] the disc's ENGLISH.GXT holds a translation%s\n", d.portuguese ? " (Portuguese)" : "");
            }
            return d;
        }

        void setPreference(uint8_t *ram)
        {
            static bool first = true;
            if (std::exchange(first, false))
                g_own = rd32(ram, kPreference);
            wr32(ram, kPreference, fileFor(choice()));
        }

        PS2_GUEST_CC void readText(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            setPreference(ram);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_read = g_ready;
                g_everRead = true;
            }
            g_origReadText(ram, ctx, runtime);
        }
        PS2_GUEST_CC void readMission(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            setPreference(ram);
            g_origReadMission(ram, ctx, runtime);
        }

        // The change while the game runs: a guest tail call of the menu's routine in place of the pad read's return (as
        // VCS_TEST_SAVE does), so that whatever waits inside it unwinds and resumes. It stops the clock, reads the text and
        // the mission's, and starts the clock again.
        PS2_GUEST_CC void padRead(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_origPadRead(ram, ctx, runtime);
            if (!g_reload.load(std::memory_order_relaxed) || g_checkpointUnwind || !rd32(ram, kTextTable) || !g_reload.exchange(false))
                return;
            const uint32_t file = fileFor(choice());
            wr32(ram, kPreference, 0x7Fu); // none of them: the routine does nothing for the one it has
            ram[kMenuObject + kShown] = 0x7F;
            SET_GPR_U32(ctx, 4, kMenuObject);
            SET_GPR_U32(ctx, 5, file);
            ctx->pc = kSwitch;
            std::fprintf(stderr, "[language] reading the text again (file %u)\n", file);
        }
    }

    void registerSettings(void (*changed)())
    {
        settings::Spec s;
        s.key = kSetting;
        s.page = "Display";
        s.section = "Language";
        s.label = "Game language";
        s.help = "The language of the subtitles, the missions and every menu, changed at once. Automatic: the disc's. Portuguese is "
                 "WanntedReneggade's translation, the mod \"PT-BR (VCS.rec)\" that comes with the game; the others are the disc's own. "
                 "The voices stay in English.";
        s.type = settings::Type::Choice;
        s.choices = {{"Automatic", Automatic}, {"English", English}, {"Português (Brasil)", Portuguese}, {"Français", French},
                     {"Deutsch", German}, {"Italiano", Italian}, {"Español", Spanish}};
        s.defaultValue = Automatic;
        s.env = "VCS_LANGUAGE";
        s.onChange = [changed](int) { changed(); };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        vcs_hook::replace(runtime, kReadText, &readText, g_origReadText, "language");
        vcs_hook::replace(runtime, kReadMission, &readMission, g_origReadMission, "language");
        vcs_hook::replace(runtime, kPadRead, &padRead, g_origPadRead, "language");
    }

    // A Portuguese disc is an old fan translation; the one that comes with the game takes its place.
    bool usesMod(bool switchedOn) { return choice() == Portuguese || (choice() == Automatic && (switchedOn || disc().portuguese)); }
    bool decidesMod() { return choice() != Automatic || disc().portuguese; }

    std::vector<uint8_t> english()
    {
        if (choice() != English || disc().english)
            return {};
        // AMERICAN.GXT, which the game never reads, has the text in English but for some twenty lines: those stay
        gxt::File file, american;
        if (!gxt::parse(gxt::readDisc("ENGLISH.GXT"), file) || !gxt::parse(gxt::readDisc("AMERICAN.GXT"), american))
            return {};
        size_t left = 0;
        for (auto &[name, table] : file)
        {
            const gxt::Table *from = nullptr;
            for (const auto &[n, t] : american)
                if (n == name)
                    from = &t;
            for (auto &[key, text] : table)
                if (const auto it = from ? from->find(key) : gxt::Table::const_iterator{}; from && it != from->end())
                    text = it->second;
                else
                    ++left;
        }
        std::fprintf(stderr, "[language] English from the disc's AMERICAN.GXT (%zu lines it lacks stay)\n", left);
        return gxt::build(file);
    }

    void filesReady(const std::string &which)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ready = which + "/" + std::to_string(fileFor(choice()));
        if (g_everRead && g_ready != g_read)
            g_reload = true;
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
