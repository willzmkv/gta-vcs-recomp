// GS primitive drawing for the HW GS renderer (gs_hw.cpp): HLSL port of its former GLSL shaders.
// Render targets hold PS2 rows top-down (texture row = PS2 row); colours and alpha are 0..255 values / 255.
// DUAL_SOURCE=1 also outputs the blend factor C as the second colour (Src1Alpha blending).
// SAMPLE_MODE: the pixel shader built for one way of reading the texture, picked per draw by gs_hw.cpp (drawSampleMode):
// only that path's code, so fewer registers and no branches between paths (docs/PERFORMANCE.md 18). The same code as the
// per-draw choice below, so the same pixels.
//   0 every way, chosen per draw from the constants (PS2X_HW_SPECIALISE=0; PS2X_HW_GATHER=verify)
//   1 no texture   2 nearest (fetchTexel)   3 the GS's bilinear by four loads   4 the hardware sampler (anisotropic option)
//   5 the GS's bilinear by Gather   6 a render target read 1:1 at full resolution (sampleRtFull)
//   7 procedural stochastic tiling via the hardware sampler (sampleStochastic)
#ifndef SAMPLE_MODE
#define SAMPLE_MODE 0
#endif
// SHADER_DEPTH: 1 the pixel shader writes the GS depth (SV_Depth), 0 the rasterised depth is used - the same value
// (both the vertex depth interpolated linearly in screen space) and early depth rejection stays on (PERFORMANCE.md 26)
#ifndef SHADER_DEPTH
#define SHADER_DEPTH 1
#endif
#ifndef BINDLESS_WORLD
#define BINDLESS_WORLD 0
#endif

#if BINDLESS_WORLD
#ifdef VCS_SPIRV
#define NURI(x) (x)
#else
#define NURI(x) NonUniformResourceIndex(x)
#endif
#endif

cbuffer Draw : register(b0)
{
    float4 targetRtFix;    // target size (PS2 pixels), render-target texel scale x (y: rtOrigin.w), FIX
    int4 tmeTfxTccFst;
    int4 linearIipFgeAte;
    int4 atstArefAfailRt;  // ATST, AREF, pass (0: alpha-test passing pixels, 1: failing ones), texture is a render target
    int4 texSizeWrap;      // texture w, h, WMS, WMT
    int4 region;           // MINU, MAXU, MINV, MAXV
    float4 rtOrigin;       // xy: texture origin inside the render target (PS2 pixels); z: pixel-centre offset (0.5: the
                           // GS samples pixel X at X, D3D at X + 0.5 - geometry moves by z to sample where the GS does);
                           // w: render-target texel scale y
    int4 blendCPremul;     // C (0 As, 1 Ad, 2 FIX), premultiply (0 none, 1 rgb *= C, 2 rgb *= 1 + C)
    float4 fogColor;       // rgb 0..255
    float4 filterSize;     // a filtered read (atstArefAfailRt.w == 3, sampleRtFiltered): xy the footprint of one target
                           // PS2 pixel in source texels (the tent's half-width), zw the source's size in texels (clamp)
    float4 filterDest;     // a filtered read: xy the target's own scale (target pixels per PS2 pixel); z cutout minA; w shadow z-bias
    float4 dstScale;       // [gta-recomp][sa] xy: target pixels per PS2 pixel; z: hardware sampler LOD bias (TEX1)
    float4 jitter;         // xy: the frame's sub-pixel offset for FSR 3.1 / 4.1, PS2 pixels (0 without them)
};

struct VSIn
{
    float3 pos : POSITION;  // PS2 pixels; depth 0..1
    float3 stq : TEXCOORD0; // STQ, or U/V texels with q = 1 (FST)
    float4 col : COLOR0;
    float fog : TEXCOORD1;  // 0..1 (1 = no fog)
};

struct VSOut
{
    float4 pos : SV_Position;
    float3 stq : TEXCOORD0;
    float4 col : COLOR0;
    nointerpolation float4 colFlat : COLOR1; // the recorder gives flat primitives one colour on every vertex
    float fog : TEXCOORD1;
    float wClip : TEXCOORD2;         // screen-space linear weight for col / fog (avoids noperspective across pos.w <= 0)
    float2 clip : SV_ClipDistance0; // native draws: the PS2 clip test's near / far planes
#if BINDLESS_WORLD
    nointerpolation uint chunkId : TEXCOORD3;
#endif
#if VCS_SPIRV
    [[vk::builtin("PointSize")]] float psize : PSIZE; // Vulkan points need one (D3D11's are always 1 pixel)
#endif
};

VSOut vs_main(VSIn i)
{
    VSOut o;
    const float2 p = (i.pos.xy + rtOrigin.z + jitter.xy) / targetRtFix.xy;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, saturate(i.pos.z + filterDest.w), 1.0);
    o.stq = i.stq;
    o.col = i.col;
    o.colFlat = i.col;
    o.fog = i.fog;
    o.wClip = 1.0;
    o.clip = float2(1.0, 1.0);
