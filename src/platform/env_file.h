// [vcs][sa] env.txt: player-editable environment overrides loaded before the first getenv()
// (Master Plan Task 6.2). Real process environment variables ALWAYS win over env.txt.
#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace platform
{
    struct EnvFileReport
    {
        std::vector<std::string> applied;
        std::vector<std::string> shadowed;
        std::vector<std::string> ignored;
        bool found = false;
        std::vector<std::string> logLines(const std::filesystem::path &file) const;
    };

    // Allows `VCS_*` and `PS2X_*` uppercase identifier names (excluding bootstrap path vars).
    bool envNameAllowed(const std::string &name);

    std::vector<std::pair<std::string, std::string>> readEnvFile(const std::filesystem::path &file,
                                                                 std::vector<std::string> *ignored = nullptr);

    EnvFileReport applyEnvFile(const std::filesystem::path &file);
    bool fromRealEnvironment(const std::string &name);
    bool writeEnvFileValue(const std::filesystem::path &file, const std::string &name, const std::string *value);
    void setEnvVar(const std::string &name, const std::string &value);
} // namespace platform
