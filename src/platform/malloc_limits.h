// glibc's malloc gives big blocks back to the system when they are freed (docs/PERFORMANCE.md, 2026-12-26). As it comes, it
// raises the size from which a block is a mapping of its own each time such a block is freed, up to 32 MB: from then on
// decoded textures and frame-sized buffers live in the calling thread's arena, and the arena keeps the space. With the
// game's many threads each kept some 17 MB of nothing, and the memory in use rose for an hour. Linux only: Windows' heap
// always gives blocks of a megabyte and more a mapping of their own. VCS_MALLOC_LIMITS=0: glibc's own way.
#pragma once

namespace platform
{
    void limitMallocRetention(); // once, first thing in main
}
