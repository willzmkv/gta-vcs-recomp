// [vcs][sa] Scrubbed host device report implementation (Master Plan Task 6.1).
#include "debug/device_info.h"

#include "platform/platform.h"
#include "rhi/rhi.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/sysinfo.h>
#endif

namespace vcs_debug::device
{
    namespace
    {
        std::atomic<int> g_winW{0}, g_winH{0};

        uint64_t totalRamMb()
        {
#if defined(_WIN32)
            MEMORYSTATUSEX st{};
            st.dwLength = sizeof(st);
            if (GlobalMemoryStatusEx(&st))
                return st.ullTotalPhys >> 20;
#elif defined(__linux__)
            struct sysinfo si{};
            if (sysinfo(&si) == 0)
                return (uint64_t(si.totalram) * uint64_t(si.mem_unit)) >> 20;
#endif
            return 0;
        }

        const char *osLabel()
        {
#if defined(_WIN32)
            return "Windows";
#elif defined(__linux__)
            return "Linux";
#elif defined(__APPLE__)
            return "macOS";
#else
            return "Unknown";
#endif
        }

        const char *archLabel()
        {
#if defined(__x86_64__) || defined(_M_X64)
            return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
            return "arm64";
#else
            return "unknown";
#endif
        }
    } // namespace

    void captureDisplay()
    {
        int w = 0, h = 0;
        platform::windowSize(w, h);
        g_winW.store(w, std::memory_order_relaxed);
        g_winH.store(h, std::memory_order_relaxed);
    }

    std::string oneLine()
    {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s %s, %u threads, %llu MB RAM, display %dx%d",
                      osLabel(), archLabel(), std::thread::hardware_concurrency(),
                      static_cast<unsigned long long>(totalRamMb()),
                      g_winW.load(std::memory_order_relaxed), g_winH.load(std::memory_order_relaxed));
        return buf;
    }

    std::string json()
    {
        std::ostringstream oss;
        oss << "{\n"
            << "  \"os\": \"" << osLabel() << "\",\n"
            << "  \"arch\": \"" << archLabel() << "\",\n"
            << "  \"cpuThreads\": " << std::thread::hardware_concurrency() << ",\n"
            << "  \"ramMB\": " << totalRamMb() << ",\n"
            << "  \"displayWidth\": " << g_winW.load(std::memory_order_relaxed) << ",\n"
            << "  \"displayHeight\": " << g_winH.load(std::memory_order_relaxed) << "\n"
            << "}\n";
        return oss.str();
    }

    std::string text()
    {
        return std::string("Device: ") + oneLine() + "\n";
    }

    bool writeJson(const std::string &path)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out)
            return false;
        const std::string j = json();
        out.write(j.data(), static_cast<std::streamsize>(j.size()));
        return out.good();
    }
} // namespace vcs_debug::device
