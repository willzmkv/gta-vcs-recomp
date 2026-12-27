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
#ifdef VCS_SPIRV
[[vk::image_format("rgba8")]]
#endif
RWTexture2D<unorm float4> gOutTex : register(u8, space0);

[numthreads(1, 1, 1)]
void cs_selftest(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x != 0u)
        return;
    const float4 texel = float4(1.0f, 128.0f / 255.0f, 64.0f / 255.0f, 1.0f);
    for (uint y = 0u; y < 2u; ++y)
        for (uint x = 0u; x < 2u; ++x)
            gOutTex[uint2(x, y)] = texel;
    SelfTestCmd cmd;
    cmd.indexCount = 6u;
    cmd.instanceCount = 1u;
    cmd.firstIndex = 0u;
    cmd.baseVertex = 0;
    cmd.startInstance = 1u;
    gOutArgs[0] = cmd;
    gOutCount[0] = 1u;
    gOutCount[1] = 0u;
    gOutChunkIds[0] = 0u;
    gOutChunkIds[1] = 1u;
    SelfTestMeta poison;
    poison.tint = float4(0.0f, 0.0f, 0.0f, 0.0f);
    poison.texIndex = 0u;
    poison.pad0 = poison.pad1 = poison.pad2 = 0u;
    gOutMeta[0] = poison;
    SelfTestMeta m;
    m.tint = float4(asfloat(pMetaCount.y), asfloat(pMetaCount.z), asfloat(pMetaCount.w), 1.0f);
    m.texIndex = pMetaCount.x;
    m.pad0 = m.pad1 = m.pad2 = 0u;
    gOutMeta[1] = m;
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
