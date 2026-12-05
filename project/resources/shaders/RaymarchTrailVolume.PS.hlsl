// 役割: 帯の三角形を同一ビューの深度手前で厚み付きの発光体として積分する。
Texture2D<float> gSceneDepth : register(t0);

struct TrailTriangle { float4 a; float4 b; float4 c; };
cbuffer TrailVolume : register(b0)
{
    row_major float4x4 gInverseViewProjection;
    float4 gColor;
    float4 gMinimum;
    float4 gMaximum;
    uint2 gViewport;
    uint gSteps;
    uint gTriangleCount;
    float gIntensity;
    float3 gPadding;
    TrailTriangle gTriangles[22];
};

bool Unproject(float2 ndc, float z, out float3 worldPosition)
{
    const float4 h = mul(float4(ndc, z, 1), gInverseViewProjection);
    worldPosition = 0;
    if (!all(isfinite(h)) || h.w == 0) return false;
    worldPosition = h.xyz / h.w;
    return all(isfinite(worldPosition));
}

bool MeetSlab(float origin, float direction, float low, float high, inout float2 interval)
{
    if (abs(direction) < 1e-7) return origin >= low && origin <= high;
    const float a = (low - origin) / direction;
    const float b = (high - origin) / direction;
    interval = float2(max(interval.x, min(a, b)), min(interval.y, max(a, b)));
    return interval.y > interval.x;
}

bool MeetBox(float3 origin, float3 direction, float3 low, float3 high, inout float2 interval)
{
    if (!MeetSlab(origin.x,direction.x,low.x,high.x,interval)) return false;
    if (!MeetSlab(origin.y,direction.y,low.y,high.y,interval)) return false;
    return MeetSlab(origin.z,direction.z,low.z,high.z,interval);
}

// 平面上の内側なら重心座標、外側なら最近接辺の補間で年齢を読む。
float2 DistanceAndFade(float3 p, TrailTriangle t)
{
    const float3 ab = t.b.xyz - t.a.xyz, ac = t.c.xyz - t.a.xyz, ap = p - t.a.xyz;
    const float3 n = cross(ab, ac);
    const float nn = dot(n,n);
    const float b = dot(cross(ap, ac),n) / nn;
    const float c = dot(cross(ab, ap),n) / nn;
    const float a = 1.0 - b - c;
    if (min(a,min(b,c)) >= 0.0)
        return float2(abs(dot(ap,n)) * rsqrt(nn), dot(float3(a,b,c),float3(t.a.w,t.b.w,t.c.w)));
    const float4 starts[3] = {t.a,t.b,t.c};
    const float4 ends[3] = {t.b,t.c,t.a};
    float2 best = float2(3.402823e38,0);
    [unroll] for (uint j=0; j<3; ++j)
    {
        const float3 edge = ends[j].xyz - starts[j].xyz;
        const float u = saturate(dot(p-starts[j].xyz,edge) / dot(edge,edge));
        const float3 delta = p - (starts[j].xyz + edge*u);
        const float d = dot(delta,delta);
        if (d < best.x) best = float2(d,lerp(starts[j].w,ends[j].w,u));
    }
    best.x = sqrt(best.x);
    return best;
}

float4 main(float4 position : SV_Position) : SV_Target0
{
    const float2 ndc = position.xy / float2(gViewport) * float2(2,-2) + float2(-1,1);
    const float depth = gSceneDepth.Load(int3(uint2(position.xy),0));
    float3 nearPoint, stop;
    if (!Unproject(ndc,0,nearPoint) || !Unproject(ndc,depth,stop)) return 0;
    const float3 ray = stop-nearPoint;
    const float limit = length(ray);
    if (!(limit > 0) || !isfinite(limit)) return 0;
    const float3 direction = ray / limit;
    float2 bounds = float2(0,limit);
    if (!MeetBox(nearPoint,direction,gMinimum.xyz,gMaximum.xyz,bounds)) return 0;

    // 近傍の面だけを評価し、同じ帯の面が重なる場所では密度の最大値を使う。
    float2 windows[22];
    uint mask = 0;
    float2 nearest = float2(bounds.y,bounds.x);
    const uint count = min(gTriangleCount,22u);
    [loop] for (uint i=0; i<count; ++i)
    {
        const TrailTriangle t = gTriangles[i];
        const float3 low = min(t.a.xyz,min(t.b.xyz,t.c.xyz)) - gMinimum.w;
        const float3 high = max(t.a.xyz,max(t.b.xyz,t.c.xyz)) + gMinimum.w;
        float2 window = bounds;
        if (!MeetBox(nearPoint,direction,low,high,window)) continue;
        const float3 normal = normalize(cross(t.b.xyz-t.a.xyz,t.c.xyz-t.a.xyz));
        if (!MeetSlab(dot(nearPoint-t.a.xyz,normal),dot(direction,normal),-gMinimum.w,gMinimum.w,window)) continue;
        windows[i] = window;
        mask |= 1u << i;
        nearest = float2(min(nearest.x,window.x),max(nearest.y,window.y));
    }
    if (!mask) return 0;
    const uint steps = clamp(gSteps,8u,16u);
    const float stride = (nearest.y - nearest.x) / float(steps);
    float energy = 0;
    [loop] for (uint s=0; s<steps; ++s)
    {
        const float at = nearest.x + (float(s)+0.5)*stride;
        const float3 p = nearPoint + direction*at;
        float density = 0;
        uint activeMask = mask;
        [loop] while (activeMask)
        {
            const uint i = uint(firstbitlow(activeMask));
            activeMask &= activeMask-1;
            if (at < windows[i].x || at > windows[i].y) continue;
            const float2 hit = DistanceAndFade(p,gTriangles[i]);
            if (hit.x >= gMinimum.w) continue;
            const float coverage = gMaximum.w > 0 ? 1.0-smoothstep(gMinimum.w-gMaximum.w,gMinimum.w,hit.x) : 1.0;
            density = max(density,coverage*hit.y);
        }
        energy += density*stride;
    }
    return float4(min(gColor.rgb * (gColor.a*gIntensity*energy),65504.0),0);
}
