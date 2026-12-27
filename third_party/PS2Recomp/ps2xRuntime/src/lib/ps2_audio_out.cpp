// [gta-recomp] Host audio output for the SPU2 mix: a ring buffer filled in IOP time (PS2IopHostAdapter::audioSamples)
// and drained by the platform layer's audio callback (SDL3 audio stream) at 48 kHz stereo.
// The emulator produces audio in bursts (IOP time is caught up with the host clock once per IOP batch), so the
// buffer keeps a target fill that adapts: it starts at 120 ms (60 ms with PS2X_AUDIO_LEGACY=1), grows by 30 ms after
// every underrun (max 350 ms; 250 ms legacy) and shrinks back by ~1 ms per second, with a 600 ms hard latency cap
// (400 ms legacy). Small clock drift is absorbed by resampling within +-0.5% (inaudible), and > 150 ms excess drains
// up to +2% faster. After an underrun playback waits for the target fill before resuming. PS2X_AUDIO_STATS=1 prints
// underruns / fill / max push & callback gaps every 5 s; PS2X_AUDIO_SIM=1 runs a virtual 48 kHz sink (default in
// hidden mode unless PS2X_AUDIO_REAL=1) with optional PS2X_AUDIO_OUT_DUMP=<file.wav>.
#include "runtime/ps2_audio_out.h"
#include "runtime/ps2_control.h"

#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include "runtime/ps2_host_std.h"

