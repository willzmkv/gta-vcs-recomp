# GPU-Driven World Pipeline & Reversed-Z Hi-Z Occlusion Culling Design

Target branch: `exp/native-cxx` (branched from `1ba5c34`, keeping Passo 2 / 2.1 / 2.2 / `vcs_rsl_world` / `vcs_world_hd` / palm cutout fixes).

Separated stable/gameplay bugfix branch: `fix/native-col-gameplay` (`4a69325` over `f3f624d` + `ccfe3b9`), excluded from this work.

---

## 1. Problem and Evidence

Profiling on `AMD Radeon RX 7700 XT` at `2560x1080` (`D3D12`, `VCS_HD_RADIUS` 3 / `51` cells / `10` areas) shows Little Havana is severely CPU/submission-bound while the GPU remains underutilized:

- **Little Havana driving (`00:17`, ~76 km/h):** `54.0 fps` (`18.5 ms`, `p95 34.0 ms`, `p99 46.9 ms`), **`GPU 7.7 ms`** vs `EE game 12.7 ms`, `render 2.6 ms`, `wait 3.1 ms`; **`GS 7029 draws`** (`835.1k verts` across **`5341 NATIVE`** + **`1678 packed`** + `20 hud` + `16 post`).
- **Little Havana on foot (`17:05`):** `74.1 fps` (`13.5 ms`), **`GPU 3.7 ms`** vs `EE game 9.4 ms`, `render 1.3 ms`, `wait 2.7 ms`; **`GS 3926 draws`** (`489.9k verts` across `3394 NATIVE` + `499 packed`).
- **Clipped packets (`cutscene_check` baseline):** `19,008` packets fall back to CPU Sutherland-Hodgman polygon clipping (`vcs_vu_clipper.cpp`), inflating `1678` packed GS draws during dense street traversal.

Three architectural bottlenecks cause this ceiling:

1. **Per-packet CPU draw submission (`~3,400–5,341` native draws + `500–1,678` packed GS draws):** Every surviving sector packet / merged batch still traverses `GameThread -> SPSC/HLE -> GsStage -> HwBackend::SubmitNative -> RenderWorker -> RHI`, binding per-draw constant blocks (`60` or `128` floats) and issuing individual `DrawIndexedInstanced` / `vkCmdDrawIndexed` calls.
2. **No real occlusion culling on world geometry:** PS2 `COcclusion` (`0x003FBAC0`, called in `scanWorldWrapperImpl`) only tests entity bounds against manually authored occluder boxes. Static world sectors (`FUN_0023E748` + `vcs_world_hd` + `vcs_rsl_world`) bypass it completely, submitting city blocks hidden behind nearby buildings in Little Havana.
3. **Graphics computation still stranded on CPU:**
   - World triangles crossing near/guard-band planes (`clipped && !clippedNative`) run CPU `vcsclip::clipWorld` (`vcs_vu_clipper.cpp`) and re-emit PATH1 GS packets (`~1,678` packed draws).
   - Skinned models (`VcsLit`) run 4-bone `skin()` on CPU (`vcs_hle_world.cpp`) and flag `d.transient = true`, preventing static VB caching and multi-draw instancing.
   - `vcs_world_hd_coronas.cpp` and sprites (`0x02c0`) poll/inject CPU quads instead of testing GPU depth directly.

**Goal:** Move geometry culling, frustum + Hi-Z occlusion tests, clipping, vertex skinning, and multi-draw batch dispatch onto the GPU on `D3D12` and `Vulkan`, collapsing ~`5,341 + 1,678` per-frame draws down to a handful of `ExecuteIndirect` / `vkCmdDrawIndexedIndirectCount` buckets while keeping `D3D11` cleanly on the existing native fallback path.

---

## 2. Options Considered

1. **CPU Predication / Hardware Occlusion Queries only (Rejected):**
   - Reduces GPU pixel shading slightly, but stalls or incurs 1–2 frames of readback latency and still forces the CPU (`GameThread`, `GsStage`, `RenderWorker`, D3D12/Vulkan drivers) to record all `5,341` draw calls. Does not relieve the `EE game 12.7 ms` / `GS 7029 draws` CPU bottleneck.
