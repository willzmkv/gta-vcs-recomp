// Render hardware interface (docs/NATIVE_RENDERER.md): the small set of GPU operations the renderer needs, so the
// renderer never sees a graphics API. One backend per API: D3D11 (rhi/d3d11, Windows), D3D12 (rhi/d3d12, Windows: the
// lower per-draw cost), Vulkan (rhi/vulkan, Linux, and Windows to compare) and null (rhi/null, no GPU work). Immutable pipelines, explicit passes, copies and readbacks as
// plain operations.
//
// Threading: one device, used from one thread (the main thread). No API types appear in this header.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rhi
{
    enum class Format : uint8_t
    {
        Unknown,
        RGBA8,  // 8-bit unorm, R in the lowest byte
        R32F,
        D32F,   // depth
        BGRA8,  // 8-bit unorm, B in the lowest byte (sampled only, createTextureLevels: texture packs)
        // block-compressed unorm, 4x4 texels a block (sampled only, createTextureLevels: texture packs,
        // docs/TEXTURE_PACKS.md); Device::blockCompression() says whether they can be made
        BC1,
        BC2,
        BC3,
        BC4,
        BC5,
        BC7,
        RG16F, // two half floats (motion vectors: a render target, no upload or read back)
    };

    constexpr bool blockCompressed(Format f) { return f >= Format::BC1 && f <= Format::BC7; }
    // a level's rows as stored: rows of texels, or of 4x4 blocks (BC1 / BC4 8 bytes a block, the others 16)
    constexpr uint32_t rowBytes(Format f, uint32_t width)
    {
        return blockCompressed(f) ? ((width + 3u) / 4u) * (f == Format::BC1 || f == Format::BC4 ? 8u : 16u) : width * 4u;
    }
    constexpr uint32_t rowCount(Format f, uint32_t height) { return blockCompressed(f) ? (height + 3u) / 4u : height; }

    enum TextureUsage : uint32_t
    {
        UsageSampled = 1u << 0,
        UsageRenderTarget = 1u << 1,
        UsageDepth = 1u << 2,
        UsageDynamic = 1u << 3, // rewritten by the CPU often (whole texture)
        UsageStorage = 1u << 4, // compute UAV (RWTexture2D): single-sampled, non-depth, non-dynamic, uncompressed formats
    };

    struct TextureDesc
    {
        uint32_t width = 0;
        uint32_t height = 0;
        Format format = Format::RGBA8;
        uint32_t usage = UsageSampled;
        const char *name = nullptr; // debug name
        uint32_t samples = 1;       // > 1: multisampled render target / depth (not sampled: resolveTexture first)
        uint32_t mipLevels = 1;     // 0: the full chain, made from level 0 by generateMips (sampled + render target)
    };

    class Texture
    {
    public:
        virtual ~Texture() = default;
        const TextureDesc &desc() const { return m_desc; }

    protected:
        TextureDesc m_desc;
    };

    // [vcs][sa] Device::readTextureAsync's result: RGBA8 rows top-down, rowPitch() bytes apart, valid once done().
    class Readback
    {
    public:
        virtual ~Readback() = default;
        virtual bool done() const = 0;
        virtual bool failed() const { return false; }
        virtual const uint8_t *data() const = 0;
        virtual uint32_t rowPitch() const = 0;
        uint32_t width = 0, height = 0;
    };

    enum class BufferUsage : uint8_t
    {
        Vertex = 1u << 0,
        Index = 1u << 1,
        Constant = 1u << 2,
        Storage = 1u << 3,
        Indirect = 1u << 4,
    };
    inline constexpr BufferUsage operator|(BufferUsage a, BufferUsage b) noexcept
    {
        return static_cast<BufferUsage>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
    }
    inline constexpr BufferUsage operator&(BufferUsage a, BufferUsage b) noexcept
    {
        return static_cast<BufferUsage>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
    }
    inline constexpr BufferUsage operator~(BufferUsage a) noexcept
    {
        return static_cast<BufferUsage>(~static_cast<uint8_t>(a));
    }
    inline constexpr BufferUsage &operator|=(BufferUsage &a, BufferUsage b) noexcept
    {
        return a = a | b;
    }
    inline constexpr BufferUsage &operator&=(BufferUsage &a, BufferUsage b) noexcept
    {
        return a = a & b;
    }
    inline constexpr bool hasUsage(BufferUsage a, BufferUsage mask) noexcept
    {
        return (static_cast<uint8_t>(a) & static_cast<uint8_t>(mask)) != 0u;
    }
    static_assert(hasUsage(BufferUsage::Vertex | BufferUsage::Index, BufferUsage::Index));
    static_assert(!hasUsage(BufferUsage::Vertex | BufferUsage::Index, BufferUsage::Constant));
    static_assert(hasUsage(BufferUsage::Storage, BufferUsage::Storage));
    static_assert(!hasUsage((BufferUsage::Vertex | BufferUsage::Storage) & ~BufferUsage::Storage, BufferUsage::Storage));

    // Buffer creation parameters. GPU-written Storage or Indirect buffers MUST set `dynamic = false` (backends reject
    // `Indirect` with `dynamic = true` and any unsupported `Storage` + `dynamic` combination cleanly).
    struct BufferDesc
    {
        size_t size = 0;
        BufferUsage usage = BufferUsage::Vertex;
        bool dynamic = true; // CPU-written (whole buffer per update); MUST be false for GPU-written Storage / Indirect
        const char *name = nullptr;
        uint32_t elementStride = 0; // non-zero = Structured/RWStructured stride, 0 = ByteAddress
    };

    class Buffer
    {
    public:
        virtual ~Buffer() = default;
        const BufferDesc &desc() const { return m_desc; }

    protected:
        BufferDesc m_desc;
    };

    enum class Filter : uint8_t
    {
        Nearest,
        Linear,
    };

    enum class Wrap : uint8_t
    {
        Clamp,
        Repeat,
    };

    struct SamplerDesc
    {
        Filter filter = Filter::Nearest;
        Wrap wrapU = Wrap::Clamp;
        Wrap wrapV = Wrap::Clamp;
        uint32_t anisotropy = 0; // > 1: anisotropic filtering with up to that many samples (Linear)
    };

    class Sampler
    {
    public:
        virtual ~Sampler() = default;
    };

    enum class Topology : uint8_t
    {
        Triangles,
        TriangleStrip,
        Lines,
        Points,
    };

    enum class BlendFactor : uint8_t
    {
        Zero,
        One,
        SrcAlpha,
        InvSrcAlpha,
        DstAlpha,
        InvDstAlpha,
        Src1Alpha,    // dual-source blending
        InvSrc1Alpha,
        Constant,     // the pass's blend constant
        InvConstant,
        DstColor,     // the destination colour as the source factor (Cd*(1+C))
    };

    enum class BlendOp : uint8_t
    {
        Add,
        Subtract,        // src - dst
        ReverseSubtract, // dst - src
        Min,
        Max,
    };

    struct BlendState
    {
        bool enable = false;
        BlendFactor srcColor = BlendFactor::One;
        BlendFactor dstColor = BlendFactor::Zero;
        BlendOp colorOp = BlendOp::Add;
        BlendFactor srcAlpha = BlendFactor::One;
        BlendFactor dstAlpha = BlendFactor::Zero;
        BlendOp alphaOp = BlendOp::Add;
        uint8_t writeMask = 0xF; // RGBA bits
        bool alphaToCoverage = false;
    };

    enum class Compare : uint8_t
    {
        Never,
        Less,
        Equal,
        LessEqual,
        Greater,
        NotEqual,
        GreaterEqual,
        Always,
    };

    struct DepthState
    {
        bool test = false;
        bool write = false;
        Compare func = Compare::Always;
    };

    enum class VertexFormat : uint8_t
    {
        Float1,
        Float2,
        Float3,
        Float4,
        UByte4Norm,
        UInt1,
    };

    struct VertexAttribute
    {
        const char *semantic = "TEXCOORD"; // HLSL semantic name; GLSL/MSL backends use the order
        uint32_t semanticIndex = 0;
        VertexFormat format = VertexFormat::Float4;
        uint32_t offset = 0;
        uint32_t inputSlot = 0;
        bool instanceRate = false;
    };

    // Compiled shader for this device (D3D11 / D3D12: DXBC from fxc; Vulkan: SPIR-V from tools/hlsl_spirv.py).
    struct ShaderCode
    {
        const void *data = nullptr;
        size_t size = 0;
    };

    struct PipelineDesc
    {
        ShaderCode vertex;
        ShaderCode pixel;
        std::vector<VertexAttribute> attributes; // empty: vertices come from the vertex id
        uint32_t stride = 0;
        Topology topology = Topology::Triangles;
        BlendState blend;
        DepthState depth;
        bool scissor = false;
        bool depthClip = true; // false: depth outside 0..1 is not clipped (clip distances still apply)
        const char *name = nullptr;
        uint32_t instanceStride = 0;
        bool bindless = false;
    };

    class Pipeline
    {
    public:
        virtual ~Pipeline() = default;
    };

    // A pass draws into one colour target (null = the swapchain's back buffer, unless depthOnly) and an optional
    // depth target. Colour and depth targets bound together must be the same size.
    struct PassDesc
    {
        Texture *color = nullptr;
        Texture *depth = nullptr;
        bool depthOnly = false; // no colour target: only `depth`
        bool clearColor = false;
        float clearRgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        bool clearDepth = false;
        float clearDepthValue = 0.0f;
        const char *name = nullptr;
    };

    enum class Backend : uint8_t
    {
        D3D11,
        Vulkan,
        Null,  // no GPU work: textures read back as zeros (bring-up and tests of the CPU side)
        D3D12, // (after Null: vcs.ini keeps the numbers of the others)
    };
    const char *backendName(Backend backend);         // "D3D11", "D3D12", "Vulkan", "null"
    bool backendFromName(const char *name, Backend &out); // d3d11 | d3d12 | vulkan | null, any case
    bool backendBuilt(Backend backend);               // compiled into this build
    Backend defaultBackend();                         // D3D12 on Windows (D3D11 without it), Vulkan elsewhere

    // What the Vulkan backend needs from the window (the platform layer's SDL): opaque to the RHI.
    struct VulkanWindow
    {
        const char *const *(*instanceExtensions)(uint32_t *count) = nullptr; // for the surface
        bool (*createSurface)(void *instance, uint64_t *surface) = nullptr;  // VkInstance -> VkSurfaceKHR
    };

    // A graphics card the game can draw with (Graphics > Graphics card; GitHub issue 112: a laptop started the game on
    // its integrated chip). `id` names it in vcs.ini and DeviceDesc::gpu: made from the PCI vendor / device ids (and
    // which of several identical cards), so the same card has the same id under D3D11 and Vulkan and across starts.
    struct Gpu
    {
        std::string name;        // as the driver names it ("NVIDIA GeForce GTX 1080 Ti"); " #2" on a second identical card
        uint32_t vendorId = 0;   // PCI
        uint32_t deviceId = 0;
        bool integrated = false; // the CPU's chip (D3D11: DXCore's IsIntegrated, Windows 10 2004+; Vulkan: the device type)
        int id = 0;              // > 0
    };
    int gpuId(uint32_t vendorId, uint32_t deviceId, int ordinal); // ordinal: 0, or n for the n+1th identical card
    // The cards, the fastest first (D3D11: DXGI's high-performance ranking; Vulkan: discrete before integrated). D3D11
    // where it is built (Windows), else Vulkan; software renderers left out. Empty when none can be listed.
    std::vector<Gpu> listGpus();

    struct DeviceDesc
    {
        Backend backend = defaultBackend();
        int gpu = 0; // a Gpu::id; 0 or an id no card has: the fastest (the first of listGpus)
        void *nativeWindow = nullptr; // D3D11 / D3D12: the HWND
        VulkanWindow vulkan;          // Vulkan
        uint32_t width = 0;
        uint32_t height = 0;
        bool debug = false;     // API validation layer (when installed)
        bool offscreen = false; // Vulkan: no swapchain, the back buffer is a texture (hidden windows: test runs)
    };

    struct DeviceCapabilities
    {
        bool compute = false;
        bool indirectCount = false;
        bool bindlessTextures = false;
        uint32_t maxBindlessTextures = 0;
    };

    // Upscaling from several frames (AMD's FSR 3.1 and FSR 4.1, rhi/fsr.h; docs/NATIVE_RENDERER.md, "FSR 3.1 and 4.1")
    enum class TemporalUpscaler : uint8_t
    {
        Fsr3, // any card
        Fsr4, // the cards AMD supports it on (its neural network)
    };

    struct TemporalUpscaleDesc
    {
        TemporalUpscaler version = TemporalUpscaler::Fsr3;
        Texture *color = nullptr;  // RGBA8, drawn with the frame's jitter; its top left renderWidth x renderHeight is used
        Texture *depth = nullptr;  // D32F or R32F, of the same draws, larger = nearer; UsageSampled
        Texture *motion = nullptr; // RG16F: where each pixel was a frame ago minus where it is, without jitter
        Texture *output = nullptr; // RGBA8 with UsageStorage, all of it written
        uint32_t renderWidth = 0, renderHeight = 0;
        float jitterX = 0.0f, jitterY = 0.0f;           // how far the picture was moved, render pixels, right / down
        float motionScaleX = 1.0f, motionScaleY = 1.0f; // `motion` to render pixels
        float sharpness = 0.0f;                         // 0..1, 0 = none
        float frameMs = 16.7f;
        float cameraNear = 0.1f, cameraFar = 1000.0f, cameraFovY = 1.0f; // the depth's 1 and 0 (metres); radians
        bool reset = false;     // nothing of the frames before (a cut)
        bool debugView = false; // FSR's own view of its inputs over the picture
    };

    struct ComputePipelineDesc
    {
        ShaderCode compute{};
        const char *name = nullptr;
    };

    class ComputePipeline
    {
    public:
        virtual ~ComputePipeline() = default;
    };

    class Device
    {
    public:
        virtual ~Device() = default;

        virtual Backend backend() const = 0;
        virtual const std::string &adapterName() const = 0;
        // Returns optional GPU-driven feature capabilities (D3D11 and Null report all false / 0).
        virtual DeviceCapabilities capabilities() const { return {}; }

        // ---- resources --------------------------------------------------------------------------------------------
        // `data`: initial contents, rows top-down, `rowPitch` bytes apart (0 = tightly packed).
        virtual std::unique_ptr<Texture> createTexture(const TextureDesc &desc, const void *data = nullptr, uint32_t rowPitch = 0) = 0;
        virtual void updateTexture(Texture &texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void *data,
                                   uint32_t rowPitch = 0) = 0;
        // Waits for the GPU and copies a region out (RGBA8 / R32F only). Slow: screenshots, dumps, tests.
        virtual bool readTexture(Texture &texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, void *out,
                                 uint32_t rowPitch = 0) = 0;
        // [vcs][sa] Asynchronous RGBA8 texture readback (D3D12 submits without GPU wait; other backends fall back to
        // synchronous readTexture in rhi.cpp). Safe to poll done() and read data() from a worker thread once done().
        virtual std::shared_ptr<Readback> readTextureAsync(Texture &texture, uint32_t x, uint32_t y, uint32_t width,
                                                           uint32_t height);
        virtual void copyTexture(Texture &dst, uint32_t dstX, uint32_t dstY, Texture &src, uint32_t srcX, uint32_t srcY,
                                 uint32_t width, uint32_t height) = 0;
        // a multisampled texture averaged into a single-sampled one of the same size and format
        virtual void resolveTexture(Texture &dst, Texture &src) = 0;
        // the mip chain of a texture made with mipLevels 0, from level 0
        virtual void generateMips(Texture &texture) = 0;
        // A sampled texture of desc.format (RGBA8, BGRA8 or block-compressed) with its mip chain given: `levels[i]` is
        // level i (max(1, width >> i) x max(1, height >> i), tightly packed rows of rowBytes / rowCount), `levelCount` of
        // them. Not a render target and no generateMips: a burst of new textures costs one plain creation each
        // (PERFORMANCE.md 21).
        virtual std::unique_ptr<Texture> createTextureLevels(const TextureDesc &desc, const void *const *levels, uint32_t levelCount) = 0;
        // Whether block-compressed textures can be made (D3D11: always, feature level 11; Vulkan: textureCompressionBC).
        virtual bool blockCompression() const { return true; }
        // Whether BlendFactor::Src1Alpha / InvSrc1Alpha may be used (dual-source blending).
        virtual bool dualSourceBlend() const { return true; }
        // The card's own memory in bytes (DXGI's dedicated video memory; Vulkan's device-local heaps), 0 when unknown:
        // what the texture packs' cache is sized by (render/texture_replacements.h).
        virtual uint64_t videoMemory() const { return 0; }
        // True when createTexture (one level, with data, not a target) and createTextureLevels may be called from any
        // thread while the owner draws (D3D11: device creation calls are free-threaded; Vulkan: the image is made there
        // and its first contents staged, then recorded into the set-up commands at the owner's next submit).
        virtual bool freeThreadedCreation() const { return false; }

        virtual std::unique_ptr<Buffer> createBuffer(const BufferDesc &desc, const void *data = nullptr) = 0;
        virtual void updateBuffer(Buffer &buffer, const void *data, size_t size) = 0; // from offset 0, the rest discarded
        // Updates `[offset, offset + size)` of a static buffer (`!buffer.desc().dynamic`), preserving bytes outside
        // the range. Ends any active pass so the transfer executes in command order.
        virtual void updateBufferRegion(Buffer &buffer, size_t offset, const void *data, size_t size) = 0;
        // Copies `size` bytes from `src + srcOffset` to `dst + dstOffset` on the GPU (requires `!dynamic` buffers).
        // Ends any active pass and synchronizes barriers cleanly around the transfer.
        virtual void copyBuffer(Buffer &dst, size_t dstOffset, Buffer &src, size_t srcOffset, size_t size) = 0;

        virtual std::unique_ptr<Sampler> createSampler(const SamplerDesc &desc) = 0;
        virtual std::unique_ptr<Pipeline> createPipeline(const PipelineDesc &desc) = 0;
        // Creates a compute pipeline from compiled SM 5.1 DXBC / SPIR-V bytecode; returns nullptr if unsupported or invalid.
        virtual std::unique_ptr<ComputePipeline> createComputePipeline(const ComputePipelineDesc &desc)
        {
            (void)desc;
            return nullptr;
        }

        // ---- drawing ----------------------------------------------------------------------------------------------
        // beginPass sets the viewport to the whole target and clears the scissor to it.
        virtual void beginPass(const PassDesc &pass) = 0;
        virtual void endPass() = 0;
        virtual void setViewport(float x, float y, float width, float height) = 0;
        virtual void setScissor(int x, int y, int width, int height) = 0;
        virtual void setBlendConstant(const float rgba[4]) = 0;
        virtual void setPipeline(Pipeline &pipeline) = 0;
        virtual void setVertexBuffer(Buffer &buffer, uint32_t offset = 0) = 0;
        // Binds a vertex buffer to input `slot` (0..1); `slot == 0` aliases `setVertexBuffer(*buffer, offset)`.
        // `buffer == nullptr` unbinds the slot. `stride == 0` uses the pipeline slot stride (`PipelineDesc::stride` /
        // `instanceStride`); non-zero must match the bound pipeline's slot stride on Vulkan.
        virtual void setVertexBufferSlot(uint32_t slot, Buffer *buffer, uint32_t offset = 0, uint32_t stride = 0)
        {
            (void)slot;
            (void)buffer;
            (void)offset;
            (void)stride;
        }
        virtual void setIndexBuffer(Buffer &buffer, bool uint32Indices) = 0;
        virtual void setTexture(uint32_t slot, Texture *texture, Sampler *sampler) = 0; // pixel shader
        virtual void setConstants(uint32_t slot, Buffer &buffer) = 0;                    // vertex + pixel shader
        virtual void draw(uint32_t vertexCount, uint32_t firstVertex = 0) = 0;
        // the vertices `instanceCount` times; the vertex shader tells them apart by SV_InstanceID (0..instanceCount-1)
        virtual void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex = 0) = 0;
        virtual void drawIndexed(uint32_t indexCount, uint32_t firstIndex = 0, int32_t baseVertex = 0) = 0;
        // Draws `instanceCount` indexed instances starting at `firstInstance` (offsetting instance-rate stream 1, e.g.
        // `CHUNK_ID`, uniformly across D3D12/Vulkan; note `SV_InstanceID` still starts at 0 in D3D).
        virtual void drawIndexedInstanced(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t baseVertex,
                                          uint32_t firstInstance) = 0;
        // Executes indirect indexed draws with GPU-supplied count inside an active `beginPass`/`endPass` with bound
        // `Pipeline` and `IndexBuffer`. `argBuffer` & `countBuffer` require `BufferUsage::Indirect` (`dynamic = false`);
        // offsets must be 4-byte aligned; `stride == 20` (`DrawIndexedArguments`); GPU count must be <= `maxDraws`.
        virtual void drawIndexedIndirectCount(Buffer &argBuffer, uint64_t argOffset, Buffer &countBuffer, uint64_t countOffset,
                                              uint32_t maxDraws, uint32_t stride)
        {
            (void)argBuffer;
            (void)argOffset;
            (void)countBuffer;
            (void)countOffset;
            (void)maxDraws;
            (void)stride;
        }

        // ---- compute / storage / bindless (when capabilities() supports them) -------------------------------------
        // Binds a compute pipeline (or nullptr to clear).
        virtual void setComputePipeline(ComputePipeline *pipeline) { (void)pipeline; }
        // Binds a constant buffer to compute slots `b0..b3` (`slot < 4`).
        virtual void setComputeConstants(uint32_t slot, Buffer *buffer)
        {
            (void)slot;
            (void)buffer;
        }
        // Binds a storage buffer for compute (`slot` 0..3): `readOnly == false` binds `u0..u3` (SPIR-V 40..43),
        // `readOnly == true` binds `t8..t11` (SPIR-V 48..51); `size == 0` covers `buffer->desc().size - offset`.
        virtual void setStorageBuffer(uint32_t slot, Buffer *buffer, bool readOnly, uint64_t offset = 0, uint64_t size = 0)
        {
            (void)slot;
            (void)buffer;
            (void)readOnly;
            (void)offset;
            (void)size;
        }
        // Binds a read-only storage buffer (`slot` 0..3 -> `t8..t11`, SPIR-V 48..51) for the active graphics pass;
        // `size == 0` covers `buffer->desc().size - offset`.
        virtual void setGraphicsStorageBuffer(uint32_t slot, Buffer *buffer, uint64_t offset = 0, uint64_t size = 0)
        {
            (void)slot;
            (void)buffer;
            (void)offset;
            (void)size;
        }
        // Binds a storage texture for compute (`slot` 0..3): `readOnly == false` binds `u8..u11` (`RWTexture2D` single
        // `mipLevel`, SPIR-V 56..59, requires `UsageStorage`); `readOnly == true` binds `t0..t3` (compute `Texture2D`
        // SRV of `mipLevel`, or all mips when `mipLevel == ~0u`, SPIR-V 16..19).
        virtual void setStorageTexture(uint32_t slot, Texture *texture, uint32_t mipLevel, bool readOnly)
        {
            (void)slot;
            (void)texture;
            (void)mipLevel;
            (void)readOnly;
        }
        // Dispatches `groupX * groupY * groupZ` thread groups. Must execute outside active graphics passes (if a pass
        // is active, backends end it cleanly before dispatching so D3D12 and Vulkan share identical pass state).
        virtual void dispatch(uint32_t groupX, uint32_t groupY, uint32_t groupZ)
        {
            (void)groupX;
            (void)groupY;
            (void)groupZ;
        }
        // Inserts a UAV / compute-to-next-consumer barrier for `buffer`/`texture` (or global when both are null). Must
        // execute outside active graphics passes (if a pass is active, backends end it cleanly before issuing barriers).
        virtual void uavBarrier(Buffer *buffer = nullptr, Texture *texture = nullptr)
        {
            (void)buffer;
            (void)texture;
        }
        // Registers a non-owning texture reference in the bindless table (valid slots >= 1; returns 0u on failure or
        // unsupported). `texture` must remain valid until `unregisterBindlessTexture(slot)`. `sampler` is optional
        // (shaders sample via Set 1 `gBindlessSamplers`).
        virtual uint32_t registerBindlessTexture(Texture *texture, Sampler *sampler = nullptr)
        {
            (void)texture;
            (void)sampler;
            return 0u;
        }
        // Unregisters a bindless slot previously returned by `registerBindlessTexture` (0u is ignored).
        virtual void unregisterBindlessTexture(uint32_t slot) { (void)slot; }
        // Updates Set 1 `gBindlessSamplers[slot]` (`slot < 16`) on bindless-capable devices. `nullptr` resets slot 1 to
        // default linear and all other slots (including 0) to default point. `sampler` must remain valid while bound to
        // `slot` until replaced by another sampler, `nullptr`, or device destruction, and calls must occur outside
        // active GPU consumption of `slot`.
        virtual void setBindlessSampler(uint32_t slot, Sampler *sampler)
        {
            (void)slot;
            (void)sampler;
        }

        // Whether temporalUpscale can use this version here (the DLLs, the card).
        virtual bool temporalUpscalerAvailable(TemporalUpscaler version)
        {
            (void)version;
            return false;
        }
        // Enlarges a picture with what the frames before it showed. Once per drawn frame, outside a pass (an active one is
        // ended). false: nothing written.
        virtual bool temporalUpscale(const TemporalUpscaleDesc &desc)
        {
            (void)desc;
            return false;
        }

        virtual void pushMarker(const char *name) = 0; // debugger / profiler annotations
        virtual void popMarker() = 0;

        // ---- swapchain --------------------------------------------------------------------------------------------
        virtual void backbufferSize(uint32_t &width, uint32_t &height) const = 0;
        virtual void resize(uint32_t width, uint32_t height) = 0;
        // Immediate: as soon as it is drawn, never torn (flip model: a newer frame replaces one not shown yet);
        // Vsync: waits for the display's refresh; Tearing: at once, mid-refresh if need be (lowest latency, VRR - falls
        // back to Immediate where the system can't).
        enum class PresentMode : uint8_t
        {
            Immediate,
            Vsync,
            Tearing,
        };
        virtual void present(PresentMode mode) = 0;
        // The input snapshot time (steady_clock ns) of the frame about to be presented: a backend that can tell when the
        // GPU finished it reports the input-to-screen delay (Vulkan: PS2X_RHI_STATS). Before present.
        virtual void setFrameInputTime(int64_t) {}

        // What the display told of the frames presented since the last call, oldest first (Vulkan with
        // VK_EXT_present_timing, where the window system tells; else never any). steady_clock nanoseconds.
        struct ShownFrame
        {
            uint64_t queued = 0;   // when present handed it over
            uint64_t shown = 0;    // when its first pixel went out; 0: a newer one took its place
            uint64_t refresh = 0;  // the display's refresh period, 0 when not known
            bool variable = false; // the display refreshes when a frame comes (VRR)
        };
        virtual void takeShownFrames(std::vector<ShownFrame> &out) { out.clear(); }

        // AMD Anti-Lag 2 (Vulkan, VK_AMD_anti_lag): on, frameStart() waits until the GPU can take the frame about to
        // start, so its input is read as late as possible. frameStart: before a frame's input is read, every host frame.
        virtual bool antiLagOffered() const { return false; }
        virtual void setAntiLag(bool) {}
        virtual void frameStart() {}

        // ---- Dear ImGui renderer (the ImGui context belongs to the platform layer) ---------------------------------
        virtual bool uiInit() = 0;
        virtual void uiNewFrame() = 0;               // before ImGui::NewFrame
        virtual void uiRender(void *imDrawData) = 0; // ImDrawData *, into the current pass
        virtual void uiShutdown() = 0;
    };

    // The device of desc.backend. Null with `error` set when that backend isn't built or no device / swapchain could be
    // made.
    std::unique_ptr<Device> createDevice(const DeviceDesc &desc, std::string &error);

    // The backends (rhi.cpp calls them; each exists only when built).
    std::unique_ptr<Device> createD3D11Device(const DeviceDesc &desc, std::string &error);
    std::unique_ptr<Device> createD3D12Device(const DeviceDesc &desc, std::string &error);
    std::unique_ptr<Device> createVulkanDevice(const DeviceDesc &desc, std::string &error);
    std::unique_ptr<Device> createNullDevice(const DeviceDesc &desc, std::string &error);
    std::vector<Gpu> listD3D11Gpus();  // listGpus() for each backend
    std::vector<Gpu> listVulkanGpus();
    // Fills in the ids (and " #2" names) of a list in its final order: shared by the backends so they agree.
    void numberGpus(std::vector<Gpu> &gpus);
}
