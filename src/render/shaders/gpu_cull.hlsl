// Two-pass Reversed-Z Frustum + Hi-Z occlusion culling over WorldArena chunks.
// Matches nativePosition() in gs_draw.hlsl verbatim and outputs portable 20-byte
// DrawIndexedArguments (startInstanceLocation -> Stream 1 CHUNK_ID).

struct GpuDrawIndexedArgs
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int  baseVertex;
    uint startInstance;
};

struct GpuChunkMeta
{
    float4 boundingSphere;
    float3 aabbMin;
    uint   texSlot;
    float3 aabbMax;
    uint   samplerSlot;
    uint   firstIndex;
    uint   indexCount;
    int    baseVertex;
    uint   flags;
};

struct GpuWorldConstants
{
    float4 nat[15];
    float4 nat31;
    int4   tmeTfxTccFst;
    int4   linearIipFgeAte;
    int4   atstArefAfailRt;
    int4   texSizeWrap;
    int4   region;
    int4   blendCPremul;
    float4 texScaleFilter;
    float4 fogColor;
};

struct GpuCullCandidate
{
    uint chunkId;
    uint visSlot;
    uint bucketId;
    uint flags;
};

cbuffer CullParams : register(b0, space0)
{
    float4 screenParams;      // xy: targetW/H (PS2 coords), z: pixelCentreOffset, w: draw cb padding unused
    float4 hizDims;           // x: hizW, y: hizH, z: maxMip, w: depthBias
    uint4  counts;            // x: candCount, y: retryCapacity, z: flags (bit0=hiZ, bit1=bypassHist, bit2=freeze, bit3=singlePassHiZ), w: bucketCount
    uint4  bucketArgBase[4];  // up to 16 buckets: starting slot in gIndirectArgs & gVisibleChunkIds
};

Texture2D<float> gHiZTex : register(t0, space0);
SamplerState gPointSampler : register(s0, space0);

StructuredBuffer<GpuChunkMeta> gChunkMeta : register(t8, space0);
StructuredBuffer<GpuWorldConstants> gChunkConsts : register(t9, space0);
StructuredBuffer<GpuCullCandidate> gCandidates : register(t10, space0);
// Pass 1: RO gVisHistory; Pass 2: RO gRetryList ([0]=count,[1..]=candIdx); UpdateVis: RO gPass1List ([0]=count,[1..]=candIdx)
StructuredBuffer<uint> gAuxRoBuf : register(t11, space0);

RWStructuredBuffer<GpuDrawIndexedArgs> gIndirectArgs : register(u0, space0);
RWStructuredBuffer<uint> gBucketCounts : register(u1, space0);
RWStructuredBuffer<uint> gVisibleChunkIds : register(u2, space0);
// Pass 1: RW gRetryList (or when singlePassHiZ=0 in Pass 1); Pass 2 & UpdateVis: RW gVisHistory
RWStructuredBuffer<uint> gAuxRwBuf : register(u3, space0);

uint getBucketBase(uint b)
{
    return bucketArgBase[b >> 2u][b & 3u];
}

void emitIndirectDraw(GpuCullCandidate cand, GpuChunkMeta cm)
{
    const uint b = min(cand.bucketId, 15u);
    uint localSlot = 0u;
    InterlockedAdd(gBucketCounts[b], 1u, localSlot);
    const uint outSlot = getBucketBase(b) + localSlot;

    GpuDrawIndexedArgs cmd;
    cmd.indexCount = cm.indexCount;
    cmd.instanceCount = 1u;
    cmd.firstIndex = cm.firstIndex;
    cmd.baseVertex = cm.baseVertex;
    cmd.startInstance = outSlot;
    gIndirectArgs[outSlot] = cmd;
    gVisibleChunkIds[outSlot] = cand.chunkId;
}

