// 役割: AttackSetの実行時刻、HitBox Payload、攻撃移動をEntity単位で所有する。
#pragma once

#include "../../../../../engine/math/Matrix4x4.h"
#include <cstdint>
#include <optional>
#if defined(DEVELOPMENT)
#include <span>
#include <string_view>
#endif
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../../../../engine/math/Vector3.h"
#include "../../../../../engine/scene/SceneDocument.h"
#include "../../../../../engine/scene/SceneRunUpgradeRuntime.h"

class ScenePhysicsSystem;
struct SceneSampledAttackContact;
class ScenePrefabAnimationSystem;
class Player;
struct PhysicsBody;
class Object3d;
class SceneStatSystem;
struct SceneRuntimeObjectBinding;
struct SceneParticleMovementObservation;
struct SceneCombatHitEvent;

// 発火時の実行と音素材を値で渡す。再生や素材のロードは呼出側が所有する。
struct SceneAttackAudioRequest {
	uint64_t documentGeneration = 0;
	uint64_t ownerId = 0;
	uint64_t attackSetEntityId = 0;
	uint64_t executionId = 0;
	std::string clipPath;
};

// 実行時計の一つの進行区間。Particle側が指定時刻の通過を判定する。
struct SceneAttackTimeInterval {
	uint64_t attackSetEntityId = 0;
	uint64_t documentGeneration = 0;
	std::string attackName;
	bool fromStart = false;
	float previousTime = 0.0f;
	float currentTime = 0.0f;
	uint64_t ownerId = 0;
	uint64_t executionId = 0;
	int loopCount = 0;
	SceneAttackRecoveryTiming recoveryTiming{};
	uint64_t animationTargetId = 0;
	std::string animationName;
};
struct SceneSkippedAttackWindow {
	uint64_t ownerId = 0, boxId = 0, executionId = 0;
	uint32_t windowIndex = 0;
	float frameSeconds = 0.0f;
	SceneAttackHitWindow window;
	std::string bodyAnimation;
	std::optional<SceneComponent> colliderBaseline, payloadBaseline;
};
struct SceneAttackEffectRequest {
	uint64_t ownerEntityId = 0;
	uint64_t spawnEntityId = 0;
	std::string particleEffectPath;
	Vector3 localOffset{};
	std::string groundPrefabPath;
	float groundProbeDistance = 0.0f;
	float groundPrefabLifetime = 0.0f;
	std::string groundEffectType;
	float groundCrackRadius = 0.0f;
	uint32_t groundCrackPrimaryBranchCount = 0;
	uint32_t groundCrackSegmentsPerBranch = 0;
	float groundCrackBranchProbability = 0.0f;
	float groundCrackWidth = 0.0f;
	float groundCrackLifetime = 0.0f;
	float groundCrackSurfaceOffset = 0.0f;
	std::optional<Vector3> worldPosition; // 地形との接触時に確定した演出位置。
};