#if VCS_SPIRV
    o.psize = 1.0;
#endif
    return o;
}

// Native draws (packet-level HLE, docs/NATIVE_RENDERER.md stage 4+): the VU1 work on the GPU. One constant block
// for every kind; nat[31] = GS XYOFFSET in pixels (xy), Z format scale (z), filled by the renderer.
cbuffer Native : register(b1)
{
    float4 nat[32];
};
// VcsWorld: 0-3 GS window matrix rows (scale / offset folded in, VU data 28-31, 42, 43), 4-6 texture matrix rows * 1/255
//   (44-46), 7-9 prelit colour scale / offset / clamp (0x9c-0x9e), 10 fog (x on, y bias, z scale per w; 53),
//   11-14 clip-test matrix rows, folded (24-27)
// VcsLit: 0-3 GS window matrix (28-31), 4-6 texture matrix * 1/255, 7 fog, 8-11 clip-test matrix (24-27),
//   12-14 light direction rows (lanes = lights), 15-18 light colours * material, 19 ambient * material, 20 clamp,
//   21.x material alpha

// Homogeneous clip-space position / STQ / clip planes from GS window position S and clip-test position C,
// parameterized on XYOFFSET.xy + Z scale (no pre-clip divide by S.w or non-linear trunc/min across w <= 0).
void nativePosition(float4 S, float4 C, float3 st, float3 xyOffAndZScale, inout VSOut o)
{
    const float2 off = rtOrigin.z + jitter.xy - xyOffAndZScale.xy;
    const float2 invTarget = 2.0 / targetRtFix.xy;
    const float cx = (S.x + off.x * S.w) * invTarget.x - S.w;
    const float cy = S.w - (S.y + off.y * S.w) * invTarget.y;
    const float cz = S.z * xyOffAndZScale.z;
    o.pos = float4(cx, cy, cz, S.w);
    o.clip = float2(C.z + C.w, C.w - C.z); // the PS2 clip test's near / far planes
    o.stq = st; // un-divided; perspective-correct interpolation restores st across near-clipped edges
    o.wClip = max(S.w, 1.0);
#if VCS_SPIRV
    o.psize = 1.0;
#endif
}

// PS2 GS interpolates Gouraud RGBA and fog linearly in screen space, not perspective-correctly. Weighting linear
// varyings by wClip recovers exact screen-space interpolation for S.w >= 1 without triggering noperspective artifacts
// across SV_ClipDistance0 when S.w <= 0.
void nativeShade(float4 col, float fog, inout VSOut o)
{
    o.col = col * o.wClip;
    o.colFlat = col;
    o.fog = fog * o.wClip;
}

float nativeFog(float4 fog, float w)
{
    float f = 0.0;
    if (fog.x > 0.5)
        f = clamp(fog.z * w + fog.y, 0.0, 255.0);
    return floor(trunc(f * 16.0) / 16.0) / 255.0;
}

struct WorldIn
{
    float3 pos : POSITION;  // VU ITOF0 of the unpacked V3-16 position
    float3 uv : TEXCOORD0;  // ITOF0 of the V2-8 texture coordinate qword (x, y, z lanes)
    uint col : COLOR0;      // the V4-5 colour's expanded bytes
};

#if BINDLESS_WORLD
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
    float4 texScaleFilter; // xy: non-RT replacement tex scale, z: filterDest.z (cutout minA), w: s.fix
    float4 fogColor;
};

StructuredBuffer<GpuChunkMeta> gChunkMeta : register(t8);
StructuredBuffer<GpuWorldConstants> gChunkConsts : register(t9);
Texture2D<float4> gBindlessTextures[4096] : register(t0, space1);
SamplerState gBindlessSamplers[16] : register(s0, space1);

struct WorldArenaIn
{
    float3 pos : POSITION;
    float3 uv : TEXCOORD0;
    uint col : COLOR0;
    uint chunkId : CHUNK_ID;
};
#endif

VSOut evalWorldVertex(WorldIn i, float4 m[4], float4 texm[3], float4 cm[4], float4 cScale, float4 cBias, float4 cClamp,
                      float4 fog, float3 xyOffAndZScale)
{
    VSOut o = (VSOut)0;
    const float4 S = m[0] * i.pos.x + m[1] * i.pos.y + m[2] * i.pos.z + m[3];
    const float4 C = cm[0] * i.pos.x + cm[1] * i.pos.y + cm[2] * i.pos.z + cm[3];
    nativePosition(S, C, texm[0].xyz * i.uv.x + texm[1].xyz * i.uv.y + texm[2].xyz * i.uv.z, xyOffAndZScale, o);
    const float4 c = float4(i.col & 0xFF, (i.col >> 8) & 0xFF, (i.col >> 16) & 0xFF, i.col >> 24);
    nativeShade(trunc(min(cBias + cScale * c, cClamp)) / 255.0, nativeFog(fog, S.w), o);
    return o;
}

