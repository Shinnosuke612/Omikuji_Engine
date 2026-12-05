// 役割: 攻撃EffectとParticleコンポーネントの発生・持続を既存描画系へ橋渡しする。
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../../../engine/particle/ParticleEffectResource.h"
#include "../../../../engine/effect/RaymarchVolumeRenderer.h"
#include "../gameplay/combat/SceneAttackRunnerSystem.h"
#include "../gameplay/combat/SceneCombatSystem.h"
#include "../gameplay/combat/SceneHitReactionSystem.h"

class SceneDocument;
class ScenePhysicsSystem;
struct SceneComponent;
struct SceneEntity;
struct SceneParticleRule;
struct SceneParticleMovementFrame;

// 描画側へ渡すだけの値。形状・寿命・GPUリソースの所有はEffect Render側に置く。
struct SceneGroundCrackSpawnRequest {
	Vector3 position{};
	Vector3 normal{ 0.0f, 1.0f, 0.0f };
	float radius = 0.0f;
	uint32_t primaryBranchCount = 0;
	uint32_t segmentsPerBranch = 0;
	float branchProbability = 0.0f;
	float width = 0.0f;
	float lifetime = 0.0f;
	float surfaceOffset = 0.0f;
	uint32_t seed = 0;
};

struct SceneWeaponSelectionAuraKey {
	uint64_t instance = 0, generation = 0, candidateId = 0;
	std::string effectPath;
	bool operator==(const SceneWeaponSelectionAuraKey&) const = default;
};

// HUDが同一主フレームの白四角を省くための提出結果。
struct SceneWeaponSelectionAuraDraw {
	uint64_t instance = 0, generation = 0, candidateId = 0, renderSerial = 0;
	bool submitted = false;
};

