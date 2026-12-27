// [gta-recomp][sa] Spatial upscaling (render/upscaler.cpp): AMD FidelityFX Super Resolution 1-style EASU + RCAS
// implemented cleanly in SM 5.0 pixel shaders for D3D11, D3D12, and Vulkan (via hlsl_spirv.py).

cbuffer Params : register(b0)
{
    float4 rect;       // quad NDC: left, top, right, bottom
    float4 scale;      // xy: input pixels per output pixel; zw: output (0,0) center in input pixels (0.5 * scale - 0.5)
    int2 srcMax;       // last input pixel (srcW - 1, srcH - 1)
    int2 dstOffset;    // output top-left offset in target pixels (0 for EASU RT, dst x/y for RCAS)
    float rcasSharp;   // RCAS attenuation (0 = plain copy)
    float rcasDamping; // luma noise damping (1 = on)
    float exposureGain;// exposure^2 multiplier (ps_rcas writes opaque alpha=1.0 directly)
    float pad;
};

struct VSOut
{
    float4 pos : SV_Position;
};

VSOut vs_main(uint id : SV_VertexID)
{
    const float2 c = float2(id & 1u, id >> 1u);
    VSOut o;
    o.pos = float4(lerp(rect.x, rect.z, c.x), lerp(rect.y, rect.w, c.y), 0.0, 1.0);
    return o;
}

Texture2D<float4> source : register(t0);

float3 tap(int2 p)
{
    return source.Load(int3(clamp(p, int2(0, 0), srcMax), 0)).rgb;
}

float luma(float3 c)
{
    return c.g + 0.5 * (c.r + c.b);
}

void edgeOf(float l, float r, float u, float d, float c, float w, inout float2 dir, inout float len)
{
    const float dx = r - l, dy = d - u;
    const float ex = saturate(abs(dx) / max(max(abs(r - c), abs(c - l)), 1.0 / 4096.0));
    const float ey = saturate(abs(dy) / max(max(abs(d - c), abs(c - u)), 1.0 / 4096.0));
    dir += float2(dx, dy) * w;
    len += (ex * ex + ey * ey) * w;
}

void kernelTap(float2 v, float2 dir, float2 len2, float lobe, float clipD2, float3 c, inout float3 acc, inout float wsum)
{
    const float2 r = float2(v.x * dir.x + v.y * dir.y, -v.x * dir.y + v.y * dir.x) * len2;
    const float d2 = min(dot(r, r), clipD2);
    float base = 0.4 * d2 - 1.0;
    const float win = lobe * d2 - 1.0;
    base = 1.5625 * base * base - 0.5625;
    const float w = base * win * win;
    acc += c * w;
    wsum += w;
}

