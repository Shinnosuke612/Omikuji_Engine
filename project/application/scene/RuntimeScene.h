// 役割: SceneDocumentを実行時オブジェクトへ反映し、更新と描画を管理する。
#pragma once
#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include "../../engine/math/Matrix4x4.h"
#include "../../engine/effect/WeaponTrailRenderer.h"
#include "../../engine/scene/BaseScene.h"
#include "GameCameraPreferences.h"
#include "SceneRuntimeObjectBinding.h"
#include "SceneSpawnPresentation.h"
#include "systems/gameplay/ai/SceneAgentSystem.h"
#include "systems/audio/SceneAudioSystem.h"
#include "systems/gameplay/combat/SceneAttackRunnerSystem.h"
#include "systems/animation/SceneAttachmentSystem.h"
#include "systems/camera/SceneCameraSystem.h"
#include "systems/gameplay/combat/SceneCombatSystem.h"
#include "systems/debug/SceneDebugSystem.h"
#include "systems/gameplay/ai/SceneEnemySystem.h"
#include "systems/gameplay/ai/SceneEnemySpawnerSystem.h"
#include "systems/events/SceneEventSystem.h"
#include "systems/menu/SceneMenuSystem.h"
#include "systems/gameplay/combat/SceneHitReactionSystem.h"
#include "systems/gameplay/combat/SceneHitStopSystem.h"
#include "systems/gameplay/flow/SceneGameFlowSystem.h"
#include "systems/gameplay/upgrade/SceneRunUpgradeSystem.h"
#include "systems/effects/SceneEffectRenderSystem.h"
#include "systems/rendering/SceneEnvironmentSystem.h"
#include "systems/rendering/SceneLightingSystem.h"
#include "systems/rendering/SceneMonitorSystem.h"
#include "systems/rendering/SceneObjectSystem.h"
#include "systems/replay/SceneReplayHistorySystem.h"
#include "systems/replay/SceneReplayRenderSystem.h"
#include "systems/rendering/SceneUIRenderSystem.h"
#include "systems/effects/SceneParticleSystem.h"
#include "systems/effects/ScenePostProcessProfileSystem.h"
#include "systems/physics/ScenePhysicsSystem.h"
#include "systems/animation/ScenePrefabAnimationSystem.h"
#include "systems/gameplay/combat/SceneProjectileSystem.h"
#include "systems/effects/SceneRuntimeEffectSystem.h"
#include "systems/gameplay/combat/SceneStatSystem.h"
#include "systems/gameplay/state/SceneStateMachineSystem.h"
#include "systems/text/SceneTextRenderSystem.h"
#include "systems/text/SceneTextMotionSystem.h"
#include "systems/events/SceneTransitionSystem.h"

#include <array>
#include <cstdint>
#include <unordered_set>
#include <vector>

class Camera;
class Object3d;
class Player;
struct DirectFrameResult;

// HUDへ渡す確定値。Entityや入力デバイスを借用しない。
struct SceneWeaponPickupView {
	enum class Reason { None, NoCandidate, InputBlocked, Pulling };
	uint64_t sceneInstanceId = 0, documentGeneration = 0, playerId = 0;
	uint64_t equippedId = 0, candidateId = 0, candidateCount = 0, reservedId = 0;
	int remainingDurability = 0, maxDurability = 0;
	bool enabled = false, canPickup = false, breaking = false;
	Reason reason = Reason::None;
	std::string weaponName, iconPath, candidateName, inputLabel;
	Vector3 candidateWorldPosition{};
	// 拾得入力から独立した、同一世代・同一描画の方向案内。
	SceneWeaponDirectionGuideView directionGuide{};
};

// 主Game Viewの表示に渡す値。World姿勢にはPrefabの表示親の倍率を含む。
struct SceneMilestoneUpgradePresentation {
	enum class Phase { Idle, Flying, Selection, Returning };
	struct Piece {
		uint64_t entityId = 0, itemEntityId = 0;
		Matrix4x4 sourceWorld{};
	};
	Phase phase = Phase::Idle;
	SceneUpgradeToken token{};
	uint64_t panelId = 0;
	float progress = 0.0f, hudOpacity = 1.0f;
	std::array<Piece, 3> pieces{};
};

