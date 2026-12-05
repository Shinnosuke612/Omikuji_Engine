// 役割: 履歴の読取専用状態と描画前通知。applicationの履歴実体は公開しない。
#pragma once
#include <cstdint>
#include <string>
#include <optional>
#include <array>
#include <span>
#include "../math/Vector3.h"
#include "../math/Vector4.h"
#include "../math/Matrix4x4.h"

struct ID3D12Resource;
struct ID3D12RootSignature;
struct ID3D12PipelineState;

enum class SceneReplayHistoryPhase { Idle, Recording, Sealed, Failed };
struct SceneReplayHistoryStatus {
    SceneReplayHistoryPhase phase = SceneReplayHistoryPhase::Idle;
    uint64_t owner = 0, sampleCount = 0, countedBytes = 0, thinningCount = 0;
    double realSeconds = 0;
    std::string diagnostic;
};
struct SceneReplayCaptureRequest {
    uint64_t frameSerial = 0;
    float gameViewEffectTime = 0;
};

struct SceneReplayIdentity {
    uint64_t instance = 0, generation = 0, owner = 0, deathSerial = 0;
    bool operator==(const SceneReplayIdentity&) const = default;
};

// 同じGame ViewのCPU採取点だけを照合する。GPUの独立時計や補間sampleは作らない。
struct SceneReplayGpuSample {
    SceneReplayIdentity identity;
    uint64_t drawSerial = 0;
    double realSeconds = 0;
    bool terminal = false;
};

// Emitに使った値。累積時計は当該Emit直前で、Updateを記録した分だけ増える。
struct SceneReplayGpuBirth {
    uint32_t sequence = 0, shape = 0;
    Vector3 center{}, spawnSize{};
    float radius = 0, shaderTime = 0;
    double secondsBefore = 0, squaredSecondsBefore = 0;
};

// 発生時のScene instanceとDocument世代。未所属や別世代は採取しない。
struct SceneReplayParticleOwner {
    uint64_t instance = 0, generation = 0;
    bool operator==(const SceneReplayParticleOwner&) const = default;
};

// 主画面の実Draw直後に一回だけ借用。SRV状態のGPUアドレスと発生台帳を保存せずその場で採取する。
// packed IDsは上位17bit=非零sequence、下位15bit=Emit内index。生存判定はReplayのGPU処理で行う。
struct SceneReplayGpuRowView {
    SceneReplayParticleOwner owner;
    uint64_t rowInstance = 0, settingsGeneration = 0;
    uint64_t particlesAddress = 0, birthIdsAddress = 0;
    uint32_t capacity = 0;
    bool compatible = false, billboard = false;
    double simulatedSeconds = 0, simulatedSquaredSeconds = 0;
    float lastStepSeconds = 0;
    std::span<const SceneReplayGpuBirth> births;
    std::array<Vector4, 25> behavior; // GpuParticleBehaviorの実効定数。風はvelocity/accelerationで渡す。
    ID3D12Resource* texture = nullptr;
    uint32_t textureSrvFormat = 0, blendMode = 0;
    ID3D12RootSignature* graphicsRoot = nullptr;
    ID3D12PipelineState* graphicsPipeline = nullptr;
    Vector4 materialColor{1,1,1,1};
    int32_t materialLighting = 0;
    float materialAlphaCutoff = 0, materialEmissive = 0;
    int32_t materialFlipU = 0, materialFlipV = 0;
    Matrix4x4 materialUv{};
    Vector4 lightColor{1,1,1,1};
    Vector3 lightDirection{0,-1,0};
    float lightIntensity = 1;
};

// Gameが同じ水面合成に使う外側からの屈折Volumeを渡す。空なら全粒子を前景で描く。
struct SceneReplayParticleWaterPass {
    Vector3 center{}, halfSize{};
};
