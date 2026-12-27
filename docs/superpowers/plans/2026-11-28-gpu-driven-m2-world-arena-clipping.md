# GPU-Driven Milestone 2 (WorldArena + GPU Clipping / GON_C3 Fix) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver Milestone 2 of [2026-11-28-gpu-driven-occlusion-design.md](file:///D:/Games/vcs-agent/docs/superpowers/specs/2026-11-28-gpu-driven-occlusion-design.md): (1) extend RHI with `updateBufferRegion`, `copyBuffer`, `drawIndexedInstanced`, and Set 1 `setBindlessSampler`; (2) fix hardware GPU clipping in `gs_draw.hlsl` so `GON_C3` poolside & clipped geometry render identically to `vcs_vu_clipper.cpp` and enable `PS2X_HLE_CLIPPED` by default; (3) move resident `VcsWorld` meshes into a persistent coalescing-free-list `WorldArena` (`m_worldVb`, `m_worldIb`, `m_chunkMeta`, `m_chunkConstBuf`) with Set 1 bindless texture & sampler table; (4) verify full M2 exit gate across D3D12 and Vulkan.

**Architecture:** `RhiExecutor` (`gs_hw.cpp`) maintains a single growable `WorldArena` vertex megabuffer (`WorldIn` 32B, `Vertex | Storage`) and converted triangle-list `uint32_t` index megabuffer (`Index | Storage`), backed by a host free-list allocator with neighbor coalescing and `kFrames` (3-frame) deferred reclaim on `MeshDelete` eviction. Each resident `VcsWorld` draw reads per-chunk geometry/texture metadata (`GpuChunkMeta` at `t8`) and per-chunk transforms/GS state (`GpuWorldConstants` at `t9`) indexed via Stream 1 `CHUNK_ID` (`firstInstance` = `chunkId`) and Set 1 bindless `gBindlessTextures[4096]` + `gBindlessSamplers[16]`, sharing the exact shader/pipeline layout needed by M3 indirect execution while falling back seamlessly on D3D11 or `PS2X_GPU_DRIVEN=0`.

**Tech Stack:** C++20, HLSL SM 5.1 (`fxc` DXBC + `dxc` SPIR-V via `tools/hlsl_spirv.py`), Direct3D 12, Vulkan 1.4/1.3, D3D11 fallback, Python verification harnesses (`tools/missions.py`, `tools/scenes.py`, `tools/cutscene_check.py`).

**Branch & Build:** Work on `exp/native-cxx` in `D:/Games/vcs-agent`. Build via `python D:/Games/vcs-agent/tools/build.py --opt lto` (outputs `D:/Games/vcs-agent-build/vcs.exe`). Note Windows PowerShell 5.1 is used for commands (use `;` instead of `&&`, checking `$LASTEXITCODE`).

---

## Register & Binding Layout Contract (M1 + M2)

All HLSL shaders (`gs_draw.hlsl` & `gpu_selftest.hlsl`) and C++ RHI backends (`rhi_d3d12.cpp`, `rhi_vulkan.cpp`) must match these exact bindings:

| HLSL Register | Space | SPIR-V `(set, binding)` | Resource | Usage |
|---|---|---|---|---|
| `b0` | `space0` | `(0, 0)` | `cbuffer Draw` | Per-pass globals (`targetRtFix`, `rtOrigin`, `fogColor`, etc.) |
| `b1` | `space0` | `(0, 1)` | `cbuffer Native` | Legacy non-arena `vs_world`/`vs_lit` constants |
| `b2` | `space0` | `(0, 2)` | `cbuffer NativeInstances` | `vs_lit_inst` instance matrices |
| `t0` | `space0` | `(0, 8)` | `Texture2D<float4>` | Legacy single texture |
| `s0` | `space0` | `(0, 16)` | `SamplerState` | Legacy single sampler |
| `t8` | `space0` | `(0, 48)` | `StructuredBuffer<GpuChunkMeta>` | `setGraphicsStorageBuffer(0, ...)` (VS + PS visible) |
| `t9` | `space0` | `(0, 49)` | `StructuredBuffer<GpuWorldConstants>` | `setGraphicsStorageBuffer(1, ...)` (VS + PS visible) |
| `t0[4096]` | `space1` | `(1, 16)` | `Texture2D<float4> gBindlessTextures[]` | Set 1 bindless textures (`slot 0` = dummy/null) |
| `s0[16]` | `space1` | `(1, 32)` | `SamplerState gBindlessSamplers[16]` | Set 1 bindless samplers (`setBindlessSampler`) |

**Bindless Sampler Slot Convention (`RhiExecutor`):**
- Slot `0`: `Point (Clamp, Clamp)` (also Gather `[0][0]`)
- Slot `1`: `Linear (Clamp, Clamp)`
- Slot `2`: `Linear (Repeat, Repeat)` (`m_linearRepeat`, stochastic without mips)
- Slots `3..5`: `Gather Point` (`[0][1]` Clamp/Repeat, `[1][0]` Repeat/Clamp, `[1][1]` Repeat/Repeat)
- Slots `6..9`: `Aniso (or Linear fallback)` (`[0][0]`, `[0][1]`, `[1][0]`, `[1][1]`)

**Pipeline Graphics State Verification:** Verify in both D3D12 `createRootSignature()` and Vulkan `createLayout()` that `t8..t11` (`kGfxStorageBase` / `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`) and Set 1 `s0[16]` (`kSamplerBinding`) include BOTH vertex AND pixel/fragment shader stage visibility (`D3D12_SHADER_VISIBILITY_ALL`, `VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT`).

---

### Task 1: RHI `updateBufferRegion`, `copyBuffer`, `drawIndexedInstanced`, and `setBindlessSampler`

**Files:**
- Modify: `D:/Games/vcs-agent/src/rhi/rhi.h`
- Modify: `D:/Games/vcs-agent/src/rhi/d3d12/rhi_d3d12.cpp`
- Modify: `D:/Games/vcs-agent/src/rhi/vulkan/rhi_vulkan.cpp`
- Modify: `D:/Games/vcs-agent/src/rhi/d3d11/rhi_d3d11.cpp`
- Modify: `D:/Games/vcs-agent/src/rhi/null/rhi_null.cpp`
- Modify: `D:/Games/vcs-agent/src/debug/selftest.cpp`

- [x] **Step 1: Inspect exact RHI target ranges before editing**

Read `D:/Games/vcs-agent/src/rhi/d3d12/rhi_d3d12.cpp` around `DxBuffer` (`220-320`, `1350-1435`, `2220-2310`, `2840-2940`), `D:/Games/vcs-agent/src/rhi/vulkan/rhi_vulkan.cpp` around `copyToBuffer` / `createLayout` / `drawIndexed` (`980-1055`, `1550-1650`, `2360-2440`, `2940-3030`), `D:/Games/vcs-agent/src/rhi/d3d11/rhi_d3d11.cpp` (`920-970`), and `D:/Games/vcs-agent/src/debug/selftest.cpp` (`360-420`) to verify exact surrounding lines, state tracking members, and shader visibility flags.

- [x] **Step 2: Extend `rhi::Device` interface in `src/rhi/rhi.h`**

Add to `rhi::Device` right after `updateBuffer` (`src/rhi/rhi.h:389`) and `drawIndexed` (`src/rhi/rhi.h:423`) and `unregisterBindlessTexture` (`src/rhi/rhi.h:503`):

```cpp
        // Sub-range upload into a static/storage buffer (`!desc().dynamic`); preserves bytes outside [offset, offset + size).
        virtual void updateBufferRegion(Buffer &buffer, size_t offset, const void *data, size_t size) = 0;
        // GPU-to-GPU copy between static/storage buffers; ends any active render pass.
        virtual void copyBuffer(Buffer &dst, size_t dstOffset, Buffer &src, size_t srcOffset, size_t size) = 0;
```

```cpp
        virtual void drawIndexedInstanced(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t baseVertex,
                                          uint32_t firstInstance) = 0;
```

```cpp
        // Updates Set 1 `gBindlessSamplers[slot]` (`slot < 16`) on bindless-capable devices. nullptr resets to default.
        virtual void setBindlessSampler(uint32_t slot, Sampler *sampler)
        {
            (void)slot;
            (void)sampler;
        }
```

- [x] **Step 3: Implement D3D12 methods and verify root signature stage visibility (`src/rhi/d3d12/rhi_d3d12.cpp`)**