2. **Compute Frustum/Hi-Z Culling + Non-Bindless Bucketed Indirect (Rejected):**
   - Moves frustum + Hi-Z tests to compute shaders, but without bindless textures (`t0` single-binding model), the CPU must split `ExecuteIndirect` on every texture transition (~`400–800` indirect dispatches/frame instead of `~2–6`).
3. **Selected — GPU-Driven Megabuffer + Bindless Set 1 + Two-Pass Reversed-Z Hi-Z Indirect Rendering (`D3D12` & `Vulkan`, `D3D11` fallback):**
   - Persists world geometry in a GPU **WorldArena** (`Vertex | Index | Storage`) indexed by chunk metadata (`StructuredBuffer<GpuChunkMeta>`), registers active textures in a **Set 1 (`space1`) Bindless Descriptor Array**, runs **Two-Pass Reversed-Z Hi-Z Occlusion Compute Culling**, and executes surviving draws via **`ExecuteIndirect` / `vkCmdDrawIndexedIndirectCount`** grouped purely by pipeline state (opaque, alpha-cutout, translucent/water).
   - Incrementally migrates CPU world clipper (`PS2X_HLE_CLIPPED` fixed in true clip space), CPU skinning (`VcsLit`), foliage MSAA Alpha-to-Coverage, and corona/sprite GPU occlusion onto the same GPU pipeline.

---

## 3. Architecture Overview

```mermaid
flowchart LR
    CPU["Game / HLE / RSL Replay<br/>1. Upload new WorldArena chunks once<br/>2. Push active ChunkID list + frame CBV"]
    P1["Compute Pass 1<br/>Frustum N + PrevHiZ / PrevVisible<br/>-> Pass1 IndirectArgs + VisibleChunkIds"]
    D1["Graphics Pass 1<br/>ExecuteIndirect / IndirectCount<br/>(Opaque + Alpha-Cutout Buckets)"]
    HIZ["Compute Hi-Z Build<br/>D32F -> R32F Mip0 -> Min4 Mips<br/>(Reversed-Z: 0=far, 1=near)"]
    P2["Compute Pass 2 (Disocclusion)<br/>Re-test Pass1-culled vs Fresh HiZ<br/>-> Pass2 IndirectArgs + VisibleChunkIds"]
    D2["Graphics Pass 2<br/>ExecuteIndirect / IndirectCount<br/>(Newly Uncovered Chunks)"]
    TR["Translucent / Alpha / Coronas / Lit<br/>Hi-Z Read-Only Cull + Sorted Draw"]

    CPU --> P1 --> D1 --> HIZ --> P2 --> D2 --> TR
```

### Capability & Fallback Policy

- **`rhi::DeviceCapabilities` (`src/rhi/rhi.h`):**
  ```cpp
  struct DeviceCapabilities {
      bool compute = false;
      bool indirectCount = false;
      bool bindlessTextures = false;
      uint32_t maxBindlessTextures = 0;
  };
  ```
- **D3D12 (`src/rhi/d3d12/rhi_d3d12.cpp`):** Enabled (`true`) when `D3D12_FEATURE_DATA_D3D12_OPTIONS.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2` (`RX 7700 XT` and all Tier-2/3 GPUs).
- **Vulkan (`src/rhi/vulkan/rhi_vulkan.cpp`):** Preferential **Vulkan 1.4** (`VK_API_VERSION_1_4` + `VkPhysicalDeviceVulkan14Features::pushDescriptor` when instance & GPU support 1.4, retaining `VK_API_VERSION_1_3` fallback floor). Enabled (`true`) when Vulkan 1.2+ exposes `drawIndirectCount`, `descriptorIndexing`, `shaderSampledImageArrayNonUniformIndexing`, `descriptorBindingPartiallyBound`, `descriptorBindingSampledImageUpdateAfterBind`, and `runtimeDescriptorArray` within layout limits.
- **D3D11 (`src/rhi/d3d11/rhi_d3d11.cpp`) & Tier-1 / `PS2X_GPU_DRIVEN=0`:** `gpuDriven() == false`; seamlessly runs the verified `1ba5c34` submission path (`SubmitNative` + `BufferPages` + `m_meshLru`).