// VCS prelit world (VU1 0x0030 with stages 0x0da / 0x4e0 / 0x2b6): see docs/game-internals.md
VSOut vs_world(WorldIn i)
{
    float4 m[4] = {nat[0], nat[1], nat[2], nat[3]};
    float4 texm[3] = {nat[4], nat[5], nat[6]};
    float4 cm[4] = {nat[11], nat[12], nat[13], nat[14]};
    return evalWorldVertex(i, m, texm, cm, nat[7], nat[8], nat[9], nat[10], nat[31].xyz);
}

#if BINDLESS_WORLD
VSOut vs_world_arena(WorldArenaIn i)
{
    const GpuWorldConstants wc = gChunkConsts[i.chunkId];
    WorldIn w;
    w.pos = i.pos;
    w.uv = i.uv;
    w.col = i.col;
    float4 m[4] = {wc.nat[0], wc.nat[1], wc.nat[2], wc.nat[3]};
    float4 texm[3] = {wc.nat[4], wc.nat[5], wc.nat[6]};
    float4 cm[4] = {wc.nat[11], wc.nat[12], wc.nat[13], wc.nat[14]};
    VSOut o = evalWorldVertex(w, m, texm, cm, wc.nat[7], wc.nat[8], wc.nat[9], wc.nat[10], wc.nat31.xyz);
    o.chunkId = i.chunkId;
    return o;
}
#endif

struct LitIn
{
    float3 pos : POSITION;   // skinned position (the VU's stage 0x5a5 output)
    float3 uv : TEXCOORD0;   // ITOF0 of the V2-8 texture coordinate qword
    float3 nrm : NORMAL;     // skinned normal
};

// VCS lit / skinned models (VU1 0x0030 with stages 0x5a5 / 0x0da / 0x4ff / 0x2b6): see docs/game-internals.md.
// m: the GS window matrix rows, c: the clip-test matrix rows, l: the light direction rows (nat 0-3, 8-11, 12-14)
VSOut litVertex(LitIn i, float4 m[4], float4 c4[4], float4 l[3])
{
    VSOut o = (VSOut)0;
    const float4 S = m[0] * i.pos.x + m[1] * i.pos.y + m[2] * i.pos.z + m[3];
    const float4 C = c4[0] * i.pos.x + c4[1] * i.pos.y + c4[2] * i.pos.z + c4[3];
    nativePosition(S, C, nat[4].xyz * i.uv.x + nat[5].xyz * i.uv.y + nat[6].xyz * i.uv.z, nat[31].xyz, o);
    const float4 d = max(l[0] * i.nrm.x + l[1] * i.nrm.y + l[2] * i.nrm.z, 0.0);
    const float4 c = trunc(min(nat[20], nat[15] * d.x + nat[16] * d.y + nat[17] * d.z + nat[18] * d.w + nat[19]));
    nativeShade(float4(c.rgb, nat[21].x) / 255.0, nativeFog(nat[7], S.w), o);
    return o;
}

VSOut vs_lit(LitIn i)
{
    float4 m[4] = {nat[0], nat[1], nat[2], nat[3]};
    float4 c[4] = {nat[8], nat[9], nat[10], nat[11]};
    float4 l[3] = {nat[12], nat[13], nat[14]};
    return litVertex(i, m, c, l);
}

// Instanced (the distant proxies, DISTANT_LIFE.md): one draw of a template's part for many proxies. Per instance the 11
// rows that differ - window matrix, clip-test matrix, light directions - in that order; the rest from nat.
#define VCS_LIT_INSTANCES 64
cbuffer NativeInstances : register(b2)
{
    float4 inst[VCS_LIT_INSTANCES * 11];
};

VSOut vs_lit_inst(LitIn i, uint id : SV_InstanceID)
{
    const uint b = id * 11;
    float4 m[4] = {inst[b], inst[b + 1], inst[b + 2], inst[b + 3]};
    float4 c[4] = {inst[b + 4], inst[b + 5], inst[b + 6], inst[b + 7]};
    float4 l[3] = {inst[b + 8], inst[b + 9], inst[b + 10]};
    return litVertex(i, m, c, l);
}

struct SkinnedIn
{
    float3 pos : POSITION;
    float3 uv : TEXCOORD0;
    float3 nrm : NORMAL;
    float4 weights : TEXCOORD1;
    uint bones : TEXCOORD2;
};