Key invariants in `rhi_d3d12.cpp`:
1. Check `createRootSignature`: confirm `t8..t11` (`DESCRIPTOR_RANGE_TYPE_SRV`, register 8, space 0) and Set 1 (`t0[4096], s0[16]`, space 1) use `D3D12_SHADER_VISIBILITY_ALL` (so both VS and PS can read `GpuChunkMeta`/`GpuWorldConstants` and `gBindlessTextures`/`gBindlessSamplers`).
2. Add resource state tracking cleanly for `ownedResource` buffers (or transition from `b.restingState` -> `D3D12_RESOURCE_STATE_COPY_DEST` / `COPY_SOURCE` -> `b.restingState` where `b.restingState` is `D3D12_RESOURCE_STATE_COMMON` or `GENERIC_READ` as used by `DxBuffer`). Note: in D3D12, `m_cmd` `CopyBufferRegion` requires ending an active pass? Actually `CopyBufferRegion` must be recorded OUTSIDE any active render pass (`endPassInternal()`), and any active upload buffer larger than `kRing` / slice limit (or e.g. `> 2 MiB`) allocates a committed `D3D12_HEAP_TYPE_UPLOAD` buffer recycled via `m_core->defer(...)` so multi-megabyte `WorldArena` initial/resize uploads never blow up the ring!
3. Implement `updateBufferRegion(Buffer &buffer, size_t offset, const void *data, size_t size)`:
   - Return early if `!data || !size || offset >= buffer.desc().size`. Clamp `size = std::min(size, buffer.desc().size - offset)`.
   - Reject `buffer.desc().dynamic` with an explicit log `[rhi] D3D12 updateBufferRegion requires non-dynamic buffer`.
   - Call `endPassInternal()`. Wait until upload slice or temporary committed upload buffer is populated (`memcpy`).
   - Transition `b.res` from `b.state` to `D3D12_RESOURCE_STATE_COPY_DEST` (if `b.state != D3D12_RESOURCE_STATE_COPY_DEST` and `b.state != D3D12_RESOURCE_STATE_COMMON` -> note D3D12 implicit promotion promotes `COMMON -> COPY_DEST` on first copy, OR track `b.state` explicitly on `ownedResource` so repeated copies in one command list never miss a barrier!). Specifically: track `D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;` on `DxBuffer` (when `b.ownedResource` is non-null; `BufferPages` stay `GENERIC_READ` in D3D12, wait — suballocated pages inside upload/default heap cannot change state partially if created `GENERIC_READ`! Note `BufferUsage::Storage` / `Indirect` use `ownedResource`; if `updateBufferRegion` / `copyBuffer` is called on `ownedResource == nullptr`, `BufferPages` live in `DEFAULT` heap initialized as `COMMON`/`COPY_DEST`! Making `Storage | Vertex | Index` buffers always use `ownedResource` when `hasUsage(usage, BufferUsage::Storage)` is ALREADY true in `makeStatic`!). Track `b.state` explicitly for `ownedResource` buffers: transition `b.state -> COPY_DEST`, `CopyBufferRegion`, transition `COPY_DEST -> D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE | VERTEX_AND_CONSTANT_BUFFER | INDEX_BUFFER` (`GENERIC_READ` or `COMMON`, check what `uavBarrier` and `dispatch` expect for `DxBuffer`: keep consistent with existing `uavBarrier`/`dispatch`/`prepareDraw`!).
4. Implement `copyBuffer(Buffer &dst, size_t dstOffset, Buffer &src, size_t srcOffset, size_t size)`:
   - Validate bounds (`dstOffset + size <= dst.desc().size`, `srcOffset + size <= src.desc().size`, `size > 0`).
   - Handle `dstRes == srcRes` with overlap conservatively (stage via temporary GPU/upload or forbid overlap cleanly since grow copies go to a brand-new destination buffer!).
   - Call `endPassInternal()`, transition `src` -> `COPY_SOURCE` and `dst` -> `COPY_DEST`, flush barriers, `CopyBufferRegion`, transition back to resting read state (`GENERIC_READ` / `COMMON` consistent with `DxBuffer`), flush barriers.
5. Implement `drawIndexedInstanced(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t baseVertex, uint32_t firstInstance)`:
   - `if (!m_recording || !m_inPass || !m_pipeline || !indexCount || !instanceCount) return;`
   - `prepareDraw();`
   - `m_cmd->DrawIndexedInstanced(indexCount, instanceCount, firstIndex, baseVertex, firstInstance);`
6. Implement `setBindlessSampler(uint32_t slot, Sampler *sampler)`:
   - `if (!m_caps.bindlessTextures || !m_samplerHeap || slot >= kBindlessSamplers) return;`
   - Pick `handle = sampler ? static_cast<DxSampler *>(sampler)->handle : static_cast<DxSampler *>(slot == 1u ? m_linearSampler.get() : m_defaultSampler.get())->handle`.
   - Copy descriptor into `m_samplerHeap` at `kBindlessSamplerBase + slot`. Note: only update at init or outside active GPU use (in M2 `RhiExecutor` configures slots `0..9` once in constructor before any frame draws; if called mid-frame, defer or check `m_inPass` cleanly!).

- [x] **Step 4: Implement Vulkan methods and verify descriptor layout visibility (`src/rhi/vulkan/rhi_vulkan.cpp`)**

Key invariants in `rhi_vulkan.cpp`:
1. Verify `createLayout()` (`src/rhi/vulkan/rhi_vulkan.cpp:2360-2410`): ensure graphics `kStorageBinding` (`t8..t11` = bindings 48..51) has `VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT`, and Set 1 `kSamplerBinding` (`binding 32`) has `VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT` (or `ALL`).
2. Add `copyToBufferRegion(VkCommandBuffer cmd, const VkBuf &dst, size_t offset, const void *data, size_t size)` mirroring `copyToBuffer`, splitting transfers across chunks `<= kRingSliceMax` or creating a temporary host-visible `VkBuffer` recycled via `m_core->defer(...)` when `size` exceeds ring capacity.
3. Implement `updateBufferRegion(Buffer &buffer, size_t offset, const void *data, size_t size)`:
   - Check `!b.desc().dynamic`, bounds clamp, `m_recording`, `outsideRendering()`, pre-barrier `kBufferReaders | TRANSFER_BIT` / `SHADER_STORAGE_WRITE_BIT | TRANSFER_WRITE_BIT` -> `TRANSFER_BIT` / `TRANSFER_WRITE_BIT`, `copyToBufferRegion`, post-barrier `TRANSFER_BIT` / `TRANSFER_WRITE_BIT` -> `kBufferReaders` / `kBufferReads`. Call `markBoundDirty(b)`.
4. Implement `copyBuffer(Buffer &dst, size_t dstOffset, Buffer &src, size_t srcOffset, size_t size)`:
   - Validate bounds & `m_recording`, `outsideRendering()`, pre-barrier `kBufferReaders | TRANSFER_BIT` -> `TRANSFER_BIT` / `TRANSFER_READ_BIT | TRANSFER_WRITE_BIT`, `VkBufferCopy{srcOffset, dstOffset, size}; vkCmdCopyBuffer(m_cmd, s.buffer, d.buffer, 1, &region);`, post-barrier `TRANSFER_BIT` / `TRANSFER_WRITE_BIT` -> `kBufferReaders` / `kBufferReads`.
5. Implement `drawIndexedInstanced`:
   - `if (!m_recording || !m_inPass || !m_pipeline || !indexCount || !instanceCount) return;`
   - `prepareDraw();`
   - `vkCmdDrawIndexed(m_cmd, indexCount, instanceCount, firstIndex, baseVertex, firstInstance);`
6. Implement `setBindlessSampler(uint32_t slot, Sampler *sampler)`:
   - Check `m_caps.bindlessTextures && m_bindlessSet && slot < kBindlessSamplers`.
   - `VkSampler samp = sampler ? static_cast<VkSamp *>(sampler)->sampler : (slot == 1u ? static_cast<VkSamp *>(m_linearSampler.get())->sampler : static_cast<VkSamp *>(m_defaultSampler.get())->sampler);`
   - `vkUpdateDescriptorSets` on `kSamplerBinding`, `dstArrayElement = slot`, `VK_DESCRIPTOR_TYPE_SAMPLER`.

- [x] **Step 5: Implement D3D11 and Null stubs (`src/rhi/d3d11/rhi_d3d11.cpp`, `src/rhi/null/rhi_null.cpp`)**

