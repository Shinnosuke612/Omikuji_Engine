// 役割: StateMachine ComponentとC++で登録された行動をEntity単位で実行する。
#pragma once
#include <unordered_set>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../../SceneRuntimeObjectBinding.h"
#include "../../../../../engine/scene/SceneRunUpgradeRuntime.h"

class Object3d;
class Player;
class SceneAttackRunnerSystem;
class SceneDocument;
class ScenePrefabAnimationSystem;
struct PhysicsBody;
struct SceneEntity;
struct SceneStateDefinition;
struct SceneSkippedAttackWindow;

class StateContext {
public:
	SceneEntity& GetEntity() const;
	Object3d* GetRuntimeObject() const { return object_; }
	PhysicsBody* GetPhysicsBody() const { return body_; }
	float GetStateTime() const { return stateTime_; }
#if defined(DEVELOPMENT)
	uint64_t GetDocumentGenerationForTrace() const;
#endif

	float GetFloat(const std::string& name, float fallback = 0.0f) const;
	int GetInt(const std::string& name, int fallback = 0) const;
	bool GetBool(const std::string& name, bool fallback = false) const;
	std::string GetString(
		const std::string& name,
		const std::string& fallback = {}
	) const;
	SceneEntity* GetEntityParameter(const std::string& name) const;
	SceneEntity* ResolveEntityReference(
		uint64_t entityId,
		const std::string& entityName
	) const;

	bool IsKeyDown(const std::string& keyName) const;
	bool IsKeyTriggered(const std::string& keyName) const;
	bool IsInputDown(const std::string& inputName) const;
	bool IsInputTriggered(const std::string& inputName) const;
	bool HasMoveInput() const;
	bool IsGuardHeld() const { return guardHeld_; }
	bool IsInputHitStunned() const { return inputHitStunned_; }
	bool IsFinishingBrokenWeaponAttack() const { return finishBrokenWeapon_; }
	bool UsesPickupWeapon() const { return usesWeaponPickup_; }
	// 装備枝の定義と必須参照の両方を確認し、旧武器の攻撃を選ばない。
	bool CanEnterEquippedAttack(const std::string& target) const;
	// 当該入力エッジで一意に選べた条件派生だけを返す。通常派生は呼出側で処理。
	std::string SelectComboBranch(const std::unordered_map<std::string, float>* pressedAt = nullptr,
		float holdSampleTime = 0.0f, float* pendingSeconds = nullptr) const;
	void TrackComboHolds(std::unordered_map<std::string, float>& pressedAt, float attackTime, bool entering = false) const;
	bool HasComboHolds() const;
	bool AcceptsGameplayInput() const { return acceptGameplayInput_; }
	bool CanEnterComboBranch(const std::string& target) const;
	std::string NextAttackState() const;
	bool HasComboBranches() const;
	enum class HorizontalMotionSource { Other, Locomotion };
	// 自発として記録するのは通常歩行等の速度置換。攻撃や停止は既存の帰属を消す。
	void SetHorizontalVelocity(float x, float z, HorizontalMotionSource source = HorizontalMotionSource::Other);
	void StopHorizontalMovement();
	void SetEntityActive(SceneEntity* entity, bool active);
	bool PlayAnimation(const std::string& clipName, bool restart = true);
	bool PlayPrefabAnimation(
		SceneEntity* target,
		const std::string& clipName,
		bool restart = true,
		float transitionDuration = 0.0f
	);
	bool StartAttack(SceneEntity* attackSetEntity, const std::string& attackName);
	void StopAttack();
	bool IsAttackFinished() const;
	bool TryQueueSwordDive(const std::string& attackInput);
	float GetAttackTime() const;
	float GetAttackDuration() const;
	// legacy StateはEnterで取得し、当該攻撃中の倍率を固定する。
	float GetRecoveryMultiplier() const;
	// 明示parameterだけを変換。fallbackは既に実効時刻であり、二重変換しない。
	// legacyTimingはそのStateのEnter時snapshotを呼出中だけ借りる。
	float GetAttackTimeParameter(const std::string& name, float fallback,
		const SceneAttackRecoveryTiming* legacyTiming = nullptr) const;
	void SetAttackLoopRequested(bool requested);
	void RequestState(const std::string& stateName);

private:
	friend class SceneStateMachineSystem;
	StateContext(
		SceneDocument& document,
		SceneEntity& entity,
		Object3d* object,
		PhysicsBody* body,
		SceneAttackRunnerSystem& attackRunnerSystem,
		ScenePrefabAnimationSystem& prefabAnimationSystem,
		const SceneStateDefinition& state,
		float stateTime,
		std::string& requestedState,
		bool acceptGameplayInput,
		const SceneRunUpgradeModifiers& upgrades,
		SceneParticleMovementObservation* movement
	);

