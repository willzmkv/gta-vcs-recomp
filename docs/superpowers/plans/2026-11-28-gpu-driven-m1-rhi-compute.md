# GPU-Driven Architecture — Milestone 1 (RHI Compute, Storage, Bindless & Indirect) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build and verify the RHI foundation on `exp/native-cxx` supporting compute shaders, storage buffers/textures, Set 1 bindless textures (`D3D12` SM 5.1 & `Vulkan` 1.2+), and `drawIndexedIndirectCount` (`20B` args + Stream 1 `CHUNK_ID`), proven end-to-end by an automated GPU Compute-to-Indirect render target readback self-test (`VCS_SELFTEST=1`).

**Architecture:** Extend [src/rhi/rhi.h](file:///D:/Games/vcs-agent/src/rhi/rhi.h) with composable `BufferUsage` bitflags, `TextureUsage::UsageStorage`, `DeviceCapabilities`, `ComputePipeline`, UAV barriers, Set 1 bindless texture registration, Stream 1 per-instance vertex attributes, and `drawIndexedIndirectCount`. Implement all new paths across D3D12 (`rhi_d3d12.cpp`, adding windowless `m_offscreen` support) and Vulkan (`rhi_vulkan.cpp`, separating Set 0 push descriptors `<= 24` bindings from Set 1 `UPDATE_AFTER_BIND`), keeping D3D11 (`rhi_d3d11.cpp`) and `NullDevice` untouched as safe fallbacks (`capabilities().compute == false`).

**Tech Stack:** C++20, D3D12 (`d3d12.h`, `d3dcompiler_47` SM 5.1), Vulkan 1.4 preferencial / fallback 1.3 (`volk`, `VMA`, `VkPhysicalDeviceVulkan12Features` / `VkPhysicalDeviceVulkan14Features`), CMake, `tools/hlsl_dxbc.py`, `tools/hlsl_spirv.py` (`glslang 11:16.6.0`), ThinLTO (`tools/build.py --opt lto`).

**Status (2026-11-28):** **DONE** — Tasks 1–5 e revisão cumulativa final aprovadas em `exp/native-cxx` (commits `6c96b9e`..`80746b4`). Verificado com ThinLTO, `VCS_SELFTEST=1` + `PS2X_RHI_DEBUG=1` (`[selftest] 0 failure(s)`, D3D12 Debug Layer e Vulkan 1.4 RX 7700 XT) e `cutscene_check.py` (`PASS`). Observação de ambiente: `VK_LAYER_KHRONOS_validation` não está instalada neste host Windows, portanto a validação Vulkan de camadas permanece pendente de execução em máquina com Vulkan SDK instalado.

**Scope Note:** This is Plan 1 of 4 covering **Milestone 1** from [2026-11-28-gpu-driven-occlusion-design.md](file:///D:/Games/vcs-agent/docs/superpowers/specs/2026-11-28-gpu-driven-occlusion-design.md). Subsequent plans cover M2 (`WorldArena` + GPU Clipping/`GON_C3`), M3 (Two-Pass Reversed-Z Hi-Z Occlusion Culling), and M4 (GPU Skinning, Foliage A2C & Coronas) after M1 builds cleanly and passes hardware validation.

---

### Verified HLSL <-> SPIR-V / D3D12 Binding Table (`glslang 16.6.0` checked with `--spirv-dis --spirv-val`)

`glslang` invocation flags:
`--shift-texture-binding 16 --shift-sampler-binding 32 --shift-ssbo-binding 40 --shift-image-binding 48`

| HLSL Register (`space`) | Type | D3D12 Root Mapping | Vulkan SPIR-V `(Set, Binding)` | Stage Visibility |
| :--- | :--- | :--- | :--- | :--- |
| `b0..b3, space0` | `cbuffer` | Root CBVs `0..3` | `(0, 0..3)` `UNIFORM_BUFFER` | Graphics & Compute |
| `t0..t7, space0` | `Texture2D` | SRV Table `t0..t7` | `(0, 16..23)` `SAMPLED_IMAGE` | Graphics & Compute (`t0..t3`) |
| `s0..s7, space0` | `SamplerState` | Sampler Table `s0..s7` | `(0, 32..39)` `SAMPLER` | Graphics & Compute (`s0..s3`) |
| `u0..u3, space0` | `RWStructuredBuffer` / `RWByteAddressBuffer` | UAV Table `u0..u3` | `(0, 40..43)` `STORAGE_BUFFER` | Compute |
| `t8..t11, space0` | `StructuredBuffer` / `ByteAddressBuffer` | SRV Table `t8..t11` | `(0, 48..51)` `STORAGE_BUFFER` | Graphics (`VS`/`PS`) & Compute |
| `u8..u11, space0` | `RWTexture2D` | UAV Table `u8..u11` | `(0, 56..59)` `STORAGE_IMAGE` | Compute |
| `t0[4096], space1` | `Texture2D<float4>` bindless | Bindless SRV Table (`space1`) | `(1, 16)` `SAMPLED_IMAGE[4096]` | Graphics |
| `s0[16], space1` | `SamplerState` bindless | Bindless Sampler Table (`space1`) | `(1, 32)` `SAMPLER[16]` | Graphics |

Graphics Set 0 uses `24` push descriptors; Compute Set 0 uses `24` push descriptors — both safely within `maxPushDescriptors = 32`.

---

### Task 1: Extend Shader Build Toolchain (`tools/hlsl_spirv.py`, `src/render/CMakeLists.txt`, `gpu_selftest.hlsl`) — DONE (`6c96b9e` -> `c56867c`, Reviewed & Approved)

**Files:**
- Modify: `D:/Games/vcs-agent/tools/hlsl_spirv.py:85-123`
- Modify: `D:/Games/vcs-agent/src/render/CMakeLists.txt:1-98`
- Create: `D:/Games/vcs-agent/src/render/shaders/gpu_selftest.hlsl`
- Modify: `D:/Games/vcs-agent/src/render/gs_shaders.h:10-31`
- Modify: `D:/Games/vcs-agent/src/render/gs_shaders.cpp:100-191`

- [x] **Step 1: Add `--stage comp`, disjoint binding shifts, and `patch_nonuniform_indexing` to `D:/Games/vcs-agent/tools/hlsl_spirv.py`**

Add right after `patch_dual_source(words)` and update `main()`:

```python
def patch_nonuniform_indexing(words):
    """Decorate Set 1 descriptor array AccessChains, loads, and dynamic indices with
    OpDecorate <id> NonUniform (SPV_EXT_descriptor_indexing)."""
    if len(words) < 5 or words[0] != 0x07230203:
        return words
    OP_EXT, OP_CAPABILITY, OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY, OP_TYPE_POINTER = 10, 17, 28, 29, 32
    OP_VARIABLE, OP_LOAD, OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_DECORATE = 59, 61, 65, 66, 71
    CAP_SHADER_NON_UNIFORM, CAP_SAMPLED_IMAGE_NON_UNIFORM_INDEXING = 5301, 5304
    DEC_DESCRIPTOR_SET, DEC_NON_UNIFORM, SC_UNIFORM_CONSTANT = 34, 5300, 0

    arr_types, ptr_to_arr, var_desc_set, set1_vars, already_decorated = set(), set(), {}, set(), set()
    nonuniform_ac, nonuniform_targets = set(), set()
    has_ext = has_cap_nu = has_cap_si = False
    first_ext_pos = first_dec_pos = None

    i, n = 5, len(words)
    while i < n:
        wc, op = words[i] >> 16, words[i] & 0xFFFF
        if wc == 0:
            break
        if op == OP_EXT and i + 1 < n:
            if first_ext_pos is None:
                first_ext_pos = i
            name = b"".join(w.to_bytes(4, "little") for w in words[i + 1 : i + wc]).split(b"\x00", 1)[0]
            if name == b"SPV_EXT_descriptor_indexing":
                has_ext = True
        elif op == OP_CAPABILITY and wc >= 2:
            if words[i + 1] == CAP_SHADER_NON_UNIFORM:
                has_cap_nu = True
            elif words[i + 1] == CAP_SAMPLED_IMAGE_NON_UNIFORM_INDEXING:
                has_cap_si = True
        elif op in (OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY) and wc >= 2:
            arr_types.add(words[i + 1])
        elif op == OP_TYPE_POINTER and wc >= 4:
            if words[i + 2] == SC_UNIFORM_CONSTANT and words[i + 3] in arr_types:
                ptr_to_arr.add(words[i + 1])
        elif op == OP_DECORATE and wc >= 3:
            if first_dec_pos is None:
                first_dec_pos = i
            if words[i + 2] == DEC_DESCRIPTOR_SET and wc >= 4:
                var_desc_set[words[i + 1]] = words[i + 3]
            elif words[i + 2] == DEC_NON_UNIFORM:
                already_decorated.add(words[i + 1])
        elif op == OP_VARIABLE and wc >= 4:
            if var_desc_set.get(words[i + 2]) == 1 and words[i + 1] in ptr_to_arr:
                set1_vars.add(words[i + 2])
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and wc >= 5:
            if words[i + 3] in set1_vars:
                nonuniform_ac.add(words[i + 2])
                nonuniform_targets.add(words[i + 2])
                nonuniform_targets.add(words[i + 4])
        elif op == OP_LOAD and wc >= 4:
            if words[i + 3] in nonuniform_ac:
                nonuniform_targets.add(words[i + 2])
        i += wc

    dec_words = []
    for tid in sorted(nonuniform_targets):
        if tid not in already_decorated:
            dec_words += [(3 << 16) | OP_DECORATE, tid, DEC_NON_UNIFORM]
            already_decorated.add(tid)
    if not dec_words or first_dec_pos is None:
        return words

    cap_words = []
    if not has_cap_nu:
        cap_words += [(2 << 16) | OP_CAPABILITY, CAP_SHADER_NON_UNIFORM]
    if not has_cap_si:
        cap_words += [(2 << 16) | OP_CAPABILITY, CAP_SAMPLED_IMAGE_NON_UNIFORM_INDEXING]
    ext_words = []
    if not has_ext:
        b = b"SPV_EXT_descriptor_indexing\x00"
        b += b"\x00" * ((4 - len(b) % 4) % 4)
        ext_words = [((1 + len(b) // 4) << 16) | OP_EXT] + [
            int.from_bytes(b[k : k + 4], "little") for k in range(0, len(b), 4)
        ]

    ext_insert = first_ext_pos if first_ext_pos is not None else first_dec_pos
    return words[:5] + cap_words + words[5:ext_insert] + ext_words + words[ext_insert:first_dec_pos] + dec_words + words[first_dec_pos:]
```

Update `main()` in `D:/Games/vcs-agent/tools/hlsl_spirv.py`:

```python
    ap.add_argument("--stage", choices=("vert", "frag", "comp"), required=True)
    # ...
        cmd = [a.glslang, "-D", "-V", "--target-env", a.target_env, "--shift-texture-binding", "16",
               "--shift-sampler-binding", "32", "--shift-ssbo-binding", "40", "--shift-image-binding", "48"]
        cmd += ["-DVCS_SPIRV=1"] + ["-D" + d for d in a.defines]
        cmd += ["-S", a.stage, "-e", "main", "--source-entrypoint", a.entry, "-o", spv, a.source]
    # ...
        with open(spv, "rb") as f:
            words = patch_nonuniform_indexing(patch_dual_source(words_of(f.read())))
```

- [x] **Step 2: Create `D:/Games/vcs-agent/src/render/shaders/gpu_selftest.hlsl`**

```hlsl
struct SelfTestCmd {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int  baseVertex;
    uint startInstance;
};

struct SelfTestMeta {
    float4 tint;
    uint texIndex;
    uint pad0;
    uint pad1;
    uint pad2;
};

cbuffer SelfTestParams : register(b0, space0) {
    uint4 pMetaCount; // x = texIndex, y = tintR_bits, z = tintG_bits, w = tintB_bits
};

RWStructuredBuffer<SelfTestCmd> gOutArgs : register(u0, space0);
RWStructuredBuffer<uint> gOutCount : register(u1, space0);
RWStructuredBuffer<uint> gOutChunkIds : register(u2, space0);
RWStructuredBuffer<SelfTestMeta> gOutMeta : register(u3, space0);

[numthreads(1, 1, 1)]
void cs_selftest(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x != 0u)
        return;
    SelfTestCmd cmd;
    cmd.indexCount = 6u;
    cmd.instanceCount = 1u;
    cmd.firstIndex = 0u;
    cmd.baseVertex = 0;
    cmd.startInstance = 0u;
    gOutArgs[0] = cmd;
    gOutCount[0] = 1u;
    gOutChunkIds[0] = 0u;
    SelfTestMeta m;
    m.tint = float4(asfloat(pMetaCount.y), asfloat(pMetaCount.z), asfloat(pMetaCount.w), 1.0f);
    m.texIndex = pMetaCount.x;
    m.pad0 = m.pad1 = m.pad2 = 0u;
    gOutMeta[0] = m;
}

StructuredBuffer<SelfTestMeta> gInMeta : register(t8, space0);
Texture2D<float4> gBindless[4096] : register(t0, space1);
SamplerState gBindlessSamplers[16] : register(s0, space1);

#ifdef VCS_SPIRV
#define NURI(x) (x)
#else
#define NURI(x) NonUniformResourceIndex(x)
#endif

struct VSIn {
    float2 pos : POSITION;
    float2 uv  : TEXCOORD0;
    uint chunkId : CHUNK_ID;
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    nointerpolation uint chunkId : CHUNK_ID;
};

VSOut vs_selftest(VSIn v) {
    VSOut o;
    o.pos = float4(v.pos, 0.5f, 1.0f);
    o.uv = v.uv;
    o.chunkId = v.chunkId;
    return o;
}

float4 ps_selftest(VSOut i) : SV_Target0 {
    SelfTestMeta m = gInMeta[i.chunkId];
    float4 tex = gBindless[NURI(m.texIndex)].Sample(gBindlessSamplers[0], i.uv);
    return tex * m.tint;
}
```

- [x] **Step 3: Update `D:/Games/vcs-agent/src/render/CMakeLists.txt`, `gs_shaders.h`, and `gs_shaders.cpp`**

Read lines `1-50` of `D:/Games/vcs-agent/src/render/CMakeLists.txt` first? No, `1-98` was already read! Update `vcs_shader` in `src/render/CMakeLists.txt` cleanly so optional trailing `STAGE <comp|vert|frag>` and `SM <5_0|5_1>` work alongside existing positional define strings (`"SAMPLE_MODE=0"`):

```cmake
function(vcs_shader SOURCE ENTRY NAME)
    cmake_parse_arguments(VCS "" "STAGE;SM" "" ${ARGN})
    if(VCS_STAGE)
        set(stage "${VCS_STAGE}")
    elseif(ENTRY MATCHES "^cs")
        set(stage "comp")
    elseif(ENTRY MATCHES "^vs")
        set(stage "vert")
    else()
        set(stage "frag")
    endif()
    set(sm "5_0")
    if(VCS_SM)
        set(sm "${VCS_SM}")
    endif()
    if(stage STREQUAL "comp")
        set(dx_profile "cs_${sm}")
    elseif(stage STREQUAL "vert")
        set(dx_profile "vs_${sm}")
    else()
        set(dx_profile "ps_${sm}")
    endif()
    set(defines "${VCS_UNPARSED_ARGUMENTS}")
    string(REPLACE ";" "_" suffix "${defines}")
    set(tag "${NAME}")
    if(suffix)
        string(MAKE_C_IDENTIFIER "${NAME}_${suffix}" tag)
    endif()
    set(def_flags "")
    foreach(d ${defines})
        list(APPEND def_flags -D "${d}")
    endforeach()
    set(src "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SOURCE}")
    if(VCS_HAVE_DXBC)
        set(out_h "${VCS_SHADER_OUT}/${tag}.h")
        add_custom_command(OUTPUT "${out_h}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/hlsl_dxbc.py"
                --profile "${dx_profile}" --entry "${ENTRY}" --name "${NAME}" --out "${out_h}" ${def_flags} "${src}"
            DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/tools/hlsl_dxbc.py" VERBATIM)
        list(APPEND VCS_GENERATED_SHADERS "${out_h}")
        set(VCS_GENERATED_SHADERS "${VCS_GENERATED_SHADERS}" PARENT_SCOPE)
    endif()
    if(VCS_HAVE_VULKAN)
        set(spv_h "${VCS_SHADER_OUT}/${tag}_spv.h")
        add_custom_command(OUTPUT "${spv_h}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/hlsl_spirv.py"
                --glslang "${VCS_GLSLANG}" --stage "${stage}" --entry "${ENTRY}" --name "${NAME}_spv" --out "${spv_h}" ${def_flags} "${src}"
            DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/tools/hlsl_spirv.py" VERBATIM)
        list(APPEND VCS_GENERATED_SHADERS "${spv_h}")
        set(VCS_GENERATED_SHADERS "${VCS_GENERATED_SHADERS}" PARENT_SCOPE)
    endif()
endfunction()
```
*(Verify exact output header suffix `_spv.h` and flags from `src/render/CMakeLists.txt` before applying edit.)*

Add to `src/render/CMakeLists.txt`:
```cmake
vcs_shader(gpu_selftest.hlsl cs_selftest kGpuSelfTestCS STAGE comp SM 5_1)
vcs_shader(gpu_selftest.hlsl vs_selftest kGpuSelfTestVS STAGE vert SM 5_1)
vcs_shader(gpu_selftest.hlsl ps_selftest kGpuSelfTestPS STAGE frag SM 5_1)
```

Add `gpuSelfTestCS`, `gpuSelfTestVS`, `gpuSelfTestPS` to `GsShaders` in `src/render/gs_shaders.h` and initialize them in `src/render/gs_shaders.cpp`.

- [x] **Step 4: Build shaders & verify compilation**

Run: `python D:/Games/vcs-agent/tools/build.py --opt lto`
Expected: `gpu_selftest` DXBC & SPIR-V headers compile cleanly with exit code `0`.

---

### Task 2: Extend RHI Core Header & D3D11 Fallback (`src/rhi/rhi.h` + `rhi_d3d11.cpp`) — DONE (`acf03b7` -> `0084f63`, Reviewed & Approved)

**Files:**
- Modify: `D:/Games/vcs-agent/src/rhi/rhi.h:70-235, 315-380`
- Modify: `D:/Games/vcs-agent/src/rhi/d3d11/rhi_d3d11.cpp:592-646, 674-699`

- [x] **Step 1: Extend `src/rhi/rhi.h`**

Replace `enum class BufferUsage : uint8_t { Vertex, Index, Constant };` and extend `BufferDesc`, `TextureUsage`, `VertexAttribute`, `BlendState`, `PipelineDesc`, and `Device`:

```cpp
    enum class BufferUsage : uint8_t
    {
        Vertex = 1u << 0,
        Index = 1u << 1,
        Constant = 1u << 2,
        Storage = 1u << 3,
        Indirect = 1u << 4,
    };
    inline constexpr BufferUsage operator|(BufferUsage a, BufferUsage b)
    {
        return static_cast<BufferUsage>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
    }
    inline constexpr BufferUsage operator&(BufferUsage a, BufferUsage b)
    {
        return static_cast<BufferUsage>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
    }
    inline constexpr bool hasUsage(BufferUsage a, BufferUsage bit)
    {
        return (static_cast<uint8_t>(a) & static_cast<uint8_t>(bit)) != 0u;
    }

    struct BufferDesc
    {
        size_t size = 0;
        BufferUsage usage = BufferUsage::Vertex;
        bool dynamic = true;
        const char *name = nullptr;
        uint32_t elementStride = 0; // non-zero = Structured/RWStructured stride, 0 = ByteAddress
    };
```

In `TextureUsage` (`49-56`), add `UsageStorage = 1u << 4`.
In `VertexAttribute` (`163-169`), add `uint32_t inputSlot = 0; bool instanceRate = false;`.
In `BlendState` (`172-182`), add `bool alphaToCoverage = false;`.
In `PipelineDesc` (`207-218`), add `uint32_t instanceStride = 0; bool bindless = false;`.

Add before `Device`:
```cpp
    struct DeviceCapabilities
    {
        bool compute = false;
        bool indirectCount = false;
        bool bindlessTextures = false;
        uint32_t maxBindlessTextures = 0;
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
```

Add virtual defaults inside `class Device`:
```cpp
        virtual DeviceCapabilities capabilities() const { return {}; }
        virtual std::unique_ptr<ComputePipeline> createComputePipeline(const ComputePipelineDesc &) { return nullptr; }
        virtual void setComputePipeline(ComputePipeline *) {}
        virtual void setComputeConstants(uint32_t, Buffer *) {}
        virtual void setStorageBuffer(uint32_t, Buffer *, bool /*readOnly*/, uint64_t = 0, uint64_t = 0) {}
        virtual void setGraphicsStorageBuffer(uint32_t, Buffer *, uint64_t = 0, uint64_t = 0) {}
        virtual void setStorageTexture(uint32_t, Texture *, uint32_t /*mipLevel*/, bool /*readOnly*/) {}
        virtual void dispatch(uint32_t, uint32_t, uint32_t) {}
        virtual void uavBarrier(Buffer * = nullptr, Texture * = nullptr) {}
        virtual uint32_t registerBindlessTexture(Texture *, Sampler * = nullptr) { return 0u; }
        virtual void unregisterBindlessTexture(uint32_t) {}
        virtual void setVertexBufferSlot(uint32_t /*slot*/, Buffer * /*buf*/, uint32_t /*offset*/, uint32_t /*stride*/) {}
        virtual void drawIndexedIndirectCount(Buffer &, uint64_t, Buffer &, uint64_t, uint32_t, uint32_t) {}
```

- [x] **Step 2: Update `D:/Games/vcs-agent/src/rhi/d3d11/rhi_d3d11.cpp`**

At `createBuffer` (`592-605`), reject `Storage | Indirect` and check `hasUsage(...)`:
```cpp
                if (hasUsage(desc.usage, BufferUsage::Storage) || hasUsage(desc.usage, BufferUsage::Indirect))
                    return nullptr;
                D3D11_BUFFER_DESC bd{};
                bd.ByteWidth = static_cast<UINT>(hasUsage(desc.usage, BufferUsage::Constant) ? (desc.size + 15u) & ~size_t(15) : desc.size);
                bd.Usage = desc.dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
                if (hasUsage(desc.usage, BufferUsage::Vertex))
                    bd.BindFlags |= D3D11_BIND_VERTEX_BUFFER;
                if (hasUsage(desc.usage, BufferUsage::Index))
                    bd.BindFlags |= D3D11_BIND_INDEX_BUFFER;
                if (hasUsage(desc.usage, BufferUsage::Constant))
                    bd.BindFlags |= D3D11_BIND_CONSTANT_BUFFER;
```
At `createPipeline` (`674`), add `bd.AlphaToCoverageEnable = desc.blend.alphaToCoverage ? TRUE : FALSE;`.

- [x] **Step 3: Compile check**

Run: `python D:/Games/vcs-agent/tools/build.py --opt lto`
Expected: Clean compile across all RHI backends.

---

### Task 3: D3D12 Offscreen, Compute/UAV, Bindless Set 1 & `ExecuteIndirect` (`rhi_d3d12.cpp`) — DONE (`362586e` -> `7623d97`, Reviewed & Approved)

**Files:**
- Modify: `D:/Games/vcs-agent/src/rhi/d3d12/rhi_d3d12.cpp`

- [x] **Step 1: Add `DxComputePipeline`, capability flags, `m_offscreen`, and dedicated storage `DxBuffer` + `DxTexture` UAV views**

1. Add class `DxComputePipeline final : public ComputePipeline`:
   ```cpp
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
   ```
2. Extend `DxBuffer`:
   ```cpp
   ComPtr<ID3D12Resource> ownedResource; // dedicated committed resource for Storage/Indirect
   D3D12_GPU_VIRTUAL_ADDRESS ownedVa = 0;
   D3D12_RESOURCE_STATES ownedState = D3D12_RESOURCE_STATE_COMMON;
   D3D12_CPU_DESCRIPTOR_HANDLE srv{}, uav{};
   ```
   Free `ownedResource`, `srv`, `uav` via `core->defer` in `~DxBuffer()`.
   In `createBuffer`: when `hasUsage(desc.usage, BufferUsage::Storage) || hasUsage(desc.usage, BufferUsage::Indirect)` (static default heap), create committed `ID3D12Resource` with `hasUsage(Storage) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE`, upload initial data (`or` zero-fill via `ringAlloc` + `CopyBufferRegion`), and create `D3D12_SHADER_RESOURCE_VIEW_DESC` (raw `ByteAddress` or `Buffer.StructureByteStride = desc.elementStride`) + `D3D12_UNORDERED_ACCESS_VIEW_DESC`.
3. Extend `DxTexture`: store `std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> levelUav;` (created per-mip on demand in `ensureLevelUav(mip)` when `desc().usage & UsageStorage`), adding `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS` in `makeTexture` when `desc.usage & UsageStorage`.
4. Extend `Core`: add bindless slot allocator (`kMaxBindless = 4096` slots stored at `m_views` tail `kViewsPerFrame * kFrames + kPersistTables * kTextureSlots`, slot `0` reserved as `m_nullSrv`, slots `1..4095` managed via `m_bindlessFree` + `core->defer`).

- [x] **Step 2: Create Compute Root Signature, Expanded Graphics Root Signature & `m_indirectSig`**

1. In `createRootSignature`:
   - Keep `params[0..3]` (`b0..b3`), `params[4]` (`t0..t7`, visibility `ALL` so `VS` & `PS` can read), `params[5]` (`s0..s7`, `PIXEL`):
   - Add `params[6]`: SRV table (`t8..t11`, space `0`, visibility `ALL`) for read-only `StructuredBuffer`s (`m_gfxStorage[4]`).
   - Add `params[7]`: SRV table (`t0`, space `1`, count `4096`, visibility `ALL`) -> bound to heap offset `kBindlessSrvBase`.
   - Add `params[8]`: Sampler table (`s0`, space `1`, count `16`, visibility `ALL`) -> bound to heap offset `kBindlessSamplerBase`.
   - Serialize Compute Root Signature `m_computeRoot`: `b0..b3` root CBVs (`0..3`), `t0..t3` SRV table (`4`), `t8..t11` storage SRV table (`5`), `u0..u3` UAV buffer table (`6`), `u8..u11` UAV texture table (`7`), `s0..s3` sampler table (`8`).
   - Build `m_indirectSig` with 1 `D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED`, `ByteStride = 20`.
2. In `D3D12Device::create`:
   - Query `D3D12_FEATURE_DATA_D3D12_OPTIONS` for `m_caps`:
     `m_caps.compute = true; m_caps.indirectCount = true;`
     `m_caps.bindlessTextures = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) && opts.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2;`
     `m_caps.maxBindlessTextures = m_caps.bindlessTextures ? 4096u : 0u;`
   - If `!m_hwnd`, set `m_offscreen = true`, skip `CreateSwapChainForHwnd`, allocate a `std::max(1u, desc.width) x std::max(1u, desc.height)` `RGBA8` `UsageRenderTarget | UsageSampled` `m_offscreenBack`, and make `present()` return early when `m_offscreen`.

- [x] **Step 3: Implement Compute/Indirect/Bindless Command Recording**

Implement:
- `transitionBuffer(DxBuffer&, D3D12_RESOURCE_STATES)` (tracks `ownedState` and queues `D3D12_RESOURCE_BARRIER_TYPE_TRANSITION` into `m_barriers`).
- `setVertexBufferSlot(slot, buf, offset, stride)` storing `m_extraVb[slot]` (`slot < 2`).
- `variant()`: map `a.inputSlot` & `a.instanceRate` (`PER_INSTANCE_DATA`, step `1`), set `AlphaToCoverageEnable = d.blend.alphaToCoverage`.
- `setComputePipeline`, `setComputeConstants`, `setStorageBuffer`, `setGraphicsStorageBuffer`, `setStorageTexture`, `dispatch` (ends render pass if active via `endPassInternal()`, transitions all bound compute resources to `NON_PIXEL_SHADER_RESOURCE` / `UNORDERED_ACCESS`, allocates view table slice in active `FrameSlot`, sets `SetComputeRootSignature`, root CBVs/tables, `Dispatch(gx, gy, gz)`).
- `uavBarrier(buf, tex)`: appends `D3D12_RESOURCE_BARRIER_TYPE_UAV` (`{bufRes}` or `nullptr` global barrier) into `m_barriers` and flushes.
- `drawIndexedIndirectCount`: runs `prepareDraw(true)`, binds Stream 1 `m_extraVb[1]` (`IASetVertexBuffers(1, 1, &vb1)`), transitions/binds Set 0 `t8..t11` `m_gfxStorage[]` & Set 1 bindless descriptor tables (`m_bindlessSrvGpu`, `m_bindlessSamplerGpu`), transitions `argBuf` and `countBuf` to `D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT`, calls `flushBarriers()`, and executes `m_cmd->ExecuteIndirect(m_indirectSig.Get(), maxDraws, argRes, argOffset, cntRes, countOffset)`.

- [x] **Step 4: Compile check & D3D12 validation test build**

Run: `python D:/Games/vcs-agent/tools/build.py --opt lto`
Expected: `rhi_d3d12.cpp` builds cleanly with exit code `0`.

---

### Task 4: Vulkan 1.4/1.3, Set 1 `UPDATE_AFTER_BIND`, Compute/UAV & `vkCmdDrawIndexedIndirectCount` (`rhi_vulkan.cpp`) — DONE (`9cdcad1` -> `20c717a`, Reviewed & Approved)

**Files:**
- Modify: `D:/Games/vcs-agent/src/rhi/vulkan/rhi_vulkan.cpp`

- [x] **Step 1: Query & Enable Vulkan 1.2 Compute / Indexing / IndirectCount Capabilities (+ Preferential Vulkan 1.4 Negotiation)**

In `createDevice()` (`1594-1665`):
- Read `have12` (`VkPhysicalDeviceVulkan12Features`):
  `m_caps.compute = true;`
  `m_caps.indirectCount = (have12.drawIndirectCount == VK_TRUE);`
  `m_caps.bindlessTextures = (have12.descriptorIndexing && have12.shaderSampledImageArrayNonUniformIndexing && have12.descriptorBindingPartiallyBound && have12.descriptorBindingSampledImageUpdateAfterBind && have12.runtimeDescriptorArray);`
  `m_caps.maxBindlessTextures = m_caps.bindlessTextures ? 4096u : 0u;`
- Copy those enabled flags onto `f12`.

- [x] **Step 2: Pipeline Layouts (`Set 0` Push Descriptors <= 24, `Set 1` Bindless `UPDATE_AFTER_BIND`, Compute Layout)**

In `createLayout()`:
- **Graphics `m_setLayout`** (`PUSH_DESCRIPTOR`):
  - `0..3`: `UNIFORM_BUFFER` (`VERTEX | FRAGMENT`)
  - `16..23`: `SAMPLED_IMAGE` (`FRAGMENT | VERTEX`)
  - `32..39`: `SAMPLER` (`FRAGMENT`)
  - `48..51`: `STORAGE_BUFFER` (`VERTEX | FRAGMENT`, read-only `t8..t11`)
- **Compute `m_computeSetLayout`** (`PUSH_DESCRIPTOR`, `24` descriptors):
  - `0..3`: `UNIFORM_BUFFER` (`COMPUTE`)
  - `16..19`: `SAMPLED_IMAGE` (`COMPUTE`)
  - `32..35`: `SAMPLER` (`COMPUTE`)
  - `40..43`: `STORAGE_BUFFER` (`COMPUTE`, `u0..u3`)
  - `48..51`: `STORAGE_BUFFER` (`COMPUTE`, `t8..t11`)
  - `56..59`: `STORAGE_IMAGE` (`COMPUTE`, `u8..u11`)
- **Bindless `m_bindlessLayout` + `m_bindlessPool` + `m_bindlessSet`** (`UPDATE_AFTER_BIND` when `m_caps.bindlessTextures`):
  - Binding `16`: `SAMPLED_IMAGE`, `descriptorCount = 4096`, stages `VERTEX | FRAGMENT`, flags `PARTIALLY_BOUND | UPDATE_AFTER_BIND`.
  - Binding `32`: `SAMPLER`, `descriptorCount = 16`, stages `VERTEX | FRAGMENT`, flags `PARTIALLY_BOUND | UPDATE_AFTER_BIND`.
- Graphics `m_pipelineLayout`: `[m_setLayout, m_bindlessLayout]` (when bindless active, else `[m_setLayout]`).
- Compute `m_computePipelineLayout`: `[m_computeSetLayout]`.

- [x] **Step 3: Implement `VkBuf` Storage/Indirect, Per-Mip `VkImageView`, `VkComputePipe`, Barriers, Bindless Registry & `vkCmdDrawIndexedIndirectCount`**

1. Add `VkComputePipe` holding `VkPipeline pipeline`.
2. In `VkBuf::createBuffer` (`908-941`): replace `desc.usage ==` checks with `hasUsage(...)`, adding `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` / `VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT`.
3. In `VkTexture` / `makeImage` (`664-717`): if `desc.usage & UsageStorage`, add `VK_IMAGE_USAGE_STORAGE_BIT` and create `mipViews` (`levelCount = 1`) for per-mip compute UAVs, properly cleaned up in `~VkTexture()`.
4. In `variant()` (`2596-2636`): emit Stream 1 `VkVertexInputBindingDescription` (`VK_VERTEX_INPUT_RATE_INSTANCE`, `d.instanceStride`) when any `VertexAttribute` uses `inputSlot == 1`, and set `ms.alphaToCoverageEnable = d.blend.alphaToCoverage ? VK_TRUE : VK_FALSE;`.
5. Implement `registerBindlessTexture` (writes `VkWriteDescriptorSet` onto `m_bindlessSet` binding `16` slot `id` + default sampler slot `32` index `0`), `unregisterBindlessTexture` (`kFrames`-deferred free-list return), `setComputePipeline`, `setComputeConstants`, `setStorageBuffer`, `setStorageTexture`, `dispatch` (`outsideRendering()`, `vkCmdBindPipeline(COMPUTE)`, `vkCmdPushDescriptorSetKHR(COMPUTE, ...)`, `vkCmdDispatch`), `uavBarrier` (`outsideRendering()`, `vkCmdPipelineBarrier2` with `COMPUTE_SHADER_BIT | DRAW_INDIRECT_BIT | ALL_GRAPHICS_BIT`), `setVertexBufferSlot`, and `drawIndexedIndirectCount` (binds Stream 1 VB + `m_bindlessSet` + Set 0 push descriptors `48..51` + `vkCmdDrawIndexedIndirectCount`).

- [x] **Step 4: Build & verify Vulkan compilation**

Run: `python D:/Games/vcs-agent/tools/build.py --opt lto`
Expected: `rhi_vulkan.cpp` builds clean with zero errors.

---

### Task 5: End-to-End GPU Compute -> Indirect Self-Test (`src/debug/selftest.cpp`) — DONE (`2725698` -> `80746b4`, Revisado e Aprovado)

**Files:**
- Modify: `D:/Games/vcs-agent/src/debug/selftest.cpp:1-20, 245-403` (e endurecido em `bf472ca` junto de `src/render/shaders/gpu_selftest.hlsl`, `src/rhi/d3d12/rhi_d3d12.cpp` e `src/rhi/vulkan/rhi_vulkan.cpp`; correções finais de concorrência/unbind em `80746b4`)

- [x] **Step 1: Add `checkGpuComputeIndirect()` inside `vcs::runSelfTest` (`src/debug/selftest.cpp`)**

Include `"rhi/rhi.h"` and `"render/gs_shaders.h"`, then implement `checkGpuComputeIndirect()` called before the summary line in `runSelfTest()`:

```cpp
        int checkGpuComputeIndirect()
        {
            int fails = 0;
            const bool rhiDebug = std::getenv("PS2X_RHI_DEBUG") && *std::getenv("PS2X_RHI_DEBUG") != '0';
            for (rhi::Backend bk : {rhi::Backend::D3D12, rhi::Backend::Vulkan})
            {
                if (!rhi::backendBuilt(bk))
                    continue;
                std::string err;
                rhi::DeviceDesc dd{};
                dd.backend = bk;
                dd.nativeWindow = nullptr; // headless offscreen
                dd.width = 64;
                dd.height = 64;
                dd.debug = rhiDebug;
                auto dev = rhi::createDevice(dd, err);
                if (!dev)
                {
                    if (bk == rhi::Backend::Vulkan)
                        continue; // optional if no Vulkan ICD installed
                    std::fprintf(stderr, "[selftest] FAIL rhi(%s): %s\n", rhi::backendName(bk), err.c_str());
                    ++fails;
                    continue;
                }
                const auto caps = dev->capabilities();
                if (!caps.compute || !caps.indirectCount || !caps.bindlessTextures)
                {
                    std::fprintf(stderr, "[selftest] FAIL rhi(%s) caps: c=%d ic=%d b=%d\n", rhi::backendName(bk),
                                 int(caps.compute), int(caps.indirectCount), int(caps.bindlessTextures));
                    ++fails;
                    continue;
                }
                const auto &sh = render::gsShaders(bk);
                auto cs = dev->createComputePipeline({sh.gpuSelfTestCS, "gpu selftest cs"});
                struct V { float x, y, u, v; };
                const V quad[4] = {{-1, -1, 0, 1}, {1, -1, 1, 1}, {1, 1, 1, 0}, {-1, 1, 0, 0}};
                const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
                auto vb = dev->createBuffer({sizeof(quad), rhi::BufferUsage::Vertex, false, "st vb"}, quad);
                auto ib = dev->createBuffer({sizeof(idx), rhi::BufferUsage::Index, false, "st ib"}, idx);
                auto args = dev->createBuffer({20, rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st args", 20});
                auto cnt = dev->createBuffer({4, rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st cnt", 4});
                auto ids = dev->createBuffer({4, rhi::BufferUsage::Storage | rhi::BufferUsage::Vertex, false, "st ids", 4});
                auto meta = dev->createBuffer({32, rhi::BufferUsage::Storage, false, "st meta", 32});
                auto cb = dev->createBuffer({16, rhi::BufferUsage::Constant, true, "st cb"});
                const uint32_t texel[4] = {0xFF4080FFu, 0xFF4080FFu, 0xFF4080FFu, 0xFF4080FFu}; // RGBA8 (255,128,64,255)
                auto tex = dev->createTexture({2, 2, rhi::Format::RGBA8, rhi::UsageSampled, "st tex"}, texel, 8);
                auto samp = dev->createSampler({});
                auto rt = dev->createTexture({64, 64, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "st rt"});
                const uint32_t slot = dev->registerBindlessTexture(tex.get(), samp.get());
                auto toBits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
                const uint32_t params[4] = {slot, toBits(0.5f), toBits(1.0f), toBits(1.0f)};
                dev->updateBuffer(*cb, params, sizeof(params));

                rhi::PipelineDesc pd{};
                pd.vertex = sh.gpuSelfTestVS;
                pd.pixel = sh.gpuSelfTestPS;
                pd.stride = sizeof(V);
                pd.instanceStride = 4;
                pd.bindless = true;
                pd.attributes = {
                    {"POSITION", 0, rhi::VertexFormat::Float2, 0, 0, false},
                    {"TEXCOORD", 0, rhi::VertexFormat::Float2, 8, 0, false},
                    {"CHUNK_ID", 0, rhi::VertexFormat::UInt1, 0, 1, true},
                };
                pd.name = "gpu selftest gfx";
                auto gp = dev->createPipeline(pd);
                bool ok = cs && gp && slot > 0u;
                if (ok)
                {
                    dev->setComputePipeline(cs.get());
                    dev->setComputeConstants(0, cb.get());
                    dev->setStorageBuffer(0, args.get(), false);
                    dev->setStorageBuffer(1, cnt.get(), false);
                    dev->setStorageBuffer(2, ids.get(), false);
                    dev->setStorageBuffer(3, meta.get(), false);
                    dev->dispatch(1, 1, 1);
                    dev->uavBarrier();

                    rhi::PassDesc pass{};
                    pass.color = rt.get();
                    pass.clearColor = true;
                    pass.name = "gpu selftest pass";
                    dev->beginPass(pass);
                    dev->setPipeline(*gp);
                    dev->setVertexBufferSlot(0, vb.get(), 0, sizeof(V));
                    dev->setVertexBufferSlot(1, ids.get(), 0, 4);
                    dev->setIndexBuffer(*ib, false);
                    dev->setGraphicsStorageBuffer(0, meta.get());
                    dev->drawIndexedIndirectCount(*args, 0, *cnt, 0, 1, 20);
                    dev->endPass();

                    std::vector<uint8_t> px(64u * 64u * 4u, 0);
                    ok = dev->readTexture(*rt, 0, 0, 64, 64, px.data(), 64u * 4u);
                    const size_t off = (32u * 64u + 32u) * 4u;
                    ok = ok && std::abs(int(px[off + 0]) - 128) <= 2 && std::abs(int(px[off + 1]) - 128) <= 2 &&
                         std::abs(int(px[off + 2]) - 64) <= 2 && px[off + 3] >= 253;
                    std::fprintf(stderr, "[selftest] %s gpu compute->indirect (%s): rgba=(%u,%u,%u,%u) slot=%u\n",
                                 ok ? "ok  " : "FAIL", rhi::backendName(bk), px[off + 0], px[off + 1], px[off + 2], px[off + 3], slot);
                }
                dev->unregisterBindlessTexture(slot);
                fails += ok ? 0 : 1;
            }
            return fails;
        }
```

- [x] **Step 2: Run full compilation + `VCS_SELFTEST=1` + `PS2X_RHI_DEBUG=1` + `cutscene_check.py`**

Verificado em `80746b4`:
1. `python D:/Games/vcs-agent/tools/build.py --opt lto` -> exit `0` (`vcs.exe` ThinLTO).
2. `VCS_SELFTEST=1` + `PS2X_RHI_DEBUG=1` (`D:/Games/vcs-agent-build/run/selftest_verified.err.log`):
   - `[selftest] ok   gpu compute->indirect (D3D12): rgba=(128,128,64,255) slot=1` (0 erros/avisos da camada de debug D3D12)
   - `[rhi] Vulkan 1.4 on AMD Radeon RX 7700 XT (AMD proprietary driver 26.10.1 (LLPC))`
   - `[selftest] ok   gpu compute->indirect (Vulkan): rgba=(128,128,64,255) slot=1` (`[rhi] Vulkan validation layer not installed (vulkan-validationlayers)`)
   - `[selftest] 0 failure(s)`
3. `python D:/Games/vcs-agent/tools/cutscene_check.py D:/Games/vcs-agent-build/run/cutscene_review_m1_final` -> `PASS: the sky band from black to 151, its largest step between frames 18 (at most 45)`.

- [x] **Step 3: Commit Milestone 1 cleanly on `exp/native-cxx`**

Commits de código do Milestone 1 em `exp/native-cxx`: `6c96b9e`, `c56867c` (Task 1), `acf03b7`, `0084f63` (Task 2), `362586e`, `7623d97` (Task 3), `9cdcad1`, `2528d86`, `20c717a` (Task 4), `2725698` (Task 5), `bf472ca`, `80746b4` (correções da revisão cumulativa final).
