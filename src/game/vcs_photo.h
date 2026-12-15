// [vcs][sa] Photo mode PNG saver: detects camera shutter shots (weapon 38 film count drop) and saves
// a native-resolution PNG in <dataDir>/photos/ (or VCS_PHOTO_DIR). VCS_PHOTO_SAVE=0 disables.
#pragma once

#include <filesystem>

class PS2Runtime;

namespace vcs::photo
{
    void install(PS2Runtime &runtime);
    // Main thread, once per host frame: watches the player's camera weapon slot for shutter releases.
    void frame(const std::filesystem::path &dataDir);

    // Pure shutter edge detector (tested in selftest.cpp): true when camera stays equipped and ammo drops.
    inline bool shutterDetected(int prevAmmo, int curAmmo) noexcept
    {
        return prevAmmo >= 0 && curAmmo >= 0 && curAmmo < prevAmmo;
    }
} // namespace vcs::photo
