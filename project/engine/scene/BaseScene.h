// 役割: すべてのシーンに共通する更新と描画のライフサイクルを定義する。
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "SceneEntityReference.h"
#include "ScenePreparationDiagnostic.h"
#include "SceneRuntimePreparation.h"
#include "SceneMenuRuntime.h"
#include "SceneReplayHistory.h"
#include "SceneReplayPresentation.h"
#include "../math/Vector2.h"

class Camera;
class Object3d;
class SceneDocument;
class SceneInstance;
class SceneManager;
class SceneRenderTarget;
class WeaponTrailRenderer;
struct RaymarchVolumeDrawItem;
struct RaymarchTrailVolumeView;
// Gameの同じDIRECT提出を借りる。SceneはRendererや通番を保持しない。
struct SceneLiveWeaponTrailDraw {
	WeaponTrailRenderer* renderer = nullptr;
	uint64_t recordingSerial = 0, completedSerial = 0;
};
struct DirectFrameResult;
struct PreparedSceneTextImage;
struct ScenePostProcessSettings;
struct SceneWeaponSwapPostEffectSettings;
struct SceneUIEditorView;
struct SceneEnemyPositioningStatus;
struct SceneRunUpgradeModifiers;
struct SceneUpgradeToken;
struct SceneAttackDefinition;
struct SceneAttackRecoveryTiming;

// 既存値を維持して、記録後の3視点再生状態を末尾へ追加する。
enum class SceneDeathReplayPhase { Waiting, LiveSlow, Frozen, Failed, Preparing, ReplayA, ReplayB, ReplayC, FinishedHold };
// Inspector向け値コピー。Sceneや演出状態の所有権を公開しない。
struct SceneDeathReplayStatus {
	SceneDeathReplayPhase phase = SceneDeathReplayPhase::Waiting;
	uint64_t owner = 0;
	float remainingRealSeconds = 0.0f;
	std::string diagnostic;
	double replaySeconds = 0.0, replayDuration = 0.0;
	uint32_t cut = 0;
	bool awaitingPresentation = false, staticClip = false;
	uint64_t gpuBytes = 0, descriptors = 0;
};
// 読取専用の死亡世界時計。Scene参照や一回消費する通知を外へ渡さない。
struct SceneViewEffectClock {
	uint64_t contentGeneration = 0;
	double deathWorldElapsedSeconds = 0.0;
};

// SceneInstanceを介してSceneManagerが所有するSceneの共通契約。派生側は各Passの順序を変えない。
class BaseScene
{
public:
	virtual ~BaseScene() = default;

	// InitializeとFinalizeはScene切り替えごとに一度ずつ対で呼ばれる。
	virtual void Initialize() = 0;
	virtual void Finalize() = 0;
	// mainの候補専用。非対応profileは同期Initializeへフォールバックしない。
	virtual bool BeginPreparedRuntime() { return false; }
	// Developmentの明示Open専用。採用前はScene固有の資源だけを作る。
	virtual bool BeginProgressiveEdit() { return false; }
	virtual void ActivateProgressiveEdit() noexcept {}
	virtual void StepProgressiveEdit(const SceneRuntimePrepareBudget&) {}
	virtual void NotifyProgressiveEditFramePresented() noexcept {}
	virtual bool IsProgressiveEditDrawable(uint64_t, bool) const { return false; }
	virtual void FinalizeProgressiveEdit() noexcept {}
	virtual RuntimePrepareStep StepPreparedRuntime(const SceneRuntimePrepareBudget&, std::string&) {
		return RuntimePrepareStep::Unsupported;
	}
	virtual void CancelPreparedRuntime() noexcept {}
	virtual bool TryTakePreparedTextImage(PreparedSceneTextImage&) { return false; }
	virtual bool AcceptPreparedTextImage(uint64_t, const std::string&, std::string&) { return false; }
	virtual void ActivatePreparedRuntime() noexcept {}
	// Single Scene切替で旧Sceneを破棄する直前だけ呼ばれる任意hook。
	virtual void PrepareForSceneTransition() {}

