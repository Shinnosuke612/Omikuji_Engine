// 役割: Scene内で使用するカメラを選択し、追従・経路・Pause状態を更新する。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../../SceneRuntimeObjectBinding.h"
#include "../../../../engine/3d/CameraPathRuntime.h"
#include "../../../../engine/3d/Camera.h"
#include "../../../camera/ThirdPersonCameraController.h"
#include "../events/SceneEventSystem.h"

class Camera;
class Player;
class SceneDocument;
class GameCameraPreferences;
struct SceneComponent;
struct SceneEntity;

// Camera・Player・Objectは所有しない。Player/Physics更新の前後で追従処理を分ける。
class SceneCameraSystem {
public:
	// Gameが所有。Player追従の入力値だけへ確定設定を重ねる。
	void SetGameCameraPreferences(const GameCameraPreferences* preferences) { gameCameraPreferences_ = preferences; }
	void SetGuardInputOwner(uint64_t owner) { guardInputOwner_ = owner; }
	void Reset();
	// Runtimeの死亡継続開始/世代破棄と対で呼ぶ。IDのみ固定しScene/Cameraを所有しない。
	// 未開始追従は開始せず、対象欠落時は最後の画を保持する。
	void BeginDeathContinuation(const SceneDocument& document);
	void ClearDeathContinuation();
	// 正のworldDeltaだけで既存Path/追従を進める。Before/AfterはPhysicsの前後に一回ずつ。
	void UpdateDeathBeforeSimulation(SceneDocument& document, Camera* camera, Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings, float worldDelta);
	void UpdateDeathAfterSimulation(SceneDocument& document, Camera* camera, Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings, float worldDelta);
	// 追従/入力/Player dissolveを評価せず行列だけ確定する。
	void HoldDeathCamera(Camera* camera);
	// 入力とCameraPathを先に評価する。入力非許可でも追従と既存Pathの時計は継続する。
	void UpdateBeforeSimulation(
		SceneDocument& document,
		Camera* camera,
		Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		float deltaTime,
		bool runtimeActive,
		bool playing,
		bool acceptGameplayInput = true
	);
	// 移動後のPlayer座標へ追従Cameraを合わせ、最終行列を更新する。
	void UpdateAfterSimulation(
		SceneDocument& document,
		Camera* camera,
		Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		float deltaTime,
		bool runtimeActive,
		bool playing,
		bool acceptGameplayInput = true
	);
	void UpdatePaused(Camera* camera, Camera* debugCamera);
	// 遷移中の表示同期。選択/経路/入力を進めず、初回追従位置とCamera行列だけを確定する。
	void UpdateTransitionHold(
		SceneDocument& document,
		Camera* camera,
		Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings
	);

	Camera* SelectSceneViewCamera(
		Camera* camera,
		Camera* debugCamera,
		bool paused
	) const;
	bool ApplyComponentToCamera(
		const SceneDocument& document,
		const SceneEntity& cameraEntity,
		const SceneComponent& cameraComponent,
		Camera* camera,
		float aspectRatio
	) const;

