// 役割: EnemySpawnerのRuntime専用Prefab生成と非アクティブInstance再利用を管理する。
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../../../../engine/scene/SceneDocument.h"
#include "../../../../../engine/scene/ScenePreparationDiagnostic.h"
#include "../../../SceneSpawnPresentation.h"

class SceneEnemySpawnerSystem {
public:
	enum class FiniteWaveState {
		Idle,
		Running,
		Complete,
		Failed
	};

	struct FiniteWaveStatus {
		FiniteWaveState state = FiniteWaveState::Idle;
		uint64_t generation = 0;
		int requestedCount = 0;
		int openingCount = 0;
		int activatedCount = 0;
		int activeCount = 0;
		// 全滅Completeと区別する。completedは世代内累積、presentingは現在の生存個体数。
		int appearanceCompletedCount = 0;
		int presentingCount = 0;
		bool preparationReady = false;
		std::string diagnostic;
	};

	void Update(SceneDocument& document, float deltaTime);
	// 秒単位。開始前は明示された準備Waveだけ進め、他のautoStartは動かさない。
	void Update(SceneDocument& document, const SceneSpawnUpdateContext& context);
	// 同一generationは冪等。Run種別は開幕数が0でも保持する。
	void BeginFiniteWave(
		SceneSpawnPointKey point,
		uint64_t generation,
		int requestedCount,
		bool holdUntilGameplay = false,
		int openingCount = 0,
		SceneFiniteSpawnRun run = SceneFiniteSpawnRun::Phase
	);
	void BeginFiniteWave(uint64_t spawnerEntityId, uint64_t generation, int requestedCount,
		bool holdUntilGameplay = false, int openingCount = 0, SceneFiniteSpawnRun run = SceneFiniteSpawnRun::Phase) {
		BeginFiniteWave({spawnerEntityId, 0}, generation, requestedCount, holdUntilGameplay, openingCount, run);
	}
	FiniteWaveStatus GetFiniteWaveStatus(SceneSpawnPointKey point) const;
	FiniteWaveStatus GetFiniteWaveStatus(uint64_t id) const { return GetFiniteWaveStatus({id, 0}); }
	// 世代0は非Pool。管理個体の現在世代が確認できない場合はnullopt。
	std::optional<uint64_t> GetActivationSerial(const SceneDocument& document, uint64_t rootId) const;
	// 自動生成や直接配置にはクリア枠を割り当てない。
	bool OwnsMilestoneSlot(uint64_t rootId, uint64_t activation) const;
#if defined(DEVELOPMENT)
	// 公開の更新は即時、停滞中は実時間1秒おきにだけ同じ判定を再観測する。
	bool ShouldTraceDistributedSpawn(float realDelta, double battleSeconds);
	void TraceDistributedSpawn(const SceneDocument& document, const SceneDistributedSpawnSettings& settings,
		const std::optional<SceneDistributedSpawnWorld>& world, uint64_t instance, double battleSeconds,
		uint64_t remainingKills, int nearCombatants, bool suspended);
#endif
	// 受理済みのPlayer討伐だけを管理枠に確定する。死亡演出の終了前にも呼べる。
	void ConfirmMilestoneKill(uint64_t rootId, uint64_t activation);
	// 戦闘中、既存の退場待ちがない死亡個体を返却する。討伐の確定数は退場で変更しない。
	void RetireMilestoneDeathsWithoutPresentation(SceneDocument& document, const std::function<bool(const SceneEntity&)>& shouldRetire);
	// root/子孫を値で返す。描画倍率は保存Transformへ書き込まない。
	SceneSpawnFrame BuildPresentationFrame(const SceneDocument& document, bool gameplayAllowed) const;
	ScenePreparationDiagnostic GetPreparationDiagnostic() const { return diagnostic_; }
	// 次回Updateで未完成/開始待ち個体を取消。戦闘参加済みの個体は維持する。
	void StopFiniteWave(SceneSpawnPointKey point);
	void StopFiniteWave(uint64_t id) { StopFiniteWave({id, 0}); }
	// 全体の戦闘停止中は準備を保持し、描画元の連続性だけを切る。
	void SetDistributedView(std::optional<SceneDistributedSpawnView> view);
	void DiscardDistributedViewIfSourceChanged(const std::optional<SceneDistributedSpawnView>& source);
	struct SpecialAmbush {
		SceneAmbushSiteKey site{};
		uint64_t supportFloorId = 0;
		std::string prefabPath;
		Vector3 position{};
		Quaternion rotation = MakeIdentityQuaternion();
	};
	// 検査済みの現在の下層訪問。次の準備と、当フレームの公開前の両方で照合する。
	void SetSpecialAmbush(std::optional<SpecialAmbush> ambush);
	bool HasPublishedSpecialAmbush() const { return specialAmbushPublished_; }
	// Object/Collider/Stat同期と最終カメラの確定後、描画向けsnapshotの直前に呼ぶ。
	void PublishDistributed(SceneDocument& document, const SceneDistributedSpawnSettings& settings,
		const std::optional<SceneDistributedSpawnWorld>& world,
		const std::function<bool(const SceneEntity&)>& synchronized);
	void CancelDistributedPreparation(SceneDocument& document);
	bool HasDistributedGroupReadyToPublish() const {
		return pendingGroup_ && pendingGroup_->prepared == pendingGroup_->slots.size();
	}
	bool IsDistributedPreparationEntity(uint64_t entity) const;
	std::vector<uint64_t> ConsumeResetEntityIds();
	void Clear();

private:
	enum class AppearanceState { Prepared, Growing, FullSizePending, Ready, Retired };
	struct SpawnSlot {
		Vector3 position{};
		uint64_t root = 0;
		bool spent = false;
		bool published = false;
		std::optional<SpecialAmbush> ambush;
	};
	struct Instance {
		uint64_t rootEntityId = 0;
		// 生成直後のPrefab枝を保持し、再利用時に子HitBoxを含むAuthoring値へ戻す。
		std::unordered_map<uint64_t, SceneEntity> baselineEntities;
		uint64_t activationSerial = 0;
		uint64_t waveGeneration = 0;
		float elapsed = 0.0f;
		float scale = 1.0f;
		float startScale = 0.0f;
		float duration = 0.5f;
		bool easeOut = true;
		bool scaleUp = false;
		bool holdUntilGameplay = false;
		bool milestoneKillCounted = false;
		bool specialAmbush = false;
		std::string specialPrefabPath;
		int ringSlot = -1;
		AppearanceState appearance = AppearanceState::Ready;
	};