VSOut vs_skinned(SkinnedIn i)
{
    const uint b0 = i.bones & 0xFFu;
    const uint b1 = (i.bones >> 8) & 0xFFu;
    const uint b2 = (i.bones >> 16) & 0xFFu;
    const uint b3 = (i.bones >> 24) & 0xFFu;

    const float4 r0_0 = inst[b0 * 4u + 0u];
    const float4 r0_1 = inst[b0 * 4u + 1u];
    const float4 r0_2 = inst[b0 * 4u + 2u];
    const float4 r0_3 = inst[b0 * 4u + 3u];

    const float3 t0 = r0_0.xyz * i.pos.x + r0_1.xyz * i.pos.y + r0_2.xyz * i.pos.z + r0_3.xyz;
    const float3 t1 = inst[b1 * 4u + 0u].xyz * i.pos.x + inst[b1 * 4u + 1u].xyz * i.pos.y + inst[b1 * 4u + 2u].xyz * i.pos.z + inst[b1 * 4u + 3u].xyz;
    const float3 t2 = inst[b2 * 4u + 0u].xyz * i.pos.x + inst[b2 * 4u + 1u].xyz * i.pos.y + inst[b2 * 4u + 2u].xyz * i.pos.z + inst[b2 * 4u + 3u].xyz;
    const float3 t3 = inst[b3 * 4u + 0u].xyz * i.pos.x + inst[b3 * 4u + 1u].xyz * i.pos.y + inst[b3 * 4u + 2u].xyz * i.pos.z + inst[b3 * 4u + 3u].xyz;

    LitIn li;
    li.pos = t0 * i.weights.x + t1 * i.weights.y + t2 * i.weights.z + t3 * i.weights.w;
    li.uv = i.uv;
    li.nrm = r0_0.xyz * i.nrm.x + r0_1.xyz * i.nrm.y + r0_2.xyz * i.nrm.z;

    float4 m[4] = {nat[0], nat[1], nat[2], nat[3]};
    float4 c[4] = {nat[8], nat[9], nat[10], nat[11]};
    float4 l[3] = {nat[12], nat[13], nat[14]};
    return litVertex(li, m, c, l);
}

Texture2D<float4> tex : register(t0);
SamplerState hwSampler : register(s0); // anisotropic filtering (linearIipFgeAte.x == 2); the gather path's wrapping (3)

struct PsDrawParams
{
    int4 tmeTfxTccFst;
    int4 linearIipFgeAte;
    int4 atstArefAfailRt;
    int4 texSizeWrap;
    int4 region;
    int4 blendCPremul;
    float2 rtScale;
    float2 rtOriginXY;
    float rtFix;
    float filterDestZ;
    float mipBias;
    float3 fogColorRgb;
#if BINDLESS_WORLD
    uint texSlot;
    uint samplerSlot;
#endif
};

float4 gsTexLoad(PsDrawParams p, int3 coord)
{
#if BINDLESS_WORLD
    return gBindlessTextures[NURI(p.texSlot)].Load(coord);
#else
    return tex.Load(coord);
#endif
}

float4 gsTexSample(PsDrawParams p, float2 uvNorm)
{
#if BINDLESS_WORLD
    return gBindlessTextures[NURI(p.texSlot)].SampleBias(gBindlessSamplers[NURI(p.samplerSlot)], uvNorm, p.mipBias);
#else
    return tex.SampleBias(hwSampler, uvNorm, p.mipBias);
#endif
}

float4 gsTexSampleGrad(PsDrawParams p, float2 uvNorm, float2 ddxUv, float2 ddyUv)
{
#if BINDLESS_WORLD
    return gBindlessTextures[NURI(p.texSlot)].SampleGrad(gBindlessSamplers[NURI(p.samplerSlot)], uvNorm, ddxUv, ddyUv);
#else
    return tex.SampleGrad(hwSampler, uvNorm, ddxUv, ddyUv);
#endif
}

void gsTexGather(PsDrawParams p, float2 uvNorm, out float4 gr, out float4 gg, out float4 gb, out float4 ga)
{
#if BINDLESS_WORLD
    gr = gBindlessTextures[NURI(p.texSlot)].GatherRed(gBindlessSamplers[NURI(p.samplerSlot)], uvNorm);
    gg = gBindlessTextures[NURI(p.texSlot)].GatherGreen(gBindlessSamplers[NURI(p.samplerSlot)], uvNorm);
    gb = gBindlessTextures[NURI(p.texSlot)].GatherBlue(gBindlessSamplers[NURI(p.samplerSlot)], uvNorm);
    ga = gBindlessTextures[NURI(p.texSlot)].GatherAlpha(gBindlessSamplers[NURI(p.samplerSlot)], uvNorm);
#else
    gr = tex.GatherRed(hwSampler, uvNorm);
    gg = tex.GatherGreen(hwSampler, uvNorm);
    gb = tex.GatherBlue(hwSampler, uvNorm);
    ga = tex.GatherAlpha(hwSampler, uvNorm);
#endif
}

