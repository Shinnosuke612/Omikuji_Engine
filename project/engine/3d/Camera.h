// 役割: 視点のTransform、投影行列、ViewProjectionを管理する。
#pragma once
#include "../math/Vector2.h"
#include "../math/Vector3.h"
#include "../math/Vector4.h"
#include "../math/Matrix4x4.h"
#include "../math/Transform.h"
#include "../base/WinApp.h"
class Camera{

public:
	// Orbit 有効時は操作可能なマウス入力を先に反映し、視点と投影の各行列を更新する。
	void Update();
	// Orbit の設定から位置と向きを求め、ワールド・ビュー行列を更新する。投影と ViewProjection も必要なら Update または UpdatePreviewMatrices を呼ぶ。
	void UpdateOrbitTransform();
	// 設定済みの視点と投影を各行列に反映する。マウス入力は取得しない。
	void UpdatePreviewMatrices();

	// ImGui で視点・投影の設定を編集する。反映には Update または UpdatePreviewMatrices を呼ぶ。
	void DrawImGui(const char* label = "Camera");

	// Orbit を有効にすると、SetLookAt で設定した向きの保持を解除する。
	void SetOrbitMode(bool isOrbitMode) {
		isOrbitMode_ = isOrbitMode;
		if (isOrbitMode_) {
			usesLookAtMatrix_ = false;
		}
	}
	bool IsOrbitMode() const { return isOrbitMode_; }

	// Orbit の中心はワールド座標で渡す。
	void SetOrbitTarget(const Vector3& target) { orbitTarget_ = target; }
	// 距離の下限は Orbit の行列更新時に適用される。
	void SetOrbitDistance(float distance) { orbitDistance_ = distance; }
	// yaw と pitch はラジアン。pitch の制限は Orbit の行列更新時に適用される。
	void SetOrbitAngle(float yaw, float pitch) {
		orbitYaw_ = yaw;
		orbitPitch_ = pitch;
	}

	Camera();

	// Transform の直接指定は SetLookAt の向きの保持を解除する。Orbit 有効時は更新で Orbit の位置と向きが適用される。
	// SetRotate の Euler 角はラジアン。
	void SetRotate(const Vector3& rotate){
		usesLookAtMatrix_ = false;
		transform.rotate = rotate;
		transform.useQuaternionRotation = false;
	}
	void SetRotateQuaternion(const Quaternion& rotate) {
		usesLookAtMatrix_ = false;
		transform.quaternionRotate = Normalize(rotate);
		transform.useQuaternionRotation = true;
	}
	void SetTranslate(const Vector3& translate){
		usesLookAtMatrix_ = false;
		transform.translate = translate;
	}
	// Orbit を解除し、ワールド座標の位置から対象を向く行列をその場で作る。位置と対象が同じ場合は +Z を向く。
	void SetLookAt(const Vector3& translate, const Vector3& target);

	// 縦視野角をラジアンで指定する。投影の設定は次回の行列更新で反映される。
	void SetFovY(float fovY){ fovY_ = fovY; }
	void SetAspectRatio(float aspectRatio){ aspectRatio_ = aspectRatio; }
	// クリップ距離はビュー空間の距離。0 < nearClip < farClip を満たす値を渡す。
	void SetNearClip(float nearClip){ nearClip_ = nearClip; }
	void SetFarClip(float farClip){ farClip_ = farClip; }

	// 行列への参照を返す。更新を挟むと、同じ参照から更新後の値が見える。
	const Matrix4x4& GetWorldMatrix() const{ return worldMatrix; }
	const Matrix4x4& GetViewMatrix() const{ return viewMatrix; }
	const Matrix4x4& GetProjectionMatrix() const{ return projectionMatrix; }
	const Matrix4x4& GetViewProjectionMatrix() const{ return viewProjectionMatrix; }

	const Vector3& GetRotate() const{ return transform.rotate; }
	const Quaternion& GetRotateQuaternion() const {
		return transform.quaternionRotate;
	}
	bool UsesQuaternionRotation() const {
		return transform.useQuaternionRotation;
	}
	const Vector3& GetTranslate() const{ return transform.translate; }
	const Vector3& GetOrbitTarget() const { return orbitTarget_; }
	float GetOrbitDistance() const { return orbitDistance_; }
	float GetOrbitYaw() const { return orbitYaw_; }
	float GetOrbitPitch() const { return orbitPitch_; }

	float GetFovY() const{ return fovY_; }
	float GetAspectRatio() const{ return aspectRatio_; }
	float GetNearClip() const{ return nearClip_; }
	float GetFarClip() const{ return farClip_; }

private:
	void UpdateOrbitMouseControl();

private:
	Transform transform;
	Matrix4x4 worldMatrix;
	Matrix4x4 viewMatrix;
	Matrix4x4 projectionMatrix;
	float fovY_ = 0.45f;
	float aspectRatio_ = float(WinApp::kClientWidth) / float(WinApp::kClientHeight);
	float nearClip_ = 0.1f;
	float farClip_ = 1000.0f;
	Matrix4x4 viewProjectionMatrix;

	bool isOrbitMode_ = false;
	bool usesLookAtMatrix_ = false;

	Vector3 orbitTarget_ = { 0.0f, 0.0f, 0.0f };
	float orbitDistance_ = 10.0f;

	float orbitYaw_ = 0.0f;
	float orbitPitch_ = 0.0f;

	float orbitMinDistance_ = 0.1f;
	float orbitMaxPitch_ = 1.55f;
};