namespace
{
    constexpr uint32_t kRate = 48000u;
    constexpr size_t kCapacityFrames = kRate; // 1 s ring
    // [gta-recomp][sa] PS2X_AUDIO_LEGACY=1 restores old 60-250 ms target, 400 ms hard cap, and +-0.5% clamp.
    const bool g_legacy = [] {
        const char *v = std::getenv("PS2X_AUDIO_LEGACY");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    // [gta-recomp][sa] 120 ms floor absorbs up to 100 ms frame hitches under load without draining the ring.
    const double kMinTargetFrames = kRate * (g_legacy ? 0.06 : 0.12);
    const double kMaxTargetFrames = kRate * (g_legacy ? 0.25 : 0.35);
    constexpr double kMaxRateOffset = 0.005; // +-0.5% resampling for small drift
    constexpr double kExcessRateOffset = 0.02; // [gta-recomp][sa] up to +2% when > 150 ms over target
    const size_t kMaxQueuedFrames = kRate * (g_legacy ? 40u : 60u) / 100u; // 600 ms hard latency cap (400 ms legacy)

    std::mutex g_mutex;
    std::vector<int16_t> g_ring(kCapacityFrames * 2u);
    size_t g_read = 0, g_write = 0, g_queued = 0;
    double g_frac = 0.0; // fractional position between g_read and g_read + 1
    double g_rate = 1.0; // smoothed playback rate
    double g_target = kMinTargetFrames; // adaptive target fill
    bool g_primed = false;
    int16_t g_last[2] = {0, 0};
    std::atomic<bool> g_started{false};
    std::atomic<bool> g_simActive{false};
    FILE *g_dump = nullptr; // PS2X_AUDIO_DUMP=<file.wav> or ps2AudioDumpStart: everything the SPU2 produced
    uint32_t g_dumpFrames = 0;
    std::mutex g_dumpMutex; // [gta-recomp][sa] protects g_dump/g_dumpFrames against live start/stop races
    uint64_t g_underrunFrames = 0, g_underruns = 0, g_droppedFrames = 0, g_playedFrames = 0, g_pushedFrames = 0;
    double g_minRate = 2.0, g_maxRate = 0.0;
    std::atomic<uint64_t> g_underrunsTotal{0};
    std::atomic<float> g_queuedMs{0.0f};
    std::atomic<uint64_t> g_producedTotal{0}; // [gta-recomp][sa] frames pushed since first sample
    std::atomic<int64_t> g_firstPushNs{0};    // [gta-recomp][sa] steady_clock ns of first push (0 = uninitialized)

    // [gta-recomp][sa] PS2X_AUDIO_SIM=1: virtual 48 kHz output device (pulls callback every 1024 frames, optionally
    // writing PS2X_AUDIO_OUT_DUMP=<file.wav>) so hidden test runs measure underruns & pacing without a host device.
    std::atomic<bool> g_simStop{false};
    std::mutex g_simMutex;
    std::condition_variable g_simCv;
    std::thread g_simThread;
    FILE *g_outDump = nullptr;
    uint32_t g_outDumpFrames = 0;
    double g_cbMaxGapMs = 0.0, g_pushMaxGapMs = 0.0; // 5 s windows (g_mutex)
    std::chrono::steady_clock::time_point g_lastCb{}, g_lastPush{};

    // [gta-recomp] movie sound (g_mutex): mixed 1:1 after the SPU2 output
    std::vector<int16_t> g_movieRing(kCapacityFrames * 2u);
    size_t g_movieRead = 0, g_movieWrite = 0, g_movieQueued = 0;
    std::atomic<uint64_t> g_moviePlayed{0};

    // [gta-recomp] player settings (ps2AudioSetVolume / SetOutputMode / SetMuted): gains in 1/65536
    std::atomic<int> g_masterGain{65536}, g_movieGain{65536};
    std::atomic<int> g_outputMode{0};
    std::atomic<bool> g_muted{false};
    std::atomic<Ps2AudioTap> g_tap{nullptr}; // [gta-recomp][sa] non-blocking audio tap for native recording

    void writeWavHeader(FILE *f, uint32_t frames)
    {
        const uint32_t dataBytes = frames * 4u;
        const uint32_t riffSize = 36u + dataBytes;
        const uint16_t fmt[] = {1, 2};
        const uint32_t rate = kRate, byteRate = kRate * 4u;
        const uint16_t align = 4, bits = 16;
        const uint32_t fmtSize = 16;
        std::fseek(f, 0, SEEK_SET);
        std::fwrite("RIFF", 1, 4, f);
        std::fwrite(&riffSize, 4, 1, f);
        std::fwrite("WAVEfmt ", 1, 8, f);
        std::fwrite(&fmtSize, 4, 1, f);
        std::fwrite(fmt, 2, 2, f);
        std::fwrite(&rate, 4, 1, f);
        std::fwrite(&byteRate, 4, 1, f);
        std::fwrite(&align, 2, 1, f);
        std::fwrite(&bits, 2, 1, f);
        std::fwrite("data", 1, 4, f);
        std::fwrite(&dataBytes, 4, 1, f);
        std::fseek(f, 0, SEEK_END);
    }

    int16_t at(size_t frame, int channel) { return g_ring[(frame % kCapacityFrames) * 2u + channel]; }

    void callback(int16_t *out, uint32_t frames)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        {
            const auto now = ps2x::hostNow();
            if (g_lastCb.time_since_epoch().count() != 0)
                g_cbMaxGapMs = std::max(g_cbMaxGapMs, std::chrono::duration<double, std::milli>(now - g_lastCb).count());
            g_lastCb = now;
        }
        if (!g_primed && g_queued >= g_target)
            g_primed = true;
        g_target = std::max(kMinTargetFrames, g_target - frames / 1000.0);
        // steer the rate toward the target fill, smoothed so the pitch never jumps
        const double wanted = ps2AudioComputeWantedRate(static_cast<double>(g_queued), g_target, g_legacy);
        g_rate += (wanted - g_rate) * 0.1;
        g_queuedMs.store(g_queued * 1000.0f / kRate, std::memory_order_relaxed);
        g_minRate = std::min(g_minRate, g_rate);
        g_maxRate = std::max(g_maxRate, g_rate);
        for (unsigned int i = 0; i < frames; ++i)
        {
            if (!g_primed || g_queued < 2u)
            {
                if (g_primed)
                {
                    g_primed = false;
                    ++g_underruns;
                    g_underrunsTotal.fetch_add(1, std::memory_order_relaxed);
                    g_target = std::min(kMaxTargetFrames, g_target + kRate * 0.03);
                }
                // hold the last sample and fade it out instead of clicking to zero
                for (int c = 0; c < 2; ++c)
                {
                    g_last[c] = static_cast<int16_t>(g_last[c] * 31 / 32);
                    out[i * 2u + c] = g_last[c];
                }
                ++g_underrunFrames;
                continue;
            }
            for (int c = 0; c < 2; ++c)
            {
                const double a = at(g_read, c), b = at(g_read + 1u, c);
                g_last[c] = static_cast<int16_t>(a + (b - a) * g_frac);
                out[i * 2u + c] = g_last[c];
            }
            g_frac += g_rate;
            while (g_frac >= 1.0 && g_queued >= 2u)
            {
                g_frac -= 1.0;
                g_read = (g_read + 1u) % kCapacityFrames;
                --g_queued;
            }
            ++g_playedFrames;
        }
        // [gta-recomp] movie sound on top
        const int movieGain = g_movieGain.load(std::memory_order_relaxed);
        uint32_t mixed = 0;
        for (; mixed < frames && g_movieQueued; ++mixed)
        {
            for (int c = 0; c < 2; ++c)
            {
                const int v = out[mixed * 2u + c] +
                              static_cast<int>((static_cast<int64_t>(g_movieRing[g_movieRead * 2u + c]) * movieGain) >> 16);
                out[mixed * 2u + c] = static_cast<int16_t>(std::clamp(v, -32768, 32767));
            }
            g_movieRead = (g_movieRead + 1u) % kCapacityFrames;
            --g_movieQueued;
        }
        g_moviePlayed.fetch_add(mixed, std::memory_order_relaxed);

        // [gta-recomp] the player's volume and output mode, last (the state above runs on unchanged when muted)
        const int gain = g_muted.load(std::memory_order_relaxed) ? 0 : g_masterGain.load(std::memory_order_relaxed);
        const int mode = g_outputMode.load(std::memory_order_relaxed);
        // [gta-recomp][sa] PS2X_AUDIO_WIDTH=<w> (default 1 = untouched): scales side signal (L - R) / 2.
        static const float width = [] {
            const char *v = std::getenv("PS2X_AUDIO_WIDTH");
            if (!v || !v[0])
                return 1.0f;
            char *end = nullptr;
            const float parsed = std::strtof(v, &end);
            if (end == v || !std::isfinite(parsed))
                return 1.0f;
            return std::clamp(parsed, 0.0f, 3.0f);
        }();
        if (gain != 65536 || mode != 0 || width != 1.0f)
        {
            for (uint32_t i = 0; i < frames; ++i)
            {
                int l = out[i * 2u], r = out[i * 2u + 1u];
                if (width != 1.0f)
                {
                    const float m = (l + r) * 0.5f, d = (l - r) * 0.5f * width;
                    l = static_cast<int>(std::clamp(m + d, -32768.0f, 32767.0f));
                    r = static_cast<int>(std::clamp(m - d, -32768.0f, 32767.0f));
                }
                if (mode == 1)
                    l = r = (l + r) / 2;
                else if (mode == 2)
                    std::swap(l, r);
                out[i * 2u] = static_cast<int16_t>((static_cast<int64_t>(l) * gain) >> 16);
                out[i * 2u + 1u] = static_cast<int16_t>((static_cast<int64_t>(r) * gain) >> 16);
            }
        }
        // [gta-recomp][sa] Hand finished stereo mix to recording tap (if any) without blocking.
        if (const Ps2AudioTap tap = g_tap.load(std::memory_order_acquire))
            tap(out, frames);
    }