class SceneAttackRunnerSystem {
public:
#if defined(DEVELOPMENT)
	// TEMP: 物理分割接続後、通常の区間サンプルと補足を実機比較できたら撤去する。
	static void TraceSkippedHitWindows(uint64_t generation, uint64_t owner, uint64_t execution, int loop,
		std::string_view attack, std::span<const SceneAttackHitWindow> windows,
		float previous, float current, bool previousWasSampled);
#endif
	// 後隙補正は開始時にコピーする。以後の倍率変更/プレイ終了で実行中の時計を再計算しない。
	bool Start(
		SceneDocument& document,
		uint64_t ownerEntityId,
		uint64_t attackSetEntityId,
		const std::string& attackName,
		const SceneRunUpgradeModifiers& upgrades = {}, bool equippedWeapon = false
	);
	// 武器枝内で攻撃を解決する。地上でRuntimeが止めたAnimatorだけは予約時に許容する。
	static bool CanStartEquippedAttack(const SceneDocument& document, uint64_t weaponId, const std::string& attackName,
		const std::unordered_set<uint64_t>* pausedGroundAnimators = nullptr);
	// 出現中ownerの時刻/HitWindow/演出開始を保留する。状態は破棄しない。
	std::vector<SceneAttackTimeInterval> Advance(
		SceneDocument& document,
		ScenePrefabAnimationSystem& prefabAnimationSystem,
		float deltaTime,
		const std::unordered_set<uint64_t>& blockedEntityIds = {},
		std::vector<SceneSkippedAttackWindow>* skipped = nullptr
	);
	void ApplyMotion(
		SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		Player* player,
		const Vector3& playerInputDirection,
		float deltaTime,
		SceneParticleMovementObservation* movement = nullptr
	);
	// 既存実行だけを継続。新規Start/HitWindow/Loopは停止し、方向は入口で固定する。
	void BeginDeathContinuation(SceneDocument& document, const std::vector<SceneRuntimeObjectBinding>& bindings,
		const std::unordered_set<uint64_t>& participants);
	std::vector<SceneAttackTimeInterval> AdvanceDeathContinuation(SceneDocument& document, float worldDelta);
	// 終了ownerのXZ解除は呼出側がPhysics後に行う。Yには触れない。
	std::vector<uint64_t> ApplyDeathContinuationMotion(SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings, float worldDelta);
	const std::unordered_set<uint64_t>& DeathAnimationTargets() const { return deathAnimationTargets_; }
	std::vector<SceneAttackEffectRequest> ConsumeDeathEffectRequests();
	void ClearDeathContinuation();
	// 装備枝の槍だけがワールド軌道を所有する。通常のAnimator評価後、Object同期前に呼ぶ。
	void UpdateSpearWorld(SceneDocument&, const ScenePhysicsSystem&, const std::vector<SceneRuntimeObjectBinding>&,
		const std::unordered_set<uint64_t>& blocked, float delta, std::vector<SceneSampledAttackContact>& contacts,
		std::unordered_map<uint64_t, Vector3>& pulls);
	bool IsSpearAction(uint64_t owner, uint64_t generation) const;
	bool CanContinueSpear(uint64_t owner, uint64_t weapon, uint64_t generation, const std::string& next) const;
	// 初段の終端に実際に接地した位置だけを記録する。座標と床IDは連続する切り上げへ一度だけ渡す。
	void ObserveSwordBackflipAnchor(const SceneDocument&, const ScenePhysicsSystem&, const PhysicsBody&,
		uint64_t owner, uint64_t weapon, bool continuous);
	bool CanCarrySwordBackflipAnchor(uint64_t owner, uint64_t weapon, uint64_t generation, const std::string& next) const;
	// 離陸の区切りと実接地はRuntimeのPhysics前後だけで適用する。
	std::optional<float> SwordLaunchFraction(uint64_t owner, uint64_t generation, float delta) const;
	// 空中派生の移動所有中だけ、Playerの自発移動・ジャンプを止める。攻撃入力とカメラは別経路。
	bool IsSwordAirAction(uint64_t owner, uint64_t generation) const;
	bool LaunchSwordBackflip(const SceneDocument&, const ScenePhysicsSystem&, PhysicsBody&, uint64_t owner);
	bool CanCarrySwordDive(uint64_t owner, uint64_t weapon, uint64_t generation, const std::string& next) const;
	std::string QueueSwordDive(uint64_t owner, uint64_t generation);
	void PrepareSwordDive(const SceneDocument&, const ScenePhysicsSystem&, PhysicsBody&, uint64_t owner, float delta);
	bool FinishSwordAirPhysics(SceneDocument&, const ScenePhysicsSystem&, PhysicsBody&, uint64_t owner, bool continuous);
	// 空中終段の武器はRunner時刻から一度だけ再サンプルし、着弾前の時計を通常Animatorに任せない。
	uint64_t SampleSwordDiveWeapon(SceneDocument&, uint64_t owner) const;
	std::optional<Vector3> GetSpearVortexCenter(const SceneAttackTimeInterval&) const;
	struct AttackShakeRequest {
		uint64_t generation = 0, owner = 0, weapon = 0, execution = 0;
		float strength = 0.0f, duration = 0.0f;
	};
	std::vector<AttackShakeRequest> ConsumeAttackShakes();
	bool IsRunning(uint64_t ownerEntityId) const;
	// 同じ世代/owner/AttackSet/定義の通常実行だけを読取照合。終了/死亡継続は含めない。
	bool IsRunning(uint64_t ownerEntityId, uint64_t attackSetEntityId,
		const std::string& attackName, uint64_t documentGeneration) const;
	bool IsFinished(uint64_t ownerEntityId) const;
	// 装備耐久が尽きた実行は残りの通常区間を終えてから破棄する。
	void FinishWithoutLoop(uint64_t ownerEntityId);
	uint64_t GetExecutionId(uint64_t ownerEntityId) const;
	// 巻き戻し・派生・強制停止で別のPoseに変わった更新を、描画側が採取しないための照合。
	bool MatchesAttackPose(const SceneAttackTimeInterval& interval) const;
	// 通常のPlayer攻撃開始直後に一度だけ評価。成功時は移動軸を固定し、表示用の正面を返す。
	std::optional<Vector3> ResolvePlayerStartFacing(const SceneDocument& document, const SceneEntity& owner,
		const Object3d& object, const Vector3& moveInput, const SceneStatSystem& stats,
		const std::unordered_set<uint64_t>& spawnBlocked, const std::unordered_set<uint64_t>& deathBlocked);
	// 実際に選んだ敵を同じ通常実行の間だけ読む。失効後の再選定は行わない。
	uint64_t GetCombatFocusTarget(uint64_t owner, uint64_t generation) const;
	void InvalidateCombatFocusTarget(uint64_t owner);
	// 次段入力は、この実行で補正が成立した場合だけ開始前の正面を使う。
	std::optional<Vector3> GetComboForward(uint64_t owner, uint64_t generation) const;
	bool IsInGuardRecovery(uint64_t ownerEntityId) const;
	float GetTime(uint64_t ownerEntityId) const;
	// 同一実行の実効時刻を返す。即時方式・攻撃が失効した場合は0秒。
	float GetWeaponBreakDeadline(const SceneDocument& document, uint64_t owner, uint64_t weapon, uint64_t execution) const;
	// 同一Documentの現在の攻撃だけを参照。名前の借用は次の更新まで。
	const std::string* GetBodyAnimation(uint64_t owner, uint64_t generation, float& time) const;
	float GetDuration(uint64_t ownerEntityId) const;
	// 開始時snapshotで明示指定のコンボ時刻だけを変換する。未実行なら入力値を返す。
	float MapRecoveryTime(uint64_t ownerEntityId, float authoredTime) const;
	// legacy Stateも同じHit/Effect保護終端を使う。保存値は変更しない。
	static SceneAttackRecoveryTiming RecoveryTiming(const SceneAttackDefinition& definition, float multiplier);
	void SetLoopRequested(uint64_t ownerEntityId, bool requested);
	std::vector<SceneAttackEffectRequest> ConsumeEffectRequests();
	// 通常Advanceが通過した振り音を一度だけ取得。死亡継続では発行しない。
	std::vector<SceneAttackAudioRequest> ConsumeSwingAudioRequests();
	// 今回受理された命中を、破壊・状態切替で実行を破棄する前に渡す。
	std::optional<SceneAttackAudioRequest> ConsumeHitAudioRequest(const SceneCombatHitEvent& hit);
	void Stop(SceneDocument& document, uint64_t ownerEntityId);
	void ResetEntity(SceneDocument& document, uint64_t entityId);
	void Clear(SceneDocument* document = nullptr);

private:
	struct HitBoxSnapshot {
		uint64_t entityId = 0;
		bool active = false;
		float damage = 0.0f;
		float poiseDamage = 0.0f;
		float knockback = 0.0f;
		float verticalKnockback = 0.0f;
		float hitStopDuration = 0.0f;
		std::string reactionTag;
		std::string knockbackDirectionMode;
		Vector3 knockbackLocalDirection{};
		std::string hitPolicy;
		float targetCooldown = 0.0f;
		bool hasColliderHalfSizeSnapshot = false;
		Vector3 colliderHalfSize{};
	};

