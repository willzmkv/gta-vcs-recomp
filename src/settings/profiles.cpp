// [vcs][sa] Settings profiles, backups, migrations, and JSON export/import implementation (Master Plan Task 5.6).
#include "settings/profiles.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace settings::profiles
{
    namespace
    {
        std::string lower(std::string s)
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

        std::string nowUtc()
        {
            const std::time_t t = std::time(nullptr);
            std::tm tm{};
#if defined(_WIN32)
            gmtime_s(&tm, &t);
#else
            gmtime_r(&t, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &tm);
            return buf;
        }

        std::string readText(const fs::path &p)
        {
            std::ifstream in(p, std::ios::binary);
            if (!in)
                return {};
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        bool writeText(const fs::path &p, const std::string &text)
        {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
            const fs::path tmp = p.string() + ".tmp";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (!out)
                    return false;
                out.write(text.data(), static_cast<std::streamsize>(text.size()));
                if (!out.good())
                    return false;
            }
            fs::rename(tmp, p, ec);
            return !ec;
        }

        std::string jsonEscape(const std::string &s)
        {
            std::string out;
            out.reserve(s.size() + 8);
            for (const unsigned char c : s)
            {
                if (c == '"')
                    out += "\\\"";
                else if (c == '\\')
                    out += "\\\\";
                else if (c == '\n')
                    out += "\\n";
                else if (c == '\r')
                    out += "\\r";
                else if (c == '\t')
                    out += "\\t";
                else if (c < 0x20u)
                    continue;
                else
                    out.push_back(static_cast<char>(c));
            }
            return out;
        }

        // Minimal flat JSON string/int extractor for our own profile format.
        bool extractJsonString(const std::string &json, const std::string &key, std::string &out)
        {
            const std::string pat = "\"" + key + "\"";
            size_t pos = json.find(pat);
            if (pos == std::string::npos)
                return false;
            pos = json.find(':', pos + pat.size());
            if (pos == std::string::npos)
                return false;
            pos = json.find('"', pos + 1);
            if (pos == std::string::npos)
                return false;
            ++pos;
            std::string res;
            while (pos < json.size())
            {
                const char c = json[pos++];
                if (c == '\\' && pos < json.size())
                {
                    const char n = json[pos++];
                    if (n == 'n')
                        res.push_back('\n');
                    else if (n == 'r')
                        res.push_back('\r');
                    else if (n == 't')
                        res.push_back('\t');
                    else
                        res.push_back(n);
                }
                else if (c == '"')
                {
                    out = std::move(res);
                    return true;
                }
                else
                {
                    res.push_back(c);
                }
            }
            return false;
        }

        bool extractJsonInt(const std::string &json, const std::string &key, int &out)
        {
            const std::string pat = "\"" + key + "\"";
            size_t pos = json.find(pat);
            if (pos == std::string::npos)
                return false;
            pos = json.find(':', pos + pat.size());
            if (pos == std::string::npos)
                return false;
            ++pos;
            while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t'))
                ++pos;
            if (pos >= json.size() || (!std::isdigit(static_cast<unsigned char>(json[pos])) && json[pos] != '-'))
                return false;
            out = std::atoi(json.c_str() + pos);
            return true;
        }

        fs::path profilesDir(const Roots &r) { return r.settings / "profiles"; }
        fs::path backupsDir(const Roots &r) { return r.settings / "backups"; }
        fs::path stateIniPath(const Roots &r) { return profilesDir(r) / "_state.ini"; }

        std::string readStateKey(const Roots &r, const std::string &k)
        {
            for (const auto &[key, val] : parseIni(readText(stateIniPath(r))))
                if (key == k)
                    return val;
            return {};
        }

        void writeStateKey(const Roots &r, const std::string &k, const std::string &v)
        {
            std::map<std::string, std::string> kv;
            for (const auto &[key, val] : parseIni(readText(stateIniPath(r))))
                kv[key] = val;
            kv[k] = v;
            std::string out;
            for (const auto &[key, val] : kv)
                out += key + "=" + val + "\n";
            writeText(stateIniPath(r), out);
        }

        std::string buildProfileJson(const std::string &name, const std::string &appVersion, const std::string &savedUtc,
                                     const std::string &filteredIni)
        {
            std::ostringstream oss;
            oss << "{\n"
                << "  \"tag\": \"" << kFormatTag << "\",\n"
                << "  \"format\": " << kFormat << ",\n"
                << "  \"name\": \"" << jsonEscape(name) << "\",\n"
                << "  \"appVersion\": \"" << jsonEscape(appVersion) << "\",\n"
                << "  \"savedUtc\": \"" << jsonEscape(savedUtc) << "\",\n"
                << "  \"ini\": \"" << jsonEscape(filteredIni) << "\"\n"
                << "}\n";
            return oss.str();
        }
    } // namespace

    bool isPersonalKey(const std::string &key, const std::string &value)
    {
        const std::string k = lower(trim(key));
        if (k == "iso" || k == "disc" || k.rfind("window.", 0) == 0 || k.rfind("paths.", 0) == 0 ||
            k == "graphics.texture_pack" || k.find("_dir") != std::string::npos || k.find("_path") != std::string::npos ||
            k.find("folder") != std::string::npos)
            return true;
        // Also strip values that look like absolute filesystem paths (`C:\...`, `/home/...`, `\\server\...`).
        const std::string v = trim(value);
        if (v.size() >= 3 && std::isalpha(static_cast<unsigned char>(v[0])) && v[1] == ':' && (v[2] == '\\' || v[2] == '/'))
            return true;
        if (v.size() >= 2 && ((v[0] == '\\' && v[1] == '\\') || (v[0] == '/' && v.find('/', 1) != std::string::npos)))
            return true;
        return false;
    }

    std::vector<std::pair<std::string, std::string>> parseIni(const std::string &text)
    {
        std::vector<std::pair<std::string, std::string>> out;
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line))
        {
            const std::string t = trim(line);
            if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[')
                continue;
            const size_t eq = t.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string k = trim(t.substr(0, eq));
            const std::string v = trim(t.substr(eq + 1));
            if (!k.empty())
                out.emplace_back(k, v);
        }
        return out;
    }

    std::string filterIni(const std::string &text)
    {
        std::string out;
        for (const auto &[k, v] : parseIni(text))
            if (!isPersonalKey(k, v))
                out += k + "=" + v + "\n";
        return out;
    }

    std::string mergeIni(const std::string &current, const std::string &incoming,
                         const std::function<bool(const std::string &)> &resetKnown)
    {
        std::map<std::string, std::string> inc;
        std::vector<std::string> incOrder;
        for (const auto &[k, v] : parseIni(incoming))
        {
            if (isPersonalKey(k, v))
                continue;
            if (!inc.count(k))
                incOrder.push_back(k);
            inc[k] = v;
        }

        std::set<std::string> written;
        std::ostringstream out;
        std::istringstream iss(current);
        std::string line;
        while (std::getline(iss, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const std::string t = trim(line);
            const size_t eq = t.find('=');
            if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[' || eq == std::string::npos)
            {
                out << line << "\n";
                continue;
            }
            const std::string k = trim(t.substr(0, eq));
            const std::string v = trim(t.substr(eq + 1));
            if (isPersonalKey(k, v))
            {
                out << line << "\n";
                continue;
            }
            if (const auto it = inc.find(k); it != inc.end())
            {
                out << k << "=" << it->second << "\n";
                written.insert(k);
            }
            else if (resetKnown && resetKnown(k))
            {
                // Drop line so setting resets cleanly to its default.
            }
            else
            {
                out << line << "\n";
            }
        }
        for (const std::string &k : incOrder)
        {
            if (!written.count(k))
                out << k << "=" << inc[k] << "\n";
        }
        return out.str();
    }

    std::string migrateIni(const std::string &text, int from, int to, const std::vector<Step> &steps,
                           std::vector<std::string> &log)
    {
        std::string cur = text;
        for (int ver = from; ver < to; ++ver)
        {
            const Step *step = nullptr;
            for (const Step &s : steps)
                if (s.from == ver)
                {
                    step = &s;
                    break;
                }
            if (!step)
                continue;
            std::set<std::string> existingKeys;
            for (const auto &[k, _] : parseIni(cur))
                existingKeys.insert(k);

            std::map<std::string, std::string> renameMap(step->renames.begin(), step->renames.end());
            std::set<std::string> removeSet(step->removes.begin(), step->removes.end());

            std::ostringstream out;
            std::istringstream iss(cur);
            std::string line;
            while (std::getline(iss, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                const std::string t = trim(line);
                const size_t eq = t.find('=');
                if (t.empty() || t[0] == '#' || t[0] == ';' || eq == std::string::npos)
                {
                    out << line << "\n";
                    continue;
                }
                const std::string k = trim(t.substr(0, eq));
                const std::string v = trim(t.substr(eq + 1));
                if (const auto rit = renameMap.find(k); rit != renameMap.end())
                {
                    if (!existingKeys.count(rit->second))
                    {
                        out << rit->second << "=" << v << "\n";
                        log.push_back("schema " + std::to_string(ver + 1) + ": renamed " + k + " -> " + rit->second);
                    }
                    else
                    {
                        out << "# migrated in schema " << (ver + 1) << ": " << line << "\n";
                    }
                }
                else if (removeSet.count(k))
                {
                    out << "# removed in schema " << (ver + 1) << ": " << line << "\n";
                    log.push_back("schema " + std::to_string(ver + 1) + ": removed " + k);
                }
                else
                {
                    out << line << "\n";
                }
            }
            cur = out.str();
        }
        return cur;
    }

    std::string slugFor(const std::string &name)
    {
        std::string slug;
        bool lastDash = true;
        for (const unsigned char c : name)
        {
            if (std::isalnum(c))
            {
                slug.push_back(static_cast<char>(std::tolower(c)));
                lastDash = false;
            }
            else if (!lastDash)
            {
                slug.push_back('-');
                lastDash = true;
            }
        }
        while (!slug.empty() && slug.back() == '-')
            slug.pop_back();
        return slug;
    }

    fs::path makeBackup(const Roots &r, const std::string &reason, int keep)
    {
        const fs::path src = r.settings / "vcs.ini";
        std::error_code ec;
        if (!fs::is_regular_file(src, ec))
            return {};
        const fs::path dir = backupsDir(r) / (nowUtc() + "-" + slugFor(reason.empty() ? "backup" : reason));
        fs::create_directories(dir, ec);
        if (ec || !writeText(dir / "vcs.ini", readText(src)))
            return {};

        auto all = listBackups(r);
        for (size_t i = static_cast<size_t>(std::max(1, keep)); i < all.size(); ++i)
            fs::remove_all(backupsDir(r) / all[i], ec);
        return dir;
    }

    std::vector<std::string> listBackups(const Roots &r)
    {
        std::vector<std::string> out;
        std::error_code ec;
        for (const auto &e : fs::directory_iterator(backupsDir(r), ec))
            if (e.is_directory(ec))
                out.push_back(e.path().filename().string());
        std::sort(out.begin(), out.end(), std::greater<std::string>());
        return out;
    }

    bool restoreBackup(const Roots &r, const std::string &name, std::string &error)
    {
        const fs::path src = backupsDir(r) / name / "vcs.ini";
        std::error_code ec;
        if (!fs::is_regular_file(src, ec))
        {
            error = "backup not found: " + name;
            return false;
        }
        makeBackup(r, "before-restore");
        if (!writeText(r.settings / "vcs.ini", readText(src)))
        {
            error = "failed writing vcs.ini";
            return false;
        }
        return true;
    }

    std::vector<Info> list(const Roots &r)
    {
        std::vector<Info> out;
        const std::string def = defaultName(r);
        const std::string act = activeName(r);
        std::error_code ec;
        for (const auto &e : fs::directory_iterator(profilesDir(r), ec))
        {
            if (!e.is_regular_file(ec) || lower(e.path().extension().string()) != ".json")
                continue;
            const std::string txt = readText(e.path());
            Info info;
            info.slug = e.path().stem().string();
            if (!extractJsonString(txt, "name", info.name))
                info.name = info.slug;
            extractJsonString(txt, "savedUtc", info.savedUtc);
            extractJsonString(txt, "appVersion", info.appVersion);
            info.isDefault = (!def.empty() && info.name == def);
            info.active = (!act.empty() && info.name == act);
            out.push_back(std::move(info));
        }
        std::sort(out.begin(), out.end(), [](const Info &a, const Info &b) { return lower(a.name) < lower(b.name); });
        return out;
    }

    bool save(const Roots &r, const std::string &name, const std::string &appVersion, std::string &error)
    {
        const std::string slug = slugFor(name);
        if (slug.empty())
        {
            error = "profile name is empty";
            return false;
        }
        const std::string filtered = filterIni(readText(r.settings / "vcs.ini"));
        const std::string json = buildProfileJson(name, appVersion, nowUtc(), filtered);
        if (!writeText(profilesDir(r) / (slug + ".json"), json))
        {
            error = "cannot save profile";
            return false;
        }
        writeStateKey(r, "active", name);
        return true;
    }

    bool load(const Roots &r, const std::string &name, std::string &error,
              const std::function<bool(const std::string &)> &resetKnown)
    {
        const std::string slug = slugFor(name);
        const fs::path p = profilesDir(r) / (slug + ".json");
        const std::string txt = readText(p);
        if (txt.empty())
        {
            error = "profile not found: " + name;
            return false;
        }
        std::string incoming;
        if (!extractJsonString(txt, "ini", incoming))
        {
            error = "malformed profile file";
            return false;
        }
        makeBackup(r, "before-load-" + slug);
        const std::string merged = mergeIni(readText(r.settings / "vcs.ini"), incoming, resetKnown);
        if (!writeText(r.settings / "vcs.ini", merged))
        {
            error = "cannot write vcs.ini";
            return false;
        }
        writeStateKey(r, "active", name);
        return true;
    }

    bool rename(const Roots &r, const std::string &name, const std::string &newName, std::string &error)
    {
        const std::string oldSlug = slugFor(name), newSlug = slugFor(newName);
        if (oldSlug.empty() || newSlug.empty())
        {
            error = "invalid profile name";
            return false;
        }
        const fs::path oldPath = profilesDir(r) / (oldSlug + ".json");
        const fs::path newPath = profilesDir(r) / (newSlug + ".json");
        const std::string txt = readText(oldPath);
        if (txt.empty())
        {
            error = "profile not found";
            return false;
        }
        std::string ver, saved, ini;
        extractJsonString(txt, "appVersion", ver);
        extractJsonString(txt, "savedUtc", saved);
        extractJsonString(txt, "ini", ini);
        if (!writeText(newPath, buildProfileJson(newName, ver, saved, ini)))
        {
            error = "cannot write renamed profile";
            return false;
        }
        std::error_code ec;
        if (oldPath != newPath)
            fs::remove(oldPath, ec);
        if (activeName(r) == name)
            writeStateKey(r, "active", newName);
        if (defaultName(r) == name)
            writeStateKey(r, "default", newName);
        return true;
    }

    bool remove(const Roots &r, const std::string &name, std::string &error)
    {
        const fs::path p = profilesDir(r) / (slugFor(name) + ".json");
        std::error_code ec;
        if (!fs::remove(p, ec))
        {
            error = "profile not found";
            return false;
        }
        if (activeName(r) == name)
            writeStateKey(r, "active", "");
        if (defaultName(r) == name)
            writeStateKey(r, "default", "");
        return true;
    }

    bool setDefault(const Roots &r, const std::string &name, std::string &)
    {
        writeStateKey(r, "default", name);
        return true;
    }

    std::string defaultName(const Roots &r) { return readStateKey(r, "default"); }
    std::string activeName(const Roots &r) { return readStateKey(r, "active"); }

    bool exportTo(const Roots &r, const std::string &name, const fs::path &file, std::string &error)
    {
        const fs::path src = profilesDir(r) / (slugFor(name) + ".json");
        const std::string txt = readText(src);
        if (txt.empty())
        {
            error = "profile not found: " + name;
            return false;
        }
        if (!writeText(file, txt))
        {
            error = "cannot write export file";
            return false;
        }
        return true;
    }

    bool importFrom(const Roots &r, const fs::path &file, std::string &usedName, std::string &error)
    {
        const std::string txt = readText(file);
        std::string tag, name, ver, saved, ini;
        int fmt = 0;
        if (txt.empty() || !extractJsonString(txt, "tag", tag) || tag != kFormatTag ||
            !extractJsonInt(txt, "format", fmt) || fmt <= 0 || fmt > kFormat ||
            !extractJsonString(txt, "name", name) || !extractJsonString(txt, "ini", ini))
        {
            error = "invalid or unsupported VCS profile JSON";
            return false;
        }
        extractJsonString(txt, "appVersion", ver);
        extractJsonString(txt, "savedUtc", saved);

        // Strip any personal keys even if someone hand-edited the imported JSON.
        const std::string cleanIni = filterIni(ini);
        std::string candidate = name;
        std::error_code ec;
        for (int n = 2; fs::exists(profilesDir(r) / (slugFor(candidate) + ".json"), ec); ++n)
            candidate = name + " " + std::to_string(n);
        if (!writeText(profilesDir(r) / (slugFor(candidate) + ".json"),
                       buildProfileJson(candidate, ver, saved.empty() ? nowUtc() : saved, cleanIni)))
        {
            error = "cannot store imported profile";
            return false;
        }
        usedName = candidate;
        return true;
    }

    std::string summary(const Roots &r)
    {
        const auto profs = list(r);
        const auto baks = listBackups(r);
        std::string out = "Profiles: " + std::to_string(profs.size());
        const std::string act = activeName(r), def = defaultName(r);
        if (!act.empty() || !def.empty())
        {
            out += " (";
            if (!act.empty())
                out += "active: " + act;
            if (!act.empty() && !def.empty())
                out += ", ";
            if (!def.empty())
                out += "default: " + def;
            out += ")";
        }
        out += ", backups: " + std::to_string(baks.size());
        return out;
    }
} // namespace settings::profiles
