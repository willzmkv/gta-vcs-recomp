// [vcs][sa] env.txt loader & writer implementation (Master Plan Task 6.2).
#include "platform/env_file.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace fs = std::filesystem;

namespace platform
{
    namespace
    {
        std::mutex g_envMutex;
        std::unordered_set<std::string> g_fromReal;

        std::string trim(const std::string &s)
        {
            const size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos)
                return {};
            const size_t b = s.find_last_not_of(" \t\r\n");
            return s.substr(a, b - a + 1);
        }
    } // namespace

    void setEnvVar(const std::string &name, const std::string &value)
    {
#if defined(_WIN32)
        _putenv_s(name.c_str(), value.c_str());
#else
        setenv(name.c_str(), value.c_str(), 1);
#endif
    }

    bool envNameAllowed(const std::string &name)
    {
        if (name.rfind("VCS_", 0) != 0 && name.rfind("PS2X_", 0) != 0)
            return false;
        if (name == "VCS_DATA_DIR" || name == "VCS_BUILD_DIR" || name == "VCS_MODLOADER_DIR")
            return false;
        for (const unsigned char c : name)
            if (!std::isupper(c) && !std::isdigit(c) && c != '_')
                return false;
        return name.size() > 5u;
    }

    std::vector<std::pair<std::string, std::string>> readEnvFile(const fs::path &file, std::vector<std::string> *ignored)
    {
        std::vector<std::pair<std::string, std::string>> out;
        std::ifstream in(file);
        if (!in)
            return out;
        std::string line;
        int lineNo = 0;
        while (std::getline(in, line))
        {
            ++lineNo;
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            // Strip UTF-8 BOM on line 1.
            if (lineNo == 1 && line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEFu &&
                static_cast<unsigned char>(line[1]) == 0xBBu && static_cast<unsigned char>(line[2]) == 0xBFu)
                line.erase(0, 3);
            const std::string t = trim(line);
            if (t.empty() || t[0] == '#' || t[0] == ';')
                continue;
            const size_t eq = t.find('=');
            if (eq == std::string::npos)
            {
                if (ignored)
                    ignored->push_back("line " + std::to_string(lineNo) + ": missing '='");
                continue;
            }
            const std::string k = trim(t.substr(0, eq));
            std::string v = trim(t.substr(eq + 1));
            if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\'')))
                v = v.substr(1, v.size() - 2);
            if (!envNameAllowed(k))
            {
                if (ignored)
                    ignored->push_back("line " + std::to_string(lineNo) + ": disallowed variable '" + k + "'");
                continue;
            }
            out.emplace_back(k, v);
        }
        return out;
    }

    EnvFileReport applyEnvFile(const fs::path &file)
    {
        EnvFileReport rep;
        std::error_code ec;
        if (file.empty() || !fs::is_regular_file(file, ec))
            return rep;
        rep.found = true;
        const auto pairs = readEnvFile(file, &rep.ignored);
        std::lock_guard<std::mutex> lock(g_envMutex);
        for (const auto &[k, v] : pairs)
        {
            if (const char *cur = std::getenv(k.c_str()); cur != nullptr)
            {
                g_fromReal.insert(k);
                rep.shadowed.push_back(k);
                continue;
            }
            setEnvVar(k, v);
            rep.applied.push_back(k + "=" + v);
        }
        return rep;
    }

    bool fromRealEnvironment(const std::string &name)
    {
        std::lock_guard<std::mutex> lock(g_envMutex);
        return g_fromReal.count(name) != 0;
    }

    bool writeEnvFileValue(const fs::path &file, const std::string &name, const std::string *value)
    {
        if (!envNameAllowed(name))
            return false;
        std::vector<std::string> lines;
        {
            std::ifstream in(file);
            std::string line;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                lines.push_back(std::move(line));
            }
        }
        bool updated = false;
        std::vector<std::string> outLines;
        for (const std::string &l : lines)
        {
            const std::string t = trim(l);
            const size_t eq = t.find('=');
            if (!t.empty() && t[0] != '#' && t[0] != ';' && eq != std::string::npos && trim(t.substr(0, eq)) == name)
            {
                if (value && !updated)
                {
                    outLines.push_back(name + "=" + *value);
                    updated = true;
                }
                continue;
            }
            outLines.push_back(l);
        }
        if (value && !updated)
            outLines.push_back(name + "=" + *value);

        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        const fs::path tmp = file.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            for (const std::string &l : outLines)
                out << l << "\n";
            if (!out.good())
                return false;
        }
        fs::rename(tmp, file, ec);
        return !ec;
    }

    std::vector<std::string> EnvFileReport::logLines(const fs::path &file) const
    {
        std::vector<std::string> out;
        if (!found)
            return out;
        out.push_back("[env] loaded " + file.string() + ": " + std::to_string(applied.size()) + " applied, " +
                      std::to_string(shadowed.size()) + " shadowed, " + std::to_string(ignored.size()) + " ignored");
        for (const std::string &ig : ignored)
            out.push_back("[env]   ignored: " + ig);
        return out;
    }
} // namespace platform
