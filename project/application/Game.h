// 役割: エディタとゲーム実行を統合し、フレーム更新と描画順序を管理する。
#pragma once
#include "scene/GameCameraPreferences.h"
#include "../engine/scene/SceneReplayPresentation.h"
#include "../engine/base/Framework.h"
#include "../engine/base/BloomRenderer.h"
#include "../engine/scene/SceneDocument.h"
#include "../engine/scene/SceneManager.h"
#include "../engine/scene/ScenePreparation.h"
#include "../engine/math/Vector3.h"
#include "../engine/math/Vector4.h"
#include "../engine/math/Matrix4x4.h"
#include <filesystem>
#include <string>
#include <memory>
#include <optional>
#include <vector>
#include <d3d12.h>
#include <wrl.h>

class WeaponTrailRenderer;
class RaymarchVolumeRenderer;
class SceneFactory;

class SceneRenderTarget;
class FullscreenCopy;
class EditorBootstrap;
class EditorSession;
class RuntimeBootstrap;
class SceneCatalog;
class SceneAssetService;
class SceneExecutionContext;
class SceneStartupErrorScreen;
class SceneTemplateRegistry;
class PrefabPreviewRenderer;
class Camera;
class Object3d;
class Model;
class ProjectRegistry;
class ProjectCreationService;
class ProjectSolutionGenerationService;
class VisualStudioLocator;
class SceneTextureCopy;
class SceneTextureMipGenerator;
struct ProjectLauncherView;
struct DirectFrameResult;
namespace SceneTransitionAsset { struct LoadLinkedAsset; }