// 各SystemとCameraを所有し、Component同期から描画までの実行順だけを決定する。
class RuntimeScene : public BaseScene
{
public:
	explicit RuntimeScene(GameCameraPreferences& cameraPreferences) : cameraPreferences_(cameraPreferences) {
		cameraSystem_.SetGameCameraPreferences(&cameraPreferences);
	}
	const SceneWeaponPickupView& GetWeaponPickupView() const { return weaponPickupView_; }
	// 同じ主画面更新の値をHUDへ渡す。Scene切替をまたいで借用しない。
	const SceneMilestonePickupView& GetMilestonePickupView() const { return milestonePickupView_; }
	bool TryGetMilestoneUpgradeFlightToken(SceneUpgradeToken& out, float& progress, bool& selection) const override;
	// ポスト済みの主画面を転送し、専用深度をクリアしたHDRパスの中で呼ぶ。
	bool DrawMilestoneUpgradeFlight(const SceneUpgradeToken&, const Camera&, float worldScale, const Vector2& worldClipOffset) override;
	// 同一tokenの主画面への3粒の提出を通知する。Drawから時計やMenuは変更しない。
	void AcceptMilestoneUpgradeFlightReceipt(const SceneUpgradeToken& token) override;
	// 主画面の描画失敗を受け、同じ取得の復帰は次の表示用Updateへ保留する。
	void RejectMilestoneUpgradeFlight(const SceneUpgradeToken& token) override;
	// BaseSceneのライフサイクル入口。個別機能は対応するSystemへ委譲する。
	void Initialize() override;
	bool BeginPreparedRuntime() override;
	bool BeginProgressiveEdit() override;
	void ActivateProgressiveEdit() noexcept override;
	void StepProgressiveEdit(const SceneRuntimePrepareBudget&) override;
	void NotifyProgressiveEditFramePresented() noexcept override;
	bool IsProgressiveEditDrawable(uint64_t, bool ui) const override;
	void FinalizeProgressiveEdit() noexcept override;
	RuntimePrepareStep StepPreparedRuntime(const SceneRuntimePrepareBudget&, std::string& diagnostic) override;
	void CancelPreparedRuntime() noexcept override;
	bool TryTakePreparedTextImage(PreparedSceneTextImage&) override;
	bool AcceptPreparedTextImage(uint64_t, const std::string&, std::string&) override;
	void ActivatePreparedRuntime() noexcept override;
	void Finalize() override;
	void PrepareForSceneTransition() override;
	void Update(float deltaTime) override;
	ScenePreparationDiagnostic GetPreparationDiagnostic() const override { return preparationDiagnostic_; }
	// 通常更新前にUI Eventを評価。非Active/Editでは状態を破棄し、入力非許可では時計を凍結する。
	void PrepareMenuInput(float deltaTime, bool allowed) override;
	void SetMenuPointerFrame(const SceneMenuPointerFrame& pointer) override {
		menuPointer_ = pointer;
		if (!pointer.allowed) menuSystem_.ResetPointer();
	}
	SceneUiControlFrame GetUiControlFrame() const override { return uiControl_; }
	void SetUiGameplayInputBlocked(bool blocked) override { uiGameplayInputBlocked_ = blocked; }
	void UpdatePaused() override;
	bool SupportsGamePause() const override { return true; }
	// Simulation/Camera/Audio autoplayは呼ばず、最上位Menuの文字時計と描画同期だけ進める。
	void UpdateGamePaused(float uiDeltaTime) override;
	bool SupportsTransitionHold() const override { return true; }
	// 保持中は描画同期だけ。Event/Audio autoplay/SimulationのRuntime stateを変更しない。
	void UpdateTransitionHold() override;
	void BeginRenderFrame(uint64_t serial) override;
	void Draw() override;
	Camera* GetRenderCamera() const override;
	// 現Document世代の全体敗北だけを公開。Pause/描画で時計を進めない。
	bool TryGetViewEffectClock(SceneViewEffectClock& out) const override;
	void NotifyReplayGpuCompleted() override;
	void PrepareReplayForFinalize() override;
	void CaptureReplayBeforeDraw(const SceneReplayCaptureRequest& request) override;
	// 主Game Viewの実Drawと同一提出からだけ呼ぶ。GPU資源はReplay rendererが所有する。
	bool QueryGpuReplayCapture(uint64_t drawSerial, SceneReplayGpuSample&) const noexcept override;
	void RecordGpuReplayRow(const SceneReplayGpuSample&, const SceneReplayGpuRowView&) noexcept override;
	void CloseGpuReplayCapture(const SceneReplayGpuSample&) noexcept override;
	void ResolveGpuReplayCapture(uint64_t drawSerial, const DirectFrameResult&) noexcept override;
    bool TryGetReplayFraming(uint64_t owner, SceneReplayFramingBasis& out) const override;
    void AdvanceReplayPresentation(float delta, bool allowed) override;
    bool PrepareReplayGameFrame(uint64_t drawSerial, float aspect, SceneReplayGameFrame& out) override;
    bool DrawReplayGameShadow(const SceneReplayPresentationToken&) override;
    bool DrawReplayGameWorld(const SceneReplayPresentationToken&, bool deferForeground,
        const std::optional<SceneReplayParticleWaterPass>& water) override;
    void DrawReplayGameForeground(const SceneReplayPresentationToken&) override;
    void RejectReplayGameFrame(const SceneReplayPresentationToken&) override;
    void AcceptReplayPresentationReceipt(const SceneReplayPresentationToken&) override;
    bool DrawReplayMenu(const SceneReplayPresentationToken&, SceneMenuSource&) override;
    void AcceptReplayMenuReceipt(const SceneReplayPresentationToken&, const SceneMenuSource&) override;
	bool TryGetReplayHistoryStatus(uint64_t owner, SceneReplayHistoryStatus& out) const override;
	bool TryGetDeathReplayStatus(uint64_t owner, SceneDeathReplayStatus& out) const override;
	void DrawWithCamera(Camera* viewCamera) override;
	void DrawEnvironment(Camera* viewCamera) override;
	void BindLighting() override;
	void DrawSceneContent(Camera* viewCamera) override;
	void PrepareSceneContent(Camera* viewCamera) override;
	void DrawPreparedSceneContent(
		Camera* viewCamera, SceneRenderTarget* mainTarget = nullptr, uint64_t afterimageRenderSerial = 0,
		bool captureWeaponSelection = false, const SceneLiveWeaponTrailDraw* weaponTrails = nullptr) override;
	const std::vector<RaymarchVolumeDrawItem>* GetLiveRaymarchVolumes() const override;
	bool TryGetLiveWeaponTrailVolumes(RaymarchTrailVolumeView& out) const override;
	void DrawForegroundEffects() override;
	void DrawForegroundEffectsWithCamera(Camera* viewCamera) override;
	// Scene View専用。出所一致を検証し、既存資源を借りて基本配置を描く。
	void DrawEditorUI(const SceneUIEditorView& view, const char* renderSpace) override;
	// ゲーム実行中のActive Instanceだけ。通常Overlayの後へ検証済みMenu packetを渡す。
	bool HasMenuOverlay() const override;
	void DrawMenuOverlay(const SceneUpgradeToken* presentedUpgrade = nullptr, const std::function<void()>& compositeUpgrade = {}) override;
	bool HasScreenOverlay() const override;
	bool HasWeaponSelectionAura() const override;
	void DrawWeaponSelectionAura() override;
	void DrawScreenOverlay(uint32_t width, uint32_t height, float worldScale = 1.0f,
		const Vector2& worldClipOffset = {}) override;
	bool TryGetAttackShakeOffset(Vector2& offset) const override;
	void DrawOffscreenViews() override;
	void DrawShadow() override;
	void CollectShadowCasters(std::vector<Object3d*>& shadowCasters) override;
	void RenderShadowCasters(
		const std::vector<Object3d*>& shadowCasters
	) override;
	void SetDeferForegroundEffects(bool defer) override {
		effectRenderSystem_.SetDeferForegroundEffects(defer);
	}
	bool TryGetRuntimeStat(uint64_t id, const std::string& key, float& value, float* maxValue = nullptr) const override { return statSystem_.TryGet(id, key, value, nullptr, maxValue); }
	bool TryGetRunUpgradeModifiers(SceneRunUpgradeModifiers& out) const override {
		if (!runUpgradeSystem_.GetModifiers().playerEntityId) return false;
		out = runUpgradeSystem_.GetModifiers(); return true;
	}
	bool TryGetUpgradeRecoveryPreview(const SceneAttackDefinition& definition, SceneAttackRecoveryTiming& out) const override {
		if (!runUpgradeSystem_.GetModifiers().playerEntityId) return false;
		out = SceneAttackRunnerSystem::RecoveryTiming(definition, runUpgradeSystem_.GetModifiers().values.recovery); return true;
	}
	int GetDeathResponseStatus(uint64_t id) const override { return deathSystem_.Status(id); }
	bool TryGetRuntimeFlag(uint64_t id, const std::string& key, bool& value) const override { return statSystem_.TryGetFlag(id, key, value); }
	bool TryGetEnemyPositioningStatus(uint64_t id, SceneEnemyPositioningStatus& out) const override {
		return enemySystem_.TryGetPositioningStatus(id, out);
	}
	bool TryGetRuntimePostProcessSettings(
		ScenePostProcessSettings& settings,
		uint64_t& generation
	) const override;
	// 主画面専用の持替効果を値で返す。Profileと持替時計は照会で変更しない。
	bool TryGetWeaponSwapPostEffect(
		SceneWeaponSwapPostEffectSettings& out, uint64_t& runSerial, bool& drawAfterimages, float& fadeProgress) const override;

private:
	enum class InitialPreparationStage {
		Idle, Cameras, Objects, ModelBindings, Player, BindingReferences, InitialPhysics,
		Environment, Sprites, Text, Lighting, Boundary, GroundCracks, Verify, Ready
	};
	InitialPreparationStage initialPreparationStage_ = InitialPreparationStage::Idle;
	bool titleOpeningFrameVerified_ = false;
	bool progressiveEdit_ = false;
	bool progressiveEditLighting_ = false;
	bool progressiveEditLightingFailed_ = false;
	bool progressiveEditFirstPresented_ = false;
	bool progressiveEditMonitorStarted_ = false;
	bool progressiveEditTextStarted_ = false;
	uint64_t progressiveEditTextGeneration_ = 0, progressiveEditTextRevision_ = 0;
	unsigned progressiveEditLane_ = 0;
	size_t initialBindingCursor_ = 0;
	void InitializeScenePlayer(SceneDocument* document);
	void InitializeSceneBindings(SceneDocument& document, bool playing);
	bool SampleTitleOpeningPose(SceneDocument& document, std::string& diagnostic);
	bool VerifyTitleOpeningResources(const SceneDocument& document, std::string& diagnostic) const;
	void FailTitleOpening(std::string diagnostic);
	// 完成した文書順bindingだけを受け、候補/通常初期化で同じ範囲補正を行う。
	void ApplyInitialBindingPhysics(SceneDocument& document, bool playing);
	const SceneUIEditorView* GetEditorUIView() const;
	void SyncMenuPresentation();
	void SyncMenuPresentationForOwnDocument();
	SceneUpgradePresentation BuildUpgradePresentation(const SceneDocument& document) const;
	std::optional<SceneHealthHudView> BuildHealthHudView(const SceneDocument& document) const;
	// finalizeで開始し、次prepassでcommit済み待ちを再開。通常Update中には再開しない。
	void SyncUpgradeSelection(const SceneDocument&, bool allowBegin, bool allowResume);
	void FailUpgradeSelection(const std::string& issue);
	SceneMilestoneUpgradePresentation GetMilestoneUpgradePresentation() const;
	void ReturnMilestoneUpgradeHud();
	void UpdateMilestoneUpgradeFlight(const SceneDocument& document, float presentationDelta);
	bool ValidateMilestoneUpgradeSlots(const SceneDocument& document, uint64_t panelId,
		std::array<SceneMilestoneUpgradePresentation::Piece, 3>& pieces, bool requireSameSlots) const;
	void ClearMilestonePickups(SceneDocument* document);
	void RetireMilestonePickup(SceneDocument& document, uint64_t root);
	void SyncMilestonePickupObjects(SceneDocument& document, bool spawnPending);
	bool UpdateMilestonePickups(SceneDocument& document, bool allowInput, bool pressed, float presentationDelta);
	void ClearUiRuntime();
	void ApplyUiRequests(const SceneDocument& document, const std::vector<SceneUiActionRequest>& requests);
	void ProcessMenuPulses(const SceneDocument& document, const std::vector<SceneMenuPulse>& pulses, bool allowed);
	void SyncCameraOptions(const SceneDocument& document);
	void UpdateCameraOptionsAdjustment(const SceneDocument& document, float deltaTime, bool allowed, bool otherMenuOperation);
	bool ProcessCameraOptionsPulse(const SceneDocument& document, const SceneMenuPulse& pulse, bool allowed);
	void ClearCameraOptions();
	void ApplyDeathActions(SceneDocument& document, bool transformOnly);
	void DispatchDeaths(SceneDocument& document);
	void FailDeathReplay(const SceneDeathStarted& pulse, const std::string& issue);
	// 最初のScene敗北pulseでWorld動作とCameraを同じ境界に固定する。
	// ClearはSequenceを含む継続状態を破棄し、完了通知を出さない。
	bool BeginDeathWorldContinuation(const SceneDeathStarted& started, float scale, float duration);
	void ClearDeathWorldContinuation();
	void ReportMenuFailure(const std::string& detail);
	void SyncGamePause(const SceneDocument& document);
	// UI prepassでは検証/予約だけ行い、GameのAudio停止理由反映後にVoiceを操作する。
	void ApplyPendingUiAudio();
	// 初回/内容置換時だけ空表示を準備する。reset=trueは通常Frameのoverride再構築用。
	// 同世代の遷移hold/Pauseでは、進行済みの文字を保持する。
	void PrepareGameFlowTextOverrides(bool reset);
	// 発生元のserialを独立に照合し、Editor向けにはScene内で一意のserialへ束ねる。
	void RefreshMovementBoundary(bool editing);
	uint64_t movementBoundsReportedGeneration_ = 0;
	void ReportPreparationDiagnostic(const ScenePreparationDiagnostic& diagnostic, uint64_t& sourceSerial);
	std::optional<SceneDistributedSpawnWorld> CaptureDistributedSpawnWorld(SceneDocument& document);
	struct AmbushEntranceSample {
		uint64_t floor = 0;
		Vector3 foot{};
	};
	std::optional<AmbushEntranceSample> SampleAmbushEntrance() const;
	void ObserveAmbushEntrance(const SceneDocument& document, const std::vector<SceneAmbushSite>& sites,
		const std::optional<AmbushEntranceSample>& before, const Vector3& voluntaryDelta);
	uint64_t ambushSiteGeneration_ = 0;
	std::optional<SceneAmbushSiteKey> ambushVisit_;
	// 攻撃側が指定した操作硬直。受け手の既存反応、HP無敵、重力とは別の戦闘時計。
	struct PlayerHitStun {
		uint64_t generation = 0, owner = 0;
		float remaining = 0.0f;
	} playerHitStun_;
	bool IsLiveCombatEnemy(const SceneDocument& document, const SceneEntity& entity, const SceneSpawnFrame& frame) const;
	void UpdateCombatFocus(const SceneDocument& document, float deltaTime);
	void ClearCombatFocus();
	// 入力用camera_は維持し、表示用だけCamera Systemの所有値を借りる。
	Camera* combatPresentationCamera_ = nullptr;
	struct AttackShake {
		uint64_t generation = 0;
		float elapsed = 0.0f, duration = 0.0f, strength = 0.0f;
	} attackShake_;
	struct EnemyDirectionCandidate {
		uint64_t id = 0, incarnation = 0;
		Vector3 position{};
		float distance = 0.0f;
	};
	void CollectEnemyDirectionCandidates(
		const SceneDocument& document, const SceneSpawnFrame& frame, const Vector3& playerPosition, bool collectGuide);
	void UpdateEnemyDirectionGuide(const SceneDocument& document, const Camera& camera,
		const std::unordered_map<uint64_t, float>& outlinedBuildings);
	bool CanShowEnemyDirectionGuide(const SceneDocument& document) const;
	std::vector<EnemyDirectionCandidate> enemyDirectionCandidates_;
	size_t nearbyCombatEnemyCount_ = 0;
#if defined(DEVELOPMENT)
	std::chrono::steady_clock::time_point nextEnemyDirectionTrace_{};
#endif
	SceneEnemyDirectionGuideView enemyDirectionGuide_;
	std::optional<SceneDistributedSpawnView> CaptureDistributedSpawnView(const SceneDocument& document) const;
	bool IsDistributedSpawnEntitySynchronized(const SceneEntity& entity) const;
	// 再読込拒否/失敗だけを既存の言語対応Popup/ログ経路へ渡す。Scene進行は停止しない。
	void ReportSceneRestartFailure(const std::string& detail);
	void DrawSceneView(Camera* viewCamera, uint64_t skipEntityId, bool mainView);
	void DrawPreparedSceneContentForView(
		Camera* viewCamera,
		uint64_t skipEntityId,
		bool mainView,
		SceneRenderTarget* mainTarget = nullptr,
		uint64_t afterimageRenderSerial = 0,
		bool captureWeaponSelection = false,
		const SceneLiveWeaponTrailDraw* weaponTrails = nullptr
	);
	bool IsOcclusionOutlineTarget(const SceneDocument& document, const SceneEntity& entity) const;
	std::unordered_map<uint64_t, float> FindMainViewBuildingVisibility(
		const SceneDocument& document, const Camera* viewCamera
	) const;
	bool ShouldHidePlayerModelForCamera(Camera* viewCamera) const;
	void ApplyRenderCamera(Camera* viewCamera);
	bool IsPreparedDestinationDraw() const noexcept;
	Camera* GetSceneViewCamera() const;

