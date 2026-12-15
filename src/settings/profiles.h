// [vcs][sa] Settings profiles, versioned migrations, and portable JSON export/import (Master Plan Task 5.6).
// Strips personal paths/ISO/window coordinates from profiles so shared profiles never leak user paths.
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace settings::profiles
{
    namespace fs = std::filesystem;

    inline constexpr int kSchema = 1;
    inline constexpr int kDefaultsVersion = 1;
    inline constexpr int kBackupsKept = 10;
    inline constexpr int kFormat = 1;
    inline constexpr const char *kFormatTag = "vcs-recomp-profile";

    struct Roots
    {
        fs::path settings; // directory holding vcs.ini, profiles/, backups/
        fs::path data;     // VCS_DATA_DIR
    };

    struct Step
    {
        int from = 0;
        std::vector<std::pair<std::string, std::string>> renames;
        std::vector<std::string> removes;
    };

    struct Info
    {
        std::string name;
        std::string slug;
        std::string savedUtc;
        std::string appVersion;
        bool isDefault = false;
        bool active = false;
    };

    // Returns true for keys holding personal paths, ISO path, window placement, or account identifiers.
    bool isPersonalKey(const std::string &key, const std::string &value);

    // Parses non-comment key=value pairs in order.
    std::vector<std::pair<std::string, std::string>> parseIni(const std::string &text);

    // Removes comments, blank lines, and personal keys from INI text.
    std::string filterIni(const std::string &text);

    // Merges non-personal keys from `incoming` into `current`, preserving comments and untouched lines.
    std::string mergeIni(const std::string &current, const std::string &incoming,
                         const std::function<bool(const std::string &)> &resetKnown = {});

    // Migrates INI text from schema `from` to `to` using `steps`, commenting removed keys cleanly.
    std::string migrateIni(const std::string &text, int from, int to, const std::vector<Step> &steps,
                           std::vector<std::string> &log);

    std::string slugFor(const std::string &name);

    fs::path makeBackup(const Roots &r, const std::string &reason, int keep = kBackupsKept);
    std::vector<std::string> listBackups(const Roots &r);
    bool restoreBackup(const Roots &r, const std::string &name, std::string &error);

    std::vector<Info> list(const Roots &r);
    bool save(const Roots &r, const std::string &name, const std::string &appVersion, std::string &error);
    bool load(const Roots &r, const std::string &name, std::string &error,
              const std::function<bool(const std::string &)> &resetKnown = {});
    bool rename(const Roots &r, const std::string &name, const std::string &newName, std::string &error);
    bool remove(const Roots &r, const std::string &name, std::string &error);
    bool setDefault(const Roots &r, const std::string &name, std::string &error);
    std::string defaultName(const Roots &r);
    std::string activeName(const Roots &r);

    // Single-file portable JSON export/import (never contains personal paths).
    bool exportTo(const Roots &r, const std::string &name, const fs::path &file, std::string &error);
    bool importFrom(const Roots &r, const fs::path &file, std::string &usedName, std::string &error);

    std::string summary(const Roots &r);
} // namespace settings::profiles
