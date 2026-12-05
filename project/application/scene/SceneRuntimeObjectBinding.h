// 役割: SceneEntityとRuntime側の描画・衝突・物理オブジェクトを接続する。
#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../engine/math/Vector3.h"

class Collider;
class Object3d;
struct PhysicsBody;
struct SceneEntity;

struct SceneRuntimeObjectBinding {
	// Document再配置後もruntime Objectを識別するための安定ID。
	uint64_t entityId = 0;
	SceneEntity* entity = nullptr;
	Object3d* object = nullptr;
	Collider* collider = nullptr;
	PhysicsBody* body = nullptr;
};

// 同じLive stepで確定したEntity原点の変位。非連続時は両変位を発火判定に使わない。
struct SceneParticleMovementSample {
	uint64_t entityId = 0;
	bool continuous = false;
	Vector3 worldDeltaXZ{};
	Vector3 voluntaryDeltaXZ{};
};

// RuntimeSceneが一更新だけ所有し、Effectは呼出中だけ借用する。
struct SceneParticleMovementFrame {
	uint64_t sceneInstanceId = 0;
	uint64_t documentGeneration = 0;
	float worldDelta = 0.0f;
	std::vector<SceneParticleMovementSample> samples;
};

// 既存速度には書き戻さない。速度置換側は自発成分を更新または消去する。
// Bodyキーは当該更新内の実体のみ。Effectへはポインタを渡さない。
struct SceneParticleMovementObservation {
	std::unordered_map<const PhysicsBody*, Vector3> voluntaryVelocity;
	std::unordered_map<uint64_t, Vector3> voluntaryLocalDelta;
	std::unordered_set<uint64_t> discontinuous;
};
