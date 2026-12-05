// 役割: 回転可能なボックスColliderの形状と交差判定用データを定義する。
#pragma once

#include <array>

#include "Collider.h"
#include "../math/Quaternion.h"

class OBBCollider : public Collider {
public:
	struct OBB {
		Vector3 center;
		std::array<Vector3, 3> axis;
		Vector3 halfSize;
	};

public:
	Type GetType() const override { return Type::OBB; }
	bool Intersects(const Collider& other) const override;

	void SetHalfSize(const Vector3& halfSize) { halfSize_ = halfSize; }
	const Vector3& GetHalfSize() const { return halfSize_; }
	// 正規化済みのColliderローカル回転。中心offsetと各軸の半サイズには作用しない。
	void SetLocalAxisRotation(const Quaternion& rotation) { localAxisRotation_ = rotation; }
	// 非退化・直交・右手のワールド軸だけを単位基底（行）にする。失敗時basisは不変。
	static bool TryGetRotationBasis(const Matrix4x4& world, Matrix4x4& basis);

	OBB GetOBB() const;

private:
	Vector3 halfSize_ = { 0.5f, 0.5f, 0.5f };
	Quaternion localAxisRotation_{0, 0, 0, 1};
};
