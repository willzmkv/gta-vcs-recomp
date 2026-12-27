// Conservative Reversed-Z Hi-Z pyramid builder (D32F -> R32F mip 0 -> min4 mips 1..N).
// Scene depth clears to 0.0f (far) and tests GreaterEqual (1.0f = near). Reducing via min()
// keeps the farthest depth in every tile so foreground edges never cull visible background chunks.

cbuffer HiZParams : register(b0, space0)
{
    uint4 dims; // x: srcWidth, y: srcHeight, z: dstWidth (or rem mips in tail), w: dstHeight
};

Texture2D<float> gSrcTex : register(t0, space0);
Texture2DMS<float> gSrcMsTex : register(t1, space0);
#ifdef VCS_SPIRV
#define HIZ_R32F [[vk::image_format("r32f")]]
#else
#define HIZ_R32F
#endif
HIZ_R32F RWTexture2D<float> gDstTex : register(u8, space0);
HIZ_R32F RWTexture2D<float> gDstTex1 : register(u9, space0);
HIZ_R32F RWTexture2D<float> gDstTex2 : register(u10, space0);
HIZ_R32F RWTexture2D<float> gDstTex3 : register(u11, space0);

float loadMin2x2Tex(uint cw, uint ch, uint nw, uint nh, uint2 xy)
{
    const int2 maxCoord = int2(max(cw, 1u) - 1u, max(ch, 1u) - 1u);
    const int2 p = int2(xy * 2u);
    float d = min(
        min(gSrcTex.Load(int3(min(p + int2(0, 0), maxCoord), 0)),
            gSrcTex.Load(int3(min(p + int2(1, 0), maxCoord), 0))),
        min(gSrcTex.Load(int3(min(p + int2(0, 1), maxCoord), 0)),
            gSrcTex.Load(int3(min(p + int2(1, 1), maxCoord), 0)))
    );
    const bool oddX = (cw & 1u) != 0u && (xy.x + 1u == nw);
    const bool oddY = (ch & 1u) != 0u && (xy.y + 1u == nh);
    if (oddX)
    {
        d = min(d, gSrcTex.Load(int3(min(p + int2(2, 0), maxCoord), 0)));
        d = min(d, gSrcTex.Load(int3(min(p + int2(2, 1), maxCoord), 0)));
    }
    if (oddY)
    {
        d = min(d, gSrcTex.Load(int3(min(p + int2(0, 2), maxCoord), 0)));
        d = min(d, gSrcTex.Load(int3(min(p + int2(1, 2), maxCoord), 0)));
    }
    if (oddX && oddY)
        d = min(d, gSrcTex.Load(int3(min(p + int2(2, 2), maxCoord), 0)));
    return d;
}

float loadMinMsaa(int2 coord, int2 maxCoord, uint samples)
{
    const int2 c = min(coord, maxCoord);
    float d = 1.0;
    [loop] for (uint s = 0u; s < samples; ++s)
        d = min(d, gSrcMsTex.Load(c, s));
    return d;
}

[numthreads(8, 8, 1)]
void cs_hiz_mip0(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dims.z || dtid.y >= dims.w)
        return;
    if (dims.z == dims.x && dims.w == dims.y)
    {
        const int2 maxCoord = int2(max(dims.xy, uint2(1u, 1u)) - 1u);
        gDstTex[dtid.xy] = gSrcTex.Load(int3(min(int2(dtid.xy), maxCoord), 0));
        return;
    }
    gDstTex[dtid.xy] = loadMin2x2Tex(dims.x, dims.y, dims.z, dims.w, dtid.xy);
}

[numthreads(8, 8, 1)]
void cs_hiz_mip0_msaa(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dims.z || dtid.y >= dims.w)
        return;
    uint w = 1u, h = 1u, samples = 1u;
    gSrcMsTex.GetDimensions(w, h, samples);
    const int2 maxCoord = int2(max(w, 1u) - 1u, max(h, 1u) - 1u);
    if (dims.z == dims.x && dims.w == dims.y)
    {
        gDstTex[dtid.xy] = loadMinMsaa(int2(dtid.xy), maxCoord, samples);
        return;
    }
    const int2 p = int2(dtid.xy * 2u);
    float d = min(
        min(loadMinMsaa(p + int2(0, 0), maxCoord, samples),
            loadMinMsaa(p + int2(1, 0), maxCoord, samples)),
        min(loadMinMsaa(p + int2(0, 1), maxCoord, samples),
            loadMinMsaa(p + int2(1, 1), maxCoord, samples))
    );
    const bool oddX = (w & 1u) != 0u && (dtid.x + 1u == dims.z);
    const bool oddY = (h & 1u) != 0u && (dtid.y + 1u == dims.w);
    if (oddX)
    {
        d = min(d, loadMinMsaa(p + int2(2, 0), maxCoord, samples));
        d = min(d, loadMinMsaa(p + int2(2, 1), maxCoord, samples));
    }
    if (oddY)
    {
        d = min(d, loadMinMsaa(p + int2(0, 2), maxCoord, samples));
        d = min(d, loadMinMsaa(p + int2(1, 2), maxCoord, samples));
    }
    if (oddX && oddY)
        d = min(d, loadMinMsaa(p + int2(2, 2), maxCoord, samples));
    gDstTex[dtid.xy] = d;
}