	// この実行が借りたColliderだけを、同じDocument世代/localIdへ復元する。
	struct GeometrySnapshot {
		bool valid = false;
		uint64_t generation = 0, colliderId = 0, executionId = 0;
		std::string shape;
		Vector3 offset{}, halfSize{};
		float radius = 0;
		Quaternion rotation{0, 0, 0, 1};
	};
	struct ActiveWindow {
		GeometrySnapshot geometry;
		size_t windowIndex = 0;
		uint64_t entityId = 0;
		bool usesLegacyPayload = false;
		HitBoxSnapshot legacySnapshot{};
	};

	struct Runtime {
		struct SwordBackflipAnchor {
			Vector3 groundPosition{}, forward{};
			uint64_t floorId = 0;
		};
		uint64_t documentGeneration = 0;
		std::unordered_set<uint64_t> invalidGeometryTargets;
		uint64_t attackSetEntityId = 0;
		uint64_t animationTargetEntityId = 0;
		uint64_t facingTargetEntityId = 0;
		SceneAttackDefinition definition{};
		SceneSpearComboSettings spear{};
		SceneSwordBackflipSettings swordBackflip{};
		std::optional<SwordBackflipAnchor> swordAnchor;
		std::optional<float> swordEarlyLandingTime;
		bool swordAnchorObserved = false;
		bool swordLaunchAttempted = false, swordAirborne = false, swordAirEnded = false, swordDiveQueued = false;
		bool swordDive = false, swordImpact = false, shakeIssued = false;
		float swordDiveRemaining = 0.0f, swordDivePoseSeconds = 0.0f;
		// 次の承認済み入力へ値だけを渡す。装備枝やColliderのポインタを保持しない。
		Vector3 center{}, launchOrigin{}, launchDirection{}, releaseLocal{}, terminalLocal{};
		Matrix4x4 releaseBasis{};
		float travelled = 0, apex = 0, spearRange = 1;
		bool released = false, centerValid = false, halted = false, landed = false, floorValid = false;
		Vector3 floorPoint{};
		SceneAttackRecoveryTiming recoveryTiming{};
		float time = 0.0f;
		float previousTime = 0.0f;
		float appliedMotionProgress = 0.0f;
		uint64_t attackExecutionId = 0;
		bool started = false;
		bool animationStarted = false;
		bool axesCaptured = false;
		bool startFacingEvaluated = false;
		uint64_t combatFocusTarget = 0;
		std::optional<Vector3> preCorrectionForward;
		bool finished = false;
		bool deathContinuing = false;
		bool deathEndPending = false;
		bool loopRequested = false;
		bool finishWithoutLoop = false;
		bool swingAudioIssued = false;
		bool hitAudioIssued = false;
		int loopCount = 0;
		float elapsedTime = 0.0f;
		Vector3 forward = { 0.0f, 0.0f, 1.0f };
		Vector3 right = { 1.0f, 0.0f, 0.0f };
		Vector3 startForward = { 0.0f, 0.0f, 1.0f };
		std::vector<ActiveWindow> activeWindows;
	};

