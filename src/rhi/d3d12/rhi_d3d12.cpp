// D3D12 backend of rhi.h (feature level 11_0). The only file that includes d3d12 headers. The player's choice for the
// main thread's per-draw cost (docs/DECISIONS.md 2026-11-04): AMD's D3D11 driver validates and tracks every draw on
// the calling thread; here a draw is a few root arguments and a pipeline switch, recorded into a command list.
//
// Built as rhi_vulkan.cpp is (an explicit API behind the same D3D11-shaped interface), with D3D11's shaders (the DXBC
// fxc makes runs on D3D12 as it is):
// - one root signature for every pipeline: b0..b3 as root constant buffer views (vertex + pixel), t0..t7 and s0..s7
//   as two descriptor tables (pixel), the tables copied into shader-visible heaps when the bindings change;
// - dynamic buffers keep their contents on the CPU and get a slice of the frame's upload ring at their first use after
//   an update (D3D11's WRITE_DISCARD); static ones live in GPU memory, their first contents copied by the set-up
//   commands, which run before the frame's own;
// - pipelines are made per target format / depth format / sample count at the first draw that needs one;
// - textures carry their resource state; a pass's targets go into target states for the pass and back after;
// - generateMips is a draw per level (D3D12 has no GenerateMips);
// - textures made on other threads (freeThreadedCreation) stage their contents in an upload buffer of their own; the
//   owner records the copies into the set-up commands at its next submit;
// - Dear ImGui is drawn through the RHI by render::UiRenderer, as with Vulkan.
#include "rhi/rhi.h"
#include "rhi/fsr.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include "fidelityfx/api/include/dx12/ffx_api_dx12.h"
#ifdef DeviceCapabilities
#undef DeviceCapabilities
#endif