// 通常の起動入口は継承した Run()。初期化からフレームループ、終了処理まで Framework が順に呼び出す。
class Game : public Framework {
	GameCameraPreferences cameraPreferences_;
	// SceneManagerへ貸し出すFactory。SceneとBootstrapより長く保持する。
	std::unique_ptr<SceneFactory> sceneFactory_;
public:
	Game();
	~Game() override;
	// 描画基盤を初期化し、Editor または Runtime の初期シーンを開く。シーン起動エラー時は専用画面へ移る。
	void Initialize() override;
	// ループ終了後に保留中の転送を回収し、Game の資源を解放してから共通基盤を終了する。
	void Finalize() override;
	// フレームの先頭で入力と実行状態を反映する。戻った時点で終了要求があれば、そのフレームの Draw は省く。
	void Update() override;
	// Update 後の状態を描画し、GPU への提出結果を転送・シーン遷移に返す。
	void Draw() override;

private:
	struct TextureUploadOwner;
	struct PreparedTextureUpload;
	struct TextureUploadInput;
	struct TextureUploadResult;
	struct TextureUploadState;
	std::unique_ptr<TextureUploadState> textureUpload_;
	// 通常素材BのCOPY専用。通常の依存カーソル到達後に先頭枠へ移す。
	std::unique_ptr<TextureUploadState> materialCopyLookahead_;
	std::optional<SceneTextureUploadTicket> materialCopyLookaheadTicket_;
	uint64_t nextTextureUploadId_ = 0;
	bool textureUploadStopping_ = false;
	// mainの準備処理専用。受付失敗はinput/outId不変。Sceneの生存検証は供給側で行う。
	bool TryBeginTextureUpload(PreparedTextureUpload& input, uint64_t& outId);
	bool TryBeginTextureUpload(const TextureUploadInput& input, uint64_t& outId);
	bool CreateTextureUpload(const TextureUploadInput& input, std::unique_ptr<TextureUploadState>& destination, uint64_t& outId);
	enum class SceneUploadAdmission { Accepted, Busy, Rejected };
	// Accepted のときだけ outId に今回の転送番号を返す。Busy の場合は画像を保持し、枠が空いてから再試行する。
	SceneUploadAdmission TryBeginSceneTextureUpload(const SceneTextureUploadLoan&, uint64_t maxStagingBytes, uint64_t& outId);
	void PumpScenePreparationBridge();
	std::optional<SceneTextureUploadTicket> sceneTextureUploadTicket_;
	void PumpTextureUpload(TextureUploadState&, const std::optional<SceneTextureUploadTicket>&, bool copyOnly = false);
	void CancelMaterialCopyLookahead() noexcept;
	void CancelTextureUpload(uint64_t uploadId) noexcept;
	void CancelCurrentTextureUpload() noexcept;
	// 終端結果を一度だけmoveする。失敗時out不変、cache公開は行わない。
	bool TryTakeTextureUploadResult(uint64_t expectedId,
		const TextureUploadOwner& expectedOwner, TextureUploadResult& out) noexcept;
	// Finalize でシーン準備を取り消した後、チケットを返す前に保留中の転送を回収する。
	void DrainTextureUploadForShutdown();
	struct TextureDirectState;
	struct TextureDirectReceipt;
	std::unique_ptr<TextureDirectState> textureDirect_;
	std::unique_ptr<SceneTextureMipGenerator> gpuMipGenerator_;
	// main threadの準備処理専用。失敗時はsourceを消費しない。Draw中は呼ばない。
	bool QueueCopiedTextureForDirect(SceneTextureCopy& source,
		uint64_t jobGeneration, const std::string& textureKey,
		SceneTextureMipPolicy policy = SceneTextureMipPolicy::CpuComplete);
	void CancelTextureDirect() noexcept;
	// 次Updateで取消/世代更新を済ませてから一度だけ取得。失敗時out不変、SRV公開は別責務。
	bool TryTakeTextureDirectReceipt(uint64_t expectedGeneration,
		const std::string& expectedKey, TextureDirectReceipt& out) noexcept;
	// client画像矩形/入力所有が変わった押下を次Frameへ持ち越さない。
	Vector4 menuPointerRect_{};
	uint64_t menuPointerViewportSerial_ = 0;
	bool menuPointerAllowed_ = false;
	uint64_t replayDrawSerial_ = 0; // Game Drawごとの採取通知。Viewごとには発行しない。
	uint64_t weaponFxCompletedSerial_ = 0;
	std::unique_ptr<WeaponTrailRenderer> weaponTrailRenderer_;
	std::unique_ptr<RaymarchVolumeRenderer> raymarchVolumeRenderer_;
	struct PresentedTransitionState;
	std::unique_ptr<PresentedTransitionState> presentedTransition_;
	// 資源交換/取消は前Frameの全利用完了後。Drawは借用Displayへcommandを記録するだけ。
	// UI由来の取消は同じInstanceへ失敗を返し、既存の資源解放順は維持する。
	void CancelPresentedTransition(const std::string& reason = {});
	void UpdatePresentedTransitionBeforeScene(float delta, bool paused);
	void UpdatePresentedTransitionAfterScene();
	bool BeginLoadLinkedTransition(const PresentedTransitionRequest&,
		std::shared_ptr<const SceneTransitionAsset::LoadLinkedAsset>,
		const std::filesystem::path& resourcesRoot, std::string& issue);
	void UpdateLoadLinkedTransitionBeforeScene(double delta, bool paused);
	void UpdateLoadLinkedTransitionAfterScene();
	// 採用した表示用 SRV と同じフレームの PostDraw 結果を渡し、遷移で記録した描画と照合する。
	void ResolveLoadLinkedFrame(uint64_t adoptedSrv, const DirectFrameResult&);
	// 幅と高さは表示画像のピクセル数。合成結果を採用できない場合は入力の SRV をそのまま返す。
	D3D12_GPU_DESCRIPTOR_HANDLE DrawPresentedTransition(D3D12_GPU_DESCRIPTOR_HANDLE source, uint32_t width, uint32_t height);
	bool IsPresentedTransitionDrawable() const;
	struct CameraSnapshot {
		bool valid = false;
		bool orbitMode = false;
		Vector3 translate{};
		Vector3 rotate{};
		Vector3 orbitTarget{};
		float orbitDistance = 10.0f;
		float orbitYaw = 0.0f;
		float orbitPitch = 0.0f;
		float fovY = 0.45f;
		float aspectRatio = 1.0f;
		float nearClip = 0.1f;
		float farClip = 1000.0f;
	};