	Camera* camera_ = nullptr;
	Camera* debugCamera_ = nullptr;
	Player* player_ = nullptr;
	std::vector<SceneRuntimeObjectBinding> runtimeObjectBindings_;
	// Objectの所有は変えず、出現中branchだけをSimulationから除外する。
	std::vector<SceneRuntimeObjectBinding> gameplayObjectBindings_;
	// 正のLive更新をまたいで連続して観測できたParticle所有者だけを保持する。
	std::unordered_set<uint64_t> particleMovementOwners_;
	SceneSpawnFrame spawnFrame_;
	ScenePreparationDiagnostic preparationDiagnostic_;
	uint64_t flowDiagnosticSerial_ = 0, spawnerDiagnosticSerial_ = 0;
	uint64_t preparationDiagnosticSerial_ = 0;
	uint64_t gameFlowTextDocumentGeneration_ = 0;
	SceneInstanceId pendingRestartSceneInstanceId_ = kInvalidSceneInstanceId;
	SceneUiControlFrame uiControl_;
	SceneMenuPointerFrame menuPointer_;
	bool uiGameplayInputBlocked_ = false;
	std::vector<SceneUiActionRequest> pendingMenuRequests_;
	std::vector<SceneAudioRequest> pendingUiAudioRequests_;
	std::vector<SceneMenuPulse> deferredMenuPulses_;
	SceneMenuSource uiTransitionSource_;
	// 下書きは最前面Panelの開き直し単位。確定値の寿命はGameが保証する。
	GameCameraPreferences& cameraPreferences_;
	struct CameraOptionsDraft {
		SceneMenuSource source;
		GameCameraPreferenceValues values;
		std::string status;
		std::array<uint64_t, 6> items{};
		std::array<uint64_t, 3> labels{};
		uint64_t statusText = 0;
		uint64_t hpDisplayItem = 0, hpDisplayLabel = 0;
		struct Adjustment {
			uint64_t item = 0;
			uint8_t key = 0;
			bool armed = false;
			double heldSeconds = 0.0;
		} adjustment;
	};
	std::optional<CameraOptionsDraft> cameraOptions_;
	// 拒否された終端要求も、そのprepassでは再試行やCancelの既定Closeへ進めない。
	bool uiTerminalAttempted_ = false;
	uint64_t upgradeFaultPanel_ = 0;
	uint64_t nextUiTransitionSerial_ = 1;
	SceneInstanceId uiLoadReservation_ = kInvalidSceneInstanceId;

