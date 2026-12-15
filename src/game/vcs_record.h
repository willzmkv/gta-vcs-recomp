// [vcs][sa] Native gameplay MP4 recording (H.264 + AAC via ffmpeg): async RHI readback + 48 kHz lock-free audio tap.
// Hotkey: F12 (controls.record_key, routed via vcs_toolkeys). Control command: `record start|stop|status`.
// Env switches: VCS_RECORD=0 disables, VCS_RECORD_DIR, VCS_RECORD_FFMPEG, VCS_RECORD_SPLIT_SECONDS,
// VCS_RECORD_WARN_FREE_MB, VCS_RECORD_MIN_FREE_MB, VCS_RECORD_SYNCTEST=1, VCS_RECORD_INDICATOR_IN_CAPTURES=1.
#pragma once

#include <filesystem>
#include <string>

namespace vcs::record
{
    void registerSettings();
    void install(const std::filesystem::path &dataDir);
    void frame();
    void shutdown();
    std::string statusText();
} // namespace vcs::record