In `rhi_d3d11.cpp`:
- `updateBufferRegion`: if `!b.desc().dynamic && data && size && offset < b.desc().size`, `const size_t n = std::min(size, b.desc().size - offset); D3D11_BOX box{UINT(offset), 0, 0, UINT(offset + n), 1, 1}; m_context->UpdateSubresource(b.buffer.Get(), 0, &box, data, 0, 0);`
- `copyBuffer`: `D3D11_BOX box{UINT(srcOffset), 0, 0, UINT(srcOffset + size), 1, 1}; m_context->CopySubresourceRegion(d.buffer.Get(), 0, UINT(dstOffset), 0, 0, s.buffer.Get(), 0, &box);`
- `drawIndexedInstanced`: `m_context->DrawIndexedInstanced(indexCount, instanceCount, firstIndex, baseVertex, firstInstance);`

In `rhi_null.cpp`: empty no-op overrides for `updateBufferRegion`, `copyBuffer`, `drawIndexedInstanced`.

- [x] **Step 6: Extend headless GPU selftest (`src/debug/selftest.cpp`) and verify**

In `checkGpuComputeIndirect()` (or a sub-check inside `selftest.cpp`):
1. Create a `Storage | Vertex` buffer `megaBuf` of `512` bytes initialized to zeros; populate `[64..128)` via `updateBufferRegion`, copy into `megaBuf2` at offset `128` via `copyBuffer`, verify downstream `gpu_selftest.hlsl` draw or direct readback produces expected pixels using `setBindlessSampler(2, repeatSampler)` and `drawIndexedInstanced(..., firstInstance = 1)` alongside M1 indirect test!
2. Build and run selftest + debug layer:
   ```powershell
   python D:/Games/vcs-agent/tools/build.py --opt lto
   $env:VCS_SELFTEST='1'; $env:PS2X_RHI_DEBUG='1'; & D:/Games/vcs-agent-build/vcs.exe; $env:VCS_SELFTEST=$null; $env:PS2X_RHI_DEBUG=$null
   ```
   Expected: `[build] ok`, `[selftest] 0 failure(s)`, zero D3D12 debug layer errors/warnings across D3D12 & Vulkan.

- [x] **Step 7: Commit Task 1**
```powershell
git -C D:/Games/vcs-agent add src/rhi/rhi.h src/rhi/d3d12/rhi_d3d12.cpp src/rhi/vulkan/rhi_vulkan.cpp src/rhi/d3d11/rhi_d3d11.cpp src/rhi/null/rhi_null.cpp src/debug/selftest.cpp
git -C D:/Games/vcs-agent commit -m "rhi: add updateBufferRegion, copyBuffer, drawIndexedInstanced, and setBindlessSampler"
```

---

### Task 2: Fix Native GPU Clipping (`GON_C3` Poolside & `MAR_A1`/`MAR_A3`) and Enable `PS2X_HLE_CLIPPED` by Default

**Files:**
- Modify: `D:/Games/vcs-agent/src/render/shaders/gs_draw.hlsl`
- Modify: `D:/Games/vcs-agent/src/game/vcs_hle_world.cpp`
- Modify: `D:/Games/vcs-agent/third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp`
- Modify: `D:/Games/vcs-agent/tools/tour.py`

- [x] **Step 1: Fix `VSOut` interpolation and `nativePosition` homogeneous clip-space transform in `src/render/shaders/gs_draw.hlsl`**

Why `PS2X_HLE_CLIPPED=1` failed on `GON_C3` poolside:
- `nativePosition()` divided `S.xyz / S.w`, applied non-linear `trunc(...)/16`, `floor(...)`, `min(..., 1.0)`, output `o.stq = st / S.w`, and `VSOut` declared `stq`, `col`, `fog`, `depth` as `noperspective`. For triangles crossing the near plane (`S.w <= 0`), behind-camera vertices inverted `q = 1 / S.w < 0` and negative depth; clipping/interpolating `noperspective stq` caused `stq.z` to cross `<= 0` and non-linear `trunc`/`min` broke homogeneous clip-space linearity.
- Meanwhile, `vs_main` outputs `o.pos.w = 1.0` for all 3 vertices, where standard perspective-correct interpolation (`linear`) is mathematically identical to `noperspective`.

Replace `VSOut` (`gs_draw.hlsl:46-58`) and `nativePosition` (`gs_draw.hlsl:90-107`):

```hlsl
struct VSOut
{
    float4 pos : SV_Position;
    float3 stq : TEXCOORD0;
    float4 col : COLOR0;
    nointerpolation float4 colFlat : COLOR1; // the recorder gives flat primitives one colour on every vertex
    float fog : TEXCOORD1;
    float depth : TEXCOORD2;
    float2 clip : SV_ClipDistance0; // native draws: the PS2 clip test's near / far planes
#if VCS_SPIRV
    [[vk::builtin("PointSize")]] float psize : PSIZE; // Vulkan points need one (D3D11's are always 1 pixel)
#endif
};
```

```hlsl
// Homogeneous clip-space position / STQ / clip planes from GS window position S and clip-test position C
// (no pre-clip divide by S.w or non-linear trunc/min so GPU clipping across w <= 0 stays exact).
void nativePosition(float4 S, float4 C, float3 st, inout VSOut o)
{
    const float2 off = rtOrigin.z - nat[31].xy;
    const float2 invTarget = 2.0 / targetRtFix.xy;
    const float cx = (S.x + off.x * S.w) * invTarget.x - S.w;
    const float cy = S.w - (S.y + off.y * S.w) * invTarget.y;
    const float cz = S.z * nat[31].z;
    o.pos = float4(cx, cy, cz, S.w);
    o.depth = S.w > 0.0 ? clamp(cz / S.w, 0.0, 1.0) : 1.0;
    o.clip = float2(C.z + C.w, C.w - C.z); // the PS2 clip test's near / far planes
    o.stq = st; // un-divided; perspective-correct interpolation restores st across clipped near-plane edges
#if VCS_SPIRV
    o.psize = 1.0;
#endif
}
```

Wait — also inspect `GON_C3` visually after this change! Check:
1. Does `nat[31].z` + `S.z` ever go slightly above `S.w` or below `0` with `d.depthClip = false`? With `d.depthClip = false` (depth clamp), hardware still clips `-w <= x <= w`, `-w <= y <= w`, and `o.clip >= 0` (`C.z` in `[-C.w, +C.w]` where near is `w >= 0.3` so `w > 0`), and clamps `z/w` to `[0, 1]`.
2. Check if any `GON_C3` poolside packet has `C.z` / `C.w` signs or guard band planes that differ from `C.z + C.w, C.w - C.z`: if testing mission 94 reveals `o.clip` is excluding or mis-clipping any triangle (`C.w < 0` or `C` matrix differences), log a sample `C` and `S` from a clipped packet in `GON_C3` and verify against `vcs_vu_clipper.cpp` planes `qwords 59..64`!

- [x] **Step 2: Enable `PS2X_HLE_CLIPPED` by default in `src/game/vcs_hle_world.cpp`**

At `src/game/vcs_hle_world.cpp:2180-2193`:
Update the toggle so native GPU clipping is ON by default, while `PS2X_HLE_CLIPPER_REF=1` (or `PS2X_HLE_CLIPPED=0`) still routes clipped packets through `vcs_vu_clipper.cpp` as the CPU reference!

```cpp
        static const bool clipperRef = [] {
            const char *r = std::getenv("PS2X_HLE_CLIPPER_REF");
            if (r && r[0] == '1')
                return true;
            const char *c = std::getenv("PS2X_HLE_CLIPPED");
            return c && c[0] == '0';
        }();
        if (clipped && clipperRef)
        {
            ...
```

(Check both `vcs_hle_world.cpp:10` comment and `2181-2187` so comments reflect the fixed default.)

- [x] **Step 3: Fix `[gsdraws]` header parser in `tools/tour.py`**

Read lines `65-80` of `D:/Games/vcs-agent/tools/tour.py`. Update `parse_gsdraws` so `[gsdraws] <frames> frames: <gs> GS-path, <packed> packed (<pverts> v, ...)` parses without crashing on `'packed'`, while keeping `out["frames"]`, `out["draws"]`, `out["vertices"]`, and adding `out["packed_draws"]` / `out["packed_vertices"]` cleanly via `re.search`:

```python
import re

def parse_gsdraws(reply):
    """The rig's `gsdraws` answer -> {"frames", "draws", "vertices", "packed_draws", "packed_vertices", "kinds"}."""
    out = {"frames": 0, "draws": 0.0, "vertices": 0.0, "packed_draws": 0.0, "packed_vertices": 0.0, "kinds": []}
    for line in reply.split(" ;; "):
        m = re.match(r"^\s*(\d+)\s+frames:\s+([\d.]+)\s+GS-path,\s+([\d.]+)\s+packed\s+\(([\d.]+)\s+v", line)
        if m:
            out["frames"] = int(m.group(1))
            out["draws"] = float(m.group(2))
            out["packed_draws"] = float(m.group(3))
            out["packed_vertices"] = float(m.group(4))
            out["vertices"] = float(m.group(4))
            continue
        w = line.split()
        if len(w) >= 6 and w[1] == "frames:":
            out["frames"], out["draws"], out["vertices"] = int(w[0]), float(w[2]), float(w[5])
        elif len(w) >= 5 and w[1] == "draws" and w[3] == "verts":
            out["kinds"].append([float(w[0]), float(w[2]), " ".join(w[4:])])
    return out
```

- [x] **Step 4: Build and verify `GON_C3`, `MAR_A1`, `MAR_A3`, missions `45,46,50,55,94`, and `scenes.py compare`**

```powershell
python D:/Games/vcs-agent/tools/build.py --opt lto
python D:/Games/vcs-agent/tools/missions.py D:/Games/vcs-agent-build/run/m2_t2_missions --only 45,46,50,55,94 --seconds 30
$env:PS2X_HLE_CLIPPER_REF='1'; python D:/Games/vcs-agent/tools/scenes.py capture D:/Games/vcs-agent-build/run/m2_t2_ref --hidden; $env:PS2X_HLE_CLIPPER_REF=$null
python D:/Games/vcs-agent/tools/scenes.py capture D:/Games/vcs-agent-build/run/m2_t2_new --hidden
python D:/Games/vcs-agent/tools/scenes.py compare D:/Games/vcs-agent-build/run/m2_t2_ref D:/Games/vcs-agent-build/run/m2_t2_new
```
Also inspect `D:/Games/vcs-agent-build/run/m2_t2_missions/094_GON_C3/005.png..025.png` via `read_file` to visually confirm the poolside ground in `GON_C3` renders with full textured tile geometry! Check `packed_draws` drop compared to `PS2X_HLE_CLIPPER_REF=1`.

- [x] **Step 5: Commit Task 2**
```powershell
git -C D:/Games/vcs-agent add src/render/shaders/gs_draw.hlsl src/game/vcs_hle_world.cpp tools/tour.py
git -C D:/Games/vcs-agent commit -m "world: fix GPU native clipping (GON_C3) and enable PS2X_HLE_CLIPPED by default"
```

---

### Task 3: GPU-Resident `WorldArena`, Coalescing Free-List & Bindless Texture Registry

**Files:**
- Create: `D:/Games/vcs-agent/src/render/world_gpu_types.h`
- Modify: `D:/Games/vcs-agent/third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp`
- Modify: `D:/Games/vcs-agent/src/debug/selftest.cpp` (free-list coalescing + deferred reclaim unit test)

- [x] **Step 1: Create shared GPU struct & arena allocator header `src/render/world_gpu_types.h`**

Define exact 16B-aligned structs shared cleanly between `gs_hw.cpp` and `selftest.cpp` (and mirrored identically in `gs_draw.hlsl`), plus a header-only `ArenaFreeList` allocator with first-fit allocation, sorted neighbor block coalescing, and `kFrames` deferred reclaim:

```cpp
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace render
{
    struct GpuChunkMeta
    {
        float boundingSphere[4]; // xyz, radius (model/VU integer-folded space)
        float aabbMin[3];
        uint32_t texSlot;        // Set 1 gBindlessTextures index (0 = null/dummy)
        float aabbMax[3];
        uint32_t samplerSlot;    // Set 1 gBindlessSamplers index (0..15)
        uint32_t firstIndex;     // first uint32_t index in m_worldIb
        uint32_t indexCount;     // triangle list index count
        int32_t baseVertex;      // first WorldIn vertex index in m_worldVb
        uint32_t flags;          // bit 0: hasTex, bit 1: opaque, bit 2: alphaTest
    };
    static_assert(sizeof(GpuChunkMeta) == 64u);

    struct GpuWorldConstants
    {
        float nat[15][4];        // VS window/uv/col/fog/clip matrices (240 B)
        float nat31[4];          // xyoffset.xy, zscale, 0
        int32_t tmeTfxTccFst[4];
        int32_t linearIipFgeAte[4];
        int32_t atstArefAfailRt[4];
        int32_t texSizeWrap[4];
        int32_t region[4];
        int32_t blendCPremul[4];
        float texScaleFilter[4]; // xy: replacement tex scale (tw->actual), z: filterDest.z, w: 0
        float fogColor[4];       // rgb 0..255, a: 0
    };
    static_assert(sizeof(GpuWorldConstants) == 384u && (sizeof(GpuWorldConstants) % 16u) == 0u);

    // Sub-allocator for element ranges (vertices in WorldVb, indices in WorldIb) with
    // sorted neighbor coalescing and frame-deferred reclaim (`kFrames` GPU lifetime guard).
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
            const uint32_t added = newCapacity - m_capacity;
            const uint32_t oldCap = m_capacity;
            m_capacity = newCapacity;
            insertAndCoalesce({oldCap, added});
        }

        uint32_t capacity() const { return m_capacity; }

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
                        m_free.erase(m_free.begin() + static_cast<ptrdiff_t>(i));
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
            if (count == 0u)
                return;
            m_pending.push_back({offset, count, retireSerial});
        }

        void reclaim(uint64_t currentSerial, uint32_t deferFrames = 3u)
        {
            size_t write = 0;
            for (size_t i = 0; i < m_pending.size(); ++i)
            {
                if (currentSerial - m_pending[i].retireSerial >= deferFrames)
                    insertAndCoalesce({m_pending[i].offset, m_pending[i].count});
                else
                    m_pending[write++] = m_pending[i];
            }
            m_pending.resize(write);
        }

        const std::vector<Block> &freeBlocks() const { return m_free; }
        size_t pendingCount() const { return m_pending.size(); }

    private:
        struct PendingFree
        {
            uint32_t offset = 0;
            uint32_t count = 0;
            uint64_t retireSerial = 0;
        };

        void insertAndCoalesce(Block blk)
        {
            auto it = std::lower_bound(m_free.begin(), m_free.end(), blk.offset,
                                       [](const Block &b, uint32_t off) { return b.offset < off; });
            it = m_free.insert(it, blk);
            const size_t idx = static_cast<size_t>(it - m_free.begin());
            if (idx + 1u < m_free.size() && m_free[idx].offset + m_free[idx].count == m_free[idx + 1u].offset)
            {
                m_free[idx].count += m_free[idx + 1u].count;
                m_free.erase(m_free.begin() + static_cast<ptrdiff_t>(idx + 1u));
            }
            if (idx > 0u && m_free[idx - 1u].offset + m_free[idx - 1u].count == m_free[idx].offset)
            {
                m_free[idx - 1u].count += m_free[idx].count;
                m_free.erase(m_free.begin() + static_cast<ptrdiff_t>(idx));
            }
        }

        uint32_t m_capacity = 0;
        std::vector<Block> m_free;
        std::vector<PendingFree> m_pending;
    };
}
```

- [x] **Step 2: Wire `WorldArena` infrastructure, Strip->Index ingest, AABB computation, and Bindless Texture Registry into `gs_hw.cpp`**

Read `D:/Games/vcs-agent/third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp` around:
- Top includes (`1-60`) to include `"render/world_gpu_types.h"`
- `TexEntry` & `MeshEntry` definitions (search `m_meshes` / `m_textures` in `gs_hw.cpp` ~`3640-3710`)
- `tryFirstSeenTransient` / `useMesh` (`6300-6360`) and `CmdType::MeshCreate` / `MeshDelete` / `TexDelete` (`1605-1725`)

Implement cleanly in `gs_hw.cpp`:
1. **`gpuDrivenWorld(const rhi::Device &dev)` helper**:
   `static bool gpuDrivenEnv = !(std::getenv("PS2X_GPU_DRIVEN") && *std::getenv("PS2X_GPU_DRIVEN") == '0');`
   Active when `gpuDrivenEnv && dev.capabilities().bindlessTextures && dev.capabilities().compute && dev.capabilities().indirectCount` (i.e., D3D12 & Vulkan active; D3D11 & Null stay cleanly on the legacy non-arena path).