	virtual void Update(float deltaTime) = 0;
	// 診断は値のsnapshot。既定のSceneには準備失敗なし。
	virtual ScenePreparationDiagnostic GetPreparationDiagnostic() const { return {}; }
	// Active確定後・通常更新前のUI入力段階。非許可時も離し待ちと旧Instance破棄を処理する。
	// 毎Frameの画像内マウスsnapshot。禁止時は保存していた押下も破棄する。
	virtual void SetMenuPointerFrame(const SceneMenuPointerFrame&) {}
	virtual void PrepareMenuInput(float deltaTime, bool allowed) { (void)deltaTime; (void)allowed; }
	virtual SceneUiControlFrame GetUiControlFrame() const { return {}; }
	// 入力だけを遮断する。Simulation/Editor Pauseの意味は変えない。
	virtual void SetUiGameplayInputBlocked(bool blocked) { (void)blocked; }
	// ゲーム内PauseはEditor Debug Cameraを動かさず、UI表示だけ更新する。
	virtual bool SupportsGamePause() const { return false; }
	virtual void UpdateGamePaused(float uiDeltaTime) { (void)uiDeltaTime; }
	// Pause中はSimulationを進めず、Debug Cameraなど必要な表示状態だけを更新する。
	virtual void UpdatePaused() {}
	// 対応Sceneだけが、Simulationや開始Eventを進めずに描画準備できる。
	virtual bool SupportsTransitionHold() const { return false; }
	virtual void UpdateTransitionHold() {}

