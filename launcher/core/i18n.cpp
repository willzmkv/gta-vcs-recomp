// [vcs][sa] Launcher i18n translation registry implementation (Master Plan Task 6.3).
#include "core/i18n.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace fs = std::filesystem;

namespace i18n
{
    namespace
    {
        struct Table
        {
            Language info;
            std::unordered_map<std::string, std::string> strings;
        };

        std::vector<Table> g_tables;
        std::vector<Language> g_langs;
        size_t g_active = 0;
        std::unordered_map<std::string, std::string> g_passthrough;

        constexpr const char *kBuiltinEn =
            "@code en\n"
            "@name English\n"
            "Play\tPlay\n"
            "Build\tBuild\n"
            "Update build\tUpdate build\n"
            "Settings\tSettings\n"
            "Saves\tSaves\n"
            "Mods\tMods\n"
            "Report a problem\tReport a problem\n"
            "Copy log\tCopy log\n"
            "Copied to clipboard\tCopied to clipboard\n"
            "{0} file\t{0} file\n"
            "{0} files\t{0} files\n";

        constexpr const char *kBuiltinPtBr =
            "@code pt-BR\n"
            "@name Português (Brasil)\n"
            "Play\tJogar\n"
            "Build\tCompilar\n"
            "Update build\tAtualizar compilação\n"
            "Settings\tConfigurações\n"
            "Saves\tSaves\n"
            "Mods\tMods\n"
            "Report a problem\tReportar um problema\n"
            "Copy log\tCopiar log\n"
            "Copied to clipboard\tCopiado para a área de transferência\n"
            "{0} file\t{0} arquivo\n"
            "{0} files\t{0} arquivos\n";

        std::string lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        }

        std::string unescape(const std::string &in)
        {
            std::string out;
            out.reserve(in.size());
            for (size_t i = 0; i < in.size(); ++i)
            {
                if (in[i] == '\\' && i + 1 < in.size())
                {
                    const char n = in[++i];
                    if (n == 'n')
                        out.push_back('\n');
                    else if (n == 't')
                        out.push_back('\t');
                    else
                        out.push_back(n);
                }
                else
                {
                    out.push_back(in[i]);
                }
            }
            return out;
        }

        Table parseLang(const std::string &text)
        {
            Table t;
            std::istringstream iss(text);
            std::string line;
            while (std::getline(iss, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line.empty() || line[0] == '#')
                    continue;
                if (line.rfind("@code ", 0) == 0)
                {
                    t.info.code = line.substr(6);
                    continue;
                }
                if (line.rfind("@name ", 0) == 0)
                {
                    t.info.name = line.substr(6);
                    continue;
                }
                const size_t tab = line.find('\t');
                if (tab == std::string::npos)
                    continue;
                t.strings[unescape(line.substr(0, tab))] = unescape(line.substr(tab + 1));
            }
            if (t.info.name.empty())
                t.info.name = t.info.code;
            return t;
        }

        void addOrReplace(Table t)
        {
            if (t.info.code.empty())
                return;
            for (Table &cur : g_tables)
            {
                if (lower(cur.info.code) == lower(t.info.code))
                {
                    cur = std::move(t);
                    return;
                }
            }
            g_tables.push_back(std::move(t));
        }

        void rebuildLangList()
        {
            g_langs.clear();
            for (const Table &t : g_tables)
                g_langs.push_back(t.info);
        }
    } // namespace

    void init(const std::string &wanted, const std::string &extraFolder, const std::string &systemLanguage)
    {
        g_tables.clear();
        addOrReplace(parseLang(kBuiltinEn));
        addOrReplace(parseLang(kBuiltinPtBr));

        if (!extraFolder.empty())
        {
            std::error_code ec;
            const fs::path extraPath(std::u8string_view(reinterpret_cast<const char8_t *>(extraFolder.data()), extraFolder.size()));
            for (const auto &e : fs::directory_iterator(extraPath, ec))
            {
                if (!e.is_regular_file(ec) || lower(e.path().extension().string()) != ".lang")
                    continue;
                std::ifstream in(e.path(), std::ios::binary);
                if (!in)
                    continue;
                std::string txt((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                addOrReplace(parseLang(txt));
            }
        }
        rebuildLangList();
        select(wanted, systemLanguage);
    }

    void select(const std::string &wanted, const std::string &systemLanguage)
    {
        if (g_tables.empty())
        {
            addOrReplace(parseLang(kBuiltinEn));
            addOrReplace(parseLang(kBuiltinPtBr));
            rebuildLangList();
        }
        const std::string target = lower((wanted.empty() || wanted == "system") ? systemLanguage : wanted);
        g_active = 0; // default English
        // Exact match first, then primary language prefix match (e.g. "pt" -> "pt-BR").
        for (size_t i = 0; i < g_tables.size(); ++i)
        {
            if (lower(g_tables[i].info.code) == target)
            {
                g_active = i;
                return;
            }
        }
        const std::string primary = target.substr(0, target.find('-'));
        for (size_t i = 0; i < g_tables.size(); ++i)
        {
            const std::string c = lower(g_tables[i].info.code);
            if (c.substr(0, c.find('-')) == primary)
            {
                g_active = i;
                return;
            }
        }
    }

    const std::vector<Language> &languages() { return g_langs; }

    const std::string &current()
    {
        static const std::string kEn = "en";
        return g_active < g_tables.size() ? g_tables[g_active].info.code : kEn;
    }

    const std::string &tr(const std::string &english)
    {
        if (g_active < g_tables.size())
        {
            const auto it = g_tables[g_active].strings.find(english);
            if (it != g_tables[g_active].strings.end())
                return it->second;
        }
        auto &slot = g_passthrough[english];
        if (slot.empty())
            slot = english;
        return slot;
    }

    const std::string &tr(const char *english)
    {
        return tr(std::string(english ? english : ""));
    }

    std::string fmt(const std::string &pattern, std::initializer_list<std::string> values)
    {
        std::vector<std::string> vals(values);
        std::string out = pattern;
        for (size_t i = 0; i < vals.size(); ++i)
        {
            const std::string tok = "{" + std::to_string(i) + "}";
            size_t pos = 0;
            while ((pos = out.find(tok, pos)) != std::string::npos)
            {
                out.replace(pos, tok.size(), vals[i]);
                pos += vals[i].size();
            }
        }
        return out;
    }

    std::string trn(const char *one, const char *other, long n)
    {
        return trf(n == 1 ? one : other, {std::to_string(n)});
    }
} // namespace i18n
