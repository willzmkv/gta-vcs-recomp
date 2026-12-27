// [vcs][sa] Sound effect mods (.wav / .ogg / .mp3) implementation (Master Plan Task 5.4).
#include "game/vcs_sfxmod.h"

#include "runtime/ps2_control.h"
#include "util/env.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>

#define DR_WAV_IMPLEMENTATION
#include "../../third_party/audio_decoders/dr_wav.h"
#define DR_MP3_IMPLEMENTATION
#include "../../third_party/audio_decoders/dr_mp3.h"
#define STB_VORBIS_NO_PUSHDATA_API
#include "../../third_party/audio_decoders/stb_vorbis.c"
#ifdef L
#undef L
#endif
#ifdef R
#undef R
#endif
#ifdef C
#undef C
#endif

namespace fs = std::filesystem;

namespace vcs::sfxmod
{
    namespace
    {
        // VCS_SFXMOD=0: no sound mods. Read once: it is asked for on every voice of every sound update, and looking a
        // name up in the environment (a string compare per variable) was 1 % of the game thread.
        bool enabledByEnv()
        {
            static const bool on = vcs_env::defaultOn("VCS_SFXMOD");
            return on;
        }

        constexpr uint32_t kVoices = 44u;
        constexpr uint32_t kBanks = 68u;
        constexpr double kOutputRate = 48000.0;
        constexpr float kTargetMaxRms = 0.35f; // ~-9 dBFS RMS cap so mod SFX don't overpower game mix
        constexpr float kPeakCeiling = 0.95f;

        // First global sound ID of each bank (CDSTREAM 0x3B10, same table as vcs_sound.cpp).
        constexpr uint32_t kBankFirstSound[kBanks] = {
            0x0000, 0x0124, 0x0125, 0x16BB, 0x16C3, 0x16C6, 0x16C9, 0x16CC, 0x16CF, 0x16D2, 0x16D5, 0x16D8, 0x16DB, 0x16DE,
            0x16E1, 0x16E4, 0x16E7, 0x16EA, 0x16ED, 0x16EF, 0x16F0, 0x16F4, 0x16F8, 0x16FC, 0x1700, 0x1703, 0x1707, 0x1708,
            0x1709, 0x170A, 0x170B, 0x170F, 0x1710, 0x1711, 0x1712, 0x1713, 0x1718, 0x1719, 0x171A, 0x171B, 0x171C, 0x171D,
            0x171E, 0x171F, 0x1720, 0x1721, 0x1722, 0x1723, 0x1724, 0x1725, 0x1726, 0x1727, 0x1728, 0x1729, 0x172A, 0x172D,
            0x172E, 0x1732, 0x1733, 0x1734, 0x1735, 0x1736, 0x173A, 0x173F, 0x1744, 0x1749, 0x174D, 0x1751,
        };

        std::string lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        }

        std::string utf8(const fs::path &p)
        {
            const auto u = p.u8string();
            return std::string(u.begin(), u.end());
        }

