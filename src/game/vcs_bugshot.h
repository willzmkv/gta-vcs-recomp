// [vcs][sa] F9 Bugshot capture (Master Plan Task 6.1):
// Captures a scrubbed bug report folder (`captures/<YYYYmmdd-HHMMSS>/`) holding `state.txt`,
// `frames.txt` (rolling present timeline), `device.json`, and screenshot frame(s) on F9 or `bugshot`.
//
// VCS_BUGSHOT=0 disables completely; VCS_BUGSHOT_DIR overrides output folder.
#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace vcs::bugshot
{
    void install(const std::filesystem::path &dataDir);
    void frame();

    // Monotonic count of host frames presented (read lock-free by vcs_diag freeze watchdog).
    unsigned long long presentedFrames() noexcept;

    // Builds scrubbed state.txt text (device, health table, log tail, reason).
    std::string stateText(const std::string &reason);

    // Writes a scrubbed capture folder into `dir` asynchronously or synchronously.
    bool captureInto(const std::filesystem::path &dir, const std::string &reason, std::string &outError);

    std::filesystem::path capturesFolder();
} // namespace vcs::bugshot
