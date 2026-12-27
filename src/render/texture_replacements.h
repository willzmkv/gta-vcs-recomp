// PCSX2-named texture packs (DDS and PNG). Index and requests: GS stage; loading: one worker; GPU upload: main thread.
#pragma once

#include "rhi/rhi.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace render
{
    struct TextureHash128
    {
        uint64_t lo = 0;
        uint64_t hi = 0;
        bool operator==(const TextureHash128 &) const = default;
    };

    uint64_t textureHash(const void *data, size_t bytes);
    TextureHash128 textureHash128(const void *data, size_t bytes);

    struct ReplacementImage
    {
        uint32_t id = 0, width = 0, height = 0;
        std::vector<uint32_t> pixels; // PNG: level 0, unmodified RGBA8 (PCSX2 packs keep GS alpha: 128 = opaque)
        // DDS: the file's levels as stored (RGBA8, BGRA8 or block-compressed), level 0 first, nothing decoded
        rhi::Format format = rhi::Format::RGBA8;
        std::vector<uint8_t> levels;
        std::vector<size_t> levelOffsets; // into `levels`, one per level
        bool dds() const { return !levelOffsets.empty(); }
        // its texture's size on the GPU: a DDS's own levels (level 0 alone without a chain), a PNG's chain made by the GPU
        size_t gpuBytes(bool mipChain) const;
    };

    class TextureReplacements
    {
    public:
        // Where replacements come from: a pack folder (a PCSX2 SLUS-21590 folder, its replacements/, or a mod's folder:
        // every PCSX2-named .dds / .png under it, `dumps/` folders aside). A name in several: the highest priority.
        struct Source
        {
            std::filesystem::path path;
            int priority = 50;
            std::string name; // for the log
        };

        // [vcs][sa] Name-resolved replacements (vcs_texmod): disc .xtx texture hashes mapped to loose mod images
        // (e.g. `admiral.txd/body.png` or `body.png`). `scaleAlpha` converts standard 0..255 PNG alpha to GS 0..128.
        struct NamedEntry
        {
            uint64_t pixels = 0;
            uint64_t palette = 0;
            uint32_t bits = 0;
            std::filesystem::path path;
            int priority = 50;
            bool scaleAlpha = true;
        };

        TextureReplacements(); // VCS_TEXTURE_REPLACEMENTS=1 + VCS_TEXTURE_PACK, or nothing
        explicit TextureReplacements(const std::vector<Source> &sources); // indexes them on the calling thread
        TextureReplacements(const std::vector<Source> &sources, const std::vector<NamedEntry> &namedEntries);
        ~TextureReplacements();
        TextureReplacements(const TextureReplacements &) = delete;
        TextureReplacements &operator=(const TextureReplacements &) = delete;

        bool candidate(uint32_t bits) const;
        uint32_t find(uint64_t pixels, uint64_t palette, uint32_t bits);
        void request(uint32_t id);
        std::vector<std::shared_ptr<const ReplacementImage>> takeReady();
        size_t budget() const;
        // Whether the device can make block-compressed textures (rhi::Device::blockCompression): set before the first
        // request; without it a block-compressed DDS keeps the original texture.
        void setBlockCompression(bool supported);
        // The card's memory (rhi::Device::videoMemory): the cache becomes 35 % of it, 512 MiB to 4 GiB (VCS_TEXTURE_CACHE_MB
        // wins; 0: unknown, kept)
        void setVideoMemory(uint64_t bytes);
        // per source (in the order given): the names it supplies, after priorities
        const std::vector<size_t> &perSource() const;
        static constexpr uint64_t key(uint32_t id) { return 0xFFFF545800000000ull | id; }
        static constexpr bool isKey(uint64_t key) { return (key & 0xFFFFFFFF00000000ull) == 0xFFFF545800000000ull; }

    private:
        void index(const std::vector<Source> &sources, const std::vector<NamedEntry> &namedEntries = {});
        struct Impl;
        std::unique_ptr<Impl> m;
    };
}
