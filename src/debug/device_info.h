// [vcs][sa] Scrubbed host device report (`device.json` & log header; Master Plan Task 6.1).
// Reports OS, CPU core count, RAM, display size, and RHI backend — never PII, serials, or paths.
#pragma once

#include <string>

namespace vcs_debug::device
{
    void captureDisplay();
    std::string json();
    std::string text();
    bool writeJson(const std::string &path);
    std::string oneLine();
} // namespace vcs_debug::device