---

## 4. Detailed Subsystem Design

### 4.1 Subsystem A — RHI Compute, Storage, Bindless Set 1 & Indirect Draw

#### Shader Build Tooling (`src/render/CMakeLists.txt`, `tools/hlsl_spirv.py`, `tools/hlsl_dxbc.py`)
- Extend `vcs_shader()` in `src/render/CMakeLists.txt`:
  - Map entry names / explicit `STAGE` argument `"cs"` -> DXBC profile `cs_5_1` (`hlsl_dxbc.py`) and SPIR-V `--stage comp` (`hlsl_spirv.py`).
  - Support Shader Model `5_1` (`vs_5_1`, `ps_5_1`, `cs_5_1`) for GPU-driven/bindless shaders alongside existing `5_0` shaders.
- Extend `tools/hlsl_spirv.py`:
  - Accept `"comp"` in `--stage`.
  - Register binding convention in `space0` (`set = 0`, Vulkan push descriptors `<= 24` total per stage, compatible with `maxPushDescriptors == 32`):
    - `b0..b3` -> Constant Buffers -> binding `0..3`
    - `t0..t7` (`Texture2D`) -> `--shift-texture-binding 16` -> binding `16..23`
    - `s0..s7` (`SamplerState`) -> `--shift-sampler-binding 32` -> binding `32..39`
    - `u0..u3` (`RWStructuredBuffer`/`RWByteAddressBuffer`) -> `--shift-ssbo-binding 40` -> binding `40..43`
    - `t8..t11` (`StructuredBuffer`/`ByteAddressBuffer`) -> `--shift-ssbo-binding 40` -> binding `48..51` (read-only storage in both Graphics & Compute)
    - `u8..u11` (`RWTexture2D`) -> `--shift-image-binding 48` -> binding `56..59` (Compute only, e.g. Hi-Z pyramid mips)
  - Register binding convention in `space1` (`set = 1`, persistent `UPDATE_AFTER_BIND` descriptor set):
    - `t0, space1` (`Texture2D<float4> gBindless[4096]`) -> binding `16`
    - `s0, space1` (`SamplerState gBindlessSamplers[16]`) -> binding `32`
  - Note on Push Descriptors: `rhi_vulkan.cpp` builds Set 0 with `VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR`, whose hardware limit (`maxPushDescriptors`, often `32`) cannot hold 4,096 bindless descriptors. Keeping Graphics Set 0 at `24` push descriptors (`b0..b3`, `t0..t7`, `s0..s7`, `t8..t11`) and Compute Set 0 at `24` push descriptors (`b0..b3`, `t0..t3`, `s0..s3`, `u0..u3`, `t8..t11`, `u8..u11`), while placing `space1` on Set 1 (`UPDATE_AFTER_BIND`), is spec-compliant on all drivers.
  - Note on `glslang` HLSL vs `NonUniform`: compiler checks on `glslang 11:16.6.0` confirm `cs_5_1` + bounded arrays (`Texture2D<float4> gBindless[4096] : register(t0, space1)`) compile cleanly under `--spirv-val`, while `glslang`'s HLSL frontend rejects `NonUniformResourceIndex(...)` / `nonuniformEXT(...)`. In M1, `tools/hlsl_spirv.py` adds SPIR-V `NonUniform` (`SPV_EXT_descriptor_indexing`) decoration patching on Set 1 `AccessChain` / load instructions alongside DXBC `ps_5_1` `NonUniformResourceIndex(tid)` so multi-draw indirect waves never exhibit divergent descriptor UB on RADV/AMD.