	SceneDocument& document_;
	SceneEntity& entity_;
	Object3d* object_ = nullptr;
	PhysicsBody* body_ = nullptr;
	SceneAttackRunnerSystem& attackRunnerSystem_;
	ScenePrefabAnimationSystem& prefabAnimationSystem_;
	const SceneStateDefinition& state_;
	float stateTime_ = 0.0f;
	std::string& requestedState_;
	bool acceptGameplayInput_ = true;
	bool realPlayer_ = false;
	bool usesWeaponPickup_ = false, finishBrokenWeapon_ = false;
	uint64_t equippedWeaponId_ = 0;
	bool guardHeld_ = false, guardOwnsRight_ = false;
	bool inputHitStunned_ = false;
	Vector3 playerMoveInput_{};
	std::string comboEntryInput_;
	bool preserveAttackOnExit_ = false;
	SceneRunUpgradeModifiers upgrades_{};
	SceneParticleMovementObservation* movement_ = nullptr; // 当該Update中だけ借用する。
};

class IEntityStateAction {
public:
	virtual ~IEntityStateAction() = default;
	virtual void Enter(StateContext&) {}
	virtual void Update(StateContext&, float deltaTime) = 0;
	virtual void Exit(StateContext&) {}
	virtual void SuspendComboInput(bool) {}
	virtual void DiscardComboReservation() {}
	virtual void CollectSkippedHitWindows(StateContext&, std::vector<SceneSkippedAttackWindow>&) const {}
};

class EntityStateRegistry {
public:
	using Factory = std::function<std::unique_ptr<IEntityStateAction>()>;

	static EntityStateRegistry& GetInstance();
	void Register(const std::string& actionId, Factory factory);
	bool Contains(const std::string& actionId) const;
	std::unique_ptr<IEntityStateAction> Create(
		const std::string& actionId
	) const;

	template<class T>
	void Register(const std::string& actionId) {
		Register(actionId, []() { return std::make_unique<T>(); });
	}

private:
	std::unordered_map<std::string, Factory> factories_;
};

class SceneStateMachineSystem {
public:
	SceneStateMachineSystem();
	// blocked ownerはEnter/時刻更新を保留。acceptGameplayInput=falseは入力queryだけを遮断し時計は継続する。
	void Update(
		SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		Player* player,
		SceneAttackRunnerSystem& attackRunnerSystem,
		ScenePrefabAnimationSystem& prefabAnimationSystem,
		float deltaTime,
		const std::unordered_set<uint64_t>& blockedEntityIds = {},
		bool acceptGameplayInput = true,
		const SceneRunUpgradeModifiers& upgrades = {},
		SceneParticleMovementObservation* movement = nullptr,
		uint64_t inputHitStunnedOwner = 0
	);
	bool RequestState(uint64_t entityId, const std::string& stateName);
	const std::string* GetCurrentState(uint64_t entityId) const;
	// 実行中のActionで判定し、作成者が付けたState名に依存しない。
	bool OwnsLocomotionPose(const SceneDocument& document, uint64_t entityId) const;
	// Stop中は離しだけを観測。入力所有を失う場合は新形式の予約も破棄する。
	void SuspendComboInput(bool discard);
	// 当該個体の未開始派生だけを破棄し、現在の攻撃や外部反応の要求は維持する。
	void DiscardComboReservation(uint64_t owner);
	void CollectLegacySkippedHitWindows(SceneDocument& document, SceneAttackRunnerSystem& attacks,
		ScenePrefabAnimationSystem& animations, const std::unordered_set<uint64_t>& blocked,
		std::vector<SceneSkippedAttackWindow>& skipped);
	bool HasPendingTransition(uint64_t entityId) const;
	void SetGuardInput(uint64_t player, bool held) { guardOwner_ = player; guardHeld_ = held; }
	// 既存の固定装備を使うPlayerではowner=0。装備枝のIDは当該Updateのみ参照する。
	void SetPickupWeapon(uint64_t owner, uint64_t weapon, bool breaking, bool deferFollowup = false) {
		if (owner != weaponOwner_ || weapon != equippedWeapon_ || breaking) deferredWeaponFollowup_.clear();
		weaponOwner_ = owner; equippedWeapon_ = weapon; breakingWeapon_ = breaking; deferWeaponFollowup_ = deferFollowup;
	}
	void ResetEntity(uint64_t entityId);
	void Clear();

private:
	struct Runtime {
		std::string currentState;
		float stateTime = 0.0f;
		std::unique_ptr<IEntityStateAction> action;
		bool initialized = false;
	};

	std::unordered_map<uint64_t, Runtime> runtimes_;
	uint64_t guardOwner_ = 0;
	bool guardHeld_ = false;
	uint64_t weaponOwner_ = 0, equippedWeapon_ = 0;
	bool breakingWeapon_ = false, deferWeaponFollowup_ = false;
	std::string deferredWeaponFollowup_;
	std::unordered_map<uint64_t, std::string> externalRequests_;
};
