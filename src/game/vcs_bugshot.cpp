// [vcs][sa] F9 Bugshot capture implementation (Master Plan Task 6.1).
#include "game/vcs_bugshot.h"

#include "debug/bundle.h"
#include "debug/device_info.h"
#include "debug/scrub.h"
#include "game/vcs_diag.h"
#include "game/vcs_trainer.h"
#include "platform/platform.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace vcs::bugshot
{
    namespace
    {
        constexpr size_t kTimelineCap = 64u;
        struct FrameTick
        {
            uint64_t index = 0;
            int64_t ms = 0;
        };

        std::atomic<unsigned long long> g_presented{0};
        std::mutex g_timelineMutex;
        std::array<FrameTick, kTimelineCap> g_timeline{};
        size_t g_timelineCursor = 0;
        fs::path g_capturesDir;
        std::atomic<bool> g_busy{false};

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

        std::string timelineText()
        {
            std::lock_guard<std::mutex> lock(g_timelineMutex);
            std::ostringstream oss;
            oss << "frame_index,steady_ms\n";
            for (size_t i = 0; i < kTimelineCap; ++i)
            {
                const FrameTick &t = g_timeline[(g_timelineCursor + i) % kTimelineCap];
                if (t.index != 0)
                    oss << t.index << "," << t.ms << "\n";
            }
            return oss.str();
        }
    } // namespace

    unsigned long long presentedFrames() noexcept { return g_presented.load(std::memory_order_relaxed); }

    fs::path capturesFolder()
    {
        if (const char *env = std::getenv("VCS_BUGSHOT_DIR"); env && *env)
        {
            const std::string s(env);
            return fs::path(std::u8string_view(reinterpret_cast<const char8_t *>(s.data()), s.size()));
        }
        return g_capturesDir.empty() ? fs::path("captures") : g_capturesDir;
    }

    std::string stateText(const std::string &reason)
    {
        const auto rules = vcs_debug::rulesFromEnvironment();
        std::ostringstream oss;
        oss << "=== VCS Bugshot State ===\n"
            << "Reason: " << reason << "\n"
            << "Presented frames: " << presentedFrames() << "\n"
            << "Safe mode: " << (vcs::diag::safeMode() ? "yes" : "no") << "\n"
            << vcs_debug::device::text() << "\n"
            << "--- Plugin Health ---\n"
            << vcs::diag::health::table() << "\n"
            << "--- Recent Log Tail ---\n";
        for (const std::string &l : vcs::diag::tailLines(80))
            oss << l << "\n";
        return vcs_debug::scrub(oss.str(), rules);
    }

    bool captureInto(const fs::path &dir, const std::string &reason, std::string &outError)
    {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec)
        {
            outError = "cannot create capture folder: " + ec.message();
            return false;
        }
        {
            std::ofstream out(dir / "state.txt", std::ios::binary | std::ios::trunc);
            if (!out)
            {
                outError = "cannot write state.txt";
                return false;
            }
            const std::string st = stateText(reason);
            out.write(st.data(), static_cast<std::streamsize>(st.size()));
        }
        {
            std::ofstream out(dir / "frames.txt", std::ios::binary | std::ios::trunc);
            const std::string tl = timelineText();
            out.write(tl.data(), static_cast<std::streamsize>(tl.size()));
        }
        vcs_debug::device::writeJson((dir / "device.json").string());
        return true;
    }

    void install(const fs::path &dataDir)
    {
        g_capturesDir = dataDir / "captures";
        ps2control::addCommand("bugshot", [](const std::string &args, ps2control::Reply reply) {
            if (!vcs_env::defaultOn("VCS_BUGSHOT"))
                return reply("error disabled (VCS_BUGSHOT=0)");
            if (args == "status")
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "ok enabled=1 presented=%llu dir=%s",
                              presentedFrames(), capturesFolder().string().c_str());
                return reply(buf);
            }
            const fs::path dir = capturesFolder() / nowStamp();
            std::string err;
            if (!captureInto(dir, args.empty() ? "control-command" : args, err))
                return reply("error " + err);
            reply("ok " + dir.string());
        });
    }

    void frame()
    {
        const uint64_t idx = g_presented.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        {
            std::lock_guard<std::mutex> lock(g_timelineMutex);
            g_timeline[g_timelineCursor] = {idx, nowMs};
            g_timelineCursor = (g_timelineCursor + 1u) % kTimelineCap;
        }
        vcs_debug::device::captureDisplay();

        if (!vcs_env::defaultOn("VCS_BUGSHOT") || g_busy.load(std::memory_order_relaxed))
            return;
        if (platform::keyPressed(platform::KEY_F9) || ps2control::keyPressed(platform::KEY_F9))
        {
            g_busy.store(true, std::memory_order_release);
            const fs::path dir = capturesFolder() / nowStamp();
            std::string err;
            if (captureInto(dir, "F9 hotkey", err))
            {
                const fs::path shotPath = dir / "frame_000.png";
                ps2control::requestScreenshot(shotPath.string(), [dir](const std::string &) {
                    std::string zipErr;
                    vcs_debug::Options opt;
                    opt.rules = vcs_debug::rulesFromEnvironment();
                    vcs_debug::makeBundle((dir.string() + ".zip"), vcs_debug::itemsFromFolder(dir.string()), opt);
                    g_busy.store(false, std::memory_order_release);
                    vcs::trainer::notifyScreenshot("Bugshot saved: " + dir.filename().string() + ".zip");
                });
            }
            else
            {
                g_busy.store(false, std::memory_order_release);
                vcs::trainer::notifyScreenshot("Bugshot failed: " + err);
            }
        }
    }
} // namespace vcs::bugshot
