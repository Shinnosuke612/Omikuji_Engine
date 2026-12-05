// 役割: 同一ビューのシーン深度まで、球またはY軸カプセル内の発光密度を積分する。
Texture2D<float> gSceneDepth : register(t0);

cbuffer Volume : register(b0)
{
    row_major float4x4 gInverseViewProjection;
    row_major float4x4 gWorldToLocal;
    float3 gColor;
    float gIntensity;
    float3 gFlow;
    float gElapsedSeconds;
    float gRadius;
    float gHalfLength;
    float gDensity;
    float gEdgeThickness;
    float gNoiseAmount;
    float gNoiseFrequency;
    uint2 gViewportSize;
    uint gSteps;
    uint gSeed;
    uint2 gPadding;
};

bool TryUnproject(float2 ndc, float depth, out float3 world)
{
    const float4 homogeneous = mul(float4(ndc, depth, 1.0), gInverseViewProjection);
    world = 0.0;
    if (!all(isfinite(homogeneous)) || homogeneous.w == 0.0)
    {
        return false;
    }
    world = homogeneous.xyz / homogeneous.w;
    return all(isfinite(world));
}

bool BallInterval(float3 origin, float3 direction, out float2 interval)
{
    interval = 0.0;
    const float speedSquared = dot(direction, direction);
    if (!isfinite(speedSquared) || speedSquared <= 0.0)
    {
        return false;
    }
    const float center = -dot(origin, direction) / speedSquared;
    const float3 closest = origin + center * direction;
    const float inside = gRadius * gRadius - dot(closest, closest);
    if (!isfinite(inside) || inside < 0.0)
    {
        return false;
    }
    const float halfSpan = sqrt(inside / speedSquared);
    interval = float2(center - halfSpan, center + halfSpan);
    return all(isfinite(interval));
}

void IncludeInterval(float2 piece, float limit, inout float2 interval)
{
    piece.x = max(piece.x, 0.0);
    piece.y = min(piece.y, limit);
    if (piece.y > piece.x)
    {
        interval.x = min(interval.x, piece.x);
        interval.y = max(interval.y, piece.y);
    }
}

float2 ShapeInterval(float3 origin, float3 direction, float limit)
{
    float2 result = float2(limit, 0.0);
    float2 hit;
    if (gHalfLength <= 0.0)
    {
        if (BallInterval(origin, direction, hit))
        {
            IncludeInterval(hit, limit, result);
        }
        return result;
    }

    // 有限円筒と両端の球の和集合は凸。各区間の最小入口と最大出口を結ぶ。
    const float3 radialOrigin = float3(origin.x, 0.0, origin.z);
    const float3 radialDirection = float3(direction.x, 0.0, direction.z);
    bool radialHit;
    if (dot(radialDirection, radialDirection) == 0.0)
    {
        radialHit = dot(radialOrigin, radialOrigin) <= gRadius * gRadius;
        hit = float2(0.0, limit);
    }
    else
    {
        radialHit = BallInterval(radialOrigin, radialDirection, hit);
    }
    if (radialHit)
    {
        if (direction.y != 0.0)
        {
            const float a = (-gHalfLength - origin.y) / direction.y;
            const float b = (gHalfLength - origin.y) / direction.y;
            IncludeInterval(float2(max(hit.x, min(a, b)), min(hit.y, max(a, b))), limit, result);
        }
        else if (abs(origin.y) <= gHalfLength)
        {
            IncludeInterval(hit, limit, result);
        }
    }
    if (BallInterval(origin - float3(0.0, gHalfLength, 0.0), direction, hit))
    {
        IncludeInterval(hit, limit, result);
    }
    if (BallInterval(origin + float3(0.0, gHalfLength, 0.0), direction, hit))
    {
        IncludeInterval(hit, limit, result);
    }
    return result;
}

float NoiseCorner(int3 cell)
{
    // セルを周期で揃え、負の座標や流れが境界を越えても補間端を共有する。
    const uint3 key = asuint(cell) & uint3(4095u, 4095u, 4095u);
    uint hash = key.x * 1597334677u ^ key.y * 3812015801u ^ key.z * 2798796415u ^ gSeed;
    hash ^= hash >> 16;
    hash *= 2246822519u;
    hash ^= hash >> 13;
    return float(hash & 0x00ffffffu) / 16777215.0;
}

