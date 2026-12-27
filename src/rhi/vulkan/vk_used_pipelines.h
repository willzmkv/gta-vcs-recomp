// [gta-recomp][sa] The pipelines a session used, kept for the next one (docs/PERFORMANCE.md "Pipelines made ahead").
//
// VkPipelineCache only makes creating a pipeline cheap, and only for the same driver: the first draw with a new state
// still waits for it, up to ~7 ms after a driver or game update. This list holds what the pipelines are made from - the
// shaders' SPIR-V and the state - so the device makes them on threads of its own while the game loads. Next to the
// pipeline cache: vk_pipelines_used.bin. No Vulkan calls here (debug/selftest.cpp checks it without a GPU).
#pragma once

#include "rhi/rhi.h"
#include "util/crc32.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace rhi::vkused
{
    inline constexpr uint32_t kMagic = 0x50534356u, kVersion = 1u; // "VCSP"
    inline constexpr uint32_t kMaxPipelines = 1024u, kMaxShaders = 512u, kMaxShaderBytes = 4u << 20, kMaxAttributes = 16u;
    inline constexpr uint8_t kMaxAge = 20u; // sessions a pipeline stays without being used

    struct Shader
    {
        uint64_t hash = 0;
        std::vector<char> code;
    };
    struct Entry
    {
        uint32_t vs = 0, ps = 0; // into List::shaders
        PipelineDesc desc;       // without the shaders and names
        uint32_t color = 0, depth = 0, samples = 1; // VkFormat, VkFormat, VkSampleCountFlagBits
        uint8_t age = 0;
    };
    struct List
    {
        std::vector<Shader> shaders;
        std::vector<Entry> entries;
    };

    inline uint64_t hashOf(const void *data, size_t size)
    {
        uint64_t h = 0xCBF29CE484222325ull; // FNV-1a
        const auto *p = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < size; ++i)
            h = (h ^ p[i]) * 0x100000001B3ull;
        return h;
    }

    // Everything a VkPipeline is made from, as bytes: two pipelines are the same when these are. `depthState`: also the
    // depth test (part of the pipeline only without dynamic depth state).
    inline std::string keyOf(uint64_t vs, uint64_t ps, const PipelineDesc &d, uint32_t color, uint32_t depth, uint32_t samples,
                             bool depthState)
    {
        std::string key;
        const auto put = [&key](auto v) {
            static_assert(std::is_trivially_copyable_v<decltype(v)>);
            char bytes[sizeof(v)];
            std::memcpy(bytes, &v, sizeof(v));
            key.append(bytes, sizeof(v));
        };
        put(vs);
        put(ps);
        put(color);
        put(depth);
        put(samples);
        put(d.stride);
        put(d.instanceStride);
        for (const uint8_t b : {static_cast<uint8_t>(d.topology), static_cast<uint8_t>(d.blend.enable), static_cast<uint8_t>(d.blend.srcColor),
                                static_cast<uint8_t>(d.blend.dstColor), static_cast<uint8_t>(d.blend.colorOp),
                                static_cast<uint8_t>(d.blend.srcAlpha), static_cast<uint8_t>(d.blend.dstAlpha),
                                static_cast<uint8_t>(d.blend.alphaOp), d.blend.writeMask, static_cast<uint8_t>(d.blend.alphaToCoverage),
                                static_cast<uint8_t>(d.scissor), static_cast<uint8_t>(d.depthClip), static_cast<uint8_t>(d.bindless),
                                static_cast<uint8_t>(depthState && d.depth.test), static_cast<uint8_t>(depthState && d.depth.write),
                                static_cast<uint8_t>(depthState ? d.depth.func : Compare::Never)})
            put(b);
        for (const VertexAttribute &a : d.attributes)
        {
            put(a.offset);
            put(a.inputSlot);
            put(static_cast<uint8_t>(a.format));
            put(static_cast<uint8_t>(a.instanceRate));
        }
        return key;
    }

    // The file: magic, version, the card's ids, shaders, pipelines, CRC-32 of all before it. (Written and read by the
    // same machine: its own byte order.)
    inline std::vector<char> write(const List &list, uint32_t vendor, uint32_t device)
    {
        std::vector<char> out;
        const auto put = [&out](auto v) {
            const size_t at = out.size();
            out.resize(at + sizeof(v));
            std::memcpy(out.data() + at, &v, sizeof(v));
        };
        for (const uint32_t v : {kMagic, kVersion, vendor, device, static_cast<uint32_t>(list.shaders.size()),
                                 static_cast<uint32_t>(list.entries.size())})
            put(v);
        for (const Shader &s : list.shaders)
        {
            put(static_cast<uint32_t>(s.code.size()));
            out.insert(out.end(), s.code.begin(), s.code.end());
        }
        for (const Entry &e : list.entries)
        {
            const PipelineDesc &d = e.desc;
            for (const uint32_t v : {e.vs, e.ps, e.color, e.depth, e.samples, d.stride, d.instanceStride})
                put(v);
            for (const uint8_t b : {e.age, static_cast<uint8_t>(d.topology), static_cast<uint8_t>(d.blend.enable),
                                    static_cast<uint8_t>(d.blend.srcColor), static_cast<uint8_t>(d.blend.dstColor),
                                    static_cast<uint8_t>(d.blend.colorOp), static_cast<uint8_t>(d.blend.srcAlpha),
                                    static_cast<uint8_t>(d.blend.dstAlpha), static_cast<uint8_t>(d.blend.alphaOp), d.blend.writeMask,
                                    static_cast<uint8_t>(d.blend.alphaToCoverage), static_cast<uint8_t>(d.scissor),
                                    static_cast<uint8_t>(d.depthClip), static_cast<uint8_t>(d.bindless), static_cast<uint8_t>(d.depth.test),
                                    static_cast<uint8_t>(d.depth.write), static_cast<uint8_t>(d.depth.func),
                                    static_cast<uint8_t>(d.attributes.size())})
                put(b);
            for (const VertexAttribute &a : d.attributes)
            {
                put(a.offset);
                put(static_cast<uint8_t>(a.inputSlot));
                put(static_cast<uint8_t>(a.format));
                put(static_cast<uint8_t>(a.instanceRate));
            }
        }
        put(vcs_util::crc32(reinterpret_cast<const uint8_t *>(out.data()), out.size()));
        return out;
    }

    // False (and an empty list): damaged, of another version or another card.
    inline bool read(const std::vector<char> &in, uint32_t vendor, uint32_t device, List &list)
    {
        list = {};
        if (in.size() < 28u)
            return false;
        const size_t end = in.size() - 4u;
        uint32_t crc;
        std::memcpy(&crc, in.data() + end, 4);
        if (crc != vcs_util::crc32(reinterpret_cast<const uint8_t *>(in.data()), end))
            return false;
        size_t at = 0;
        bool good = true;
        const auto get = [&](auto &v) {
            if (!good || end - at < sizeof(v))
            {
                good = false;
                v = {};
                return;
            }
            std::memcpy(&v, in.data() + at, sizeof(v));
            at += sizeof(v);
        };
        uint32_t head[6];
        for (uint32_t &v : head)
            get(v);
        if (head[0] != kMagic || head[1] != kVersion || head[2] != vendor || head[3] != device || head[4] > kMaxShaders ||
            head[5] > kMaxPipelines)
            return false;
        List read;
        for (uint32_t i = 0; i < head[4] && good; ++i)
        {
            uint32_t size = 0;
            get(size);
            if (!good || size < 20u || size % 4u || size > kMaxShaderBytes || end - at < size)
                return false;
            Shader s;
            s.code.assign(in.begin() + static_cast<std::ptrdiff_t>(at), in.begin() + static_cast<std::ptrdiff_t>(at + size));
            s.hash = hashOf(s.code.data(), size);
            at += size;
            read.shaders.push_back(std::move(s));
        }
        for (uint32_t i = 0; i < head[5] && good; ++i)
        {
            Entry e;
            PipelineDesc &d = e.desc;
            for (uint32_t *v : {&e.vs, &e.ps, &e.color, &e.depth, &e.samples, &d.stride, &d.instanceStride})
                get(*v);
            uint8_t b[18];
            for (uint8_t &v : b)
                get(v);
            const auto factor = [](uint8_t v) { return v <= static_cast<uint8_t>(BlendFactor::DstColor); };
            const auto op = [](uint8_t v) { return v <= static_cast<uint8_t>(BlendOp::Max); };
            if (!good || e.vs >= read.shaders.size() || e.ps >= read.shaders.size() || b[1] > static_cast<uint8_t>(Topology::Points) ||
                !factor(b[3]) || !factor(b[4]) || !op(b[5]) || !factor(b[6]) || !factor(b[7]) || !op(b[8]) ||
                b[16] > static_cast<uint8_t>(Compare::Always) || b[17] > kMaxAttributes || !e.samples || e.samples > 64u ||
                (e.samples & (e.samples - 1u)))
                return false;
            e.age = b[0];
            d.topology = static_cast<Topology>(b[1]);
            d.blend.enable = b[2] != 0;
            d.blend.srcColor = static_cast<BlendFactor>(b[3]);
            d.blend.dstColor = static_cast<BlendFactor>(b[4]);
            d.blend.colorOp = static_cast<BlendOp>(b[5]);
            d.blend.srcAlpha = static_cast<BlendFactor>(b[6]);
            d.blend.dstAlpha = static_cast<BlendFactor>(b[7]);
            d.blend.alphaOp = static_cast<BlendOp>(b[8]);
            d.blend.writeMask = b[9];
            d.blend.alphaToCoverage = b[10] != 0;
            d.scissor = b[11] != 0;
            d.depthClip = b[12] != 0;
            d.bindless = b[13] != 0;
            d.depth.test = b[14] != 0;
            d.depth.write = b[15] != 0;
            d.depth.func = static_cast<Compare>(b[16]);
            for (uint32_t k = 0; k < b[17]; ++k)
            {
                VertexAttribute a;
                uint8_t slot = 0, format = 0, instance = 0;
                get(a.offset);
                get(slot);
                get(format);
                get(instance);
                if (!good || slot >= 2u || format > static_cast<uint8_t>(VertexFormat::UInt1))
                    return false;
                a.inputSlot = slot;
                a.format = static_cast<VertexFormat>(format);
                a.instanceRate = instance != 0;
                d.attributes.push_back(a);
            }
            read.entries.push_back(std::move(e));
        }
        if (!good || at != end)
            return false;
        list = std::move(read);
        return true;
    }

    // The list being made: this session's pipelines and, for a while, those of earlier ones it has not used.
    class Used
    {
    public:
        // this session's: `vs` / `ps` their code (kept by the caller)
        void add(const std::string &key, const PipelineDesc &desc, uint32_t color, uint32_t depth, uint32_t samples)
        {
            Item &item = m_items[key];
            item.desc = desc;
            item.color = color;
            item.depth = depth;
            item.samples = samples;
        }
        bool has(const std::string &key) const { return m_items.count(key) != 0; }

        // with `earlier`'s that are not in it yet, a session older when `ended`
        List list(const List &earlier, bool depthState, bool ended) const
        {
            List out;
            std::unordered_map<uint64_t, uint32_t> at;
            const auto shader = [&](const void *data, size_t size, uint64_t hash) {
                const auto [it, fresh] = at.try_emplace(hash, static_cast<uint32_t>(out.shaders.size()));
                if (fresh)
                    out.shaders.push_back({hash, std::vector<char>(static_cast<const char *>(data), static_cast<const char *>(data) + size)});
                return it->second;
            };
            for (const auto &[key, item] : m_items)
            {
                if (out.entries.size() >= kMaxPipelines || out.shaders.size() + 2u > kMaxShaders)
                    break;
                Entry e;
                const ShaderCode v = item.desc.vertex, p = item.desc.pixel;
                e.vs = shader(v.data, v.size, hashOf(v.data, v.size));
                e.ps = shader(p.data, p.size, hashOf(p.data, p.size));
                e.desc = item.desc;
                e.color = item.color;
                e.depth = item.depth;
                e.samples = item.samples;
                out.entries.push_back(std::move(e));
            }
            for (const Entry &old : earlier.entries)
            {
                const Shader &v = earlier.shaders[old.vs], &p = earlier.shaders[old.ps];
                if (has(keyOf(v.hash, p.hash, old.desc, old.color, old.depth, old.samples, depthState)) || (ended && old.age >= kMaxAge) ||
                    out.entries.size() >= kMaxPipelines || out.shaders.size() + 2u > kMaxShaders)
                    continue;
                Entry e = old;
                e.age = static_cast<uint8_t>(old.age + (ended ? 1u : 0u));
                e.vs = shader(v.code.data(), v.code.size(), v.hash);
                e.ps = shader(p.code.data(), p.code.size(), p.hash);
                out.entries.push_back(std::move(e));
            }
            return out;
        }

    private:
        struct Item
        {
            PipelineDesc desc;
            uint32_t color = 0, depth = 0, samples = 1;
        };
        std::unordered_map<std::string, Item> m_items;
    };
} // namespace rhi::vkused
