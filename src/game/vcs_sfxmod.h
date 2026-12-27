// [vcs][sa] Sound effect mods (.wav / .ogg / .mp3) for VCS's native sound driver (Master Plan Task 5.4).
//
// Hooks VCS's native SFX pipeline (`src/game/vcs_sound.cpp`, `PS2X_IOP=0`, the port's default):
//   - Maps mod audio files (`Bank_<B>/sound_<S>.{wav,ogg,mp3}` or `sound_<ID>.{wav,ogg,mp3}`) to VCS
//     `(bank, soundId)` pairs without converting them to PS2 ADPCM.
//   - Decodes audio lazily on demand via `third_party/audio_decoders` (`dr_wav`, `dr_mp3`, `stb_vorbis`),
//     extracts WAV `smpl` loop points, applies an RMS loudness cap (`VCS_SFXMOD_RMS_CAP=0` disables),
//     and keeps decoded PCM within an LRU memory budget (`VCS_SFXMOD_BUDGET_MB`, default 96 MB).
//   - Intercepts voice key-on / key-off / pitch / pan / volume in `vcs_sound.cpp::Engine::voiceBlock`,
//     suppresses the replaced SPU2 voice's KON, reports `isVoicePlaying(v)`, and mixes active mod voices
//     into the 48 kHz stereo stream before `ps2AudioPush`.
//
// Scope note: `PS2X_IOP=1` (legacy emulated IOP fallback) is intentionally left unmodified as the
// authentic reference audio path and does not run `vcs_sfxmod`.
//
// VCS_SFXMOD=0 disables completely. Control command: `sfxmod [status|list]`.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace vcs::sfxmod
{
    struct ModSource
    {
        std::string name;
        std::filesystem::path root;
        int priority = 50;
    };

    struct DecodedPcm
    {
        uint32_t sampleRate = 48000;
        uint32_t channels = 1; // 1 (mono) or 2 (interleaved stereo)
        std::vector<float> samples; // normalized -1..+1
        bool hasLoop = false;
        uint32_t loopStart = 0;
        uint32_t loopEnd = 0;
        size_t bytes() const { return samples.size() * sizeof(float); }
    };

    struct Stats
    {
        size_t mappedSounds = 0;
        size_t cachedSounds = 0;
        size_t cachedBytes = 0;
        size_t budgetBytes = 0;
        uint64_t plays = 0;
        bool enabled = true;
    };

    // Pure helpers (unit-tested in selftest.cpp):
    // Parses a relative path like `Bank_003/sound_001.wav` or `sound_0x125.ogg` into (bank, soundId).
    // Returns true if matched; for direct global IDs, `outBank` is -1 and `outSoundId` is the global ID;
    // for bank-relative names, `outBank >= 0` and `outSoundId` is the local index within that bank.
    bool parseSoundFileSpec(const std::filesystem::path &relPath, int32_t &outBank, int32_t &outSoundId);

    // Decodes a `.wav`, `.ogg`, or `.mp3` memory buffer to float PCM + applies optional RMS loudness cap.
    std::shared_ptr<DecodedPcm> decodeAudioBytes(const std::string &extLower, const std::vector<uint8_t> &bytes,
                                                 bool applyRmsCap = true);

    // Rebuilds the override map from active mods (called by modloader.cpp::apply()).
    void setActiveMods(const std::vector<ModSource> &mods);

    // Registers an in-memory decoded override directly for a global sound ID (used by unit tests).
    void setInMemoryOverride(int32_t globalSoundId, std::shared_ptr<DecodedPcm> pcm);

    // Clears all overrides and stops all active mod voices.
    void clear();

    // Native sound driver hooks (`src/game/vcs_sound.cpp`):
    // Called on key-off bitmask for core 0 or 1.
    void onKeyOff(uint32_t core, uint32_t mask);

    // Called per voice (`0..43`) during `voiceBlock`. Returns true if this voice is handled by a mod
    // (caller should suppress SPU2 KON for this voice).
    bool onVoiceUpdate(uint32_t voice, int32_t soundId, int32_t bank, uint32_t discRateHz,
                       int32_t rateHz, int32_t volume, int32_t pan, float sfxMasterScale, bool keyOn);

    // True if voice `v` is currently playing a mod sample (used by `voicePlaying`).
    bool isVoicePlaying(uint32_t voice);

    // Mixes active mod voices into `spuStereo` -> `outStereo` (`frames` stereo int16 samples at 48 kHz).
    // Returns true if any mod audio was mixed (false means `spuStereo` can be forwarded unmodified).
    bool mixInto(const int16_t *spuStereo, int16_t *outStereo, uint32_t frames);

    // Registers the `sfxmod` control command.
    void installControlCommand();

    Stats stats();
} // namespace vcs::sfxmod