    void reportStats()
    {
        static const bool stats = std::getenv("PS2X_AUDIO_STATS") != nullptr;
        static auto last = ps2x::hostNow();
        if (!stats)
            return;
        const auto now = ps2x::hostNow();
        if (now - last < std::chrono::seconds(5))
            return;
        const double secs = std::chrono::duration<double>(now - last).count();
        last = now;
        std::fprintf(stderr,
                     "[audio] produced %.0f%% of real time; played %llu, underruns %llu (%llu frames), dropped %llu; "
                     "queued %.0f / target %.0f ms, rate %.4f (%.4f..%.4f); max gap push %.0f ms, cb %.0f ms\n",
                     g_pushedFrames * 100.0 / (secs * kRate), static_cast<unsigned long long>(g_playedFrames),
                     static_cast<unsigned long long>(g_underruns), static_cast<unsigned long long>(g_underrunFrames),
                     static_cast<unsigned long long>(g_droppedFrames), g_queued * 1000.0 / kRate,
                     g_target * 1000.0 / kRate, g_rate, g_minRate, g_maxRate, g_pushMaxGapMs, g_cbMaxGapMs);
        g_pushMaxGapMs = g_cbMaxGapMs = 0.0;
        g_minRate = 2.0;
        g_maxRate = 0.0;
        g_playedFrames = g_underruns = g_underrunFrames = g_droppedFrames = g_pushedFrames = 0;
    }
}

