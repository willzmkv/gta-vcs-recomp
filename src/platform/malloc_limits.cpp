#include "platform/malloc_limits.h"

#include "util/env.h"

#if defined(__linux__) && defined(__GLIBC__)
#include <malloc.h>
#endif

namespace platform
{
    void limitMallocRetention()
    {
#if defined(__linux__) && defined(__GLIBC__)
        if (vcs_env::off("VCS_MALLOC_LIMITS"))
            return;
        mallopt(M_MMAP_THRESHOLD, 2 << 20); // setting it also stops glibc from raising it
        mallopt(M_TRIM_THRESHOLD, 4 << 20); // what an arena may keep free at its end (128 KB would trim all the time)
#endif
    }
}
