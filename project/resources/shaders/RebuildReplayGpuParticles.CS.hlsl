// 役割: 記録した生存番号と実GPU時計から直線粒子を再構築し、通常描画のscratchに出力する。
#include "GpuParticle.hlsli"
#include "GpuParticleBirth.hlsli"

struct ReplayBirth
{
    float32_t4 centerAndTime;
    float32_t4 sizeAndRadius;
    float32_t4 elapsedSquaresSequenceShape;
};

StructuredBuffer<uint32_t> gIds : register(t0);
StructuredBuffer<ReplayBirth> gBirths : register(t1);
RWStructuredBuffer<GpuParticle> gDrawParticles : register(u0);
cbuffer ReplayStep : register(b0)
{
    uint32_t capacity;
    uint32_t birthCount;
    float32_t lastStepSeconds;
}
cbuffer Behavior : register(b1) { GpuParticleBehavior gBehavior; }

[numthreads(64, 1, 1)]
void main(uint32_t3 thread : SV_DispatchThreadID)
{
    const uint32_t slot = thread.x;
    if (slot >= capacity) return;
    const uint32_t packed = gIds[slot];
    const uint32_t sequence = packed >> 15u;
    uint32_t lo = 0, hi = birthCount;
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (uint32_t(gBirths[mid].elapsedSquaresSequenceShape.z) < sequence) lo = mid + 1;
        else hi = mid;
    }
    if (sequence == 0 || lo == birthCount)
    {
        gDrawParticles[slot] = (GpuParticle)0;
        return;
    }

    const ReplayBirth birth = gBirths[lo];
    if (uint32_t(birth.elapsedSquaresSequenceShape.z) != sequence)
    {
        gDrawParticles[slot] = (GpuParticle)0;
        return;
    }
    EmitterSphere emitter = (EmitterSphere)0;
    emitter.translate = birth.centerAndTime.xyz;
    emitter.spawnSize = birth.sizeAndRadius.xyz;
    emitter.radius = birth.sizeAndRadius.w;
    emitter.shape = uint32_t(birth.elapsedSquaresSequenceShape.w);
    GpuParticle particle = ComputeGpuParticleBirth(emitter, gBehavior, birth.centerAndTime.w, slot, packed & 0x7FFFu);
    const float32_t elapsed = birth.elapsedSquaresSequenceShape.x;
    if (elapsed > 0.0f)
    {
        const float32_t squaredSteps = birth.elapsedSquaresSequenceShape.y;
        // Liveの速度→位置の順序を保つ。定数風も出生時の実効velocity/accelerationに含まれる。
        particle.translate += particle.velocity * elapsed + particle.acceleration * (elapsed * elapsed + squaredSteps) * 0.5f;
        particle.velocity += particle.acceleration * elapsed;
        particle.currentTime = elapsed;
        if (gBehavior.rotationFlags.x > 0.5f)
        {
            float32_t3 direction = particle.velocity * lastStepSeconds;
            if (dot(direction, direction) <= 0.000001f) direction = particle.velocity;
            particle.rotate = CalculateVelocityAlignedRotation(direction, uint32_t(gBehavior.rotationFlags.y + 0.5f));
        }
        else particle.rotate.z += elapsed * particle.rotationSpeed;

        const float32_t ratio = saturate(elapsed / particle.lifeTime);
        if (gBehavior.flags.z > 0.5f) particle.scale = lerp(particle.startScale, particle.endScale, ratio);
        if (gBehavior.flags.w > 0.5f) particle.color = lerp(particle.startColor, particle.endColor, ratio);
        if (gBehavior.flags.x > 0.5f)
        {
            const float32_t start = saturate(gBehavior.flags.y);
            particle.color.a *= saturate(1.0f - saturate((ratio - start) / max(1.0f - start, 0.0001f)));
        }
    }
    gDrawParticles[slot] = particle;
}