int wrapc(int c, int size, int mode, int mn, int mx)
{
    int r = (c & mn) | mx;                       // REGION_REPEAT
    // REPEAT. GS sizes are powers of two: a mask, the same result as the modulo for every c; native effect buffers need
    // not be. The modulo is two integer divisions per coordinate and tap (~2 ms of the helicopter's dust at 3x,
    // docs/PERFORMANCE.md section 15)
    [branch] if (mode == 0)
    {
        [branch] if ((size & (size - 1)) == 0) r = c & (size - 1);
        else r = ((c % size) + size) % size;
    }
    else if (mode == 1) r = clamp(c, 0, size - 1); // CLAMP
    else if (mode == 2) r = clamp(c, mn, mx);    // REGION_CLAMP
    return r;
}

float4 fetchTexel(PsDrawParams p, int2 t)
{
    t.x = wrapc(t.x, p.texSizeWrap.x, p.texSizeWrap.z, p.region.x, p.region.y);
    t.y = wrapc(t.y, p.texSizeWrap.y, p.texSizeWrap.w, p.region.z, p.region.w);
    int2 at = t;
    if (p.atstArefAfailRt.w == 1)
        at = int2((float2(t) + p.rtOriginXY + 0.5) * p.rtScale);
    return gsTexLoad(p, int3(at, 0)) * 255.0;
}

// A render target read 1:1 (a copy of the picture, texture texel = target pixel; atstArefAfailRt.w == 2): sampled at the
// target's own resolution instead of once per PS2 texel, so a copy keeps the internal resolution. The wrap / clamp
// still works on PS2 texels (a clamped coordinate takes the nearest sample inside the allowed texel). At scale 1 this
// fetches the same texels as fetchTexel.
// Texture packs use this path too: GS coordinates/wrap stay original, scale maps to the replacement's actual pixels.
float4 fetchRtFull(PsDrawParams p, int2 c)
{
    const float2 s = p.rtScale;
    const int2 t = int2(floor((float2(c) + 0.5) / s - p.rtOriginXY));
    int2 w;
    w.x = wrapc(t.x, p.texSizeWrap.x, p.texSizeWrap.z, p.region.x, p.region.y);
    w.y = wrapc(t.y, p.texSizeWrap.y, p.texSizeWrap.w, p.region.z, p.region.w);
    // the target pixels of texel w (non-integer scales: the native frame)
    const int2 lo = int2(ceil((float2(w) + p.rtOriginXY) * s - 0.5));
    const int2 hi = int2(ceil((float2(w) + p.rtOriginXY + 1.0) * s - 0.5)) - 1;
    const int2 at = clamp(c, lo, max(lo, hi));
    return gsTexLoad(p, int3(at, 0)) * 255.0;
}

float4 sampleRtFull(PsDrawParams p, float2 uv)
{
    const float2 h = (uv + p.rtOriginXY) * p.rtScale; // target texels
    [branch] if (p.linearIipFgeAte.x == 0)
        return fetchRtFull(p, int2(floor(h)));
    const float2 p01 = h - 0.5;
    const int2 i = int2(floor(p01));
    const float2 f = p01 - float2(i);
    const float4 c00 = fetchRtFull(p, i), c10 = fetchRtFull(p, i + int2(1, 0));
    const float4 c01 = fetchRtFull(p, i + int2(0, 1)), c11 = fetchRtFull(p, i + int2(1, 1));
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}

static bool g_gatherMismatch = false; // PS2X_HW_GATHER=verify (sampleTex mode 4)

// The GS's bilinear (its texels, its weights) with the 2x2 texels fetched by Gather (linearIipFgeAte.x 3 / 4): a
// power-of-two texture with plain REPEAT / CLAMP wrapping, bound with a nearest sampler of the same wrapping (gs_hw.cpp
// m_gatherSampler). The top-left texel is wrapped / clamped here, so the gather point is a texel corner inside the
// texture, where the hardware's footprint is exact; the right / bottom neighbour wraps or clamps in the sampler. The
// same values as fetchTexel's four loads, without their per-tap wrap arithmetic (the helicopter's dust: ~60 screens of
// textured overdraw a frame, docs/game-internals.md 6j).
float4 sampleGather(PsDrawParams p, float2 uv)
{
    const float2 pt = uv - 0.5;
    const int2 i = int2(floor(pt));
    const float2 f = pt - floor(pt);
    const int2 size = p.texSizeWrap.xy;
    int2 w;
    w.x = p.texSizeWrap.z == 0 ? (i.x & (size.x - 1)) : clamp(i.x, -1, size.x - 1);
    w.y = p.texSizeWrap.w == 0 ? (i.y & (size.y - 1)) : clamp(i.y, -1, size.y - 1);
    const float2 at = (float2(w) + 1.0) / float2(size);
    // Gather order: x (u0, v1), y (u1, v1), z (u1, v0), w (u0, v0)
    float4 gr, gg, gb, ga;
    gsTexGather(p, at, gr, gg, gb, ga);
    const float4 c00 = float4(gr.w, gg.w, gb.w, ga.w) * 255.0, c10 = float4(gr.z, gg.z, gb.z, ga.z) * 255.0;
    const float4 c01 = float4(gr.x, gg.x, gb.x, ga.x) * 255.0, c11 = float4(gr.y, gg.y, gb.y, ga.y) * 255.0;
#if SAMPLE_MODE == 0
    // mode 4 (PS2X_HW_GATHER=verify, the full shader): the four loads as well; a texel that differs paints the pixel magenta
    [branch] if (p.linearIipFgeAte.x == 4)
        g_gatherMismatch = any(c00 != fetchTexel(p, i)) || any(c10 != fetchTexel(p, i + int2(1, 0))) ||
                           any(c01 != fetchTexel(p, i + int2(0, 1))) || any(c11 != fetchTexel(p, i + int2(1, 1)));
#endif
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}