double ps2AudioComputeWantedRate(double queuedFrames, double targetFrames, bool legacy) noexcept
{
    // [gta-recomp][sa] A large excess (> 150 ms over target) drains up to +2% faster instead of dropping bursts later;
    // small drift stays within +-0.5%.
    const double excess = queuedFrames - targetFrames;
    const double maxOffset = (!legacy && excess > kRate * 0.15) ? kExcessRateOffset : kMaxRateOffset;
    return 1.0 + std::clamp(excess / (kRate * 4.0), -kMaxRateOffset, maxOffset);
}

bool ps2AudioDumpStart(const char *path)
{
    std::lock_guard<std::mutex> dl(g_dumpMutex);
    if (g_dump)
    {
        writeWavHeader(g_dump, g_dumpFrames);
        std::fclose(g_dump);
        g_dump = nullptr;
    }
    g_dumpFrames = 0;
    if (!path || !path[0] || !(g_dump = std::fopen(path, "wb")))
        return false;
    writeWavHeader(g_dump, 0);
    return true;
}

uint32_t ps2AudioDumpStop()
{
    std::lock_guard<std::mutex> dl(g_dumpMutex);
    const uint32_t n = g_dumpFrames;
    if (g_dump)
    {
        writeWavHeader(g_dump, g_dumpFrames);
        std::fclose(g_dump);
        g_dump = nullptr;
    }
    g_dumpFrames = 1; // prevents PS2X_AUDIO_DUMP from reopening after an explicit stop
    return n;
}

void ps2AudioSetVolume(float master, float movies)
{
    auto gain = [](float v) { return static_cast<int>(std::clamp(v, 0.0f, 1.0f) * 65536.0f + 0.5f); };
    g_masterGain.store(gain(master), std::memory_order_relaxed);
    g_movieGain.store(gain(movies), std::memory_order_relaxed);
}

void ps2AudioSetOutputMode(int mode) { g_outputMode.store(std::clamp(mode, 0, 2), std::memory_order_relaxed); }

void ps2AudioSetMuted(bool muted) { g_muted.store(muted, std::memory_order_relaxed); }
bool ps2AudioMuted() { return g_muted.load(std::memory_order_relaxed); }
void ps2AudioSetTap(Ps2AudioTap tap) { g_tap.store(tap, std::memory_order_release); }

