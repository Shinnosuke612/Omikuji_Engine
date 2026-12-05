// 役割: 主画面に描いたGPU実体の表示中slotだけ、Replayの出生番号として保存する。
#include "GpuParticle.hlsli"

StructuredBuffer<GpuParticle> gParticles : register(t0);
StructuredBuffer<uint32_t> gBirthIds : register(t1);
RWStructuredBuffer<uint32_t> gSample : register(u0);
cbuffer Capture : register(b0) { uint32_t capacity; }

[numthreads(64, 1, 1)]
void main(uint32_t3 thread : SV_DispatchThreadID)
{
    const uint32_t slot = thread.x;
    if (slot >= capacity) return;
    const GpuParticle particle = gParticles[slot];
    gSample[slot] = particle.lifeTime > 0.0f && particle.color.a > 0.0f ? gBirthIds[slot] : 0u;
}