	static float GetDuration(const SceneAttackDefinition& definition);
	static float MotionProgress(const Runtime& runtime);
	static SceneEntity* ResolveEntity(
		SceneDocument& document,
		uint64_t entityId,
		const std::string& entityName
	);
	static void ResolvePlanarAxes(
		const SceneRuntimeObjectBinding* binding,
		Vector3& forward,
		Vector3& right
	);
	void DeactivateWindow(SceneDocument& document, ActiveWindow& activeWindow);
	void DeactivateActiveWindows(SceneDocument& document, Runtime& runtime);
	void UpdateHitWindows(SceneDocument& document, Runtime& runtime);

	std::unordered_map<uint64_t, Runtime> runtimes_;
	// キーなしだけの既存攻撃では全Runtimeの排他走査を増やさない。
	size_t keyedActiveCount_ = 0;
	std::vector<SceneAttackEffectRequest> effectRequests_;
	std::vector<SceneAttackAudioRequest> swingAudioRequests_;
	std::vector<AttackShakeRequest> attackShakeRequests_;
	uint64_t nextAttackExecutionId_ = 1;
	bool deathContinuation_ = false;
	std::unordered_set<uint64_t> deathAnimationTargets_;
	std::vector<SceneAttackEffectRequest> deathEffectRequests_;
};
