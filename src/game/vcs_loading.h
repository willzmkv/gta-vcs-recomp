// [gta-recomp][sa] Loading screen and idle poll acceleration for GTA: Vice City Stories (SLUS-21590).
//
// Switches (Rule 1, parsed via vcs_env):
// - VCS_LOADSCREEN=0 : authentic PS2 fixed-frame save-load message loops (40 + 70 frames) and unmodified boot charge.
// - VCS_IDLE=0|1|2   : 0 = original DelayThread(1000) semaphore/alarm polls; 1 (default) = EeScheduler::idleStep(true);
//                      2 = EeScheduler::idleStep(false) (advance EE clock directly to next deadline).
// - VCS_LOAD_CHARGE_SHIFT=<n> : EE guest charge shift during loading phases (default 3; -1 disables).
// - VCS_LOAD_LOG=1   : emit `[load] +... s` timeline lines to stderr.
#pragma once

#include <cstdint>

class PS2Runtime;

namespace vcs::loading
{
    // Main thread, after the ELF is loaded: installs loading/idle hooks and the `loadtime` control command.
    void install(PS2Runtime &runtime);

    // true (default): skip redundant fixed-frame save-load progress/success loops and apply loading charge shift;
    // false: authentic PS2 timing (VCS_LOADSCREEN=0). Any thread.
    void setFastLoadingScreens(bool on) noexcept;
    [[nodiscard]] bool fastLoadingScreens() noexcept;

    // Any thread: true while inside a boot or save-load loading phase (for freeze watchdogs).
    [[nodiscard]] bool screenUp() noexcept;

    // EE executor thread: true while vcs::loading holds an elevated EE charge shift (so vcs_framerate's
    // limiterWait does not overwrite VCS_LOAD_CHARGE_SHIFT back down mid-load).
    [[nodiscard]] bool chargeShiftActive() noexcept;

    // Host seconds elapsed since process start.
    [[nodiscard]] double secondsSinceStart() noexcept;

    // Pure policy predicates (seams for unit testing):
    // True when FUN_003B6918's caller is a fixed-frame save-load/new-game progress or success loop in FUN_003BA478
    // that should complete after drawing 1 frame instead of repeating 40 or 70 frames. Error-message loops return false.
    [[nodiscard]] bool shouldFastSkipSaveMessage(uint32_t returnAddress, bool fastEnabled,
                                                 int32_t remainingFrames) noexcept;

    // True when FUN_00468318 (DelayThread) is called from a known boot/streaming/sound poll loop with a short sleep
    // duration (1..2000 us) suitable for EeScheduler::idleStep.
    [[nodiscard]] bool isPollDelayCaller(uint32_t returnAddress, uint32_t usec) noexcept;
}