	struct WaterPostEffectState {
		bool hasVolume = false;
		bool cameraInside = false;
		Vector3 center{};
		Vector3 halfSize{};
		bool lightShaftEnabled = false;
		Vector4 lightColor{ 0.55f, 0.90f, 1.15f, 1.0f };
		Vector3 lightDirection{ -0.25f, -1.0f, 0.18f };
		float lightIntensity = 0.0f;
		float lightDensity = 0.045f;
		float causticsIntensity = 0.35f;
		float causticsScale = 0.08f;
		float causticsSpeed = 1.0f;
		float lightBreakupStrength = 1.0f;
		float lightWarpStrength = 1.0f;
		float lightNoiseScale = 1.0f;
		int lightSampleCount = 16;
	};

	int GetEnabledPostEffectCount() const;
	ScenePostProcessSettings CapturePostProcessSettings() const;
	struct MainViewPostProcess {
		ScenePostProcessSettings settings{};
		float grayscaleMix = 1.0f;
		float noiseTime = 0.0f;
		bool overrideExposure = false;
		bool drawAfterimages = false;
	};
	MainViewPostProcess ComposeMainViewPostProcess(
		const ScenePostProcessSettings& base, float normalNoiseTime, bool allowWeaponSwap);
	void UpdateWeaponSwapNoiseClock(float deltaTime);
	void ApplyPostProcessSettings(const ScenePostProcessSettings& settings);
	void ApplyRuntimePostProcessSettings();
	// Scene更新後だけ累積秒の差分を消費。Drawは確定位相の読取のみ。
	void UpdateViewEffectClock();
	float GetGameViewEffectTime() const;
	std::string GetActivePostProcessSourceKey() const;
	// 編集時のみ同期する。対象文書が切り替わった初回は文書から読み、以後の編集を文書へ戻す。
	void StorePostProcessSettingsToDocument();
	void InvalidateMotionBlurHistory();
	// frozen を渡すとリプレイ用に保存した水域を使い、省略すると現在のシーンから選ぶ。
	WaterPostEffectState ResolveWaterPostEffectState(const Camera* camera, const std::vector<WaterPostEffectState>* frozen = nullptr) const;
    std::vector<WaterPostEffectState> CaptureWaterPostEffectStates(bool activeOnly) const;
    std::vector<WaterPostEffectState> replayWaterStates_;
    SceneReplayPresentationToken lastReplayToken_{};
    bool replayWasActive_ = false, replayWasFinished_ = false;
    Camera replayEditorCamera_;
	void DrawModelPreview();
	void DrawBodyAnimationPreview();
	void DrawPrefabPreview();
	// このフレームのプレビュー画像を Editor に渡せたときだけ true。要求なし・非表示・失敗はいずれも false。
	bool DrawParticleEditPreview();
	// Ghost GPU資源は前Frame Fence完了後のUpdateとFinalizeだけで作成/破棄する。
	void PrepareSceneSpatialPreview();
	void DrawSceneSpatialPreview();
	void ClearSceneSpatialPreview();
	struct SpatialPreviewModel {
		Model* model = nullptr; // ModelManager所有。GPU geometryを姿勢ごとに複製しない。
		D3D12_GPU_VIRTUAL_ADDRESS matrixAddress = 0;
		size_t materialGroup = 0;
		uint32_t poseId = 0;
		bool moving = false;
		uint64_t entityId = 0;
		std::string cullMode;
		Vector3 worldPosition{};
	};
	struct SpatialPreviewMaterials {
		Model* model = nullptr;
		Vector4 tint{};
		bool used = false, valid = false;
		std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> owned;
		std::vector<ID3D12Resource*> resources;
	};
	// 前FrameのFence完了後だけ更新/破棄する。cameraと各poseのCB領域は256-byte境界。
	Microsoft::WRL::ComPtr<ID3D12Resource> spatialPreviewBuffer_;
	unsigned char* spatialPreviewMapped_ = nullptr;
	size_t spatialPreviewCapacity_ = 0;
	std::vector<SpatialPreviewMaterials> spatialPreviewMaterials_;
	std::vector<SpatialPreviewModel> spatialPreviewModels_;
	struct SpatialPreviewLine { Vector3 start{}, end{}; Vector4 color{}; };
	std::vector<SpatialPreviewLine> spatialPreviewLines_;
	uint64_t spatialPreviewGeneration_ = 0, spatialPreviewRevision_ = 0;
	uint64_t spatialPreviewSerial_ = 0;
	std::string spatialPreviewIssue_;
	CameraSnapshot CaptureCameraSnapshot() const;
	void RestoreCameraSnapshot(const CameraSnapshot& snapshot) const;
	void BeginPauseDebugCamera();
	void EndPauseDebugCamera();
	void ProcessSceneAssetRequests();
	void ProcessSceneInstanceRequests();
	void ProcessProjectSettingsRequests();
	void InitializeProjectLauncher();
	void UpdateProjectLauncher();
	void RefreshProjectLauncherView();
	// 操作が失敗しても要求を処理すれば true。呼び出し側は結果メッセージを含む表示を更新する。
	bool ProcessProjectLauncherRequest();
	bool LaunchProjectSolution(
		const std::filesystem::path& descriptorPath,
		const std::string& requestedInstanceId,
		std::string& errorMessage
	);
	bool LaunchPreviewSolution(
		const std::filesystem::path& solutionPath,
		const std::string& requestedInstanceId,
		std::string& errorMessage
	);
	bool LaunchProjectFolder(
		const std::filesystem::path& descriptorPath,
		std::string& errorMessage
	);
	// switchCurrentEditor が有効なら、切替先の起動に成功した後で現在の Editor に終了を要求する。
	bool LaunchProjectEditor(
		const std::filesystem::path& descriptorPath,
		bool switchCurrentEditor,
		std::string& errorMessage
	);
	bool OpenRegisteredEditScene(
		const std::string& sceneId,
		bool discardUnsavedChanges,
		std::string& errorMessage
	);

