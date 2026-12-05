// 役割: パーティクルQuadをCamera正面へ展開する頂点シェーダー。
#include "Particle.hlsli"

struct TransformationMatrix
{
    float32_t4x4 WVP;
    float32_t4x4 World;
    float32_t4 color;
    float32_t4 polygonRadii;
};
StructuredBuffer<TransformationMatrix> gTransformationMatices : register(t0);

struct VertexShaderInput
{
    float32_t4 position : POSITION0;
    float32_t2 texcoord : TEXCOORD0;
    float32_t3 normal : NORMAL0;
    float32_t4 color : COLOR0;
};

VertexShaderOutput main(VertexShaderInput input, uint32_t instanceId : SV_InstanceID, uint32_t vertexId : SV_VertexID)
{
    VertexShaderOutput output;
    float4 radii = gTransformationMatices[instanceId].polygonRadii;
    if (radii.x > 0.0f)
    {
        // 発生時に固定した時計回りの頂点。三角形では後半の三頂点を縮退させる。
        static const uint corners[6] = {0, 1, 2, 0, 2, 3};
        static const float2 triDirections[3] = {float2(0, 1), float2(0.8660254f, -0.5f), float2(-0.8660254f, -0.5f)};
        static const float2 quadDirections[4] = {float2(0, 1), float2(1, 0), float2(0, -1), float2(-1, 0)};
        uint corner = corners[vertexId % 6];
        bool three = radii.w == 0.0f;
        if (three && corner == 3) corner = 0;
        float2 direction = three ? triDirections[min(corner, 2u)] : quadDirections[corner];
        input.position.xy = direction * (0.5f * radii[corner]);
        input.texcoord = 0.5f + direction * float2(0.5f, -0.5f);
    }
    output.position = mul(input.position, gTransformationMatices[instanceId].WVP);
    output.texcoord = input.texcoord;
    output.normal = normalize(mul(input.normal, (float32_t3x3) gTransformationMatices[instanceId].World));
    output.color = gTransformationMatices[instanceId].color * input.color;
    return output;
}

