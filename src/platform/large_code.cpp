// [gta-recomp][sa] The program's own code in 2 MB pages (platform/large_code.h).
#include "platform/large_code.h"

#if defined(__linux__)

#include "util/env.h"

#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <link.h>
#include <sys/mman.h>

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif

namespace platform
{
    namespace
    {
        constexpr uintptr_t kLarge = 2u << 20;

        struct Code
        {
            uintptr_t inside = 0; // an address of the segment looked for
            uintptr_t begin = 0, end = 0;
        };

        int findCode(dl_phdr_info *info, size_t, void *arg)
        {
            Code &code = *static_cast<Code *>(arg);
            for (int i = 0; i < info->dlpi_phnum; ++i)
            {
                const ElfW(Phdr) &h = info->dlpi_phdr[i];
                const uintptr_t begin = info->dlpi_addr + h.p_vaddr;
                if (h.p_type == PT_LOAD && (h.p_flags & PF_X) && !(h.p_flags & PF_W) && code.inside >= begin &&
                    code.inside < begin + h.p_filesz)
                {
                    code.begin = begin;
                    code.end = begin + h.p_filesz;
                    return 1;
                }
            }
            return 0;
        }

        // KB of [begin, end) in 2 MB pages (/proc/self/smaps)
        size_t largeKilobytes(uintptr_t begin, uintptr_t end)
        {
            std::FILE *f = std::fopen("/proc/self/smaps", "r");
            if (!f)
                return 0;
            size_t total = 0;
            bool ours = false;
            char line[512];
            while (std::fgets(line, sizeof(line), f))
            {
                uintptr_t from, to;
                size_t kb;
                if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " ", &from, &to) == 2)
                    ours = from >= begin && to <= end;
                else if (ours && std::sscanf(line, "AnonHugePages: %zu kB", &kb) == 1)
                    total += kb;
            }
            std::fclose(f);
            return total;
        }
    }

    void useLargeCodePages()
    {
        if (vcs_env::nonZero("VCS_LARGE_CODE"))
            setLargeCodePages(true);
    }

    void setLargeCodePages(bool large)
    {
        Code code;
        code.inside = reinterpret_cast<uintptr_t>(&useLargeCodePages);
        if (!dl_iterate_phdr(&findCode, &code))
            return;
        const uintptr_t begin = (code.begin + kLarge - 1) & ~(kLarge - 1), end = code.end & ~(kLarge - 1);
        if (begin >= end)
            return;
        const size_t size = end - begin;
        // the copy: aligned like the code itself, so that its 2 MB pages can move there whole
        void *room = mmap(nullptr, size + kLarge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (room == MAP_FAILED)
        {
            std::fprintf(stderr, "[code] 2 MB pages: no memory (%s)\n", std::strerror(errno));
            return;
        }
        const uintptr_t roomAt = reinterpret_cast<uintptr_t>(room), copy = (roomAt + kLarge - 1) & ~(kLarge - 1);
        void *const to = reinterpret_cast<void *>(copy);
        madvise(to, size, large ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
        std::memcpy(to, reinterpret_cast<const void *>(begin), size);
        if (large)
            madvise(to, size, MADV_COLLAPSE); // the parts the kernel had no 2 MB page ready for
        // The move replaces the mapping under this very function (and the other threads') in one system call, by the
        // same bytes.
        const bool moved = mprotect(to, size, PROT_READ | PROT_EXEC) == 0 &&
                           mremap(to, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, reinterpret_cast<void *>(begin)) != MAP_FAILED;
        const int error = errno;
        if (copy > roomAt)
            munmap(room, copy - roomAt);
        if (const uintptr_t after = roomAt + kLarge - copy; after)
            munmap(reinterpret_cast<void *>(copy + size), after);
        if (!moved)
        {
            munmap(to, size);
            std::fprintf(stderr, "[code] 2 MB pages: refused (%s), the code stays in 4 KB pages\n", std::strerror(error));
            return;
        }
        std::fprintf(stderr, "[code] %zu of %zu KB of code in 2 MB pages\n", largeKilobytes(begin, end),
                     static_cast<size_t>(code.end - code.begin) / 1024);
    }
}

#else

namespace platform
{
    void useLargeCodePages() {}
    void setLargeCodePages(bool) {}
}

#endif