#### RHI Interface (`src/rhi/rhi.h`)
- Extend `BufferUsage` to composable bitflags (`Vertex = 1`, `Index = 2`, `Constant = 4`, `Storage = 8`, `Indirect = 16`), with `uint32_t elementStride = 0` on `BufferDesc` distinguishing `Structured` vs raw `ByteAddress` buffers.
- Extend `TextureUsage` with `UsageStorage = 1 << 4`.
- Extend `BlendState` with `bool alphaToCoverage = false;` (for MSAA foliage cutout).
- Extend `VertexAttribute` with `uint32_t inputSlot = 0; bool instanceRate = false;` and `PipelineDesc` with `uint32_t instanceStride = 0; bool bindless = false;`.
- Add `ComputePipelineDesc`, `ComputePipeline` resource, and `Device` methods (default no-op / empty on D3D11 & Null):
  - `capabilities()` (`DeviceCapabilities`)
  - `createComputePipeline(const ComputePipelineDesc&)`
  - `setComputePipeline(ComputePipeline*)`
  - `setComputeConstants(uint32_t slot, Buffer* buf)`
  - `setStorageBuffer(uint32_t slot, Buffer* buf, bool readOnly, uint64_t offset = 0, uint64_t size = 0)`
  - `setGraphicsStorageBuffer(uint32_t slot, Buffer* buf, uint64_t offset = 0, uint64_t size = 0)`
  - `setStorageTexture(uint32_t slot, Texture* tex, uint32_t mipLevel, bool readOnly)`
  - `dispatch(uint32_t groupX, uint32_t groupY, uint32_t groupZ)`
  - `uavBarrier(Buffer* buf = nullptr, Texture* tex = nullptr)` (flushes compute write -> compute/indirect/graphics read hazards cleanly)
  - `registerBindlessTexture(Texture* tex, Sampler* sampler = nullptr)` / `unregisterBindlessTexture(uint32_t slot)`
  - `setVertexBufferSlot(uint32_t slot, Buffer* buf, uint32_t offset, uint32_t stride)`
  - `drawIndexedIndirectCount(Buffer& argBuf, uint64_t argOffset, Buffer& countBuf, uint64_t countOffset, uint32_t maxDraws, uint32_t stride)`

#### Portable Per-Draw `ChunkID` Passing Across D3D12 & Vulkan (`20B` Indirect Args)
- Do **not** depend on `D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT` vs Vulkan `gl_BaseInstance` differences, because SM 5.1 HLSL does not expose `StartInstanceLocation` as `SV_InstanceID` consistently without extra root constants.
- Instead, use identical **20-byte `DrawIndexedArguments`** (`indexCountPerInstance, instanceCount, startIndexLocation, baseVertexLocation, startInstanceLocation`) in both backends:
  - Compute cull writes `DrawIndexedArguments[drawSlot]` with **`startInstanceLocation = drawSlot`** AND writes `VisibleChunkIds[drawSlot] = chunkId`.
  - Indirect graphics pipelines bind `VisibleChunkIds` as **Vertex Buffer Stream 1 (`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA` / `VK_VERTEX_INPUT_RATE_INSTANCE`, step rate `1`, stride `4`)** mapped to vertex attribute `uint chunkId : CHUNK_ID`.
  - Both `ID3D12GraphicsCommandList::ExecuteIndirect` (single `D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED` + count buffer) and `vkCmdDrawIndexedIndirectCount` feed `startInstanceLocation = drawSlot` into Stream 1 identically with zero backend divergence.

---

### 4.2 Subsystem B — GPU-Resident `WorldArena` & Bindless Texture Registry

Files: `third_party/PS2Recomp/ps2xRuntime/include/runtime/gs/gs_backend.h`, `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp`, `src/game/vcs_hle_world.cpp`, `src/game/vcs_rsl_world.cpp`.

1. **Unified `WorldArena` Buffers (`HwBackend`):**
   - Replace `12,000` fragmented `BufferPages` vertex allocations (`m_meshLru`) for static world sectors with a GPU-resident megabuffer pair:
     - `m_worldVb`: `BufferUsage::Vertex | BufferUsage::Storage` holding `WorldIn` (32B: `pos.xyz`, `uv.stq`, `rgba8`, `pad/flags`). Growable / paged in large chunks (64–128 MB) managed by a host free-list with block coalescing.
     - `m_worldIb`: `BufferUsage::Index | BufferUsage::Storage` (`uint32_t` triangle indices converted once at ingest from GS `TRIANGLE_STRIP`, eliminating degenerate dummy vertices needed by strip merging).
     - `m_chunkMeta`: `BufferUsage::Storage` array of `GpuChunkMeta`:
       ```cpp
       struct GpuChunkMeta {
           float aabbMin[3]; uint32_t flags;       // bit0: alphaCutout, bit1: doubleSided, bit2: clippedOrig
           float aabbMax[3]; uint32_t texIndex;    // Set 1 bindless slot (0..4095)
           float sphereCenter[3]; float sphereRadius;
           uint32_t indexOffset;
           uint32_t indexCount;
           int32_t  baseVertex;
           uint32_t bucketAndSampler; // pipeline bucket + wms/wmt + tfx/tcc/linear/ateRef
           float    modelColorFog[4]; // scale/offset/fog constants or constSlot index
       };
       ```
     - Per-chunk matrix / fog constant pool `m_chunkConstBuf` (`StructuredBuffer<GpuWorldConstants>`), updated only when a chunk streams in or changes fade/water-scroll state.
