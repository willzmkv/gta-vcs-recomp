// [vcs][sa] Native C++ mod management for VCSLauncher (wraps src/mods/vcs_mod_install.h with stb raw-inflate).
#pragma once

#include "mods/vcs_mod_install.h"

#include <filesystem>
#include <string>
#include <vector>

namespace model::mods
{
    std::vector<vcs::modinstall::ModEntry> list(const std::filesystem::path &modsRoot);
    vcs::modinstall::Result install(const std::filesystem::path &source, const std::filesystem::path &modsRoot,
                                    bool onePack = false, bool allowBig = false);
    bool setEnabled(const std::filesystem::path &modsRoot, const std::string &name, bool on, std::string &error);
    bool remove(const std::filesystem::path &modsRoot, const std::string &name, std::string &error);
    std::vector<vcs::modinstall::InboxItem> scanInbox(const std::filesystem::path &modsRoot, int settleSeconds = 2);
    int installInbox(const std::filesystem::path &modsRoot, std::vector<std::string> &messages);
} // namespace model::mods