// the GS's bilinear by four loads (the wrap worked out per tap: region modes, render targets read per PS2 texel)
float4 sampleBilinear(PsDrawParams p, float2 uv)
{
    const float2 pt = uv - 0.5;
    const int2 i = int2(floor(pt));
    const float2 f = pt - float2(i);
    const float4 c00 = fetchTexel(p, i), c10 = fetchTexel(p, i + int2(1, 0));
    const float4 c01 = fetchTexel(p, i + int2(0, 1)), c11 = fetchTexel(p, i + int2(1, 1));
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}

// A filtered read of a render target (atstArefAfailRt.w == 3): the reflection map's copy of the frame with "Car
// reflections: Smooth" (gs_hw.cpp gsHwSetTargetFilter). Instead of the GS's four taps out of the ~5 x 3.5 frame pixels
// a map texel stands for, a tent filter over the texel's footprint and its neighbours' (half-width filterSize.xy,
// source texels) at the source's own resolution: a car panel's reflection, one map texel, follows the picture smoothly
// as the camera moves instead of jumping with whatever single pixel lands on the tap (docs/game-internals.md 6g). At
// most 16 taps per axis (every pixel up to ~1440p, a stride above).
// Only the target pixels that are ever read get the filter: the paint reads the map one target pixel per PS2 texel
// (fetchTexel: the pixel at the texel's centre), so a map drawn above 1x has ~16k such pixels of its 100k+; the others
// take the GS's four taps (filterDest.xy: the target's own scale). Filtering all of them cost ~1.1 ms per copy at 4x3
// (GTX 1080 Ti), this ~0.2 ms (the GS's own read: 0.04).
static float2 g_pixel; // SV_Position of the pixel being shaded (ps_main)

#if !BINDLESS_WORLD
float4 sampleRtFiltered(PsDrawParams p, float2 uv)
{
    const float2 ds = max(filterDest.xy, 1.0);
    const float2 P = floor(g_pixel);
    const float2 t = floor((P + 0.5) / ds); // the PS2 texel this target pixel is in
    [branch] if (any(floor((t + 0.5) * ds) != P))
        return sampleBilinear(p, uv); // not the pixel a texel read takes
    const float2 s = p.rtScale;
    const float2 halfSize = max(filterSize.xy, 0.5);
    uint tw, th;
    tex.GetDimensions(tw, th);
    const int2 maxPx = min(int2(tw, th), int2(ceil(filterSize.zw * s))) - 1;
    const int2 p0 = clamp(int2(ceil((uv - halfSize + p.rtOriginXY) * s - 0.5)), int2(0, 0), maxPx);
    const int2 p1 = clamp(int2(floor((uv + halfSize + p.rtOriginXY) * s - 0.5)), p0, maxPx);
    const int2 step = max(int2(1, 1), (p1 - p0 + 16) / 16);
    float4 sum = 0.0;
    float weights = 0.0;
    [loop] for (int y = p0.y; y <= p1.y; y += step.y)
    {
        const float wy = max(0.0, 1.0 - abs((float(y) + 0.5) / s.y - p.rtOriginXY.y - uv.y) / halfSize.y);
        [loop] for (int x = p0.x; x <= p1.x; x += step.x)
        {
            const float w = wy * max(0.0, 1.0 - abs((float(x) + 0.5) / s.x - p.rtOriginXY.x - uv.x) / halfSize.x);
            sum += tex.Load(int3(x, y, 0)) * w;
            weights += w;
        }
    }
    return weights > 0.0 ? sum * (255.0 / weights) : fetchTexel(p, int2(floor(uv)));
}
#endif

// Procedural stochastic texture tiling (Deliot & Heitz 2019 / SkyGfx Extended): eliminates repeating grid patterns on
// stationary repeating terrain surfaces (grass, sand, dirt, concrete, asphalt) via an equilateral simplex triangle grid
// with per-vertex pseudo-random UV offsets and pre-offset screen gradients to keep mipmap selection seamless.
float2 stochasticHash2(float2 p)
{
    return frac(sin(float2(dot(p, float2(127.1, 311.7)), dot(p, float2(269.5, 183.3)))) * 43758.5453);
}

