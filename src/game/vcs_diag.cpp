// [vcs][sa] Shielded diagnostics implementation (Master Plan Task 6.1).
#include "game/vcs_diag.h"

#include "debug/bundle.h"
#include "debug/device_info.h"
#include "debug/scrub.h"
#include "game/vcs_bugshot.h"
#include "game/vcs_guest.h"
#include "game/vcs_input.h"
#include "game/vcs_memory.h"
#include "ps2_runtime.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include "platform/thread_role.h"

#include <stddef.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace vcs::diag
{
    namespace
    {
        constexpr size_t kMaxLogBytes = 8u << 20; // 8 MB cap per run log
        constexpr size_t kMaxLogsKept = 5u;
        constexpr size_t kTailRingCap = 512u;

        std::atomic<bool> g_safeMode{false};
        std::atomic<bool> g_stopping{false};
        std::atomic<bool> g_gameStalled{false};
        std::atomic<uint64_t> g_gameProgress{0};
        fs::path g_root;
        fs::path g_logFile;
        fs::path g_sentinel;

        // Async deduped run log
        std::mutex g_logMutex;
        std::condition_variable g_logCv;
        std::deque<std::string> g_writeQueue;
        std::deque<std::string> g_tailRing;
        std::string g_lastLine;
        uint64_t g_repeatCount = 0;
        size_t g_bytesWritten = 0;
        bool g_logStarted = false;
        std::thread g_logThread;
        std::thread g_watchdogThread;

        // Plugin health table
        struct HealthRow
        {
            std::string name;
            std::string desc;
            bool enabled = true;
            uint64_t errors = 0;
            uint64_t refusals = 0;
            uint64_t notes = 0;
            std::string lastMessage;
            std::function<void()> off;
            bool pendingDisable = false;
        };
        std::mutex g_healthMutex;
        std::vector<HealthRow> g_healthRows;

        std::string nowStamp()
        {
            const std::time_t t = std::time(nullptr);
            std::tm tm{};
#if defined(_WIN32)
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
            return buf;
        }

        void setEnvSafe(const char *k, const char *v)
        {
#if defined(_WIN32)
            _putenv_s(k, v);
#else
            setenv(k, v, 1);
#endif
        }

        void pushTailLocked(const std::string &line)
        {
            g_tailRing.push_back(line);
            while (g_tailRing.size() > kTailRingCap)
                g_tailRing.pop_front();
        }

        void logWriterMain()
        {
            platform::setThreadRole(platform::ThreadRole::Background);
            std::ofstream out(g_logFile, std::ios::binary | std::ios::app);
            if (!out)
                return;
            const std::string hdr = "=== GTA: Vice City Stories Recompiled run log ===\n" +
                                    vcs_debug::device::text() + "\n";
            out.write(hdr.data(), static_cast<std::streamsize>(hdr.size()));
            g_bytesWritten += hdr.size();

            for (;;)
            {
                std::deque<std::string> batch;
                {
                    std::unique_lock<std::mutex> lock(g_logMutex);
                    g_logCv.wait(lock, [] { return g_stopping.load() || !g_writeQueue.empty(); });
                    batch.swap(g_writeQueue);
                    if (g_stopping.load() && batch.empty())
                        break;
                }
                for (const std::string &line : batch)
                {
                    if (g_bytesWritten + line.size() + 1 > kMaxLogBytes)
                    {
                        if (g_bytesWritten < kMaxLogBytes)
                        {
                            const char *cap = "[diag] log reached 8 MB cap; tail kept in memory\n";
                            out.write(cap, static_cast<std::streamsize>(std::strlen(cap)));
                            g_bytesWritten = kMaxLogBytes;
                        }
                        continue;
                    }
                    out.write(line.data(), static_cast<std::streamsize>(line.size()));
                    out.put('\n');
                    g_bytesWritten += line.size() + 1;
                }
                out.flush();
            }
        }

        void writeFreezeBundle(uint64_t stuckGameFrames, uint64_t stuckPresentedFrames, int seconds)
        {
            const fs::path crashDir = g_root / "crashes" / ("freeze-" + nowStamp());
            std::error_code ec;
            fs::create_directories(crashDir, ec);
            const auto rules = vcs_debug::rulesFromEnvironment();

            std::ostringstream oss;
            oss << "Freeze detected (" << seconds << " s with no GameThread/present progress)\n"
                << "gameProgress=" << stuckGameFrames << " presentedFrames=" << stuckPresentedFrames << "\n"
                << vcs_debug::device::text() << "\n"
                << "Plugin health:\n"
                << health::table() << "\n"
                << "Recent log tail:\n";
            for (const std::string &l : tailLines(100))
                oss << "  " << l << "\n";

            const std::string scrubbed = vcs_debug::scrub(oss.str(), rules);
            {
                std::ofstream out(crashDir / "freeze.txt", std::ios::binary | std::ios::trunc);
                out.write(scrubbed.data(), static_cast<std::streamsize>(scrubbed.size()));
            }
            vcs_debug::device::writeJson((crashDir / "device.json").string());
            std::fprintf(stderr, "[diag] freeze watchdog wrote %s\n", crashDir.string().c_str());
        }

        bool guestPaused() noexcept
        {
            const uint8_t *ram = vcs::memory::guestRam();
            if (!ram)
                return false;
            // CTimer::m_UserPause = 0x004CD2ACu, CTimer::m_CodePause = 0x004CD11Cu (game-internals.md 118, game_info.cpp:34).
            return vcs_guest::rd32(ram, 0x004CD2ACu) != 0u || vcs_guest::rd32(ram, 0x004CD11Cu) != 0u;
        }

        void watchdogMain()
        {
            const int freezeSec = vcs_env::intClamped("VCS_FREEZE_S", 8, 0, 300);
            if (freezeSec <= 0)
                return;
            uint64_t lastGame = g_gameProgress.load(std::memory_order_relaxed);
            auto lastTick = std::chrono::steady_clock::now();
            double stalledSec = 0.0;
            bool reportedThisStall = false;

            while (!g_stopping.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                if (g_stopping.load(std::memory_order_acquire))
                    break;
                const auto now = std::chrono::steady_clock::now();
                const double dtSec = std::chrono::duration<double>(now - lastTick).count();
                lastTick = now;

                const uint64_t curGame = g_gameProgress.load(std::memory_order_relaxed);
                const uint64_t curPres = vcs::bugshot::presentedFrames();
                const bool paused = vcs::input::backgroundPaused() || guestPaused();
                // Monitor real GameThread progress independently of UI presents (UI keeps ticking during a GameThread deadlock).
                const bool stalled = evaluateFreezeStep(curGame, lastGame, paused, dtSec, stalledSec, double(freezeSec));
                if (!stalled)
                {
                    if (stalledSec == 0.0)
                    {
                        g_gameStalled.store(false, std::memory_order_release);
                        reportedThisStall = false;
                    }
                    continue;
                }
                if (!reportedThisStall)
                {
                    reportedThisStall = true;
                    g_gameStalled.store(true, std::memory_order_release);
                    writeFreezeBundle(curGame, curPres, static_cast<int>(stalledSec));
                }
            }
        }
    } // namespace

    bool evaluateFreezeStep(uint64_t curGame, uint64_t &lastGame, bool intentionallyPaused, double dtSec,
                            double &stalledSec, double limitSec) noexcept
    {
        if (curGame == 0u || intentionallyPaused)
        {
            lastGame = curGame;
            stalledSec = 0.0;
            return false;
        }
        if (curGame != lastGame)
        {
            lastGame = curGame;
            stalledSec = 0.0;
            return false;
        }
        if (dtSec > 0.0)
            stalledSec += dtSec;
        return limitSec > 0.0 && stalledSec >= limitSec;
    }

    void applySafeMode(const fs::path &reportsRootDir)
    {
        g_root = reportsRootDir;
        g_sentinel = reportsRootDir / "logs" / ".running";
        std::error_code ec;
        const bool envSafe = vcs_env::flag("VCS_SAFE", false);
        const bool crashDetected = !ps2control::hiddenMode() && vcs_env::defaultOn("VCS_CRASH_SAFEMODE") &&
                                   fs::exists(g_sentinel, ec);
        if (!envSafe && !crashDetected)
            return;

        g_safeMode.store(true, std::memory_order_release);
        // Turn optional mod/script plugins off for this safe session.
        setEnvSafe("VCS_MODS", "0");
        setEnvSafe("VCS_LUA", "0");
        setEnvSafe("VCS_MODDRAW", "0");
        setEnvSafe("VCS_SFXMOD", "0");
        setEnvSafe("VCS_TEXTMOD", "0");
        std::fprintf(stderr, "[diag] SAFE MODE active (%s) - optional plugins disabled for this run\n",
                     envSafe ? "VCS_SAFE=1" : "previous run did not exit cleanly");
    }

    bool safeMode() { return g_safeMode.load(std::memory_order_acquire); }

    void startRunLog(const fs::path &reportsRootDir)
    {
        g_root = reportsRootDir;
        g_sentinel = reportsRootDir / "logs" / ".running";
        if (!vcs_env::defaultOn("VCS_RUNLOG"))
            return;
        std::error_code ec;
        const fs::path logsDir = g_root / "logs";
        fs::create_directories(logsDir, ec);
        if (!ps2control::hiddenMode())
        {
            std::ofstream s(g_sentinel, std::ios::trunc);
            s << nowStamp() << "\n";
        }

        // Prune old run logs keeping newest kMaxLogsKept - 1.
        std::vector<fs::path> existing;
        for (const auto &e : fs::directory_iterator(logsDir, ec))
            if (e.is_regular_file(ec) && e.path().extension() == ".log")
                existing.push_back(e.path());
        std::sort(existing.begin(), existing.end(), std::greater<fs::path>());
        for (size_t i = kMaxLogsKept - 1; i < existing.size(); ++i)
            fs::remove(existing[i], ec);

        g_logFile = logsDir / ("game-" + nowStamp() + ".log");
        g_stopping.store(false, std::memory_order_release);
        g_logStarted = true;
        g_logThread = std::thread(logWriterMain);
    }

    void logLine(const std::string &line)
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (line == g_lastLine)
        {
            ++g_repeatCount;
            return;
        }
        if (g_repeatCount > 0)
        {
            const std::string note = "[diag] previous line repeated " + std::to_string(g_repeatCount) + " time(s)";
            pushTailLocked(note);
            if (g_logStarted && g_writeQueue.size() < 4096u)
                g_writeQueue.push_back(note);
            g_repeatCount = 0;
        }
        g_lastLine = line;
        pushTailLocked(line);
        if (g_logStarted && g_writeQueue.size() < 4096u)
        {
            g_writeQueue.push_back(line);
            g_logCv.notify_one();
        }
    }

    std::vector<std::string> tailLines(size_t maxLines)
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        const size_t n = std::min(maxLines, g_tailRing.size());
        return std::vector<std::string>(g_tailRing.end() - static_cast<ptrdiff_t>(n), g_tailRing.end());
    }

    void ready(PS2Runtime &)
    {
        if (!ps2control::hiddenMode() && vcs_env::intClamped("VCS_FREEZE_S", 8, 0, 300) > 0)
            g_watchdogThread = std::thread(watchdogMain);

        ps2control::addCommand("report", [](const std::string &args, ps2control::Reply reply) {
            if (args == "health")
                return reply("ok\n" + health::table());
            if (args == "tail")
            {
                std::string out = "ok";
                for (const std::string &l : tailLines(32))
                    out += "\n" + l;
                return reply(out);
            }
            char buf[192];
            std::snprintf(buf, sizeof(buf), "ok safe=%d stalled=%d game_frames=%llu presented=%llu",
                          safeMode() ? 1 : 0, gameStalled() ? 1 : 0,
                          static_cast<unsigned long long>(g_gameProgress.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(vcs::bugshot::presentedFrames()));
            reply(buf);
        });
    }

    void notifyGameProgress() noexcept { g_gameProgress.fetch_add(1u, std::memory_order_relaxed); }

    void frame()
    {
        std::vector<std::function<void()>> toRun;
        {
            std::lock_guard<std::mutex> lock(g_healthMutex);
            for (HealthRow &r : g_healthRows)
            {
                if (r.pendingDisable && r.enabled)
                {
                    r.pendingDisable = false;
                    r.enabled = false;
                    if (r.off)
                        toRun.push_back(r.off);
                    std::fprintf(stderr, "[diag] plugin '%s' auto-disabled after %llu errors (VCS_HEALTH_LIMIT)\n",
                                 r.name.c_str(), static_cast<unsigned long long>(r.errors));
                }
            }
        }
        for (const auto &fn : toRun)
            fn();
    }

    void shutdown()
    {
        g_stopping.store(true, std::memory_order_release);
        g_logCv.notify_all();
        if (g_watchdogThread.joinable())
            g_watchdogThread.join();
        if (g_logThread.joinable())
            g_logThread.join();
        g_logStarted = false;
        std::error_code ec;
        if (!g_sentinel.empty())
            fs::remove(g_sentinel, ec);
    }

    bool gameStalled() noexcept { return g_gameStalled.load(std::memory_order_acquire); }
    fs::path reportsRoot() { return g_root; }

    namespace health
    {
        namespace
        {
            HealthRow &findOrAddLocked(const char *name)
            {
                for (HealthRow &r : g_healthRows)
                    if (r.name == name)
                        return r;
                g_healthRows.push_back(HealthRow{name ? name : "unknown", "", true});
                return g_healthRows.back();
            }
        } // namespace

        void add(const char *name, const char *description, bool enabled, std::function<void()> off)
        {
            std::lock_guard<std::mutex> lock(g_healthMutex);
            HealthRow &r = findOrAddLocked(name);
            r.desc = description ? description : "";
            r.enabled = enabled;
            r.off = std::move(off);
        }

        void setEnabled(const char *name, bool enabled)
        {
            std::lock_guard<std::mutex> lock(g_healthMutex);
            findOrAddLocked(name).enabled = enabled;
        }

        void error(const char *name, const std::string &message)
        {
            const int limit = vcs_env::intClamped("VCS_HEALTH_LIMIT", 5, 0, 1000);
            std::lock_guard<std::mutex> lock(g_healthMutex);
            HealthRow &r = findOrAddLocked(name);
            ++r.errors;
            r.lastMessage = message;
            if (limit > 0 && r.enabled && r.errors >= static_cast<uint64_t>(limit))
                r.pendingDisable = true;
        }

        void refusal(const char *name, const std::string &message)
        {
            std::lock_guard<std::mutex> lock(g_healthMutex);
            HealthRow &r = findOrAddLocked(name);
            ++r.refusals;
            r.lastMessage = message;
        }

        void note(const char *name, const std::string &message)
        {
            std::lock_guard<std::mutex> lock(g_healthMutex);
            HealthRow &r = findOrAddLocked(name);
            ++r.notes;
            r.lastMessage = message;
        }

        std::string table()
        {
            std::lock_guard<std::mutex> lock(g_healthMutex);
            if (g_healthRows.empty())
                return "(no plugins registered)\n";
            std::ostringstream oss;
            for (const HealthRow &r : g_healthRows)
            {
                oss << r.name << " [" << (r.enabled ? "on" : "off") << "] err=" << r.errors
                    << " ref=" << r.refusals << " note=" << r.notes;
                if (!r.lastMessage.empty())
                    oss << " : " << r.lastMessage;
                oss << "\n";
            }
            return oss.str();
        }

        void resetForTests()
        {
            std::lock_guard<std::mutex> lock(g_healthMutex);
            g_healthRows.clear();
        }
    } // namespace health
} // namespace vcs::diag