2. **Bindless Texture Slot Table (`HwBackend` + Set 1 Descriptor Heap/Pool):**
   - Maintain a free-list mapping `s.texKey -> uint32_t bindlessSlot` (`1..4095`, slot `0` = dummy 1x1 white/fallback) inside both D3D12 Set 1 shader-visible SRV range and Vulkan Set 1 `UPDATE_AFTER_BIND` descriptor set.
   - Textures using `s.texIsRt` (render-target feedback copies like vehicle env reflection FBP 420) stay on the standard Set 0 path or explicitly copy into a sampled slot outside the active pass so D3D12/Vulkan read-after-write hazards never occur.
3. **Cache Invalidation & Streaming Lifetime (`vcs_rsl_world` / `vcs_world_hd`):**
   - When `vcs_rsl_world` confirms/withdraws recorded blocks (`kWithdrawn` / `hasCachedNative`) or `m_meshLru` evicts an unused world sector, enqueue the `WorldArena` range into the `kFrames`-deferred reclaim queue (`m_core->defer`), returning freed offsets cleanly to the free-list after GPU fence completion.
4. **Compact Per-Frame Submission:**
   - For world sectors already resident in `WorldArena`, `vcs_hle_world::drawNative` / `vcs_rsl_world` appends **only `(uint32_t chunkId, uint32_t fadeAlphaPacked)`** (8 bytes vs rebuilding 240B constants + `NativeDrawCmd` state sorting) into the frame's candidate list!
   - Non-world or dynamically mutated packets (water UV scrolling offsets, dynamic entity lights) update their lightweight per-frame instance row instead of rebuilding geometry.

---

### 4.3 Subsystem C — Two-Pass Reversed-Z Hi-Z Occlusion Culling

Depth facts directly verified in `gs_hw.cpp` (`2165-2166`, `2413`):
- Main scene depth (`D32F`) clears to **`0.0f`** and uses **`Compare::GreaterEqual` / `Compare::Greater`** (**Reversed-Z**: `1.0f` = near plane, `0.0f` = far plane).

#### Hi-Z Pyramid (`shaders/hiz_downsample.hlsl`)
- Allocate `m_hizTex`: `rhi::Format::R32F`, dimensions `(potFloor(depthW), potFloor(depthH))` or `(depthW, depthH)` with full mip chain (`UsageSampled | UsageStorage`).
- **Mip 0 pass:** Sample/load `Depth32F` (converting non-power-of-two exact pixels conservatively to Mip 0). If `depth` is MSAA > 1x, take the **minimum** across all samples in each pixel (`min` sample depth = farthest surface in MSAA pixel, keeping occlusion 100% conservative!).
- **Mip `k -> k+1` downsampling (`8x8` threadgroups):**
  - `z_mip = min(min(z00, z01), min(z10, z11))`.
  - When source mip width or height is odd (`srcDim & 1`), also fold the extra edge column/row texels (`z20`, `z02`, `z22`) into the `min` reduction so right/bottom screen edge occluders never leak occlusion holes!

#### Two-Pass Culling (`shaders/gpu_cull.hlsl`)
Maintain two per-chunk visibility state buffers (`prevVisibleBits` bitset across active chunks) and two indirect command/count buffer pairs per pipeline bucket (initially 2 primary world buckets: **Bucket 0: Opaque World**, **Bucket 1: Alpha-Cutout World** e.g. trees/palms/fences where fragment shader uses `clip()`/`discard`):