float4 sampleStochastic(PsDrawParams p, float2 uv)
{
    const float2 texUV = uv / float2(p.texSizeWrap.xy);
    const float2 duvDx = ddx(texUV);
    const float2 duvDy = ddy(texUV);
    // 3.464101615 = 2 * sqrt(3): ~3.46 simplex cells per texture repeat, skewed to unit triangles split along fx + fy = 1.
    const float2 scaled = texUV * 3.464101615;
    const float2 s = float2(scaled.x - 0.577350269 * scaled.y, 1.154700538 * scaled.y);
    const float2 i = floor(s);
    const float2 f = frac(s);
    float2 v1, v2, v3;
    float3 w;
    if (f.x + f.y >= 1.0)
    {
        v1 = i + float2(1.0, 1.0);
        v2 = i + float2(1.0, 0.0);
        v3 = i + float2(0.0, 1.0);
        w = float3(f.x + f.y - 1.0, 1.0 - f.y, 1.0 - f.x);
    }
    else
    {
        v1 = i;
        v2 = i + float2(1.0, 0.0);
        v3 = i + float2(0.0, 1.0);
        w = float3(1.0 - f.x - f.y, f.x, f.y);
    }
    w = w * w;
    w /= (w.x + w.y + w.z);
    const float4 c1 = gsTexSampleGrad(p, texUV + stochasticHash2(v1), duvDx, duvDy);
    const float4 c2 = gsTexSampleGrad(p, texUV + stochasticHash2(v2), duvDx, duvDy);
    const float4 c3 = gsTexSampleGrad(p, texUV + stochasticHash2(v3), duvDx, duvDy);
    return (c1 * w.x + c2 * w.y + c3 * w.z) * 255.0;
}

float4 sampleTex(PsDrawParams p, float2 uv)
{
#if SAMPLE_MODE == 2
    return fetchTexel(p, int2(floor(uv)));
#elif SAMPLE_MODE == 3
    return sampleBilinear(p, uv);
#elif SAMPLE_MODE == 4
    return gsTexSample(p, uv / float2(p.texSizeWrap.xy)) * 255.0;
#elif SAMPLE_MODE == 5
    return sampleGather(p, uv);
#elif SAMPLE_MODE == 6
    return sampleRtFull(p, uv);
#elif SAMPLE_MODE == 7
    return sampleStochastic(p, uv);
#else
    float4 r;
    [branch] if (p.atstArefAfailRt.w == 2)
    {
        r = sampleRtFull(p, uv);
    }
#if !BINDLESS_WORLD
    else if (p.atstArefAfailRt.w == 3)
    {
        r = sampleRtFiltered(p, uv); // only the full shader (SAMPLE_MODE 0) has it: drawSampleMode picks that one
    }
#endif
    else if (p.linearIipFgeAte.x == 5)
    {
        r = sampleStochastic(p, uv);
    }
    else if (p.linearIipFgeAte.x == 2)
    {
        // a game texture with plain wrapping, sampled by the hardware (trilinear, anisotropic); the option
        r = gsTexSample(p, uv / float2(p.texSizeWrap.xy)) * 255.0;
    }
    else if (p.linearIipFgeAte.x >= 3)
    {
        r = sampleGather(p, uv);
    }
    else if (p.linearIipFgeAte.x == 0)
    {
        r = fetchTexel(p, int2(floor(uv)));
    }
    else
    {
        r = sampleBilinear(p, uv);
    }
    return r;
#endif
}

struct PSOut
{
    float4 color : SV_Target0;
#if DUAL_SOURCE == 1
    float4 blend : SV_Target1;
#endif
#if SHADER_DEPTH
    float depth : SV_Depth;
#endif
};

