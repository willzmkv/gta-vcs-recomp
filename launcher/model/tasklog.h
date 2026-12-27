// [vcs][sa] Launcher task log recorder, ring pruner, tailer & scrubber (Master Plan Task 6.3).
#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace launcher::tasklog
{
    constexpr int kKeep = 20;
    constexpr int kCopyLines = 200;

    class Log
    {
    public:
        bool open(const std::filesystem::path &dir, const std::string &kind, const std::string &title,
                  const std::string &command, const std::vector<std::string> &envKeys, const std::string &header);
        bool isOpen() const { return m_file.is_open(); }
        void line(const std::string &text);
        void event(const std::string &text);
        void end(int exitCode, double seconds, const std::string &result);
        void discard();
        const std::filesystem::path &path() const { return m_path; }

    private:
        std::ofstream m_file;
        std::filesystem::path m_path, m_dir;
        bool m_ended = false;
    };

    struct Entry
    {
        std::filesystem::path path;
        std::string name;
        std::string kind;
        std::string when;
        std::string result;
        double time = 0;
    };

    std::vector<Entry> list(const std::filesystem::path &dir);
    std::string tail(const std::filesystem::path &path, int lines);
    std::string scrub(const std::string &text);
    std::string homeAsTilde(std::string text);
    std::string commandText(const std::vector<std::string> &argv);
} // namespace launcher::tasklog
