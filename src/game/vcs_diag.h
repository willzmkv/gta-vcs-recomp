// [vcs][sa] Shielded diagnostics: async deduped run log (8 MB cap), 8s freeze watchdog, plugin health
// table (VCS_HEALTH_LIMIT), Safe Mode after crash (VCS_SAFE), and scrubbed crash/freeze bundles
// (Master Plan Task 6.1).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

class PS2Runtime;

namespace vcs::diag
{
    // Safe Mode check early in main(): if VCS_SAFE=1 or `.running` sentinel remained from a crash,
    // turns optional plugins off via env overrides before they initialize.
    void applySafeMode(const std::filesystem::path &reportsRoot);
    bool safeMode();

    // Starts the async deduped run log (`logs/game-<stamp>.log`, cap 8 MB, 5 logs kept). VCS_RUNLOG=0 disables.
    void startRunLog(const std::filesystem::path &reportsRoot);

    // Records a log line into the async deduped ring (rate-limits identical consecutive repeats).
    void logLine(const std::string &line);
    std::vector<std::string> tailLines(size_t maxLines);

    // Starts the 8s freeze watchdog (`VCS_FREEZE_S`, default 8, 0 disables) and registers `report` command.
    void ready(PS2Runtime &runtime);

    // Called from game thread each frame to advance real GameThread liveness counter (atomic only, lock-free).
    void notifyGameProgress() noexcept;

    // Called from main thread each host frame to execute deferred auto-off callbacks.
    void frame();

    // Marks normal exit (removes `.running` sentinel, drains async log writer, stops freeze watchdog).
    void shutdown();

    bool gameStalled() noexcept;
    // Pure testable seam for the 8s GameThread freeze detector (independent of UI presents).
    bool evaluateFreezeStep(uint64_t curGame, uint64_t &lastGame, bool intentionallyPaused, double dtSec,
                            double &stalledSec, double limitSec) noexcept;
    std::filesystem::path reportsRoot();

    namespace health
    {
        void add(const char *name, const char *description, bool enabled, std::function<void()> off = {});
        void setEnabled(const char *name, bool enabled);
        void error(const char *name, const std::string &message);
        void refusal(const char *name, const std::string &message);
        void note(const char *name, const std::string &message);
        std::string table();
        void resetForTests();
    } // namespace health
} // namespace vcs::diag
