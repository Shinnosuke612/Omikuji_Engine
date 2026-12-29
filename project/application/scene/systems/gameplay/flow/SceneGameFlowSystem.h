// 役割: GameFlowDirectorのRuntime state、phase進行、gameplay許可と値型Requestを所有する。
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include "../../../../../engine/scene/ScenePreparationDiagnostic.h"
#include "../../../../../engine/scene/SceneRunUpgradeRuntime.h"
#include "../../../SceneSpawnPresentation.h"

class SceneDocument;
class SceneEnemySpawnerSystem;

enum class SceneGameFlowState { Inactive, Preflight, Briefing, PreparingFirstWave, Countdown, StartCue, PhaseActive, UpgradeSelection, PhaseGap, ResultDelay, Result, Faulted };

struct SceneGameFlowTextRequest { uint64_t entityId = 0; std::string text; };
enum class SceneGameFlowMotionRequestType { Play, Reset };
struct SceneGameFlowMotionRequest { uint64_t entityId = 0; std::string clipId; SceneGameFlowMotionRequestType type = SceneGameFlowMotionRequestType::Play; };
struct SceneGameFlowWaveRequest {
	SceneSpawnPointKey point{};
	uint64_t generation = 0;
	int count = 0;
	bool holdUntilGameplay = false;
	int openingCount = 0;
	SceneFiniteSpawnRun run = SceneFiniteSpawnRun::Phase;
};
struct SceneGameFlowEntityRequest { uint64_t entityId = 0; bool active = false; };

struct SceneGameFlowResult {
	// 初回StartCue→PhaseActiveだけのpulse。callerは保持用結果へコピーする前に取り出す。
	uint64_t startedDirectorEntityId = 0;
	uint64_t startedDocumentGeneration = 0;
	bool hasDirector = false;
	bool gameplayAllowed = true;
	std::vector<SceneGameFlowTextRequest> textRequests;
	std::vector<SceneGameFlowMotionRequest> motionRequests;
	std::vector<SceneGameFlowWaveRequest> waveRequests;
	std::vector<SceneGameFlowEntityRequest> entityRequests;
	// 開始前は、この有限Waveだけをpresentation時計で進める。
	std::vector<SceneSpawnPointKey> preparationSpawnPoints;
	std::optional<SceneDistributedSpawnSettings> distributedSpawn;
	ScenePreparationDiagnostic diagnostic;
};

enum class SceneMilestonePickupState { Pending, OnGround, Selecting, Consumed };

// 通番は現在のScene・Document・Directorのラン内だけで有効。位置は確定撃破時のワールド足元。
struct SceneMilestonePickupRight {
	uint64_t milestone = 0;
	Vector3 deathPosition{};
	SceneMilestonePickupState state = SceneMilestonePickupState::Pending;
	bool guaranteedDrop = false;
};

struct SceneMilestoneHudProgress {
	uint64_t total, remaining, majorStep;
};

