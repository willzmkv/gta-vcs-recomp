// Shared GPU-driven WorldArena data layouts, coalescing free-list, and triangle-strip expansion helpers.
#pragma once

#include <stddef.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace render
{
    struct alignas(16) GpuChunkMeta
    {
        float boundingSphere[4]; // xyz center, radius
        float aabbMin[3];
        uint32_t texSlot;        // Set 1 gBindlessTextures index (0 = dummy/null)
        float aabbMax[3];
        uint32_t samplerSlot;    // Set 1 gBindlessSamplers index (0..15)
        uint32_t firstIndex;     // first uint32_t index in m_worldIb
        uint32_t indexCount;     // triangle list index count
        int32_t baseVertex;      // first WorldIn vertex index in m_worldVb
        uint32_t flags;          // bit 0: hasTex, bit 1: opaque, bit 2: alphaTest
    };
    static_assert(sizeof(GpuChunkMeta) == 64u);
    static_assert(alignof(GpuChunkMeta) == 16u);

    struct alignas(16) GpuWorldConstants
    {
        float nat[15][4];        // VS window/uv/col/fog/clip matrices (240 B)
        float nat31[4];          // xyoffset.xy, zscale, 0
        int32_t tmeTfxTccFst[4];
        int32_t linearIipFgeAte[4];
        int32_t atstArefAfailRt[4];
        int32_t texSizeWrap[4];
        int32_t region[4];
        int32_t blendCPremul[4];
        float texScaleFilter[4]; // xy: replacement tex scale (tw->actual), z: filterDest.z, w: s.fix scalar
        float fogColor[4];       // rgb 0..255, a: mipBias (hardware sampler LOD bias, SampleBias)
    };
    static_assert(sizeof(GpuWorldConstants) == 384u && (sizeof(GpuWorldConstants) % 16u) == 0u);
    static_assert(alignof(GpuWorldConstants) == 16u);

    struct GpuDrawIndexedArgs
    {
        uint32_t indexCount = 0;
        uint32_t instanceCount = 0;
        uint32_t firstIndex = 0;
        int32_t baseVertex = 0;
        uint32_t startInstance = 0;
    };
    static_assert(sizeof(GpuDrawIndexedArgs) == 20u);

    struct alignas(16) GpuCullCandidate
    {
        uint32_t chunkId = 0;
        uint32_t visSlot = 0;
        uint32_t bucketId = 0;
        uint32_t flags = 0;
    };
    static_assert(sizeof(GpuCullCandidate) == 16u);

    struct alignas(16) GpuHiZParams
    {
        uint32_t srcWidth = 0;
        uint32_t srcHeight = 0;
        uint32_t dstWidth = 0;
        uint32_t dstHeight = 0;
    };
    static_assert(sizeof(GpuHiZParams) == 16u);

    struct alignas(16) GpuCullParams
    {
        float screenParams[4]{};   // targetW, targetH, pixelCentreOffset, 0
        float hizDims[4]{};        // hizW, hizH, maxMip, depthBias
        uint32_t counts[4]{};      // candCount, retryCapacity, flags, bucketCount
        uint32_t bucketArgBase[16]{};
    };
    static_assert(sizeof(GpuCullParams) == 112u);

    inline uint32_t calcMipLevels(uint32_t width, uint32_t height)
    {
        uint32_t mips = 1u;
        for (uint32_t s = width > height ? width : height; s > 1u; s >>= 1u)
            ++mips;
        return mips;
    }

    // First-fit free-list allocator over [0, capacity) with sorted neighbor coalescing and frame-deferred reclaim.
    class ArenaFreeList
    {
    public:
        struct Block
        {
            uint32_t offset = 0;
            uint32_t count = 0;
        };

        void init(uint32_t totalCapacity)
        {
            m_capacity = totalCapacity;
            m_free.clear();
            m_pending.clear();
            if (totalCapacity > 0u)
                m_free.push_back({0u, totalCapacity});
        }

        void growCapacity(uint32_t newCapacity)
        {
            if (newCapacity <= m_capacity)
                return;
            const uint32_t oldCap = m_capacity;
            const uint32_t added = newCapacity - oldCap;
            m_capacity = newCapacity;
            insertFreeBlock(oldCap, added);
        }

        bool allocate(uint32_t count, uint32_t &outOffset)
        {
            if (count == 0u)
            {
                outOffset = 0u;
                return true;
            }
            for (size_t i = 0; i < m_free.size(); ++i)
            {
                if (m_free[i].count >= count)
                {
                    outOffset = m_free[i].offset;
                    if (m_free[i].count == count)
                    {
                        m_free.erase(m_free.begin() + static_cast<ptrdiff_t>(i));
                    }
                    else
                    {
                        m_free[i].offset += count;
                        m_free[i].count -= count;
                    }
                    return true;
                }
            }
            return false;
        }

        void deferFree(uint32_t offset, uint32_t count, uint64_t retireSerial)
        {
            if (count == 0u || offset > m_capacity || count > m_capacity - offset)
                return;
            m_pending.push_back({offset, count, retireSerial});
        }

        void reclaim(uint64_t currentSerial, uint32_t deferFrames = 3u)
        {
            size_t write = 0u;
            for (size_t i = 0; i < m_pending.size(); ++i)
            {
                const Pending &p = m_pending[i];
                if (currentSerial >= p.retireSerial && (currentSerial - p.retireSerial) >= deferFrames)
                    insertFreeBlock(p.offset, p.count);
                else
                    m_pending[write++] = p;
            }
            m_pending.resize(write);
        }

        size_t freeBlocks() const { return m_free.size(); }
        size_t pendingCount() const { return m_pending.size(); }
        uint32_t capacity() const { return m_capacity; }

        uint32_t allocatedCount() const
        {
            uint64_t freeSum = 0u;
            for (const Block &b : m_free)
                freeSum += b.count;
            return freeSum >= m_capacity ? 0u : static_cast<uint32_t>(m_capacity - freeSum);
        }

        uint32_t utilizationPercent() const
        {
            if (m_capacity == 0u)
                return 0u;
            return static_cast<uint32_t>((uint64_t(allocatedCount()) * 100ull) / m_capacity);
        }

        uint32_t trailingFreeCount() const
        {
            if (m_free.empty())
                return 0u;
            const Block &last = m_free.back();
            return (uint64_t(last.offset) + last.count == m_capacity) ? last.count : 0u;
        }

        const std::vector<Block> &blocks() const { return m_free; }

    private:
        struct Pending
        {
            uint32_t offset = 0;
            uint32_t count = 0;
            uint64_t retireSerial = 0;
        };

        void insertFreeBlock(uint32_t offset, uint32_t count)
        {
            if (count == 0u || offset > m_capacity || count > m_capacity - offset)
                return;
            auto it = std::lower_bound(m_free.begin(), m_free.end(), offset,
                                       [](const Block &b, uint32_t off) { return b.offset < off; });
            if ((it != m_free.begin() && uint64_t(std::prev(it)->offset) + std::prev(it)->count > offset) ||
                (it != m_free.end() && uint64_t(offset) + count > it->offset))
                return;
            const bool mergeLeft = (it != m_free.begin()) &&
                                   (uint64_t(std::prev(it)->offset) + std::prev(it)->count == offset);
            const bool mergeRight = (it != m_free.end()) &&
                                    (uint64_t(offset) + count == it->offset);
            if (mergeLeft && mergeRight)
            {
                auto prev = std::prev(it);
                prev->count += count + it->count;
                m_free.erase(it);
            }
            else if (mergeLeft)
            {
                std::prev(it)->count += count;
            }
            else if (mergeRight)
            {
                it->offset = offset;
                it->count += count;
            }
            else
            {
                m_free.insert(it, Block{offset, count});
            }
        }

        uint32_t m_capacity = 0;
        std::vector<Block> m_free;
        std::vector<Pending> m_pending;
    };

    // Expands a 32-byte WorldIn triangle strip into a triangle list, filtering degenerate strip-restart triangles,
    // computing local AABB / bounding sphere, and optionally recording prefix index counts per strip vertex length.
    inline void buildWorldStripIndices(const void *worldVertices32B, uint32_t vertCount,
                                       std::vector<uint32_t> &outIndices,
                                       std::vector<uint32_t> *outPrefixCounts,
                                       float outAabbMin[3], float outAabbMax[3], float outSphere[4])
    {
        outIndices.clear();
        if (outPrefixCounts)
            outPrefixCounts->assign(size_t(vertCount) + 1u, 0u);
        if (!worldVertices32B || vertCount == 0u)
        {
            outAabbMin[0] = outAabbMin[1] = outAabbMin[2] = 0.0f;
            outAabbMax[0] = outAabbMax[1] = outAabbMax[2] = 0.0f;
            outSphere[0] = outSphere[1] = outSphere[2] = outSphere[3] = 0.0f;
            return;
        }

        const auto *bytes = static_cast<const uint8_t *>(worldVertices32B);
        float minP[3]{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                      std::numeric_limits<float>::max()};
        float maxP[3]{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                      std::numeric_limits<float>::lowest()};

        for (uint32_t i = 0u; i < vertCount; ++i)
        {
            float pos[3];
            std::memcpy(pos, bytes + size_t(i) * 32u, sizeof(pos));
            for (int k = 0; k < 3; ++k)
            {
                minP[k] = std::min(minP[k], pos[k]);
                maxP[k] = std::max(maxP[k], pos[k]);
            }
        }

        for (int k = 0; k < 3; ++k)
        {
            outAabbMin[k] = minP[k];
            outAabbMax[k] = maxP[k];
        }

        const float cx = 0.5f * (minP[0] + maxP[0]);
        const float cy = 0.5f * (minP[1] + maxP[1]);
        const float cz = 0.5f * (minP[2] + maxP[2]);
        float maxDistSq = 0.0f;
        for (uint32_t i = 0u; i < vertCount; ++i)
        {
            float pos[3];
            std::memcpy(pos, bytes + size_t(i) * 32u, sizeof(pos));
            const float dx = pos[0] - cx;
            const float dy = pos[1] - cy;
            const float dz = pos[2] - cz;
            maxDistSq = std::max(maxDistSq, dx * dx + dy * dy + dz * dz);
        }
        outSphere[0] = cx;
        outSphere[1] = cy;
        outSphere[2] = cz;
        outSphere[3] = std::sqrt(maxDistSq);

        if (vertCount >= 3u)
        {
            outIndices.reserve(size_t(vertCount - 2u) * 3u);
            for (uint32_t t = 0u; t + 2u < vertCount; ++t)
            {
                const uint8_t *posA = bytes + size_t(t) * 32u;
                const uint8_t *posB = bytes + size_t(t + 1u) * 32u;
                const uint8_t *posC = bytes + size_t(t + 2u) * 32u;
                if (std::memcmp(posA, posB, 12u) != 0 &&
                    std::memcmp(posB, posC, 12u) != 0 &&
                    std::memcmp(posA, posC, 12u) != 0)
                {
                    if ((t & 1u) != 0u)
                    {
                        outIndices.push_back(t + 1u);
                        outIndices.push_back(t);
                        outIndices.push_back(t + 2u);
                    }
                    else
                    {
                        outIndices.push_back(t);
                        outIndices.push_back(t + 1u);
                        outIndices.push_back(t + 2u);
                    }
                }
                if (outPrefixCounts)
                    (*outPrefixCounts)[t + 3u] = static_cast<uint32_t>(outIndices.size());
            }
        }
    }

    // The runs of elements in [0, n) that changed (same(k) false), as upload(first, count). Two runs with at most `maxGap`
    // unchanged elements between them are joined: a few bytes too many cost less than one more copy command.
    template <typename Same, typename Upload>
    void forEachDirtySpan(uint32_t n, uint32_t maxGap, Same &&same, Upload &&upload)
    {
        uint32_t i = 0u;
        while (i < n)
        {
            if (same(i))
            {
                ++i;
                continue;
            }
            uint32_t end = i + 1u; // one past the last changed element found
            for (uint32_t k = end; k < n && k - end <= maxGap; ++k)
                if (!same(k))
                    end = k + 1u;
            upload(i, end - i);
            i = end;
        }
    }
}
