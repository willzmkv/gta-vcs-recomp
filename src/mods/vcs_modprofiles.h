// [vcs][sa] Named mod profiles (`mods_meta.json`) & automatic pre-switch snapshots (`mods_snapshots/`, newest 20)
// (Master Plan Task 5.6). Plain std C++20, headless-testable.
#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace vcs::modprofiles
{
    struct ModState
    {
        std::string folder;
        bool enabled = true;
        int priority = 50;
    };

    struct ProfileInfo
    {
        std::string name;
        std::string updatedUtc;
        bool active = false;
        std::vector<ModState> mods;
    };

    struct SnapshotInfo
    {
        std::string id;
        std::string reason;
        size_t enabledCount = 0;
    };

    struct Outcome
    {
        bool ok = false;
        std::string message;
        int turnOn = 0;
        int turnOff = 0;
        int moved = 0;
        std::vector<std::string> missing;
        std::string snapshotId;
    };

    std::vector<ProfileInfo> listProfiles(const std::filesystem::path &modsRoot);
    std::vector<SnapshotInfo> listSnapshots(const std::filesystem::path &modsRoot);

    Outcome saveProfile(const std::filesystem::path &modsRoot, const std::string &name,
                        const std::vector<ModState> &current);
    Outcome previewSwitch(const std::filesystem::path &modsRoot, const std::string &name,
                          const std::vector<ModState> &current);
    Outcome switchTo(const std::filesystem::path &modsRoot, const std::string &name,
                     const std::vector<ModState> &current, std::vector<ModState> &outTarget);
    Outcome deleteProfile(const std::filesystem::path &modsRoot, const std::string &name);
    Outcome restoreSnapshot(const std::filesystem::path &modsRoot, const std::string &snapshotId,
                            std::vector<ModState> &outRestored);

    std::string changeText(const Outcome &o);
} // namespace vcs::modprofiles