2. **Mesh ingest & Strip->Triangle-List conversion + AABB**:
   - Extend `MeshCreate` (`struct MeshCreate` in `gs_hw.cpp`) with `uint32_t kind = 0;` (`GSNativeDraw::Kind`) so `RhiExecutor` knows whether a `MeshCreate` is `VcsWorld` (`stride == 32u`).
   - Add `ArenaMesh` entry in `RhiExecutor`:
     ```cpp
     struct ArenaMesh
     {
         uint32_t vbFirstVertex = 0;
         uint32_t vbVertexCount = 0;
         uint32_t ibFirstIndex = 0;
         uint32_t ibIndexCount = 0;
         float aabbMin[3]{};
         float aabbMax[3]{};
         float sphere[4]{};
         int16_t minVertAlpha = -1;
         std::vector<uint32_t> prefixIndexCounts; // indexCount when drawn with n = drawCount <= vbVertexCount (handles sub-strip draws cleanly)
     };
     ```
   - At `CmdType::MeshCreate` (when `gpuDrivenWorld(m_dev)` and `m.kind == GSNativeDraw::VcsWorld`):
     - Reclaim freed blocks where `m_arenaFrame - retired >= 3u`.
     - Convert strip `0..vertCount-1` into `uint32_t` indices: for `t = 0; t + 2 < vertCount; ++t`, read `pos` (first 12 bytes) of vertices `(t, t+1, t+2)`. Skip degenerate strip-join triangles where `memcmp(posA, posB, 12) == 0 || memcmp(posB, posC, 12) == 0 || memcmp(posA, posC, 12) == 0`! Record `prefixIndexCounts[t + 3] = indices.size()` (size `vertCount + 1`, tiny `<= 257 * 4B` per unmerged mesh; if large merged mesh, only `indices.size()` or compute per prefix!). Wait: for merged meshes (`nativeMerge`), `extendNativeGroup` only draws full `count`, whereas `drawCount < vertCount` is tiny `<= 256` vertices — checking `drawCount == vertCount ? ibIndexCount : (drawCount < prefixIndexCounts.size() ? prefixIndexCounts[drawCount] : ibIndexCount)` is O(1) and 100% exact!
     - Emit alternating triangle winding `(t & 1) ? (t+1, t, t+2) : (t, t+1, t+2)`.
     - Compute `aabbMin`, `aabbMax` over `WorldIn::pos`, center `c = 0.5*(min+max)`, and radius `maxDist(v, c)`.
     - Allocate `vbFirstVertex` from `m_vbAlloc` (if full, grow `m_worldVb` x2 with `copyBuffer` + `m_vbAlloc.growCapacity`) and `ibFirstIndex` from `m_ibAlloc` (if full, grow `m_worldIb` x2 with `copyBuffer` + `m_ibAlloc.growCapacity`).
     - Upload vertices via `m_dev.updateBufferRegion(*m_worldVb, size_t(vbFirstVertex) * 32u, m.bytes.data(), size_t(vertCount) * 32u)` and indices via `m_dev.updateBufferRegion(*m_worldIb, size_t(ibFirstIndex) * 4u, indices.data(), indices.size() * 4u)`.
   - On `CmdType::MeshDelete`:
     - If in `m_arenaMeshes`, call `m_vbAlloc.deferFree(...)` & `m_ibAlloc.deferFree(...)` with `m_arenaFrame`, then erase from `m_arenaMeshes` and `m_meshCache`.
   - Also in `HwBackend::useMesh` / `finishNativeGroup` / `tryFirstSeenTransient`: when `m_gpuDrivenWorld` is enabled and `nd.kind == GSNativeDraw::VcsWorld`, do NOT push first-seen static world meshes into transient `f.nativeBytes` (`tryFirstSeenTransient` returns `false` for `VcsWorld`) so 100% of static world geometry lands in `WorldArena` on first frame!
3. **Bindless Set 1 Samplers & Lazy Texture Registry (`TexEntry`)**:
   - In `RhiExecutor` constructor: if `m_dev.capabilities().bindlessTextures`:
     - `m_dev.setBindlessSampler(0, m_point.get());`
     - `m_dev.setBindlessSampler(1, m_linear.get());`
     - `m_dev.setBindlessSampler(2, m_linearRepeat.get());`
     - `m_dev.setBindlessSampler(3, m_gatherSampler[0][1].get());`
     - `m_dev.setBindlessSampler(4, m_gatherSampler[1][0].get());`
     - `m_dev.setBindlessSampler(5, m_gatherSampler[1][1].get());`
     - `m_dev.setBindlessSampler(6..9, m_anisoSampler[u][v] ? m_anisoSampler[u][v].get() : (u||v ? m_linearRepeat.get() : m_linear.get()));` (Wait: `m_anisoSampler[0][1]` / `[1][0]` fallback when `!m_anisotropy` can use dedicated `(Clamp, Repeat)` / `(Repeat, Clamp)` linear samplers or `m_linearSampler`—create 2 small clamp/repeat linear samplers if `!m_anisotropy` or only use slots `6..9` when `hwSampler` is non-null, which matches existing `m_anisoSampler` logic!).
   - Add `uint32_t bindlessSlot = 0;` to `TexEntry` and `TexSlot` (`Cache2Way`).
   - Helper `ensureBindlessSlot(TexEntry &entry)`: if `entry.bindlessSlot == 0 && entry.tex && m_dev.capabilities().bindlessTextures`, call `entry.bindlessSlot = m_dev.registerBindlessTexture(*entry.tex, nullptr);` (skips RT textures automatically since `s.texIsRt` never calls it; if `kMaxBindless` 4096 saturates cleanly returns 0 and that single draw falls back to non-arena path!).
   - In `CmdType::TexDelete`: before `m_textures.erase(k)`, if `it->second.bindlessSlot != 0`, call `m_dev.unregisterBindlessTexture(it->second.bindlessSlot)`. Also unregister all active slots cleanly in `~RhiExecutor()` before `m_textures.clear()`.
4. **Chunk Metadata & Constants Buffers**:
   - Pre-create in `RhiExecutor` (when `gpuDrivenWorld(m_dev)`):
     - `m_worldVb` (`32 MiB`, `BufferUsage::Vertex | BufferUsage::Storage`, `false`, `"world arena vb"`)
     - `m_worldIb` (`16 MiB`, `BufferUsage::Index | BufferUsage::Storage`, `false`, `"world arena ib"`)
     - `m_chunkIdVb` (`4096 * 4 B` initial `[0..4095]`, `BufferUsage::Vertex`, `false`, `"world chunk ids"`)
     - `m_chunkMetaBuf` (`4096 * sizeof(GpuChunkMeta)`, `BufferUsage::Storage`, `false`, `"world chunk meta"`, `elementStride = sizeof(GpuChunkMeta)`)
     - `m_chunkConstBuf` (`4096 * sizeof(GpuWorldConstants)`, `BufferUsage::Storage`, `false`, `"world chunk consts"`, `elementStride = sizeof(GpuWorldConstants)`)
   - Grow helpers (`ensureChunkCapacity(uint32_t neededChunks)`): reallocate x2 cleanly via `copyBuffer` / re-init `m_chunkIdVb` outside active pass!

- [x] **Step 3: Unit test `ArenaFreeList` coalescing and deferred reclaim in `src/debug/selftest.cpp`**

Add a deterministic CPU test in `selftest.cpp`:
1. `ArenaFreeList` init `100`, alloc `[0, 30)`, `[30, 50)`, `[50, 80)`, `[80, 100)`.
2. `deferFree(30, 20, frame=1)` + `deferFree(0, 30, frame=2)`.
3. Verify `reclaim(frame=3)` leaves `[0, 30)` pending (`3 - 2 < 3`) and frees `[30, 50)`.
4. Verify `reclaim(frame=5)` coalesces `[0, 30)` + `[30, 50)` into ONE block `[0, 50)`.
5. Defer-free `[50, 80)` & `[80, 100)` -> `reclaim(frame=10)` coalesces everything back to ONE block `{0, 100}`!
6. Test `growCapacity(200)` merges `[100, 200)` with trailing free block `[0, 100)` into `{0, 200}`!

Build + run `VCS_SELFTEST=1` and verify `0 failure(s)`.