	// 起動経路から借りる参照。Editor では EditorSession が実行コンテキストを兼ねる。
	SceneManager* sceneManager_ = nullptr;
	SceneExecutionContext* executionContext_ = nullptr;
	EditorSession* editorSession_ = nullptr;
	// Game が起動モードに応じて一方を生成し、上の参照を外してから Finalize で破棄する。
	EditorBootstrap* editorBootstrap_ = nullptr;
	RuntimeBootstrap* runtimeBootstrap_ = nullptr;
	SceneCatalog* sceneCatalog_ = nullptr;
	SceneAssetService* sceneAssetService_ = nullptr;
	SceneStartupErrorScreen* startupErrorScreen_ = nullptr;
	SceneInstanceId reportedOpeningError_ = kInvalidSceneInstanceId;
	SceneTemplateRegistry* sceneTemplateRegistry_ = nullptr;
	SceneRenderTarget* sceneRenderTarget_ = nullptr;
	SceneRenderTarget* postProcessRenderTargets_[2]{};
	SceneRenderTarget* textOverlayRenderTarget_ = nullptr;
	std::unique_ptr<SceneRenderTarget> attackShakeCompositeRenderTarget_;
	std::unique_ptr<SceneRenderTarget> milestoneFlightRenderTarget_;
	SceneRenderTarget* motionBlurHistoryRenderTarget_ = nullptr;
	SceneRenderTarget* foregroundComposeRenderTarget_ = nullptr;
	// UI編集View専用。共有Scene/textureを描き、RTとPostEffectの定数領域だけを分離する。
	SceneRenderTarget* uiEditorSceneTarget_ = nullptr;
	SceneRenderTarget* uiEditorForegroundTarget_ = nullptr;
	SceneRenderTarget* uiEditorPostTargets_[2]{};
	SceneRenderTarget* uiEditorOverlayTarget_ = nullptr;
	FullscreenCopy* uiEditorCopy_ = nullptr;
	BloomRenderer* uiEditorBloom_ = nullptr;
	FullscreenCopy* fullscreenCopy_ = nullptr;
	BloomRenderer* bloomRenderer_ = nullptr;
	SceneRenderTarget* modelPreviewRenderTarget_ = nullptr;
	Camera* modelPreviewCamera_ = nullptr;
	Object3d* modelPreviewObject_ = nullptr;
	PrefabPreviewRenderer* prefabPreviewRenderer_ = nullptr;
	struct ParticleEditPreview;
	struct BodyAnimationPreview;
	struct ModelFracturePreview;
	std::unique_ptr<ModelFracturePreview> modelFracturePreview_;
	std::unique_ptr<BodyAnimationPreview> bodyAnimationPreview_;
	std::unique_ptr<ParticleEditPreview> particleEditPreview_;
	std::unique_ptr<FullscreenCopy> weaponFxPreviewCopy_;
	ProjectRegistry* projectRegistry_ = nullptr;
	ProjectCreationService* projectCreationService_ = nullptr;
	ProjectSolutionGenerationService* projectSolutionGenerationService_ = nullptr;
	VisualStudioLocator* visualStudioLocator_ = nullptr;
	std::string projectLauncherStatusMessage_;
	bool projectLauncherInitialized_ = false;
	bool projectLauncherViewDirty_ = true;
	bool projectLauncherDynamicStateInitialized_ = false;
	bool projectLauncherSceneDirty_ = false;
	bool projectLauncherPrefabDirty_ = false;
	bool projectLauncherPlayBlocked_ = false;
	bool pendingCreateOpenSolution_ = false;
	std::string pendingCreateVisualStudioInstanceId_;
	CameraSnapshot editorCameraSnapshot_{};
	CameraSnapshot pauseMainCameraSnapshot_{};
	bool editorWasEditingLastFrame_ = true;
	bool wasPausedLastFrame_ = false;
	uint64_t appliedPostProcessRevision_ = static_cast<uint64_t>(-1);
	std::string appliedPostProcessSourceKey_;
	uint64_t appliedRuntimePostProcessGeneration_ = static_cast<uint64_t>(-1);
	SceneInstanceId appliedRuntimePostProcessInstanceId_ = kInvalidSceneInstanceId;
	std::string modelPreviewPath_;
	float modelPreviewFitDistance_ = 5.0f;
	BloomRenderer::Parameters bloomParameters_{};
	float baseExposure_ = 1.0f;
	float currentExposure_ = 1.0f;
	float exposureReturnSpeed_ = 6.0f;
	bool grayscaleEnabled_ = false;
	bool vignetteEnabled_ = false;
	bool boxBlurEnabled_ = false;
	bool gaussianBlurEnabled_ = false;
	bool radialBlurEnabled_ = false;
	bool noiseEnabled_ = false;
	bool dissolveEnabled_ = false;
	bool outlineEnabled_ = false;
	bool underwaterEnabled_ = false;
	bool waterRefractionEnabled_ = false;
	bool pixelationEnabled_ = false;
	bool chromaticAberrationEnabled_ = false;
	bool motionBlurEnabled_ = false;
	bool depthOfFieldEnabled_ = false;
	bool outlineLuminanceEnabled_ = false;
	bool outlineDepthEnabled_ = true;
	float vignetteScale_ = 16.0f;
	float vignettePower_ = 0.8f;
	float vignetteIntensity_ = 1.0f;
	int boxBlurKernelSize_ = 3;
	float boxBlurStrength_ = 1.0f;
	int gaussianBlurKernelSize_ = 3;
	float gaussianBlurSigma_ = 1.0f;
	float gaussianBlurStrength_ = 1.0f;
	float radialBlurCenter_[2]{ 0.5f, 0.5f };
	float radialBlurWidth_ = 0.01f;
	int radialBlurSamples_ = 10;
	bool noiseAnimate_ = true;
	float noiseTime_ = 0.0f;
	// Active画面のruntime-only位相。instance/世代変更で破棄し保存しない。
	bool viewEffectClockBound_ = false, resetViewEffectTimeRequested_ = false;
	SceneInstanceId viewEffectClockInstance_ = kInvalidSceneInstanceId;
	uint64_t viewEffectClockGeneration_ = 0;
	double lastObservedWorldSeconds_ = 0.0, gameEffectTime_ = 0.0;
	float noiseAmount_ = 0.25f;
	float noiseScale_ = 1.0f;
	float noiseSpeed_ = 1.0f;
	float noiseSeed_ = 0.0f;
	int dissolveMaskIndex_ = 0;
	float dissolveThreshold_ = 0.0f;
	float dissolveEdgeWidth_ = 0.03f;
	float dissolveEdgeColor_[4]{ 1.0f, 0.4f, 0.3f, 1.0f };
	float outlineLuminanceWeight_ = 1.0f;
	float outlineDepthWeight_ = 1.0f;
	float outlineThreshold_ = 0.1f;
	float outlineSoftness_ = 0.05f;
	float outlineThickness_ = 1.0f;
	float outlineColor_[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
	float dofFocusDistance_ = 10.0f;
	float dofFocusRange_ = 2.0f;
	float dofBlurStrength_ = 1.0f;
	float dofNearStrength_ = 0.0f;
	float dofFarStrength_ = 1.0f;
	float dofMaxRadius_ = 4.0f;
	float underwaterTintColor_[4]{ 0.02f, 0.45f, 0.68f, 1.0f };
	float underwaterIntensity_ = 0.65f;
	float underwaterFogDensity_ = 0.035f;
	float underwaterDistortion_ = 0.012f;
	float waterRefractionTintColor_[4]{ 0.02f, 0.55f, 0.82f, 1.0f };
	float waterRefractionStrength_ = 0.018f;
	float waterRefractionEdgeSoftness_ = 0.08f;
	float waterRefractionTintStrength_ = 0.12f;
	int pixelationBlockSize_ = 4;
	float motionBlurStrength_ = 0.5f;
	int motionBlurSamples_ = 8;
	float motionBlurMaxRadius_ = 24.0f;
	Matrix4x4 previousMotionBlurViewProjection_{};
	bool motionBlurHistoryValid_ = false;
	bool motionBlurWasEnabled_ = false;
	bool motionBlurLastPlaying_ = false;
	SceneInstanceId motionBlurLastSceneInstanceId_ = kInvalidSceneInstanceId;
	struct WeaponSwapPostEffectHistory {
		SceneInstanceId instance = kInvalidSceneInstanceId;
		uint64_t runSerial = 0;
		bool drawAfterimages = false;
		int switchedGaussianKernel = 0;
		int switchedMotionSamples = 0;
		SceneWeaponSwapPostEffectSettings overrides{};
	};
	WeaponSwapPostEffectHistory weaponSwapPostEffectHistory_{};
	SceneInstanceId swapNoiseInstance_ = kInvalidSceneInstanceId;
	uint64_t swapNoiseRunSerial_ = 0;
	float swapNoiseTime_ = 0.0f;
	float chromaticAberrationCenter_[2]{ 0.5f, 0.5f };
	float chromaticAberrationIntensity_ = 0.003f;
	float chromaticAberrationFalloff_ = 1.5f;
};
