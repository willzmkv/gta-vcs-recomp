// [gta-recomp][sa] What a thread is for, told to the scheduler (docs/PERFORMANCE.md "Thread priorities and cores").
//
// The threads a frame waits for (main, game, GS stage, render worker) go before other programs' work, those nobody waits
// for (saving caches, pipelines made ahead, logs) after it. Linux: nice values, as far as the user's limits let them be
// raised (RLIMIT_NICE; lowering always works); Windows: thread priorities.
//   VCS_THREAD_PRIORITY=0  all threads as the system starts them
//   VCS_PIN_THREADS=1      each of the frame's threads on a processor core of its own, the others where the system puts
//                          them (off: 3-5 % slower than leaving it to the system, on a Ryzen 7 5800X)
#pragma once

namespace platform
{
    enum class ThreadRole
    {
        Frame,
        Background,
    };

    // For the calling thread, at its start.
    void setThreadRole(ThreadRole role);
    // All threads that told their role: priorities and cores on or off from now on (the control command "threads").
    void applyThreadRoles(bool priorities, bool pinned);
}