void ps2AudioInit()
{
    const char *setting = std::getenv("PS2X_AUDIO");
    const char *sim = std::getenv("PS2X_AUDIO_SIM");
    const char *real = std::getenv("PS2X_AUDIO_REAL");
    const bool explicitOff = setting && setting[0] == '0';
    const bool realWanted = real && real[0] == '1';
    // [gta-recomp][sa] Hidden runs (PS2X_HIDDEN=1) default to the virtual 48 kHz device unless PS2X_AUDIO_REAL=1
    // or explicit PS2X_AUDIO=0; an explicit PS2X_AUDIO_SIM=0|1 always wins.
    const bool simWanted =
        (sim && sim[0] != '\0') ? (sim[0] == '1') : (!explicitOff && ps2control::hiddenMode() && !realWanted);
    if (simWanted && !g_started.load(std::memory_order_acquire))
    {
        std::fprintf(stderr, "[audio] virtual output device (no host device opened)\n");
        g_simActive.store(true, std::memory_order_release);
        g_started.store(true, std::memory_order_release);
        g_simStop.store(false, std::memory_order_release);
        g_outDumpFrames = 0;
        if (const char *out = std::getenv("PS2X_AUDIO_OUT_DUMP");
            out && out[0] != '\0' && (g_outDump = std::fopen(out, "wb")) != nullptr)
            writeWavHeader(g_outDump, 0);
        g_simThread = std::thread([] {
            constexpr uint32_t kFrames = 1024;
            std::vector<int16_t> buf(kFrames * 2u);
            auto next = ps2x::hostNow();
            std::unique_lock<std::mutex> simLock(g_simMutex);
            while (!g_simStop.load(std::memory_order_acquire))
            {
                const auto now = ps2x::hostNow();
                if (now > next + std::chrono::milliseconds(100))
                    next = now;
                next += std::chrono::microseconds(1000000ll * kFrames / kRate);
                if (ps2x::waitUntil(g_simCv, simLock, next, [] { return g_simStop.load(std::memory_order_acquire); }))
                    break;
                simLock.unlock();
                callback(buf.data(), kFrames);
                if (g_outDump)
                {
                    std::fwrite(buf.data(), 4, kFrames, g_outDump);
                    g_outDumpFrames += kFrames;
                    if ((g_outDumpFrames / kFrames) % 94u == 0u) // ~2 s: keep header valid on abrupt exit
                    {
                        writeWavHeader(g_outDump, g_outDumpFrames);
                        std::fflush(g_outDump);
                    }
                }
                simLock.lock();
            }
        });
        return;
    }
    const bool muted = explicitOff || (!setting && ps2control::hiddenMode() && !realWanted);
    if (g_started.load(std::memory_order_acquire) || muted || !platform::audioAvailable())
        return;
    std::fprintf(stderr, "[audio] opening host device\n");
    g_simActive.store(false, std::memory_order_release);
    g_started.store(platform::audioOpen(kRate, 1024, &callback), std::memory_order_release);
}

double ps2AudioProducedAheadMs()
{
    const uint64_t pushed = g_producedTotal.load(std::memory_order_acquire);
    int64_t firstNs = g_firstPushNs.load(std::memory_order_acquire);
    if (!pushed || firstNs == 0)
        return 0.0;
    const int64_t nowNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow().time_since_epoch()).count();
    const double wallMs = static_cast<double>(nowNs - firstNs) * 1e-6;
    const double aheadMs = static_cast<double>(pushed) * 1000.0 / kRate - wallMs;
    if (aheadMs < -1000.0)
    {
        // Forgive multi-second host pauses (sleep/debugger/heavy stall) by re-anchoring to current wall clock.
        const int64_t expectedNs = static_cast<int64_t>(static_cast<double>(pushed) * (1e9 / kRate));
        const int64_t reanchored = nowNs - expectedNs;
        g_firstPushNs.compare_exchange_strong(firstNs, reanchored ? reanchored : 1, std::memory_order_release,
                                              std::memory_order_relaxed);
        return 0.0;
    }
    return aheadMs;
}

