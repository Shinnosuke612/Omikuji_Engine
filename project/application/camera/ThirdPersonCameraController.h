// 役割: 三人称カメラの距離、注視点、入力による回転を管理する。
#pragma once

#include <vector>

#include "../../engine/math/Vector3.h"

class Camera;
class OBBCollider;

// 追従の補間状態を保持する。Camera の所有者は、更新に使う間はその Camera を有効に保つ。
class ThirdPersonCameraController {
public:
	// 追従を初期状態に戻し、渡された Camera のオービットモードを解除する。nullptr なら Update は何もしない。
	void Initialize(Camera* camera);
	// ワールド座標の対象位置、対象の Yaw（ラジアン）、経過秒数から Camera の視点と注視点を更新する。
	// 障害物はこの呼び出し中だけ参照する。マウス入力を止めても現在の照準状態で追従は続く。
	void Update(
		const Vector3& targetPosition,
		float targetYaw,
		const std::vector<OBBCollider*>& obstacleColliders,
		float deltaTime,
		bool acceptMouseInput
	);

	// 角度はラジアン。現在角と目標角を同時に設定し、Pitch は設定済みの範囲に収める。
	void SetYawPitch(float yaw, float pitch);
	// ワールド座標の視点と注視点から追従を引き継ぐ。両点がほぼ一致するときは角度を保ち、通常距離をズーム下限にする。
	void SyncFromCameraPose(
		const Vector3& cameraPosition,
		const Vector3& focusPosition
	);
	// 入力視点から描画視点へ平行移動できる量。基準カメラ・履歴は変更しない。
	Vector3 LimitPresentationOffset(const Camera&, const Vector3& offset, const std::vector<OBBCollider*>&) const;
	float GetYaw() const { return yaw_; }
	float GetPitch() const { return pitch_; }
	// 同期または追従で更新されるワールド座標の注視点。過去フレームの値を保持する場合はコピーする。
	const Vector3& GetCurrentFocus() const { return currentFocus_; }
	// 現在の Yaw/Pitch に対応するワールド空間の単位方向。障害物による視点の押し出しは含まない。
	Vector3 GetForwardDirection() const;
	bool IsAimMode() const { return isAimMode_; }
	// 照準中の補間距離で判定する。壁で実際の視点が近づいても、それだけで一人称にはならない。
	bool IsFirstPersonMode() const {
		return isAimMode_ && distance_ <= minDistance_ + 0.05f;
	}

	// 初期距離を設定する前に渡す。無効な組は既定値へ戻す。
	void SetZoomRange(float minimum, float maximum);
	// 通常距離をズーム範囲に収めて現在距離にも反映し、遮蔽の補間をリセットする。
	void SetDistance(float distance);
	// 照準距離には通常ズームと独立した既定の距離制限を使う。
	void SetAimDistance(float distance);
	// 通常時と照準時のオフセットはいずれもワールド座標軸に沿って対象位置に加算する。
	void SetTargetOffset(const Vector3& offset) { targetOffset_ = offset; }
	void SetAimTargetOffset(const Vector3& offset) { aimTargetOffset_ = offset; }
	void SetMouseSensitivity(float sensitivity) { mouseSensitivity_ = sensitivity; }
	void SetMouseInvert(bool invertYaw, bool invertPitch) {
		invertYaw_ = invertYaw;
		invertPitch_ = invertPitch;
	}
	// 上下限はラジアン。指定と同時に現在角と目標角にも適用する。
	void SetPitchLimit(float minPitch, float maxPitch);
	void SetOcclusionMargin(float margin) { occlusionMargin_ = margin; }
	void SetOcclusionSmoothTimes(float pullInSeconds, float recoverySeconds) {
		occlusionPullInSmoothTime_ = pullInSeconds;
		occlusionRecoverySmoothTime_ = recoverySeconds;
	}
	// 注視点の追従とズーム・照準距離の切り替えに共通の平滑化時間。
	void SetPositionSmoothTime(float seconds) { positionSmoothTime_ = seconds; }
	void SetRotationSmoothTime(float seconds) { rotationSmoothTime_ = seconds; }
	void SetFollowTargetYaw(bool enabled) {
		if (followTargetYaw_ == enabled) {
			return;
		}
		followTargetYaw_ = enabled;
		targetYawInitialized_ = false;
	}
	// 遮蔽物による距離短縮を切り替える。カメラ本体と障害物の接触補正は無効化後も働く。
	void SetOcclusionEnabled(bool enabled) { occlusionEnabled_ = enabled; }
	void SetAimModeEnabled(bool enabled) {
		aimModeEnabled_ = enabled;
		if (!enabled) {
			isAimMode_ = false;
		}
	}

private:
	float CameraClearance(const Camera&) const;
	bool RayIntersectOBB(
		const Vector3& origin,
		const Vector3& direction,
		float maxDistance,
		const OBBCollider& collider,
		float& outDistance,
		float clearance = 0.0f,
		float* outExitDistance = nullptr
	) const;
	// 描画直前に近クリップ面の体積を確保する。補正時は呼出側が入力の視線を維持する。
	bool ConstrainCameraPosition(
		const Vector3& desiredFocus,
		const std::vector<OBBCollider*>& obstacleColliders,
		Vector3& position
	) const;
	Vector3 ClosestPointOnOBB(
		const Vector3& point,
		const OBBCollider& collider
	) const;
	float ResolveOcclusionDistance(
		const Vector3& focus,
		const Vector3& desiredCameraPosition,
		const std::vector<OBBCollider*>& obstacleColliders
	) const;

	Camera* camera_ = nullptr;
	float yaw_ = 0.0f;
	float pitch_ = 0.35f;
	float desiredYaw_ = 0.0f;
	float desiredPitch_ = 0.35f;
	float distance_ = 8.0f;
	float targetDistance_ = 8.0f;
	float normalDistance_ = 8.0f;
	float aimDistance_ = 3.0f;
	float minDistance_ = 1.4f;
	float maxDistance_ = 30.0f;
	float zoomMinDistance_ = 1.4f;
	float zoomMaxDistance_ = 30.0f;
	float minPitch_ = -1.45f;
	float maxPitch_ = 1.35f;
	float mouseSensitivity_ = 0.005f;
	float zoomStep_ = 1.0f;
	float positionSmoothTime_ = 0.12f;
	float rotationSmoothTime_ = 0.08f;
	float occlusionMargin_ = 0.45f;
	float occlusionPullInSmoothTime_ = 0.04f;
	float occlusionRecoverySmoothTime_ = 0.18f;
	float occlusionDistance_ = 8.0f;
	float cameraBodyRadius_ = 0.12f;
	bool isAimMode_ = false;
	bool focusInitialized_ = false;
	bool followTargetYaw_ = false;
	bool targetYawInitialized_ = false;
	bool occlusionDistanceInitialized_ = false;
	bool occlusionActive_ = false;
	bool occlusionEnabled_ = true;
	bool aimModeEnabled_ = true;
	bool invertYaw_ = false;
	bool invertPitch_ = false;
	float previousTargetYaw_ = 0.0f;
	Vector3 currentFocus_ = {};
	Vector3 targetOffset_ = { 0.0f, 1.35f, 0.0f };
	Vector3 aimTargetOffset_ = { 0.0f, 1.55f, 0.0f };
};
