// [gta-recomp][sa] The program's own code in 2 MB pages (Linux; docs/PERFORMANCE.md "Code in 2 MB pages").
//
// The recompiled game is ~50 MB of code run once a frame from end to end: in 4 KB pages that is far more pages than the
// processor's instruction TLB holds. useLargeCodePages() moves the part of the code that fills whole 2 MB pages to
// memory of the same address made of such pages. VCS_LARGE_CODE=1 turns it on: off by default, as it measured no gain
// beyond the noise on a Ryzen 7 5800X and costs 48 MB of memory of the game's own.
#pragma once

namespace platform
{
    // Once, at the start of main(), before other threads run. Logs what it did; on failure nothing has changed.
    // Windows: nothing (large pages need a privilege there that players do not have).
    void useLargeCodePages();
    // The code in 2 MB or in 4 KB pages from now on (the control command "largecode 0|1": both in one running game).
    void setLargeCodePages(bool large);
}