void ps2AudioPush(const int16_t *stereo, uint32_t frames)
{
    if (frames > 0u)
    {
        if (g_firstPushNs.load(std::memory_order_relaxed) == 0)
        {
            const int64_t nowNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow().time_since_epoch()).count();
            int64_t expected = 0;
            g_firstPushNs.compare_exchange_strong(expected, nowNs ? nowNs : 1, std::memory_order_release,
                                                  std::memory_order_relaxed);
        }
        g_producedTotal.fetch_add(frames, std::memory_order_release);
    }
    static const char *dumpPath = std::getenv("PS2X_AUDIO_DUMP");
    {
        std::lock_guard<std::mutex> dl(g_dumpMutex); // [gta-recomp][sa] synchronized with ps2AudioDumpStart/Stop
        if (dumpPath && !g_dump && g_dumpFrames == 0 && (g_dump = std::fopen(dumpPath, "wb")) != nullptr)
            writeWavHeader(g_dump, 0);
        if (g_dump)
        {
            std::fwrite(stereo, 4, frames, g_dump);
            g_dumpFrames += frames;
            if ((g_dumpFrames % (kRate * 2u)) < frames) // keep the header valid every ~2 s
                writeWavHeader(g_dump, g_dumpFrames);
            std::fflush(g_dump);
        }
    }
    if (!g_started.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    {
        const auto now = ps2x::hostNow();
        if (g_lastPush.time_since_epoch().count() != 0)
            g_pushMaxGapMs = std::max(g_pushMaxGapMs, std::chrono::duration<double, std::milli>(now - g_lastPush).count());
        g_lastPush = now;
    }
    g_pushedFrames += frames;
    for (uint32_t i = 0; i < frames; ++i)
    {
        g_ring[g_write * 2u] = stereo[i * 2u];
        g_ring[g_write * 2u + 1u] = stereo[i * 2u + 1u];
        g_write = (g_write + 1u) % kCapacityFrames;
        if (g_queued < kCapacityFrames)
            ++g_queued;
        else
            g_read = (g_read + 1u) % kCapacityFrames;
    }
    while (g_queued > kMaxQueuedFrames)
    {
        g_read = (g_read + 1u) % kCapacityFrames;
        --g_queued;
        ++g_droppedFrames;
    }
    reportStats();
}

void ps2AudioShutdown()
{
    {
        std::lock_guard<std::mutex> dl(g_dumpMutex);
        if (g_dump)
        {
            writeWavHeader(g_dump, g_dumpFrames);
            std::fclose(g_dump);
            g_dump = nullptr;
        }
    }
    if (!g_started.load(std::memory_order_acquire))
        return;
    ps2AudioAuxClose();
    if (g_simThread.joinable())
    {
        {
            std::lock_guard<std::mutex> simLock(g_simMutex);
            g_simStop.store(true, std::memory_order_release);
        }
        g_simCv.notify_all();
        g_simThread.join();
        if (g_outDump)
        {
            writeWavHeader(g_outDump, g_outDumpFrames);
            std::fclose(g_outDump);
            g_outDump = nullptr;
        }
        g_outDumpFrames = 0;
    }
    else
        platform::audioClose();
    g_producedTotal.store(0, std::memory_order_release);
    g_firstPushNs.store(0, std::memory_order_release);
    g_simActive.store(false, std::memory_order_release);
    g_started.store(false, std::memory_order_release);
}

float ps2AudioQueuedMs() { return g_queuedMs.load(std::memory_order_relaxed); }
uint64_t ps2AudioUnderrunCount() { return g_underrunsTotal.load(std::memory_order_relaxed); }

// [gta-recomp] The second output: a ring of its own, no drift resampling (a speaker's few voices: a held sample or a
// dropped one is not heard); it starts playing at 60 ms queued and keeps at most 250 ms. The player's volume and mute
// apply to it too.
namespace
{
    std::mutex g_auxMutex;
    std::vector<int16_t> g_auxRing(kCapacityFrames * 2u);
    size_t g_auxRead = 0, g_auxWrite = 0, g_auxQueued = 0;
    bool g_auxPrimed = false;
    std::atomic<bool> g_auxOpen{false};

