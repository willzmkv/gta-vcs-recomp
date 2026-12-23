// One direction of the blur behind the global menu (render/presenter.cpp): a 9-tap Gaussian over a small copy of the
// game's picture, drawn with present.hlsl's vertex shader (the same constants; its exposure and pad hold the step).
cbuffer Params : register(b0)
{
    float4 rect;
    float2 uvMax;
    float2 stepUv;
};

Texture2D picture : register(t0);
SamplerState pictureSampler : register(s0);

float4 ps_main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    static const float kWeights[5] = {0.2270270, 0.1945946, 0.1216216, 0.0540541, 0.0162162};
    float3 sum = picture.Sample(pictureSampler, uv).rgb * kWeights[0];
    for (int i = 1; i < 5; ++i)
        sum += (picture.Sample(pictureSampler, uv + stepUv * i).rgb + picture.Sample(pictureSampler, uv - stepUv * i).rgb) * kWeights[i];
    return float4(sum, 1.0);
}