#include <stddef.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cfloat>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace rhi
{
    namespace
    {
        constexpr UINT kFrames = 2;      // frames in flight
        constexpr UINT kBackbuffers = 3; // flip model
        constexpr DXGI_FORMAT kBackbufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        constexpr uint32_t kUniformSlots = 4; // cbuffer b0..b3 (as rhi_vulkan.cpp)
        constexpr uint32_t kTextureSlots = 8; // t0..t7 / s0..s7 (beginPass unbinds 8, as rhi_d3d11.cpp)
        constexpr uint32_t kStorageSlots = 4; // t8..t11, u0..u3, u8..u11, compute t0..t3 / s0..s3
        constexpr UINT64 kRingChunk = 8ull << 20;
        constexpr UINT kViewsPerFrame = 131072; // shader-visible SRV descriptors a frame (tables of 8, cached per frame)
        constexpr UINT kPersistTables = 16384;  // [gta-recomp] persistent single-texture SRV tables across frames (#113)
        constexpr UINT kMaxBindless = 4096;     // Set 1 bindless texture array size (slot 0 = null)
        constexpr UINT kBindlessSrvBase = kViewsPerFrame * kFrames + kPersistTables * kTextureSlots;
        constexpr UINT kSamplerHeap = 2048;     // the most a shader-visible sampler heap may hold
        constexpr UINT kBindlessSamplers = 16;  // Set 1 bindless samplers (s0[16], space1) at tail of sampler heap
        constexpr UINT kBindlessSamplerBase = kSamplerHeap - kBindlessSamplers;
        constexpr UINT kRootTextures = kUniformSlots, kRootSamplers = kUniformSlots + 1;
        constexpr UINT kRootGfxStorage = kUniformSlots + 2;
        constexpr UINT kRootBindlessSrv = kUniformSlots + 3, kRootBindlessSamplers = kUniformSlots + 4;

        bool persistTables()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_D3D12_PERSIST_TABLES");
                return !(e && e[0] == '0');
            }();
            return on;
        }

        UINT64 alignUp(UINT64 v, UINT64 a) { return (v + a - 1) & ~(a - 1); }

        // PS2X_RHI_STATS=1: per-frame counts every 5 s (what a frame asks of the GPU and of the driver)
        struct Stats
        {
            std::atomic<uint64_t> frames{0}, draws{0}, barriers{0}, barrierCalls{0}, passes{0}, psos{0}, textures{0}, buffers{0},
                tables{0}, uploads{0}, uploadBytes{0}, waits{0};
        } g_stats;
        bool statsOn()
        {
            static const bool on = std::getenv("PS2X_RHI_STATS") && std::getenv("PS2X_RHI_STATS")[0] != '0';
            return on;
        }

        // PS2X_HOST_SPIKES=<ms> (as rhi_vulkan.cpp): a frame of the main thread longer than that, with where its D3D12 time
        // went - pipelines compiled, textures / buffers / memory made, waits for the GPU, the present
        double spikeMs()
        {
            static const double ms = std::getenv("PS2X_HOST_SPIKES") ? std::atof(std::getenv("PS2X_HOST_SPIKES")) : 0.0;
            return ms;
        }
        bool directRing()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_RHI_DIRECT_RING");
                return !(e && e[0] == '0');
            }();
            return on;
        }
        bool stateOpt()
        {
            static const bool on = [] {
                const char *e = std::getenv("PS2X_D3D12_STATE_OPT");
                return !(e && e[0] == '0');
            }();
            return on;
        }
        struct Spans
        {
            double pso = 0, texture = 0, buffer = 0, memory = 0, wait = 0, present = 0, collect = 0;
            uint32_t psos = 0, textures = 0, buffers = 0, memories = 0, waits = 0, flushes = 0, collected = 0;
        };
        thread_local Spans t_spans; // the owner's (helper threads' textures are not its time)
        struct Span
        {
            double &to;
            std::chrono::steady_clock::time_point start;
            bool active;
            explicit Span(double &t)
                : to(t), start(spikeMs() > 0.0 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}),
                  active(spikeMs() > 0.0)
            {
            }
            ~Span()
            {
                if (active)
                    to += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            }
        };

        DXGI_FORMAT resourceFormat(Format f)
        {
            switch (f)
            {
            case Format::RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case Format::R32F: return DXGI_FORMAT_R32_FLOAT;
            case Format::RG16F: return DXGI_FORMAT_R16G16_FLOAT;
            case Format::D32F: return DXGI_FORMAT_R32_TYPELESS; // DSV D32_FLOAT, SRV R32_FLOAT
            case Format::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
            case Format::BC1: return DXGI_FORMAT_BC1_UNORM;
            case Format::BC2: return DXGI_FORMAT_BC2_UNORM;
            case Format::BC3: return DXGI_FORMAT_BC3_UNORM;
            case Format::BC4: return DXGI_FORMAT_BC4_UNORM;
            case Format::BC5: return DXGI_FORMAT_BC5_UNORM;
            case Format::BC7: return DXGI_FORMAT_BC7_UNORM;
            default: return DXGI_FORMAT_UNKNOWN;
            }
        }

        DXGI_FORMAT viewFormat(Format f) { return f == Format::D32F ? DXGI_FORMAT_R32_FLOAT : resourceFormat(f); }

        D3D12_BLEND blendFactor(BlendFactor f)
        {
            switch (f)
            {
            case BlendFactor::Zero: return D3D12_BLEND_ZERO;
            case BlendFactor::One: return D3D12_BLEND_ONE;
            case BlendFactor::SrcAlpha: return D3D12_BLEND_SRC_ALPHA;
            case BlendFactor::InvSrcAlpha: return D3D12_BLEND_INV_SRC_ALPHA;
            case BlendFactor::DstAlpha: return D3D12_BLEND_DEST_ALPHA;
            case BlendFactor::InvDstAlpha: return D3D12_BLEND_INV_DEST_ALPHA;
            case BlendFactor::Src1Alpha: return D3D12_BLEND_SRC1_ALPHA;
            case BlendFactor::InvSrc1Alpha: return D3D12_BLEND_INV_SRC1_ALPHA;
            case BlendFactor::Constant: return D3D12_BLEND_BLEND_FACTOR;
            case BlendFactor::InvConstant: return D3D12_BLEND_INV_BLEND_FACTOR;
            case BlendFactor::DstColor: return D3D12_BLEND_DEST_COLOR;
            }
            return D3D12_BLEND_ONE;
        }

        D3D12_BLEND_OP blendOp(BlendOp op)
        {
            switch (op)
            {
            case BlendOp::Add: return D3D12_BLEND_OP_ADD;
            case BlendOp::Subtract: return D3D12_BLEND_OP_SUBTRACT;
            case BlendOp::ReverseSubtract: return D3D12_BLEND_OP_REV_SUBTRACT;
            case BlendOp::Min: return D3D12_BLEND_OP_MIN;
            case BlendOp::Max: return D3D12_BLEND_OP_MAX;
            }
            return D3D12_BLEND_OP_ADD;
        }

        D3D12_COMPARISON_FUNC compare(Compare c)
        {
            switch (c)
            {
            case Compare::Never: return D3D12_COMPARISON_FUNC_NEVER;
            case Compare::Less: return D3D12_COMPARISON_FUNC_LESS;
            case Compare::Equal: return D3D12_COMPARISON_FUNC_EQUAL;
            case Compare::LessEqual: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
            case Compare::Greater: return D3D12_COMPARISON_FUNC_GREATER;
            case Compare::NotEqual: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
            case Compare::GreaterEqual: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            case Compare::Always: return D3D12_COMPARISON_FUNC_ALWAYS;
            }
            return D3D12_COMPARISON_FUNC_ALWAYS;
        }

        DXGI_FORMAT vertexFormat(VertexFormat f)
        {
            switch (f)
            {
            case VertexFormat::Float1: return DXGI_FORMAT_R32_FLOAT;
            case VertexFormat::Float2: return DXGI_FORMAT_R32G32_FLOAT;
            case VertexFormat::Float3: return DXGI_FORMAT_R32G32B32_FLOAT;
            case VertexFormat::Float4: return DXGI_FORMAT_R32G32B32A32_FLOAT;
            case VertexFormat::UByte4Norm: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case VertexFormat::UInt1: return DXGI_FORMAT_R32_UINT;
            }
            return DXGI_FORMAT_UNKNOWN;
        }

        D3D_PRIMITIVE_TOPOLOGY topology(Topology t)
        {
            switch (t)
            {
            case Topology::Triangles: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            case Topology::TriangleStrip: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
            case Topology::Lines: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
            case Topology::Points: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
            }
            return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        }

        D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType(Topology t)
        {
            switch (t)
            {
            case Topology::Lines: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            case Topology::Points: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
            default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            }
        }

        std::string hex(HRESULT hr)
        {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
            return buf;
        }

        std::string narrow(const wchar_t *w)
        {
            const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            std::string s(n > 0 ? n - 1 : 0, '\0');
            if (n > 1)
                WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
            return s;
        }

        void setName(ID3D12Object *object, const char *name)
        {
            if (!object || !name)
                return;
            std::wstring w;
            for (const char *s = name; *s; ++s)
                w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*s)));
            object->SetName(w.c_str());
        }

        D3D12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE type)
        {
            D3D12_HEAP_PROPERTIES h{};
            h.Type = type;
            h.CreationNodeMask = 1;
            h.VisibleNodeMask = 1;
            return h;
        }

        D3D12_RESOURCE_DESC bufferDesc(UINT64 size)
        {
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = std::max<UINT64>(size, 1);
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            return d;
        }

        // CPU-only descriptors of one type (thread-safe: textures are made on helper threads): heaps of `page`
        // descriptors, freed ones reused
        class DescriptorPool
        {
        public:
            void init(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT page)
            {
                m_device = device;
                m_type = type;
                m_page = page;
                m_increment = device->GetDescriptorHandleIncrementSize(type);
            }

            D3D12_CPU_DESCRIPTOR_HANDLE alloc()
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_free.empty())
                {
                    D3D12_DESCRIPTOR_HEAP_DESC hd{m_type, m_page, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                    ComPtr<ID3D12DescriptorHeap> heap;
                    if (FAILED(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))))
                    {
                        std::fprintf(stderr, "[rhi] D3D12 descriptor heap (%u) failed\n", m_page);
                        std::abort();
                    }
                    const SIZE_T base = heap->GetCPUDescriptorHandleForHeapStart().ptr;
                    for (UINT i = m_page; i-- > 0;)
                        m_free.push_back(base + SIZE_T(i) * m_increment);
                    m_heaps.push_back(std::move(heap));
                }
                const SIZE_T h = m_free.back();
                m_free.pop_back();
                return {h};
            }

            void free(D3D12_CPU_DESCRIPTOR_HANDLE h)
            {
                if (!h.ptr)
                    return;
                std::lock_guard<std::mutex> lock(m_mutex);
                m_free.push_back(h.ptr);
            }

        private:
            ID3D12Device *m_device = nullptr;
            D3D12_DESCRIPTOR_HEAP_TYPE m_type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            UINT m_page = 0, m_increment = 0;
            std::mutex m_mutex;
            std::vector<ComPtr<ID3D12DescriptorHeap>> m_heaps;
            std::vector<SIZE_T> m_free;
        };

        // Static buffers' memory: ranges of 32 MB GPU buffers. The native meshes are static buffers, tens of new ones a
        // frame while driving; a committed resource each was a driver allocation each (up to 125 a frame).
        struct BufferPages
        {
            static constexpr UINT64 kPage = 32ull << 20;
            struct Page
            {
                ComPtr<ID3D12Resource> buffer;
                D3D12_GPU_VIRTUAL_ADDRESS va = 0;
                UINT64 size = 0;
                std::map<UINT64, UINT64> free; // offset -> bytes
                D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
                uint64_t stateSerial = 0;
            };
            std::vector<std::unique_ptr<Page>> pages;
            std::mutex mutex;

            static UINT64 rounded(UINT64 size) { return alignUp(std::max<UINT64>(size, 256), 256); }

            Page *alloc(ID3D12Device *device, UINT64 size, UINT64 &offset)
            {
                size = rounded(size);
                std::lock_guard<std::mutex> lock(mutex);
                for (auto &p : pages)
                    for (auto it = p->free.begin(); it != p->free.end(); ++it)
                        if (it->second >= size)
                        {
                            offset = it->first;
                            const UINT64 rest = it->second - size;
                            p->free.erase(it);
                            if (rest)
                                p->free.emplace(offset + size, rest);
                            return p.get();
                        }
                auto p = std::make_unique<Page>();
                p->size = std::max(kPage, size);
                const D3D12_HEAP_PROPERTIES heap = heapProps(D3D12_HEAP_TYPE_DEFAULT);
                const D3D12_RESOURCE_DESC bd = bufferDesc(p->size);
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           IID_PPV_ARGS(&p->buffer))))
                    return nullptr;
                setName(p->buffer.Get(), "static buffers");
                p->va = p->buffer->GetGPUVirtualAddress();
                offset = 0;
                if (p->size > size)
                    p->free.emplace(size, p->size - size);
                pages.push_back(std::move(p));
                return pages.back().get();
            }

            void release(Page *p, UINT64 offset, UINT64 size)
            {
                UINT64 start = offset, length = rounded(size);
                std::lock_guard<std::mutex> lock(mutex);
                auto next = p->free.lower_bound(start);
                if (next != p->free.begin())
                {
                    auto prev = std::prev(next);
                    if (prev->first + prev->second == start)
                    {
                        start = prev->first;
                        length += prev->second;
                        p->free.erase(prev);
                    }
                }
                if (next != p->free.end() && start + length == next->first)
                {
                    length += next->second;
                    p->free.erase(next);
                }
                p->free.emplace(start, length);
            }
        };

        // The free ranges of a block of memory (offset -> bytes): first fit with an alignment, neighbours joined when freed
        struct Ranges
        {
            std::map<UINT64, UINT64> free;

            void init(UINT64 size)
            {
                free.clear();
                free.emplace(0, size);
            }

            bool alloc(UINT64 size, UINT64 align, UINT64 &offset)
            {
                for (auto it = free.begin(); it != free.end(); ++it)
                {
                    const UINT64 start = it->first, end = it->first + it->second, at = alignUp(start, align);
                    if (at + size > end)
                        continue;
                    free.erase(it);
                    if (at > start)
                        free.emplace(start, at - start);
                    if (at + size < end)
                        free.emplace(at + size, end - at - size);
                    offset = at;
                    return true;
                }
                return false;
            }

            void release(UINT64 offset, UINT64 size)
            {
                UINT64 start = offset, length = size;
                auto next = free.lower_bound(start);
                if (next != free.begin())
                {
                    auto prev = std::prev(next);
                    if (prev->first + prev->second == start)
                    {
                        start = prev->first;
                        length += prev->second;
                        free.erase(prev);
                    }
                }
                if (next != free.end() && start + length == next->first)
                {
                    length += next->second;
                    free.erase(next);
                }
                free.emplace(start, length);
            }
        };

        // Upload memory for textures made on helper threads: ranges of 64 MB mapped buffers, given back after the frame
        // that copies them. An upload buffer of its own per texture was a driver allocation each (cruise.py: a 184-texture
        // burst held the picture 200 ms).
        struct StagingPool
        {
            static constexpr UINT64 kChunk = 64ull << 20;
            struct Chunk
            {
                ComPtr<ID3D12Resource> buffer;
                uint8_t *data = nullptr;
                Ranges ranges;
            };
            std::vector<std::unique_ptr<Chunk>> chunks;
            std::mutex mutex;

            void prewarm(ID3D12Device *device)
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!chunks.empty())
                    return;
                auto c = std::make_unique<Chunk>();
                const D3D12_HEAP_PROPERTIES heap = heapProps(D3D12_HEAP_TYPE_UPLOAD);
                const D3D12_RESOURCE_DESC bd = bufferDesc(kChunk);
                void *mapped = nullptr;
                if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                              IID_PPV_ARGS(&c->buffer))) &&
                    SUCCEEDED(c->buffer->Map(0, nullptr, &mapped)))
                {
                    c->data = static_cast<uint8_t *>(mapped);
                    c->ranges.init(kChunk);
                    chunks.push_back(std::move(c));
                }
            }

            Chunk *alloc(ID3D12Device *device, UINT64 size, UINT64 &offset)
            {
                size = alignUp(std::max<UINT64>(size, 512), 512);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    for (auto &c : chunks)
                        if (c->ranges.alloc(size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, offset))
                            return c.get();
                }
                auto c = std::make_unique<Chunk>();
                const UINT64 bytes = std::max(kChunk, size);
                const D3D12_HEAP_PROPERTIES heap = heapProps(D3D12_HEAP_TYPE_UPLOAD);
                const D3D12_RESOURCE_DESC bd = bufferDesc(bytes);
                void *mapped = nullptr;
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                           IID_PPV_ARGS(&c->buffer))) ||
                    FAILED(c->buffer->Map(0, nullptr, &mapped)))
                    return nullptr;
                c->data = static_cast<uint8_t *>(mapped);
                c->ranges.init(bytes);
                c->ranges.alloc(size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, offset);
                std::lock_guard<std::mutex> lock(mutex);
                chunks.push_back(std::move(c));
                return chunks.back().get();
            }

            void release(Chunk *c, UINT64 offset, UINT64 size)
            {
                std::lock_guard<std::mutex> lock(mutex);
                c->ranges.release(offset, alignUp(std::max<UINT64>(size, 512), 512));
            }

            struct ReleaseRange
            {
                Chunk *chunk;
                UINT64 offset, size;
            };

            void releaseBatch(const std::vector<ReleaseRange> &items)
            {
                if (items.empty())
                    return;
                std::lock_guard<std::mutex> lock(mutex);
                for (const ReleaseRange &r : items)
                    r.chunk->ranges.release(r.offset, alignUp(std::max<UINT64>(r.size, 512), 512));
            }
        };

        // Sampled textures with first contents (the GS's, texture packs') placed in 128 MB heaps: a committed resource each
        // was ~0.35 ms of a driver allocation. Targets and multisampled textures stay committed (few, made once).
        struct TextureHeaps
        {
            static constexpr UINT64 kHeap = 128ull << 20;
            struct Heap
            {
                ComPtr<ID3D12Heap> heap;
                Ranges ranges;
            };
            std::vector<std::unique_ptr<Heap>> heaps;
            std::mutex mutex;

            void prewarm(ID3D12Device *device)
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!heaps.empty())
                    return;
                auto h = std::make_unique<Heap>();
                D3D12_HEAP_DESC hd{};
                hd.SizeInBytes = kHeap;
                hd.Properties = heapProps(D3D12_HEAP_TYPE_DEFAULT);
                hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
                if (SUCCEEDED(device->CreateHeap(&hd, IID_PPV_ARGS(&h->heap))))
                {
                    h->ranges.init(kHeap);
                    heaps.push_back(std::move(h));
                }
            }

            Heap *alloc(ID3D12Device *device, UINT64 size, UINT64 align, UINT64 &offset)
            {
                if (size > kHeap / 2)
                    return nullptr; // its own allocation
                std::lock_guard<std::mutex> lock(mutex);
                for (auto &h : heaps)
                    if (h->ranges.alloc(size, align, offset))
                        return h.get();
                auto h = std::make_unique<Heap>();
                D3D12_HEAP_DESC hd{};
                hd.SizeInBytes = kHeap;
                hd.Properties = heapProps(D3D12_HEAP_TYPE_DEFAULT);
                hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES; // (resource heap tier 1 needs it)
                if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&h->heap))))
                    return nullptr;
                h->ranges.init(kHeap);
                h->ranges.alloc(size, align, offset);
                heaps.push_back(std::move(h));
                return heaps.back().get();
            }

            void release(Heap *h, UINT64 offset, UINT64 size)
            {
                std::lock_guard<std::mutex> lock(mutex);
                h->ranges.release(offset, size);
            }
        };

        // ---- the device's lifetime: shared by every object made from it ------------------------------------------
        // As rhi_vulkan.cpp's Core: objects may outlive the Device object; they free their D3D12 objects through the
        // frame queues while it lives (after the GPU is done with the frame), at once after (it waited for the GPU).
        struct Core
        {
            ComPtr<ID3D12Device> device;
            DescriptorPool srvs, rtvs, dsvs, samplers;
            BufferPages bufferPages;
            StagingPool staging;
            TextureHeaps textureHeaps;
            std::atomic<bool> alive{false};
            uint32_t frame = 0;
            std::array<std::vector<std::function<void()>>, kFrames> garbage;
            std::function<void(const void *)> unbind;
            std::atomic<std::thread::id> owner{};
            std::mutex orphanMutex;
            std::vector<std::function<void()>> orphans;
            std::mutex persistMutex;
            UINT persistNext = 0;
            std::vector<UINT> persistFree;
            std::mutex bindlessMutex;
            UINT bindlessNext = 1; // slot 0 reserved as null
            std::vector<UINT> bindlessFree;

            INT allocPersistTable()
            {
                std::lock_guard<std::mutex> lock(persistMutex);
                if (!persistFree.empty())
                {
                    const UINT slot = persistFree.back();
                    persistFree.pop_back();
                    return static_cast<INT>(slot);
                }
                if (persistNext < kPersistTables)
                    return static_cast<INT>(persistNext++);
                return -1;
            }

            void freePersistTable(INT slot)
            {
                if (slot < 0)
                    return;
                std::lock_guard<std::mutex> lock(persistMutex);
                persistFree.push_back(static_cast<UINT>(slot));
            }

            UINT allocBindlessSlot()
            {
                std::lock_guard<std::mutex> lock(bindlessMutex);
                if (!bindlessFree.empty())
                {
                    const UINT slot = bindlessFree.back();
                    bindlessFree.pop_back();
                    return slot;
                }
                if (bindlessNext < kMaxBindless)
                    return bindlessNext++;
                return 0u;
            }

            void freeBindlessSlot(UINT slot)
            {
                if (slot == 0u || slot >= kMaxBindless)
                    return;
                std::lock_guard<std::mutex> lock(bindlessMutex);
                bindlessFree.push_back(slot);
            }

            bool onOwner() const { return owner.load(std::memory_order_relaxed) == std::this_thread::get_id(); }

            void forget(const void *object)
            {
                if (alive && unbind && onOwner())
                    unbind(object);
            }

            void defer(std::function<void()> free)
            {
                if (!onOwner())
                {
                    std::lock_guard<std::mutex> lock(orphanMutex);
                    orphans.push_back(std::move(free));
                }
                else if (alive)
                    garbage[frame].push_back(std::move(free));
                else
                    free();
            }

            std::vector<std::function<void()>> takeOrphans()
            {
                std::lock_guard<std::mutex> lock(orphanMutex);
                std::vector<std::function<void()>> out;
                out.swap(orphans);
                return out;
            }

            // A frame slot's frees, once the GPU is done with it: to the reaper thread. Releasing a D3D12 resource costs
            // ~0.25 ms in the driver and the texture cache lets go of hundreds at once - cruise.py: 750-3800 objects,
            // 160-200 ms of the main thread in one frame. D3D12 objects are free-threaded; the pools the frees give
            // ranges and descriptors back to take their own locks.
            void collect(uint32_t slot)
            {
                std::vector<std::function<void()>> items;
                items.swap(garbage[slot]);
                if (items.empty())
                    return;
                if (!reaper.joinable())
                {
                    for (auto &f : items)
                        f();
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(reaperMutex);
                    for (auto &f : items)
                        reaperQueue.push_back(std::move(f));
                }
                reaperWake.notify_one();
            }

            void startReaper()
            {
                reaper = std::thread([this] {
                    SetThreadDescription(GetCurrentThread(), L"RhiReaper");
                    std::unique_lock<std::mutex> lock(reaperMutex);
                    for (;;)
                    {
                        reaperWake.wait(lock, [this] { return reaperStop || !reaperQueue.empty(); });
                        if (reaperQueue.empty() && reaperStop)
                            return;
                        std::vector<std::function<void()>> items;
                        items.swap(reaperQueue);
                        lock.unlock();
                        for (auto &f : items)
                            f();
                        lock.lock();
                    }
                });
            }

            void stopReaper()
            {
                if (!reaper.joinable())
                    return;
                {
                    std::lock_guard<std::mutex> lock(reaperMutex);
                    reaperStop = true;
                }
                reaperWake.notify_one();
                reaper.join(); // (it empties the queue first)
            }

            ~Core()
            {
                for (uint32_t i = 0; i < kFrames; ++i)
                    collect(i);
                for (auto &f : takeOrphans())
                    f();
                stopReaper();
            }

            std::mutex reaperMutex;
            std::condition_variable reaperWake;
            std::vector<std::function<void()>> reaperQueue;
            bool reaperStop = false;
            std::thread reaper;
        };

        class DxTexture final : public Texture
        {
        public:
            DxTexture(std::shared_ptr<Core> core, const TextureDesc &d) : core(std::move(core)) { m_desc = d; }
            ~DxTexture() override
            {
                core->forget(this);
                Core *c = core.get();
                ComPtr<ID3D12Resource> r = resource;
                std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> views = levelSrv, targets = levelRtv, uavs = levelUav;
                const D3D12_CPU_DESCRIPTOR_HANDLE s = srv, t = rtv, d = dsv;
                TextureHeaps::Heap *heap = placedHeap;
                const UINT64 offset = placedOffset, size = placedSize;
                const INT pslot = persistSlot;
                core->defer([c, r, views, targets, uavs, s, t, d, heap, offset, size, pslot]() mutable {
                    c->srvs.free(s);
                    c->rtvs.free(t);
                    c->dsvs.free(d);
                    for (auto h : views)
                        c->srvs.free(h);
                    for (auto h : targets)
                        c->rtvs.free(h);
                    for (auto h : uavs)
                        c->srvs.free(h);
                    r.Reset(); // (before its range is given to another texture)
                    if (heap)
                        c->textureHeaps.release(heap, offset, size);
                    c->freePersistTable(pslot);
                });
            }

            std::shared_ptr<Core> core;
            ComPtr<ID3D12Resource> resource;
            D3D12_CPU_DESCRIPTOR_HANDLE srv{}, rtv{}, dsv{};
            INT persistSlot = -1;
            D3D12_GPU_DESCRIPTOR_HANDLE persistGpu{};
            std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> levelSrv, levelRtv, levelUav; // per-mip views (made at first use)
            std::vector<D3D12_RESOURCE_STATES> subState; // populated when individual mip subresources diverge
            TextureHeaps::Heap *placedHeap = nullptr; // placed in a texture heap: where
            UINT64 placedOffset = 0, placedSize = 0;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            uint32_t mips = 1, samples = 1;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;   // now (every subresource)
            D3D12_RESOURCE_STATES resting = D3D12_RESOURCE_STATE_COMMON; // between operations, outside a pass that targets it
            uint32_t bindlessRefs = 0;                                   // active registrations in Set 1 bindless table
        };

        class DxBuffer final : public Buffer
        {
        public:
            DxBuffer(std::shared_ptr<Core> core, const BufferDesc &d) : core(std::move(core)) { m_desc = d; }
            ~DxBuffer() override
            {
                core->forget(this);
                freeRange();
            }

            // the static range back to its page once the frames that use it are done
            void freeRange()
            {
                if (page)
                {
                    Core *c = core.get();
                    BufferPages::Page *p = page;
                    const UINT64 o = offset, n = bytes;
                    core->defer([c, p, o, n] { c->bufferPages.release(p, o, n); });
                    page = nullptr;
                }
                if (ownedResource || srv.ptr || uav.ptr)
                {
                    Core *c = core.get();
                    ComPtr<ID3D12Resource> r = std::move(ownedResource);
                    const D3D12_CPU_DESCRIPTOR_HANDLE s = srv, u = uav;
                    core->defer([c, r, s, u]() mutable {
                        c->srvs.free(s);
                        c->srvs.free(u);
                        r.Reset();
                    });
                    ownedVa = 0;
                    ownedState = D3D12_RESOURCE_STATE_COMMON;
                    ownedStateSerial = 0;
                    srv = {};
                    uav = {};
                }
            }

            std::shared_ptr<Core> core;
            // static buffers (desc.dynamic false): a range of a page in GPU memory (an update takes a new range: the draws
            // recorded before it keep the old contents, as D3D11's UpdateSubresource orders it)
            BufferPages::Page *page = nullptr;
            UINT64 offset = 0, bytes = 0;
            // dedicated committed resource for Storage / Indirect buffers
            ComPtr<ID3D12Resource> ownedResource;
            D3D12_GPU_VIRTUAL_ADDRESS ownedVa = 0;
            D3D12_RESOURCE_STATES ownedState = D3D12_RESOURCE_STATE_COMMON;
            uint64_t ownedStateSerial = 0;
            D3D12_CPU_DESCRIPTOR_HANDLE srv{}, uav{};
            // dynamic buffers: the latest contents and where the current frame has them in its ring
            std::vector<uint8_t> shadow;
            size_t used = 0; // vertex / index buffers: the bytes the last update wrote (the rest is undefined: WRITE_DISCARD)
            D3D12_GPU_VIRTUAL_ADDRESS sliceVa = 0;
            uint64_t sliceFrame = 0; // the frame serial the slice belongs to (0: none yet)
        };

        class DxSampler final : public Sampler
        {
        public:
            explicit DxSampler(std::shared_ptr<Core> core) : core(std::move(core)) {}
            ~DxSampler() override
            {
                core->forget(this);
                Core *c = core.get();
                const D3D12_CPU_DESCRIPTOR_HANDLE h = handle;
                core->defer([c, h] { c->samplers.free(h); });
            }
            std::shared_ptr<Core> core;
            D3D12_CPU_DESCRIPTOR_HANDLE handle{};
            D3D12_GPU_DESCRIPTOR_HANDLE persistGpu{};
            uint64_t persistGen = 0;
        };

        class DxPipeline final : public Pipeline
        {
        public:
            explicit DxPipeline(std::shared_ptr<Core> core) : core(std::move(core)) {}
            ~DxPipeline() override
            {
                core->forget(this);
                std::vector<ComPtr<ID3D12PipelineState>> all;
                for (auto &[key, p] : variants)
                    all.push_back(p);
                core->defer([all]() mutable { all.clear(); });
            }
            std::shared_ptr<Core> core;
            PipelineDesc desc;
            std::string name;
            std::vector<uint8_t> vs, ps;
            std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> variants; // by target formats / samples
            D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        };

        class DxComputePipeline final : public ComputePipeline
        {
        public:
            explicit DxComputePipeline(std::shared_ptr<Core> core) : core(std::move(core)) {}
            ~DxComputePipeline() override
            {
                core->forget(this);
                ComPtr<ID3D12PipelineState> p = pso;
                core->defer([p]() mutable { p.Reset(); });
            }
            std::shared_ptr<Core> core;
            ComPtr<ID3D12PipelineState> pso;
        };

        // A frame's upload memory: mapped chunks, reset when the frame slot comes round again
        struct Ring
        {
            struct Chunk
            {
                ComPtr<ID3D12Resource> buffer;
                uint8_t *data = nullptr;
                D3D12_GPU_VIRTUAL_ADDRESS va = 0;
                UINT64 size = 0, used = 0;
            };
            std::vector<Chunk> chunks;
            size_t current = 0;
        };

        struct Slice
        {
            ID3D12Resource *buffer = nullptr;
            UINT64 offset = 0;
            uint8_t *data = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS va = 0;
        };

        // eight descriptors of a table (textures or samplers), as a hash key
        struct Table
        {
            SIZE_T h[kTextureSlots] = {};
            bool operator==(const Table &o) const { return std::memcmp(h, o.h, sizeof(h)) == 0; }
        };
        struct TableHash
        {
            size_t operator()(const Table &t) const
            {
                uint64_t x = 0xCBF29CE484222325ull;
                for (SIZE_T v : t.h)
                    x = (x ^ v) * 0x100000001B3ull;
                return static_cast<size_t>(x ^ (x >> 29));
            }
        };

        struct FrameSlot
        {
            std::vector<ComPtr<ID3D12CommandAllocator>> allocators;
            size_t used = 0;
            UINT64 fence = 0; // the value its last submit signals
            Ring ring;
            UINT viewsUsed = 0; // in its part of the shader-visible SRV heap
            std::unordered_map<Table, UINT, TableHash> tables;
        };

        class D3D12Device final : public Device
        {
        public:
            D3D12Device() : m_core(std::make_shared<Core>()) {}

            bool create(const DeviceDesc &desc, std::string &error)
            {
                m_hwnd = static_cast<HWND>(desc.nativeWindow);
                m_offscreen = desc.offscreen || m_hwnd == nullptr;
                UINT factoryFlags = 0;
                if (desc.debug)
                {
                    ComPtr<ID3D12Debug> debug;
                    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
                    {
                        debug->EnableDebugLayer();
                        factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
                    }
                    else
                        std::fprintf(stderr, "[rhi] D3D12 debug layer not available\n");
                }
                if (FAILED(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory))))
                {
                    error = "CreateDXGIFactory2 failed";
                    return false;
                }
                // the high-performance GPU first (a laptop's discrete one), hardware only
                ComPtr<IDXGIFactory6> factory6;
                ComPtr<IDXGIAdapter1> adapter;
                auto tryAdapter = [&](IDXGIAdapter1 *a) {
                    DXGI_ADAPTER_DESC1 ad{};
                    a->GetDesc1(&ad);
                    if (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                        return false;
                    if (FAILED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_core->device))))
                        return false;
                    m_adapterName = narrow(ad.Description);
                    m_videoMemory = ad.DedicatedVideoMemory;
                    return true;
                };
                if (SUCCEEDED(m_factory.As(&factory6)))
                    for (UINT i = 0; !m_core->device &&
                                     factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
                                         DXGI_ERROR_NOT_FOUND;
                         ++i)
                        tryAdapter(adapter.Get());
                for (UINT i = 0; !m_core->device && m_factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
                    tryAdapter(adapter.Get());
                if (!m_core->device)
                {
                    error = "no D3D12 device (feature level 11_0)";
                    return false;
                }
                ID3D12Device *device = m_core->device.Get();
                if (desc.debug)
                    m_core->device.As(&m_infoQueue); // the debug layer's messages, printed at each present
                D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
                m_caps.compute = true;
                m_caps.indirectCount = true;
                m_caps.bindlessTextures = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) &&
                                          opts.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2;
                m_caps.maxBindlessTextures = m_caps.bindlessTextures ? kMaxBindless : 0u;
                const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
                if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_queue))) ||
                    FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))))
                {
                    error = "D3D12 queue / fence failed";
                    return false;
                }
                m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                m_core->srvs.init(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096);
                m_core->rtvs.init(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 512);
                m_core->dsvs.init(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 128);
                m_core->samplers.init(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 256);
                if (!createRootSignature(error) || !createHeaps(error))
                    return false;

                // what an empty binding reads: a null texture / buffer / UAV (zeros), point sampling, a zero constant buffer
                m_nullSrv = m_core->srvs.alloc();
                D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
                nv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(nullptr, &nv, m_nullSrv);

                m_nullBufferSrv = m_core->srvs.alloc();
                D3D12_SHADER_RESOURCE_VIEW_DESC nbv{};
                nbv.Format = DXGI_FORMAT_R32_TYPELESS;
                nbv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                nbv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nbv.Buffer.NumElements = 1;
                nbv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device->CreateShaderResourceView(nullptr, &nbv, m_nullBufferSrv);

                m_nullBufferUav = m_core->srvs.alloc();
                D3D12_UNORDERED_ACCESS_VIEW_DESC nbuv{};
                nbuv.Format = DXGI_FORMAT_R32_TYPELESS;
                nbuv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                nbuv.Buffer.NumElements = 1;
                nbuv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                device->CreateUnorderedAccessView(nullptr, nullptr, &nbuv, m_nullBufferUav);

                m_nullTextureUav = m_core->srvs.alloc();
                D3D12_UNORDERED_ACCESS_VIEW_DESC ntuv{};
                ntuv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                ntuv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(nullptr, nullptr, &ntuv, m_nullTextureUav);

                m_defaultSampler = createSampler({});
                SamplerDesc linear;
                linear.filter = Filter::Linear;
                m_linearSampler = createSampler(linear);

                if (m_caps.bindlessTextures)
                {
                    m_bindlessActive.assign(kMaxBindless, false);
                    m_bindlessSlots.assign(kMaxBindless, nullptr);
                    const D3D12_CPU_DESCRIPTOR_HANDLE srvCpuBase = m_views->GetCPUDescriptorHandleForHeapStart();
                    for (UINT i = 0; i < kMaxBindless; ++i)
                    {
                        const D3D12_CPU_DESCRIPTOR_HANDLE dst{srvCpuBase.ptr + SIZE_T(kBindlessSrvBase + i) * m_viewIncrement};
                        device->CopyDescriptorsSimple(1, dst, m_nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                    m_bindlessSrvGpu.ptr = m_views->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(kBindlessSrvBase) * m_viewIncrement;

                    const D3D12_CPU_DESCRIPTOR_HANDLE sampCpuBase = m_samplerHeap->GetCPUDescriptorHandleForHeapStart();
                    const D3D12_CPU_DESCRIPTOR_HANDLE defH = static_cast<DxSampler *>(m_defaultSampler.get())->handle;
                    const D3D12_CPU_DESCRIPTOR_HANDLE linH = static_cast<DxSampler *>(m_linearSampler.get())->handle;
                    for (UINT i = 0; i < kBindlessSamplers; ++i)
                    {
                        const D3D12_CPU_DESCRIPTOR_HANDLE dst{sampCpuBase.ptr + SIZE_T(kBindlessSamplerBase + i) * m_samplerIncrement};
                        device->CopyDescriptorsSimple(1, dst, i == 1u ? linH : defH, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                    }
                    m_bindlessSamplerGpu.ptr =
                        m_samplerHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(kBindlessSamplerBase) * m_samplerIncrement;
                }

                const D3D12_HEAP_PROPERTIES upload = heapProps(D3D12_HEAP_TYPE_UPLOAD);
                const D3D12_RESOURCE_DESC zd = bufferDesc(65536);
                if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &zd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                           IID_PPV_ARGS(&m_zeroBuffer))))
                {
                    error = "D3D12 zero buffer failed";
                    return false;
                }
                void *zero = nullptr;
                if (SUCCEEDED(m_zeroBuffer->Map(0, nullptr, &zero)))
                {
                    std::memset(zero, 0, 65536);
                    m_zeroBuffer->Unmap(0, nullptr);
                }
                m_zeroVa = m_zeroBuffer->GetGPUVirtualAddress();

                m_width = std::max(1u, desc.width);
                m_height = std::max(1u, desc.height);
                if (!m_offscreen)
                {
                    ComPtr<IDXGIFactory5> factory5;
                    BOOL tearing = FALSE;
                    if (SUCCEEDED(m_factory.As(&factory5)))
                        factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
                    m_swapFlags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
                    DXGI_SWAP_CHAIN_DESC1 sc{};
                    sc.Width = m_width;
                    sc.Height = m_height;
                    sc.Format = kBackbufferFormat;
                    sc.SampleDesc.Count = 1;
                    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                    sc.BufferCount = kBackbuffers;
                    sc.Scaling = DXGI_SCALING_STRETCH;
                    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                    sc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
                    sc.Flags = m_swapFlags;
                    ComPtr<IDXGISwapChain1> swapchain1;
                    HRESULT hr = m_factory->CreateSwapChainForHwnd(m_queue.Get(), m_hwnd, &sc, nullptr, nullptr, &swapchain1);
                    if (FAILED(hr) || FAILED(swapchain1.As(&m_swapchain)))
                    {
                        error = "CreateSwapChainForHwnd failed (" + hex(hr) + ")";
                        return false;
                    }
                    m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER);
                    for (UINT i = 0; i < kBackbuffers; ++i)
                        m_backRtv[i] = m_core->rtvs.alloc();
                    if (!makeBackbufferViews())
                    {
                        error = "no D3D12 back buffers";
                        return false;
                    }
                }
                m_core->alive = true;
                m_core->unbind = [this](const void *object) { unbind(object); };
                m_core->startReaper();
                m_core->staging.prewarm(device);
                m_core->textureHeaps.prewarm(device);
                ensureNullViewTable();
                ensureNullGfxStorageTable();
                beginFrame();
                if (m_offscreen && !makeOffscreenBack())
                {
                    error = "off-screen back buffer";
                    return false;
                }
                return true;
            }

            ~D3D12Device() override
            {
                if (m_recording)
                {
                    endPassInternal();
                    backToPresent();
                    flushBarriers();
                    submit(false);
                }
                waitIdle();
                if (m_fsr)
                    m_fsr->destroy();
                printDebugMessages();
                m_offscreenBack.reset();
                m_core->alive = false;
                m_core->unbind = nullptr;
                for (uint32_t i = 0; i < kFrames; ++i)
                    m_core->collect(i);
                for (auto &f : m_core->takeOrphans())
                    f();
                m_core->stopReaper();
                for (UINT i = 0; i < kBackbuffers; ++i)
                    m_core->rtvs.free(m_backRtv[i]);
                m_core->srvs.free(m_nullSrv);
                m_core->srvs.free(m_nullBufferSrv);
                m_core->srvs.free(m_nullBufferUav);
                m_core->srvs.free(m_nullTextureUav);
                if (m_fenceEvent)
                    CloseHandle(m_fenceEvent);
            }

            Backend backend() const override { return Backend::D3D12; }
            const std::string &adapterName() const override { return m_adapterName; }
            DeviceCapabilities capabilities() const override { return m_caps; }
            uint64_t videoMemory() const override { return m_videoMemory; }

            // ---- resources ----------------------------------------------------------------------------------------
            bool freeThreadedCreation() const override { return true; } // off the owner thread: stage()

            std::unique_ptr<Texture> createTexture(const TextureDesc &desc, const void *data, uint32_t rowPitch) override
            {
                const bool copied = data != nullptr;
                auto t = makeTexture(desc, copied);
                if (!t)
                    return nullptr;
                const uint32_t w = t->desc().width;
                const void *levels[1] = {data};
                const uint32_t pitches[1] = {rowPitch ? rowPitch : w * 4u};
                if (!m_core->onOwner()) // a helper thread (freeThreadedCreation): one level with data, sampled, no target
                {
                    if (!data || t->mips > 1u || (desc.usage & (UsageRenderTarget | UsageDepth | UsageStorage)) || !stage(*t, levels, pitches, 1u))
                    {
                        std::fprintf(stderr, "[rhi] createTexture %ux%u off the render thread: not a sampled texture with data\n", w,
                                     t->desc().height);
                        return nullptr;
                    }
                    return t;
                }
                if (copied)
                {
                    // the data in the set-up commands (before anything recorded so far can use it), then the chain
                    ID3D12GraphicsCommandList *cmd = initCmd();
                    uploadLevels(cmd, *t, levels, pitches, 1u);
                    stateBarrier(cmd, *t, D3D12_RESOURCE_STATE_COPY_DEST, t->resting);
                    t->state = t->resting;
                    if (t->mips > 1u)
                        mipChain(*t);
                }
                return t;
            }

            void updateTexture(Texture &texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void *data,
                               uint32_t rowPitch) override
            {
                auto &t = static_cast<DxTexture &>(texture);
                if (!width || !height || !data)
                    return;
                const Format f = t.desc().format;
                const uint32_t row = rowBytes(f, width), rows = rowCount(f, height);
                const uint32_t pitch = rowPitch ? rowPitch : row;
                const UINT64 dstPitch = alignUp(row, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
                const Slice s = ringAlloc(dstPitch * rows, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
                for (uint32_t i = 0; i < rows; ++i)
                    std::memcpy(s.data + i * dstPitch, static_cast<const uint8_t *>(data) + size_t(i) * pitch, row);
                transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
                flushBarriers();
                ++g_stats.uploads;
                g_stats.uploadBytes += dstPitch * rows;
                D3D12_TEXTURE_COPY_LOCATION dst{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                dst.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION src{s.buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                src.PlacedFootprint.Offset = s.offset;
                src.PlacedFootprint.Footprint = {t.format, blockCompressed(f) ? (width + 3u) & ~3u : width,
                                                 blockCompressed(f) ? (height + 3u) & ~3u : height, 1, static_cast<UINT>(dstPitch)};
                m_cmd->CopyTextureRegion(&dst, x, y, 0, &src, nullptr);
                transition(t, homeState(t));
            }

            bool readTexture(Texture &texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, void *out,
                             uint32_t rowPitch) override
            {
                auto &t = static_cast<DxTexture &>(texture);
                if (!out || !width || !height || t.samples != 1u)
                    return false;
                const UINT64 pitch = alignUp(UINT64(width) * 4u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
                // one read-back buffer, kept and grown (the rig's brightness probe reads every frame: a buffer made and
                // freed each time was a third of the main thread)
                if (!m_readback || m_readbackSize < pitch * height)
                {
                    if (ComPtr<ID3D12Resource> old = m_readback)
                        m_core->defer([old]() mutable { old.Reset(); });
                    m_readback.Reset();
                    m_readbackSize = alignUp(pitch * height, 65536);
                    const D3D12_HEAP_PROPERTIES readback = heapProps(D3D12_HEAP_TYPE_READBACK);
                    const D3D12_RESOURCE_DESC bd = bufferDesc(m_readbackSize);
                    if (FAILED(m_core->device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                       nullptr, IID_PPV_ARGS(&m_readback))))
                    {
                        m_readbackSize = 0;
                        return false;
                    }
                }
                ID3D12Resource *staging = m_readback.Get();
                transition(t, D3D12_RESOURCE_STATE_COPY_SOURCE);
                flushBarriers();
                D3D12_TEXTURE_COPY_LOCATION dst{staging, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                dst.PlacedFootprint.Offset = 0;
                dst.PlacedFootprint.Footprint = {t.format, width, height, 1, static_cast<UINT>(pitch)};
                D3D12_TEXTURE_COPY_LOCATION src{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                src.SubresourceIndex = 0;
                const D3D12_BOX box{x, y, 0, x + width, y + height, 1};
                m_cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                transition(t, homeState(t));
                flushBarriers();
                flushAndWait();
                void *mapped = nullptr;
                const D3D12_RANGE range{0, static_cast<SIZE_T>(pitch * height)};
                if (FAILED(staging->Map(0, &range, &mapped)))
                    return false;
                const uint32_t outPitch = rowPitch ? rowPitch : width * 4u;
                for (uint32_t row = 0; row < height; ++row)
                    std::memcpy(static_cast<uint8_t *>(out) + size_t(row) * outPitch, static_cast<const uint8_t *>(mapped) + row * pitch,
                                width * 4u);
                const D3D12_RANGE none{0, 0};
                staging->Unmap(0, &none);
                return true;
            }

            // [vcs][sa] Zero-stall asynchronous RGBA8 texture readback on D3D12: copies into a persistently mapped
            // D3D12_HEAP_TYPE_READBACK buffer on m_cmd and stamps targetFence when submit() signals m_fence.
            struct DxReadback final : Readback
            {
                ComPtr<ID3D12Resource> buffer;
                ComPtr<ID3D12Fence> fence;
                uint8_t *mapped = nullptr;
                uint32_t pitch = 0;
                std::atomic<uint64_t> targetFence{0};

                ~DxReadback() override
                {
                    const uint64_t f = targetFence.load(std::memory_order_acquire);
                    if (f != 0u && fence && fence->GetCompletedValue() < f)
                    {
                        if (HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr))
                        {
                            if (SUCCEEDED(fence->SetEventOnCompletion(f, ev)))
                                WaitForSingleObject(ev, 5000);
                            CloseHandle(ev);
                        }
                    }
                    if (buffer && mapped)
                    {
                        const D3D12_RANGE none{0, 0};
                        buffer->Unmap(0, &none);
                        mapped = nullptr;
                    }
                }
                bool done() const override
                {
                    const uint64_t f = targetFence.load(std::memory_order_acquire);
                    return f != 0u && fence && fence->GetCompletedValue() >= f;
                }
                const uint8_t *data() const override { return mapped; }
                uint32_t rowPitch() const override { return pitch; }
            };

            std::shared_ptr<Readback> readTextureAsync(Texture &texture, uint32_t x, uint32_t y, uint32_t width,
                                                       uint32_t height) override
            {
                auto &t = static_cast<DxTexture &>(texture);
                if (!width || !height || t.samples != 1u || !m_recording || !m_cmd || !m_fence)
                    return Device::readTextureAsync(texture, x, y, width, height);
                if (x + width > t.desc().width || y + height > t.desc().height)
                    return nullptr;
                const UINT64 pitch = alignUp(UINT64(width) * 4u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
                const UINT64 bytes = pitch * height;
                const D3D12_HEAP_PROPERTIES props = heapProps(D3D12_HEAP_TYPE_READBACK);
                const D3D12_RESOURCE_DESC bd = bufferDesc(bytes);
                auto rb = std::make_shared<DxReadback>();
                if (FAILED(m_core->device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &bd,
                                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                   IID_PPV_ARGS(&rb->buffer))))
                    return nullptr;
                void *ptr = nullptr;
                if (FAILED(rb->buffer->Map(0, nullptr, &ptr)))
                    return nullptr;
                rb->width = width;
                rb->height = height;
                rb->pitch = static_cast<uint32_t>(pitch);
                rb->mapped = static_cast<uint8_t *>(ptr);
                rb->fence = m_fence;

                endPassInternal();
                transition(t, D3D12_RESOURCE_STATE_COPY_SOURCE);
                flushBarriers();
                D3D12_TEXTURE_COPY_LOCATION dst{rb->buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                dst.PlacedFootprint.Offset = 0;
                dst.PlacedFootprint.Footprint = {t.format, width, height, 1, static_cast<UINT>(pitch)};
                D3D12_TEXTURE_COPY_LOCATION src{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                src.SubresourceIndex = 0;
                const D3D12_BOX box{x, y, 0, x + width, y + height, 1};
                m_cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                transition(t, homeState(t));
                flushBarriers();
                m_pendingReadbacks.push_back(rb);
                return rb;
            }

            void copyTexture(Texture &dst, uint32_t dstX, uint32_t dstY, Texture &src, uint32_t srcX, uint32_t srcY, uint32_t width,
                             uint32_t height) override
            {
                auto &d = static_cast<DxTexture &>(dst);
                auto &s = static_cast<DxTexture &>(src);
                if (!width || !height || &d == &s)
                    return;
                transition(s, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(d, D3D12_RESOURCE_STATE_COPY_DEST);
                flushBarriers();
                D3D12_TEXTURE_COPY_LOCATION to{d.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                to.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION from{s.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                from.SubresourceIndex = 0;
                const D3D12_BOX box{srcX, srcY, 0, srcX + width, srcY + height, 1};
                m_cmd->CopyTextureRegion(&to, dstX, dstY, 0, &from, &box);
                transition(s, homeState(s));
                transition(d, homeState(d));
            }

            void resolveTexture(Texture &dst, Texture &src) override
            {
                auto &d = static_cast<DxTexture &>(dst);
                auto &s = static_cast<DxTexture &>(src);
                if (s.samples == 1u || s.desc().format == Format::D32F)
                    return;
                transition(s, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
                transition(d, D3D12_RESOURCE_STATE_RESOLVE_DEST);
                flushBarriers();
                m_cmd->ResolveSubresource(d.resource.Get(), 0, s.resource.Get(), 0, s.format);
                transition(s, homeState(s));
                transition(d, homeState(d));
            }

            void generateMips(Texture &texture) override
            {
                auto &t = static_cast<DxTexture &>(texture);
                if (t.mips > 1u)
                    mipChain(t);
            }

            std::unique_ptr<Texture> createTextureLevels(const TextureDesc &desc, const void *const *levels, uint32_t levelCount) override
            {
                TextureDesc d = desc;
                d.usage = UsageSampled;
                d.samples = 1;
                d.mipLevels = std::max(1u, std::min(levelCount, 16u));
                auto t = makeTexture(d, true, true);
                if (!t)
                    return nullptr;
                uint32_t pitches[16];
                const uint32_t n = std::min(t->mips, std::min(levelCount, 16u));
                for (uint32_t i = 0; i < n; ++i)
                    pitches[i] = rowBytes(d.format, std::max(1u, t->desc().width >> i));
                if (!m_core->onOwner()) // a helper thread (freeThreadedCreation): every level staged
                {
                    if (!stage(*t, levels, pitches, n))
                        return nullptr;
                    return t;
                }
                ID3D12GraphicsCommandList *cmd = initCmd();
                uploadLevels(cmd, *t, levels, pitches, n);
                stateBarrier(cmd, *t, D3D12_RESOURCE_STATE_COPY_DEST, t->resting);
                t->state = t->resting;
                return t;
            }

            std::unique_ptr<Buffer> createBuffer(const BufferDesc &desc, const void *data) override
            {
                const uint8_t usageBits = static_cast<uint8_t>(desc.usage);
                const bool isConst = hasUsage(desc.usage, BufferUsage::Constant);
                const bool isStorage = hasUsage(desc.usage, BufferUsage::Storage);
                const bool isIndirect = hasUsage(desc.usage, BufferUsage::Indirect);
                if (!usageBits || (usageBits & ~0x1Fu) != 0u || (isConst && desc.usage != BufferUsage::Constant))
                {
                    std::fprintf(stderr, "[rhi] buffer '%s' rejected (invalid BufferUsage)\n", desc.name ? desc.name : "?");
                    return nullptr;
                }
                if (desc.dynamic && (isStorage || isIndirect))
                {
                    std::fprintf(stderr, "[rhi] buffer '%s' rejected (Storage/Indirect with dynamic=true)\n", desc.name ? desc.name : "?");
                    return nullptr;
                }
                auto b = std::make_unique<DxBuffer>(m_core, desc);
                const size_t size = std::max<size_t>(desc.size, 4);
                if (desc.dynamic)
                {
                    // a constant buffer's root view covers 256-byte units: its slices are the whole rounded size
                    b->shadow.assign(isConst ? alignUp(size, 256) : size, 0);
                    b->used = b->shadow.size();
                    if (data)
                        std::memcpy(b->shadow.data(), data, desc.size);
                    return b;
                }
                if (!makeStatic(*b, data, desc.size))
                    return nullptr;
                return b;
            }

            void updateBuffer(Buffer &buffer, const void *data, size_t size) override
            {
                auto &b = static_cast<DxBuffer &>(buffer);
                size = std::min(size, b.desc().size);
                if (!data || !size)
                    return;
                if (b.desc().dynamic)
                {
                    static const bool fullCb = std::getenv("PS2X_RHI_FULL_COPY") && *std::getenv("PS2X_RHI_FULL_COPY") == '1';
                    const bool isConst = hasUsage(b.desc().usage, BufferUsage::Constant);
                    const size_t activeBytes = std::max<size_t>(size, 4);
                    const size_t cbBytes = fullCb ? b.desc().size : alignUp(activeBytes, 256);
                    if (m_recording && directRing())
                    {
                        const UINT64 align = isConst ? 256u : 16u;
                        const size_t n = isConst ? cbBytes : activeBytes;
                        const Slice s = ringAlloc(n, align);
                        std::memcpy(s.data, data, size);
                        if (fullCb && n > size && isConst)
                            std::memset(s.data + size, 0, n - size);
                        b.used = n;
                        b.sliceVa = s.va;
                        b.sliceFrame = m_frameSerial;
                        markBufferDirty(b);
                        return;
                    }
                    // WRITE_DISCARD: the rest of the buffer is undefined in D3D; ours keeps the old bytes. A vertex / index
                    // buffer's slice holds only what was written (rhi_vulkan.cpp, PERFORMANCE.md 27); a constant buffer's
                    // only needs the 256-byte-aligned slice written (PS2X_RHI_FULL_COPY=1 allocates the whole buffer)
                    std::memcpy(b.shadow.data(), data, size);
                    b.used = isConst ? (fullCb ? b.shadow.size() : cbBytes) : activeBytes;
                    b.sliceFrame = 0; // a new slice at the next use
                    markBufferDirty(b);
                    return;
                }
                // a static buffer updated (the renderer never does; its meshes are made once): a new resource with these
                // contents, zeros after them - the draws recorded before keep reading the old one
                std::vector<uint8_t> whole(b.desc().size, 0);
                std::memcpy(whole.data(), data, size);
                b.freeRange();
                makeStatic(b, whole.data(), whole.size());
                markBufferDirty(b);
            }

            void updateBufferRegion(Buffer &buffer, size_t offset, const void *data, size_t size) override
            {
                if (!m_recording || !data || !size)
                    return;
                auto &b = static_cast<DxBuffer &>(buffer);
                if (b.desc().dynamic)
                {
                    std::fprintf(stderr, "[rhi] d3d12 updateBufferRegion requires non-dynamic buffer '%s'\n",
                                 b.desc().name ? b.desc().name : "?");
                    return;
                }
                if (offset > b.desc().size || size > b.desc().size - offset)
                {
                    std::fprintf(stderr, "[rhi] d3d12 updateBufferRegion out of range '%s' (off=%zu size=%zu cap=%zu)\n",
                                 b.desc().name ? b.desc().name : "?", offset, size, b.desc().size);
                    return;
                }
                if (m_inPass)
                    endPassInternal();
                UINT64 baseOff = 0;
                ID3D12Resource *dstRes = bufferResource(b, baseOff);
                if (!dstRes)
                    return;
                transitionBuffer(b, D3D12_RESOURCE_STATE_COPY_DEST);
                flushBarriers();
                (void)stageUploadToBuffer(m_cmd.Get(), dstRes, baseOff + offset, data, size, size);
            }

            void copyBuffer(Buffer &dst, size_t dstOffset, Buffer &src, size_t srcOffset, size_t size) override
            {
                if (!m_recording || !size)
                    return;
                auto &d = static_cast<DxBuffer &>(dst);
                auto &s = static_cast<DxBuffer &>(src);
                if (d.desc().dynamic || s.desc().dynamic)
                {
                    std::fprintf(stderr, "[rhi] d3d12 copyBuffer requires non-dynamic buffers\n");
                    return;
                }
                if (dstOffset > d.desc().size || size > d.desc().size - dstOffset ||
                    srcOffset > s.desc().size || size > s.desc().size - srcOffset)
                {
                    std::fprintf(stderr, "[rhi] d3d12 copyBuffer out of range (dst=%zu+%zu/%zu src=%zu+%zu/%zu)\n",
                                 dstOffset, size, d.desc().size, srcOffset, size, s.desc().size);
                    return;
                }
                if (m_inPass)
                    endPassInternal();
                UINT64 dstBase = 0, srcBase = 0;
                ID3D12Resource *dstRes = bufferResource(d, dstBase);
                ID3D12Resource *srcRes = bufferResource(s, srcBase);
                if (!dstRes || !srcRes)
                    return;
                if (dstRes == srcRes)
                {
                    // Same underlying ID3D12Resource (self-copy or shared BufferPages page): stage through a temp GPU buffer
                    // because D3D12 cannot transition one resource to both COPY_SOURCE and COPY_DEST simultaneously.
                    ComPtr<ID3D12Resource> tmp;
                    const D3D12_HEAP_PROPERTIES heap = heapProps(D3D12_HEAP_TYPE_DEFAULT);
                    const D3D12_RESOURCE_DESC bd = bufferDesc(alignUp(size, 4u));
                    if (FAILED(m_core->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd,
                                                                       D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                       IID_PPV_ARGS(&tmp))))
                    {
                        std::fprintf(stderr, "[rhi] d3d12 copyBuffer temp resource (%zu bytes) failed\n", size);
                        return;
                    }
                    transitionBufferRead(s, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    flushBarriers();
                    m_cmd->CopyBufferRegion(tmp.Get(), 0, srcRes, srcBase + srcOffset, size);
                    barrier(tmp.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    transitionBuffer(d, D3D12_RESOURCE_STATE_COPY_DEST);
                    flushBarriers();
                    m_cmd->CopyBufferRegion(dstRes, dstBase + dstOffset, tmp.Get(), 0, size);
                    m_core->defer([tmp]() mutable { tmp.Reset(); });
                }
                else
                {
                    transitionBufferRead(s, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    transitionBuffer(d, D3D12_RESOURCE_STATE_COPY_DEST);
                    flushBarriers();
                    m_cmd->CopyBufferRegion(dstRes, dstBase + dstOffset, srcRes, srcBase + srcOffset, size);
                }
            }

            std::unique_ptr<Sampler> createSampler(const SamplerDesc &desc) override
            {
                auto s = std::make_unique<DxSampler>(m_core);
                D3D12_SAMPLER_DESC sd{};
                const bool linear = desc.filter == Filter::Linear;
                sd.Filter = linear ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
                if (linear && desc.anisotropy > 1u)
                {
                    sd.Filter = D3D12_FILTER_ANISOTROPIC;
                    sd.MaxAnisotropy = std::min(desc.anisotropy, 16u);
                }
                sd.AddressU = desc.wrapU == Wrap::Repeat ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                sd.AddressV = desc.wrapV == Wrap::Repeat ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                sd.MaxLOD = D3D12_FLOAT32_MAX;
                s->handle = m_core->samplers.alloc();
                m_core->device->CreateSampler(&sd, s->handle);
                return s;
            }

            std::unique_ptr<Pipeline> createPipeline(const PipelineDesc &desc) override
            {
                if (!desc.vertex.data || !desc.pixel.data || !desc.vertex.size || !desc.pixel.size)
                    return nullptr;
                if (desc.bindless && !m_caps.bindlessTextures)
                {
                    std::fprintf(stderr, "[rhi] D3D12 pipeline '%s' rejected (bindless unsupported)\n", desc.name ? desc.name : "?");
                    return nullptr;
                }
                for (const VertexAttribute &a : desc.attributes)
                    if (a.inputSlot >= 2u)
                    {
                        std::fprintf(stderr, "[rhi] D3D12 pipeline '%s' rejected (inputSlot %u >= 2)\n", desc.name ? desc.name : "?",
                                     a.inputSlot);
                        return nullptr;
                    }
                auto p = std::make_unique<DxPipeline>(m_core);
                p->desc = desc;
                p->name = desc.name ? desc.name : "";
                p->desc.name = nullptr;
                const auto *v = static_cast<const uint8_t *>(desc.vertex.data);
                const auto *f = static_cast<const uint8_t *>(desc.pixel.data);
                p->vs.assign(v, v + desc.vertex.size);
                p->ps.assign(f, f + desc.pixel.size);
                p->desc.vertex = {p->vs.data(), p->vs.size()};
                p->desc.pixel = {p->ps.data(), p->ps.size()};
                p->topology = topology(desc.topology);
                return p;
            }

            std::unique_ptr<ComputePipeline> createComputePipeline(const ComputePipelineDesc &desc) override
            {
                if (!desc.compute.data || !desc.compute.size)
                    return nullptr;
                D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
                cd.pRootSignature = m_computeRoot.Get();
                cd.CS = {desc.compute.data, desc.compute.size};
                ComPtr<ID3D12PipelineState> pso;
                const HRESULT hr = m_core->device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
                if (FAILED(hr))
                {
                    std::fprintf(stderr, "[rhi] D3D12 compute pipeline '%s' rejected (%s)\n", desc.name ? desc.name : "?",
                                 hex(hr).c_str());
                    return nullptr;
                }
                setName(pso.Get(), desc.name);
                auto p = std::make_unique<DxComputePipeline>(m_core);
                p->pso = std::move(pso);
                ++g_stats.psos;
                return p;
            }

            // ---- drawing ------------------------------------------------------------------------------------------
            void beginPass(const PassDesc &pass) override
            {
                if (m_inPass)
                    endPassInternal();
                m_pass = pass;
                m_passName = pass.name ? pass.name : "";
                m_pass.name = nullptr;
                m_passColor = nullptr;
                m_passDepth = pass.depth ? static_cast<DxTexture *>(pass.depth) : nullptr;
                m_passToBack = false;
                uint32_t w = m_width, h = m_height;
                if (pass.depthOnly)
                {
                    if (m_passDepth)
                    {
                        w = m_passDepth->desc().width;
                        h = m_passDepth->desc().height;
                    }
                }
                else if (pass.color)
                {
                    m_passColor = static_cast<DxTexture *>(pass.color);
                    w = m_passColor->desc().width;
                    h = m_passColor->desc().height;
                }
                else if (m_offscreen)
                {
                    m_passColor = m_offscreenBack.get();
                    if (m_passColor)
                    {
                        w = m_passColor->desc().width;
                        h = m_passColor->desc().height;
                    }
                }
                else
                {
                    m_passToBack = true;
                    m_backIndex = m_swapchain->GetCurrentBackBufferIndex();
                    if (m_backState[m_backIndex] != D3D12_RESOURCE_STATE_RENDER_TARGET)
                    {
                        barrier(m_backbuffers[m_backIndex].Get(), m_backState[m_backIndex], D3D12_RESOURCE_STATE_RENDER_TARGET);
                        m_backState[m_backIndex] = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    }
                }
                m_passWidth = w;
                m_passHeight = h;
                m_inPass = true;
                ++g_stats.passes;
                if (m_passColor)
                    transition(*m_passColor, D3D12_RESOURCE_STATE_RENDER_TARGET);
                if (m_passDepth)
                    transition(*m_passDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                flushBarriers();
                bindPassTargets();
                if (pass.clearColor && (m_passColor || m_passToBack))
                    m_cmd->ClearRenderTargetView(m_passToBack ? m_backRtv[m_backIndex] : m_passColor->rtv, pass.clearRgba, 0, nullptr);
                if (pass.clearDepth && m_passDepth)
                    m_cmd->ClearDepthStencilView(m_passDepth->dsv, D3D12_CLEAR_FLAG_DEPTH, pass.clearDepthValue, 0, 0, nullptr);
                // as D3D11's beginPass: textures unbound, viewport and scissor the whole target
                for (uint32_t i = 0; i < kTextureSlots; ++i)
                {
                    m_textures[i] = nullptr;
                    m_samplers[i] = nullptr;
                }
                m_extraTexMask = 0;
                m_texturesDirty = true;
                setViewport(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
                setScissor(0, 0, static_cast<int>(w), static_cast<int>(h));
                if (!m_passName.empty())
                    pushMarker(m_passName.c_str());
                m_passMarker = !m_passName.empty();
            }

            void endPass() override { endPassInternal(); }

            void setViewport(float x, float y, float width, float height) override
            {
                const D3D12_VIEWPORT vp{x, y, width, height, 0.0f, 1.0f};
                if (!stateOpt() || m_viewport.TopLeftX != vp.TopLeftX || m_viewport.TopLeftY != vp.TopLeftY ||
                    m_viewport.Width != vp.Width || m_viewport.Height != vp.Height)
                {
                    m_viewport = vp;
                    m_viewportDirty = true;
                }
            }

            void setScissor(int x, int y, int width, int height) override
            {
                const D3D12_RECT sc{x, y, x + std::max(width, 0), y + std::max(height, 0)};
                if (!stateOpt() || m_scissor.left != sc.left || m_scissor.top != sc.top ||
                    m_scissor.right != sc.right || m_scissor.bottom != sc.bottom)
                {
                    m_scissor = sc;
                    m_scissorDirty = true;
                }
            }

            void setBlendConstant(const float rgba[4]) override
            {
                if (!stateOpt() || std::memcmp(m_blend, rgba, sizeof(m_blend)) != 0)
                {
                    std::memcpy(m_blend, rgba, sizeof(m_blend));
                    m_blendDirty = true;
                }
            }

            void setPipeline(Pipeline &pipeline) override { m_pipeline = static_cast<DxPipeline *>(&pipeline); }

            void setVertexBuffer(Buffer &buffer, uint32_t offset) override
            {
                setVertexBufferSlot(0, &buffer, offset, 0);
            }

            void setVertexBufferSlot(uint32_t slot, Buffer *buffer, uint32_t offset, uint32_t stride) override
            {
                if (slot >= 2u)
                    return;
                auto *b = static_cast<DxBuffer *>(buffer);
                if (!stateOpt() || b != m_vbSlots[slot].buffer || offset != m_vbSlots[slot].offset ||
                    stride != m_vbSlots[slot].stride)
                {
                    m_vbSlots[slot] = {b, offset, stride};
                    m_buffersDirty = true;
                }
            }

            void setIndexBuffer(Buffer &buffer, bool uint32Indices) override
            {
                auto *b = static_cast<DxBuffer *>(&buffer);
                if (!stateOpt() || b != m_indexBuffer || uint32Indices != m_index32)
                {
                    m_indexBuffer = b;
                    m_index32 = uint32Indices;
                    m_buffersDirty = true;
                }
            }

            void setTexture(uint32_t slot, Texture *texture, Sampler *sampler) override
            {
                if (slot >= kTextureSlots)
                    return;
                auto *t = static_cast<DxTexture *>(texture);
                auto *s = static_cast<DxSampler *>(sampler);
                if (!stateOpt() || t != m_textures[slot] || s != m_samplers[slot])
                {
                    m_textures[slot] = t;
                    m_samplers[slot] = s;
                    if (slot > 0u)
                    {
                        const uint8_t bit = static_cast<uint8_t>(1u << (slot - 1u));
                        if (t || s)
                            m_extraTexMask |= bit;
                        else
                            m_extraTexMask = static_cast<uint8_t>(m_extraTexMask & ~bit);
                    }
                    m_texturesDirty = true;
                }
            }

            void setConstants(uint32_t slot, Buffer &buffer) override
            {
                if (slot < kUniformSlots)
                {
                    auto *b = static_cast<DxBuffer *>(&buffer);
                    if (!stateOpt() || m_uniforms[slot] != b || (b->desc().dynamic && b->sliceFrame != m_frameSerial))
                    {
                        m_uniforms[slot] = b;
                        m_uniformDirtyMask |= static_cast<uint8_t>(1u << slot);
                    }
                }
            }

            void draw(uint32_t vertexCount, uint32_t firstVertex) override
            {
                if (vertexCount && prepareDraw(false))
                {
                    m_cmd->DrawInstanced(vertexCount, 1, firstVertex, 0);
                    ++g_stats.draws;
                }
            }

            void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex) override
            {
                if (vertexCount && instanceCount && prepareDraw(false))
                {
                    m_cmd->DrawInstanced(vertexCount, instanceCount, firstVertex, 0);
                    ++g_stats.draws;
                }
            }

            void drawIndexed(uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex) override
            {
                drawIndexedInstanced(indexCount, 1u, firstIndex, baseVertex, 0u);
            }

            void drawIndexedInstanced(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t baseVertex,
                                      uint32_t firstInstance) override
            {
                if (m_recording && indexCount && instanceCount && prepareDraw(true))
                {
                    m_cmd->DrawIndexedInstanced(indexCount, instanceCount, firstIndex, baseVertex, firstInstance);
                    ++g_stats.draws;
                }
            }

            void drawIndexedIndirectCount(Buffer &argBuffer, uint64_t argOffset, Buffer &countBuffer, uint64_t countOffset,
                                          uint32_t maxDraws, uint32_t stride) override
            {
                if (!m_inPass || !m_pipeline || !m_indexBuffer || !maxDraws || stride != sizeof(D3D12_DRAW_INDEXED_ARGUMENTS))
                    return;
                if ((argOffset & 3ull) != 0 || (countOffset & 3ull) != 0)
                    return;
                auto &ab = static_cast<DxBuffer &>(argBuffer);
                auto &cb = static_cast<DxBuffer &>(countBuffer);
                if (!hasUsage(ab.desc().usage, BufferUsage::Indirect) || !hasUsage(cb.desc().usage, BufferUsage::Indirect) ||
                    !ab.ownedResource || !cb.ownedResource)
                    return;
                const uint64_t argSpan = uint64_t(maxDraws) * stride;
                if (argOffset > ab.bytes || argSpan > ab.bytes - argOffset ||
                    countOffset > cb.bytes || 4ull > cb.bytes - countOffset)
                    return;
                // Run prepareDraw first so any heap rollover / flushAndWait completes before transitioning indirect buffers.
                if (!prepareDraw(true))
                    return;
                transitionBufferRead(ab, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                transitionBufferRead(cb, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                flushBarriers();
                m_cmd->ExecuteIndirect(m_indirectSig.Get(), maxDraws, ab.ownedResource.Get(), argOffset, cb.ownedResource.Get(),
                                       countOffset);
                ++g_stats.draws;
            }

            // ---- compute / storage / bindless ---------------------------------------------------------------------
            void setComputePipeline(ComputePipeline *pipeline) override
            {
                m_computePipeline = static_cast<DxComputePipeline *>(pipeline);
            }

            void setComputeConstants(uint32_t slot, Buffer *buffer) override
            {
                if (slot < kUniformSlots)
                    m_computeUniforms[slot] = static_cast<DxBuffer *>(buffer);
            }

            void setStorageBuffer(uint32_t slot, Buffer *buffer, bool readOnly, uint64_t offset, uint64_t size) override
            {
                if (slot >= kStorageSlots)
                    return;
                auto *b = static_cast<DxBuffer *>(buffer);
                if (readOnly)
                    m_computeRoBufs[slot] = {b, offset, size};
                else
                    m_computeRwBufs[slot] = {b, offset, size};
            }

            void setGraphicsStorageBuffer(uint32_t slot, Buffer *buffer, uint64_t offset, uint64_t size) override
            {
                if (slot >= kStorageSlots)
                    return;
                auto *b = static_cast<DxBuffer *>(buffer);
                if (!stateOpt() || m_gfxStorage[slot].buf != b || m_gfxStorage[slot].offset != offset ||
                    m_gfxStorage[slot].size != size)
                {
                    m_gfxStorage[slot] = {b, offset, size};
                    m_gfxStorageDirty = true;
                }
            }

            void setStorageTexture(uint32_t slot, Texture *texture, uint32_t mipLevel, bool readOnly) override
            {
                if (slot >= kStorageSlots)
                    return;
                auto *t = static_cast<DxTexture *>(texture);
                if (readOnly)
                    m_computeRoTex[slot] = {t, mipLevel};
                else
                    m_computeRwTex[slot] = {t, mipLevel};
            }

            void dispatch(uint32_t groupX, uint32_t groupY, uint32_t groupZ) override
            {
                if (!m_computePipeline || !m_computePipeline->pso || !groupX || !groupY || !groupZ || !m_recording)
                    return;
                for (uint32_t i = 0; i < kStorageSlots; ++i)
                {
                    DxBuffer *ro = m_computeRoBufs[i].buf;
                    if (!ro || !ro->ownedResource)
                        continue;
                    for (uint32_t j = 0; j < kStorageSlots; ++j)
                        if (m_computeRwBufs[j].buf == ro)
                        {
                            std::fprintf(stderr, "[rhi] d3d12 dispatch: same buffer bound to SRV and UAV ('%s')\n",
                                         ro->desc().name ? ro->desc().name : "?");
                            return;
                        }
                }
                auto roTexReadable = [](const DxTexture *t, uint32_t mip) {
                    return t && (t->samples == 1u || mip == ~0u) && ((t->desc().usage & (UsageSampled | UsageStorage)) || t->mips > 1u);
                };
                for (uint32_t i = 0; i < kStorageSlots; ++i)
                {
                    DxTexture *roTex = m_computeRoTex[i].tex;
                    const uint32_t roMip = m_computeRoTex[i].mip;
                    if (!roTexReadable(roTex, roMip) || (roMip != ~0u && roMip >= roTex->mips))
                        continue;
                    for (uint32_t j = 0; j < kStorageSlots; ++j)
                    {
                        DxTexture *rwTex = m_computeRwTex[j].tex;
                        const uint32_t rwMip = m_computeRwTex[j].mip;
                        if (rwTex == roTex && (rwTex->desc().usage & UsageStorage) && rwMip < rwTex->mips &&
                            (roMip == ~0u || rwMip == roMip))
                        {
                            std::fprintf(stderr,
                                         "[rhi] d3d12 dispatch: same texture subresource bound to SRV and UAV ('%s')\n",
                                         roTex->desc().name ? roTex->desc().name : "?");
                            return;
                        }
                    }
                }
                if (m_inPass)
                    endPassInternal();

                // Resolve shader-visible heap tables before transitioning buffers so any flushAndWait() cannot desync m_submitSerial.
                if (!m_computeSamplerGpu.ptr || m_computeSamplerGen != m_samplerGen)
                {
                    Table st;
                    const SIZE_T defPtr = static_cast<DxSampler *>(m_defaultSampler.get())->handle.ptr;
                    const SIZE_T linPtr = static_cast<DxSampler *>(m_linearSampler.get())->handle.ptr;
                    for (uint32_t i = 0; i < kTextureSlots; ++i)
                        st.h[i] = (i == 1u) ? linPtr : defPtr;
                    m_computeSamplerGpu = samplerTable(st);
                    m_computeSamplerGen = m_samplerGen;
                }

                D3D12_CPU_DESCRIPTOR_HANDLE cpuBase{};
                D3D12_GPU_DESCRIPTOR_HANDLE gpuBase{};
                allocFrameViews(kStorageSlots * 4u, cpuBase, gpuBase);

                auto markBindlessDirty = [&](DxTexture *t) {
                    if (t && t->bindlessRefs > 0u &&
                        std::find(m_bindlessDirtyTextures.begin(), m_bindlessDirtyTextures.end(), t) ==
                            m_bindlessDirtyTextures.end())
                        m_bindlessDirtyTextures.push_back(t);
                };
                for (uint32_t i = 0; i < kStorageSlots; ++i)
                {
                    if (DxTexture *t = m_computeRoTex[i].tex; roTexReadable(t, m_computeRoTex[i].mip))
                    {
                        const uint32_t mip = m_computeRoTex[i].mip;
                        if (mip == ~0u)
                            transition(*t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        else if (mip < t->mips)
                            transitionSubresource(*t, mip, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        markBindlessDirty(t);
                    }
                    if (DxBuffer *b = m_computeRoBufs[i].buf; b && b->ownedResource)
                        transitionBufferRead(*b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    if (DxBuffer *b = m_computeRwBufs[i].buf; b && b->ownedResource && b->uav.ptr)
                        transitionBuffer(*b, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    if (DxTexture *t = m_computeRwTex[i].tex;
                        t && (t->desc().usage & UsageStorage) && m_computeRwTex[i].mip < t->mips)
                    {
                        transitionSubresource(*t, m_computeRwTex[i].mip, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        markBindlessDirty(t);
                    }
                }
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                    if (DxBuffer *cb = m_computeUniforms[i]; cb && !cb->desc().dynamic)
                        transitionBufferRead(*cb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                flushBarriers();

                ID3D12Device *device = m_core->device.Get();
                auto slotCpu = [&](UINT idx) -> D3D12_CPU_DESCRIPTOR_HANDLE {
                    return {cpuBase.ptr + SIZE_T(idx) * m_viewIncrement};
                };
                for (uint32_t i = 0; i < kStorageSlots; ++i)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE roTexSrc = m_nullSrv;
                    if (DxTexture *t = m_computeRoTex[i].tex; roTexReadable(t, m_computeRoTex[i].mip))
                    {
                        const uint32_t mip = m_computeRoTex[i].mip;
                        if (mip == ~0u && t->srv.ptr)
                            roTexSrc = t->srv;
                        else if (mip < t->mips)
                        {
                            const D3D12_CPU_DESCRIPTOR_HANDLE h = ensureLevelSrv(*t, mip);
                            if (h.ptr)
                                roTexSrc = h;
                        }
                    }
                    device->CopyDescriptorsSimple(1, slotCpu(i), roTexSrc, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                    copyBufferStorageDescriptor(slotCpu(kStorageSlots + i), m_computeRoBufs[i].buf, true,
                                                m_computeRoBufs[i].offset, m_computeRoBufs[i].size);
                    copyBufferStorageDescriptor(slotCpu(kStorageSlots * 2u + i), m_computeRwBufs[i].buf, false,
                                                m_computeRwBufs[i].offset, m_computeRwBufs[i].size);

                    D3D12_CPU_DESCRIPTOR_HANDLE rwTexSrc = m_nullTextureUav;
                    if (DxTexture *t = m_computeRwTex[i].tex;
                        t && (t->desc().usage & UsageStorage) && m_computeRwTex[i].mip < t->mips)
                    {
                        const D3D12_CPU_DESCRIPTOR_HANDLE h = ensureLevelUav(*t, m_computeRwTex[i].mip);
                        if (h.ptr)
                            rwTexSrc = h;
                    }
                    device->CopyDescriptorsSimple(1, slotCpu(kStorageSlots * 3u + i), rwTexSrc,
                                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }

                m_cmd->SetComputeRootSignature(m_computeRoot.Get());
                m_cmd->SetPipelineState(m_computePipeline->pso.Get());
                m_boundPso = nullptr; // PSO slot is shared between graphics and compute
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                {
                    UINT size = 0;
                    const D3D12_GPU_VIRTUAL_ADDRESS va = m_computeUniforms[i] ? addressOf(*m_computeUniforms[i], size) : m_zeroVa;
                    m_cmd->SetComputeRootConstantBufferView(i, va);
                }
                m_cmd->SetComputeRootDescriptorTable(4, {gpuBase.ptr + UINT64(0) * m_viewIncrement});
                m_cmd->SetComputeRootDescriptorTable(5, {gpuBase.ptr + UINT64(kStorageSlots) * m_viewIncrement});
                m_cmd->SetComputeRootDescriptorTable(6, {gpuBase.ptr + UINT64(kStorageSlots * 2u) * m_viewIncrement});
                m_cmd->SetComputeRootDescriptorTable(7, {gpuBase.ptr + UINT64(kStorageSlots * 3u) * m_viewIncrement});
                m_cmd->SetComputeRootDescriptorTable(8, m_computeSamplerGpu);
                m_cmd->Dispatch(groupX, groupY, groupZ);
            }

            // ---- FSR 3.1 / 4.1 (rhi/fsr.h) --------------------------------------------------------------------------
            bool temporalUpscalerAvailable(TemporalUpscaler version) override { return fsr().available(version); }

            bool temporalUpscale(const TemporalUpscaleDesc &d) override
            {
                if (m_inPass)
                    endPassInternal();
                if (!m_recording || !fsr().prepare(d, [this] { flushAndWait(); }))
                    return false;
                DxTexture *in[3] = {static_cast<DxTexture *>(d.color), static_cast<DxTexture *>(d.depth), static_cast<DxTexture *>(d.motion)};
                auto &out = *static_cast<DxTexture *>(d.output);
                FfxApiResource r[3];
                for (int i = 0; i < 3; ++i)
                {
                    transition(*in[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    r[i] = ffxApiGetResourceDX12(in[i]->resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                }
                r[1].description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT; // (the depth's resource is typeless)
                transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                flushBarriers();
                pushMarker("fsr");
                const bool ok = fsr().record(m_cmd.Get(), d, r[0], r[1], r[2],
                                             ffxApiGetResourceDX12(out.resource.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS));
                popMarker();
                for (DxTexture *t : in)
                    transition(*t, t->resting);
                transition(out, out.resting);
                bindListState();
                return ok;
            }

            fsr::Upscaler &fsr()
            {
                if (!m_fsr)
                {
                    m_fsrBackend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
                    m_fsrBackend.device = m_core->device.Get();
                    m_fsr = std::make_unique<fsr::Upscaler>(L"amd_fidelityfx_loader_dx12.dll", m_core->device.Get(), &m_fsrBackend.header);
                }
                return *m_fsr;
            }

            void uavBarrier(Buffer *buffer, Texture *texture) override
            {
                if (m_inPass)
                    endPassInternal();
                if (!m_recording)
                    return;
                if (!buffer && !texture)
                {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b.UAV.pResource = nullptr;
                    m_barriers.push_back(b);
                }
                else
                {
                    if (buffer)
                    {
                        auto *bx = static_cast<DxBuffer *>(buffer);
                        if (bx->ownedResource)
                        {
                            D3D12_RESOURCE_BARRIER b{};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            b.UAV.pResource = bx->ownedResource.Get();
                            m_barriers.push_back(b);
                        }
                    }
                    if (texture)
                    {
                        auto *tx = static_cast<DxTexture *>(texture);
                        if (tx->resource)
                        {
                            D3D12_RESOURCE_BARRIER b{};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            b.UAV.pResource = tx->resource.Get();
                            m_barriers.push_back(b);
                        }
                    }
                }
            }

            uint32_t registerBindlessTexture(Texture *texture, Sampler *sampler) override
            {
                (void)sampler;
                if (!m_caps.bindlessTextures || !texture || m_bindlessActive.empty())
                    return 0u;
                auto *t = static_cast<DxTexture *>(texture);
                if (t->samples != 1u || !t->srv.ptr || t->resting != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
                    return 0u;
                const UINT slot = m_core->allocBindlessSlot();
                if (slot == 0u || slot >= kMaxBindless)
                    return 0u;
                const D3D12_CPU_DESCRIPTOR_HANDLE dst{m_views->GetCPUDescriptorHandleForHeapStart().ptr +
                                                    SIZE_T(kBindlessSrvBase + slot) * m_viewIncrement};
                m_core->device->CopyDescriptorsSimple(1, dst, t->srv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                m_bindlessActive[slot] = true;
                m_bindlessSlots[slot] = t;
                ++t->bindlessRefs;
                if ((!t->subState.empty() || t->state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) &&
                    std::find(m_bindlessDirtyTextures.begin(), m_bindlessDirtyTextures.end(), t) ==
                        m_bindlessDirtyTextures.end())
                    m_bindlessDirtyTextures.push_back(t);
                return slot;
            }

            void unregisterBindlessTexture(uint32_t slot) override
            {
                if (!m_caps.bindlessTextures || m_bindlessActive.empty() || slot == 0u || slot >= kMaxBindless ||
                    !m_bindlessActive[slot])
                    return;
                m_bindlessActive[slot] = false;
                if (DxTexture *t = m_bindlessSlots[slot])
                {
                    if (t->bindlessRefs > 0u)
                        --t->bindlessRefs;
                    m_bindlessSlots[slot] = nullptr;
                }
                Core *c = m_core.get();
                ComPtr<ID3D12DescriptorHeap> views = m_views;
                const D3D12_CPU_DESCRIPTOR_HANDLE nullSrv = m_nullSrv;
                const UINT inc = m_viewIncrement;
                c->defer([c, views, nullSrv, inc, slot] {
                    if (c->alive && views && nullSrv.ptr)
                    {
                        const D3D12_CPU_DESCRIPTOR_HANDLE dst{views->GetCPUDescriptorHandleForHeapStart().ptr +
                                                            SIZE_T(kBindlessSrvBase + slot) * inc};
                        c->device->CopyDescriptorsSimple(1, dst, nullSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                    c->freeBindlessSlot(slot);
                });
            }

            void setBindlessSampler(uint32_t slot, Sampler *sampler) override
            {
                if (!m_caps.bindlessTextures || !m_samplerHeap || slot >= kBindlessSamplers)
                    return;
                DxSampler *s = sampler ? static_cast<DxSampler *>(sampler)
                                       : static_cast<DxSampler *>(slot == 1u ? m_linearSampler.get() : m_defaultSampler.get());
                if (!s || !s->handle.ptr)
                    return;
                const D3D12_CPU_DESCRIPTOR_HANDLE dst{m_samplerHeap->GetCPUDescriptorHandleForHeapStart().ptr +
                                                      SIZE_T(kBindlessSamplerBase + slot) * m_samplerIncrement};
                m_core->device->CopyDescriptorsSimple(1, dst, s->handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            }

            void pushMarker(const char *name) override
            {
                if (!name || !m_recording)
                    return;
                m_cmd->BeginEvent(1, name, static_cast<UINT>(std::strlen(name) + 1)); // 1: an ANSI string (PIX's encoding)
                ++m_markerDepth;
            }

            void popMarker() override
            {
                if (m_markerDepth <= 0 || !m_recording)
                    return;
                m_cmd->EndEvent();
                --m_markerDepth;
            }

            // ---- swapchain ----------------------------------------------------------------------------------------
            void backbufferSize(uint32_t &width, uint32_t &height) const override
            {
                width = m_width;
                height = m_height;
            }

            void resize(uint32_t width, uint32_t height) override
            {
                if (!width || !height || (width == m_width && height == m_height))
                    return;
                if (m_offscreen)
                {
                    endPassInternal();
                    const uint32_t prevW = m_width, prevH = m_height;
                    m_width = width;
                    m_height = height;
                    std::unique_ptr<DxTexture> oldBack = std::move(m_offscreenBack);
                    if (!makeOffscreenBack())
                    {
                        m_width = prevW;
                        m_height = prevH;
                        m_offscreenBack = std::move(oldBack);
                        std::fprintf(stderr, "[rhi] D3D12 offscreen resize %ux%u failed\n", width, height);
                    }
                    return;
                }
                // the work so far runs to the end, the buffers are made again, recording goes on
                endPassInternal();
                backToPresent();
                flushBarriers();
                submit(false);
                waitIdle();
                for (UINT i = 0; i < kBackbuffers; ++i)
                    m_backbuffers[i].Reset();
                if (FAILED(m_swapchain->ResizeBuffers(kBackbuffers, width, height, DXGI_FORMAT_UNKNOWN, m_swapFlags)))
                    std::fprintf(stderr, "[rhi] D3D12 ResizeBuffers %ux%u failed\n", width, height);
                else
                {
                    m_width = width;
                    m_height = height;
                }
                makeBackbufferViews();
                beginCommands();
            }

            void present(PresentMode mode) override
            {
                endPassInternal();
                backToPresent();
                flushBarriers();
                submit(true);
                if (!m_offscreen && m_swapchain)
                {
                    const bool tearing = mode == PresentMode::Tearing && (m_swapFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
                    HRESULT hr;
                    {
                        Span span(t_spans.present);
                        hr = m_swapchain->Present(mode == PresentMode::Vsync ? 1u : 0u, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u);
                    }
                    if ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) && !m_lostReported)
                    {
                        m_lostReported = true;
                        std::fprintf(stderr, "[rhi] graphics device lost (0x%08X, reason 0x%08X)\n", static_cast<unsigned>(hr),
                                     static_cast<unsigned>(m_core->device->GetDeviceRemovedReason()));
                    }
                }
                printDebugMessages();
                if (statsOn())
                    reportStats();
                beginFrame();
                reportSpike();
            }

            // ---- Dear ImGui: drawn through the RHI by render::UiRenderer (as Vulkan) ---------------------------------
            bool uiInit() override { return false; }
            void uiNewFrame() override {}
            void uiRender(void *) override {}
            void uiShutdown() override {}

        private:
            // after the frame's beginFrame (its fence wait counted)
            void reportSpike()
            {
                if (spikeMs() <= 0.0)
                {
                    t_spans = {};
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                const double span = std::chrono::duration<double, std::milli>(now - m_spikeFrameEnd).count();
                const Spans f = t_spans;
                t_spans = {};
                const bool known = m_spikeFrameEnd.time_since_epoch().count() != 0;
                m_spikeFrameEnd = now;
                if (spikeMs() <= 0.0 || !known || span <= spikeMs())
                    return;
                std::fprintf(stderr,
                             "[rhi-spike] d3d12 frame %.1f ms: pipelines %u (%.1f ms), textures %u (%.1f ms), buffers %u (%.1f ms), "
                             "memory %u (%.1f ms), GPU waits %u (%.1f ms, %u flushes), present %.1f ms, freed %u (%.1f ms)\n",
                             span, f.psos, f.pso, f.textures, f.texture, f.buffers, f.buffer, f.memories, f.memory, f.waits, f.wait,
                             f.flushes, f.present, f.collected, f.collect);
            }

            void reportStats()
            {
                ++g_stats.frames;
                static auto last = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();
                if (now - last < std::chrono::seconds(5))
                    return;
                last = now;
                const double f = static_cast<double>(std::max<uint64_t>(1, g_stats.frames.exchange(0)));
                std::fprintf(stderr,
                             "[rhi-stats] d3d12 per frame: %.0f draws, %.0f passes, %.0f barriers (%.0f calls), %.1f texture uploads "
                             "(%.0f KB), %.2f textures made, %.2f buffers made, %.2f pipelines made, %.0f tables, %.2f fence waits\n",
                             g_stats.draws.exchange(0) / f, g_stats.passes.exchange(0) / f, g_stats.barriers.exchange(0) / f,
                             g_stats.barrierCalls.exchange(0) / f, g_stats.uploads.exchange(0) / f, g_stats.uploadBytes.exchange(0) / f / 1024.0,
                             g_stats.textures.exchange(0) / f, g_stats.buffers.exchange(0) / f, g_stats.psos.exchange(0) / f,
                             g_stats.tables.exchange(0) / f, g_stats.waits.exchange(0) / f);
            }

            // PS2X_RHI_DEBUG=1: the debug layer's warnings and errors into the log (the first 500)
            void printDebugMessages()
            {
                if (!m_infoQueue)
                    return;
                const UINT64 n = m_infoQueue->GetNumStoredMessages();
                for (UINT64 i = 0; i < n && m_debugPrinted < 500u; ++i)
                {
                    SIZE_T size = 0;
                    if (FAILED(m_infoQueue->GetMessage(i, nullptr, &size)) || !size)
                        continue;
                    std::vector<uint8_t> buffer(size);
                    auto *m = reinterpret_cast<D3D12_MESSAGE *>(buffer.data());
                    if (FAILED(m_infoQueue->GetMessage(i, m, &size)) || m->Severity > D3D12_MESSAGE_SEVERITY_WARNING ||
                        std::strstr(m->pDescription, "did not pass any clear value")) // (clears to any colour: no use)
                        continue;
                    std::fprintf(stderr, "[rhi] d3d12 %s: %s\n", m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning",
                                 m->pDescription);
                    ++m_debugPrinted;
                }
                m_infoQueue->ClearStoredMessages();
            }

            // ---- set-up -------------------------------------------------------------------------------------------
            bool createRootSignature(std::string &error)
            {
                D3D12_DESCRIPTOR_RANGE textures{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kTextureSlots, 0, 0, 0};
                D3D12_DESCRIPTOR_RANGE samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kTextureSlots, 0, 0, 0};
                D3D12_DESCRIPTOR_RANGE gfxStorage{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kStorageSlots, 8, 0, 0};
                D3D12_DESCRIPTOR_RANGE bindlessSrv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxBindless, 0, 1, 0};
                D3D12_DESCRIPTOR_RANGE bindlessSamplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kBindlessSamplers, 0, 1, 0};
                D3D12_ROOT_PARAMETER params[kUniformSlots + 5]{};
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                {
                    params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                    params[i].Descriptor.ShaderRegister = i;
                    params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                }
                params[kRootTextures].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[kRootTextures].DescriptorTable = {1, &textures};
                params[kRootTextures].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                params[kRootSamplers].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[kRootSamplers].DescriptorTable = {1, &samplers};
                params[kRootSamplers].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                params[kRootGfxStorage].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[kRootGfxStorage].DescriptorTable = {1, &gfxStorage};
                params[kRootGfxStorage].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                params[kRootBindlessSrv].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[kRootBindlessSrv].DescriptorTable = {1, &bindlessSrv};
                params[kRootBindlessSrv].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                params[kRootBindlessSamplers].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[kRootBindlessSamplers].DescriptorTable = {1, &bindlessSamplers};
                params[kRootBindlessSamplers].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                const UINT gfxParamCount = m_caps.bindlessTextures ? (kUniformSlots + 5u) : (kUniformSlots + 3u);
                const D3D12_ROOT_SIGNATURE_DESC rd{gfxParamCount, params, 0, nullptr,
                                                   D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
                ComPtr<ID3DBlob> blob, errors;
                if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
                    FAILED(m_core->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_root))))
                {
                    error = "D3D12 root signature failed";
                    if (errors)
                        error += std::string(": ") + static_cast<const char *>(errors->GetBufferPointer());
                    return false;
                }

                D3D12_DESCRIPTOR_RANGE cTexSrv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kStorageSlots, 0, 0, 0};
                D3D12_DESCRIPTOR_RANGE cBufSrv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kStorageSlots, 8, 0, 0};
                D3D12_DESCRIPTOR_RANGE cBufUav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kStorageSlots, 0, 0, 0};
                D3D12_DESCRIPTOR_RANGE cTexUav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kStorageSlots, 8, 0, 0};
                D3D12_DESCRIPTOR_RANGE cSamp{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kStorageSlots, 0, 0, 0};
                D3D12_ROOT_PARAMETER cParams[kUniformSlots + 5]{};
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                {
                    cParams[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                    cParams[i].Descriptor.ShaderRegister = i;
                    cParams[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                }
                cParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                cParams[4].DescriptorTable = {1, &cTexSrv};
                cParams[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                cParams[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                cParams[5].DescriptorTable = {1, &cBufSrv};
                cParams[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                cParams[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                cParams[6].DescriptorTable = {1, &cBufUav};
                cParams[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                cParams[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                cParams[7].DescriptorTable = {1, &cTexUav};
                cParams[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                cParams[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                cParams[8].DescriptorTable = {1, &cSamp};
                cParams[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                const D3D12_ROOT_SIGNATURE_DESC crd{kUniformSlots + 5u, cParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
                ComPtr<ID3DBlob> cBlob, cErrors;
                if (FAILED(D3D12SerializeRootSignature(&crd, D3D_ROOT_SIGNATURE_VERSION_1, &cBlob, &cErrors)) ||
                    FAILED(m_core->device->CreateRootSignature(0, cBlob->GetBufferPointer(), cBlob->GetBufferSize(),
                                                               IID_PPV_ARGS(&m_computeRoot))))
                {
                    error = "D3D12 compute root signature failed";
                    if (cErrors)
                        error += std::string(": ") + static_cast<const char *>(cErrors->GetBufferPointer());
                    return false;
                }

                D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
                argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
                sigDesc.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
                sigDesc.NumArgumentDescs = 1;
                sigDesc.pArgumentDescs = &argDesc;
                if (FAILED(m_core->device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&m_indirectSig))))
                {
                    error = "D3D12 command signature failed";
                    return false;
                }
                return true;
            }

            bool createHeaps(std::string &error)
            {
                ID3D12Device *device = m_core->device.Get();
                const UINT viewCount =
                    kViewsPerFrame * kFrames + kPersistTables * kTextureSlots + (m_caps.bindlessTextures ? kMaxBindless : 0u);
                const D3D12_DESCRIPTOR_HEAP_DESC vd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, viewCount,
                                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
                const D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeap, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
                if (FAILED(device->CreateDescriptorHeap(&vd, IID_PPV_ARGS(&m_views))) ||
                    FAILED(device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&m_samplerHeap))))
                {
                    error = "D3D12 shader-visible descriptor heaps failed";
                    return false;
                }
                m_viewIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                m_samplerIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                return true;
            }

            bool makeOffscreenBack()
            {
                TextureDesc td;
                td.width = m_width;
                td.height = m_height;
                td.format = Format::RGBA8;
                td.usage = UsageRenderTarget | UsageSampled;
                td.name = "back buffer (off-screen)";
                m_offscreenBack = makeTexture(td, false);
                return m_offscreenBack != nullptr;
            }

            bool makeBackbufferViews()
            {
                for (UINT i = 0; i < kBackbuffers; ++i)
                {
                    if (FAILED(m_swapchain->GetBuffer(i, IID_PPV_ARGS(&m_backbuffers[i]))))
                    {
                        std::fprintf(stderr, "[rhi] D3D12 back buffer %u missing\n", i);
                        return false;
                    }
                    m_core->device->CreateRenderTargetView(m_backbuffers[i].Get(), nullptr, m_backRtv[i]);
                    m_backState[i] = D3D12_RESOURCE_STATE_PRESENT;
                }
                return true;
            }

            // The resource and its views, no contents yet. Thread-safe: only device calls and the descriptor pools.
            // `copied`: first contents come by a copy (made in COPY_DEST), else made in the state it rests in.
            std::unique_ptr<DxTexture> makeTexture(const TextureDesc &desc, bool copied, bool fromLevels = false)
            {
                TextureDesc sized = desc;
                sized.width = std::max(1u, desc.width);
                sized.height = std::max(1u, desc.height);
                const uint32_t w = sized.width, h = sized.height;
                const bool msaa = desc.samples > 1u;
                const bool isStorage = (desc.usage & UsageStorage) != 0;
                if (isStorage && (msaa || blockCompressed(desc.format) || desc.format == Format::BGRA8 ||
                                  desc.format == Format::Unknown || (desc.usage & (UsageDynamic | UsageDepth))))
                {
                    std::fprintf(stderr,
                                 "[rhi] D3D12 storage texture '%s' rejected (requires single-sampled non-depth non-dynamic uncompressed)\n",
                                 desc.name ? desc.name : "?");
                    return nullptr;
                }
                auto t = std::make_unique<DxTexture>(m_core, sized);
                t->samples = msaa ? desc.samples : 1u;
                t->mips = 1;
                if (desc.mipLevels != 1u && !msaa)
                {
                    uint32_t full = 1;
                    for (uint32_t s = std::max(w, h); s > 1u; s >>= 1)
                        ++full;
                    t->mips = desc.mipLevels == 0 ? full : std::min(desc.mipLevels, full);
                }
                t->format = resourceFormat(desc.format);
                const bool sampled = (desc.usage & UsageSampled) || isStorage || t->mips > 1u;
                // [gta-recomp] Pre-built mip chains (createTextureLevels) never run generateMips(); setting
                // ALLOW_RENDER_TARGET on them previously defeated TextureHeaps placed allocation and forced ~440 us
                // CreateCommittedResource per texture (#113). PS2X_D3D12_PLACED_TEXTURES=0 restores the old flag.
                static const bool placedPrebuiltMips = [] {
                    const char *e = std::getenv("PS2X_D3D12_PLACED_TEXTURES");
                    return !(e && *e == '0');
                }();
                // a chain generateMips may draw: its levels are targets (never block-compressed: those come as data)
                const bool drawnChain = t->mips > 1u && !blockCompressed(desc.format) && (!fromLevels || !placedPrebuiltMips);
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = w;
                rd.Height = h;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = static_cast<UINT16>(t->mips);
                rd.Format = t->format;
                rd.SampleDesc.Count = t->samples;
                rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                if ((desc.usage & UsageRenderTarget) || drawnChain)
                    rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                if (desc.usage & UsageDepth)
                    rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
                if (isStorage)
                    rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                t->resting = (desc.usage & UsageSampled) || t->mips > 1u ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                             : (desc.usage & UsageRenderTarget)         ? D3D12_RESOURCE_STATE_RENDER_TARGET
                             : (desc.usage & UsageDepth)                ? D3D12_RESOURCE_STATE_DEPTH_WRITE
                             : isStorage                                ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                                                        : D3D12_RESOURCE_STATE_COMMON;
                t->state = copied ? D3D12_RESOURCE_STATE_COPY_DEST : t->resting;
                const D3D12_HEAP_PROPERTIES heap = heapProps(D3D12_HEAP_TYPE_DEFAULT);
                HRESULT hr = E_FAIL;
                {
                    Span span(t_spans.texture);
                    ++t_spans.textures;
                    ID3D12Device *dev = m_core->device.Get();
                    // placed when it is a plain sampled texture whose contents come by a copy (placed memory starts
                    // undefined): 4 KB alignment for the small ones (<= 64 KB top mip per D3D12 spec), else 64 KB
                    if (copied &&
                        !(rd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) &&
                        t->samples == 1u)
                    {
                        const UINT64 topMipBytes = static_cast<UINT64>(rowBytes(desc.format, w)) * rowCount(desc.format, h);
                        if (topMipBytes <= 65536ull)
                            rd.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
                        else
                            rd.Alignment = 0;
                        D3D12_RESOURCE_ALLOCATION_INFO info = dev->GetResourceAllocationInfo(0, 1, &rd);
                        if (rd.Alignment != 0 && info.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT)
                        {
                            rd.Alignment = 0;
                            info = dev->GetResourceAllocationInfo(0, 1, &rd);
                        }
                        UINT64 offset = 0;
                        if (info.SizeInBytes != UINT64_MAX)
                            if (TextureHeaps::Heap *h = m_core->textureHeaps.alloc(dev, info.SizeInBytes, info.Alignment, offset))
                            {
                                hr = dev->CreatePlacedResource(h->heap.Get(), offset, &rd, t->state, nullptr, IID_PPV_ARGS(&t->resource));
                                if (SUCCEEDED(hr))
                                {
                                    t->placedHeap = h;
                                    t->placedOffset = offset;
                                    t->placedSize = info.SizeInBytes;
                                }
                                else
                                    m_core->textureHeaps.release(h, offset, info.SizeInBytes);
                            }
                        rd.Alignment = 0;
                    }
                    if (!t->resource)
                        hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, t->state, nullptr, IID_PPV_ARGS(&t->resource));
                }
                if (FAILED(hr))
                {
                    std::fprintf(stderr, "[rhi] D3D12 texture %ux%u failed (%s)\n", w, h, hex(hr).c_str());
                    return nullptr;
                }
                setName(t->resource.Get(), desc.name);
                ++g_stats.textures;
                static const bool logCreates = std::getenv("PS2X_RHI_LOG_CREATES") != nullptr;
                if (logCreates && w * h >= 256u * 256u)
                {
                    static std::atomic<uint64_t> created{0};
                    if (++created <= 2000u)
                        std::fprintf(stderr, "[rhi] create %ux%u x%u '%s'\n", w, h, t->samples, desc.name ? desc.name : "");
                }
                ID3D12Device *device = m_core->device.Get();
                if (sampled)
                {
                    t->srv = m_core->srvs.alloc();
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.Format = viewFormat(desc.format);
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    if (msaa)
                        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
                    else
                    {
                        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        sv.Texture2D.MipLevels = t->mips;
                    }
                    device->CreateShaderResourceView(t->resource.Get(), &sv, t->srv);
                }
                if (desc.usage & UsageRenderTarget)
                {
                    t->rtv = m_core->rtvs.alloc();
                    D3D12_RENDER_TARGET_VIEW_DESC rv{};
                    rv.Format = t->format;
                    rv.ViewDimension = msaa ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
                    device->CreateRenderTargetView(t->resource.Get(), &rv, t->rtv);
                }
                if (desc.usage & UsageDepth)
                {
                    t->dsv = m_core->dsvs.alloc();
                    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
                    dv.Format = DXGI_FORMAT_D32_FLOAT;
                    dv.ViewDimension = msaa ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
                    device->CreateDepthStencilView(t->resource.Get(), &dv, t->dsv);
                }
                return t;
            }

            bool makeStatic(DxBuffer &b, const void *data, size_t size)
            {
                const bool isStorage = hasUsage(b.desc().usage, BufferUsage::Storage);
                const bool isIndirect = hasUsage(b.desc().usage, BufferUsage::Indirect);
                if (isStorage || isIndirect)
                {
                    const UINT64 minBytes = std::max<UINT64>(b.desc().size, std::max<UINT64>(b.desc().elementStride, 4u));
                    const UINT64 bytes = alignUp(minBytes, 4u);
                    const D3D12_HEAP_PROPERTIES heap = heapProps(D3D12_HEAP_TYPE_DEFAULT);
                    D3D12_RESOURCE_DESC bd = bufferDesc(bytes);
                    if (isStorage)
                        bd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    Span span(t_spans.buffer);
                    ++t_spans.buffers;
                    if (FAILED(m_core->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON,
                                                                       nullptr, IID_PPV_ARGS(&b.ownedResource))))
                    {
                        std::fprintf(stderr, "[rhi] D3D12 storage/indirect buffer %zu bytes failed\n", b.desc().size);
                        return false;
                    }
                    setName(b.ownedResource.Get(), b.desc().name);
                    b.ownedVa = b.ownedResource->GetGPUVirtualAddress();
                    b.ownedState = D3D12_RESOURCE_STATE_COMMON;
                    b.ownedStateSerial = 0;
                    b.bytes = bytes;
                    ++g_stats.buffers;

                    const size_t n = data ? std::min<size_t>(size, bytes) : 0;
                    if (!stageUploadToBuffer(initCmd(), b.ownedResource.Get(), 0, data, n, bytes))
                    {
                        b.freeRange();
                        return false;
                    }

                    b.srv = m_core->srvs.alloc();
                    if (!writeBufferStorageView(b.srv, b, true, 0, bytes))
                    {
                        b.freeRange();
                        return false;
                    }
                    if (isStorage)
                    {
                        b.uav = m_core->srvs.alloc();
                        if (!writeBufferStorageView(b.uav, b, false, 0, bytes))
                        {
                            b.freeRange();
                            return false;
                        }
                    }
                    return true;
                }
                const UINT64 bytes = BufferPages::rounded(std::max<size_t>(b.desc().size, 4));
                UINT64 offset = 0;
                Span span(t_spans.buffer);
                ++t_spans.buffers;
                BufferPages::Page *page = m_core->bufferPages.alloc(m_core->device.Get(), bytes, offset);
                if (!page)
                {
                    std::fprintf(stderr, "[rhi] D3D12 buffer %zu bytes failed\n", b.desc().size);
                    return false;
                }
                b.page = page;
                b.offset = offset;
                b.bytes = bytes;
                ++g_stats.buffers;
                // the data (zeros after it: a range may have held another buffer) in the set-up commands. The page is
                // promoted from COMMON to COPY_DEST there and decays back after that submit; the draws promote it to
                // their read states
                const size_t n = data ? std::min<size_t>(size, bytes) : 0;
                return stageUploadToBuffer(initCmd(), page->buffer.Get(), offset, data, n, bytes);
            }

            // ---- frames and command lists -------------------------------------------------------------------------
            FrameSlot &frame() { return m_frames[m_core->frame]; }

            ComPtr<ID3D12GraphicsCommandList> newList()
            {
                FrameSlot &f = frame();
                if (f.used == f.allocators.size())
                {
                    ComPtr<ID3D12CommandAllocator> a;
                    m_core->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
                    f.allocators.push_back(a);
                }
                ID3D12CommandAllocator *a = f.allocators[f.used++].Get();
                ComPtr<ID3D12GraphicsCommandList> list;
                if (!m_freeLists.empty())
                {
                    list = std::move(m_freeLists.back());
                    m_freeLists.pop_back();
                    list->Reset(a, nullptr);
                }
                else
                    m_core->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&list));
                return list;
            }

            // The commands of a frame (or of the part after a wait): the main list and a set-up list for new resources'
            // first contents, submitted before it
            void beginCommands()
            {
                m_cmd = newList();
                m_init.Reset();
                m_recording = true;
                bindListState();
                m_markerDepth = 0;
            }

            // What every draw relies on, and nothing else: a new list has no state, and one somebody else recorded into
            // (temporalUpscale) not ours - everything is set again at the next draw
            void bindListState()
            {
                ID3D12DescriptorHeap *heaps[2] = {m_views.Get(), m_samplerHeap.Get()};
                m_cmd->SetDescriptorHeaps(2, heaps);
                m_cmd->SetGraphicsRootSignature(m_root.Get());
                if (m_caps.bindlessTextures)
                {
                    m_cmd->SetGraphicsRootDescriptorTable(kRootBindlessSrv, m_bindlessSrvGpu);
                    m_cmd->SetGraphicsRootDescriptorTable(kRootBindlessSamplers, m_bindlessSamplerGpu);
                }
                m_boundPso = nullptr;
                m_emittedTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
                std::fill(std::begin(m_emittedCbv), std::end(m_emittedCbv), D3D12_GPU_VIRTUAL_ADDRESS(~0ull));
                m_emittedTextures = m_emittedSamplers = ~0ull;
                m_emittedGfxStorage = {};
                m_lastViewsValid = m_lastSamplersValid = false;
                m_emittedVb[0] = {};
                m_emittedVb[1] = {};
                m_emittedIb = {};
                m_emittedViewportValid = m_emittedScissorValid = m_emittedBlendValid = false;
                m_texturesDirty = m_gfxStorageDirty = m_buffersDirty = m_viewportDirty = m_scissorDirty = m_blendDirty = true;
                m_uniformDirtyMask = static_cast<uint8_t>((1u << kUniformSlots) - 1u);
            }

            ID3D12GraphicsCommandList *initCmd()
            {
                if (!m_init)
                    m_init = newList();
                return m_init.Get();
            }

            void beginFrame()
            {
                m_core->owner.store(std::this_thread::get_id(), std::memory_order_relaxed);
                m_core->frame = (m_core->frame + 1) % kFrames;
                FrameSlot &f = frame();
                waitFor(f.fence);
                {
                    Span span(t_spans.collect);
                    t_spans.collected += static_cast<uint32_t>(m_core->garbage[m_core->frame].size());
                    m_core->collect(m_core->frame);
                }
                for (size_t i = 0; i < f.used; ++i)
                    f.allocators[i]->Reset();
                f.used = 0;
                for (Ring::Chunk &c : f.ring.chunks)
                    c.used = 0;
                f.ring.current = 0;
                f.viewsUsed = 0;
                f.tables.clear();
                ++m_frameSerial;
                beginCommands();
            }

            // Ends the lists and submits them (set-up first); `final`: the frame's last submit (its fence)
            void submit(bool final)
            {
                if (!m_recording)
                    return;
                for (; m_markerDepth > 0; --m_markerDepth) // events end with their list
                    m_cmd->EndEvent();
                drainStaged();
                flushBarriers();
                if (m_init)
                {
                    m_init->Close();
                    ID3D12CommandList *lists[1] = {m_init.Get()};
                    m_queue->ExecuteCommandLists(1, lists); // its own submit: buffers it wrote decay to COMMON after it
                    m_freeLists.push_back(std::move(m_init));
                }
                m_cmd->Close();
                ID3D12CommandList *lists[1] = {m_cmd.Get()};
                m_queue->ExecuteCommandLists(1, lists);
                ++m_submitSerial; // buffers decay back to D3D12_RESOURCE_STATE_COMMON across ExecuteCommandLists
                m_freeLists.push_back(std::move(m_cmd));
                if (final || !m_pendingReadbacks.empty())
                {
                    m_queue->Signal(m_fence.Get(), ++m_fenceValue);
                    if (final)
                        frame().fence = m_fenceValue;
                    for (auto &rb : m_pendingReadbacks)
                        rb->targetFence.store(m_fenceValue, std::memory_order_release);
                    m_pendingReadbacks.clear();
                }
                m_recording = false;
            }

            void waitFor(UINT64 value)
            {
                if (!value || m_fence->GetCompletedValue() >= value)
                    return;
                ++g_stats.waits;
                Span span(t_spans.wait);
                ++t_spans.waits;
                m_fence->SetEventOnCompletion(value, m_fenceEvent);
                WaitForSingleObject(m_fenceEvent, INFINITE);
            }

            void waitIdle()
            {
                if (!m_queue || !m_fence)
                    return;
                m_queue->Signal(m_fence.Get(), ++m_fenceValue);
                waitFor(m_fenceValue);
            }

            // The commands so far run to the end (readbacks); recording goes on in new lists of this frame
            void flushAndWait()
            {
                ++t_spans.flushes;
                submit(false);
                waitIdle();
                beginCommands();
                if (m_inPass)
                    bindPassTargets();
            }

            // An object about to be destroyed: no binding may keep pointing at it
            void unbind(const void *object)
            {
                for (uint32_t s = 0; s < 2u; ++s)
                    if (m_vbSlots[s].buffer == object)
                    {
                        m_vbSlots[s] = {};
                        m_buffersDirty = true;
                    }
                if (object == m_indexBuffer)
                    m_indexBuffer = nullptr;
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                {
                    if (m_uniforms[i] == object)
                    {
                        m_uniforms[i] = nullptr;
                        m_uniformDirtyMask |= static_cast<uint8_t>(1u << i);
                    }
                    if (m_computeUniforms[i] == object)
                        m_computeUniforms[i] = nullptr;
                }
                for (uint32_t i = 0; i < kStorageSlots; ++i)
                {
                    if (m_computeRoBufs[i].buf == object)
                        m_computeRoBufs[i] = {};
                    if (m_computeRwBufs[i].buf == object)
                        m_computeRwBufs[i] = {};
                    if (m_computeRoTex[i].tex == object)
                        m_computeRoTex[i] = {};
                    if (m_computeRwTex[i].tex == object)
                        m_computeRwTex[i] = {};
                    if (m_gfxStorage[i].buf == object)
                    {
                        m_gfxStorage[i] = {};
                        m_gfxStorageDirty = true;
                    }
                }
                for (uint32_t i = 0; i < kTextureSlots; ++i)
                {
                    if (m_textures[i] == object)
                        m_textures[i] = nullptr, m_texturesDirty = true;
                    if (m_samplers[i] == object)
                        m_samplers[i] = nullptr, m_texturesDirty = true;
                }
                m_extraTexMask = 0;
                for (uint32_t i = 1; i < kTextureSlots; ++i)
                    if (m_textures[i] || m_samplers[i])
                        m_extraTexMask |= static_cast<uint8_t>(1u << (i - 1u));
                if (!m_bindlessDirtyTextures.empty())
                    m_bindlessDirtyTextures.erase(
                        std::remove(m_bindlessDirtyTextures.begin(), m_bindlessDirtyTextures.end(), object),
                        m_bindlessDirtyTextures.end());
                for (size_t s = 1; s < m_bindlessSlots.size(); ++s)
                    if (m_bindlessSlots[s] == object)
                        unregisterBindlessTexture(static_cast<uint32_t>(s));
                if (object == m_pipeline)
                    m_pipeline = nullptr;
                if (object == m_computePipeline)
                    m_computePipeline = nullptr;
                if (object == m_lastVariantPipe)
                {
                    m_lastVariantPipe = nullptr;
                    m_lastVariantPso = nullptr;
                }
                if (m_inPass && (object == m_passColor || object == m_passDepth))
                {
                    // a target destroyed inside its pass: no target of it any more (its resource lives to the frame's end)
                    if (object == m_passColor)
                        m_passColor = nullptr;
                    if (object == m_passDepth)
                        m_passDepth = nullptr;
                    bindPassTargets();
                }
            }

            // ---- passes -------------------------------------------------------------------------------------------
            D3D12_RESOURCE_STATES homeState(const DxTexture &t) const
            {
                if (m_inPass && &t == m_passColor)
                    return D3D12_RESOURCE_STATE_RENDER_TARGET;
                if (m_inPass && &t == m_passDepth)
                    return D3D12_RESOURCE_STATE_DEPTH_WRITE;
                return t.resting;
            }

            void bindPassTargets()
            {
                if (!m_inPass)
                    return;
                D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
                if (m_passToBack)
                    rtv = m_backRtv[m_backIndex];
                else if (m_passColor)
                    rtv = m_passColor->rtv;
                const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_passDepth ? m_passDepth->dsv : D3D12_CPU_DESCRIPTOR_HANDLE{};
                m_cmd->OMSetRenderTargets(rtv.ptr ? 1u : 0u, rtv.ptr ? &rtv : nullptr, FALSE, dsv.ptr ? &dsv : nullptr);
                m_boundPso = nullptr; // the pipeline variant may change with the targets
            }

            void endPassInternal()
            {
                if (!m_inPass)
                    return;
                if (m_passMarker)
                    popMarker();
                m_passMarker = false;
                m_inPass = false;
                if (m_passColor)
                    transition(*m_passColor, m_passColor->resting);
                if (m_passDepth)
                    transition(*m_passDepth, m_passDepth->resting);
                m_passColor = nullptr;
                m_passDepth = nullptr;
                m_passToBack = false;
            }

            void backToPresent()
            {
                if (m_offscreen || !m_swapchain)
                    return;
                for (UINT i = 0; i < kBackbuffers; ++i)
                    if (m_backState[i] != D3D12_RESOURCE_STATE_PRESENT && m_backbuffers[i])
                    {
                        barrier(m_backbuffers[i].Get(), m_backState[i], D3D12_RESOURCE_STATE_PRESENT);
                        m_backState[i] = D3D12_RESOURCE_STATE_PRESENT;
                    }
            }

            // ---- barriers (whole resources and per-subresource for storage mips) -----------------------------------
            void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to,
                         UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
            {
                if (from == to)
                    return;
                // a resource moved and moved again before the batch is recorded: one barrier (or none when it comes back)
                for (size_t i = m_barriers.size(); i-- > 0;)
                {
                    if (m_barriers[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
                    {
                        if (m_barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
                            (!m_barriers[i].UAV.pResource || m_barriers[i].UAV.pResource == r))
                            break;
                        continue;
                    }
                    D3D12_RESOURCE_TRANSITION_BARRIER &t = m_barriers[i].Transition;
                    if (t.pResource != r)
                        continue;
                    if (t.Subresource == subresource && t.StateAfter == from)
                    {
                        if (t.StateBefore == to)
                            m_barriers.erase(m_barriers.begin() + static_cast<ptrdiff_t>(i));
                        else
                            t.StateAfter = to;
                        return;
                    }
                    if (t.Subresource == subresource || t.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                        subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
                        break;
                }
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {r, subresource, from, to};
                m_barriers.push_back(b);
            }

            void transition(DxTexture &t, D3D12_RESOURCE_STATES to)
            {
                if (t.subState.empty())
                {
                    barrier(t.resource.Get(), t.state, to);
                    t.state = to;
                    return;
                }
                for (uint32_t i = 0; i < t.mips; ++i)
                    if (t.subState[i] != to)
                        barrier(t.resource.Get(), t.subState[i], to, i);
                t.subState.clear();
                t.state = to;
            }

            void transitionSubresource(DxTexture &t, uint32_t mip, D3D12_RESOURCE_STATES to)
            {
                if (mip >= t.mips)
                    return;
                if (t.mips <= 1u)
                {
                    transition(t, to);
                    return;
                }
                if (t.subState.empty())
                    t.subState.assign(t.mips, t.state);
                if (t.subState[mip] != to)
                {
                    barrier(t.resource.Get(), t.subState[mip], to, mip);
                    t.subState[mip] = to;
                }
            }

            static ID3D12Resource *bufferResource(const DxBuffer &b, UINT64 &baseOffset)
            {
                if (b.ownedResource)
                {
                    baseOffset = 0;
                    return b.ownedResource.Get();
                }
                if (b.page)
                {
                    baseOffset = b.offset;
                    return b.page->buffer.Get();
                }
                baseOffset = 0;
                return nullptr;
            }

            static ID3D12Resource *bufferStateRef(DxBuffer &b, D3D12_RESOURCE_STATES *&state, uint64_t *&serial)
            {
                if (b.ownedResource)
                {
                    state = &b.ownedState;
                    serial = &b.ownedStateSerial;
                    return b.ownedResource.Get();
                }
                if (b.page)
                {
                    state = &b.page->state;
                    serial = &b.page->stateSerial;
                    return b.page->buffer.Get();
                }
                state = nullptr;
                serial = nullptr;
                return nullptr;
            }

            void markBufferDirty(const DxBuffer &b)
            {
                if (&b == m_vbSlots[0].buffer || &b == m_vbSlots[1].buffer || &b == m_indexBuffer)
                    m_buffersDirty = true;
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                    if (m_uniforms[i] == &b)
                        m_uniformDirtyMask |= static_cast<uint8_t>(1u << i);
                for (uint32_t i = 0; i < kStorageSlots; ++i)
                    if (m_gfxStorage[i].buf == &b)
                        m_gfxStorageDirty = true;
            }

            bool stageUploadToBuffer(ID3D12GraphicsCommandList *cmd, ID3D12Resource *dst, UINT64 dstOff, const void *data,
                                     size_t copyBytes, size_t fillBytes)
            {
                if (!fillBytes)
                    return true;
                copyBytes = std::min(copyBytes, fillBytes);
                constexpr UINT64 kMaxRingUpload = kRingChunk / 2;
                if (copyBytes == 0 && fillBytes > kMaxRingUpload && m_zeroBuffer)
                {
                    for (UINT64 done = 0; done < fillBytes;)
                    {
                        const UINT64 chunk = std::min<UINT64>(65536ull, fillBytes - done);
                        cmd->CopyBufferRegion(dst, dstOff + done, m_zeroBuffer.Get(), 0, chunk);
                        done += chunk;
                    }
                    return true;
                }
                if (fillBytes <= kMaxRingUpload)
                {
                    const Slice s = ringAlloc(fillBytes, 16);
                    if (copyBytes)
                        std::memcpy(s.data, data, copyBytes);
                    if (fillBytes > copyBytes)
                        std::memset(s.data + copyBytes, 0, fillBytes - copyBytes);
                    cmd->CopyBufferRegion(dst, dstOff, s.buffer, s.offset, fillBytes);
                    return true;
                }
                ComPtr<ID3D12Resource> tmp;
                const D3D12_HEAP_PROPERTIES upload = heapProps(D3D12_HEAP_TYPE_UPLOAD);
                const D3D12_RESOURCE_DESC bd = bufferDesc(alignUp(fillBytes, 256u));
                if (FAILED(m_core->device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd,
                                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                   IID_PPV_ARGS(&tmp))))
                {
                    std::fprintf(stderr, "[rhi] d3d12 staging upload (%zu bytes) failed\n", fillBytes);
                    return false;
                }
                void *mapped = nullptr;
                if (FAILED(tmp->Map(0, nullptr, &mapped)))
                {
                    std::fprintf(stderr, "[rhi] d3d12 staging map (%zu bytes) failed\n", fillBytes);
                    return false;
                }
                uint8_t *dstPtr = static_cast<uint8_t *>(mapped);
                if (copyBytes)
                    std::memcpy(dstPtr, data, copyBytes);
                if (fillBytes > copyBytes)
                    std::memset(dstPtr + copyBytes, 0, fillBytes - copyBytes);
                tmp->Unmap(0, nullptr);
                cmd->CopyBufferRegion(dst, dstOff, tmp.Get(), 0, fillBytes);
                m_core->defer([tmp]() mutable { tmp.Reset(); });
                return true;
            }

            void transitionBuffer(DxBuffer &b, D3D12_RESOURCE_STATES to)
            {
                D3D12_RESOURCE_STATES *statePtr = nullptr;
                uint64_t *serialPtr = nullptr;
                ID3D12Resource *res = bufferStateRef(b, statePtr, serialPtr);
                if (!res)
                    return;
                const D3D12_RESOURCE_STATES cur = (*serialPtr == m_submitSerial) ? *statePtr : D3D12_RESOURCE_STATE_COMMON;
                if (cur != to)
                    barrier(res, cur, to);
                *statePtr = to;
                *serialPtr = m_submitSerial;
            }

            void transitionBufferRead(DxBuffer &b, D3D12_RESOURCE_STATES readBit)
            {
                D3D12_RESOURCE_STATES *statePtr = nullptr;
                uint64_t *serialPtr = nullptr;
                if (!bufferStateRef(b, statePtr, serialPtr))
                    return;
                constexpr D3D12_RESOURCE_STATES kAllRead =
                    D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                    D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE;
                const D3D12_RESOURCE_STATES cur = (*serialPtr == m_submitSerial) ? *statePtr : D3D12_RESOURCE_STATE_COMMON;
                if (cur != D3D12_RESOURCE_STATE_COMMON && (cur & ~kAllRead) == 0)
                {
                    if ((cur & readBit) == readBit)
                        return;
                    transitionBuffer(b, cur | readBit);
                    return;
                }
                transitionBuffer(b, readBit);
            }

            void flushBarriers()
            {
                if (m_barriers.empty() || !m_recording)
                    return;
                m_cmd->ResourceBarrier(static_cast<UINT>(m_barriers.size()), m_barriers.data());
                g_stats.barriers += m_barriers.size();
                ++g_stats.barrierCalls;
                m_barriers.clear();
            }

            // a barrier recorded at once into another list (the set-up commands)
            void stateBarrier(ID3D12GraphicsCommandList *cmd, DxTexture &t, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
            {
                if (from == to)
                    return;
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {t.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                cmd->ResourceBarrier(1, &b);
            }

            // ---- draws --------------------------------------------------------------------------------------------
            Slice ringAlloc(UINT64 size, UINT64 align)
            {
                Ring &ring = frame().ring;
                for (;;)
                {
                    while (ring.current < ring.chunks.size())
                    {
                        Ring::Chunk &c = ring.chunks[ring.current];
                        const UINT64 at = alignUp(c.used, align);
                        if (at + size <= c.size)
                        {
                            c.used = at + size;
                            return {c.buffer.Get(), at, c.data + at, c.va + at};
                        }
                        ++ring.current;
                    }
                    Span span(t_spans.memory);
                    ++t_spans.memories;
                    Ring::Chunk c;
                    c.size = std::max(kRingChunk, alignUp(size + align, 65536));
                    const D3D12_HEAP_PROPERTIES heap = heapProps(D3D12_HEAP_TYPE_UPLOAD);
                    const D3D12_RESOURCE_DESC bd = bufferDesc(c.size);
                    void *mapped = nullptr;
                    if (FAILED(m_core->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                                       nullptr, IID_PPV_ARGS(&c.buffer))) ||
                        FAILED(c.buffer->Map(0, nullptr, &mapped)))
                    {
                        std::fprintf(stderr, "[rhi] D3D12 upload memory (%llu bytes) failed\n", static_cast<unsigned long long>(c.size));
                        std::abort();
                    }
                    c.data = static_cast<uint8_t *>(mapped);
                    c.va = c.buffer->GetGPUVirtualAddress();
                    ring.chunks.push_back(std::move(c));
                    ring.current = ring.chunks.size() - 1;
                }
            }

            // a buffer's address for this frame's draws (a dynamic one's contents copied into the ring once per update
            // and frame)
            D3D12_GPU_VIRTUAL_ADDRESS addressOf(DxBuffer &b, UINT &size)
            {
                if (!b.desc().dynamic)
                {
                    if (b.ownedResource)
                    {
                        size = static_cast<UINT>(b.bytes);
                        return b.ownedVa;
                    }
                    size = static_cast<UINT>(std::max<size_t>(b.desc().size, 4));
                    return b.page ? b.page->va + b.offset : 0;
                }
                const size_t n = std::min(b.used, b.shadow.size());
                if (b.sliceFrame != m_frameSerial)
                {
                    const Slice s = ringAlloc(n, 256);
                    std::memcpy(s.data, b.shadow.data(), n);
                    b.sliceVa = s.va;
                    b.sliceFrame = m_frameSerial;
                }
                size = static_cast<UINT>(n);
                return b.sliceVa;
            }

            void ensureFrameViewHeadroom(UINT needed)
            {
                FrameSlot &f = frame();
                if (f.viewsUsed + needed <= kViewsPerFrame)
                    return;
                flushBarriers();
                flushAndWait();
                f.viewsUsed = 0;
                f.tables.clear();
            }

            void allocFrameViews(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE &cpuOut, D3D12_GPU_DESCRIPTOR_HANDLE &gpuOut)
            {
                ensureFrameViewHeadroom(count);
                FrameSlot &f = frame();
                const UINT at = m_core->frame * kViewsPerFrame + f.viewsUsed;
                f.viewsUsed += count;
                cpuOut.ptr = m_views->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(at) * m_viewIncrement;
                gpuOut.ptr = m_views->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(at) * m_viewIncrement;
                ++g_stats.tables;
            }

            bool writeBufferStorageView(D3D12_CPU_DESCRIPTOR_HANDLE dst, const DxBuffer &b, bool readOnly, uint64_t offset, uint64_t len)
            {
                ID3D12Device *device = m_core->device.Get();
                const uint32_t elemStride = b.desc().elementStride;
                const uint64_t alignReq = elemStride > 0u ? uint64_t(elemStride) : uint64_t(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
                const uint64_t step = elemStride > 0u ? uint64_t(elemStride) : 4ull;
                const uint64_t num64 = len / step;
                if ((offset % alignReq) != 0 || num64 == 0 || num64 > UINT32_MAX)
                {
                    std::fprintf(stderr,
                                 "[rhi] d3d12 storage %s view rejected (buf='%s', offset=%llu, len=%llu, stride=%u)\n",
                                 readOnly ? "SRV" : "UAV", b.desc().name ? b.desc().name : "",
                                 static_cast<unsigned long long>(offset), static_cast<unsigned long long>(len), elemStride);
                    return false;
                }
                const UINT64 firstElem = offset / step;
                const UINT numElems = static_cast<UINT>(num64);
                if (readOnly)
                {
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Format = elemStride > 0u ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
                    sv.Buffer.FirstElement = firstElem;
                    sv.Buffer.NumElements = numElems;
                    if (elemStride > 0u)
                        sv.Buffer.StructureByteStride = elemStride;
                    else
                        sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    device->CreateShaderResourceView(b.ownedResource.Get(), &sv, dst);
                }
                else
                {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Format = elemStride > 0u ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.FirstElement = firstElem;
                    uv.Buffer.NumElements = numElems;
                    if (elemStride > 0u)
                        uv.Buffer.StructureByteStride = elemStride;
                    else
                        uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    device->CreateUnorderedAccessView(b.ownedResource.Get(), nullptr, &uv, dst);
                }
                return true;
            }

            void copyBufferStorageDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE dst, DxBuffer *b, bool readOnly, uint64_t offset, uint64_t size)
            {
                ID3D12Device *device = m_core->device.Get();
                const D3D12_CPU_DESCRIPTOR_HANDLE nullDesc = readOnly ? m_nullBufferSrv : m_nullBufferUav;
                if (!b || !b->ownedResource || (readOnly ? !b->srv.ptr : !b->uav.ptr))
                {
                    device->CopyDescriptorsSimple(1, dst, nullDesc, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    return;
                }
                if (offset == 0 && (size == 0 || size >= b->desc().size))
                {
                    device->CopyDescriptorsSimple(1, dst, readOnly ? b->srv : b->uav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    return;
                }
                if (offset >= b->bytes)
                {
                    device->CopyDescriptorsSimple(1, dst, nullDesc, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    return;
                }
                const uint64_t avail = b->bytes - offset;
                const uint64_t len = (size > 0 && size < avail) ? size : avail;
                if (!writeBufferStorageView(dst, *b, readOnly, offset, len))
                    device->CopyDescriptorsSimple(1, dst, nullDesc, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }

            D3D12_CPU_DESCRIPTOR_HANDLE ensureLevelSrv(DxTexture &t, uint32_t mip)
            {
                if (mip >= t.mips)
                    return {};
                if (t.levelSrv.size() < t.mips)
                    t.levelSrv.resize(t.mips, {});
                if (!t.levelSrv[mip].ptr)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE s = m_core->srvs.alloc();
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.Format = viewFormat(t.desc().format);
                    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Texture2D.MostDetailedMip = mip;
                    sv.Texture2D.MipLevels = 1;
                    m_core->device->CreateShaderResourceView(t.resource.Get(), &sv, s);
                    t.levelSrv[mip] = s;
                }
                return t.levelSrv[mip];
            }

            D3D12_CPU_DESCRIPTOR_HANDLE ensureLevelUav(DxTexture &t, uint32_t mip)
            {
                if (mip >= t.mips || !(t.desc().usage & UsageStorage))
                    return {};
                if (t.levelUav.size() < t.mips)
                    t.levelUav.resize(t.mips, {});
                if (!t.levelUav[mip].ptr)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE u = m_core->srvs.alloc();
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.Format = t.format;
                    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    uv.Texture2D.MipSlice = mip;
                    m_core->device->CreateUnorderedAccessView(t.resource.Get(), nullptr, &uv, u);
                    t.levelUav[mip] = u;
                }
                return t.levelUav[mip];
            }

            // eight descriptors into a table of a shader-visible heap: the textures' per frame (cached by contents), the
            // samplers' kept while the heap lasts
            D3D12_GPU_DESCRIPTOR_HANDLE textureTable(const Table &key)
            {
                FrameSlot &f = frame();
                auto it = f.tables.find(key);
                UINT at;
                if (it != f.tables.end())
                    at = it->second;
                else
                {
                    // the frame's part of the heap may be full: everything so far finishes, the part is reused
                    ensureFrameViewHeadroom(kTextureSlots);
                    at = m_core->frame * kViewsPerFrame + f.viewsUsed;
                    f.viewsUsed += kTextureSlots;
                    copyTable(m_views.Get(), at, m_viewIncrement, key, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    ++g_stats.tables;
                    f.tables.emplace(key, at);
                }
                return {m_views->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(at) * m_viewIncrement};
            }

            D3D12_GPU_DESCRIPTOR_HANDLE samplerTable(const Table &key)
            {
                auto it = m_samplerTables.find(key);
                UINT at;
                if (it != m_samplerTables.end())
                    at = it->second;
                else
                {
                    const UINT samplerLimit = m_caps.bindlessTextures ? kBindlessSamplerBase : kSamplerHeap;
                    if (m_samplerNext + kTextureSlots > samplerLimit)
                    {
                        flushAndWait(); // every table in use is done with: the heap starts again
                        m_samplerTables.clear();
                        m_samplerNext = 0;
                        ++m_samplerGen;
                    }
                    at = m_samplerNext;
                    m_samplerNext += kTextureSlots;
                    copyTable(m_samplerHeap.Get(), at, m_samplerIncrement, key, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                    m_samplerTables.emplace(key, at);
                }
                return {m_samplerHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(at) * m_samplerIncrement};
            }

            void copyTable(ID3D12DescriptorHeap *heap, UINT at, UINT increment, const Table &key, D3D12_DESCRIPTOR_HEAP_TYPE type)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE src[kTextureSlots];
                UINT ones[kTextureSlots];
                for (uint32_t i = 0; i < kTextureSlots; ++i)
                {
                    src[i].ptr = key.h[i];
                    ones[i] = 1;
                }
                const D3D12_CPU_DESCRIPTOR_HANDLE dst{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(at) * increment};
                const UINT count = kTextureSlots;
                m_core->device->CopyDescriptors(1, &dst, &count, kTextureSlots, src, ones, type);
            }

            D3D12_GPU_DESCRIPTOR_HANDLE makeNullPersistTable(D3D12_CPU_DESCRIPTOR_HANDLE nullDesc)
            {
                const INT slot = m_core->allocPersistTable();
                if (slot < 0)
                    return {};
                const UINT at = kFrames * kViewsPerFrame + static_cast<UINT>(slot) * kTextureSlots;
                Table views;
                for (auto &h : views.h)
                    h = nullDesc.ptr;
                copyTable(m_views.Get(), at, m_viewIncrement, views, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                return {m_views->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(at) * m_viewIncrement};
            }

            D3D12_GPU_DESCRIPTOR_HANDLE ensureNullViewTable()
            {
                if (!m_nullViewTableGpu.ptr)
                    m_nullViewTableGpu = makeNullPersistTable(m_nullSrv);
                return m_nullViewTableGpu;
            }

            D3D12_GPU_DESCRIPTOR_HANDLE ensureNullGfxStorageTable()
            {
                if (!m_nullGfxStorageGpu.ptr)
                    m_nullGfxStorageGpu = makeNullPersistTable(m_nullBufferSrv);
                return m_nullGfxStorageGpu;
            }

            D3D12_GPU_DESCRIPTOR_HANDLE ensurePersistTexture(DxTexture &t)
            {
                if (t.persistGpu.ptr)
                    return t.persistGpu;
                const INT slot = m_core->allocPersistTable();
                if (slot < 0)
                    return {};
                const UINT at = kFrames * kViewsPerFrame + static_cast<UINT>(slot) * kTextureSlots;
                D3D12_CPU_DESCRIPTOR_HANDLE src[kTextureSlots];
                UINT ones[kTextureSlots];
                src[0] = t.srv;
                ones[0] = 1;
                for (uint32_t i = 1; i < kTextureSlots; ++i)
                {
                    src[i] = m_nullSrv;
                    ones[i] = 1;
                }
                const D3D12_CPU_DESCRIPTOR_HANDLE dst{m_views->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(at) * m_viewIncrement};
                const UINT count = kTextureSlots;
                m_core->device->CopyDescriptors(1, &dst, &count, kTextureSlots, src, ones, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                ++g_stats.tables;
                t.persistSlot = slot;
                t.persistGpu.ptr = m_views->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(at) * m_viewIncrement;
                return t.persistGpu;
            }

            D3D12_GPU_DESCRIPTOR_HANDLE ensurePersistSampler(DxSampler &s)
            {
                if (s.persistGpu.ptr && s.persistGen == m_samplerGen)
                    return s.persistGpu;
                Table samplers;
                samplers.h[0] = s.handle.ptr;
                const SIZE_T defPtr = static_cast<DxSampler *>(m_defaultSampler.get())->handle.ptr;
                for (uint32_t i = 1; i < kTextureSlots; ++i)
                    samplers.h[i] = defPtr;
                s.persistGpu = samplerTable(samplers);
                s.persistGen = m_samplerGen;
                return s.persistGpu;
            }

            bool prepareDraw(bool indexed)
            {
                if (!m_pipeline || !m_inPass || (indexed && !m_indexBuffer))
                    return false;
                ensureFrameViewHeadroom(32u);
                if (m_texturesDirty)
                {
                    // [gta-recomp] Fast single-texture path: each DxTexture/DxSampler owns a persistent 8-descriptor table,
                    // eliminating ~700 CopyDescriptors + unordered_map lookups per frame (#113).
                    if (persistTables() && !m_extraTexMask)
                    {
                        DxTexture *t = m_textures[0];
                        if (t && (t == m_passColor || t == m_passDepth || t->samples != 1u || !t->srv.ptr))
                            t = nullptr;
                        if (t && (!t->subState.empty() || t->state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
                            transition(*t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        flushBarriers();
                        const D3D12_GPU_DESCRIPTOR_HANDLE vt = t ? ensurePersistTexture(*t) : ensureNullViewTable();
                        if (vt.ptr)
                        {
                            DxSampler *s = m_samplers[0] ? m_samplers[0] : static_cast<DxSampler *>(m_defaultSampler.get());
                            const uint64_t genBefore = m_samplerGen;
                            const D3D12_GPU_DESCRIPTOR_HANDLE st = ensurePersistSampler(*s);
                            if (m_samplerGen != genBefore || vt.ptr != m_emittedTextures)
                            {
                                m_cmd->SetGraphicsRootDescriptorTable(kRootTextures, vt);
                                m_emittedTextures = vt.ptr;
                                m_lastViewsValid = false;
                            }
                            if (st.ptr != m_emittedSamplers)
                            {
                                m_cmd->SetGraphicsRootDescriptorTable(kRootSamplers, st);
                                m_emittedSamplers = st.ptr;
                                m_lastSamplersValid = false;
                            }
                            m_texturesDirty = false;
                        }
                    }
                    if (m_texturesDirty)
                    {
                        // textures the shader reads: readable, not the pass's own targets (D3D unbinds a texture that is
                        // also the target: it reads zeros)
                        Table views, samplers;
                        for (uint32_t i = 0; i < kTextureSlots; ++i)
                        {
                            DxTexture *t = m_textures[i];
                            if (t && (t == m_passColor || t == m_passDepth || t->samples != 1u || !t->srv.ptr))
                                t = nullptr;
                            if (t && (!t->subState.empty() || t->state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
                                transition(*t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                            views.h[i] = t ? t->srv.ptr : m_nullSrv.ptr;
                            samplers.h[i] = (m_samplers[i] ? m_samplers[i] : static_cast<DxSampler *>(m_defaultSampler.get()))->handle.ptr;
                        }
                        flushBarriers();
                        // bind samplers first in case samplerTable() wraps and resets the command list via flushAndWait()
                        if (m_emittedSamplers == ~0ull || !m_lastSamplersValid || !(samplers == m_lastSamplers))
                        {
                            const D3D12_GPU_DESCRIPTOR_HANDLE st = samplerTable(samplers);
                            if (st.ptr != m_emittedSamplers)
                            {
                                m_cmd->SetGraphicsRootDescriptorTable(kRootSamplers, st);
                                m_emittedSamplers = st.ptr;
                            }
                            m_lastSamplers = samplers;
                            m_lastSamplersValid = true;
                        }
                        // the renderer sets its textures before every draw: most are the last draw's (no lookup then)
                        if (m_emittedTextures == ~0ull || !m_lastViewsValid || !(views == m_lastViews))
                        {
                            const D3D12_GPU_DESCRIPTOR_HANDLE vt = textureTable(views);
                            if (vt.ptr != m_emittedTextures)
                            {
                                m_cmd->SetGraphicsRootDescriptorTable(kRootTextures, vt);
                                m_emittedTextures = vt.ptr;
                            }
                            m_lastViews = views;
                            m_lastViewsValid = true;
                        }
                        m_texturesDirty = false;
                    }
                }
                if (m_pipeline->desc.bindless && !m_bindlessDirtyTextures.empty())
                {
                    for (size_t i = m_bindlessDirtyTextures.size(); i-- > 0;)
                    {
                        DxTexture *bt = m_bindlessDirtyTextures[i];
                        if (!bt || bt->bindlessRefs == 0u)
                        {
                            m_bindlessDirtyTextures.erase(m_bindlessDirtyTextures.begin() + static_cast<ptrdiff_t>(i));
                            continue;
                        }
                        if (bt == m_passColor || bt == m_passDepth)
                            continue;
                        if (!bt->subState.empty() || bt->state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
                            transition(*bt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        m_bindlessDirtyTextures.erase(m_bindlessDirtyTextures.begin() + static_cast<ptrdiff_t>(i));
                    }
                    flushBarriers();
                }
                bool hasGfxStorage = false;
                for (uint32_t i = 0; i < kStorageSlots; ++i)
                    if (DxBuffer *b = m_gfxStorage[i].buf; b && b->ownedResource)
                    {
                        hasGfxStorage = true;
                        transitionBufferRead(*b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    }
                for (uint32_t s = 0; s < 2u; ++s)
                    if (DxBuffer *vb = m_vbSlots[s].buffer; vb && !vb->desc().dynamic)
                        transitionBufferRead(*vb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                if (indexed && !m_indexBuffer->desc().dynamic)
                    transitionBufferRead(*m_indexBuffer, D3D12_RESOURCE_STATE_INDEX_BUFFER);
                for (uint32_t i = 0; i < kUniformSlots; ++i)
                    if (DxBuffer *cb = m_uniforms[i]; cb && !cb->desc().dynamic)
                        transitionBufferRead(*cb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                flushBarriers();
                if (m_gfxStorageDirty || !m_emittedGfxStorage.ptr)
                {
                    D3D12_GPU_DESCRIPTOR_HANDLE gt{};
                    if (!hasGfxStorage)
                        gt = ensureNullGfxStorageTable();
                    if (!gt.ptr)
                    {
                        D3D12_CPU_DESCRIPTOR_HANDLE cpuBase{};
                        allocFrameViews(kStorageSlots, cpuBase, gt);
                        for (uint32_t i = 0; i < kStorageSlots; ++i)
                            copyBufferStorageDescriptor({cpuBase.ptr + SIZE_T(i) * m_viewIncrement}, m_gfxStorage[i].buf, true,
                                                        m_gfxStorage[i].offset, m_gfxStorage[i].size);
                    }
                    if (gt.ptr)
                    {
                        if (gt.ptr != m_emittedGfxStorage.ptr)
                        {
                            m_cmd->SetGraphicsRootDescriptorTable(kRootGfxStorage, gt);
                            m_emittedGfxStorage = gt;
                        }
                        m_gfxStorageDirty = false;
                    }
                }
                // the pipeline for the pass's targets
                const DXGI_FORMAT color = m_passToBack ? kBackbufferFormat : m_passColor ? m_passColor->format : DXGI_FORMAT_UNKNOWN;
                const DXGI_FORMAT depth = m_passDepth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
                const uint32_t samples = m_passColor ? m_passColor->samples : m_passDepth ? m_passDepth->samples : 1u;
                ID3D12PipelineState *pso = variant(*m_pipeline, color, depth, samples);
                if (!pso)
                    return false;
                if (pso != m_boundPso)
                {
                    m_cmd->SetPipelineState(pso);
                    m_boundPso = pso;
                }
                if (m_pipeline->topology != m_emittedTopology)
                {
                    m_cmd->IASetPrimitiveTopology(m_pipeline->topology);
                    m_emittedTopology = m_pipeline->topology;
                }
                if (m_uniformDirtyMask || !stateOpt())
                {
                    const uint8_t mask = stateOpt() ? m_uniformDirtyMask : static_cast<uint8_t>((1u << kUniformSlots) - 1u);
                    for (uint32_t i = 0; i < kUniformSlots; ++i)
                    {
                        if (!(mask & (1u << i)))
                            continue;
                        UINT size = 0;
                        const D3D12_GPU_VIRTUAL_ADDRESS va = m_uniforms[i] ? addressOf(*m_uniforms[i], size) : m_zeroVa;
                        if (va != m_emittedCbv[i])
                        {
                            m_cmd->SetGraphicsRootConstantBufferView(i, va);
                            m_emittedCbv[i] = va;
                        }
                    }
                    m_uniformDirtyMask = 0;
                }
                if (m_viewportDirty)
                {
                    if (!stateOpt() || !m_emittedViewportValid || std::memcmp(&m_emittedViewport, &m_viewport, sizeof(m_viewport)) != 0)
                    {
                        m_cmd->RSSetViewports(1, &m_viewport);
                        m_emittedViewport = m_viewport;
                        m_emittedViewportValid = true;
                    }
                    m_viewportDirty = false;
                }
                if (m_scissorDirty)
                {
                    D3D12_RECT r = m_scissor;
                    r.left = std::clamp<LONG>(r.left, 0, static_cast<LONG>(m_passWidth));
                    r.top = std::clamp<LONG>(r.top, 0, static_cast<LONG>(m_passHeight));
                    r.right = std::clamp<LONG>(r.right, r.left, static_cast<LONG>(m_passWidth));
                    r.bottom = std::clamp<LONG>(r.bottom, r.top, static_cast<LONG>(m_passHeight));
                    if (!stateOpt() || !m_emittedScissorValid || std::memcmp(&m_emittedScissor, &r, sizeof(r)) != 0)
                    {
                        m_cmd->RSSetScissorRects(1, &r);
                        m_emittedScissor = r;
                        m_emittedScissorValid = true;
                    }
                    m_scissorDirty = false;
                }
                if (m_blendDirty)
                {
                    if (!stateOpt() || !m_emittedBlendValid || std::memcmp(m_emittedBlend, m_blend, sizeof(m_blend)) != 0)
                    {
                        m_cmd->OMSetBlendFactor(m_blend);
                        std::memcpy(m_emittedBlend, m_blend, sizeof(m_blend));
                        m_emittedBlendValid = true;
                    }
                    m_blendDirty = false;
                }
                // a dynamic buffer updated since its slice was made gets a new one (its address moves)
                const UINT slotStrides[2] = {
                    m_vbSlots[0].stride ? m_vbSlots[0].stride : m_pipeline->desc.stride,
                    m_vbSlots[1].stride ? m_vbSlots[1].stride : m_pipeline->desc.instanceStride,
                };
                for (uint32_t s = 0; s < 2u; ++s)
                {
                    DxBuffer *vb = m_vbSlots[s].buffer;
                    if (vb && ((vb->desc().dynamic && vb->sliceFrame != m_frameSerial) || m_emittedVb[s].StrideInBytes != slotStrides[s]))
                        m_buffersDirty = true;
                }
                if (indexed && m_indexBuffer->desc().dynamic && m_indexBuffer->sliceFrame != m_frameSerial)
                    m_buffersDirty = true;
                if (m_buffersDirty)
                {
                    for (uint32_t s = 0; s < 2u; ++s)
                    {
                        D3D12_VERTEX_BUFFER_VIEW vbv{};
                        if (DxBuffer *vb = m_vbSlots[s].buffer)
                        {
                            UINT size = 0;
                            const D3D12_GPU_VIRTUAL_ADDRESS va = addressOf(*vb, size);
                            const UINT off = m_vbSlots[s].offset;
                            vbv = {va + off, size > off ? size - off : 0u, slotStrides[s]};
                        }
                        if (std::memcmp(&vbv, &m_emittedVb[s], sizeof(vbv)) != 0)
                        {
                            m_cmd->IASetVertexBuffers(s, 1, &vbv);
                            m_emittedVb[s] = vbv;
                        }
                    }
                    if (m_indexBuffer)
                    {
                        UINT size = 0;
                        const D3D12_GPU_VIRTUAL_ADDRESS va = addressOf(*m_indexBuffer, size);
                        D3D12_INDEX_BUFFER_VIEW ib{va, size, m_index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
                        if (std::memcmp(&ib, &m_emittedIb, sizeof(ib)) != 0)
                        {
                            m_cmd->IASetIndexBuffer(&ib);
                            m_emittedIb = ib;
                        }
                    }
                    m_buffersDirty = false;
                }
                return true;
            }

            ID3D12PipelineState *variant(DxPipeline &p, DXGI_FORMAT color, DXGI_FORMAT depth, uint32_t samples)
            {
                const uint64_t key = (uint64_t(color) << 32) | (uint64_t(depth) << 8) | samples;
                if (stateOpt() && &p == m_lastVariantPipe && key == m_lastVariantKey && m_lastVariantPso)
                    return m_lastVariantPso;
                auto it = p.variants.find(key);
                if (it != p.variants.end())
                {
                    m_lastVariantPipe = &p;
                    m_lastVariantKey = key;
                    m_lastVariantPso = it->second.Get();
                    return m_lastVariantPso;
                }
                const PipelineDesc &d = p.desc;
                std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
                for (const VertexAttribute &a : d.attributes)
                    elements.push_back({a.semantic, a.semanticIndex, vertexFormat(a.format), a.inputSlot, a.offset,
                                        a.instanceRate ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA
                                                       : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
                                        a.instanceRate ? 1u : 0u});
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_root.Get();
                pd.VS = {d.vertex.data, d.vertex.size};
                pd.PS = {d.pixel.data, d.pixel.size};
                pd.BlendState.AlphaToCoverageEnable = d.blend.alphaToCoverage ? TRUE : FALSE;
                D3D12_RENDER_TARGET_BLEND_DESC &rt = pd.BlendState.RenderTarget[0];
                rt.BlendEnable = d.blend.enable;
                rt.SrcBlend = blendFactor(d.blend.srcColor);
                rt.DestBlend = blendFactor(d.blend.dstColor);
                rt.BlendOp = blendOp(d.blend.colorOp);
                rt.SrcBlendAlpha = blendFactor(d.blend.srcAlpha);
                rt.DestBlendAlpha = blendFactor(d.blend.dstAlpha);
                rt.BlendOpAlpha = blendOp(d.blend.alphaOp);
                rt.LogicOp = D3D12_LOGIC_OP_NOOP;
                rt.RenderTargetWriteMask = d.blend.writeMask & 0xF;
                pd.SampleMask = UINT_MAX;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.RasterizerState.DepthClipEnable = d.depthClip ? TRUE : FALSE;
                pd.RasterizerState.MultisampleEnable = samples > 1u;
                const bool depthOn = (d.depth.test || d.depth.write) && depth != DXGI_FORMAT_UNKNOWN;
                pd.DepthStencilState.DepthEnable = depthOn;
                pd.DepthStencilState.DepthWriteMask = d.depth.write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
                pd.DepthStencilState.DepthFunc = d.depth.test ? compare(d.depth.func) : D3D12_COMPARISON_FUNC_ALWAYS;
                const D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                                      D3D12_COMPARISON_FUNC_ALWAYS};
                pd.DepthStencilState.FrontFace = keep;
                pd.DepthStencilState.BackFace = keep;
                pd.InputLayout = {elements.empty() ? nullptr : elements.data(), static_cast<UINT>(elements.size())};
                pd.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
                pd.PrimitiveTopologyType = topologyType(d.topology);
                pd.NumRenderTargets = color != DXGI_FORMAT_UNKNOWN ? 1u : 0u;
                pd.RTVFormats[0] = color;
                pd.DSVFormat = depth;
                pd.SampleDesc.Count = samples;
                ComPtr<ID3D12PipelineState> pso;
                HRESULT hr;
                {
                    Span span(t_spans.pso);
                    ++t_spans.psos;
                    hr = m_core->device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
                }
                if (FAILED(hr))
                {
                    std::fprintf(stderr, "[rhi] D3D12 pipeline '%s' (%u / %u x%u) rejected (%s)\n", p.name.c_str(), color, depth, samples,
                                 hex(hr).c_str());
                    p.variants[key] = nullptr; // not tried again
                    return nullptr;
                }
                setName(pso.Get(), p.name.empty() ? nullptr : p.name.c_str());
                p.variants[key] = pso;
                ++g_stats.psos;
                return pso.Get();
            }

            // ---- copies -------------------------------------------------------------------------------------------
            // levels' data into the texture (made in COPY_DEST): through the ring (owner) - the footprints D3D12 wants
            void uploadLevels(ID3D12GraphicsCommandList *cmd, DxTexture &t, const void *const *levels, const uint32_t *pitches,
                              uint32_t count)
            {
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16];
                UINT rows[16];
                UINT64 rowSizes[16], total = 0;
                const D3D12_RESOURCE_DESC rd = t.resource->GetDesc();
                count = std::min(count, 16u);
                m_core->device->GetCopyableFootprints(&rd, 0, count, 0, fp, rows, rowSizes, &total);
                const Slice s = ringAlloc(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
                fillLevels(s.data, t, fp, rows, levels, pitches, count);
                for (uint32_t i = 0; i < count; ++i)
                {
                    D3D12_TEXTURE_COPY_LOCATION dst{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    dst.SubresourceIndex = i;
                    D3D12_TEXTURE_COPY_LOCATION src{s.buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    src.PlacedFootprint = fp[i];
                    src.PlacedFootprint.Offset += s.offset;
                    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                }
            }

            static void fillLevels(uint8_t *base, const DxTexture &t, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp, const UINT *rows,
                                   const void *const *levels, const uint32_t *pitches, uint32_t count)
            {
                const Format f = t.desc().format;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t w = std::max(1u, t.desc().width >> i), h = std::max(1u, t.desc().height >> i);
                    const uint32_t row = rowBytes(f, w), n = std::min<uint32_t>(rowCount(f, h), rows[i]);
                    const auto *src = static_cast<const uint8_t *>(levels[i]);
                    for (uint32_t y = 0; y < n; ++y)
                        std::memcpy(base + fp[i].Offset + UINT64(y) * fp[i].Footprint.RowPitch, src + size_t(y) * pitches[i], row);
                }
            }

            // ---- textures made on other threads (freeThreadedCreation) ---------------------------------------------
            // As rhi_vulkan.cpp's stage(): the first contents copied here into an upload buffer of their own; the copies go
            // into the set-up commands at the owner's next submit (drainStaged). The texture counts as resting from now
            // on: the owner gets it only after this returns, so what it records with it runs after the copies.
            struct Staged
            {
                ComPtr<ID3D12Resource> texture;
                StagingPool::Chunk *chunk = nullptr; // the data's range of the staging pool
                UINT64 offset = 0, size = 0;
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16];
                uint32_t count = 0;
                D3D12_RESOURCE_STATES resting = D3D12_RESOURCE_STATE_COMMON;
            };

            bool stage(DxTexture &t, const void *const *levels, const uint32_t *pitches, uint32_t count)
            {
                Staged st;
                st.texture = t.resource;
                st.resting = t.resting;
                st.count = std::min(count, 16u);
                UINT rows[16];
                UINT64 rowSizes[16], total = 0;
                const D3D12_RESOURCE_DESC rd = t.resource->GetDesc();
                m_core->device->GetCopyableFootprints(&rd, 0, st.count, 0, st.fp, rows, rowSizes, &total);
                st.chunk = m_core->staging.alloc(m_core->device.Get(), total, st.offset);
                if (!st.chunk)
                {
                    std::fprintf(stderr, "[rhi] D3D12 staging memory (%llu bytes) failed\n", static_cast<unsigned long long>(total));
                    return false;
                }
                st.size = total;
                for (uint32_t i = 0; i < st.count; ++i)
                    st.fp[i].Offset += st.offset;
                fillLevels(st.chunk->data, t, st.fp, rows, levels, pitches, st.count);
                t.state = t.resting;
                std::lock_guard<std::mutex> lock(m_stagedMutex);
                m_staged.push_back(std::move(st));
                return true;
            }

            void drainStaged()
            {
                auto orphans = m_core->takeOrphans(); // first: an orphan's own copy is staged before it can be released
                std::vector<Staged> staged;
                {
                    std::lock_guard<std::mutex> lock(m_stagedMutex);
                    staged.swap(m_staged);
                }
                if (!staged.empty())
                {
                    ID3D12GraphicsCommandList *cmd = initCmd();
                    std::vector<D3D12_RESOURCE_BARRIER> barriers;
                    barriers.reserve(staged.size());
                    std::vector<ComPtr<ID3D12Resource>> keepTextures;
                    keepTextures.reserve(staged.size());
                    std::vector<StagingPool::ReleaseRange> ranges;
                    ranges.reserve(staged.size());
                    for (Staged &st : staged)
                    {
                        for (uint32_t i = 0; i < st.count; ++i)
                        {
                            D3D12_TEXTURE_COPY_LOCATION dst{st.texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                            dst.SubresourceIndex = i;
                            D3D12_TEXTURE_COPY_LOCATION src{st.chunk->buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                            src.PlacedFootprint = st.fp[i];
                            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                        }
                        if (st.resting != D3D12_RESOURCE_STATE_COPY_DEST)
                        {
                            D3D12_RESOURCE_BARRIER b{};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b.Transition = {st.texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, st.resting};
                            barriers.push_back(b);
                        }
                        keepTextures.push_back(std::move(st.texture));
                        ranges.push_back({st.chunk, st.offset, st.size});
                    }
                    if (!barriers.empty())
                        cmd->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
                    Core *c = m_core.get();
                    m_core->garbage[m_core->frame].push_back([c, keepTextures = std::move(keepTextures), ranges = std::move(ranges)]() mutable {
                        keepTextures.clear();
                        c->staging.releaseBatch(ranges);
                    });
                }
                for (auto &f : orphans)
                    m_core->garbage[m_core->frame].push_back(std::move(f));
            }

            // ---- mip chains: a draw per level, each level from the one above with linear filtering -----------------
            void mipChain(DxTexture &t)
            {
                if (t.mips <= 1u || !(t.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
                    return;
                ID3D12PipelineState *pso = mipPipeline(t.format);
                if (!pso)
                    return;
                ID3D12Device *device = m_core->device.Get();
                if (t.levelRtv.empty())
                {
                    for (uint32_t i = 0; i < t.mips; ++i)
                    {
                        D3D12_CPU_DESCRIPTOR_HANDLE r = m_core->rtvs.alloc();
                        D3D12_RENDER_TARGET_VIEW_DESC rv{};
                        rv.Format = t.format;
                        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                        rv.Texture2D.MipSlice = i;
                        device->CreateRenderTargetView(t.resource.Get(), &rv, r);
                        t.levelRtv.push_back(r);
                    }
                }
                transition(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                flushBarriers();
                m_cmd->SetPipelineState(pso);
                m_cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                Table samplers;
                for (auto &h : samplers.h)
                    h = static_cast<DxSampler *>(m_linearSampler.get())->handle.ptr;
                m_cmd->SetGraphicsRootDescriptorTable(kRootSamplers, samplerTable(samplers));
                for (uint32_t level = 1; level < t.mips; ++level)
                {
                    Table views;
                    for (auto &h : views.h)
                        h = m_nullSrv.ptr;
                    views.h[0] = ensureLevelSrv(t, level - 1).ptr;
                    m_cmd->SetGraphicsRootDescriptorTable(kRootTextures, textureTable(views));
                    barrier(t.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET, level);
                    flushBarriers();
                    m_cmd->OMSetRenderTargets(1, &t.levelRtv[level], FALSE, nullptr);
                    const float w = static_cast<float>(std::max(1u, t.desc().width >> level));
                    const float h = static_cast<float>(std::max(1u, t.desc().height >> level));
                    const D3D12_VIEWPORT vp{0.0f, 0.0f, w, h, 0.0f, 1.0f};
                    const D3D12_RECT sc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
                    m_cmd->RSSetViewports(1, &vp);
                    m_cmd->RSSetScissorRects(1, &sc);
                    m_cmd->DrawInstanced(3, 1, 0, 0);
                    barrier(t.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, level);
                }
                flushBarriers();
                transition(t, homeState(t));
                // the draws' state is set again at the next draw; the pass's targets bound again
                m_boundPso = nullptr;
                m_emittedTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
                m_emittedTextures = m_emittedSamplers = ~0ull;
                m_texturesDirty = m_viewportDirty = m_scissorDirty = true;
                bindPassTargets();
            }

            ID3D12PipelineState *mipPipeline(DXGI_FORMAT format)
            {
                auto it = m_mipPipelines.find(format);
                if (it != m_mipPipelines.end())
                    return it->second.Get();
                if (!m_mipVs)
                {
                    static const char kSource[] =
                        "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
                        "V vs_main(uint id : SV_VertexID) { V o; float2 p = float2((id << 1) & 2, id & 2); o.uv = p;\n"
                        "  o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
                        "Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
                        "float4 ps_main(V i) : SV_Target { return t0.SampleLevel(s0, i.uv, 0); }\n";
                    ComPtr<ID3DBlob> errors;
                    if (FAILED(D3DCompile(kSource, sizeof(kSource) - 1, "mips", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &m_mipVs, &errors)) ||
                        FAILED(D3DCompile(kSource, sizeof(kSource) - 1, "mips", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &m_mipPs, &errors)))
                    {
                        std::fprintf(stderr, "[rhi] D3D12 mip shaders failed: %s\n",
                                     errors ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
                        m_mipVs.Reset();
                        m_mipPipelines[format] = nullptr;
                        return nullptr;
                    }
                }
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_root.Get();
                pd.VS = {m_mipVs->GetBufferPointer(), m_mipVs->GetBufferSize()};
                pd.PS = {m_mipPs->GetBufferPointer(), m_mipPs->GetBufferSize()};
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.SampleMask = UINT_MAX;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.RasterizerState.DepthClipEnable = TRUE;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = format;
                pd.SampleDesc.Count = 1;
                ComPtr<ID3D12PipelineState> pso;
                if (FAILED(m_core->device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))))
                    std::fprintf(stderr, "[rhi] D3D12 mip pipeline (format %u) failed\n", format);
                m_mipPipelines[format] = pso;
                return pso.Get();
            }

            struct VbSlot
            {
                DxBuffer *buffer = nullptr;
                uint32_t offset = 0;
                uint32_t stride = 0;
            };
            struct StorageTexBinding
            {
                DxTexture *tex = nullptr;
                uint32_t mip = ~0u;
            };
            struct StorageBufBinding
            {
                DxBuffer *buf = nullptr;
                uint64_t offset = 0;
                uint64_t size = 0;
            };

            std::shared_ptr<Core> m_core;
            ComPtr<ID3D12InfoQueue> m_infoQueue;
            std::chrono::steady_clock::time_point m_spikeFrameEnd{};
            uint32_t m_debugPrinted = 0;
            HWND m_hwnd = nullptr;
            bool m_offscreen = false;
            DeviceCapabilities m_caps{};
            ComPtr<IDXGIFactory4> m_factory;
            ComPtr<ID3D12CommandQueue> m_queue;
            ComPtr<ID3D12Fence> m_fence;
            HANDLE m_fenceEvent = nullptr;
            UINT64 m_fenceValue = 0;
            ComPtr<IDXGISwapChain3> m_swapchain;
            ComPtr<ID3D12Resource> m_backbuffers[kBackbuffers];
            D3D12_CPU_DESCRIPTOR_HANDLE m_backRtv[kBackbuffers]{};
            D3D12_RESOURCE_STATES m_backState[kBackbuffers]{};
            std::unique_ptr<DxTexture> m_offscreenBack;
            UINT m_backIndex = 0;
            UINT m_swapFlags = 0;
            uint32_t m_width = 0, m_height = 0;
            std::string m_adapterName;
            uint64_t m_videoMemory = 0;
            bool m_lostReported = false;

            ComPtr<ID3D12RootSignature> m_root, m_computeRoot;
            ComPtr<ID3D12CommandSignature> m_indirectSig;
            ComPtr<ID3D12DescriptorHeap> m_views, m_samplerHeap;
            ffxCreateBackendDX12Desc m_fsrBackend{};
            std::unique_ptr<fsr::Upscaler> m_fsr; // made at the first question about it
            UINT m_viewIncrement = 0, m_samplerIncrement = 0;
            std::unordered_map<Table, UINT, TableHash> m_samplerTables;
            UINT m_samplerNext = 0;
            D3D12_CPU_DESCRIPTOR_HANDLE m_nullSrv{}, m_nullBufferSrv{}, m_nullBufferUav{}, m_nullTextureUav{};
            D3D12_GPU_DESCRIPTOR_HANDLE m_bindlessSrvGpu{}, m_bindlessSamplerGpu{};
            std::vector<bool> m_bindlessActive;
            std::vector<DxTexture *> m_bindlessSlots;
            std::vector<DxTexture *> m_bindlessDirtyTextures;
            std::unique_ptr<Sampler> m_defaultSampler, m_linearSampler;
            ComPtr<ID3D12Resource> m_zeroBuffer;
            D3D12_GPU_VIRTUAL_ADDRESS m_zeroVa = 0;
            ComPtr<ID3D12Resource> m_readback; // readTexture's
            UINT64 m_readbackSize = 0;
            std::vector<std::shared_ptr<DxReadback>> m_pendingReadbacks; // readTextureAsync's

            FrameSlot m_frames[kFrames];
            uint64_t m_frameSerial = 0;
            uint64_t m_submitSerial = 1;
            ComPtr<ID3D12GraphicsCommandList> m_cmd, m_init;
            std::vector<ComPtr<ID3D12GraphicsCommandList>> m_freeLists;
            bool m_recording = false;
            int m_markerDepth = 0;
            std::vector<D3D12_RESOURCE_BARRIER> m_barriers;

            // what the renderer set
            DxPipeline *m_pipeline = nullptr;
            DxComputePipeline *m_computePipeline = nullptr;
            VbSlot m_vbSlots[2]{};
            DxBuffer *m_indexBuffer = nullptr;
            bool m_index32 = false;
            DxTexture *m_textures[kTextureSlots] = {};
            DxSampler *m_samplers[kTextureSlots] = {};
            DxBuffer *m_uniforms[kUniformSlots] = {};
            DxBuffer *m_computeUniforms[kUniformSlots] = {};
            StorageBufBinding m_computeRoBufs[kStorageSlots]{};
            StorageBufBinding m_computeRwBufs[kStorageSlots]{};
            StorageTexBinding m_computeRoTex[kStorageSlots]{};
            StorageTexBinding m_computeRwTex[kStorageSlots]{};
            StorageBufBinding m_gfxStorage[kStorageSlots]{};
            D3D12_VIEWPORT m_viewport{};
            D3D12_RECT m_scissor{};
            float m_blend[4] = {0, 0, 0, 0};
            bool m_texturesDirty = true, m_gfxStorageDirty = true, m_buffersDirty = true, m_viewportDirty = true,
                 m_scissorDirty = true, m_blendDirty = true;
            uint8_t m_uniformDirtyMask = static_cast<uint8_t>((1u << kUniformSlots) - 1u);
            // what the current list has
            ID3D12PipelineState *m_boundPso = nullptr;
            DxPipeline *m_lastVariantPipe = nullptr;
            uint64_t m_lastVariantKey = 0;
            ID3D12PipelineState *m_lastVariantPso = nullptr;
            D3D_PRIMITIVE_TOPOLOGY m_emittedTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
            D3D12_GPU_VIRTUAL_ADDRESS m_emittedCbv[kUniformSlots]{};
            UINT64 m_emittedTextures = ~0ull, m_emittedSamplers = ~0ull;
            Table m_lastViews, m_lastSamplers; // what those tables hold
            bool m_lastViewsValid = false, m_lastSamplersValid = false;
            D3D12_GPU_DESCRIPTOR_HANDLE m_nullViewTableGpu{}, m_nullGfxStorageGpu{}, m_emittedGfxStorage{}, m_computeSamplerGpu{};
            uint64_t m_computeSamplerGen = 0;
            uint8_t m_extraTexMask = 0;
            uint64_t m_samplerGen = 1;
            D3D12_VERTEX_BUFFER_VIEW m_emittedVb[2]{};
            D3D12_INDEX_BUFFER_VIEW m_emittedIb{};
            D3D12_VIEWPORT m_emittedViewport{};
            D3D12_RECT m_emittedScissor{};
            float m_emittedBlend[4] = {};
            bool m_emittedViewportValid = false, m_emittedScissorValid = false, m_emittedBlendValid = false;

            // the pass
            PassDesc m_pass;
            std::string m_passName;
            bool m_inPass = false, m_passMarker = false, m_passToBack = false;
            DxTexture *m_passColor = nullptr, *m_passDepth = nullptr;
            uint32_t m_passWidth = 0, m_passHeight = 0;

            std::mutex m_stagedMutex;
            std::vector<Staged> m_staged;

            ComPtr<ID3DBlob> m_mipVs, m_mipPs;
            std::unordered_map<DXGI_FORMAT, ComPtr<ID3D12PipelineState>> m_mipPipelines;
        };
    }

    std::unique_ptr<Device> createD3D12Device(const DeviceDesc &desc, std::string &error)
    {
        auto device = std::make_unique<D3D12Device>();
        if (!device->create(desc, error))
            return nullptr;
        return device;
    }
}
