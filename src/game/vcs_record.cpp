// [vcs][sa] Native gameplay MP4 recording (see game/vcs_record.h).
#include "game/vcs_record.h"

#include "game/vcs_record_encoder.h"
#include "game/vcs_toolkeys.h"
#include "imgui.h"
#include "platform/platform.h"
#include "render/presenter.h"
#include "rhi/rhi.h"
#include "runtime/ps2_audio_out.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_host_std.h"
#include "settings/settings.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace vcs::record
{
    namespace
    {
        std::string fmt(const char *pattern, ...)
        {
            char buf[1024];
            va_list ap;
            va_start(ap, pattern);
            std::vsnprintf(buf, sizeof(buf), pattern, ap);
            va_end(ap);
            return buf;
        }

        fs::path pathFromUtf8(const std::string &s)
        {
            return fs::path(reinterpret_cast<const char8_t *>(s.c_str()));
        }

        std::string utf8FromPath(const fs::path &p)
        {
            const std::u8string u = p.u8string();
            return std::string(reinterpret_cast<const char *>(u.data()), u.size());
        }

        int64_t nowNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow().time_since_epoch()).count();
        }

        std::string stamp()
        {
            const std::time_t t = std::time(nullptr);
            std::tm local{};
#if defined(_WIN32)
            localtime_s(&local, &t);
#else
            localtime_r(&t, &local);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &local);
            return buf;
        }

        std::string clockText(double seconds)
        {
            const int s = static_cast<int>(std::max(0.0, seconds));
            return s >= 3600 ? fmt("%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60) : fmt("%02d:%02d", s / 60, s % 60);
        }

        // ---- Lock-free SPSC 48 kHz stereo audio ring (audio callback -> worker thread) ----------------------------
        constexpr uint64_t kRingFrames = 1u << 18; // ~5.46 s at 48 kHz
        int16_t g_ring[kRingFrames * 2];
        std::atomic<uint64_t> g_written{0};
        std::atomic<uint64_t> g_anchorFrame{0};
        std::atomic<int64_t> g_anchorNs{0};
        std::atomic<uint64_t> g_readPos{0};
        std::atomic<uint64_t> g_audioDropped{0};
        std::atomic<const void *> g_reader{nullptr};
        std::atomic<bool> g_syncTest{false};
        std::atomic<int64_t> g_syncT0Ns{0};

        void tap(const int16_t *stereo, uint32_t frames)
        {
            const int64_t now = nowNs();
            const uint64_t w = g_written.load(std::memory_order_relaxed);
            if (w + frames - g_readPos.load(std::memory_order_acquire) > kRingFrames)
            {
                g_audioDropped.fetch_add(frames, std::memory_order_relaxed);
                return;
            }
            for (uint32_t i = 0; i < frames; ++i)
            {
                const size_t at = static_cast<size_t>((w + i) % kRingFrames) * 2u;
                g_ring[at] = stereo[i * 2u];
                g_ring[at + 1u] = stereo[i * 2u + 1u];
            }
            if (g_syncTest.load(std::memory_order_relaxed))
            {
                const int64_t t0 = g_syncT0Ns.load(std::memory_order_relaxed);
                for (uint32_t i = 0; i < frames; ++i)
                {
                    const int64_t t = now - static_cast<int64_t>(frames - i) * 1000000000ll / kAudioRate - t0;
                    if (t < 0 || t % 2000000000ll >= 100000000ll)
                        continue;
                    const int16_t v = static_cast<int16_t>(12000.0 * std::sin(2.0 * 3.14159265358979 * 1000.0 * t / 1e9));
                    const size_t at = static_cast<size_t>((w + i) % kRingFrames) * 2u;
                    g_ring[at] = g_ring[at + 1u] = v;
                }
            }
            g_anchorNs.store(now, std::memory_order_relaxed);
            g_anchorFrame.store(w + frames, std::memory_order_relaxed);
            g_written.store(w + frames, std::memory_order_release);
        }

        struct Grabbed
        {
            std::shared_ptr<rhi::Readback> readback;
            int64_t frame = 0;
        };

        struct Session
        {
            EncoderConfig config;
            Clock::time_point t0;
            int part = 1;
            std::string base;
            std::mutex mutex;
            std::condition_variable wake;
            std::deque<Grabbed> queue;
            std::vector<ps2control::Reply> stopReplies;
            std::atomic<bool> stopping{false}, finished{false}, failed{false}, started{false};
            std::atomic<uint64_t> frames{0}, dropped{0}, bytes{0};
            std::atomic<int> diskState{0}; // 0 ok, 1 low warning, 2 below stop floor
            std::string error;
            std::string encoderName;
            int64_t lastFrame = -1;
            double grabUsSum = 0.0;
            uint64_t grabN = 0;
            std::thread worker;
        };

        bool g_enabled = true; // VCS_RECORD=0 disables
        int g_fps = 30, g_size = 1080, g_quality = 1, g_maxMinutes = 0;
        bool g_indicator = true;
        fs::path g_dataDir;
        std::string g_ffmpeg;
        bool g_ffmpegLooked = false;

        std::shared_ptr<Session> g_session;
        std::vector<std::shared_ptr<Session>> g_closing;
        Clock::time_point g_clipStart{};
        std::mutex g_toastMutex;
        std::vector<std::string> g_toasts;
        std::string g_note;
        Clock::time_point g_noteUntil{};
        bool g_warnedDisk = false;
        std::atomic<int64_t> g_warnMb{5 * 1024}, g_stopMb{2 * 1024};
        int g_splitSeconds = 0;
        bool g_indicatorInCaptures = false;
        std::string g_lastFile;

        struct PendingCmd
        {
            std::string cmd;
            ps2control::Reply reply;
        };
        std::mutex g_cmdMutex;
        std::deque<PendingCmd> g_cmds;

        void postToast(const std::string &text)
        {
            std::lock_guard<std::mutex> lock(g_toastMutex);
            g_toasts.push_back(text);
        }

        void note(const std::string &text, double seconds = 5.0)
        {
            g_note = text;
            g_noteUntil = ps2x::hostNow() + std::chrono::milliseconds(static_cast<int>(seconds * 1000.0));
        }

        const std::string &ffmpegPath()
        {
            if (!g_ffmpegLooked)
            {
                g_ffmpeg = findFfmpeg();
                g_ffmpegLooked = true;
            }
            return g_ffmpeg;
        }

        fs::path recordingsDir()
        {
            if (const char *e = vcs_env::nonEmpty("VCS_RECORD_DIR"))
                return pathFromUtf8(e);
            const std::string ini = settings::state("record.dir");
            if (!ini.empty())
                return pathFromUtf8(ini);
            return (g_dataDir.empty() ? fs::current_path() : g_dataDir) / "recordings";
        }

        double freeGb(fs::path dir)
        {
            std::error_code ec;
            while (!dir.empty() && !fs::exists(dir, ec) && dir.has_parent_path() && dir.parent_path() != dir)
                dir = dir.parent_path();
            const fs::space_info s = fs::space(dir, ec);
            return ec ? -1.0 : static_cast<double>(s.available) / (1024.0 * 1024.0 * 1024.0);
        }

        void recordingSize(int &w, int &h)
        {
            int ww = 0, wh = 0;
            platform::windowSize(ww, wh);
            if (ww <= 0 || wh <= 0)
                ww = 1280, wh = 720;
            h = g_size > 0 ? std::min(wh, g_size) : wh;
            w = static_cast<int>(std::lround(static_cast<double>(ww) * h / wh));
            w = std::max(16, w & ~1);
            h = std::max(16, h & ~1);
        }

        void pumpAudio(Session &s, Encoder &enc, int64_t &audioPos, int64_t t0Ns, bool final, int64_t endPos)
        {
            constexpr int64_t kTolerance = kAudioRate * 60 / 1000; // 60 ms
            std::vector<int16_t> silence;
            auto emitSilence = [&](int64_t n) {
                while (n > 0)
                {
                    const uint32_t k = static_cast<uint32_t>(std::min<int64_t>(n, 4800));
                    silence.assign(static_cast<size_t>(k) * 2u, 0);
                    enc.audio(silence.data(), k, audioPos);
                    audioPos += k;
                    n -= k;
                }
            };
            const bool reading = g_reader.load(std::memory_order_acquire) == &s;
            const uint64_t w = reading ? g_written.load(std::memory_order_acquire) : 0;
            uint64_t r = reading ? g_readPos.load(std::memory_order_relaxed) : 0;
            const int64_t anchorNs = g_anchorNs.load(std::memory_order_relaxed);
            const uint64_t anchorFrame = g_anchorFrame.load(std::memory_order_relaxed);
            if (w > r)
            {
                const double wallPos = (anchorNs - t0Ns) * 1e-9 * kAudioRate - static_cast<double>(anchorFrame - r);
                const int64_t drift = static_cast<int64_t>(std::llround(wallPos)) - audioPos;
                if (drift > kTolerance)
                    emitSilence(drift);
                else if (drift < -kTolerance)
                    r += static_cast<uint64_t>(std::min<int64_t>(-drift, static_cast<int64_t>(w - r)));
                std::vector<int16_t> block;
                while (r < w)
                {
                    const uint32_t k = static_cast<uint32_t>(std::min<uint64_t>(w - r, 4800));
                    block.resize(static_cast<size_t>(k) * 2u);
                    for (uint32_t i = 0; i < k; ++i)
                    {
                        const size_t at = static_cast<size_t>((r + i) % kRingFrames) * 2u;
                        block[i * 2u] = g_ring[at];
                        block[i * 2u + 1u] = g_ring[at + 1u];
                    }
                    if (audioPos >= 0)
                        enc.audio(block.data(), k, audioPos);
                    audioPos += k;
                    r += k;
                }
                g_readPos.store(r, std::memory_order_release);
            }
            else
            {
                const int64_t now = nowNs();
                const bool quiet = anchorNs == 0 || now - anchorNs > 300000000ll;
                const int64_t target = static_cast<int64_t>((now - t0Ns) * 1e-9 * kAudioRate) - kAudioRate / 4;
                if (quiet && reading && audioPos < target)
                    emitSilence(target - audioPos);
            }
            if (final && audioPos < endPos)
                emitSilence(endPos - audioPos);
        }

        void workerMain(std::shared_ptr<Session> s)
        {
            std::unique_ptr<Encoder> enc = makeFfmpegEncoder();
            std::string error;
            if (!enc || !enc->start(s->config, error))
            {
                s->error = enc ? error : "no encoder in this build";
                std::fprintf(stderr, "[record] cannot start %s: %s\n", s->config.path.c_str(), s->error.c_str());
                s->failed.store(true);
                s->finished.store(true);
                std::vector<ps2control::Reply> replies;
                {
                    std::lock_guard<std::mutex> lock(s->mutex);
                    replies.swap(s->stopReplies);
                }
                for (auto &r : replies)
                    r("error " + s->error);
                return;
            }
            s->started.store(true);
            const int64_t t0Ns = std::chrono::duration_cast<std::chrono::nanoseconds>(s->t0.time_since_epoch()).count();
            int64_t audioPos = 0;
            auto lastStat = ps2x::hostNow() - std::chrono::seconds(5);
            const fs::path file = pathFromUtf8(s->config.path);
            const fs::path dir = file.parent_path();

            int64_t lastVideo = -1;
            Clock::time_point stopDeadline{};
            for (;;)
            {
                Grabbed g;
                bool have = false, stopping = false;
                {
                    std::unique_lock<std::mutex> lock(s->mutex);
                    ps2x::waitFor(s->wake, lock, std::chrono::milliseconds(8), [&] {
                        return s->stopping.load() || (!s->queue.empty() && s->queue.front().readback->done());
                    });
                    stopping = s->stopping.load();
                    if (stopping && stopDeadline == Clock::time_point{})
                        stopDeadline = ps2x::hostNow() + std::chrono::milliseconds(500);
                    if (!s->queue.empty() && (s->queue.front().readback->done() || stopping))
                    {
                        g = std::move(s->queue.front());
                        s->queue.pop_front();
                        have = true;
                    }
                }
                if (have)
                {
                    while (!g.readback->done() && stopping && ps2x::hostNow() < stopDeadline)
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    if (g.readback->done() && !g.readback->failed() &&
                        enc->video(g.readback->data(), g.readback->rowPitch(), g.frame))
                    {
                        s->frames.fetch_add(1, std::memory_order_relaxed);
                        lastVideo = std::max(lastVideo, g.frame);
                    }
                    else
                    {
                        s->dropped.fetch_add(1, std::memory_order_relaxed);
                    }
                    g.readback.reset();
                }
                pumpAudio(*s, *enc, audioPos, t0Ns, false, 0);
                if (ps2x::hostNow() - lastStat > std::chrono::seconds(1))
                {
                    lastStat = ps2x::hostNow();
                    std::error_code ec;
                    uint64_t bytes = fs::file_size(file, ec);
                    if (ec)
                    {
                        bytes = 0;
                        for (const char *suffix : {".video.mp4", ".audio.wav"})
                        {
                            const uint64_t b = fs::file_size(dir / (utf8FromPath(file.stem()) + suffix), ec);
                            bytes += ec ? 0 : b;
                        }
                    }
                    s->bytes.store(bytes, std::memory_order_relaxed);
                    const double gb = freeGb(dir);
                    const double warnGb = g_warnMb.load() / 1024.0;
                    const double stopGb = g_stopMb.load() / 1024.0;
                    s->diskState.store(gb < 0.0 ? 0 : gb < stopGb ? 2 : gb < warnGb ? 1 : 0, std::memory_order_relaxed);
                }
                if (stopping && !have)
                {
                    bool empty = false;
                    {
                        std::lock_guard<std::mutex> lock(s->mutex);
                        empty = s->queue.empty();
                    }
                    if (empty)
                        break;
                }
            }
            const int64_t endPos = lastVideo < 0 ? 0 : (lastVideo + 1) * kAudioRate / s->config.fps;
            pumpAudio(*s, *enc, audioPos, t0Ns, true, endPos);
            const bool ok = enc->finish(lastVideo + 1, error);
            enc.reset();
            std::error_code ec;
            const uint64_t bytes = fs::file_size(file, ec);
            if (!ec)
                s->bytes.store(bytes);
            const double seconds = (lastVideo + 1) / static_cast<double>(s->config.fps);
            std::string answer;
            if (ok)
            {
                answer = fmt("ok %s seconds=%.2f frames=%llu dropped=%llu mb=%.1f audio_dropped=%llu",
                             s->config.path.c_str(), seconds, static_cast<unsigned long long>(s->frames.load()),
                             static_cast<unsigned long long>(s->dropped.load()), s->bytes.load() / 1048576.0,
                             static_cast<unsigned long long>(g_audioDropped.load()));
                std::fprintf(stderr, "[record] finished %s: %.1f s, %llu frames (%llu dropped), %.1f MB\n",
                             s->config.path.c_str(), seconds, static_cast<unsigned long long>(s->frames.load()),
                             static_cast<unsigned long long>(s->dropped.load()), s->bytes.load() / 1048576.0);
                postToast("Recording saved: " + utf8FromPath(file.filename()));
            }
            else
            {
                s->error = error;
                s->failed.store(true);
                answer = "error " + error;
                std::fprintf(stderr, "[record] %s: %s\n", s->config.path.c_str(), error.c_str());
                postToast("Recording failed: " + error);
            }
            std::vector<ps2control::Reply> replies;
            {
                std::lock_guard<std::mutex> lock(s->mutex);
                replies.swap(s->stopReplies);
            }
            for (auto &r : replies)
                r(answer);
            s->finished.store(true);
        }

        void stop(ps2control::Reply reply, const char *why);

        bool start(std::string &message, int part = 1, const std::string &base = {})
        {
            if (!g_enabled)
            {
                message = "recording disabled (VCS_RECORD=0)";
                return false;
            }
            if (g_session)
            {
                message = "already recording " + g_session->config.path;
                return false;
            }
            if (ffmpegPath().empty())
            {
                message = "no ffmpeg found: install ffmpeg or set VCS_RECORD_FFMPEG";
                return false;
            }
            const fs::path dir = recordingsDir();
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (ec || !fs::is_directory(dir, ec))
            {
                message = "cannot make the folder " + utf8FromPath(dir);
                return false;
            }
            const double gb = freeGb(dir);
            const double stopGb = g_stopMb.load() / 1024.0;
            if (gb >= 0.0 && gb < stopGb)
            {
                message = fmt("only %.1f GB free in %s: not recording", gb, utf8FromPath(dir).c_str());
                return false;
            }
            auto s = std::make_shared<Session>();
            s->part = part;
            s->base = base.empty() ? utf8FromPath(dir / ("vcs_" + stamp())) : base;
            std::string path = s->base + (part > 1 ? fmt("_part%d", part) : std::string()) + ".mp4";
            for (int n = 2; fs::exists(pathFromUtf8(path), ec); ++n)
                path = s->base + fmt("_%d", n) + (part > 1 ? fmt("_part%d", part) : std::string()) + ".mp4";
            s->config.path = path;
            recordingSize(s->config.width, s->config.height);
            s->config.fps = g_fps;
            const double bitsPerPixel = g_quality == 0 ? 0.08 : g_quality == 2 ? 0.30 : 0.15;
            s->config.videoKbps = std::clamp(
                static_cast<int>(s->config.width * s->config.height * g_fps * bitsPerPixel / 1000.0), 1500, 80000);
            s->config.ffmpeg = ffmpegPath();
            s->encoderName = "ffmpeg (libx264 / AAC)";
            s->t0 = ps2x::hostNow();
            g_readPos.store(g_written.load());
            g_audioDropped.store(0);
            g_syncT0Ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(s->t0.time_since_epoch()).count());
            g_reader.store(s.get(), std::memory_order_release);
            ps2AudioSetTap(&tap);
            s->worker = std::thread(workerMain, s);
            g_session = s;
            if (part == 1)
                g_clipStart = s->t0;
            g_warnedDisk = false;
            g_lastFile = path;
            message = path;
            std::fprintf(stderr, "[record] recording %dx%d at %d fps (%d kbit/s, %s) to %s\n", s->config.width,
                         s->config.height, s->config.fps, s->config.videoKbps, s->encoderName.c_str(), path.c_str());
            note("Recording to " + utf8FromPath(pathFromUtf8(path).filename()), 5.0);
            return true;
        }

        void stop(ps2control::Reply reply, const char *why)
        {
            if (!g_session)
            {
                if (reply)
                    reply("error not recording");
                return;
            }
            std::shared_ptr<Session> s = std::move(g_session);
            ps2AudioSetTap(nullptr);
            g_reader.store(nullptr, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(s->mutex);
                if (reply)
                    s->stopReplies.push_back(std::move(reply));
                s->stopping.store(true);
            }
            s->wake.notify_all();
            std::fprintf(stderr, "[record] stopping (%s): %s\n", why, s->config.path.c_str());
            g_closing.push_back(std::move(s));
        }

        void toggle()
        {
            if (g_session)
            {
                stop(nullptr, "key");
                return;
            }
            std::string msg;
            if (!start(msg))
                note("Recording: " + msg);
        }

        void frameHook(const present::Picture &picture, int srcWidth, int srcHeight, float aspect, float frameAspect)
        {
            Session *s = g_session.get();
            if (!s)
                return;
            const auto now = ps2x::hostNow();
            const double x = std::chrono::duration<double>(now - s->t0).count() * s->config.fps;
            int64_t n = static_cast<int64_t>(std::llround(x));
            if (n <= s->lastFrame)
            {
                if (x > s->lastFrame + 0.5)
                    n = s->lastFrame + 1;
                else
                    return;
            }
            {
                std::lock_guard<std::mutex> lock(s->mutex);
                if (s->queue.size() >= (s->started.load(std::memory_order_relaxed) ? 8u : 16u))
                {
                    s->dropped.fetch_add(1, std::memory_order_relaxed);
                    s->lastFrame = n;
                    return;
                }
            }
            const auto t0 = ps2x::hostNow();
            std::shared_ptr<rhi::Readback> rb =
                present::grab(picture, srcWidth, srcHeight, aspect, s->config.width, s->config.height, frameAspect);
            s->grabUsSum += std::chrono::duration<double, std::micro>(ps2x::hostNow() - t0).count();
            ++s->grabN;
            s->lastFrame = n;
            if (!rb)
            {
                s->dropped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(s->mutex);
                s->queue.push_back({std::move(rb), n});
            }
            s->wake.notify_one();
        }

        std::string status()
        {
            const fs::path dir = recordingsDir();
            if (!g_session)
                return fmt("ok recording=0 dir=%s free_gb=%.1f ffmpeg=%s last=%s", utf8FromPath(dir).c_str(),
                           freeGb(dir), ffmpegPath().empty() ? "-" : ffmpegPath().c_str(),
                           g_lastFile.empty() ? "-" : g_lastFile.c_str());
            Session &s = *g_session;
            size_t queued = 0;
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                queued = s.queue.size();
            }
            return fmt("ok recording=1 file=%s size=%dx%d fps=%d kbps=%d seconds=%.1f frames=%llu dropped=%llu "
                       "queued=%zu mb=%.1f grab_us=%.0f audio_dropped=%llu dir=%s free_gb=%.1f",
                       s.config.path.c_str(), s.config.width, s.config.height, s.config.fps, s.config.videoKbps,
                       std::chrono::duration<double>(ps2x::hostNow() - s.t0).count(),
                       static_cast<unsigned long long>(s.frames.load()),
                       static_cast<unsigned long long>(s.dropped.load()), queued, s.bytes.load() / 1048576.0,
                       s.grabN ? s.grabUsSum / s.grabN : 0.0, static_cast<unsigned long long>(g_audioDropped.load()),
                       utf8FromPath(dir).c_str(), freeGb(dir));
        }

        void reapClosing()
        {
            for (auto it = g_closing.begin(); it != g_closing.end();)
            {
                if ((*it)->finished.load(std::memory_order_acquire))
                {
                    if ((*it)->worker.joinable())
                        (*it)->worker.join();
                    it = g_closing.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
    } // namespace

    void registerSettings()
    {
        using settings::Spec;
        using settings::Type;

        Spec s{};
        s.key = "controls.record_key";
        s.page = "Keyboard & mouse";
        s.section = "Menus";
        s.label = "Record video";
        s.help = "Starts and stops recording gameplay to an MP4 (H.264 + AAC via ffmpeg) in the recordings folder.";
        s.type = Type::Key;
        s.optional = true;
        s.group = "keys";
        s.defaultValue = platform::KEY_F12;
        settings::add(s);

        constexpr const char *kPage = "Game";
        constexpr const char *kSec = "Recording";

        s = {};
        s.key = "record.fps";
        s.page = kPage;
        s.section = kSec;
        s.label = "Video frame rate";
        s.help = "Frame rate of recorded MP4 videos.";
        s.type = Type::Choice;
        s.choices = {{"30 fps", 30}, {"60 fps", 60}};
        s.defaultValue = 30;
        s.onChange = [](int v) { g_fps = v == 60 ? 60 : 30; };
        settings::add(s);

        s = {};
        s.key = "record.size";
        s.page = kPage;
        s.section = kSec;
        s.label = "Video resolution";
        s.help = "Maximum vertical height of recorded MP4 videos (never upscaled past the window).";
        s.type = Type::Choice;
        s.choices = {{"720p", 720}, {"1080p", 1080}, {"Window size", 0}};
        s.defaultValue = 1080;
        s.onChange = [](int v) { g_size = v; };
        settings::add(s);

        s = {};
        s.key = "record.quality";
        s.page = kPage;
        s.section = kSec;
        s.label = "Video quality";
        s.help = "Bitrate target for recorded MP4 videos.";
        s.type = Type::Choice;
        s.choices = {{"Small files", 0}, {"Balanced", 1}, {"High", 2}};
        s.defaultValue = 1;
        s.onChange = [](int v) { g_quality = std::clamp(v, 0, 2); };
        settings::add(s);

        s = {};
        s.key = "record.max_minutes";
        s.page = kPage;
        s.section = kSec;
        s.label = "Split long recordings";
        s.help = "Automatically rolls over to a new _partN.mp4 file after this many minutes (0 = never).";
        s.type = Type::Choice;
        s.choices = {{"Off", 0}, {"15 minutes", 15}, {"30 minutes", 30}, {"60 minutes", 60}};
        s.defaultValue = 0;
        s.onChange = [](int v) { g_maxMinutes = std::max(0, v); };
        settings::add(s);

        s = {};
        s.key = "record.indicator";
        s.page = kPage;
        s.section = kSec;
        s.label = "Recording indicator";
        s.help = "Shows a small red dot, elapsed time and file size in the corner while recording (never included in the video).";
        s.type = Type::Toggle;
        s.defaultValue = 1;
        s.onChange = [](int v) { g_indicator = v != 0; };
        settings::add(s);

        s = {};
        s.key = "record.open_folder";
        s.page = kPage;
        s.section = kSec;
        s.label = "Recordings folder";
        s.help = "Opens the folder where recorded MP4 videos are saved.";
        s.type = Type::Action;
        s.button = "Open folder";
        s.onChange = [](int) {
            const fs::path dir = recordingsDir();
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (!ps2control::hiddenMode())
                platform::openFolder(utf8FromPath(dir));
        };
        settings::add(s);
    }

    void install(const std::filesystem::path &dataDir)
    {
        g_dataDir = dataDir;
        g_enabled = vcs_env::defaultOn("VCS_RECORD");
        if (const auto w = vcs_env::optInt("VCS_RECORD_WARN_FREE_MB"); w && *w >= 0)
            g_warnMb.store(*w);
        if (const auto st = vcs_env::optInt("VCS_RECORD_MIN_FREE_MB"); st && *st >= 0)
            g_stopMb.store(*st);
        if (const auto sp = vcs_env::optInt("VCS_RECORD_SPLIT_SECONDS"); sp && *sp > 0)
            g_splitSeconds = static_cast<int>(*sp);
        g_syncTest.store(vcs_env::nonZero("VCS_RECORD_SYNCTEST"));
        g_indicatorInCaptures = vcs_env::nonZero("VCS_RECORD_INDICATOR_IN_CAPTURES");

        present::setFrameHook(&frameHook);

        ps2control::addCommand("record", [](const std::string &args, ps2control::Reply reply) {
            std::lock_guard<std::mutex> lock(g_cmdMutex);
            g_cmds.push_back({args, std::move(reply)});
        });
    }

    void frame()
    {
        reapClosing();
        // Drain pending worker toasts.
        {
            std::lock_guard<std::mutex> lock(g_toastMutex);
            for (const std::string &t : g_toasts)
                note(t, 5.0);
            g_toasts.clear();
        }
        // Drain control-channel `record` commands on the main thread.
        for (;;)
        {
            PendingCmd c;
            {
                std::lock_guard<std::mutex> lock(g_cmdMutex);
                if (g_cmds.empty())
                    break;
                c = std::move(g_cmds.front());
                g_cmds.pop_front();
            }
            if (c.cmd == "start")
            {
                std::string msg;
                c.reply(start(msg) ? ("ok " + msg) : ("error " + msg));
            }
            else if (c.cmd == "stop")
            {
                stop(std::move(c.reply), "command");
            }
            else if (c.cmd.rfind("minfree ", 0) == 0)
            {
                long long w = 0, s = 0;
                if (std::sscanf(c.cmd.c_str() + 8, "%lld %lld", &w, &s) == 2 && w >= 0 && s >= 0)
                {
                    g_warnMb.store(w);
                    g_stopMb.store(s);
                    c.reply("ok");
                }
                else
                {
                    c.reply("error usage: record minfree <warnMB> <stopMB>");
                }
            }
            else
            {
                c.reply(status());
            }
        }

        if (vcs::toolkeys::pressed(vcs::toolkeys::Tool::Record))
            toggle();

        if (g_session)
        {
            if (g_session->failed.load(std::memory_order_acquire))
            {
                const std::string err = g_session->error;
                stop(nullptr, "failed");
                note("Recording failed: " + err);
            }
            else
            {
                const int ds = g_session->diskState.load(std::memory_order_relaxed);
                if (ds == 2)
                {
                    stop(nullptr, "low disk");
                    note("Recording stopped: low disk space");
                }
                else if (ds == 1 && !g_warnedDisk)
                {
                    g_warnedDisk = true;
                    note("Low disk space in recordings folder");
                }
                const int limitSec = g_splitSeconds > 0 ? g_splitSeconds : g_maxMinutes * 60;
                if (g_session && limitSec > 0 &&
                    std::chrono::duration<double>(ps2x::hostNow() - g_session->t0).count() >= limitSec)
                {
                    const int nextPart = g_session->part + 1;
                    const std::string base = g_session->base;
                    stop(nullptr, "split");
                    std::string msg;
                    start(msg, nextPart, base);
                }
            }
        }

        // Indicator & transient note window (excluded from captures unless VCS_RECORD_INDICATOR_IN_CAPTURES=1).
        const bool showInd = g_session && g_indicator;
        const bool showNote = !g_note.empty() && ps2x::hostNow() < g_noteUntil;
        if (!showInd && !showNote)
        {
            present::setCaptureHiddenList(nullptr);
            return;
        }
        ImGui::SetNextWindowPos(ImVec2(14.0f, 14.0f), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.70f);
        constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                            ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
        present::setCaptureHiddenList(nullptr);
        if (ImGui::Begin("##vcs_record_indicator", nullptr, kFlags))
        {
            present::setCaptureHiddenList(g_indicatorInCaptures ? nullptr : ImGui::GetWindowDrawList());
            if (showInd)
            {
                const double elapsed = std::chrono::duration<double>(ps2x::hostNow() - g_clipStart).count();
                const double mb = g_session->bytes.load(std::memory_order_relaxed) / 1048576.0;
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float r = 5.0f;
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + r, p.y + ImGui::GetTextLineHeight() * 0.5f),
                                                            r, IM_COL32(230, 48, 48, 255));
                ImGui::Dummy(ImVec2(r * 2.0f + 4.0f, 1.0f));
                ImGui::SameLine();
                ImGui::Text("REC %s  %.1f MB", clockText(elapsed).c_str(), mb);
            }
            if (showNote)
                ImGui::TextUnformatted(g_note.c_str());
        }
        ImGui::End();
    }

    void shutdown()
    {
        present::setFrameHook(nullptr);
        present::setCaptureHiddenList(nullptr);
        if (g_session)
            stop(nullptr, "shutdown");
        for (auto &s : g_closing)
        {
            if (s->worker.joinable())
                s->worker.join();
        }
        g_closing.clear();
        ps2AudioSetTap(nullptr);
    }

    std::string statusText()
    {
        if (!g_session)
            return "not recording";
        const double elapsed = std::chrono::duration<double>(ps2x::hostNow() - g_clipStart).count();
        return fmt("%s (%s)", g_session->config.path.c_str(), clockText(elapsed).c_str());
    }
} // namespace vcs::record