	bool IsFirstPersonMode() const {
		return thirdPersonCameraEntityId_ != 0 &&
			playerCameraController_.IsFirstPersonMode();
	}
	bool IsPathPlaying() const { return cameraPathRuntime_.IsPlaying(); }
	// 分散出現の視錐台サンプルを、同じ主カメラ源の連続更新に限定する。
	const SceneEntity* ActiveCameraEntity(const SceneDocument& document) const { return ResolveActiveCameraEntity(document); }
	uint64_t ActiveCameraPathEntityId() const { return activeCameraPathEntityId_; }
	// 注視点と建物設定は同じ追従カメラから取得する。手前距離と視線の左右片幅は建物判定用のワールド単位。
	bool TryGetPlayerFollowFocus(const SceneDocument& document, Vector3& focus, float& minimumBuildingCoverage,
		const Camera* presentationCamera = nullptr, float* buildingFadeFocusInset = nullptr,
		float* buildingFadeRayHalfWidth = nullptr) const;
	// 後段一回だけ、実行側が確定した敵中心を使用。targetId=0で入力側の注視点へ戻す。
	void UpdateCombatFocusPresentation(const SceneDocument&, const Camera& inputCamera,
		const std::vector<SceneRuntimeObjectBinding>& bindings, uint64_t targetId, const Vector3& targetFocus, float deltaTime);
	void ClearCombatFocusPresentation();
	Camera* GetCombatFocusPresentationCamera() { return combatFocusActive_ ? &combatFocusCamera_ : nullptr; }
	// カメラの押し戻しと描画除外で同じ建物の範囲を使う。
	static bool IsAlleyCameraOccluder(const std::string& modelPath);
	bool HasCurrentPathTransform() const {
		return cameraPathRuntime_.HasCurrentTransform();
	}
	const Transform& GetCurrentPathTransform() const {
		return cameraPathRuntime_.GetCurrentTransform();
	}
	uint64_t ConsumeCompletedCameraPathEntityId();
	void ApplyEventRequests(
		SceneDocument& document,
		Camera* camera,
		Player* player,
		const std::vector<SceneCameraRequest>& requests
	);

private:
	const GameCameraPreferences* gameCameraPreferences_ = nullptr;
	uint64_t guardInputOwner_ = 0;
	enum class DeathCameraMode { Hold, Fixed, Follow, Path };
	bool ValidateDeathCamera(const SceneDocument& document);
	void ApplyActiveCamera(
		const SceneDocument& document,
		Camera* camera
	) const;
	void UpdateCameraSwitch(
		const SceneDocument& document,
		bool playing
	);
	const SceneEntity* ResolveActiveCameraEntity(
		const SceneDocument& document
	) const;
	const SceneEntity* ResolveThirdPersonTarget(
		const SceneDocument& document,
		const SceneEntity& cameraEntity,
		const SceneComponent& thirdPerson
	) const;
	bool UpdateThirdPersonCamera(
		SceneDocument& document,
		Camera* camera,
		Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		float deltaTime,
		bool playing,
		bool acceptMouseInput
	);
	void ApplyPlayerDissolve(
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		bool enabled
	) const;
	bool TryStartCameraPath(
		SceneDocument& document,
		Camera* camera
	);
	bool StartCameraPath(
		SceneDocument& document,
		Camera* camera,
		const SceneEntity& pathEntity,
		const SceneComponent& path
	);
	void HandlePathFinished(
		const SceneDocument& document,
		Camera* camera,
		Player* player
	);
	void SyncPlayerController(
		const SceneDocument& document,
		Camera* camera,
		Player* player
	);
	void InitializePauseDebugCamera(Camera* camera, Camera* debugCamera);

	bool deathContinuation_ = false;
	DeathCameraMode deathCameraMode_ = DeathCameraMode::Hold;
	uint64_t deathCameraEntityId_ = 0;
	uint64_t deathTargetEntityId_ = 0;
	uint64_t deathPathEntityId_ = 0;
	ThirdPersonCameraController playerCameraController_;
	Camera combatFocusCamera_;
	Vector3 combatFocusOffset_{}, combatFocusPoint_{};
	uint64_t combatFocusGeneration_ = 0, combatFocusCameraEntityId_ = 0;
	bool combatFocusActive_ = false;
	CameraPathRuntime cameraPathRuntime_;
	bool playerCameraInitialized_ = false;
	bool debugCameraInitialized_ = false;
	bool wasPlaying_ = false;
	uint64_t activeCameraEntityId_ = 0;
	uint64_t thirdPersonCameraEntityId_ = 0;
	uint64_t activeCameraPathEntityId_ = 0;
	uint64_t completedCameraPathEntityId_ = 0;
};
