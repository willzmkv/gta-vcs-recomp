// [vcs][sa] Per-mod settings parser, normalizer, comment-preserving INI updater, and host store (see game/vcs_modsettings.h).
#include "game/vcs_modsettings.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace vcs::modsettings
{
    namespace
    {
        std::string lower(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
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

        std::vector<std::string> splitCsv(const std::string &s)
        {
            std::vector<std::string> out;
            size_t pos = 0;
            while (pos <= s.size())
            {
                const size_t comma = s.find(',', pos);
                const std::string item = trim(comma == std::string::npos ? s.substr(pos) : s.substr(pos, comma - pos));
                if (!item.empty())
                    out.push_back(item);
                if (comma == std::string::npos)
                    break;
                pos = comma + 1;
            }
            return out;
        }

        bool parseDouble(const std::string &s, double &out)
        {
            const std::string t = trim(s);
            if (t.empty())
                return false;
            char *end = nullptr;
            const double v = std::strtod(t.c_str(), &end);
            if (!end || *end != '\0' || !std::isfinite(v))
                return false;
            out = v;
            return true;
        }

        std::string detectEol(const std::string &text)
        {
            return text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
        }

        std::vector<std::string> splitLines(const std::string &text)
        {
            std::vector<std::string> lines;
            size_t pos = 0;
            while (pos < text.size())
            {
                const size_t nl = text.find('\n', pos);
                std::string line = nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos);
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                lines.push_back(std::move(line));
                if (nl == std::string::npos)
                    break;
                pos = nl + 1;
            }
            return lines;
        }

        std::string readTextFile(const fs::path &p)
        {
            std::ifstream in(p, std::ios::binary);
            if (!in)
                return {};
            std::ostringstream ss;
            ss << in.rdbuf();
            return ss.str();
        }

        bool writeTextFile(const fs::path &p, const std::string &text)
        {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
            const fs::path tmp = p.parent_path() / (p.filename().string() + ".tmp");
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (!out)
                    return false;
                out.write(text.data(), static_cast<std::streamsize>(text.size()));
                out.close();
                if (!out)
                    return false;
            }
            fs::rename(tmp, p, ec);
            if (ec)
            {
                std::ofstream out(p, std::ios::binary | std::ios::trunc);
                out.write(text.data(), static_cast<std::streamsize>(text.size()));
                fs::remove(tmp, ec);
                return static_cast<bool>(out);
            }
            return true;
        }

        // Minimal RFC-8259 JSON string/number/array scanner for `settings.json`.
        struct JsonCursor
        {
            const std::string &s;
            size_t i = 0;
            void ws()
            {
                while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
                    ++i;
            }
            bool ch(char c)
            {
                ws();
                if (i < s.size() && s[i] == c)
                {
                    ++i;
                    return true;
                }
                return false;
            }
            bool str(std::string &out)
            {
                ws();
                if (i >= s.size() || s[i] != '"')
                    return false;
                ++i;
                out.clear();
                while (i < s.size())
                {
                    const char c = s[i++];
                    if (c == '"')
                        return true;
                    if (c == '\\' && i < s.size())
                    {
                        const char e = s[i++];
                        if (e == 'n') out += '\n';
                        else if (e == 'r') out += '\r';
                        else if (e == 't') out += '\t';
                        else out += e;
                    }
                    else
                        out += c;
                }
                return false;
            }
            bool scalar(std::string &out)
            {
                ws();
                if (i < s.size() && s[i] == '"')
                    return str(out);
                const size_t start = i;
                while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' && s[i] != ' ' && s[i] != '\t' &&
                       s[i] != '\r' && s[i] != '\n')
                    ++i;
                if (i == start)
                    return false;
                out = s.substr(start, i - start);
                return true;
            }
            void skipValue()
            {
                ws();
                if (i >= s.size())
                    return;
                if (s[i] == '"')
                {
                    std::string tmp;
                    str(tmp);
                    return;
                }
                if (s[i] == '{' || s[i] == '[')
                {
                    const char open = s[i++], close = open == '{' ? '}' : ']';
                    int depth = 1;
                    while (i < s.size() && depth > 0)
                    {
                        if (s[i] == '"')
                        {
                            std::string tmp;
                            str(tmp);
                            continue;
                        }
                        if (s[i] == open) ++depth;
                        else if (s[i] == close) --depth;
                        ++i;
                    }
                    return;
                }
                std::string tmp;
                scalar(tmp);
            }
        };
    } // namespace

    const char *settingTypeName(Type t) noexcept
    {
        switch (t)
        {
        case Type::Toggle: return "toggle";
        case Type::Number: return "number";
        case Type::Choice: return "choice";
        case Type::Key: return "key";
        }
        return "toggle";
    }

    bool safeRelative(const std::string &rel)
    {
        if (rel.empty() || rel[0] == '/' || rel[0] == '\\' || (rel.size() > 1 && rel[1] == ':'))
            return false;
        size_t pos = 0;
        while (pos <= rel.size())
        {
            const size_t sep = rel.find_first_of("/\\", pos);
            const std::string part = sep == std::string::npos ? rel.substr(pos) : rel.substr(pos, sep - pos);
            if (part == "..")
                return false;
            if (sep == std::string::npos)
                break;
            pos = sep + 1;
        }
        for (unsigned char c : rel)
            if (c < 0x20u || c == 0x7Fu)
                return false;
        return true;
    }

    std::string numberText(double v, double step)
    {
        int dec = 0;
        if (step > 0.0)
        {
            double s = step;
            while (dec < 4 && std::fabs(s - std::round(s)) > 1e-4)
            {
                s *= 10.0;
                ++dec;
            }
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.*f", dec, v);
        std::string out = buf;
        if (dec > 0 && out.find('.') != std::string::npos)
        {
            while (!out.empty() && out.back() == '0')
                out.pop_back();
            if (!out.empty() && out.back() == '.')
                out.pop_back();
        }
        if (out == "-0")
            out = "0";
        return out;
    }

    std::string normalize(const Def &d, const std::string &raw, KeyCanon canon, bool *ok)
    {
        const std::string t = trim(raw);
        auto setOk = [&](bool v) {
            if (ok)
                *ok = v;
        };
        switch (d.type)
        {
        case Type::Toggle:
        {
            const std::string l = lower(t);
            if (l == "1" || l == "true" || l == "on" || l == "yes")
            {
                setOk(true);
                return "1";
            }
            if (l == "0" || l == "false" || l == "off" || l == "no")
            {
                setOk(true);
                return "0";
            }
            setOk(false);
            return d.def.empty() ? "0" : d.def;
        }
        case Type::Number:
        {
            double v = 0.0;
            if (!parseDouble(t, v))
            {
                setOk(false);
                return d.def.empty() ? numberText(d.min, d.step) : d.def;
            }
            const double lo = std::min(d.min, d.max), hi = std::max(d.min, d.max);
            v = std::clamp(v, lo, hi);
            if (d.step > 0.0)
                v = std::clamp(lo + std::round((v - lo) / d.step) * d.step, lo, hi);
            setOk(true);
            return numberText(v, d.step);
        }
        case Type::Choice:
        {
            const std::string l = lower(t);
            for (const std::string &opt : d.options)
                if (lower(opt) == l)
                {
                    setOk(true);
                    return opt;
                }
            setOk(false);
            return !d.def.empty() ? d.def : (!d.options.empty() ? d.options.front() : std::string());
        }
        case Type::Key:
        {
            if (t.empty() || lower(t) == "none")
            {
                setOk(true);
                return {};
            }
            if (canon)
            {
                const std::string c = canon(t);
                if (c.empty())
                {
                    setOk(false);
                    return d.def;
                }
                setOk(true);
                return c;
            }
            setOk(true);
            return t;
        }
        }
        setOk(false);
        return d.def;
    }

    bool makeDef(Def &d, const std::string &type, const std::string &def, const std::string &options, KeyCanon canon,
                 std::string &why)
    {
        d.key = trim(d.key);
        if (d.key.empty())
        {
            why = "missing setting key";
            return false;
        }
        if (d.label.empty())
            d.label = d.key;
        const std::string tl = lower(trim(type.empty() ? "toggle" : type));
        if (tl == "toggle" || tl == "bool")
            d.type = Type::Toggle;
        else if (tl == "number" || tl == "int" || tl == "float")
            d.type = Type::Number;
        else if (tl == "choice" || tl == "enum")
            d.type = Type::Choice;
        else if (tl == "key")
            d.type = Type::Key;
        else
        {
            why = d.key + ": unknown type '" + type + "'";
            return false;
        }
        if (d.type == Type::Number)
        {
            if (d.min > d.max)
                std::swap(d.min, d.max);
            if (!(d.step > 0.0))
                d.step = 1.0;
        }
        if (d.type == Type::Choice)
        {
            if (!options.empty())
                d.options = splitCsv(options);
            if (d.options.empty())
            {
                why = d.key + ": choice setting has no options";
                return false;
            }
        }
        if (!d.file.empty() && !safeRelative(d.file))
        {
            why = d.key + ": unsafe ini file path '" + d.file + "'";
            d.file.clear();
            d.iniKey.clear();
        }
        bool ok = false;
        const std::string fallback = d.type == Type::Toggle ? "0"
                                     : d.type == Type::Number ? numberText(d.min, d.step)
                                     : d.type == Type::Choice ? d.options.front()
                                                              : std::string();
        d.def = fallback;
        if (!def.empty())
            d.def = normalize(d, def, canon, &ok);
        return true;
    }

    void mergeDefs(std::vector<Def> &base, const std::vector<Def> &later)
    {
        for (const Def &d : later)
        {
            auto it = std::find_if(base.begin(), base.end(), [&](const Def &b) { return lower(b.key) == lower(d.key); });
            if (it != base.end())
                *it = d;
            else
                base.push_back(d);
        }
    }

    Parsed fromIniText(const std::string &modIni, KeyCanon canon)
    {
        Parsed out;
        std::string section;
        std::vector<std::string> order;
        std::map<std::string, std::map<std::string, std::string>> fields;
        for (const std::string &rawLine : splitLines(modIni))
        {
            std::string line = rawLine;
            if (const size_t sc = line.find(';'); sc != std::string::npos)
                line.erase(sc);
            line = trim(line);
            if (line.empty())
                continue;
            if (line.front() == '[' && line.back() == ']')
            {
                section = lower(trim(line.substr(1, line.size() - 2)));
                continue;
            }
            if (section != "settings")
                continue;
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string lhs = trim(line.substr(0, eq));
            const std::string rhs = trim(line.substr(eq + 1));
            const size_t dot = lhs.find('.');
            if (dot == std::string::npos || dot == 0 || dot + 1 >= lhs.size())
                continue;
            const std::string key = trim(lhs.substr(0, dot));
            const std::string field = lower(trim(lhs.substr(dot + 1)));
            if (fields.find(key) == fields.end())
                order.push_back(key);
            fields[key][field] = rhs;
        }
        for (const std::string &key : order)
        {
            const auto &f = fields[key];
            auto get = [&](const char *name) -> std::string {
                auto it = f.find(name);
                return it == f.end() ? std::string() : it->second;
            };
            Def d{};
            d.key = key;
            d.label = get("label");
            d.help = get("help");
            d.file = get("file");
            d.iniKey = get("ini_key");
            parseDouble(get("min"), d.min);
            parseDouble(get("max"), d.max);
            parseDouble(get("step"), d.step);
            std::string why;
            if (makeDef(d, get("type"), get("default"), get("options"), canon, why))
                out.defs.push_back(std::move(d));
            else
                out.problems.push_back(why);
        }
        return out;
    }

    Parsed fromJsonText(const std::string &json, KeyCanon canon)
    {
        Parsed out;
        JsonCursor c{json, 0};
        if (!c.ch('{'))
            return out;
        while (c.i < json.size())
        {
            std::string topKey;
            if (!c.str(topKey) || !c.ch(':'))
                break;
            if (topKey != "settings")
            {
                c.skipValue();
                if (!c.ch(','))
                    break;
                continue;
            }
            if (!c.ch('['))
                break;
            while (c.i < json.size())
            {
                if (!c.ch('{'))
                    break;
                Def d{};
                std::string type, def, opts;
                while (c.i < json.size())
                {
                    std::string k;
                    if (!c.str(k) || !c.ch(':'))
                        break;
                    if (k == "options")
                    {
                        c.ws();
                        if (c.ch('['))
                        {
                            while (c.i < json.size())
                            {
                                std::string o;
                                if (c.str(o))
                                    d.options.push_back(o);
                                if (!c.ch(','))
                                    break;
                            }
                            c.ch(']');
                        }
                        else
                            c.scalar(opts);
                    }
                    else
                    {
                        std::string v;
                        if (c.scalar(v))
                        {
                            if (k == "key") d.key = v;
                            else if (k == "label") d.label = v;
                            else if (k == "help") d.help = v;
                            else if (k == "type") type = v;
                            else if (k == "default") def = v;
                            else if (k == "file") d.file = v;
                            else if (k == "ini_key") d.iniKey = v;
                            else if (k == "min") parseDouble(v, d.min);
                            else if (k == "max") parseDouble(v, d.max);
                            else if (k == "step") parseDouble(v, d.step);
                        }
                    }
                    if (!c.ch(','))
                        break;
                }
                c.ch('}');
                std::string why;
                if (makeDef(d, type, def, opts, canon, why))
                    out.defs.push_back(std::move(d));
                else
                    out.problems.push_back(why);
                if (!c.ch(','))
                    break;
            }
            c.ch(']');
            if (!c.ch(','))
                break;
        }
        return out;
    }

    std::string stepped(const Def &d, const std::string &cur, int dir)
    {
        if (d.type == Type::Toggle)
            return normalize(d, cur, nullptr) == "1" ? "0" : "1";
        if (d.type == Type::Number)
        {
            double v = d.min;
            parseDouble(cur, v);
            const double lo = std::min(d.min, d.max), hi = std::max(d.min, d.max);
            const double st = d.step > 0.0 ? d.step : 1.0;
            return numberText(std::clamp(v + (dir >= 0 ? st : -st), lo, hi), st);
        }
        if (d.type == Type::Choice && !d.options.empty())
        {
            size_t idx = 0;
            for (size_t i = 0; i < d.options.size(); ++i)
                if (lower(d.options[i]) == lower(cur))
                {
                    idx = i;
                    break;
                }
            const size_t n = d.options.size();
            idx = (idx + (dir >= 0 ? 1u : (n - 1u))) % n;
            return d.options[idx];
        }
        return cur;
    }

    std::string displayText(const Def &d, const std::string &value)
    {
        if (d.type == Type::Toggle)
            return normalize(d, value, nullptr) == "1" ? "on" : "off";
        if (d.type == Type::Key)
            return value.empty() ? "none" : value;
        return value;
    }

    std::string valueIn(const std::string &settingsIni, const std::string &key, bool *found)
    {
        const std::string lk = lower(trim(key));
        if (found)
            *found = false;
        std::string result;
        for (const std::string &rawLine : splitLines(settingsIni))
        {
            std::string line = rawLine;
            if (const size_t sc = line.find(';'); sc != std::string::npos)
                line.erase(sc);
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            if (lower(trim(line.substr(0, eq))) == lk)
            {
                result = trim(line.substr(eq + 1));
                if (found)
                    *found = true;
            }
        }
        return result;
    }

    std::string withValue(const std::string &settingsIni, const std::string &key, const std::string &value)
    {
        const std::string eol = detectEol(settingsIni);
        const std::string lk = lower(trim(key));
        std::vector<std::string> lines = splitLines(settingsIni);
        bool replaced = false;
        for (std::string &line : lines)
        {
            const std::string trimmed = trim(line);
            if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
                continue;
            const size_t eq = line.find('=');
            if (eq != std::string::npos && lower(trim(line.substr(0, eq))) == lk)
            {
                line = key + "=" + value;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            lines.push_back(key + "=" + value);
        std::string out;
        for (const std::string &l : lines)
            out += l + eol;
        return out;
    }

    bool splitIniKey(const std::string &iniKey, std::string &section, std::string &key)
    {
        const size_t colon = iniKey.find(':');
        if (colon == std::string::npos)
        {
            section.clear();
            key = trim(iniKey);
        }
        else
        {
            section = trim(iniKey.substr(0, colon));
            key = trim(iniKey.substr(colon + 1));
        }
        return !key.empty();
    }

    bool iniRead(const std::string &text, const std::string &iniKey, std::string &out)
    {
        std::string wantSec, wantKey;
        if (!splitIniKey(iniKey, wantSec, wantKey))
            return false;
        const std::string lSec = lower(wantSec), lKey = lower(wantKey);
        std::string curSec;
        for (const std::string &rawLine : splitLines(text))
        {
            std::string line = rawLine;
            if (const size_t sc = line.find(';'); sc != std::string::npos)
                line.erase(sc);
            line = trim(line);
            if (line.empty())
                continue;
            if (line.front() == '[' && line.back() == ']')
            {
                curSec = lower(trim(line.substr(1, line.size() - 2)));
                continue;
            }
            if (curSec != lSec)
                continue;
            const size_t eq = line.find('=');
            if (eq != std::string::npos && lower(trim(line.substr(0, eq))) == lKey)
            {
                out = trim(line.substr(eq + 1));
                return true;
            }
        }
        return false;
    }

    std::string iniWith(const std::string &text, const std::string &iniKey, const std::string &value)
    {
        std::string wantSec, wantKey;
        if (!splitIniKey(iniKey, wantSec, wantKey))
            return text;
        const std::string eol = detectEol(text);
        const std::string lSec = lower(wantSec), lKey = lower(wantKey);
        std::vector<std::string> lines = splitLines(text);
        std::string curSec;
        bool foundSec = lSec.empty();
        size_t insertAt = lines.size();
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const std::string trimmed = trim(lines[i]);
            if (!trimmed.empty() && trimmed.front() == '[' && trimmed.back() == ']')
            {
                curSec = lower(trim(trimmed.substr(1, trimmed.size() - 2)));
                if (curSec == lSec)
                {
                    foundSec = true;
                    insertAt = i + 1;
                }
                continue;
            }
            if (curSec != lSec)
                continue;
            if (!trimmed.empty() && trimmed[0] != ';' && trimmed[0] != '#')
                insertAt = i + 1;
            const size_t eq = lines[i].find('=');
            if (eq != std::string::npos && lower(trim(lines[i].substr(0, eq))) == lKey)
            {
                // Preserve any trailing inline comment (; ...)
                std::string comment;
                if (const size_t sc = lines[i].find(';', eq + 1); sc != std::string::npos)
                    comment = " " + lines[i].substr(sc);
                lines[i] = lines[i].substr(0, eq) + "= " + value + comment;
                std::string out;
                for (const std::string &l : lines)
                    out += l + eol;
                return out;
            }
        }
        if (!foundSec)
        {
            if (!lines.empty() && !lines.back().empty())
                lines.emplace_back();
            lines.push_back("[" + wantSec + "]");
            lines.push_back(wantKey + " = " + value);
        }
        else
        {
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertAt), wantKey + " = " + value);
        }
        std::string out;
        for (const std::string &l : lines)
            out += l + eol;
        return out;
    }

    namespace host
    {
        namespace
        {
            struct ModState
            {
                std::string name;
                fs::path dir;
                std::vector<Def> defs;
                std::map<std::string, std::string> values; // lower(key) -> normalized value
            };

            std::mutex g_mu;
            std::map<std::string, ModState> g_mods; // lower(modName) -> ModState
            ChangeCallback g_onChange;

            void loadValuesLocked(ModState &ms)
            {
                const std::string sIni = readTextFile(ms.dir / "settings.ini");
                for (const Def &d : ms.defs)
                {
                    std::string raw;
                    bool found = false;
                    if (d.mapped())
                    {
                        const std::string own = readTextFile(ms.dir / fs::path(reinterpret_cast<const char8_t *>(d.file.c_str())));
                        found = iniRead(own, d.iniKey, raw);
                    }
                    else
                    {
                        raw = valueIn(sIni, d.key, &found);
                    }
                    ms.values[lower(d.key)] = found ? normalize(d, raw, nullptr) : d.def;
                }
            }
        } // namespace

        void registerMod(const std::string &modName, const fs::path &modDir)
        {
            std::lock_guard<std::mutex> lock(g_mu);
            ModState &ms = g_mods[lower(modName)];
            ms.name = modName;
            ms.dir = modDir;
            ms.defs.clear();
            const Parsed fromIni = fromIniText(readTextFile(modDir / "mod.ini"));
            mergeDefs(ms.defs, fromIni.defs);
            const Parsed fromJson = fromJsonText(readTextFile(modDir / "settings.json"));
            mergeDefs(ms.defs, fromJson.defs);
            loadValuesLocked(ms);
        }

        void mergeLuaDefs(const std::string &modName, const fs::path &modDir, const std::vector<Def> &defs)
        {
            std::lock_guard<std::mutex> lock(g_mu);
            ModState &ms = g_mods[lower(modName)];
            if (ms.name.empty())
            {
                ms.name = modName;
                ms.dir = modDir;
            }
            mergeDefs(ms.defs, defs);
            loadValuesLocked(ms);
        }

        std::string getValue(const std::string &modName, const std::string &key, bool *found)
        {
            std::lock_guard<std::mutex> lock(g_mu);
            if (found)
                *found = false;
            auto it = g_mods.find(lower(modName));
            if (it == g_mods.end())
                return {};
            auto vit = it->second.values.find(lower(key));
            if (vit == it->second.values.end())
                return {};
            if (found)
                *found = true;
            return vit->second;
        }

        bool setValue(const std::string &modName, const std::string &key, const std::string &rawValue,
                      std::string *normalizedOut)
        {
            ChangeCallback cb;
            std::string norm;
            std::string canonicalMod, canonicalKey;
            {
                std::lock_guard<std::mutex> lock(g_mu);
                auto it = g_mods.find(lower(modName));
                if (it == g_mods.end())
                    return false;
                ModState &ms = it->second;
                auto dit = std::find_if(ms.defs.begin(), ms.defs.end(),
                                        [&](const Def &d) { return lower(d.key) == lower(key); });
                if (dit == ms.defs.end())
                    return false;
                norm = normalize(*dit, rawValue, nullptr);
                ms.values[lower(dit->key)] = norm;
                canonicalMod = ms.name;
                canonicalKey = dit->key;
                if (dit->mapped())
                {
                    const fs::path p = ms.dir / fs::path(reinterpret_cast<const char8_t *>(dit->file.c_str()));
                    const std::string cur = readTextFile(p);
                    writeTextFile(p, iniWith(cur, dit->iniKey, norm));
                }
                else
                {
                    const fs::path p = ms.dir / "settings.ini";
                    const std::string cur = readTextFile(p);
                    writeTextFile(p, withValue(cur, dit->key, norm));
                }
                cb = g_onChange;
            }
            if (normalizedOut)
                *normalizedOut = norm;
            if (cb)
                cb(canonicalMod, canonicalKey, norm);
            return true;
        }

        std::vector<Def> defsFor(const std::string &modName)
        {
            std::lock_guard<std::mutex> lock(g_mu);
            auto it = g_mods.find(lower(modName));
            return it == g_mods.end() ? std::vector<Def>{} : it->second.defs;
        }

        std::vector<std::string> modsWithSettings()
        {
            std::lock_guard<std::mutex> lock(g_mu);
            std::vector<std::string> out;
            for (const auto &[_, ms] : g_mods)
                if (!ms.defs.empty())
                    out.push_back(ms.name);
            return out;
        }

        void setChangeCallback(ChangeCallback cb)
        {
            std::lock_guard<std::mutex> lock(g_mu);
            g_onChange = std::move(cb);
        }

        void drawPanel()
        {
            const auto mods = modsWithSettings();
            if (mods.empty() || !ImGui::GetCurrentContext())
                return;
            ImGui::Spacing();
            ImGui::SeparatorText("Mod settings");
            for (const std::string &mod : mods)
            {
                const auto defs = defsFor(mod);
                if (defs.empty())
                    continue;
                if (!ImGui::TreeNodeEx(mod.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
                    continue;
                for (const Def &d : defs)
                {
                    const std::string label = (d.label.empty() ? d.key : d.label) + "##" + mod + "_" + d.key;
                    const std::string cur = getValue(mod, d.key);
                    switch (d.type)
                    {
                    case Type::Toggle:
                    {
                        bool b = (cur == "1" || lower(cur) == "true" || lower(cur) == "on");
                        if (ImGui::Checkbox(label.c_str(), &b))
                            setValue(mod, d.key, b ? "1" : "0");
                        break;
                    }
                    case Type::Number:
                    {
                        float v = static_cast<float>(std::atof(cur.c_str()));
                        const float lo = static_cast<float>(d.min);
                        const float hi = static_cast<float>(d.max);
                        if (hi > lo)
                        {
                            if (ImGui::SliderFloat(label.c_str(), &v, lo, hi,
                                                   d.step >= 1.0 ? "%.0f" : "%.2f"))
                                setValue(mod, d.key, numberText(v, d.step));
                        }
                        else if (ImGui::InputFloat(label.c_str(), &v))
                        {
                            setValue(mod, d.key, numberText(v, d.step));
                        }
                        break;
                    }
                    case Type::Choice:
                    {
                        int idx = 0;
                        for (size_t i = 0; i < d.options.size(); ++i)
                            if (lower(d.options[i]) == lower(cur))
                                idx = static_cast<int>(i);
                        const char *preview = (!d.options.empty() && idx < static_cast<int>(d.options.size()))
                                                  ? d.options[static_cast<size_t>(idx)].c_str()
                                                  : cur.c_str();
                        if (ImGui::BeginCombo(label.c_str(), preview))
                        {
                            for (size_t i = 0; i < d.options.size(); ++i)
                            {
                                const bool sel = static_cast<int>(i) == idx;
                                if (ImGui::Selectable(d.options[i].c_str(), sel))
                                    setValue(mod, d.key, d.options[i]);
                            }
                            ImGui::EndCombo();
                        }
                        break;
                    }
                    case Type::Key:
                    {
                        char buf[64]{};
                        std::snprintf(buf, sizeof(buf), "%s", cur.c_str());
                        if (ImGui::InputText(label.c_str(), buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue))
                            setValue(mod, d.key, buf);
                        break;
                    }
                    }
                    if (!d.help.empty() && ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", d.help.c_str());
                }
                ImGui::TreePop();
            }
        }
    } // namespace host
} // namespace vcs::modsettings
