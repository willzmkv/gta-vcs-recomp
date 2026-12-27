// [gta-recomp][sa] What a thread is for, told to the scheduler (platform/thread_role.h).
#include "platform/thread_role.h"

#include "util/env.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace platform
{
    namespace
    {
        std::mutex g_mutex;
        struct Thread
        {
            uint32_t id;
            ThreadRole role;
        };
        std::vector<Thread> g_threads; // (a thread takes itself out at its end)
        bool g_priorities = true, g_pinned = false, g_read = false;

        void readSwitches()
        {
            if (g_read)
                return;
            g_read = true;
            g_priorities = vcs_env::defaultOn("VCS_THREAD_PRIORITY");
            g_pinned = vcs_env::nonZero("VCS_PIN_THREADS");
        }

#if defined(__linux__)
        constexpr int kFrameNice = -5, kBackgroundNice = 10;

        uint32_t currentThread() { return static_cast<uint32_t>(syscall(SYS_gettid)); }

        int readNumber(int cpu, const char *what)
        {
            const std::string path = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/" + what;
            int value = -1;
            if (std::FILE *f = std::fopen(path.c_str(), "r"))
            {
                if (std::fscanf(f, "%d", &value) != 1)
                    value = -1;
                std::fclose(f);
            }
            return value;
        }

        // The process's processors, by core; only the cores of the last-level cache that has most of them (the frame's
        // threads hand each other data).
        const std::vector<cpu_set_t> &cores()
        {
            static const std::vector<cpu_set_t> found = [] {
                cpu_set_t allowed;
                CPU_ZERO(&allowed);
                std::map<int, std::map<std::pair<int, int>, cpu_set_t>> byCache;
                if (sched_getaffinity(getpid(), sizeof(allowed), &allowed) == 0)
                    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
                        if (CPU_ISSET(cpu, &allowed))
                        {
                            auto &core = byCache[readNumber(cpu, "cache/index3/id")];
                            const std::pair<int, int> id{readNumber(cpu, "topology/physical_package_id"), readNumber(cpu, "topology/core_id")};
                            CPU_SET(cpu, &core.try_emplace(id).first->second); // (value-initialised: empty)
                        }
                std::vector<cpu_set_t> best;
                for (const auto &[cache, set] : byCache)
                    if (set.size() > best.size())
                    {
                        best.clear();
                        for (const auto &[id, cpus] : set)
                            best.push_back(cpus);
                    }
                return best;
            }();
            return found;
        }
        const cpu_set_t &everywhere()
        {
            static const cpu_set_t set = [] {
                cpu_set_t s;
                CPU_ZERO(&s);
                sched_getaffinity(getpid(), sizeof(s), &s);
                return s;
            }();
            return set;
        }

        void apply(const Thread &t, uint32_t frameIndex)
        {
            const int nice = !g_priorities ? 0 : t.role == ThreadRole::Frame ? kFrameNice : kBackgroundNice;
            if (setpriority(PRIO_PROCESS, t.id, nice) != 0 && nice < 0)
            {
                static bool told = false;
                if (!told)
                    std::fprintf(stderr, "[threads] the frame's threads stay at the usual priority: %s (RLIMIT_NICE)\n", std::strerror(errno));
                told = true;
            }
            const cpu_set_t &all = everywhere(); // (read before any thread is pinned)
            const bool pin = g_pinned && t.role == ThreadRole::Frame && cores().size() > 4u; // one core left for the rest
            sched_setaffinity(static_cast<pid_t>(t.id), sizeof(cpu_set_t), pin ? &cores()[1u + frameIndex % (cores().size() - 1u)] : &all);
        }
#elif defined(_WIN32)
        uint32_t currentThread() { return GetCurrentThreadId(); }

        const std::vector<DWORD_PTR> &cores()
        {
            static const std::vector<DWORD_PTR> found = [] {
                std::vector<DWORD_PTR> list;
                DWORD size = 0;
                GetLogicalProcessorInformation(nullptr, &size);
                std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
                DWORD_PTR process = 0, system = 0, cache = 0;
                GetProcessAffinityMask(GetCurrentProcess(), &process, &system);
                if (info.empty() || !GetLogicalProcessorInformation(info.data(), &size))
                    return list;
                const auto count = [](DWORD_PTR m) {
                    int n = 0;
                    for (; m; m &= m - 1)
                        ++n;
                    return n;
                };
                for (const auto &i : info) // the last-level cache with most processors
                    if (i.Relationship == RelationCache && i.Cache.Level == 3 && count(i.ProcessorMask & process) > count(cache))
                        cache = i.ProcessorMask & process;
                for (const auto &i : info)
                    if (const DWORD_PTR mask = i.ProcessorMask & (cache ? cache : process); i.Relationship == RelationProcessorCore && mask)
                        list.push_back(mask);
                return list;
            }();
            return found;
        }

        void apply(const Thread &t, uint32_t frameIndex)
        {
            const HANDLE thread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, t.id);
            if (!thread)
                return;
            SetThreadPriority(thread, !g_priorities                  ? THREAD_PRIORITY_NORMAL
                                      : t.role == ThreadRole::Frame ? THREAD_PRIORITY_ABOVE_NORMAL
                                                                    : THREAD_PRIORITY_BELOW_NORMAL);
            DWORD_PTR process = 0, system = 0;
            GetProcessAffinityMask(GetCurrentProcess(), &process, &system);
            const bool pin = g_pinned && t.role == ThreadRole::Frame && cores().size() > 4u;
            if (const DWORD_PTR mask = pin ? cores()[1u + frameIndex % (cores().size() - 1u)] : process)
                SetThreadAffinityMask(thread, mask);
            CloseHandle(thread);
        }
#else
        uint32_t currentThread() { return 0; }
        void apply(const Thread &, uint32_t) {}
#endif

        void applyAllLocked()
        {
            uint32_t frame = 0;
            for (const Thread &t : g_threads)
                apply(t, t.role == ThreadRole::Frame ? frame++ : 0u);
        }

        struct Registered
        {
            uint32_t id = 0;
            ~Registered()
            {
                if (!id)
                    return;
                std::lock_guard<std::mutex> lock(g_mutex); // (its number may become another thread's)
                std::erase_if(g_threads, [this](const Thread &t) { return t.id == id; });
            }
        };
    }

    void setThreadRole(ThreadRole role)
    {
        static thread_local Registered self;
        std::lock_guard<std::mutex> lock(g_mutex);
        readSwitches();
        if (!self.id)
        {
            self.id = currentThread();
            g_threads.push_back({self.id, role});
        }
        for (Thread &t : g_threads)
            if (t.id == self.id)
                t.role = role;
        if (g_priorities || g_pinned)
            applyAllLocked();
    }

    void applyThreadRoles(bool priorities, bool pinned)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_read = true;
        g_priorities = priorities;
        g_pinned = pinned;
        applyAllLocked();
    }
}
