// [vcs][sa] PII scrubbing implementation (matches tools/bugreport.py byte-for-byte).
#include "debug/scrub.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>

namespace vcs_debug
{
    namespace
    {
        std::string lowerAscii(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        }

        std::string trim(const std::string &s)
        {
            const size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos)
                return {};
            const size_t b = s.find_last_not_of(" \t\r\n");
            return s.substr(a, b - a + 1);
        }

        std::string stripTrailingSep(std::string s)
        {
            while (s.size() > 1 && (s.back() == '/' || s.back() == '\\'))
                s.pop_back();
            return s;
        }

        std::string replaceAllCI(const std::string &src, const std::string &needle, const std::string &replacement)
        {
            if (needle.empty())
                return src;
            const std::string lowSrc = lowerAscii(src);
            const std::string lowNeedle = lowerAscii(needle);
            std::string out;
            out.reserve(src.size());
            size_t pos = 0;
            while (pos < src.size())
            {
                const size_t hit = lowSrc.find(lowNeedle, pos);
                if (hit == std::string::npos)
                {
                    out.append(src, pos, std::string::npos);
                    break;
                }
                out.append(src, pos, hit - pos);
                out.append(replacement);
                pos = hit + needle.size();
            }
            return out;
        }

        bool isEmailChar(unsigned char c)
        {
            return std::isalnum(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
        }

        std::string redactEmailsIn(const std::string &text)
        {
            std::string out;
            out.reserve(text.size());
            size_t i = 0;
            while (i < text.size())
            {
                const size_t at = text.find('@', i);
                if (at == std::string::npos)
                {
                    out.append(text, i, std::string::npos);
                    break;
                }
                size_t left = at;
                while (left > i && isEmailChar(static_cast<unsigned char>(text[left - 1])))
                    --left;
                size_t right = at + 1;
                bool hasDot = false;
                while (right < text.size() && (std::isalnum(static_cast<unsigned char>(text[right])) ||
                                               text[right] == '.' || text[right] == '-'))
                {
                    if (text[right] == '.')
                        hasDot = true;
                    ++right;
                }
                if (left < at && right > at + 3 && hasDot)
                {
                    out.append(text, i, left - i);
                    out.append("<email>");
                    i = right;
                }
                else
                {
                    out.append(text, i, at + 1 - i);
                    i = at + 1;
                }
            }
            return out;
        }
    } // namespace

    std::vector<std::string> homeSpellings(const std::string &home)
    {
        std::vector<std::string> out;
        auto add = [&](std::string s) {
            s = stripTrailingSep(trim(s));
            if (s.size() <= 1)
                return;
            if (std::find(out.begin(), out.end(), s) == out.end())
                out.push_back(s);
            std::string fwd = s;
            std::replace(fwd.begin(), fwd.end(), '\\', '/');
            if (std::find(out.begin(), out.end(), fwd) == out.end())
                out.push_back(fwd);
            std::string bwd = s;
            std::replace(bwd.begin(), bwd.end(), '/', '\\');
            if (std::find(out.begin(), out.end(), bwd) == out.end())
                out.push_back(bwd);
        };
        add(home);
        std::error_code ec;
        if (!home.empty())
        {
            const auto canon = std::filesystem::weakly_canonical(
                std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t *>(home.data()), home.size())),
                ec);
            if (!ec)
            {
                const auto u = canon.u8string();
                add(std::string(u.begin(), u.end()));
            }
        }
        std::sort(out.begin(), out.end(), [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
        return out;
    }

    ScrubRules rulesFromEnvironment()
    {
        ScrubRules r;
        const char *home = std::getenv("USERPROFILE");
        if (!home || !*home)
            home = std::getenv("HOME");
        if (home && *home)
            r.homes = homeSpellings(home);

        const char *user = std::getenv("USERNAME");
        if (!user || !*user)
            user = std::getenv("USER");
        if (!user || !*user)
            user = std::getenv("LOGNAME");
        if (user && *user)
            r.user = user;
        return r;
    }

    std::string scrub(const std::string &text, const ScrubRules &rules)
    {
        std::string out = text;

        // 1. Replace ISO paths first (longest first)
        std::vector<std::string> isos = rules.isoPaths;
        std::sort(isos.begin(), isos.end(), [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
        for (const std::string &iso : isos)
        {
            if (iso.size() < 4)
                continue;
            out = replaceAllCI(out, iso, "<disc image>");
            std::string fwd = iso;
            std::replace(fwd.begin(), fwd.end(), '\\', '/');
            if (fwd != iso)
                out = replaceAllCI(out, fwd, "<disc image>");
        }

        // 2. Replace home directory spellings (longest first) -> ~
        std::vector<std::string> homes = rules.homes;
        std::sort(homes.begin(), homes.end(), [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
        for (const std::string &h : homes)
        {
            if (h.size() <= 1)
                continue;
            out = replaceAllCI(out, h, "~");
        }

        // 3. Redact e-mail addresses BEFORE username replacement (otherwise alice@example.com -> <user>@example.com)
        if (rules.redactEmails)
            out = redactEmailsIn(out);

        // 4. Replace username (>= 3 chars) -> <user>
        if (rules.user.size() >= 3)
            out = replaceAllCI(out, rules.user, "<user>");

        return out;
    }

    std::string scrubIni(const std::string &text, const ScrubRules &rules)
    {
        ScrubRules r = rules;
        for (const std::string &p : isoPathsFromIni(text))
            r.isoPaths.push_back(p);

        std::ostringstream filtered;
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const std::string t = trim(line);
            const size_t eq = t.find('=');
            if (eq != std::string::npos)
            {
                const std::string k = lowerAscii(trim(t.substr(0, eq)));
                if (k == "iso" || k == "disc")
                {
                    filtered << k << "=<disc image>\n";
                    continue;
                }
            }
            filtered << line << "\n";
        }
        return scrub(filtered.str(), r);
    }

    std::vector<std::string> isoPathsFromIni(const std::string &text)
    {
        std::vector<std::string> out;
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line))
        {
            const std::string t = trim(line);
            const size_t eq = t.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string k = lowerAscii(trim(t.substr(0, eq)));
            if (k == "iso" || k == "disc")
            {
                const std::string v = trim(t.substr(eq + 1));
                if (!v.empty())
                    out.push_back(v);
            }
        }
        return out;
    }

    bool allowedName(const std::string &path)
    {
        std::string norm = lowerAscii(path);
        std::replace(norm.begin(), norm.end(), '\\', '/');
        if (norm.find("/mc0/") != std::string::npos || norm.rfind("mc0/", 0) == 0 ||
            norm.find("/generated/") != std::string::npos || norm.rfind("generated/", 0) == 0 ||
            norm.find("baslus-21590") != std::string::npos || norm.find("slus_215") != std::string::npos)
            return false;

        static constexpr const char *kBlockedExt[] = {
            ".iso", ".bin", ".cue", ".mdf", ".mds", ".chd", ".elf", ".irx", ".img",
            ".exe", ".dll", ".so", ".dylib", ".pdb", ".psu", ".ps2", ".max", ".mdl",
            ".xtx", ".dff", ".txd", ".scm", ".gxt", ".wav", ".vb", ".raw", ".sdt",
        };
        for (const char *ext : kBlockedExt)
        {
            const size_t n = std::strlen(ext);
            if (norm.size() >= n && norm.compare(norm.size() - n, n, ext) == 0)
                return false;
        }
        return true;
    }
} // namespace vcs_debug
