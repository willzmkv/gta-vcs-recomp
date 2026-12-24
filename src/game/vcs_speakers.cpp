// See vcs_speakers.h.
#include "game/vcs_speakers.h"

#include <cstring>
#include <string_view>
#include <unordered_map>

namespace vcs::speakers
{
    const char *of(const std::string &key)
    {
        static const std::unordered_map<std::string_view, const char *> table = [] {
            static constexpr struct
            {
                const char *name, *keys;
            } kSpeakers[] = {
#include "game/speakers.inc"
            };
            std::unordered_map<std::string_view, const char *> t;
            for (const auto &s : kSpeakers)
                for (const char *p = s.keys; *p;)
                {
                    const size_t n = std::strcspn(p, " ");
                    if (n)
                        t.emplace(std::string_view(p, n), s.name);
                    p += n + (p[n] ? 1 : 0);
                }
            return t;
        }();
        const auto it = table.find(key);
        return it == table.end() ? nullptr : it->second;
    }
}