- [x] **Step 4: Commit Task 3**
```powershell
git -C D:/Games/vcs-agent add src/render/world_gpu_types.h third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp src/debug/selftest.cpp
git -C D:/Games/vcs-agent commit -m "gs: add WorldArena megabuffers, coalescing free-list, and bindless texture registry"
```

---

### Task 4: Wire `vs_world_arena` / `ps_world_arena` Shaders and `VcsWorld` Arena Draw Path

**Files:**
- Modify: `D:/Games/vcs-agent/src/render/shaders/gs_draw.hlsl`
- Modify: `D:/Games/vcs-agent/src/render/CMakeLists.txt`
- Modify: `D:/Games/vcs-agent/src/render/gs_shaders.h`
- Modify: `D:/Games/vcs-agent/src/render/gs_shaders.cpp`
- Modify: `D:/Games/vcs-agent/third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp`
- Modify: `D:/Games/vcs-agent/src/debug/selftest.cpp` (headless end-to-end `vs_world_arena` + `ps_world_arena` test on D3D12 & Vulkan!)

- [x] **Step 1: Add `vs_world_arena` and `ps_world_arena` (`#ifdef BINDLESS_WORLD`) in `src/render/shaders/gs_draw.hlsl`**

Inspect lines `180-497` of `src/render/shaders/gs_draw.hlsl`. Guard bindless resources and arena entrypoints cleanly with `#if BINDLESS_WORLD` so existing `vs_main` / `vs_world` / `vs_lit` / `ps_main` shaders remain 100% untouched on D3D11 / `PS2X_GPU_DRIVEN=0`!

Wait: to avoid code duplication (`sampleTex`, `ps_main` shading math), refactor `sampleTex(...)` and `shadePixel(...)` helpers cleanly inside `gs_draw.hlsl`:
- Define a small parameter struct `PsDrawParams`:
  ```hlsl
  struct PsDrawParams
  {
      int4 tmeTfxTccFst;
      int4 linearIipFgeAte;
      int4 atstArefAfailRt;
      int4 texSizeWrap;
      int4 region;
      int4 blendCPremul;
      float2 texScale; // non-RT replacement tex scale or (targetRtFix.z, rtOrigin.w)
      float filterDestZ;
      uint texSlot;
      uint samplerSlot;
  };
  ```
- Under `#if BINDLESS_WORLD`:
  ```hlsl
  struct GpuChunkMeta
  {
      float4 boundingSphere;
      float3 aabbMin;
      uint texSlot;
      float3 aabbMax;
      uint samplerSlot;
      uint firstIndex;
      uint indexCount;
      int baseVertex;
      uint flags;
  };
  struct GpuWorldConstants
  {
      float4 nat[15];
      float4 nat31;
      int4 tmeTfxTccFst;
      int4 linearIipFgeAte;
      int4 atstArefAfailRt;
      int4 texSizeWrap;
      int4 region;
      int4 blendCPremul;
      float4 texScaleFilter;
      float4 fogColor;
  };
  StructuredBuffer<GpuChunkMeta> gChunkMeta : register(t8);
  StructuredBuffer<GpuWorldConstants> gChunkConsts : register(t9);
  Texture2D<float4> gBindlessTextures[] : register(t0, space1);
  SamplerState gBindlessSamplers[16] : register(s0, space1);
  ```
- In `vs_world_arena`:
  ```hlsl
  struct WorldArenaIn
  {
      float3 pos : POSITION;
      float3 uv  : TEXCOORD0;
      uint col   : COLOR0;
      uint chunkId : CHUNK_ID;
  };
  ```
  Extend `VSOut` under `#if BINDLESS_WORLD` with `nointerpolation uint chunkId : TEXCOORD3;`.
  Compute `S`, `C`, `st`, `col`, `fog` from `gChunkConsts[i.chunkId]` (`nat[0..14]`, `nat31`), call shared homogeneous `nativePositionWithOffset(S, C, st, mc.nat31, o)` (parameterized by `nat31`), set `o.chunkId = i.chunkId`.
- In `ps_world_arena(VSOut i)`:
  Populate `PsDrawParams` from `gChunkMeta[i.chunkId]` + `gChunkConsts[i.chunkId]` and call shared `shadePixel(i, p)`, where bindless texel fetches use `gBindlessTextures[NonUniformResourceIndex(p.texSlot)]` and `gBindlessSamplers[NonUniformResourceIndex(p.samplerSlot)]`!
  Notice carefully:
  - In `fetchTexel` / `sampleGather` / `sampleStochastic` / `tex.Sample`: ensure `NonUniformResourceIndex(p.texSlot)` and `NonUniformResourceIndex(p.samplerSlot)` wrap every index into `gBindlessTextures[]` and `gBindlessSamplers[]`.
  - Under `#if BINDLESS_WORLD`, `wrapc` / `fetchTexel` / `sampleBilinear` / `sampleGather` / `sampleStochastic` / `sampleTex` support all non-RT GS modes (`nearest`, `bilinear`, `hw/aniso`, `gather`, `stochastic`, plus `replacement` full-res fetches using `p.texScale` cleanly without branching on RT paths since `s.texIsRt` draws use the standard non-arena path!).

- [x] **Step 2: Compile `vs_world_arena` & `ps_world_arena` in `src/render/CMakeLists.txt`, `gs_shaders.h`, and `gs_shaders.cpp`**

Read `D:/Games/vcs-agent/src/render/CMakeLists.txt`, `gs_shaders.h`, and `gs_shaders.cpp` lines relevant to `worldVS` / `drawPS`:
- Compile:
  - `vs_world_arena` with `-DBINDLESS_WORLD=1` (`vs_5_1` for DXBC + `--stage vert` for SPIR-V!) -> verify `tools/hlsl_spirv.py` supports `-fspv-target-env=vulkan1.3` & SM 5.1! Wait: verify in `tools/hlsl_spirv.py` if `fxc` compiles `vs_5_1` / `ps_5_1` (check if M1 already used `vs_5_1` / `ps_5_1` for `gpu_selftest.hlsl`!).
  - `ps_world_arena` variants: `worldArenaPS[2][2]` (`[dual][shaderDepth]`, with `-DBINDLESS_WORLD=1 -DDUAL_SOURCE=0/1 -DSHADER_DEPTH=0/1 -DSAMPLE_MODE=0`).
- Expose in `GsShaders` (`gs_shaders.h` & `gs_shaders.cpp`):
  - `rhi::ShaderCode worldArenaVS{};`
  - `rhi::ShaderCode worldArenaPS[2][2]{};`
  (Also add `worldArenaVS` / `worldArenaPS` to `src/render/CMakeLists.txt` embed list and load in `gs_shaders.cpp`!)

- [x] **Step 3: Drive live `VcsWorld` frame execution through `WorldArena` + Bindless Set 1 in `gs_hw.cpp`**

