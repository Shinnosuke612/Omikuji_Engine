// 役割: Combat Hit EventをPoise被弾、ノックバック、死亡Presentationへ変換する。
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "SceneCombatSystem.h"
#include "../../../../../engine/math/Vector3.h"

class SceneDocument;
class SceneStateMachineSystem;
class SceneStatSystem;
struct SceneRuntimeObjectBinding;
struct SceneParticleMovementObservation;

struct SceneDeathEffectRequest {
	uint64_t entityId = 0;
	std::string particleEffectPath;
};

// 採用された命中による水平初速。Bodyへ最初に適用できた更新で一度だけ返す。
struct SceneAppliedKnockback {
	uint64_t acceptedHitSerial = 0;
	uint64_t documentGeneration = 0;
	uint64_t attackerEntityId = 0;
	uint64_t healthReceiverEntityId = 0;
	Vector3 horizontalVelocity{};
};

class SceneEnemySystem;

class SceneHitReactionSystem {
public:
	// 予約中の接触のみ。通常反応と競合すれば要求を見送り、HP・Poise・速度には触れない。
	bool TryApplyWeaponFlightStagger(SceneDocument&, uint64_t enemyId, SceneEnemySystem&, SceneStateMachineSystem&);
	// Stat同期後・Combat前に呼び、そのFrameのPoise Damageを上書きしない。
	void AdvanceRecoveries(SceneStatSystem& statSystem, float deltaTime);
	// 受付serialごとの方針だけを消費する。SuppressでもPoise回復を維持し、HP/命中Eventは変更しない。
	void Update(
		SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		SceneStatSystem& statSystem,
		SceneStateMachineSystem& stateMachineSystem,
		const std::vector<SceneCombatHitEvent>& events,
		float deltaTime,
		const std::vector<SceneHitReactionDecision>& decisions = {}
	);
	// Enemy/Agent/StateMachineの速度決定後、Physics直前に呼び出す。
	void ApplyMotionOverrides(
		const SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		float deltaTime,
		std::vector<SceneAppliedKnockback>& appliedKnockbacks,
		SceneParticleMovementObservation* movement = nullptr, bool parryPass = false
	);
	// Knockback中はEnemyBehaviorが攻撃・追跡を進めないために参照する。
	bool IsKnockbackActive(uint64_t entityId) const;
	// Spawnerの非討伐退場が、予約済みの死亡演出を中断しないための読取専用照会。
	bool HasPendingDeactivation(uint64_t entityId) const { return pendingDeactivateTimes_.contains(entityId); }
	// HP・Poise・命中通知を生成せず、水平減衰と初回だけの上向き速度を予約する。
	void QueueParryPush(uint64_t entityId, const Vector3& velocity, float duration);
	// 既存Knockbackだけを残す。終了ownerの速度解除はPhysics後にcallerが行う。
	void BeginDeathContinuation(const std::unordered_set<uint64_t>& participants);
	std::vector<uint64_t> ApplyDeathContinuationMotion(const SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings, float worldDelta,
		std::vector<SceneAppliedKnockback>& appliedKnockbacks);
	void ClearDeathContinuation();
	std::vector<SceneDeathEffectRequest> ConsumeDeathEffectRequests();
	void ResetEntity(uint64_t entityId);
	void Clear();
	// 死亡したbranchの反応だけ破棄し、最終Poseは保持する。
	void DiscardBlocked(const std::unordered_set<uint64_t>& ids);

private:
	struct KnockbackRuntime {
		Vector3 velocity{};
		float remainingTime = 0.0f;
		float duration = 0.0f;
		SceneAppliedKnockback pendingLaunch{};
		bool parry = false;
	};
	struct PoiseRecoveryRuntime {
		std::string statId;
		float remainingTime = 0.0f;
	};

	std::unordered_map<uint64_t, float> pendingDeactivateTimes_;
	std::unordered_map<uint64_t, KnockbackRuntime> knockbackRuntimes_;
	std::unordered_map<uint64_t, PoiseRecoveryRuntime> poiseRecoveries_;
	std::vector<SceneDeathEffectRequest> deathEffectRequests_;
	std::unordered_set<uint64_t> deathParticipants_;
};