1. **Compute Pass 1 (`cs_cull_pass1`):**
   - Inputs: `CandidateChunks[]`, `ChunkMeta[]`, `prevHiZ` (or `prevVisibleBits`), `FrameMatrices` (`viewProj`, `prevViewProj`, `frustumPlanes[6]`, `screenSize`).
   - Step 1 — **Frustum Cull:** Test chunk AABB (`min..max`) against Frame `N` 6 frustum planes. If outside -> reject (`drawnInPass1 = 0`, `prevVisible[chunkId] = 0`).
   - Step 2 — **Near-Plane Guard:** If AABB intersects camera near plane (or camera lies inside AABB) -> **unconditionally accept into Pass 1** (never Hi-Z cull geometry wrapping the camera!).
   - Step 3 — **Temporal Hi-Z Test:** Check `prevVisibleBits[chunkId]` OR project Frame `N` AABB using `prevViewProj` against `prevHiZ` (conservative `min` over mip covering projected UV box, comparing `boxZNear >= hizMin - eps`).
     - If visible in Pass 1 -> atomic increment `BucketCount[bucket]` and write `DrawIndexedArguments` (`startInstanceLocation = outSlot`) + `VisibleChunkIds[outSlot] = chunkId`; mark `passedPass1 = 1`.
     - Otherwise -> write `chunkId` to `Pass2RetryList[]` (`atomicIncrement(RetryCount)`).
2. **Graphics Pass 1 (`RenderWorldPass1`):**
   - Execute `drawIndexedIndirectCount` for Pass 1 Opaque & Alpha-Cutout buckets into main scene color + `D32F` target. (Note: Alpha-Cutout bucket writes `SV_Depth` only for non-discarded texels, so palm trunks and walls become real Hi-Z occluders while leaves still let background buildings peek cleanly where exposed!).
3. **Hi-Z Pyramid Build:**
   - End/suspend graphics render pass -> transition `D32F` to shader-read -> dispatch Mip 0 + Mip `1..M` `hiz_downsample` compute chain with `uavBarrier` between mip levels.
4. **Compute Pass 2 (`cs_cull_pass2`):**
   - Test only `Pass2RetryList[]` against **Frame `N` current `viewProj` and fresh `Frame N Hi-Z Pyramid`**:
     - Compute exact screen-space bounding rect `[uvMin, uvMax]` and `zNear = max(corner.z)` in Reversed-Z NDC.
     - Sample `hizMip = ceil(log2(max(rectWidthPx, rectHeightPx)))` at 4 corners of `[uvMin, uvMax]` taking `hizMin = min4(...)`.
     - If `zNear >= hizMin`: chunk was occluded in Frame `N-1` (e.g. just peeked out behind a Little Havana corner at 76 km/h!) -> emit into Pass 2 Indirect Buffer (`drawIndexedIndirectCount`) and set `prevVisible[chunkId] = 1`. Otherwise keep `prevVisible[chunkId] = 0`.
5. **Graphics Pass 2 (`RenderWorldPass2`):**
   - Execute Pass 2 Opaque & Alpha-Cutout indirect draws into the same scene color + depth buffers before transparent/alpha/entity passes run.

**Controls & Diagnostics:**
- `PS2X_GPU_CULL=0`: Bypass Hi-Z (run Compute Frustum Culling only or direct pass for A/B benchmarking).
- `PS2X_HIZ_FREEZE=1`: Freeze `Frustum` + `Hi-Z` camera matrices while moving free-cam/player to visually inspect culled city blocks behind walls.
- Overlay stats in `HUD / FPS counter`: `GPU_CULL: cand=X, p1=Y, p2=Z, occluded=W`.

---

### 4.4 Subsystem D — Porting Remaining CPU Graphics Work to GPU