In `RhiExecutor::execute(const Frame &f, bool logDraws)`:
1. Track `++m_arenaFrame; m_vbAlloc.reclaim(m_arenaFrame, 3u); m_ibAlloc.reclaim(m_arenaFrame, 3u);`.
2. Process `CmdType::MeshCreate`, `CmdType::MeshDelete`, `CmdType::TexCreate`, `CmdType::TexDelete` BEFORE or during execution, **with a pre-scan pass right at the top of `execute()` (or batch-building `frameChunks`)**:
   WAIT — look closely at the order in `Frame::cmds`!
   In a frame, `CmdType::TexCreate`, `CmdType::MeshCreate`, `CmdType::MeshDelete`, `CmdType::NativeDraw`, `CmdType::Draw`, `CmdType::Clear` arrive in chronological submission order!
   If you handle `MeshCreate`/`TexCreate` synchronously at their command index (with `updateBufferRegion` outside render pass), what about `m_chunkMetaBuf` & `m_chunkConstBuf` (`GpuChunkMeta` + `GpuWorldConstants`)?
   - Option (clean, zero mid-pass flushes!): Collect the `NativeDrawCmd` chunk entries per contiguous draw run OR assign `chunkId` sequentially `0..numChunksThisFrame-1` on the CPU during a quick pre-scan of `f.nativeDraws`:
     - Wait: a `NativeDraw` might reference a `MeshCreate` or `TexCreate` that appears earlier in the SAME frame's `f.cmds`!
     - If we process ALL `TexCreate`, `TexDelete`, `MeshCreate`, `MeshDelete` commands in `f` (or resolve `(arenaMesh, texEntry)` AFTER processing `f.cmds`'s resource creates? Wait: in a single frame, can `TexDelete` free a texture created earlier in the SAME frame? Look at `evictTextures()` (`gs_hw.cpp:7580`): `byAge[i].second + 2u >= m_frameIndex` — NO texture used in the current or last 2 frames is EVER deleted in `f`! Similarly `evictMeshes()` (`gs_hw.cpp:6513`): `if (byAge[i].second == m_frameIndex) continue;` — NO mesh used in the current frame is EVER deleted in `f`!).
     - Therefore, executing resource lifecycle (`TexDelete`, `MeshDelete`, `TexCreate`, `MeshCreate`? Wait: `texDeletes`/`meshDeletes` could in rare cases reuse a key across frames if recreated in the same frame? Even safer: run `TexCreate` -> `MeshCreate`? No! Just upload new `ChunkMeta` + `ChunkConsts` lazily in small batches OR process resource ops on demand outside pass!).
     - Even cleaner: **Two-step execution in `RhiExecutor::execute()`**:
       Wait: notice `f.texDeletes` / `f.meshDeletes` ONLY run when `evictTextures` / `evictMeshes` fired — so in `Frame`, deletes never match creates of the same key unless evicted and re-created in the same frame! If we simply stage `chunkMeta[]` & `chunkConsts[]` dynamically in a contiguous batch whenever a new `arenaDraw` run begins (or upload a batch of `N` pending `ChunkMeta` + `ChunkConsts` via `updateBufferRegion` right BEFORE `bindPass()` opens a render pass — i.e., **flush any pending chunk metadata/constants right before `beginPass`, or pre-upload all chunks whose `meshKey` & `texKey` already exist or after any `TexCreate`/`MeshCreate`!**):
       LOOK HOW SIMPLE & BULLETPROOF THAT IS:
       Maintain `uint32_t m_frameChunkCursor = 0;`:
       - Most frames (camera moving / steady scene) have ZERO or 1-5 `MeshCreate`s and 500-2,000 `NativeDraw`s!
       - Any time `ChunkMeta` & `ChunkConsts` are uploaded in one `updateBufferRegion` before `beginPass` (e.g., we pre-pack ALL `NativeDraw`s at the top of `execute()` after checking `m_meshes`/`m_textures` + `f.textures`/`f.meshes`, uploading `N` `GpuChunkMeta` + `GpuWorldConstants` ONCE at the start of `execute()`, BEFORE opening ANY render pass!):
         Wait: what if `f.texDeletes` deleted an old texture of key K AND `f.textures` re-created K? Processing `f.cmds` normally for `TexDelete`/`MeshDelete`/`TexCreate`/`MeshCreate`, AND packing all `VcsWorld` `NativeDrawCmd` metadata right after resource creation (before the draw loop? Wait: `Clear`/`RtDrop`/`RtUpload` also need to run in command order!).
         Think: if at command `ci` we are about to start a GPU-driven `NativeDraw` AND `m_inPass` is NOT open (or `m_pendingChunkUpload` wasn't uploaded yet): we look ahead from `ci` until the next `TexCreate`/`TexDelete`/`MeshCreate`/`MeshDelete`/`endOfFrame`, pack all `GpuChunkMeta` & `GpuWorldConstants` for those upcoming arena draws in ONE `updateBufferRegion` call BEFORE `bindPass`, then execute `bindPass` and ALL draws in that range inside ONE uninterrupted render pass!!
         Check that!
         - Preserves **100% exact chronological order** of `TexCreate` / `TexDelete` / `MeshCreate` / `MeshDelete` / `RtDrop` / `Clear` / `Draw` / `NativeDraw`!
         - In typical frames (or after initial creates at start of frame), uploads ALL 500-2000 `VcsWorld` chunk metadata + constants in **ONE single `updateBufferRegion`**, followed by **ONE uninterrupted render pass** across the whole world scene!
3. **Draw dispatch for resident `VcsWorld` chunks (`drawArenaChunk`)**:
   - Check eligibility of `NativeDrawCmd &n`:
     - `gpuDrivenWorld(m_dev)` is true
     - `n.kind == GSNativeDraw::VcsWorld && !n.transient && !n.s.texIsRt && !layer`
     - Look up `am = m_arenaMeshes.find(n.meshKey)` (found, with `indexCountForDraw(am, n.drawCount) > 0`)
     - If `n.s.tme`: resolve `TexEntry *te` (`texSlot = ensureBindlessSlot(*te)` != `0`), pick `samplerSlot` (`0..9`) matching the exact rules in `gs_hw.cpp:3311-3373` (without RT paths!):
       - `stochastic`: `aniso` if `mips != 1` (slot 9 `[1][1]`), else `m_linearRepeat` (slot 2)
       - `anisotropy`: slot `6 + (u?2:0) + (v?1:0)`
       - `gather`: `(u==0 && v==0) ? 0 : (u==0 && v==1) ? 3 : (u==1 && v==0) ? 4 : 5`
       - default: slot `0` (`m_point`)
       (If `!m_anisotropy` or linear clamp/repeat fallback needed for stochastic/aniso when `!m_anisoSampler`, map cleanly to slots `0..5`!).
     - Populate `GpuChunkMeta` and `GpuWorldConstants` (identical math to legacy `DrawConstants` + `native->constants`!), including `replacement` scale (`texScaleFilter[0..1]`, `atstArefAfailRt[3] = 2`).
     - In `drawPipeline`: add a `bindlessWorld` flag into `PipelineKey`!
       When `bindlessWorld == true`:
       - `d.bindless = true;`
       - `d.vertex = sh.worldArenaVS;`
       - `d.pixel = sh.worldArenaPS[dual ? 1 : 0][shaderDepth() ? 1 : 0];`
       - `d.attributes` = slot 0 `{POSITION/Float3/0, TEXCOORD/Float3/12, COLOR/UInt1/24}`, slot 1 `{CHUNK_ID/UInt1/0, inputSlot=1, instanceRate=true}`
       - `d.stride = 32; d.instanceStride = 4; d.topology = rhi::Topology::Triangles; d.depthClip = false;`
     - Bind state cleanly (using redundant-bind guards on `RhiExecutor`):
       - `m_dev.setPipeline(pipe);`
       - `m_dev.setConstants(0, *m_drawCb);` (only pass globals `targetRtFix`, `rtOrigin.z`, `fogColor` change cleanly per RT/fog!)
       - `m_dev.setGraphicsStorageBuffer(0, *m_chunkMetaBuf, 0, activeChunkCapacityBytes);`
       - `m_dev.setGraphicsStorageBuffer(1, *m_chunkConstBuf, 0, activeChunkCapacityBytes);`
       - `m_dev.setVertexBufferSlot(0, *m_worldVb, 0, 32);`
       - `m_dev.setVertexBufferSlot(1, *m_chunkIdVb, 0, 4);`
       - `m_dev.setIndexBuffer(*m_worldIb, true);`
       - `m_dev.drawIndexedInstanced(chunk.indexCount, 1u, chunk.firstIndex, chunk.baseVertex, chunkId);`

- [x] **Step 4: Add headless `WorldArena` shader + pipeline + bindless verification in `src/debug/selftest.cpp` and verify**

In `selftest.cpp`:
- Write a headless test `checkWorldArenaBindless()` running on both D3D12 & Vulkan:
  - Allocates `m_worldVb` (one quad strip of 4 `WorldIn` verts in `[-1..1]` clip/screen space), `m_worldIb` (converted 6 `uint32_t` indices), `m_chunkIdVb` (`[0, 1]`), `GpuChunkMeta` & `GpuWorldConstants` at index `chunkId = 1` (slot 0 poisoned!), 2x2 RGBA8 texture registered in bindless Set 1, `samplerSlot = 0` (`Point/Clamp`).
  - Draws via `gsShaders(backend).worldArenaVS` + `worldArenaPS[0][0]` using `setVertexBufferSlot(0/1)`, `setIndexBuffer`, `setGraphicsStorageBuffer(0/1)`, `drawIndexedInstanced(6, 1, 0, 0, 1)`.
  - Reads back RT and verifies exact rendered texel color modulated by `WorldIn::col`!
- Build & test:
  ```powershell
  python D:/Games/vcs-agent/tools/build.py --opt lto
  $env:VCS_SELFTEST='1'; $env:PS2X_RHI_DEBUG='1'; & D:/Games/vcs-agent-build/vcs.exe; $env:VCS_SELFTEST=$null; $env:PS2X_RHI_DEBUG=$null
  ```
  Expected: `0 failure(s)`, `[selftest] ok world arena bindless (D3D12)` and `(Vulkan)`, zero D3D12 debug errors.

- [x] **Step 5: Commit Task 4**
```powershell
git -C D:/Games/vcs-agent add src/render/shaders/gs_draw.hlsl src/render/CMakeLists.txt src/render/gs_shaders.h src/render/gs_shaders.cpp third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp src/debug/selftest.cpp
git -C D:/Games/vcs-agent commit -m "gs: execute VcsWorld draws via WorldArena, GpuChunkMeta, and Set 1 bindless"
```

---

### Task 5: End-to-End Milestone 2 Verification Gate & Cumulative Review

- [x] **Step 1: Full verification suite on final M2 code**

Run all M2 exit checks sequentially and verify clean exit codes & visual/perf outputs:
1. Build ThinLTO:
   ```powershell
   python D:/Games/vcs-agent/tools/build.py --opt lto
   ```
2. Headless RHI + `WorldArena` selftest (`D3D12` with debug layer + `Vulkan`):
   ```powershell
   $env:VCS_SELFTEST='1'; $env:PS2X_RHI_DEBUG='1'; & D:/Games/vcs-agent-build/vcs.exe; $env:VCS_SELFTEST=$null; $env:PS2X_RHI_DEBUG=$null
   ```
3. Missions gate (`45,46,50,55,94`, including `GON_C3` poolside & `MAR_A1`/`MAR_A3`):
   ```powershell
   python D:/Games/vcs-agent/tools/missions.py D:/Games/vcs-agent-build/run/m2_final_missions --only 45,46,50,55,94 --seconds 30
   ```
   Check `results.jsonl`, inspect `094_GON_C3/*.png` visually, and confirm `packed_draws` for world geometry is near `0`!
4. Scenes comparison (GPU-driven + GPU-clipped default vs `PS2X_GPU_DRIVEN=0 PS2X_HLE_CLIPPER_REF=1` baseline):
   ```powershell
   $env:PS2X_GPU_DRIVEN='0'; $env:PS2X_HLE_CLIPPER_REF='1'; python D:/Games/vcs-agent/tools/scenes.py capture D:/Games/vcs-agent-build/run/m2_final_ref --hidden; $env:PS2X_GPU_DRIVEN=$null; $env:PS2X_HLE_CLIPPER_REF=$null
   python D:/Games/vcs-agent/tools/scenes.py capture D:/Games/vcs-agent-build/run/m2_final_new --hidden
   python D:/Games/vcs-agent/tools/scenes.py compare D:/Games/vcs-agent-build/run/m2_final_ref D:/Games/vcs-agent-build/run/m2_final_new
   ```
5. Cutscene sky/transition check + Vulkan backend smoke test + `PS2X_GPU_DRIVEN=0` D3D11/fallback smoke check:
   ```powershell
   python D:/Games/vcs-agent/tools/cutscene_check.py D:/Games/vcs-agent-build/run/m2_final_cutscene
   ```

- [x] **Step 2: Cumulative code review and final doc update**
- Dispatch a cumulative code-reviewer subagent over `60cc5a3..HEAD`.
- Fix any flagged issues, re-run verification checks on the final commit, record observed verification results in this plan document, and commit docs.

---

## Execution & Verification Summary (2026-11-29)

All Milestone 2 tasks (Tasks 1–5) landed cleanly on branch `exp/native-cxx`:

- `390b523` — Milestone 2 plan (`2026-11-28-gpu-driven-m2-world-arena-clipping.md`)
- `43b31bb` — Task 1: RHI `updateBufferRegion`, `copyBuffer`, `drawIndexedInstanced`, `setBindlessSampler`
- `41e1232` — Task 1 review fixes: D3D11 static CB update guards + Vulkan Set 1 sampler slot reset
- `773b828` — Task 2: `vs_world` / `nativePosition` homogeneous clip fix (`GON_C3`) + `PS2X_HLE_CLIPPED` default on
- `6845062` — Task 2 review polish: `SHADER_DEPTH` parity, `tour.py` `[gsdraws]` parser, clipper env flags
- `4a23347` — Task 3: `WorldArena` megabuffers (`world_gpu_types.h`), `ArenaFreeList`, Set 1 bindless registry & tests
- `8f9d69a` — Fix: call `endPass()` in `ingestWorldMesh()` before `copyBuffer`/`updateBufferRegion` (fixed D3D12/Vulkan world flicker across all scenes)
- `6bd45e1` — Task 4: `vs_world_arena` / `ps_world_arena` (`BINDLESS_WORLD=1` DXBC + SPIR-V), `prepareArenaBatch` / `executeArenaNativeDraw`, Vulkan `shaderSampledImageArrayDynamicIndexing`, `Proper_Streaming`-inspired 128-bit texture dedup (`PS2X_HW_TEX_DEDUP`) & 85%/80% gradual trim (`PS2X_HW_ARENA_TRIM`), `TexSlot::backing` cache fix + `[world-arena]` fallback telemetry

### Milestone 2 Exit Gate Measurements (`6bd45e1`, AMD Radeon RX 7700 XT)

1. **Build (`python tools/build.py --opt lto`)**: exit `0` (`vcs.exe` ThinLTO, zero new warnings).
2. **`VCS_SELFTEST=1 PS2X_RHI_DEBUG=1`**: `[selftest] 0 failure(s)` across CPU unit tests (`ArenaFreeList`, `buildWorldStripIndices`), D3D12 (`0` debug layer errors/warnings), and Vulkan 1.4 (`AMD proprietary driver 26.10.1 (LLPC)`; `vulkan-validationlayers` not installed on host) including `gpu world-arena-bindless`.
3. **Stress Streaming (`stress_flicker.py`, interior + Ocean Drive sprint + fast car drive, `PS2X_RHI_DEBUG=1 PS2X_HW_ARENA_STATS=1`)**:
   - D3D12: `arenaDraws=360331 fallback=64(tr=64,rt=0,mesh=0,idx=0,tex=0,cap=0)` (**99.98%** in arena), `chunksResident=2706`, `texDedupHits=2017`, `0` D3D12 errors/warnings, `host_fps=47`, `gs_ms=21.7`, `worker_ms=16.6`.
   - Vulkan: `arenaDraws=362685 fallback=91(tr=91,rt=0,mesh=0,idx=0,tex=0,cap=0)` (**99.97%** in arena), `chunksResident=2778`, `texDedupHits=1951`, `host_fps=53`, `gs_ms=15.8`, `worker_ms=12.6`, `gl_ms=2.1`.
   - Contact sheets (`int_`, `sprint_`, `drive_`) visually inspected clean on both backends.
4. **Missions (`python tools/missions.py --only 45,46,50,55,94 --seconds 30`)**: `5/5 ok` (`45 JER_A3` 33.4 ms, `46 PHI_A1` 33.5 ms, `50 MAR_A1` 33.4 ms, `55 LOU_A1` 33.6 ms, `94 GON_C3` 35.1 ms), `max_vu1_programs=0.0`, `dark_shots=0` (`6` shots each); `094_GON_C3` frames visually verified (`GPU 0.4–0.5 ms`, `HOST 60 fps`).
5. **Scenes Compare (`scenes.py compare`, `PS2X_GPU_DRIVEN=0 PS2X_HLE_CLIPPER_REF=1` vs M2 defaults)**: `8/8 ok`; static `loading` (`mean=0.08`), `pause_map` (`mean=0.13`); cutscene `worker_ms` `2.7 -> 2.2`, flyover `worker_ms` `3.5 -> 3.0`.
6. **Intro Cutscene (`cutscene_check.py`)**: `PASS: the sky band from black to 151, its largest step between frames 18 (at most 45)`.
7. **World Tour (`tour.py --every 6 --limit 12 --settle 2.0`)**: `12/12` points, `0` restarts (`8 ok`, `3 relocated`, `1 falling`, `0 dark`, `0 flicker`, `0 slow`), `frame_ms median 33.3`, `GS-path draws per frame: mean 0.0`, all 36 shots inspected clean.
8. **Legacy Fallback Smoke (`VCS_RHI=d3d11 PS2X_GPU_DRIVEN=0`, `run.py 18 --hidden`)**: exited cleanly at time limit (`124`), D3D11 active with `0` errors.