class SceneGameFlowSystem {
public:
	// 前段で秒時計/開始準備を更新し、finalize=trueでは時計を進めずPhase以降の結果を確定する。
	// callerは死亡判定後に必要なFrameだけ後段を一回呼ぶ。要求の適用もcallerが所有する。
	SceneGameFlowResult Update(SceneDocument& document, SceneEnemySpawnerSystem& spawnerSystem, float deltaTime, bool finalize = false, uint64_t instance = 0);
	// 待ちtokenとpoolはFlow所有。callerは同じDocument/設定を毎prepass照合する。
	bool IsAwaitingUpgrade() const { return state_ == SceneGameFlowState::UpgradeSelection; }
	const SceneUpgradeToken& UpgradeToken() const { return upgradeToken_; }
	uint64_t UpgradePanel() const { return upgradePanel_; }
	const std::vector<SceneUpgradePoolEntry>& UpgradePool() const { return upgradePool_; }
	bool MatchesUpgrade(const SceneDocument& document, const SceneUpgradeToken& token) const;
	// commitしたFrameの次prepassだけで呼ぶ。一致する待ち一件をPhaseGapへ進める。
	bool ResumeAfterUpgrade(const SceneUpgradeToken& token);
	void FailUpgrade(const std::string& issue);
	bool UsesKillMilestones() const { return killMilestones_; }
	uint64_t MilestonePlayerId() const { return milestonePlayerId_; }
	// 最終討伐と同じ更新で残った死亡個体を退場させる判定にも使う。
	uint64_t GetRemainingMilestoneKills() const { return kills_ < milestoneKillTarget_ ? milestoneKillTarget_ - kills_ : 0; }
	// 通常の残数表示と同じ区間で、未出現分を含む確定値だけをHUDへ渡す。
	std::optional<SceneMilestoneHudProgress> GetMilestoneHudProgress() const;
#if defined(DEVELOPMENT)
	double GetBattleElapsedSeconds() const { return elapsedSeconds_; }
#endif
	// 同じRun内の敵ルート・出現世代を一度だけ数え、Spawnerの枠を確定すべき時だけtrue。
	// 一更新分の致死をまとめ、勝敗確定時にこの更新の確定ドロップだけを表示に残す。
	void BeginMilestoneKillBatch() { milestonePickupSerialBeforeBatch_ = nextMilestonePickupSerial_; }
	// 敵原本の確定報酬と、有限枠の集計資格を別々に受理する。
	bool RecordKill(uint64_t enemyRoot, uint64_t activation, const Vector3& deathPosition,
		bool guaranteedDrop, bool countsTowardClear);
	bool UsesMilestonePickups() const { return milestonePickupMode_; }
	// 既存の勝利演出中は最終奇襲の現物だけ表示する。取得や選択は受け付けない。
	bool ShowsTerminalMilestoneDrop() const {
		return killMilestones_ && !milestonePickupRights_.empty() &&
			(state_ == SceneGameFlowState::ResultDelay || terminalDefeatDrop_);
	}
	uint64_t DirectorEntityId() const { return directorEntityId_; }
	const std::string& MilestonePickupPrefab() const { return milestonePickupPrefab_; }
	const std::vector<SceneMilestonePickupRight>& MilestonePickupRights() const { return milestonePickupRights_; }
	std::optional<uint64_t> RemainingToNextMilestonePickup() const;
	// 現在のランで実体を公開・回収できたときだけ状態を更新する。
	void SetMilestonePickupPlaced(uint64_t milestone, bool placed);
	bool BeginMilestonePickup(const SceneDocument& document, uint64_t instance, uint64_t milestone);
	void CommitMilestonePickup(const SceneUpgradeToken& token);
	void EndCombatOnDefeat();
	bool HoldsCombatEffects() const { return IsPhaseActive() || (killMilestones_ && IsAwaitingUpgrade()); }
	// Phase以降だけ戦闘/Event後に確定。前段は時計だけを進める。
	bool NeedsFinalize() const { return state_ == SceneGameFlowState::PhaseActive || state_ == SceneGameFlowState::PhaseGap || state_ == SceneGameFlowState::ResultDelay || state_ == SceneGameFlowState::Result; }
	bool IsGameplayAllowed() const { return gameplayAllowed_; }
	// Combatの一時効果は、gameplay許可を持つPhaseGapと戦闘中を区別する。
	bool IsPhaseActive() const { return state_ == SceneGameFlowState::PhaseActive; }
	// Result表示へ到達した時点で、RuntimeSceneがプレイ内の取得状態を破棄する。
	bool IsFinished() const { return state_ == SceneGameFlowState::Result; }
	// Runtime状態だけを初期化する。Spawner/文字の破棄や復元はcaller側のScene終了処理で行う。
	void Clear();

private:
	void BeginCountdown(const struct SceneComponent& director, SceneGameFlowResult& result);
	void AdvanceCountdown(const struct SceneComponent& director, SceneGameFlowResult& result);
	SceneGameFlowResult UpdateKillMilestones(SceneDocument& document, const struct SceneComponent& director,
		SceneEnemySpawnerSystem& spawnerSystem, float elapsed, bool finalize, uint64_t instance);
	bool Preflight(const SceneDocument& document, uint64_t directorEntityId, ScenePreparationDiagnostic& diagnostic) const;
	void BeginPhaseWaves(const struct SceneComponent& director, SceneGameFlowResult& result, bool holdUntilGameplay);
	void EnterPhase(const SceneDocument& document, const struct SceneComponent& director, SceneGameFlowResult& result);
	void Fail(ScenePreparationDiagnosticCode code, const std::string& detail);
	static std::string FormatTimer(double seconds, bool centiseconds);
	// 更新刻みが1秒以上のHUDでは整数秒を表示する。リザルトの精度は別経路で維持する。
	static std::string FormatHudTimer(double elapsedSeconds, float displayStepSeconds);

	SceneGameFlowState state_ = SceneGameFlowState::Inactive;
	uint64_t directorEntityId_ = 0;
	int phaseIndex_ = 0;
	int countdownValue_ = 0;
	uint64_t nextGeneration_ = 1;
	std::vector<uint64_t> activeWaveGenerations_;
	std::vector<SceneSpawnPointKey> activeSpawnPoints_;
	bool preparedFirstWave_ = false;
	uint64_t documentGeneration_ = 0;
	uint64_t diagnosticSerial_ = 0;
	ScenePreparationDiagnostic diagnostic_;
	double elapsedSeconds_ = 0.0;
	float stateElapsedSeconds_ = 0.0f;
	bool timerRunning_ = false;
	bool gameplayAllowed_ = true;
	SceneUpgradeToken upgradeToken_{};
	uint64_t upgradePanel_ = 0, nextSelectionSerial_ = 0;
	std::vector<SceneUpgradePoolEntry> upgradePool_;
	bool killMilestones_ = false, milestoneUpgradesDisabled_ = false;
	uint64_t kills_ = 0, regularKills_ = 0, resolvedMilestones_ = 0, milestonePlayerId_ = 0;
	uint64_t nextMilestonePickupSerial_ = 0;
	uint64_t milestonePickupSerialBeforeBatch_ = 0;
	bool terminalDefeatDrop_ = false;
	uint64_t milestoneKillTarget_ = 0;
	int killsPerUpgrade_ = 1;
	std::unordered_map<uint64_t, uint64_t> lastKillActivations_;
	bool milestonePickupMode_ = false;
	std::string milestonePickupPrefab_;
	std::vector<SceneMilestonePickupRight> milestonePickupRights_;
};