	SceneAgentSystem agentSystem_;
	SceneAudioSystem audioSystem_;
	std::optional<std::chrono::steady_clock::time_point> lastSpatialAudioSample_;
	SceneAttackRunnerSystem attackRunnerSystem_;
	SceneWeaponPickupView weaponPickupView_;
	// 実行文書の世代だけに属し、Scene/PrefabのActiveやColliderには書き戻さない。
	const SceneDocument* fractureDocument_ = nullptr;
	uint64_t fractureGeneration_ = 0, fractureSerial_ = 0;
	std::unordered_set<uint64_t> hiddenFractureModels_;
	std::unordered_set<std::string> preparedFracturePaths_;
	bool fractureEffectsActive_ = false;
	// Flowの権利一件に対して、現在のDocumentに属する表示実体を最大一つ所有する。
	struct MilestonePickupObject {
		uint64_t root = 0, visuals = 0;
		Vector3 floor{};
		float radius = 0.0f, visualTime = 0.0f, retryRemaining = 0.0f;
		std::string collectSound;
		bool spawnQueued = false, published = false, collecting = false;
	};
	SceneMilestonePickupView milestonePickupView_;
	SceneMilestoneUpgradePresentation milestoneUpgradePresentation_;
	// 更新で確保・回収する表示専用資源。他Viewが地上モデルの定数を更新しても提出済みの3粒に影響しない。
	struct MilestoneUpgradeFlightModel {
		Object3d::ReplayPose pose;
		std::unique_ptr<Object3d> object;
		Vector3 boundsMinimum{}, boundsMaximum{};
	};
	std::array<MilestoneUpgradeFlightModel, 3> milestoneUpgradeFlightModels_;
	SceneEnemyDirectionGuideView milestoneUpgradeEnemyGuide_;
	bool milestoneUpgradeFlightPresented_ = false;
	bool milestoneUpgradeTerminalPresented_ = false;
	std::optional<SceneUpgradeToken> milestoneUpgradeFlightRejection_;
	float milestoneUpgradeHudStartOpacity_ = 1.0f;
	float milestoneUpgradeFlightElapsed_ = 0.0f;
	uint64_t upgradeSparkleOpenSerial_ = 0, upgradeSparkleSelectedItemId_ = 0;
	float upgradeSparkleElapsed_ = 0.0f;
	std::unordered_map<uint64_t, MilestonePickupObject> milestonePickupObjects_;
	uint64_t milestonePickupGeneration_ = 0;
	uint64_t retiredMilestonePickupGeneration_ = 0;
	std::vector<uint64_t> retiredMilestonePickups_;
	// Update終端の表示許可と主画面の描画serial。古い候補の提出を次フレームのHUDへ持ち越さない。
	bool weaponSelectionReady_ = false;
	uint64_t weaponSelectionRenderSerial_ = 0;
	// 同じGame::Drawで主ワールドが使ったScene所有のカメラ。別Viewでは上書きしない。
	Camera* weaponSelectionRenderCamera_ = nullptr;
	bool CanPresentWeaponSelection(const SceneDocument& document) const;
	void SyncWeaponSelectionAura(const SceneDocument* document, float deltaTime);
	struct WeaponTrailRule {
		size_t row = 0;
		float start = 0.0f, end = 0.0f;
		Vector3 base{}, tip{};
		WeaponTrailEffectDesc effect;
		uint32_t textureSrvIndex = UINT32_MAX;
	};
	struct WeaponTrailBand {
		WeaponTrailRule rule;
		uint64_t execution = 0;
		int loop = 0;
		bool closed = false;
		std::array<WeaponTrailSample, 96> samples{};
		size_t sampleCount = 0;
	};
	struct WeaponTrailPlayback {
		uint64_t instance = 0, generation = 0, owner = 0, weapon = 0, incarnation = 0, execution = 0;
		int loop = 0;
		float time = 0.0f, poseTime = 0.0f;
		bool finished = false;
		std::optional<Matrix4x4> pose;
		std::vector<WeaponTrailRule> rules;
		std::vector<WeaponTrailBand> bands;
	};
	WeaponTrailPlayback weaponTrail_;
	std::unordered_map<std::string, std::optional<WeaponTrailEffectDesc>> weaponTrailEffects_;
	void PrepareWeaponTrailEffects(const SceneDocument& document, bool loadTextures);
	void ClearLiveWeaponFx();
	void UpdateWeaponTrails(const SceneDocument& document, const std::vector<SceneAttackTimeInterval>& intervals, float delta);
	// 帯と体積光は同じライブ履歴を参照する。古いScene・装備・個体は共通で拒否する。
	const WeaponTrailPlayback* GetLiveWeaponTrailPlayback() const;
	bool DrawWeaponTrails(const SceneLiveWeaponTrailDraw& draw, const Camera& camera);
	double weaponPickupViewportAspect_ = 0.0;
	// Play開始時の配置。個体IDをキーに、同じ枝を破壊後だけ地上へ戻す。
	struct GroundWeaponPart {
		uint64_t id, parent;
		QuaternionTransform transform;
		bool active, solidActive, bodyEnabled;
	};
	struct GroundWeaponSpawn {
		uint64_t parent;
		std::vector<GroundWeaponPart> parts;
		std::optional<float> respawnRemaining;
	};
	std::unordered_map<uint64_t, GroundWeaponSpawn> groundWeaponSpawns_;
	std::unordered_set<uint64_t> weaponPickupConsumedExecutions_;
	std::unordered_set<uint64_t> pausedGroundWeaponAnimators_;
	std::unordered_set<uint64_t> pausedGroundWeaponSkeletalAutoplay_;
	std::unordered_set<uint64_t> pausedGroundWeaponParticles_;
	bool weaponPickupAfterBreak_ = false;
	// 装備・内容世代・新規実行に固定。発行済みスローは攻撃が終わっても独立に満了する。
	SceneWeaponBreakDamage weaponBreakDamage_{};
	SceneWeaponBreakHitSettings weaponBreakSettings_{};
	struct PendingWeaponBreak {
		uint64_t generation = 0, player = 0, weapon = 0, execution = 0;
		float deadline = 0.0f; // 回復短縮を反映した現実行内の戦闘秒。
		Vector3 hitPosition{}, impactDirection{};
		std::string particlePath;
		float slowScale = 1.0f, slowSeconds = 0.0f;
	};
	std::optional<PendingWeaponBreak> pendingWeaponBreak_;
	float weaponBreakSlowRemaining_ = 0.0f, weaponBreakSlowScale_ = 1.0f;
	float weaponSwapSlowRemaining_ = 0.0f, weaponSwapSlowScale_ = 1.0f;
	double weaponSwapSlowFadeElapsed_ = 0.0, weaponSwapSlowFadeSeconds_ = 0.0;
	std::optional<std::chrono::steady_clock::time_point> weaponSwapSlowTick_;
	uint64_t weaponSwapSlowSerial_ = 0;
	bool weaponSwapAfterimagesReady_ = false;
	void ClearWeaponSwapAfterimages();
	void UpdateWeaponSwapAfterimages(
		const SceneDocument& document, const SceneSpawnFrame& presentation, float realDelta, bool hitStopped);
	// 時計を一度だけ進め、旋回用に今回の更新が持替スローに属する割合を返す。
	struct WeaponSwapSlowStep {
		float activeFraction = 0.0f;
		float averageProgress = 1.0f;
	};
	WeaponSwapSlowStep UpdateWeaponSwapSlowClock(bool running, float resumedFrameDelta = 0.0f);
	float GetWeaponSwapFadeProgress() const;
	void ClearWeaponBreakEffects();
	bool equippedGroundWeapon_ = false;
#if defined(DEVELOPMENT)
	// TEMP: 武器の実HP命中を確認するまで、実行ID単位の診断を抑制するために保持する。
	uint64_t weaponHitTraceExecution_ = 0, weaponHitTraceGeneration_ = 0;
	bool weaponHitTraceWindow_ = false, weaponHitTraceOverlap_ = false, weaponHitTraceDamage_ = false;
	void TraceWeaponHitWindow(const SceneDocument& document);
#endif
	struct WeaponFlightPart {
		uint64_t id;
		uint64_t suspendedBodyLocalId, suspendedSolidLocalId;
		bool restoreActive;
	};
	struct WeaponPickupFlight {
		const SceneDocument* document; // 復元時の同一性だけを照合する。
		uint64_t generation, weapon, player, mount, parent;
		QuaternionTransform groundPose;
		Matrix4x4 startWorld;
		Vector3 origin, position;
		float elapsed, duration, footOffset;
		double pickupDistance; // 予約時の有効距離。飛来中にスローが満了しても同じ上限を使う。
		bool firstSample;
		bool realTimeAfterBreak;
		std::vector<WeaponFlightPart> parts;
		struct Attack {
			Vector3 localCenter, localHalfSize;
			uint32_t layer, mask;
			float maximumScale;
			Matrix4x4 previousBaseWorld;
			std::unordered_set<uint64_t> staggeredEnemies;
		};
		std::optional<Attack> attack;
	};
	// 実際に描画した候補と主カメラの出所。Eの照合と飛来初回の描画姿勢に使う。
	struct DrawnWeaponPickupPose {
		const SceneDocument* document;
		uint64_t generation, weapon;
		Matrix4x4 world;
		uint64_t cameraEntity, cameraPath;
		bool firstPerson;
	};
	std::optional<DrawnWeaponPickupPose> drawnWeaponPickupPose_;
	std::optional<WeaponPickupFlight> weaponPickupFlight_;
	void SyncWeaponPickup(SceneDocument& document);
	void PauseGroundWeaponPart(SceneDocument& document, SceneEntity& entity);
	bool IsGroundWeaponPlacementClear(const SceneDocument& document, uint64_t weaponId,
		const GroundWeaponSpawn& spawn) const;
	std::vector<uint64_t> AdvanceGroundWeaponRespawns(SceneDocument& document, float deltaTime);
	bool EquipPickupWeapon(SceneDocument& document, uint64_t weaponId);
	void CancelWeaponPickup();
	void UpdateWeaponPickup(SceneDocument& document, bool inputAllowed, float inputDelta);
	void BeginWeaponPickupFlight(SceneDocument& document, uint64_t weaponId, uint64_t mountId,
		float duration, float footOffset, double pickupDistance);
	void PrepareWeaponFlightAttack(const SceneDocument& document, const SceneEntity& weapon, WeaponPickupFlight& flight) const;
	static bool EvaluateWeaponFlightBox(const WeaponPickupFlight::Attack& attack,
		const Matrix4x4& world, ColliderSweepShape& shape);
	void AdvanceWeaponPickupFlight(SceneDocument& document, float unscaledDelta,
		const std::unordered_set<uint64_t>& strongReactions);
	void ObserveWeaponPickupHits(SceneDocument& document, const std::vector<SceneCombatHitEvent>& hits, bool breakPhase,
		const std::unordered_map<uint64_t, Matrix4x4>& sampledWeaponWorlds,
		const std::vector<SceneAttackTimeInterval>& attackIntervals, uint64_t advancedExecution, float advancedDeadline);
	void CommitPendingWeaponBreak(SceneDocument& document, bool breakPhase, bool showEffects,
		const Matrix4x4* sampledWorld = nullptr, bool allowFracture = true);
	void PrepareSceneFractures(const SceneDocument* document);
	void AcceptFractureContacts(SceneDocument& document, const std::vector<SceneFractureContact>& contacts);
	bool SpawnSceneFracture(const SceneEntity& entity, const Vector3& position, const Vector3& direction,
		const Matrix4x4* objectWorldAtContact = nullptr);
	void BreakPickupWeapon(SceneDocument& document, bool breakPhase);
	enum class LocomotionDirection { Forward, Back, Left, Right };
	struct LocomotionRuntime {
		uint64_t ownerId = 0;
		LocomotionDirection direction = LocomotionDirection::Forward;
		bool moving = false, running = false;
	};
	struct LocomotionFrame {
		uint64_t visualId, ownerId;
		Vector3 start;
		bool upperPoseAtStart;
	};
	// 方向のヒステリシスは移動元とVisualの生存期間内だけ保持。
	std::unordered_map<uint64_t, LocomotionRuntime> locomotionRuntimes_;
	bool OwnsUpperLocomotionPose(const SceneDocument& document, uint64_t owner, uint64_t visual) const;
	void ApplyLocomotionFrame(const SceneDocument& document, const std::vector<LocomotionFrame>& frame,
		const SceneParticleMovementObservation& movement, float deltaTime, bool suppressOnly);
	void ResetLocomotionEntity(uint64_t entityId);
	void ClearLocomotion();
	SceneAttachmentSystem attachmentSystem_;
	SceneCameraSystem cameraSystem_;
	SceneCombatSystem combatSystem_;
	// 正の戦闘stepだけで進む。失敗は受付が閉じた瞬間に再受付待ちを開始する。
	struct GuardRuntime {
		uint64_t owner = 0, generation = 0, pressSerial = 0;
		bool held = false, window = false, requireRelease = false;
		float elapsed = 0, cooldown = 0, rearmSeconds = 0;
	} guard_;
	void ReleaseGuard();
	SceneHealthSystem healthSystem_;
	SceneDeathResponseSystem deathSystem_;
	SceneDeathWorldClock deathWorldClock_;
	SceneDeathReplaySystem deathReplaySystem_;
	SceneReplayHistorySystem replayHistory_;
	SceneReplayRenderSystem replayRender_;
    SceneReplayGameFrame replayGameFrame_{};
    SceneReplayPresentationToken replayCompletion_{};
    SceneMenuSource replayMenuSource_{};
    SceneReplayPresentationToken replayMenuDrawToken_{};
    bool replayMenuPresented_ = false;
    bool replayPresentationAllowed_ = false;
    std::vector<SceneReplayViewSettings> replayViews_;
    std::array<Camera,3> replayCameras_;
    bool replayGameFrameReady_ = false;
	SceneReplayOwnerBasis replayOwnerBasis_;
	double replayRealSeconds_ = 0, replayNextDue_ = 0, replayInterval_ = 0;
	uint64_t replayUpdateSerial_ = 0, replayCapturedUpdate_ = 0, replayCapturedDraw_ = 0;
	bool replayBeginPending_ = false, replayFinalPending_ = false;
	SceneDeathStarted deathReplayStarted_{};
	double deathWorldElapsedSeconds_ = 0.0;
	uint64_t deathWorldInstance_ = 0, deathWorldGeneration_ = 0;
	std::unordered_set<uint64_t> deathWorldParticipants_;
	std::unordered_map<uint64_t, Vector3> deathWorldBaseVelocities_;
	std::vector<SceneDeathAction> pendingDeathActions_;
	uint64_t pendingDeathGeneration_ = 0, deathDocumentGeneration_ = 0;
	std::unordered_set<uint64_t> deathTextEntities_, deathTransformEntities_;
	SceneGameFlowResult heldDeathFlow_;
	SceneDebugSystem debugSystem_;
	SceneEnemySystem enemySystem_;
	SceneEnemySpawnerSystem enemySpawnerSystem_;
	SceneGameFlowSystem gameFlowSystem_;
	SceneRunUpgradeSystem runUpgradeSystem_;
	SceneEventSystem eventSystem_;
	SceneMenuSystem menuSystem_;
	SceneGamePauseSystem gamePauseSystem_;
	SceneHitReactionSystem hitReactionSystem_;
	SceneHitStopSystem hitStopSystem_;
	SceneEffectRenderSystem effectRenderSystem_;
	SceneEnvironmentSystem environmentSystem_;
	SceneLightingSystem lightingSystem_;
	SceneMonitorSystem monitorSystem_;
	SceneObjectSystem objectSystem_;
	SceneTransitionSystem transitionSystem_;
	SceneParticleSystem particleSystem_;
	ScenePostProcessProfileSystem postProcessProfileSystem_;
	ScenePhysicsSystem physicsSystem_;
	ScenePrefabAnimationSystem prefabAnimationSystem_;
	// Eventの開始/停止/Resetは次Frameで適用し、同期後のbase Pose表示を避ける。
	std::vector<ScenePresentationRequest> pendingPresentationRequests_;
	// Event要求は発行時のDocument内容だけへ適用する（0は未束縛）。
	uint64_t pendingPresentationDocumentGeneration_ = 0;
	SceneProjectileSystem projectileSystem_;
	SceneRuntimeEffectSystem runtimeEffectSystem_;
	SceneStatSystem statSystem_;
	SceneStateMachineSystem stateMachineSystem_;
	SceneTextMotionSystem textMotionSystem_;
	SceneTextRenderSystem textRenderSystem_;
	SceneUIRenderSystem uiRenderSystem_;
};

