// 役割: テクスチャと線形HDR色を合成し、材質の不透明度と点の寿命を反映する。
Texture2D<float4> ribbon : register(t0);
SamplerState ribbonSampler : register(s0);
cbuffer Material : register(b1) { float4 tint; };
float4 main(float4 position : SV_POSITION, float2 uv : TEXCOORD0, float fade : TEXCOORD1) : SV_TARGET {
    float4 texel = ribbon.Sample(ribbonSampler, uv);
    return float4(texel.rgb * tint.rgb, saturate(texel.a * tint.a * fade));
}
