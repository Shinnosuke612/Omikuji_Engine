// 役割: プレイヤーの移動状態、物理ボディ、表示オブジェクトとの同期、攻撃中の体の向きを管理する。
#pragma once
#include <cstdint>

#include "../../engine/collision/Collider.h"
#include "../../engine/physics/PhysicsBody.h"
#include "../../engine/math/Vector3.h"
#include "../../engine/math/Transform.h"

class Object3d;
class Object3dCommon;
class Camera;
struct Matrix4x4;

class Player {
public:
	// 表示オブジェクトを新規作成し、Finalize まで所有する。
	void Initialize(Object3dCommon* object3dCommon, const char* modelName);
	// 既存の表示オブジェクトを借りる。物理ボディはその Transform を参照するため、利用中はオブジェクトを有効に保つ。
	void Initialize(Object3d* object);
	// 物理の前に呼び、このフレームの入力による速度と体の向きを決める。
	// 入力を受け付けない場合は水平の入力速度をゼロにし、鉛直速度を引き継ぐ。
	// bodyTurnStep は通常旋回の更新量だけに掛かる時間係数。0 で向き保持、1 で基準の一更新。
	void Update(
		const Camera* camera,
		bool acceptGameplayInput,
		float bodyTurnStep = 1.0f
	);
	// 物理の後に呼び、補正済みの位置を Player と描画に反映する。
	void PostPhysicsUpdate();
	void Draw();
	void DrawShadow(const Matrix4x4& lightViewProjection);
	// 呼び出し側でこの Player の物理利用を終えてから呼ぶ。自分で生成した表示オブジェクトを解放する。
	void Finalize();

	const Vector3& GetPosition() const { return position_; }
	// 直近の Update で求めたワールド空間の移動入力方向。入力がなければゼロ。速度倍率や吹き飛びは含まない。
	const Vector3& GetMoveInputDirection() const { return moveInputDirection_; }
	Collider* GetCollider() const { return collider_; }
	// 物理側が速度や接地状態を更新するための参照。ボディの所有者は Player。
	PhysicsBody& GetPhysicsBody() { return physicsBody_; }
	// 現在の環境の歩行基準速度。水中補正を含み、ダッシュ/入力/状態を変更しない。
	float GetWalkSpeed() const { return moveSpeed_ * (inWater_ ? waterMoveSpeedMultiplier_ : 1.0f); }
	// 直近の Update で走行キーを受け付けたか。実際に移動したかは IsRunRequested では判定できない。
	bool IsRunRequested() const { return runRequested_; }
	bool IsInWater() const { return inWater_; }
	Object3d* GetObject() const { return object_; }
	// 指定したコライダーを物理ボディでも借りる。呼び出し側で使用中の寿命を管理する。
	void SetCollider(Collider* collider);
	// 表示オブジェクトを配置し直し、速度・接地状態・攻撃中の体向きロックをリセットする。
	void SetTransform(const Transform& transform);
	// Runtime専用。回転だけを保持/解放し、再反映した場合true。callerがEntity/子孫を同期する。
	// 世代/owner変更時には旧姿勢を破棄。位置・速度・接地・保存データは変更しない。
	bool SetAttackBodyFacingLock(bool active, uint64_t documentGeneration, uint64_t ownerEntityId);
	// 配置変更/無効化では旧回転を書き戻さず破棄する。次Updateで補間状態を再初期化。
	void ClearAttackBodyFacingLock();
	bool IsAttackBodyFacingLocked() const { return attackBodyFacingLocked_; }
	// turnResponsiveness は 0～1 の追従量。faceMoveInput を有効にすると体の向きに移動入力を使う。
	void SetBehaviorSettings(
		float moveSpeed,
		float jumpVelocity,
		float turnResponsiveness,
		float dashMultiplier,
		bool cameraRelativeMove,
		bool allowJump,
		bool faceMoveInput
	);
	// 次の Update に使う遊泳状態を設定する。移動速度倍率は 0～1、上昇速度は 0 以上に収める。
	void SetWaterState(
		bool inWater,
		float moveSpeedMultiplier,
		float swimUpSpeed
	);

private:
	void ApplyPosition();
	void SyncRotationStateFromObject();

private:
	Object3d* object_ = nullptr;
	bool ownsObject_ = false;
	Collider* collider_ = nullptr;
	PhysicsBody physicsBody_;
	Vector3 position_ = { 0.0f, 1.0f, -4.0f };
	Vector3 moveInputDirection_{};
	float moveSpeed_ = 10.8f;
	float turnResponsiveness_ = 0.018f;
	float jumpVelocity_ = 37.2f;
	float dashMultiplier_ = 1.65f;
	float currentYaw_ = 0.0f;
	float currentPitch_ = 0.0f;
	Quaternion currentRotation_ = { 0.0f, 0.0f, 0.0f, 1.0f };
	bool rotationInitialized_ = false;
	// Runtime Scene/ownerに限定した値snapshot。Object/Entityの借用pointerは保持しない。
	bool attackBodyFacingLocked_ = false, attackBodyUsesQuaternion_ = false;
	uint64_t attackBodyGeneration_ = 0, attackBodyOwner_ = 0;
	Vector3 attackBodyEuler_{};
	Quaternion attackBodyQuaternion_ = { 0.0f, 0.0f, 0.0f, 1.0f };
	bool cameraRelativeMove_ = true;
	bool faceMoveInput_ = false;
	bool allowJump_ = true;
	bool inWater_ = false;
	bool runRequested_ = false;
	float waterMoveSpeedMultiplier_ = 0.45f;
	float waterSwimUpSpeed_ = 12.0f;
};