float4 ps_easu(VSOut i) : SV_Target
{
    const float2 outPx = floor(i.pos.xy) - float2(dstOffset);
    const float2 pp = outPx * scale.xy + scale.zw;
    const float2 fp = floor(pp);
    const float2 f = pp - fp;
    const int2 o = int2(fp);

    const float3 cb = tap(o + int2(0, -1)), cc = tap(o + int2(1, -1));
    const float3 ce = tap(o + int2(-1, 0)), cf = tap(o), cg = tap(o + int2(1, 0)), ch = tap(o + int2(2, 0));
    const float3 ci = tap(o + int2(-1, 1)), cj = tap(o + int2(0, 1)), ck = tap(o + int2(1, 1)), cl = tap(o + int2(2, 1));
    const float3 cn = tap(o + int2(0, 2)), co = tap(o + int2(1, 2));
    const float lb = luma(cb), lc = luma(cc), le = luma(ce), lf = luma(cf), lg = luma(cg), lh = luma(ch);
    const float li = luma(ci), lj = luma(cj), lk = luma(ck), ll = luma(cl), ln = luma(cn), lo = luma(co);

    float2 dir = float2(0.0, 0.0);
    float len = 0.0;
    edgeOf(le, lg, lb, lj, lf, (1.0 - f.x) * (1.0 - f.y), dir, len);
    edgeOf(lf, lh, lc, lk, lg, f.x * (1.0 - f.y), dir, len);
    edgeOf(li, lk, lf, ln, lj, (1.0 - f.x) * f.y, dir, len);
    edgeOf(lj, ll, lg, lo, lk, f.x * f.y, dir, len);
    const float dd = dot(dir, dir);
    if (dd < 1.0 / 32768.0)
        dir = float2(1.0, 0.0);
    else
        dir *= rsqrt(dd);
    len = saturate(len * 0.5);
    len *= len;

    const float stretch = dot(dir, dir) / max(max(abs(dir.x), abs(dir.y)), 1.0 / 32768.0);
    const float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    const float lobe = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    const float clipD2 = 1.0 / lobe;

    float3 acc = float3(0.0, 0.0, 0.0);
    float wsum = 0.0;
    kernelTap(float2(0.0, -1.0) - f, dir, len2, lobe, clipD2, cb, acc, wsum);
    kernelTap(float2(1.0, -1.0) - f, dir, len2, lobe, clipD2, cc, acc, wsum);
    kernelTap(float2(-1.0, 1.0) - f, dir, len2, lobe, clipD2, ci, acc, wsum);
    kernelTap(float2(0.0, 1.0) - f, dir, len2, lobe, clipD2, cj, acc, wsum);
    kernelTap(float2(0.0, 0.0) - f, dir, len2, lobe, clipD2, cf, acc, wsum);
    kernelTap(float2(-1.0, 0.0) - f, dir, len2, lobe, clipD2, ce, acc, wsum);
    kernelTap(float2(1.0, 1.0) - f, dir, len2, lobe, clipD2, ck, acc, wsum);
    kernelTap(float2(2.0, 1.0) - f, dir, len2, lobe, clipD2, cl, acc, wsum);
    kernelTap(float2(2.0, 0.0) - f, dir, len2, lobe, clipD2, ch, acc, wsum);
    kernelTap(float2(1.0, 0.0) - f, dir, len2, lobe, clipD2, cg, acc, wsum);
    kernelTap(float2(1.0, 2.0) - f, dir, len2, lobe, clipD2, co, acc, wsum);
    kernelTap(float2(0.0, 2.0) - f, dir, len2, lobe, clipD2, cn, acc, wsum);

    const float3 mn = min(min(cf, cg), min(cj, ck));
    const float3 mx = max(max(cf, cg), max(cj, ck));
    const float3 c = clamp(acc / max(wsum, 1.0 / 32768.0), mn, mx);
    return float4(c, 1.0);
}

float4 ps_rcas(VSOut i) : SV_Target
{
    const int2 p = int2(floor(i.pos.xy)) - dstOffset;
    const float3 b = tap(p + int2(0, -1));
    const float3 d = tap(p + int2(-1, 0));
    const float3 e = tap(p);
    const float3 f = tap(p + int2(1, 0));
    const float3 h = tap(p + int2(0, 1));
    const float gain = exposureGain;
    if (rcasSharp <= 0.0)
        return float4(e * gain, 1.0);

    const float3 mn4 = min(min(b, d), min(f, h));
    const float3 mx4 = max(max(b, d), max(f, h));
    const float3 hitMin = mn4 / max(4.0 * mx4, 1.0 / 1024.0);
    const float3 hitMax = (1.0 - mx4) / min(4.0 * mn4 - 4.0, -1.0 / 1024.0);
    const float3 lobeRgb = max(-hitMin, hitMax);
    const float limit = 0.25 - 1.0 / 16.0;
    float lobe = max(-limit, min(max(lobeRgb.r, max(lobeRgb.g, lobeRgb.b)), 0.0)) * rcasSharp;
    if (rcasDamping > 0.5)
    {
        const float lb = luma(b), ld = luma(d), le = luma(e), lf = luma(f), lh = luma(h);
        float nz = 0.25 * (lb + ld + lf + lh) - le;
        const float range = max(max(max(lb, ld), max(lf, lh)), le) - min(min(min(lb, ld), min(lf, lh)), le);
        nz = saturate(abs(nz) / max(range, 1.0 / 1024.0));
        lobe *= 1.0 - 0.5 * nz;
    }
    const float3 c = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    return float4(saturate(c) * gain, 1.0);
}