class SceneRuntimeEffectSystem {
public:
	void Spawn(
		SceneDocument& document,
		const ScenePhysicsSystem& physicsSystem,
		const std::vector<SceneAttackEffectRequest>& requests
	);
	// Combatが確定したHit位置へ、攻撃時刻Effectとは独立したImpact Particleを出す。
	// 飛来の非ダメージ接触に既存の命中粒子だけを表示する。
	void SpawnWeaponFlightHit(const Vector3& worldPosition);
	void SpawnHitEffects(const std::vector<SceneCombatHitEvent>& events);
	// Play準備でCPU素材を解決し、受理時は準備済みの値から固定世界位置へ発生する。
	void PrepareWeaponBreakParticle(const std::string& path);
	void SpawnWeaponBreakParticle(const std::string& path, const Vector3& position,
		SceneReplayParticleOwner owner, uint64_t swapSerial);
	// 地上目印の一粒だけを所有し、装備・無効化・Play終了でハンドルを解放する。
	void UpdateGroundWeaponMarkers(const SceneDocument& document, uint64_t equippedWeaponId);
	void RemoveGroundWeaponMarker(uint64_t markerEntityId);
	void ClearGroundWeaponMarkers();
	// 通常Playの候補確定後に一度だけ更新。deltaは戦闘スローを掛けない表示秒。
	void SyncWeaponSelectionAura(const std::optional<SceneWeaponSelectionAuraKey>& key, float delta);
	// ポスト処理後の表示RTVと読み取り専用主深度を結合してから呼ぶ。新規提出時だけtrue。
	bool DrawWeaponSelectionAuraToDisplay(const Matrix4x4& world, const Vector3& localCenter, Camera* camera, uint64_t renderSerial);
	const SceneWeaponSelectionAuraDraw& GetWeaponSelectionAuraDraw() const { return selectionAuraDraw_; }
	void ClearWeaponSelectionAura();
	struct DeathParticleSourceSample {
		Vector3 origin{};
		uint64_t incarnation = 0;
		std::optional<uint64_t> poolActivation;
	};
	// 表示が存在する同じ敵の最終ワールド原点を借用する。不明・退場時はnullopt。
	using DeathParticleSourceResolver = std::function<std::optional<DeathParticleSourceSample>(uint64_t)>;
	void SpawnDeathEffects(
		const SceneDocument& document,
		const std::vector<SceneDeathEffectRequest>& requests,
		const DeathParticleSourceResolver& resolveSource
	);
	// 追加発生と位置公開をPhysics・死亡処理後に一度行う。秒が0なら失効の照合だけ行う。
	void UpdateDeathParticleSources(const SceneDocument&, float delta, const DeathParticleSourceResolver&);
	// 通常PlayでCombat直前に記録し、Combatと通常Eventの後に一度だけ照合する。
	void CaptureParticleDamageBaseline(const SceneDocument& document, const SceneHealthSystem& health);
	void SpawnComponentParticles(const SceneDocument& document, const SceneHealthSystem& health,
		const std::unordered_set<uint64_t>& playerDamageReceivers, uint64_t playerEntityId,
		const std::vector<SceneAppliedKnockback>& appliedKnockbacks);
	// 通常攻撃と死後継続の区間を、それぞれの更新位置で一度だけ処理する。
	void SpawnAttackTimeParticles(const SceneDocument& document, const std::vector<SceneAttackTimeInterval>& intervals);
	// 確定姿勢の武器一実行だけを更新。未提出の実行は放出を終了し、発生済みの粒は保持する。
	using EquippedAttackParticleOrigin = std::function<std::optional<Vector3>(const SceneParticleRule&)>;
	void UpdateEquippedAttackParticles(const SceneDocument&, const SceneAttackTimeInterval*, uint64_t weaponIncarnation,
		const EquippedAttackParticleOrigin&);
	using RaymarchWorldResolver = std::function<std::optional<Matrix4x4>(uint64_t)>;
	// 時刻条件はRunnerが確定済み。武器表示の最終姿勢が得られた時点で発光を開始する。
	void FlushAttackRaymarchVolumes(const SceneDocument& document, const RaymarchWorldResolver& renderWorld);
	// 汎用DeathResponseの入口。敵のDeathPresentationと同じ生存期間では一回だけ固定発生。
	void SpawnDeathParticles(const SceneDocument& document, uint64_t entityId);
	// 主Sceneの確定済みLive秒だけ受け付ける。非Live更新では未記録の要求を破棄する。
	void BeginComponentGpuStep(const SceneDocument* document, uint64_t sceneInstance, float liveDelta);
	// 新規発火より前に呼び、通常所有と死亡固定位置を別々のワールド時計で進める。
	void AdvanceComponentEmitters(const SceneDocument& document, float ownerDelta, float deathDelta);
	// 作成・時計はUpdate側。最終Transformから平行移動だけ反映し、そのフレームの表示値を公開する。
	void PublishRaymarchVolumes(const SceneDocument& document, const RaymarchWorldResolver& renderWorld);
	const std::vector<RaymarchVolumeDrawItem>& RaymarchVolumes() const { return raymarchDrawItems_; }
	void ClearRaymarchVolumes();
	// 確定した正のLive stepを一度だけ借用する。移動行の持続は停止判定後にここで進める。
	void UpdateMovementParticles(const SceneDocument& document, const SceneParticleMovementFrame& frame);
	// Combat確定後の溜め状態を借用する。終了時は追加放出だけを止める。
	// 受付の終了は負のprogress。成功一回のCPU発生は戦闘時計から独立して動く。
	void UpdateGuardParticles(const SceneDocument& document, const SceneEntity& player, float progress, bool success);
	void ClearGuardParticles();
	void UpdateChargeParticles(const SceneDocument& document, float delta,
		const std::function<bool(uint64_t)>& isWindingUp);
	// 正のLive更新の確定位置だけを公開し、無効な発生元は最後の公開値で切り離す。
	void PublishParticleSourceTranslations(const SceneDocument& document);
	// PoolのID再利用とScene/Playの終了で監視だけを破棄し、発生済み粒子はParticleManagerに任せる。
	void ResetParticleEntity(uint64_t entityId);
	void ResetParticleComponents();
	std::vector<SceneGroundCrackSpawnRequest> ConsumeGroundCrackRequests();
	void Advance(SceneDocument& document, float deltaTime);
	void Clear(SceneDocument* document = nullptr);

private:
	std::optional<SceneWeaponSelectionAuraKey> selectionAuraKey_;
	SceneWeaponSelectionAuraDraw selectionAuraDraw_;
	uint64_t selectionAuraHandle_ = 0;
	std::string selectionAuraPreparedPath_;
	std::optional<ParticleEffectDesc> selectionAuraEffect_; // 汎用一発素材のキャッシュと寿命契約を分ける。
	struct GuardRing { std::string group; uint64_t handle = 0; };
	std::unordered_map<size_t, GuardRing> guardRings_;
	struct GroundWeaponMarker { std::string path, group; uint64_t handle = 0; };
	std::unordered_map<uint64_t, GroundWeaponMarker> groundWeaponMarkers_;
	std::unordered_map<std::string, ParticleEffectDesc> weaponBreakParticles_;
	bool StartComponentParticle(const SceneDocument& document, const SceneEntity& owner, const SceneComponent& component,
		size_t row, const SceneEntity& source, const Vector3* horizontalKnockback = nullptr, bool onDeath = false,
		const Vector3* movementDelta = nullptr, const DeathParticleSourceSample* deathSource = nullptr);
	void StartDeathParticles(const SceneDocument&, uint64_t entityId, const DeathParticleSourceResolver*);
	bool EmitBackwardSideBurst(const ParticleEffectDesc& effect, const Vector3& position, const Vector3& movementDelta,
		const std::optional<ParticleManager::SourceTranslationAtSpawn>& sourceTranslation);
	// 初回の有効な吹き出しまで初期化せず、素材の粒子抽選とは別の系列を使う。
	std::optional<std::mt19937> moveSideRandom_;
	const ParticleEffectDesc* FindComponentEffect(const std::string& path);
	const RaymarchVolumeEffectDesc* FindRaymarchEffect(const std::string& path);
	bool StartRaymarchVolume(const SceneDocument& document, const SceneEntity& owner,
		const SceneComponent& component, size_t row, const SceneEntity& source,
		const RaymarchVolumeEffectDesc& effect, bool fixedOnDeath, const Matrix4x4* renderWorld = nullptr);
	struct LiveRaymarchVolume {
		RaymarchVolumeDrawItem draw;
		SceneParticleRule rule;
		uint64_t owner = 0, component = 0, source = 0;
		size_t row = 0;
		Vector3 sourceOrigin{}, volumeOrigin{};
		float lifetime = 0.0f;
		bool fixedOnDeath = false;
		bool usesRenderWorld = false;
	};
	struct AttackRaymarchRequest {
		uint64_t generation = 0, owner = 0, component = 0, source = 0;
		size_t row = 0;
		SceneParticleRule rule;
	};
	std::vector<AttackRaymarchRequest> attackRaymarchRequests_;
	std::unordered_map<std::string, std::optional<RaymarchVolumeEffectDesc>> raymarchEffects_;
	std::vector<LiveRaymarchVolume> raymarchVolumes_;
	std::vector<RaymarchVolumeDrawItem> raymarchDrawItems_;
	uint64_t raymarchSerial_ = 0, raymarchGeneration_ = 0;
	bool EmitComponentParticles(const SceneParticleRule& rule, const ParticleEffectDesc& effect, const Vector3& position,
		uint32_t count, const Vector3* horizontalKnockback,
		const std::optional<ParticleManager::SourceTranslationAtSpawn>& sourceTranslation);
	std::optional<ParticleManager::ComponentGpuRow> QueueComponentGpuBurst(const SceneDocument& document,
		const SceneEntity& owner, const SceneComponent& component, size_t row, const SceneEntity& source,
		const ParticleEffectDesc& effect, const Vector3& position, bool fixedOnDeath);
	struct ComponentGpuRule {
		ParticleManager::ComponentGpuRow key;
		SceneParticleRule rule;
		bool fixedOnDeath = false;
	};
	// 同じScene/行でも設定変更とPool再利用は別のGPU実体として扱う。
	std::vector<ComponentGpuRule> componentGpuRules_;
	uint64_t componentGpuSceneInstance_ = 0, componentGpuDocumentGeneration_ = 0, componentGpuRuleSerial_ = 0;
	bool componentGpuStepOpen_ = false;
	std::optional<ParticleManager::SourceTranslationAtSpawn> CaptureParticleSourceTranslation(
		const SceneDocument& document, const SceneEntity& source, const Matrix4x4& world);
	// 同じEntity IDの生存期間ごとに一つ。旧値の解放後も生存粒が値を保持する。
	std::unordered_map<uint64_t, std::shared_ptr<ParticleManager::SourceTranslation>> particleSourceTranslations_;
	struct DeathParticleSource {
		uint64_t documentGeneration = 0, incarnation = 0;
		std::optional<uint64_t> poolActivation;
		std::shared_ptr<ParticleManager::SourceTranslation> translation;
	};
	// 最後の表示位置は粒が共有保持する。監視の削除後は同じIDの復元先から更新しない。
	std::unordered_map<uint64_t, DeathParticleSource> deathParticleSources_;
	struct ComponentEmitter {
		uint64_t ownerId = 0, componentLocalId = 0, sourceId = 0;
		size_t row = 0;
		SceneParticleRule rule;
		std::optional<Vector3> fixedPosition, horizontalKnockback;
		Vector3 deathFollowOffset{};
		std::shared_ptr<ParticleManager::SourceTranslation> deathFollowSource;
		bool deathFollowJustStarted = false;
		std::optional<ParticleManager::ComponentGpuRow> gpuRow;
		double elapsed = 0.0, lastInterval = 0.0;
	};
	// trueなら所有中。sourceは追従型だけで必要となる。
	bool AdvanceComponentEmitter(ComponentEmitter& emitter, const SceneDocument& document,
		const SceneEntity* source, float delta, const ParticleManager::SourceTranslationAtSpawn* deathFollow = nullptr);
	void ForgetParticleMovement(uint64_t entityId);
	struct MovementRow {
		enum class Phase { AwaitStop, Stopped, Moving };
		Phase phase = Phase::AwaitStop;
		bool started = false;
		double cooldownRemaining = 0.0;
		double observedMovingSeconds = 0.0;
	};
	struct MovementOwner {
		uint64_t componentLocalId = 0;
		std::vector<SceneParticleRule> rules;
		std::vector<MovementRow> rows;
		bool seen = false;
	};
	uint64_t movementSceneInstanceId_ = 0, movementDocumentGeneration_ = 0;
	std::unordered_map<uint64_t, MovementOwner> movementOwners_;
	std::vector<ComponentEmitter> componentEmitters_;
	struct EquippedAttackEmitter {
		double seconds = 0.0;
		bool started = false;
	};
	uint64_t equippedParticleGeneration_ = 0, equippedParticleExecution_ = 0, equippedParticleWeapon_ = 0;
	uint64_t equippedParticleIncarnation_ = 0;
	int equippedParticleLoop_ = 0;
	std::unordered_map<size_t, EquippedAttackEmitter> equippedAttackEmitters_;
	std::unordered_set<uint64_t> deathParticleOwners_;
	struct StartedParticle {
		uint64_t componentLocalId = 0;
		bool seen = false;
		bool gpuStarted = false;
	};
	struct ParticleDamageBaseline {
		uint64_t componentLocalId = 0;
		uint64_t damageRevision = 0;
	};
	// Entity IDをキーにし、同じ実体の中でもParticleのlocalIdを照合する。
	std::unordered_map<uint64_t, StartedParticle> startedParticleEntities_;
	std::unordered_map<uint64_t, ParticleDamageBaseline> particleDamageBaseline_;
	// Play中は読取失敗も記憶し、同じ無効参照を被弾ごとに読み直さない。
	std::unordered_map<std::string, std::optional<ParticleEffectDesc>> particleEffects_;
	struct RuntimeGroundPrefab {
		uint64_t rootEntityId = 0;
		float remainingLifetime = 0.0f;
	};
	std::vector<RuntimeGroundPrefab> groundPrefabs_;
	std::vector<SceneGroundCrackSpawnRequest> groundCrackRequests_;
	uint32_t groundCrackSpawnSerial_ = 0;
};