	// 物理/演出の更新有無に関わらず、各描画フレームの開始を一度通知する。
	virtual void BeginRenderFrame(uint64_t serial) { (void)serial; }
	virtual void Draw() = 0;
	// Additive描画ではActive SceneのCameraを全Instanceへ共有する。
	virtual Camera* GetRenderCamera() const { return nullptr; }
	virtual void DrawWithCamera(Camera* viewCamera) {
		(void)viewCamera;
		Draw();
	}
	// Main ViewではActive SceneがEnvironmentとLightingを提供し、全Sceneが内容を描画する。
	virtual void DrawEnvironment(Camera* viewCamera) { (void)viewCamera; }
	virtual void BindLighting() {}
	virtual void DrawSceneContent(Camera* viewCamera) {
		DrawWithCamera(viewCamera);
	}
	virtual void PrepareSceneContent(Camera* viewCamera) { (void)viewCamera; }
	// 主ビューのターゲットは今回の描画中だけ借用する。残像用serialが0なら提出しない。
	virtual void DrawPreparedSceneContent(
		Camera* viewCamera, SceneRenderTarget* mainTarget = nullptr, uint64_t afterimageRenderSerial = 0,
		bool captureWeaponSelection = false, const SceneLiveWeaponTrailDraw* weaponTrails = nullptr) {
		(void)mainTarget;
		(void)afterimageRenderSerial;
		(void)captureWeaponSelection;
		(void)weaponTrails;
		DrawSceneContent(viewCamera);
	}
	// 以下は対応する機能を持つSceneだけが上書きする任意Pass。
	virtual void DrawForegroundEffects() {}
	virtual void DrawForegroundEffectsWithCamera(Camera* viewCamera) {
		(void)viewCamera;
		DrawForegroundEffects();
	}
	// Scene Viewの単独編集表示だけが呼ぶ。非対応Sceneは何も描かない。
	virtual void DrawEditorUI(const SceneUIEditorView& view, const char* renderSpace) { (void)view; (void)renderSpace; }
	// Active SceneのMenuは、全Sceneの通常Overlayが終わってから描く。
	virtual bool HasMenuOverlay() const { return false; }
	// 同じ主画面で3D候補が成立した時だけtokenと合成処理を借用する。どちらも保持しない。
	virtual void DrawMenuOverlay(const SceneUpgradeToken* = nullptr, const std::function<void()>& = {}) {}
	virtual bool HasScreenOverlay() const { return false; }
	// 通常主ワールドの当該フレームに候補の描画姿勢を控えた場合だけ表示Passへ進む。
	virtual bool HasWeaponSelectionAura() const { return false; }
	// ポスト合成済み表示色と主ワールドの読み取り専用深度を結合した間だけ呼ぶ。
	virtual void DrawWeaponSelectionAura() {}
	// 通常主Viewの更新済み値だけを借りる。次のUpdate/Scene交換まで有効。
	virtual const std::vector<RaymarchVolumeDrawItem>* GetLiveRaymarchVolumes() const { return nullptr; }
	// ライブ主画面の同じDraw内で借用する。失敗時はoutを変更しない。
	virtual bool TryGetLiveWeaponTrailVolumes(RaymarchTrailVolumeView&) const { return false; }
	// 画面固定HUDは動かさず、ワールド投影に由来する印だけ表示変換を借りる。
	virtual void DrawScreenOverlay(uint32_t width, uint32_t height, float worldScale = 1.0f,
		const Vector2& worldClipOffset = {}) {
		(void)worldScale;
		(void)worldClipOffset;
		(void)width;
		(void)height;
	}
	virtual bool TryGetAttackShakeOffset(Vector2&) const { return false; }
	virtual void DrawShadow() {}
	virtual void CollectShadowCasters(std::vector<Object3d*>& shadowCasters) {
		(void)shadowCasters;
	}
	virtual void RenderShadowCasters(
		const std::vector<Object3d*>& shadowCasters
	) {
		(void)shadowCasters;
		DrawShadow();
	}
	virtual void DrawOffscreenViews() {}
	virtual void SetDeferForegroundEffects(bool defer) { (void)defer; }
	// Runtime-only Profileなど、Scene更新後に有効になる描画設定を返す任意口。
	// 非Runtime Sceneはfalseのままで既存のDocument Baselineを使う。
	virtual bool TryGetRuntimePostProcessSettings(
		ScenePostProcessSettings& settings,
		uint64_t& generation
	) const {
		(void)settings;
		(void)generation;
		return false;
	}
	// 主画面の描画時だけ使う持替効果。未対応時はout不変。Profileやリプレイの設定には反映しない。
	virtual bool TryGetWeaponSwapPostEffect(
		SceneWeaponSwapPostEffectSettings& out, uint64_t& runSerial, bool& drawAfterimages, float& fadeProgress) const {
		(void)out;
		(void)runSerial;
		(void)drawAfterimages;
		(void)fadeProgress;
		return false;
	}

	// 全体敗北中だけ累積scaled秒を返す任意口。未対応/不一致ならout不変でfalse。
	virtual bool TryGetViewEffectClock(SceneViewEffectClock& out) const { (void)out; return false; }