1. **Native GPU Clipping (`PS2X_HLE_CLIPPED` replacement for `vcs_vu_clipper.cpp`):**
   - Root cause of why old `PS2X_HLE_CLIPPED=1` turned `GON_C3` poolside ground black: VU1's viewport matrix (`28–31`) projects vertices into PS2 12.4 screen coordinates with huge guard bands where triangles crossing `w <= 0` or extreme `Z` fail GS integer/Z limits when passed through `SV_ClipDistance` on top of VU viewport projection.
   - **Fix:** Compute **`SV_Position` directly in true hardware clip space (`pos * clipMatrix * aspectAdjustment`)** for clipped/world GPU vertices (instead of snapping PS2 fixed-point `12.4` XY screen positions before hardware clipping), map clip depth strictly to hardware `[0..1]` Reversed-Z (`SV_Position.z / w`), and pass perspective-correct interpolated UVs (`texcoord / w` handled natively by hardware rasterizer instead of manual `ST * q` with broken `q <= 0`) + vertex fog.
   - Verify bit/pixel accuracy across `GON_C3` poolside cutscene, `MAR_A1` office interior, `MAR_A3`, and `scenes.py compare`. Keep `vcs_vu_clipper` gated strictly behind `PS2X_HLE_CLIPPER_REF=1` debug verification. Eliminates the **`~1,678` packed GS draws** caused by clipped street/building tris.

2. **GPU Vertex Skinning & Rigid/Dynamic Matrix Palette (`VcsLit`):**
   - Stop calling CPU `skin(vu, lp)` in `vcs_hle_world.cpp` when `gpuDriven()` is active:
   - Cache **rest-pose `LitIn` vertices (48B + bone indices/weights already inside VU vertex format)** as static GPU meshes via `WorldArena` / `MeshCreate` (removing `d.transient = true` per-frame vertex uploads for peds/cutscene characters!).
   - Upload the bone matrix palette (`<= 64` 4x3 float matrices per character) into a shared per-frame `StructuredBuffer<float4x3> gBoneMatrices` and bind `(boneBaseOffset, matrixOffset, lightConstantsOffset)` per `VcsLit` instance.
   - Update `vs_lit` (`vs_lit_skinned` / `vs_lit_inst`) and `drawNativeEnv` / `drawNativeShine` shaders to apply 4-bone skinning on GPU identically (`PS2X_HLE_VERIFY` cross-check against CPU `skin()` reference before removing CPU execution), removing the dependency on CPU writing skinned positions back into VU memory.
   - Add compute Frustum + Frame `N` Hi-Z occlusion tests for rigid/skinned `CEntity` instances (peds, parked/moving vehicles, street props) + `vcs_distant` vehicle proxies.

3. **MSAA Foliage Alpha-to-Coverage (`palmeiras` & alpha-cutout vegetation):**
   - Keep `1ba5c34`'s hardened alpha cutout (`a >= 0.5`) as the 1x / non-MSAA baseline.
   - When MSAA >= 2x is enabled (`samples > 1`), expose `BlendState::alphaToCoverage = true` on `CutoutAlphaTest` pipelines and scale alpha softly around `0.5` (`saturate((alpha - ref) / max(fwidth(alpha), 1e-4) + 0.5)` mip-preserving coverage) so palm leaves look smooth like modern GTAs without jagged edges or over-thinning at distance.

4. **GPU Corona & Sprite Occlusion (`vcs_world_hd_coronas` & VU1 `0x02c0`):**
   - Sample `Frame N` Hi-Z `Mip 0/1` depth at each distant lamp corona's projected pixel coordinates inside a lightweight vertex/compute pass rather than CPU frame-buffer injection (`vcs_world_hd_coronas.cpp`), eliminating corona pop/flicker cleanly alongside `0x02c0` sprite/particle instancing.

---

## 5. Phased Implementation Plan & Verification Gate

Each milestone must pass full compilation (`python tools/build.py --opt lto` for D3D12 + Vulkan) and automated regression checks before advancing:

| Milestone | Scope | Primary Files | Exit Verification Gate |
| :--- | :--- | :--- | :--- |
| **M1: RHI Compute & Bindless Foundation** | `BufferUsage::Storage/Indirect`, `UsageStorage`, `ComputePipeline`, `drawIndexedIndirectCount`, Set 1 bindless descriptor heap/pool (D3D12 Tier 2+ & Vulkan 1.2+), `hlsl_spirv.py` + `CMakeLists.txt` `cs_5_1`. | `src/rhi/{rhi.h,d3d12/*,vulkan/*}`, `src/render/CMakeLists.txt`, `tools/hlsl_spirv.py` | Clean ThinLTO build + Compute shader unit self-test (`VCS_SELFTEST=1`: SSBO write -> Indirect draw -> pixels match), D3D12 debug layer + Vulkan validation layer `0` errors. |
| **M2: `WorldArena` + GPU Clipping (`GON_C3` Fix)** | GPU `WorldArena` VB/IB + free-list + Set 1 bindless tex table + GPU clip-space projection replacing CPU `vcs_vu_clipper` (`PS2X_HLE_CLIPPED` default on when fixed). | `gs_hw.cpp`, `gs_draw.hlsl`, `vcs_hle_world.cpp`, `vcs_rsl_world.cpp` | `VCS_SELFTEST=1`, `missions.py --only 45,46,50,55,94` (`GON_C3` poolside & `MAR_A1`/`MAR_A3` pass), `scenes.py compare`, `cutscene_check.py`, `packed` GS draws near 0 for world geometry. |
| **M3: Two-Pass Reversed-Z Hi-Z & Multi-Draw Indirect** | `hiz_downsample.hlsl` (`min4`), `gpu_cull.hlsl` (Pass 1 temporal + Pass 2 disocclusion), candidate chunk submission replacing individual world `drawIndexed` calls. | `shaders/hiz_downsample.hlsl`, `shaders/gpu_cull.hlsl`, `gs_hw.cpp`, `vcs_hle_world.cpp`, `vcs_rsl_world.cpp` | `drive.py`, `tour.py`, `hdworld_missions.py`, `scenes.py compare`: `NATIVE` world draws collapsed from `~5,341` to `< 20` indirect buckets; `PS2X_HIZ_FREEZE` verified; zero pop-in on fast Little Havana turns; Little Havana FPS uplift measured cleanly. |
| **M4: GPU Skinning, Entities, Foliage A2C & Coronas** | Static rest-pose `LitIn` caching + `vs_lit_skinned` + `Env`/`Shine` GPU path; Hi-Z culling for `CEntity`/proxies; MSAA Alpha-to-Coverage for palm cutouts; Hi-Z corona test. | `vcs_hle_world.cpp`, `vcs_rsl_render_native.cpp`, `vcs_world_hd_coronas.cpp`, `gs_draw.hlsl`, `rhi_*.cpp` | Full `regress.py`, `fire_check.py`, `soundcheck.py`, D3D11 fallback parity test (`PS2X_GPU_DRIVEN=0` & D3D11 backend), PGO rebuild + Little Havana 21:9 benchmark. |

---

## 6. Risks & Mitigations

- **1-Frame Disocclusion Pop-In During Fast Turns (76+ km/h):** Solved structurally by **Two-Pass Hi-Z** (Pass 2 re-tests Pass-1-culled chunks against Frame `N`'s fresh Hi-Z pyramid in the same frame before translucent rendering).
- **Reversed-Z Hi-Z Polarity / Odd-Resolution Bleed:** Explicitly uses `min4` + extra odd edge column/row reduction (`(srcSize & 1)`) matching `gs_hw.cpp`'s `clearDepthValue = 0.0f` and `GreaterEqual` depth test; near-plane intersections force Pass 1 visible.
- **Bindless Descriptor & Resource Lifetimes Under Streaming Eviction:** All freed `WorldArena` blocks and Set 1 texture slots go through the existing `kFrames`-deferred deletion queue (`m_core->defer`), guaranteeing the GPU never dereferences freed memory or stale descriptor slots in flight.
- **Vulkan SPIR-V `NonUniform` Qualification:** Explicitly verified shader compilation across both `hlsl_dxbc.py` (`ps_5_1`/`cs_5_1`) and `glslang 16.6.0` (`--target-env vulkan1.3`); Vulkan validation layer check is mandatory at M1/M2/M3 gates.
- **D3D11 / Legacy GPU Breakage:** Feature-gated cleanly behind `rhi::DeviceCapabilities::gpuDriven`; `D3D11` and Tier-1 devices keep executing the verified `1ba5c34` pipeline untouched.