        bool parseNonNegInt(const std::string &s, int32_t &out)
        {
            if (s.empty())
                return false;
            char *end = nullptr;
            const int base = (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 16 : 10;
            const long v = std::strtol(s.c_str(), &end, base);
            if (!end || *end != '\0' || v < 0 || v > 0x7FFFFF)
                return false;
            out = static_cast<int32_t>(v);
            return true;
        }

        size_t cacheBudgetBytes()
        {
            const int mb = vcs_env::intClamped("VCS_SFXMOD_BUDGET_MB", 96, 8, 512);
            return static_cast<size_t>(mb) * 1024u * 1024u;
        }

        void applyRmsLoudnessCap(DecodedPcm &pcm)
        {
            if (pcm.samples.empty())
                return;
            double sumSq = 0.0;
            float peak = 0.0f;
            for (const float s : pcm.samples)
            {
                sumSq += double(s) * double(s);
                peak = std::max(peak, std::fabs(s));
            }
            const float rms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(pcm.samples.size())));
            float scale = 1.0f;
            if (rms > kTargetMaxRms)
                scale = std::min(scale, kTargetMaxRms / rms);
            if (peak * scale > kPeakCeiling && peak > 0.0f)
                scale = std::min(scale, kPeakCeiling / peak);
            if (scale < 0.999f)
            {
                for (float &s : pcm.samples)
                    s *= scale;
            }
        }

        std::vector<uint8_t> readWhole(const fs::path &p)
        {
            std::ifstream in(p, std::ios::binary | std::ios::ate);
            if (!in)
                return {};
            const auto sz = in.tellg();
            if (sz <= 0 || sz > 64 * 1024 * 1024)
                return {};
            std::vector<uint8_t> buf(static_cast<size_t>(sz));
            in.seekg(0);
            if (!in.read(reinterpret_cast<char *>(buf.data()), buf.size()))
                return {};
            return buf;
        }

        struct OverrideFile
        {
            fs::path path;
            std::string ext;
            std::string mod;
            int priority = 50;
            std::shared_ptr<DecodedPcm> cached;
            uint64_t lastUse = 0;
        };

        struct ActiveVoice
        {
            bool active = false;
            int32_t soundId = -1;
            int32_t bank = -1;
            std::shared_ptr<DecodedPcm> pcm;
            double pos = 0.0;
            double step = 1.0;
            float gainL = 0.0f;
            float gainR = 0.0f;
        };

        struct State
        {
            std::mutex mutex;
            std::unordered_map<int32_t, OverrideFile> byGlobalId;
            std::array<ActiveVoice, kVoices> voices{};
            size_t cachedBytes = 0;
            uint64_t useSeq = 0;
            std::atomic<uint64_t> plays{0};
            std::atomic<bool> anyActive{false};
        };

        State &state()
        {
            static State s;
            return s;
        }

        void voiceOf(uint32_t v, uint32_t &core, uint32_t &index)
        {
            if (v < 24u)
            {
                core = 0u;
                index = v;
            }
            else
            {
                core = 1u;
                index = v - 24u;
            }
        }

        void recomputeAnyActiveLocked(State &st)
        {
            bool any = false;
            for (const ActiveVoice &av : st.voices)
                if (av.active && av.pcm)
                {
                    any = true;
                    break;
                }
            st.anyActive.store(any, std::memory_order_release);
        }

        void evictLruLocked(State &st, size_t budget)
        {
            while (st.cachedBytes > budget)
            {
                int32_t victimId = -1;
                uint64_t oldest = UINT64_MAX;
                for (auto &[id, ov] : st.byGlobalId)
                {
                    if (!ov.cached || ov.path.empty()) // keep in-memory test overrides
                        continue;
                    bool inUse = false;
                    for (const ActiveVoice &av : st.voices)
                        if (av.active && av.pcm == ov.cached)
                        {
                            inUse = true;
                            break;
                        }
                    if (!inUse && ov.lastUse < oldest)
                    {
                        oldest = ov.lastUse;
                        victimId = id;
                    }
                }
                if (victimId < 0)
                    break;
                auto &v = st.byGlobalId[victimId];
                st.cachedBytes -= std::min(st.cachedBytes, v.cached->bytes());
                v.cached.reset();
            }
        }

        std::shared_ptr<DecodedPcm> getOrDecodeLocked(State &st, OverrideFile &ov)
        {
            ov.lastUse = ++st.useSeq;
            if (ov.cached)
                return ov.cached;
            if (ov.path.empty())
                return nullptr;
            const auto bytes = readWhole(ov.path);
            if (bytes.empty())
                return nullptr;
            auto pcm = decodeAudioBytes(ov.ext, bytes, vcs_env::defaultOn("VCS_SFXMOD_RMS_CAP"));
            if (!pcm)
                return nullptr;
            st.cachedBytes += pcm->bytes();
            ov.cached = pcm;
            evictLruLocked(st, cacheBudgetBytes());
            return pcm;
        }
    } // namespace

    bool parseSoundFileSpec(const fs::path &relPath, int32_t &outBank, int32_t &outSoundId)
    {
        const std::string ext = lower(relPath.extension().string());
        if (ext != ".wav" && ext != ".ogg" && ext != ".mp3")
            return false;
        const std::string stem = lower(utf8(relPath.stem()));
        const std::string parent = lower(utf8(relPath.parent_path().filename()));

        auto parseSuffix = [&](const std::string &str, const char *prefix, int32_t &val) {
            const size_t n = std::strlen(prefix);
            if (str.size() <= n || str.compare(0, n, prefix) != 0)
                return false;
            return parseNonNegInt(str.substr(n), val);
        };

        int32_t soundNum = -1;
        if (!parseSuffix(stem, "sound_", soundNum) && !parseSuffix(stem, "sfx_", soundNum))
            return false;

        int32_t bankNum = -1;
        if (parseSuffix(parent, "bank_", bankNum) && bankNum >= 0 && bankNum < static_cast<int32_t>(kBanks))
        {
            outBank = bankNum;
            outSoundId = soundNum;
            return true;
        }
        outBank = -1;
        outSoundId = soundNum;
        return true;
    }

    std::shared_ptr<DecodedPcm> decodeAudioBytes(const std::string &extLower, const std::vector<uint8_t> &bytes,
                                                 bool applyRmsCap)
    {
        if (bytes.empty())
            return nullptr;

        auto pcm = std::make_shared<DecodedPcm>();
        if (extLower == ".wav")
        {
            drwav wav{};
            if (!drwav_init_memory_with_metadata(&wav, bytes.data(), bytes.size(), 0, nullptr))
                return nullptr;
            if (wav.channels == 0 || wav.channels > 2 || wav.sampleRate == 0 || wav.totalPCMFrameCount == 0 ||
                wav.totalPCMFrameCount > 48000ull * 120ull)
            {
                drwav_uninit(&wav);
                return nullptr;
            }
            pcm->sampleRate = wav.sampleRate;
            pcm->channels = wav.channels;
            pcm->samples.resize(static_cast<size_t>(wav.totalPCMFrameCount) * wav.channels);
            const drwav_uint64 readFrames = drwav_read_pcm_frames_f32(&wav, wav.totalPCMFrameCount, pcm->samples.data());
            pcm->samples.resize(static_cast<size_t>(readFrames) * wav.channels);
            for (drwav_uint32 mi = 0; mi < wav.metadataCount; ++mi)
            {
                const drwav_metadata &meta = wav.pMetadata[mi];
                if (meta.type == drwav_metadata_type_smpl && meta.data.smpl.sampleLoopCount > 0 && meta.data.smpl.pLoops)
                {
                    const uint32_t s = meta.data.smpl.pLoops[0].firstSampleOffset;
                    const uint32_t e = meta.data.smpl.pLoops[0].lastSampleOffset;
                    if (e > s && e <= readFrames)
                    {
                        pcm->hasLoop = true;
                        pcm->loopStart = s;
                        pcm->loopEnd = e;
                    }
                    break;
                }
            }
            drwav_uninit(&wav);
        }
        else if (extLower == ".mp3")
        {
            drmp3_config cfg{};
            drmp3_uint64 frames = 0;
            float *decoded = drmp3_open_memory_and_read_pcm_frames_f32(bytes.data(), bytes.size(), &cfg, &frames, nullptr);
            if (!decoded || cfg.channels == 0 || cfg.channels > 2 || cfg.sampleRate == 0 || frames == 0)
            {
                if (decoded)
                    drmp3_free(decoded, nullptr);
                return nullptr;
            }
            pcm->sampleRate = cfg.sampleRate;
            pcm->channels = cfg.channels;
            pcm->samples.assign(decoded, decoded + static_cast<size_t>(frames) * cfg.channels);
            drmp3_free(decoded, nullptr);
        }
        else if (extLower == ".ogg")
        {
            int channels = 0, sampleRate = 0;
            short *decoded = nullptr;
            const int frames = stb_vorbis_decode_memory(bytes.data(), static_cast<int>(bytes.size()), &channels, &sampleRate, &decoded);
            if (frames <= 0 || !decoded || channels <= 0 || channels > 2 || sampleRate <= 0)
            {
                if (decoded)
                    std::free(decoded);
                return nullptr;
            }
            pcm->sampleRate = static_cast<uint32_t>(sampleRate);
            pcm->channels = static_cast<uint32_t>(channels);
            const size_t total = static_cast<size_t>(frames) * static_cast<size_t>(channels);
            pcm->samples.resize(total);
            for (size_t i = 0; i < total; ++i)
                pcm->samples[i] = static_cast<float>(decoded[i]) / 32768.0f;
            std::free(decoded);
        }
        else
        {
            return nullptr;
        }

        if (pcm->samples.empty())
            return nullptr;
        if (applyRmsCap)
            applyRmsLoudnessCap(*pcm);
        return pcm;
    }

    void setActiveMods(const std::vector<ModSource> &mods)
    {
        std::unordered_map<int32_t, OverrideFile> mapped;
        if (enabledByEnv())
        {
            std::vector<ModSource> ordered = mods;
            std::stable_sort(ordered.begin(), ordered.end(),
                             [](const ModSource &a, const ModSource &b) { return a.priority < b.priority; });

            for (const ModSource &m : ordered)
            {
                std::error_code ec;
                std::vector<fs::path> files;
                for (fs::recursive_directory_iterator it(m.root, fs::directory_options::skip_permission_denied, ec), end;
                     !ec && it != end; it.increment(ec))
                {
                    if (it->is_directory(ec) && it->path().filename() == "dumps")
                        it.disable_recursion_pending();
                    else if (it->is_regular_file(ec))
                    {
                        const std::string ext = lower(it->path().extension().string());
                        if (ext == ".wav" || ext == ".ogg" || ext == ".mp3")
                            files.push_back(it->path());
                    }
                }
                std::sort(files.begin(), files.end());
                for (const fs::path &p : files)
                {
                    int32_t bank = -1, sound = -1;
                    if (!parseSoundFileSpec(p, bank, sound))
                        continue;
                    int32_t globalId = sound;
                    if (bank >= 0 && bank < static_cast<int32_t>(kBanks))
                        globalId = static_cast<int32_t>(kBankFirstSound[bank]) + sound;
                    mapped[globalId] = OverrideFile{p, lower(p.extension().string()), m.name, m.priority, nullptr, 0};
                }
            }
        }

        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.byGlobalId = std::move(mapped);
        st.cachedBytes = 0;
        for (ActiveVoice &av : st.voices)
            av = {};
        recomputeAnyActiveLocked(st);
        if (!st.byGlobalId.empty())
            std::fprintf(stderr, "[sfxmod] mapped %zu mod sound effect(s) (budget %zu MiB)\n",
                         st.byGlobalId.size(), cacheBudgetBytes() >> 20);
    }

    void setInMemoryOverride(int32_t globalSoundId, std::shared_ptr<DecodedPcm> pcm)
    {
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!pcm)
        {
            st.byGlobalId.erase(globalSoundId);
            return;
        }
        OverrideFile ov;
        ov.mod = "in-memory";
        ov.cached = std::move(pcm);
        ov.lastUse = ++st.useSeq;
        st.cachedBytes += ov.cached->bytes();
        st.byGlobalId[globalSoundId] = std::move(ov);
    }

    void clear()
    {
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.byGlobalId.clear();
        st.cachedBytes = 0;
        for (ActiveVoice &av : st.voices)
            av = {};
        recomputeAnyActiveLocked(st);
    }

    void onKeyOff(uint32_t core, uint32_t mask)
    {
        if (!mask || !enabledByEnv())
            return;
        State &st = state();
        if (!st.anyActive.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lock(st.mutex);
        bool changed = false;
        for (uint32_t v = 0; v < kVoices; ++v)
        {
            if (!st.voices[v].active)
                continue;
            uint32_t vc = 0, vi = 0;
            voiceOf(v, vc, vi);
            if (vc == core && ((mask >> vi) & 1u))
            {
                st.voices[v].active = false;
                changed = true;
            }
        }
        if (changed)
            recomputeAnyActiveLocked(st);
    }

    bool onVoiceUpdate(uint32_t voice, int32_t soundId, int32_t bank, uint32_t discRateHz,
                       int32_t rateHz, int32_t volume, int32_t pan, float sfxMasterScale, bool keyOn)
    {
        if (voice >= kVoices || !enabledByEnv())
            return false;
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        auto it = st.byGlobalId.find(soundId);
        if (it == st.byGlobalId.end())
        {
            if (keyOn && st.voices[voice].active)
            {
                st.voices[voice].active = false;
                recomputeAnyActiveLocked(st);
            }
            return false;
        }

        std::shared_ptr<DecodedPcm> pcm = getOrDecodeLocked(st, it->second);
        if (!pcm)
            return false;

        ActiveVoice &av = st.voices[voice];
        if (keyOn)
        {
            av.active = true;
            av.soundId = soundId;
            av.bank = bank;
            av.pcm = pcm;
            av.pos = 0.0;
            st.plays.fetch_add(1u, std::memory_order_relaxed);
            recomputeAnyActiveLocked(st);
        }
        if (!av.active || av.pcm != pcm)
            return keyOn;

        // Compute playback step preserving game's pitch modulation relative to the disc sound's native sample rate.
        const double baseRate = (discRateHz > 0 && discRateHz != 0xFFFFFFFFu) ? double(discRateHz) : double(pcm->sampleRate);
        const double pitchRatio = (rateHz > 0) ? (double(rateHz) / baseRate) : 1.0;
        av.step = std::clamp((double(pcm->sampleRate) * pitchRatio) / kOutputRate, 0.05, 8.0);

        if (volume >= 0 && pan >= 0)
        {
            const int32_t clampedPan = std::clamp(pan, 0, 127);
            const int32_t left = std::min(((volume * (127 - clampedPan)) / 127) * 2, volume);
            const int32_t right = std::min(((volume * clampedPan) / 127) * 2, volume);
            // Match SPU2 14-bit voice volume scale (0x3FFF = unity).
            av.gainL = std::clamp((float(left) * sfxMasterScale) / 16383.0f, 0.0f, 1.5f);
            av.gainR = std::clamp((float(right) * sfxMasterScale) / 16383.0f, 0.0f, 1.5f);
        }
        return true;
    }

    bool isVoicePlaying(uint32_t voice)
    {
        if (voice >= kVoices || !enabledByEnv())
            return false;
        State &st = state();
        if (!st.anyActive.load(std::memory_order_acquire))
            return false;
        std::lock_guard<std::mutex> lock(st.mutex);
        return st.voices[voice].active && st.voices[voice].pcm != nullptr;
    }

    bool mixInto(const int16_t *spuStereo, int16_t *outStereo, uint32_t frames)
    {
        if (!spuStereo || !outStereo || frames == 0 || !enabledByEnv())
            return false;
        State &st = state();
        if (!st.anyActive.load(std::memory_order_acquire))
            return false;

        std::lock_guard<std::mutex> lock(st.mutex);
        bool mixedAny = false;
        bool stillActive = false;

        for (uint32_t f = 0; f < frames; ++f)
        {
            float sumL = float(spuStereo[f * 2 + 0]) / 32768.0f;
            float sumR = float(spuStereo[f * 2 + 1]) / 32768.0f;

            for (ActiveVoice &av : st.voices)
            {
                if (!av.active || !av.pcm)
                    continue;
                const DecodedPcm &pcm = *av.pcm;
                const uint32_t totalFrames = static_cast<uint32_t>(pcm.samples.size() / pcm.channels);
                if (totalFrames == 0)
                {
                    av.active = false;
                    continue;
                }
                const uint32_t i0 = static_cast<uint32_t>(av.pos);
                if (i0 >= totalFrames)
                {
                    av.active = false;
                    continue;
                }
                const uint32_t i1 = std::min(i0 + 1u, totalFrames - 1u);
                const float frac = static_cast<float>(av.pos - double(i0));

                float sL = 0.0f, sR = 0.0f;
                if (pcm.channels == 1u)
                {
                    const float s = pcm.samples[i0] + (pcm.samples[i1] - pcm.samples[i0]) * frac;
                    sL = s;
                    sR = s;
                }
                else
                {
                    sL = pcm.samples[i0 * 2 + 0] + (pcm.samples[i1 * 2 + 0] - pcm.samples[i0 * 2 + 0]) * frac;
                    sR = pcm.samples[i0 * 2 + 1] + (pcm.samples[i1 * 2 + 1] - pcm.samples[i0 * 2 + 1]) * frac;
                }
                sumL += sL * av.gainL;
                sumR += sR * av.gainR;
                mixedAny = true;

                av.pos += av.step;
                if (pcm.hasLoop && av.pos >= double(pcm.loopEnd))
                    av.pos = double(pcm.loopStart) + std::fmod(av.pos - double(pcm.loopStart), double(pcm.loopEnd - pcm.loopStart));
                else if (av.pos >= double(totalFrames))
                    av.active = false;
            }

            // Soft clip at +/-1.0 to avoid harsh digital wraparound.
            auto toI16 = [](float x) -> int16_t {
                if (x > 0.9f)
                    x = 0.9f + 0.1f * std::tanh((x - 0.9f) * 10.0f);
                else if (x < -0.9f)
                    x = -0.9f + 0.1f * std::tanh((x + 0.9f) * 10.0f);
                return static_cast<int16_t>(std::clamp(x * 32767.0f, -32768.0f, 32767.0f));
            };
            outStereo[f * 2 + 0] = toI16(sumL);
            outStereo[f * 2 + 1] = toI16(sumR);
        }

        for (const ActiveVoice &av : st.voices)
            if (av.active && av.pcm)
            {
                stillActive = true;
                break;
            }
        st.anyActive.store(stillActive, std::memory_order_release);
        return mixedAny;
    }

    void installControlCommand()
    {
        ps2control::addCommand("sfxmod", [](const std::string &args, ps2control::Reply reply) {
            if (args == "list")
            {
                State &st = state();
                std::lock_guard<std::mutex> lock(st.mutex);
                std::string out = "ok";
                size_t shown = 0;
                for (const auto &[id, ov] : st.byGlobalId)
                {
                    if (shown++ >= 32)
                    {
                        out += "\n... (" + std::to_string(st.byGlobalId.size()) + " total)";
                        break;
                    }
                    out += "\n0x" + ([](int32_t v) {
                        char b[16];
                        std::snprintf(b, sizeof(b), "%X", v);
                        return std::string(b);
                    })(id) + " <- " + ov.mod;
                }
                return reply(out);
            }
            const Stats s = stats();
            char buf[200];
            std::snprintf(buf, sizeof(buf), "ok enabled=%d mapped=%zu cached=%zu cached_kb=%zu budget_mb=%zu plays=%llu",
                          s.enabled ? 1 : 0, s.mappedSounds, s.cachedSounds, s.cachedBytes / 1024u,
                          s.budgetBytes >> 20, static_cast<unsigned long long>(s.plays));
            reply(buf);
        });
    }

    Stats stats()
    {
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        size_t cachedN = 0;
        for (const auto &[id, ov] : st.byGlobalId)
            if (ov.cached)
                ++cachedN;
        return Stats{st.byGlobalId.size(), cachedN, st.cachedBytes, cacheBudgetBytes(),
                     st.plays.load(std::memory_order_relaxed), enabledByEnv()};
    }
} // namespace vcs::sfxmod