void evalChunkScreenBounds(GpuChunkMeta cm, GpuWorldConstants wc,
                           out float2 uvMin, out float2 uvMax, out float zNear,
                           out bool inFrustum, out bool touchesNear)
{
    const float2 off = screenParams.z - wc.nat31.xy;
    const float2 invTarget = 2.0 / max(screenParams.xy, float2(1.0, 1.0));
    const float zScale = wc.nat31.z;

    bool allNearOut = true;
    bool allFarOut = true;
    bool allPosW = true;
    bool allLeft = true;
    bool allRight = true;
    bool allBottom = true;
    bool allTop = true;
    bool anyNearCut = false;

    uvMin = float2(1.0, 1.0);
    uvMax = float2(0.0, 0.0);
    zNear = 0.0;

    [unroll] for (uint ci = 0u; ci < 8u; ++ci)
    {
        const float3 p = float3(
            (ci & 1u) ? cm.aabbMax.x : cm.aabbMin.x,
            (ci & 2u) ? cm.aabbMax.y : cm.aabbMin.y,
            (ci & 4u) ? cm.aabbMax.z : cm.aabbMin.z
        );
        const float4 S = wc.nat[0] * p.x + wc.nat[1] * p.y + wc.nat[2] * p.z + wc.nat[3];
        const float4 C = wc.nat[11] * p.x + wc.nat[12] * p.y + wc.nat[13] * p.z + wc.nat[14];
        const float cx = (S.x + off.x * S.w) * invTarget.x - S.w;
        const float cy = S.w - (S.y + off.y * S.w) * invTarget.y;
        const float cz = S.z * zScale;
        const float cw = S.w;

        const float cNear = C.z + C.w;
        const float cFar = C.w - C.z;
        allNearOut = allNearOut && (cNear < 0.0);
        allFarOut = allFarOut && (cFar < 0.0);

        if (cw <= 0.0 || cNear <= 0.0)
            anyNearCut = true;
        if (cw <= 0.0)
            allPosW = false;

        allLeft = allLeft && (cx < -cw);
        allRight = allRight && (cx > cw);
        allBottom = allBottom && (cy < -cw);
        allTop = allTop && (cy > cw);

        if (cw > 1e-6)
        {
            const float invW = 1.0 / cw;
            const float u = saturate(cx * invW * 0.5 + 0.5);
            const float v = saturate(0.5 - cy * invW * 0.5);
            uvMin = min(uvMin, float2(u, v));
            uvMax = max(uvMax, float2(u, v));
            zNear = max(zNear, saturate(cz * invW));
        }
    }

    touchesNear = anyNearCut;
    inFrustum = !(allNearOut || allFarOut || (allPosW && (allLeft || allRight || allBottom || allTop)));
}

bool isOccludedHiZ(float2 uvMin, float2 uvMax, float zNear)
{
    const uint2 baseDims = max(uint2(hizDims.xy), uint2(1u, 1u));
    const float2 rectPx = max((uvMax - uvMin) * float2(baseDims), float2(1.0, 1.0));
    const uint maxMip = uint(hizDims.z);
    uint mipU = min(uint(max(ceil(log2(max(rectPx.x, rectPx.y))), 0.0)), maxMip);
    const int2 maxBase = int2(baseDims) - 1;
    const uint2 pMin = uint2(clamp(int2(floor(uvMin * float2(baseDims))), int2(0, 0), maxBase));
    const uint2 pMax = uint2(clamp(int2(floor(uvMax * float2(baseDims))), int2(0, 0), maxBase));
    int2 maxMipCoord = int2(max(baseDims >> uint2(mipU, mipU), uint2(1u, 1u))) - 1;
    int2 tMin = min(int2(pMin >> uint2(mipU, mipU)), maxMipCoord);
    int2 tMax = min(int2(pMax >> uint2(mipU, mipU)), maxMipCoord);
    // Floor-halved non-PoT mips shrink earlier texels' normalized UV span and accumulate tail rows
    // into the final texel; integer Load + a single-step span guard prevents UV-space bleed.
    if ((tMax.x - tMin.x > 1 || tMax.y - tMin.y > 1) && mipU < maxMip)
    {
        ++mipU;
        maxMipCoord = int2(max(baseDims >> uint2(mipU, mipU), uint2(1u, 1u))) - 1;
        tMin = min(int2(pMin >> uint2(mipU, mipU)), maxMipCoord);
        tMax = min(int2(pMax >> uint2(mipU, mipU)), maxMipCoord);
    }
    const float d00 = gHiZTex.Load(int3(tMin.x, tMin.y, int(mipU)));
    const float d10 = gHiZTex.Load(int3(tMax.x, tMin.y, int(mipU)));
    const float d01 = gHiZTex.Load(int3(tMin.x, tMax.y, int(mipU)));
    const float d11 = gHiZTex.Load(int3(tMax.x, tMax.y, int(mipU)));
    const float hizMin = min(min(d00, d10), min(d01, d11));
    return (zNear + hizDims.w) < hizMin;
}

