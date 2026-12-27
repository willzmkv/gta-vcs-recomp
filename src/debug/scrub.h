// [vcs][sa] PII scrubbing for bug reports and debug bundles (Master Plan Task 6.1).
// Implements the exact same scrubbing rules as tools/bugreport.py (verified byte-for-byte):
//   - Home directory spellings (native & forward-slash, longest first) -> `~`
//   - ISO / disc image paths from vcs.ini -> `<disc image>`
//   - Account username (length >= 3, case-insensitive) -> `<user>`
//   - E-mail addresses -> `<email>`
//   - Never-in-bundle allow-list blocking disc images, ELFs, executables, memory cards, generated code.
#pragma once

#include <string>
#include <vector>

namespace vcs_debug
{
    struct ScrubRules
    {
        std::vector<std::string> homes;
        std::string user;
        std::vector<std::string> isoPaths;
        bool redactEmails = true;
    };

    std::vector<std::string> homeSpellings(const std::string &home);
    ScrubRules rulesFromEnvironment();

    std::string scrub(const std::string &text, const ScrubRules &rules);
    std::string scrubIni(const std::string &text, const ScrubRules &rules);
    std::vector<std::string> isoPathsFromIni(const std::string &text);

    // False for files that must never leave the machine (disc images, executables, saves, generated C++).
    bool allowedName(const std::string &path);
} // namespace vcs_debug
