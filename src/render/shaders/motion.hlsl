// Motion vectors for FSR 3.1 / 4.1 (gs_temporal.h, gs_hw.cpp temporalMotion): where each pixel of the picture was in the
// last frame minus where it is, in PS2 pixels, without the jitter. First the whole picture as the static world moves
// (ps_camera: the depth buffer through the camera's move), then the things that moved by themselves over it (vs_object /
// ps_object: their vertices with both frames' positions).

cbuffer Motion : register(b0)
{
    float4 cur[4];  // ps_camera: columns of the window now -> window then matrix; vs_object: model -> window now
    float4 prev[4]; // vs_object: model -> window then
    float4 view;    // xy: target pixels per PS2 pixel; zw: where a PS2 pixel's position sits in the target (the GS's pixel
                    // centre and the frame's jitter, PS2 pixels)
    float4 target;  // xy: 2 / the target's size in PS2 pixels; z: the depth of the furthest thing (the sky is cleared to less)
};

Texture2D<float> depth : register(t0);

float4 vs_screen(uint id : SV_VertexID) : SV_Position
{
    return float4(id & 1 ? 1.0 : -1.0, id >> 1 ? -1.0 : 1.0, 0.0, 1.0);
}

float2 ps_camera(float4 pos : SV_Position) : SV_Target0
{
    const float2 p = pos.xy / view.xy - view.zw;
    const float z = max(depth.Load(int3(int2(pos.xy), 0)), target.z);
    const float4 t = cur[0] * p.x + cur[1] * p.y + cur[2] * z + cur[3];
    return t.w > 0.0 ? t.xy / t.w - p : float2(0.0, 0.0);
}

// The depth as FSR reads it: the game's is a + b / distance with a > 0, which no near and far plane stand for.
// cur[0] = (a, b, near, far)
float ps_depth(float4 pos : SV_Position) : SV_Target0
{
    const float z = max(depth.Load(int3(int2(pos.xy), 0)), target.z);
    const float n = cur[0].z, f = cur[0].w;
    return saturate(n / (f - n) * (f * (z - cur[0].x) / cur[0].y - 1.0));
}

struct ObjectIn
{
    float3 pos : POSITION;
    float3 then : TEXCOORD0;
};

struct ObjectOut
{
    float4 pos : SV_Position;
    float3 now : TEXCOORD0;
    float3 then : TEXCOORD1;
};

ObjectOut vs_object(ObjectIn i)
{
    ObjectOut o;
    const float4 s = cur[0] * i.pos.x + cur[1] * i.pos.y + cur[2] * i.pos.z + cur[3];
    const float4 t = prev[0] * i.then.x + prev[1] * i.then.y + prev[2] * i.then.z + prev[3];
    o.pos = float4((s.x + view.z * s.w) * target.x - s.w, s.w - (s.y + view.w * s.w) * target.y, s.z, s.w);
    o.now = s.xyw;
    o.then = t.xyw;
    return o;
}

float2 ps_object(ObjectOut i) : SV_Target0
{
    // only where this surface is the one the picture shows (not behind something, not a cut-out texel's hole)
    const float z = depth.Load(int3(int2(i.pos.xy), 0));
    if (abs(i.pos.z - z) > max(z * 1e-3, 4.0 / 16777216.0) || i.then.z <= 0.0 || i.now.z <= 0.0)
        discard;
    return i.then.xy / i.then.z - i.now.xy / i.now.z;
}
