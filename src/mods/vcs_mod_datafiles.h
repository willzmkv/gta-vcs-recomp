// [vcs][sa] Data file converters/mergers for pedstats.dat, timecyc.dat, ped.dat, object.dat, surface.dat
// (Master Plan Task 5.4).
#pragma once

#include "mods/vcs_mods_merge.h"

#include <string>
#include <vector>

namespace vcs::mods::datafiles
{
    bool handles(const std::string &discPath);
    const char *label(const std::string &discPath);

    merge::Result run(const std::string &discPath, const std::vector<uint8_t> &base,
                      const std::vector<merge::Source> &mods, const merge::Context &ctx);
} // namespace vcs::mods::datafiles