	// Editor用の任意の読取口。Runtimeを持たないSceneはfalse、保存値へ反映しない。
	virtual bool TryGetRuntimeStat(uint64_t, const std::string&, float&, float* = nullptr) const { return false; }
	// 強化は値コピーだけを公開。攻撃表示は現在倍率で次回開始した場合の見積りで、実行中の時計を変更しない。
	virtual bool TryGetRunUpgradeModifiers(SceneRunUpgradeModifiers&) const { return false; }
	virtual bool TryGetUpgradeRecoveryPreview(const SceneAttackDefinition&, SceneAttackRecoveryTiming&) const { return false; }
	// -1は未対応。値は死亡演出の受付状態で、SceneやRuntimeへの可変参照を返さない。
	virtual int GetDeathResponseStatus(uint64_t) const { return -1; }
	// 値コピーのみ。未対応/対象不一致はfalseでout不変。
	// Active Gameの最初の描画前だけ通知。時計を進めず、CPU履歴を確定する。
    // Gameの全View GPU利用完了通知。Scene破棄前hookは必要時だけ未提出commandをdrainする。
    // Gameだけが呼ぶ。Prepareは前frameの全GPU利用完了後、Shadowより前。
    virtual bool TryGetReplayFraming(uint64_t, SceneReplayFramingBasis&) const { return false; }
    virtual void AdvanceReplayPresentation(float, bool) {}
    virtual bool PrepareReplayGameFrame(uint64_t, float, SceneReplayGameFrame&) { return false; }
    virtual bool DrawReplayGameShadow(const SceneReplayPresentationToken&) { return false; }
    virtual bool DrawReplayGameWorld(const SceneReplayPresentationToken&, bool,
        const std::optional<SceneReplayParticleWaterPass>&) { return false; }
    virtual void DrawReplayGameForeground(const SceneReplayPresentationToken&) {}
    virtual void RejectReplayGameFrame(const SceneReplayPresentationToken&) {}
    virtual void AcceptReplayPresentationReceipt(const SceneReplayPresentationToken&) {}
    // 成功時だけ実際に描いたPanelの出所を返す。GPU完了後に同じ値を返して入力を解禁する。
    virtual bool DrawReplayMenu(const SceneReplayPresentationToken&, SceneMenuSource&) { return false; }
    virtual void AcceptReplayMenuReceipt(const SceneReplayPresentationToken&, const SceneMenuSource&) {}
	// 飛来中の識別値だけを返す。未対応Sceneはfalseで、通知も無動作。
	virtual bool TryGetMilestoneUpgradeFlightToken(SceneUpgradeToken&, float&, bool&) const { return false; }
	// Gameが用意した主HDRへの提出。カメラと画面補正はこの呼出し中だけ借用する。
	virtual bool DrawMilestoneUpgradeFlight(const SceneUpgradeToken&, const Camera&, float, const Vector2&) { return false; }
	virtual void AcceptMilestoneUpgradeFlightReceipt(const SceneUpgradeToken&) {}
	// 正常な主画面で提出できなかった飛来。Scene側で次の更新に失敗を処理する。
	virtual void RejectMilestoneUpgradeFlight(const SceneUpgradeToken&) {}
    virtual void NotifyReplayGpuCompleted() {}
    virtual void PrepareReplayForFinalize() {}
	virtual void CaptureReplayBeforeDraw(const SceneReplayCaptureRequest&) {}
	// 主画面で使ったGPU行を同じlistで採取し、同serialのDIRECT結果で採取を確定する。
	virtual bool QueryGpuReplayCapture(uint64_t, SceneReplayGpuSample&) const { return false; }
	virtual void RecordGpuReplayRow(const SceneReplayGpuSample&, const SceneReplayGpuRowView&) {}
	virtual void CloseGpuReplayCapture(const SceneReplayGpuSample&) {}
	virtual void ResolveGpuReplayCapture(uint64_t, const DirectFrameResult&) {}
	virtual bool TryGetReplayHistoryStatus(uint64_t, SceneReplayHistoryStatus&) const { return false; }
	virtual bool TryGetDeathReplayStatus(uint64_t, SceneDeathReplayStatus&) const { return false; }
	virtual bool TryGetRuntimeFlag(uint64_t, const std::string&, bool&) const { return false; }
	// Editor向けの個体値コピー。未対応/未初期化はfalse、out不変。
	virtual bool TryGetEnemyPositioningStatus(uint64_t, SceneEnemyPositioningStatus&) const { return false; }

	virtual void SetSceneManager(SceneManager* sceneManager) { sceneManager_ = sceneManager; }
	virtual void SetSceneInstance(SceneInstance* sceneInstance) {
		sceneInstance_ = sceneInstance;
	}


protected:
	SceneDocument* GetSceneDocument() const;
	const std::string& GetSceneAssetId() const;
	SceneInstanceId GetSceneInstanceId() const;

	SceneManager* sceneManager_ = nullptr;
	SceneInstance* sceneInstance_ = nullptr;
};
