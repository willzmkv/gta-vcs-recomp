// See language.h.
#include "menu/language.h"

#include <atomic>
#include <cstdlib>
#include <unordered_map>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace vcs::menu
{
    namespace
    {
        constexpr int kLanguages = int(Language::Count);
        const char *const kNames[kLanguages] = {"en", "pt", "fr", "de", "it", "es"};

        struct Text
        {
            const char *in[kLanguages];
        };
#define SAME(text) {{text, text, text, text, text, text}} // a name, the same in all of them
        const Text kTexts[] = {
#include "menu/texts.inc"
        };
#undef SAME

        struct Table
        {
            std::unordered_map<std::string_view, const Text *> exact;
            std::vector<const Text *> patterns;
        };
        const Table &table()
        {
            static const Table t = [] {
                Table out;
                for (const Text &text : kTexts)
                {
                    const std::string_view english = text.in[0];
                    out.exact.emplace(english, &text);
                    if (english.find("{}") != std::string_view::npos)
                        out.patterns.push_back(&text);
                }
                return out;
            }();
            return t;
        }

        // what stands in the pattern's places; false: another text
        bool match(std::string_view pattern, std::string_view text, std::vector<std::string_view> &places)
        {
            places.clear();
            size_t at = pattern.find("{}");
            if (text.substr(0, at) != pattern.substr(0, at))
                return false;
            text.remove_prefix(at);
            while (at != std::string_view::npos)
            {
                pattern.remove_prefix(at + 2);
                at = pattern.find("{}");
                const std::string_view next = pattern.substr(0, at);
                size_t end;
                if (at == std::string_view::npos) // the last one: up to the pattern's end
                {
                    if (text.size() < next.size() || text.substr(text.size() - next.size()) != next)
                        return false;
                    end = text.size() - next.size();
                }
                else if (end = text.find(next); end == std::string_view::npos)
                    return false;
                places.push_back(text.substr(0, end));
                text.remove_prefix(end + next.size());
            }
            return text.empty();
        }

        std::string filled(std::string_view pattern, const std::vector<std::string_view> &places, Language language)
        {
            std::string out;
            for (const std::string_view place : places)
            {
                const size_t at = pattern.find("{}");
                if (at == std::string_view::npos)
                    break;
                (out += pattern.substr(0, at)) += local(std::string(place), language); // (a key's name, a page's)
                pattern.remove_prefix(at + 2);
            }
            return out += pattern;
        }

        Language forced() // VCS_MENU_LANG; Count: none
        {
            static const Language language = [] {
                const char *e = std::getenv("VCS_MENU_LANG");
                for (int i = 0; e && i < kLanguages; ++i)
                    if (e[0] == kNames[i][0] && e[1] == kNames[i][1])
                        return Language(i);
                return Language::Count;
            }();
            return language;
        }
        std::atomic<Language> g_language{Language::English};

        // the numbers' places ("%d", "%.1f") and the "{}"s, in order
        std::string places(std::string_view s)
        {
            std::string out;
            for (size_t i = 0; i + 1 < s.size(); ++i)
                if (s[i] == '{' && s[i + 1] == '}')
                    out += "{}";
                else if (s[i] == '%')
                {
                    if (s[i + 1] == '%')
                    {
                        out += "%%";
                        ++i;
                        continue;
                    }
                    size_t end = i + 1;
                    while (end < s.size() && (s[end] == '.' || s[end] == '+' || (s[end] >= '0' && s[end] <= '9')))
                        ++end;
                    if (end < s.size() && (s[end] == 'd' || s[end] == 'f' || s[end] == 's' || s[end] == 'u'))
                        out += s.substr(i, end + 1 - i);
                }
            return out;
        }
    }

    void setLanguage(Language language) { g_language = language; }
    Language language() { return forced() != Language::Count ? forced() : g_language.load(); }
    const char *languageName(Language language) { return kNames[int(language)]; }

    Language systemLanguage()
    {
#ifdef _WIN32
        switch (PRIMARYLANGID(GetUserDefaultUILanguage()))
        {
        case LANG_PORTUGUESE: return Language::Portuguese;
        case LANG_FRENCH: return Language::French;
        case LANG_GERMAN: return Language::German;
        case LANG_ITALIAN: return Language::Italian;
        case LANG_SPANISH: return Language::Spanish;
        default: return Language::English;
        }
#else
        const char *e = std::getenv("LANG");
        for (int i = 0; e && i < kLanguages; ++i)
            if (e[0] == kNames[i][0] && e[1] == kNames[i][1])
                return Language(i);
        return Language::English;
#endif
    }

    const char *tr(const char *english)
    {
        const auto it = table().exact.find(english);
        return it == table().exact.end() ? english : it->second->in[int(language())];
    }

    std::string local(const std::string &english) { return local(english, language()); }

    std::string local(const std::string &english, Language language)
    {
        const int to = int(language);
        if (!to || english.empty())
            return english;
        if (const auto it = table().exact.find(english); it != table().exact.end())
            return it->second->in[to];
        std::vector<std::string_view> found;
        for (const Text *t : table().patterns)
            if (match(t->in[0], english, found))
                return filled(t->in[to], found, language);
        return english;
    }

    bool translated(const std::string &english)
    {
        if (table().exact.count(english))
            return true;
        std::vector<std::string_view> found;
        for (const Text *t : table().patterns)
            if (match(t->in[0], english, found))
                return true;
        return false;
    }

    std::vector<std::string> tableErrors()
    {
        std::vector<std::string> out;
        std::unordered_map<std::string_view, int> seen;
        for (const Text &t : kTexts)
        {
            if (seen[t.in[0]]++)
                out.push_back(std::string("twice\t") + t.in[0]);
            for (int i = 1; i < kLanguages; ++i)
                if (!t.in[i] || !*t.in[i])
                    out.push_back(std::string("empty\t") + kNames[i] + "\t" + t.in[0]);
                else if (places(t.in[i]) != places(t.in[0]))
                    out.push_back(std::string("places\t") + kNames[i] + "\t" + t.in[0]);
        }
        return out;
    }
}