    void auxCallback(int16_t *out, uint32_t frames)
    {
        std::lock_guard<std::mutex> lock(g_auxMutex);
        if (!g_auxPrimed && g_auxQueued >= kRate * 6u / 100u)
            g_auxPrimed = true;
        const int gain = g_muted.load(std::memory_order_relaxed) ? 0 : g_masterGain.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < frames; ++i)
        {
            if (!g_auxPrimed || !g_auxQueued)
            {
                g_auxPrimed = false;
                out[i * 2u] = out[i * 2u + 1u] = 0;
                continue;
            }
            for (int c = 0; c < 2; ++c)
                out[i * 2u + c] = static_cast<int16_t>((static_cast<int64_t>(g_auxRing[g_auxRead * 2u + c]) * gain) >> 16);
            g_auxRead = (g_auxRead + 1u) % kCapacityFrames;
            --g_auxQueued;
        }
    }
}

bool ps2AudioAuxOpen(const char *deviceSubstr)
{
    ps2AudioAuxClose();
    if (!g_started.load(std::memory_order_acquire) || g_simActive.load(std::memory_order_acquire))
        return false;
    {
        std::lock_guard<std::mutex> lock(g_auxMutex);
        g_auxRead = g_auxWrite = g_auxQueued = 0;
        g_auxPrimed = false;
    }
    const bool ok = platform::audioOpenAux(deviceSubstr, kRate, 1024, &auxCallback);
    g_auxOpen.store(ok, std::memory_order_relaxed);
    return ok;
}

void ps2AudioAuxClose()
{
    if (!g_auxOpen.exchange(false, std::memory_order_relaxed))
        return;
    platform::audioCloseAux();
}

bool ps2AudioAuxActive() { return g_auxOpen.load(std::memory_order_relaxed); }

void ps2AudioAuxPush(const int16_t *stereo, uint32_t frames)
{
    if (!g_auxOpen.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(g_auxMutex);
    for (uint32_t i = 0; i < frames; ++i)
    {
        g_auxRing[g_auxWrite * 2u] = stereo[i * 2u];
        g_auxRing[g_auxWrite * 2u + 1u] = stereo[i * 2u + 1u];
        g_auxWrite = (g_auxWrite + 1u) % kCapacityFrames;
        if (g_auxQueued < kCapacityFrames)
            ++g_auxQueued;
        else
            g_auxRead = (g_auxRead + 1u) % kCapacityFrames;
    }
    while (g_auxQueued > kRate / 4u) // 250 ms at most
    {
        g_auxRead = (g_auxRead + 1u) % kCapacityFrames;
        --g_auxQueued;
    }
}

bool ps2AudioMovieActive() { return g_started.load(std::memory_order_acquire); }

uint32_t ps2AudioMoviePush(const int16_t *stereo, uint32_t frames)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    uint32_t taken = 0;
    for (; taken < frames && g_movieQueued < kCapacityFrames; ++taken)
    {
        g_movieRing[g_movieWrite * 2u] = stereo[taken * 2u];
        g_movieRing[g_movieWrite * 2u + 1u] = stereo[taken * 2u + 1u];
        g_movieWrite = (g_movieWrite + 1u) % kCapacityFrames;
        ++g_movieQueued;
    }
    return taken;
}

uint64_t ps2AudioMoviePlayed() { return g_moviePlayed.load(std::memory_order_relaxed); }

uint32_t ps2AudioMovieQueued()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return static_cast<uint32_t>(g_movieQueued);
}

void ps2AudioMovieReset()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_movieRead = g_movieWrite = g_movieQueued = 0;
    g_moviePlayed.store(0, std::memory_order_relaxed);
}