	struct Runtime {
		float timer = 0.0f;
		int spawnedInitial = 0;
		uint32_t spawnIndex = 0;
		std::vector<Instance> instances;
		FiniteWaveStatus finiteWave;
		int openingCount = 0;
		SceneFiniteSpawnRun run = SceneFiniteSpawnRun::Phase;
		int milestoneConfirmedKills = 0;
		int milestoneUncountedActive = 0;
		bool holdUntilGameplay = false;
		bool cancelPending = false;
		bool stopped = false;
		std::string validatedPrefabPath;
		std::vector<SpawnSlot> slots;
		std::string distributedPrefab;
		bool firstGroupPublished = false;
		uint64_t eligibleSince = 0;
	};
	struct PrefabBounds {
		Vector3 min{}, max{};
		std::vector<ColliderSweepShape> solidShapes;
		Quaternion rootRotation = MakeIdentityQuaternion();
		bool enemyRoot = false;
		float solidBottom = 0.0f;
	};
	struct PendingGroup {
		SceneSpawnPointKey spawner{};
		std::vector<size_t> slots;
		size_t prepared = 0;
		bool opening = false;
		std::optional<SpecialAmbush> ambush;
		uint64_t preparedAmbushRoot = 0;
	};
	void Fail(SceneSpawnPointKey point, Runtime& runtime, ScenePreparationDiagnosticCode code, const std::string& detail);
	void AdvanceInstances(SceneDocument& document, SceneSpawnPointKey point, Runtime& runtime, float deltaTime, bool gameplayAllowed);
	void RefreshStatus(const SceneDocument& document, Runtime& runtime);
	void CancelPending(SceneDocument& document, Runtime& runtime);
	bool ActivateInstance(SceneDocument& document, SceneSpawnPointKey point, const SceneEnemySpawnPoint& settings,
		Runtime& runtime, Instance* reusable, const Vector3& position, bool finite, bool prepared = false);
	bool PrepareDistributedLayout(const SceneResolvedEnemySpawnPoint& resolved, Runtime& runtime);
	bool LoadDistributedBounds(const std::string& path);
	bool CanPrepareAmbush(const PendingGroup& group, const SceneDistributedSpawnWorld& world) const;
	Vector3 AmbushRootPosition(const SpecialAmbush& ambush) const;
	void UpdateDistributed(SceneDocument& document, const SceneSpawnUpdateContext& context, float elapsed);
	void FailDistributedPreparation(SceneDocument& document, const char* reason, size_t missing);
	bool CanPrepareGroup(const Runtime& runtime, const std::vector<size_t>& slots, const SceneDistributedSpawnSettings& settings,
		const SceneDistributedSpawnWorld& world, double& closestDistanceSq
#if defined(DEVELOPMENT)
		, const char** rejectedBy = nullptr
#endif
	) const;

	void UpdateFiniteWave(
		SceneDocument& document,
		SceneSpawnPointKey point,
		const SceneEnemySpawnPoint& spawner,
		Runtime& runtime,
		float deltaTime
	);

	bool RestoreInstance(
		SceneDocument& document,
		const Instance& instance,
		const Vector3& spawnPosition
	);
	Instance CaptureInstance(
		const SceneDocument& document,
		uint64_t rootEntityId
	) const;

	// 同じ所有Entity内でも、各座標点の有限世代・時計・プールは独立する。
	std::unordered_map<SceneSpawnPointKey, Runtime, SceneSpawnPointKeyHash> runtimes_;
	std::vector<uint64_t> resetEntityIds_;
	uint64_t documentGeneration_ = 0;
	uint64_t activationSerial_ = 0;
	uint64_t diagnosticSerial_ = 0;
	ScenePreparationDiagnostic diagnostic_;
	std::optional<SceneDistributedSpawnView> previousDistributedView_, distributedView_;
	std::optional<PendingGroup> pendingGroup_;
	std::optional<SpecialAmbush> specialAmbush_;
	bool specialAmbushPublished_ = false;
	std::unordered_map<std::string, PrefabBounds> distributedBounds_;
	std::unordered_set<std::string> unusableAmbushPrefabs_;
	uint64_t distributedUpdate_ = 0;
	float distributedCooldown_ = 0.0f;
#if defined(DEVELOPMENT)
	float distributedTraceWait_ = 0.0f;
	double distributedTraceRealTime_ = 0.0;
	double distributedLastPublishTime_ = 0.0;
	bool distributedPublishedForTrace_ = false;
#endif
};
