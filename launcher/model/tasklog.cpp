// [vcs][sa] Launcher task log implementation (Master Plan Task 6.3).
#include "model/tasklog.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <sstream>

namespace fs = std::filesystem;

namespace launcher::tasklog
{
    namespace
    {
        std::string nowStamp()
        {
            const std::time_t t = std::time(nullptr);
            std::tm tm{};
#if defined(_WIN32)
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
            return buf;
        }

        std::string replaceAllCI(const std::string &src, const std::string &needle, const std::string &repl)
        {
            if (needle.empty())
                return src;
            auto low = [](std::string s) {
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                return s;
            };
            const std::string ls = low(src), ln = low(needle);
            std::string out;
            out.reserve(src.size());
            size_t pos = 0;
            while (pos < src.size())
            {
                const size_t hit = ls.find(ln, pos);
                if (hit == std::string::npos)
                {
                    out.append(src, pos, std::string::npos);
                    break;
                }
                out.append(src, pos, hit - pos);
                out.append(repl);
                pos = hit + needle.size();
            }
            return out;
        }

        void pruneOld(const fs::path &dir)
        {
            std::error_code ec;
            std::vector<fs::path> logs;
            for (const auto &e : fs::directory_iterator(dir, ec))
                if (e.is_regular_file(ec) && e.path().extension() == ".log")
                    logs.push_back(e.path());
            std::sort(logs.begin(), logs.end(), std::greater<fs::path>());
            for (size_t i = static_cast<size_t>(kKeep); i < logs.size(); ++i)
                fs::remove(logs[i], ec);
        }
    } // namespace

    bool Log::open(const fs::path &dir, const std::string &kind, const std::string &title, const std::string &command,
                   const std::vector<std::string> &envKeys, const std::string &header)
    {
        std::error_code ec;
        fs::create_directories(dir, ec);
        m_dir = dir;
        m_ended = false;
        m_path = dir / ("task-" + kind + "-" + nowStamp() + ".log");
        m_file.open(m_path, std::ios::binary | std::ios::trunc);
        if (!m_file)
            return false;
        m_file << "Title: " << title << "\n"
               << "Command: " << homeAsTilde(command) << "\n";
        if (!envKeys.empty())
        {
            m_file << "Env:";
            for (const std::string &k : envKeys)
                m_file << " " << k;
            m_file << "\n";
        }
        if (!header.empty())
            m_file << header << (header.back() == '\n' ? "" : "\n");
        m_file << "---\n";
        m_file.flush();
        return true;
    }

    void Log::line(const std::string &text)
    {
        if (!m_file || m_ended)
            return;
        m_file << text << "\n";
        m_file.flush();
    }

    void Log::event(const std::string &text) { line("[launcher] " + text); }

    void Log::end(int exitCode, double seconds, const std::string &result)
    {
        if (!m_file || m_ended)
            return;
        m_ended = true;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.2f", seconds);
        m_file << "---\nExit: " << exitCode << "\nTime: " << buf << " s\nResult: " << result << "\n";
        m_file.close();
        pruneOld(m_dir);
    }

    void Log::discard()
    {
        if (m_file.is_open())
            m_file.close();
        m_ended = true;
        std::error_code ec;
        if (!m_path.empty())
            fs::remove(m_path, ec);
    }

    std::vector<Entry> list(const fs::path &dir)
    {
        std::vector<Entry> out;
        std::error_code ec;
        for (const auto &e : fs::directory_iterator(dir, ec))
        {
            if (!e.is_regular_file(ec) || e.path().extension() != ".log")
                continue;
            Entry ent;
            ent.path = e.path();
            ent.name = e.path().filename().string();
            const std::string stem = e.path().stem().string();
            if (stem.rfind("task-", 0) == 0)
            {
                const size_t dash = stem.find('-', 5);
                if (dash != std::string::npos)
                {
                    ent.kind = stem.substr(5, dash - 5);
                    ent.when = stem.substr(dash + 1);
                }
            }
            const std::string tailTxt = tail(e.path(), 8);
            std::istringstream iss(tailTxt);
            for (std::string l; std::getline(iss, l);)
            {
                if (l.rfind("Result: ", 0) == 0)
                    ent.result = l.substr(8);
                else if (l.rfind("Time: ", 0) == 0)
                    ent.time = std::atof(l.c_str() + 6);
            }
            out.push_back(std::move(ent));
        }
        std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) { return a.name > b.name; });
        return out;
    }

    std::string tail(const fs::path &path, int lines)
    {
        std::ifstream in(path);
        if (!in || lines <= 0)
            return {};
        std::deque<std::string> ring;
        for (std::string l; std::getline(in, l);)
        {
            if (!l.empty() && l.back() == '\r')
                l.pop_back();
            ring.push_back(std::move(l));
            if (static_cast<int>(ring.size()) > lines)
                ring.pop_front();
        }
        std::string out;
        for (size_t i = 0; i < ring.size(); ++i)
        {
            if (i)
                out.push_back('\n');
            out += ring[i];
        }
        return out;
    }

    std::string homeAsTilde(std::string text)
    {
        const char *home = std::getenv("USERPROFILE");
        if (!home || !*home)
            home = std::getenv("HOME");
        if (home && *home)
        {
            std::string h = home;
            while (h.size() > 1 && (h.back() == '/' || h.back() == '\\'))
                h.pop_back();
            text = replaceAllCI(text, h, "~");
            std::string fwd = h;
            std::replace(fwd.begin(), fwd.end(), '\\', '/');
            if (fwd != h)
                text = replaceAllCI(text, fwd, "~");
        }
        return text;
    }

    std::string scrub(const std::string &text)
    {
        std::string out = homeAsTilde(text);
        const char *user = std::getenv("USERNAME");
        if (!user || !*user)
            user = std::getenv("USER");
        if (!user || !*user)
            user = std::getenv("LOGNAME");
        if (user && std::strlen(user) >= 3)
            out = replaceAllCI(out, user, "<user>");
        return out;
    }

    std::string commandText(const std::vector<std::string> &argv)
    {
        std::string out;
        for (size_t i = 0; i < argv.size(); ++i)
        {
            if (i)
                out.push_back(' ');
            const bool quote = argv[i].empty() || argv[i].find_first_of(" \t\"") != std::string::npos;
            if (!quote)
            {
                out += argv[i];
            }
            else
            {
                out.push_back('"');
                for (const char c : argv[i])
                {
                    if (c == '"')
                        out += "\\\"";
                    else
                        out.push_back(c);
                }
                out.push_back('"');
            }
        }
        return out;
    }
} // namespace launcher::tasklog