PSOut shadePixel(VSOut i, PsDrawParams p)
{
    PSOut o;
    g_pixel = i.pos.xy;
    // GS Z is Z24/Z32 / 2^n: written directly (going through GL's NDC rounded near values and collapsed far ones; with
    // D3D / Vulkan's 0..1 depth the rasterised value is the same: SHADER_DEPTH 0)
#if SHADER_DEPTH
    o.depth = i.pos.z;
#endif
    const float invW = 1.0 / max(i.wClip, 1e-6);
    const float4 vc = floor((p.linearIipFgeAte.y == 1 ? i.col * invW : i.colFlat) * 255.0 + 0.5);
    float4 c = vc;
#if SAMPLE_MODE != 1
    if (p.tmeTfxTccFst.x == 1)
    {
        const float2 uv = (p.tmeTfxTccFst.w == 1) ? i.stq.xy : (i.stq.xy / i.stq.z) * float2(p.texSizeWrap.xy);
        const float4 t = sampleTex(p, uv);
        const int tfx = p.tmeTfxTccFst.y;
        const bool tcc = p.tmeTfxTccFst.z == 1;
        if (tfx == 0) { c.rgb = t.rgb * vc.rgb / 128.0; c.a = tcc ? t.a * vc.a / 128.0 : vc.a; }
        else if (tfx == 1) { c.rgb = t.rgb; c.a = tcc ? t.a : vc.a; }
        else if (tfx == 2) { c.rgb = t.rgb * vc.rgb / 128.0 + vc.a; c.a = tcc ? t.a + vc.a : vc.a; }
        else { c.rgb = t.rgb * vc.rgb / 128.0 + vc.a; c.a = tcc ? t.a : vc.a; }
    }
#endif
    c = clamp(floor(c), 0.0, 255.0);
    if (p.linearIipFgeAte.z == 1)
    {
        const float f = floor(i.fog * invW * 255.0 + 0.5);
        c.rgb = floor((c.rgb * f + p.fogColorRgb * (255.0 - f)) / 255.0);
    }
    bool passed = true;
    if (p.linearIipFgeAte.w == 1)
    {
        const float a = c.a, r = float(p.atstArefAfailRt.y);
        const int atst = p.atstArefAfailRt.x;
        if (atst == 0) passed = false;
        else if (atst == 2) passed = a < r;
        else if (atst == 3) passed = a <= r;
        else if (atst == 4) passed = a == r;
        else if (atst == 5) passed = a >= r;
        else if (atst == 6) passed = a > r;
        else if (atst == 7) passed = a != r;
    }
    if (p.atstArefAfailRt.z == 0 && !passed) discard;
    if (p.atstArefAfailRt.z == 1 && (passed || (p.linearIipFgeAte.w == 1 && c.a < p.filterDestZ))) discard;
    const int bc = p.blendCPremul.x;
    const float cf = (bc == 0) ? c.a / 128.0 : ((bc == 2) ? p.rtFix / 128.0 : 1.0);
    float3 rgb = c.rgb;
    if (p.blendCPremul.y == 1) rgb *= cf;
    else if (p.blendCPremul.y == 2) rgb *= (1.0 + cf);
    else if (p.blendCPremul.y == 3) rgb = cf * 255.0; // [sa] Cd*(1+C) with source factor DstColor
    else if (p.blendCPremul.y == 4) rgb *= cf / (1.0 + cf); // [sa] (Cd-Cs)*C + Cd first pass (VCS_DARKEN_EXACT>=2)
    else if (p.blendCPremul.y == 5) rgb = cf * 2.0 * rgb; // [sa] VCS_GRAIN_BLEND=4
    o.color = float4(rgb / 255.0, c.a / 255.0);
    if (g_gatherMismatch)
        o.color = float4(1.0, 0.0, 1.0, 1.0);
#if DUAL_SOURCE == 1
    o.blend = min(cf, 1.0).xxxx;
#elif DUAL_SOURCE == 2
    o.color.a = min(cf, 1.0);
#endif
    return o;
}

PSOut ps_main(VSOut i)
{
    PsDrawParams p;
    p.tmeTfxTccFst = tmeTfxTccFst;
    p.linearIipFgeAte = linearIipFgeAte;
    p.atstArefAfailRt = atstArefAfailRt;
    p.texSizeWrap = texSizeWrap;
    p.region = region;
    p.blendCPremul = blendCPremul;
    p.rtScale = float2(targetRtFix.z, rtOrigin.w);
    p.rtOriginXY = rtOrigin.xy;
    p.rtFix = targetRtFix.w;
    p.filterDestZ = filterDest.z;
    p.mipBias = dstScale.z;
    p.fogColorRgb = fogColor.rgb;
#if BINDLESS_WORLD
    p.texSlot = 0u;
    p.samplerSlot = 0u;
#endif
    return shadePixel(i, p);
}

#if BINDLESS_WORLD
PSOut ps_world_arena(VSOut i)
{
    const GpuWorldConstants wc = gChunkConsts[i.chunkId];
    PsDrawParams p;
    p.tmeTfxTccFst = wc.tmeTfxTccFst;
    p.linearIipFgeAte = wc.linearIipFgeAte;
    p.atstArefAfailRt = wc.atstArefAfailRt;
    p.texSizeWrap = wc.texSizeWrap;
    p.region = wc.region;
    p.blendCPremul = wc.blendCPremul;
    p.rtScale = wc.texScaleFilter.xy;
    p.rtOriginXY = float2(0.0, 0.0);
    p.rtFix = wc.texScaleFilter.w;
    p.filterDestZ = wc.texScaleFilter.z;
    p.mipBias = wc.fogColor.w;
    p.fogColorRgb = wc.fogColor.rgb;
#if SAMPLE_MODE == 1
    p.texSlot = 0u;
    p.samplerSlot = 0u;
#else
    const GpuChunkMeta cm = gChunkMeta[i.chunkId];
    p.texSlot = cm.texSlot;
    p.samplerSlot = cm.samplerSlot;
#endif
    return shadePixel(i, p);
}
#endif