float ValueNoise(float3 p)
{
    if (!all(isfinite(p)))
    {
        return 0.5;
    }
    p = fmod(p, 4096.0);
    const int3 cell = int3(floor(p));
    const float3 f = frac(p);
    const float3 w = f * f * (3.0 - 2.0 * f);
    const float row00 = lerp(NoiseCorner(cell), NoiseCorner(cell + int3(1, 0, 0)), w.x);
    const float row10 = lerp(NoiseCorner(cell + int3(0, 1, 0)), NoiseCorner(cell + int3(1, 1, 0)), w.x);
    const float row01 = lerp(NoiseCorner(cell + int3(0, 0, 1)), NoiseCorner(cell + int3(1, 0, 1)), w.x);
    const float row11 = lerp(NoiseCorner(cell + int3(0, 1, 1)), NoiseCorner(cell + int3(1, 1, 1)), w.x);
    return lerp(lerp(row00, row10, w.y), lerp(row01, row11, w.y), w.z);
}

float4 main(float4 position : SV_Position) : SV_Target0
{
    const float2 uv = position.xy / float2(gViewportSize);
    const float2 ndc = float2(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y);
    float3 nearPoint, farPoint;
    if (!TryUnproject(ndc, 0.0, nearPoint) || !TryUnproject(ndc, 1.0, farPoint))
    {
        return 0.0;
    }

    const float3 raySpan = farPoint - nearPoint;
    float limit = length(raySpan);
    if (!isfinite(limit) || limit <= 0.0)
    {
        return 0.0;
    }
    const float3 ray = raySpan / limit;
    const float sceneDepth = gSceneDepth.Load(int3(int2(position.xy), 0));
    if (sceneDepth < 1.0)
    {
        float3 surface;
        if (!TryUnproject(ndc, sceneDepth, surface))
        {
            return 0.0;
        }
        const float surfaceDistance = dot(surface - nearPoint, ray);
        if (!isfinite(surfaceDistance) || surfaceDistance <= 0.0)
        {
            return 0.0;
        }
        limit = min(limit, surfaceDistance);
    }

    // 起点は近クリップ面。逆アフィン後も方向を再正規化せず、tはワールド距離のまま。
    const float3 origin = mul(float4(nearPoint, 1.0), gWorldToLocal).xyz;
    const float3 direction = mul(float4(ray, 0.0), gWorldToLocal).xyz;
    if (!all(isfinite(origin)) || !all(isfinite(direction)))
    {
        return 0.0;
    }
    const float2 interval = ShapeInterval(origin, direction, limit);
    if (interval.y <= interval.x)
    {
        return 0.0;
    }

    const uint steps = clamp(gSteps, 8u, 32u);
    const float stride = (interval.y - interval.x) / float(steps);
    float densitySum = 0.0;
    [loop]
    for (uint step = 0; step < steps; ++step)
    {
        const float3 p = origin + (interval.x + (float(step) + 0.5) * stride) * direction;
        const float3 axisPoint = float3(0.0, clamp(p.y, -gHalfLength, gHalfLength), 0.0);
        const float distanceToEdge = gRadius - length(p - axisPoint);
        const float weight = smoothstep(0.0, gEdgeThickness, distanceToEdge);
        float noise = 1.0;
        [branch]
        if (gNoiseAmount > 0.0)
        {
            noise = lerp(1.0, ValueNoise((p - gFlow * gElapsedSeconds) * gNoiseFrequency), gNoiseAmount);
        }
        densitySum += weight * noise;
    }
    // HDR RGBだけへ加算。有限なFP16範囲で出力し、表示先のalphaは保持する。
    const float integratedDensity = min(densitySum * stride * gDensity, 65504.0);
    const float3 emission = min(gColor * gIntensity, 65504.0);
    return float4(min(emission * integratedDensity, 65504.0), 0.0);
}