[numthreads(8, 8, 1)]
void cs_hiz_downsample(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dims.z || dtid.y >= dims.w)
        return;
    gDstTex[dtid.xy] = loadMin2x2Tex(dims.x, dims.y, dims.z, dims.w, dtid.xy);
}

// Single-workgroup tail reduction for mw <= 31 && mh <= 31: collapses up to 4 remaining mips into u8..u11 in 1 dispatch.
groupshared float gsHiZTail[16][16];

float reduceLds2x2(uint2 xy, uint cw, uint ch, uint nw, uint nh)
{
    const int2 maxC = int2(int(cw) - 1, int(ch) - 1);
    const int2 p = int2(xy * 2u);
    const int2 p00 = min(p + int2(0, 0), maxC);
    const int2 p10 = min(p + int2(1, 0), maxC);
    const int2 p01 = min(p + int2(0, 1), maxC);
    const int2 p11 = min(p + int2(1, 1), maxC);
    float d = min(min(gsHiZTail[p00.y][p00.x], gsHiZTail[p10.y][p10.x]),
                  min(gsHiZTail[p01.y][p01.x], gsHiZTail[p11.y][p11.x]));
    const bool oddX = (cw & 1u) != 0u && (xy.x + 1u == nw);
    const bool oddY = (ch & 1u) != 0u && (xy.y + 1u == nh);
    if (oddX)
    {
        const int2 px0 = min(p + int2(2, 0), maxC);
        const int2 px1 = min(p + int2(2, 1), maxC);
        d = min(d, min(gsHiZTail[px0.y][px0.x], gsHiZTail[px1.y][px1.x]));
    }
    if (oddY)
    {
        const int2 py0 = min(p + int2(0, 2), maxC);
        const int2 py1 = min(p + int2(1, 2), maxC);
        d = min(d, min(gsHiZTail[py0.y][py0.x], gsHiZTail[py1.y][py1.x]));
    }
    if (oddX && oddY)
    {
        const int2 pxy = min(p + int2(2, 2), maxC);
        d = min(d, gsHiZTail[pxy.y][pxy.x]);
    }
    return d;
}

[numthreads(16, 16, 1)]
void cs_hiz_tail(uint3 gtid : SV_GroupThreadID)
{
    uint cw = dims.x, ch = dims.y;
    const uint rem = dims.z;
    uint nw = max(1u, cw >> 1u), nh = max(1u, ch >> 1u);
    if (rem >= 1u && gtid.x < nw && gtid.y < nh)
    {
        const float d = loadMin2x2Tex(cw, ch, nw, nh, gtid.xy);
        gsHiZTail[gtid.y][gtid.x] = d;
        gDstTex[gtid.xy] = d;
    }
    GroupMemoryBarrierWithGroupSync();
    if (rem < 2u) return;

    cw = nw; ch = nh; nw = max(1u, cw >> 1u); nh = max(1u, ch >> 1u);
    if (gtid.x < nw && gtid.y < nh)
    {
        const float d = reduceLds2x2(gtid.xy, cw, ch, nw, nh);
        gsHiZTail[gtid.y][gtid.x] = d;
        gDstTex1[gtid.xy] = d;
    }
    GroupMemoryBarrierWithGroupSync();
    if (rem < 3u) return;

    cw = nw; ch = nh; nw = max(1u, cw >> 1u); nh = max(1u, ch >> 1u);
    if (gtid.x < nw && gtid.y < nh)
    {
        const float d = reduceLds2x2(gtid.xy, cw, ch, nw, nh);
        gsHiZTail[gtid.y][gtid.x] = d;
        gDstTex2[gtid.xy] = d;
    }
    GroupMemoryBarrierWithGroupSync();
    if (rem < 4u) return;

    cw = nw; ch = nh; nw = max(1u, cw >> 1u); nh = max(1u, ch >> 1u);
    if (gtid.x < nw && gtid.y < nh)
        gDstTex3[gtid.xy] = reduceLds2x2(gtid.xy, cw, ch, nw, nh);
}
