// 役割: 武器帯の世界座標をクリップ座標に変換し、距離UVと寿命減衰を渡す。
cbuffer View : register(b0) { row_major float4x4 viewProjection; };
struct Input {
    float3 world : POSITION;
    float2 uv : TEXCOORD0;
    float fade : TEXCOORD1;
};
struct Output {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
    float fade : TEXCOORD1;
};
Output main(Input input) {
    Output result;
    result.position = mul(float4(input.world, 1), viewProjection);
    result.uv = input.uv;
    result.fade = input.fade;
    return result;
}