[numthreads(64, 1, 1)]
void cs_cull_pass1(uint3 dtid : SV_DispatchThreadID)
{
    const uint idx = dtid.x;
    if (idx >= counts.x)
        return;

    const GpuCullCandidate cand = gCandidates[idx];
    const GpuChunkMeta cm = gChunkMeta[cand.chunkId];
    const GpuWorldConstants wc = gChunkConsts[cand.chunkId];

    float2 uvMin, uvMax;
    float zNear = 0.0;
    bool inFrustum = true, touchesNear = false;
    evalChunkScreenBounds(cm, wc, uvMin, uvMax, zNear, inFrustum, touchesNear);
    if (!inFrustum)
        return;

    const bool enableHiZ = (counts.z & 1u) != 0u;
    const bool bypassHist = (counts.z & 2u) != 0u;
    const bool freezeMode = (counts.z & 4u) != 0u;
    const bool singlePassHiZ = (counts.z & 8u) != 0u;

    if (singlePassHiZ)
    {
        if (!enableHiZ || touchesNear || !isOccludedHiZ(uvMin, uvMax, zNear))
            emitIndirectDraw(cand, cm);
        return;
    }

    if (!enableHiZ || touchesNear || bypassHist)
    {
        emitIndirectDraw(cand, cm);
        return;
    }

    const uint prevVis = gAuxRoBuf[cand.visSlot];
    if (prevVis != 0u)
    {
        emitIndirectDraw(cand, cm);
        return;
    }

    if (!freezeMode)
    {
        uint retryIdx = 0u;
        InterlockedAdd(gAuxRwBuf[0], 1u, retryIdx);
        if (retryIdx < counts.y)
            gAuxRwBuf[1u + retryIdx] = idx;
    }
}

[numthreads(64, 1, 1)]
void cs_cull_pass2(uint3 dtid : SV_DispatchThreadID)
{
    const uint retryTotal = min(gAuxRoBuf[0], counts.y);
    if (dtid.x >= retryTotal)
        return;

    const uint candIdx = gAuxRoBuf[1u + dtid.x];
    if (candIdx >= counts.x)
        return;

    const GpuCullCandidate cand = gCandidates[candIdx];
    const GpuChunkMeta cm = gChunkMeta[cand.chunkId];
    const GpuWorldConstants wc = gChunkConsts[cand.chunkId];

    float2 uvMin, uvMax;
    float zNear = 0.0;
    bool inFrustum = true, touchesNear = false;
    evalChunkScreenBounds(cm, wc, uvMin, uvMax, zNear, inFrustum, touchesNear);
    if (!inFrustum)
    {
        gAuxRwBuf[cand.visSlot] = 0u;
        return;
    }

    const bool visible = touchesNear || !isOccludedHiZ(uvMin, uvMax, zNear);
    gAuxRwBuf[cand.visSlot] = visible ? 1u : 0u;
    if (visible)
        emitIndirectDraw(cand, cm);
}

[numthreads(64, 1, 1)]
void cs_update_vis(uint3 dtid : SV_DispatchThreadID)
{
    const uint idx = dtid.x;
    if (idx >= counts.x)
        return;

    const GpuCullCandidate cand = gCandidates[idx];
    const GpuChunkMeta cm = gChunkMeta[cand.chunkId];
    const GpuWorldConstants wc = gChunkConsts[cand.chunkId];

    float2 uvMin, uvMax;
    float zNear = 0.0;
    bool inFrustum = true, touchesNear = false;
    evalChunkScreenBounds(cm, wc, uvMin, uvMax, zNear, inFrustum, touchesNear);

    if (!inFrustum)
    {
        gAuxRwBuf[cand.visSlot] = 0u;
        return;
    }

    const bool bypassHist = (counts.z & 2u) != 0u;
    // Update visibility for chunks that either entered Pass 1 (history == 1) or were freshly populated on reset.
    if (bypassHist || gAuxRwBuf[cand.visSlot] != 0u)
    {
        const bool visible = touchesNear || !isOccludedHiZ(uvMin, uvMax, zNear);
        gAuxRwBuf[cand.visSlot] = visible ? 1u : 0u;
    }
}
