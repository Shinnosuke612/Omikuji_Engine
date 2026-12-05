// 役割: Live Emitと同じ元slot・発生index・float時刻からReplayのGPU粒の出生値を再現する。
#ifndef CG_GPU_PARTICLE_BIRTH_INCLUDED
#define CG_GPU_PARTICLE_BIRTH_INCLUDED

float32_t Rand1d(float32_t3 seed)
{
    return frac(sin(dot(seed, float32_t3(12.9898f, 78.233f, 37.719f))) * 43758.5453f);
}

float32_t4 SampleColorRange(float32_t4 first, float32_t4 second, float32_t3 seed, float32_t4 offsets, bool uniformColor)
{
    float t = Rand1d(seed + offsets.x);
    if (uniformColor)
        return lerp(first, second, t);
    return lerp(first, second, float4(t, Rand1d(seed + offsets.y), Rand1d(seed + offsets.z), Rand1d(seed + offsets.w)));
}

float32_t3 Rand3d(float32_t3 seed)
{
    return float32_t3(
        Rand1d(seed + float32_t3(0.0f, 0.0f, 0.0f)),
        Rand1d(seed + float32_t3(31.416f, 17.903f, 11.135f)),
        Rand1d(seed + float32_t3(47.853f, 59.724f, 83.119f))
    );
}

float32_t3 RandomUnitVector(float32_t3 seed)
{
    float32_t3 value = Rand3d(seed) * 2.0f - 1.0f;
    float32_t lengthValue = max(length(value), 0.0001f);
    return value / lengthValue;
}

GpuParticle ComputeGpuParticleBirth(EmitterSphere emitter, GpuParticleBehavior behavior,
    float32_t shaderTime, uint32_t particleIndex, uint32_t countIndex)
{
    float32_t3 seed =
        float32_t3(float32_t(particleIndex), float32_t(countIndex), shaderTime);
    float32_t3 direction = RandomUnitVector(seed);
    float32_t radius = Rand1d(seed + 3.17f) * emitter.radius;
    float32_t3 startScale = lerp(
        behavior.startScaleMin.xyz,
        behavior.startScaleMax.xyz,
        Rand3d(seed + 7.31f)
    );
    float32_t3 endScale = lerp(
        behavior.endScaleMin.xyz,
        behavior.endScaleMax.xyz,
        Rand3d(seed + 9.43f)
    );

    // 既存の定数バッファの未使用wに固定フラグとZ/X比を運ぶ。
    if (behavior.startScaleMin.w > 0.5f)
    {
        const float32_t ratio = behavior.startScaleMax.w;
        startScale.z = startScale.x * ratio;
        endScale.z = endScale.x * ratio;
    }

    GpuParticle particle = (GpuParticle)0;
    if (emitter.shape == 1)
    {
        particle.translate =
            emitter.translate +
            (Rand3d(seed + 5.61f) * 2.0f - 1.0f) *
            emitter.spawnSize * 0.5f;
    }
    else
    {
        particle.translate = emitter.translate + direction * radius;
    }
    particle.scale = startScale;
    particle.startScale = startScale;
    particle.endScale = endScale;
    particle.rotate = float32_t3(
        0.0f,
        0.0f,
        Rand1d(seed + 19.57f) * 6.2831853f
    );
    particle.rotationSpeed = lerp(
        behavior.lifeScaleVelocityMinRotationMin.w,
        behavior.lifeScaleVelocityMaxRotationMax.w,
        Rand1d(seed + 17.41f)
    );
    particle.lifeTime = lerp(
        behavior.lifeScaleVelocityMinRotationMin.x,
        behavior.lifeScaleVelocityMaxRotationMax.x,
        Rand1d(seed + 13.79f)
    );
    particle.currentTime = 0.0f;
    float32_t speed = lerp(
        behavior.lifeScaleVelocityMinRotationMin.z,
        behavior.lifeScaleVelocityMaxRotationMax.z,
        Rand1d(seed + 23.11f)
    );
    float32_t3 configuredVelocity =
        behavior.velocityBase.xyz +
        (Rand3d(seed + 37.19f) * 2.0f - 1.0f) *
        behavior.velocityRandomRange.xyz;
    if (length(configuredVelocity) <= 0.0001f)
    {
        configuredVelocity = direction;
    }
    particle.velocity = configuredVelocity * speed;
    particle.acceleration =
        behavior.accelerationBase.xyz +
        (Rand3d(seed + 43.83f) * 2.0f - 1.0f) *
        behavior.accelerationRandomRange.xyz;
    particle.swayAxis = Rand3d(seed + 89.37f) * 2.0f - 1.0f;
    particle.swayPhase = Rand1d(seed + 97.11f) * 6.2831853f;
    particle.vortexCenter = behavior.vortexCenter.xyz;
    particle.vortexAxis = uint32_t(behavior.motionFlags.y + 0.5f);
    float32_t3 vortexOffset = particle.translate - particle.vortexCenter;
    if (particle.vortexAxis == 0)
    {
        particle.vortexRadius =
            sqrt(vortexOffset.y * vortexOffset.y + vortexOffset.z * vortexOffset.z);
        particle.vortexAngle = atan2(vortexOffset.z, vortexOffset.y);
        particle.vortexHeightOffset = vortexOffset.x;
    }
    else if (particle.vortexAxis == 1)
    {
        particle.vortexRadius =
            sqrt(vortexOffset.x * vortexOffset.x + vortexOffset.z * vortexOffset.z);
        particle.vortexAngle = atan2(vortexOffset.z, vortexOffset.x);
        particle.vortexHeightOffset = vortexOffset.y;
    }
    else
    {
        particle.vortexRadius =
            sqrt(vortexOffset.x * vortexOffset.x + vortexOffset.y * vortexOffset.y);
        particle.vortexAngle = atan2(vortexOffset.y, vortexOffset.x);
        particle.vortexHeightOffset = vortexOffset.z;
    }
    particle.vortexAngularSpeed = lerp(
        behavior.vortexAngularInwardSpeed.x,
        behavior.vortexAngularInwardSpeed.y,
        Rand1d(seed + 101.23f)
    );
    particle.vortexInwardSpeed = lerp(
        behavior.vortexAngularInwardSpeed.z,
        behavior.vortexAngularInwardSpeed.w,
        Rand1d(seed + 109.57f)
    );
    particle.vortexVerticalSpeed = lerp(
        behavior.vortexVerticalSpeed.x,
        behavior.vortexVerticalSpeed.y,
        Rand1d(seed + 113.91f)
    );
    if (behavior.rotationFlags.x > 0.5f)
    {
        uint32_t alignAxis = uint32_t(behavior.rotationFlags.y + 0.5f);
        particle.rotate = CalculateVelocityAlignedRotation(particle.velocity, alignAxis);
    }
    particle.startColor = SampleColorRange(behavior.colorMin, behavior.colorMax, seed,
        float4(29.73f, 41.29f, 53.47f, 61.91f), behavior.rotationFlags.z > 0.5f);
    particle.endColor = SampleColorRange(behavior.endColorMin, behavior.endColorMax, seed,
        float4(67.13f, 71.31f, 79.07f, 83.53f), behavior.rotationFlags.z > 0.5f);
    particle.color = particle.startColor;
    particle.initialAlpha = particle.color.a;
    return particle;
}
#endif
