// [vcs][sa] Gameplay recording encoder interface (used by vcs_record.cpp & vcs_record_ffmpeg.cpp).
// Video frames are RGBA8 rows top-down at config.width x config.height; audio is 48 kHz interleaved 16-bit stereo.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace vcs::record
{
    struct EncoderConfig
    {
        std::string path; // output .mp4
        int width = 0, height = 0, fps = 30;
        int videoKbps = 12000;
        int audioKbps = 160;
        std::string ffmpeg; // path to ffmpeg executable
    };

    class Encoder
    {
    public:
        virtual ~Encoder() = default;
        virtual const char *name() const = 0;
        virtual bool start(const EncoderConfig &config, std::string &error) = 0;
        virtual bool video(const uint8_t *rgba, uint32_t rowPitch, int64_t frame) = 0;
        virtual void audio(const int16_t *stereo, uint32_t frames, int64_t at) = 0;
        virtual bool finish(int64_t endFrame, std::string &error) = 0;
    };

    constexpr int kAudioRate = 48000;

    std::unique_ptr<Encoder> makeFfmpegEncoder();
    // Locate ffmpeg via VCS_RECORD_FFMPEG or PATH; empty string if not found.
    std::string findFfmpeg();
} // namespace vcs::record
