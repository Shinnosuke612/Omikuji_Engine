// 役割: ワールド行列からOBBの軸と半サイズを計算する。
#include "OBBCollider.h"

#include "SphereCollider.h"
#include "../math/Matrix4x4.h"
#include "../math/Math.h"
#include <cmath>
namespace {
	Vector3 GetMatrixAxis(const Matrix4x4& matrix, uint32_t index) {
		Vector3 axis = {
			matrix.m[index][0],
			matrix.m[index][1],
			matrix.m[index][2]
		};

		axis = Math::Normalize(axis);
		if (Math::Length(axis) < 0.000001f) {
			if (index == 0) {
				return { 1.0f, 0.0f, 0.0f };
			}
			if (index == 1) {
				return { 0.0f, 1.0f, 0.0f };
			}
			return { 0.0f, 0.0f, 1.0f };
		}

		return axis;
	}
}

bool OBBCollider::Intersects(const Collider& other) const {
	if (!CanCollideWith(other)) {
		return false;
	}

	switch (other.GetType()) {
	case Type::Sphere:
		return CheckCollision(static_cast<const SphereCollider&>(other), *this);
	case Type::OBB:
		return CheckCollision(*this, static_cast<const OBBCollider&>(other));
	default:
		return false;
	}
}

bool OBBCollider::TryGetRotationBasis(const Matrix4x4& world, Matrix4x4& basis) {
	std::array<Vector3, 3> axes;
	for (size_t i = 0; i < axes.size(); ++i) {
		const Vector3 axis{world.m[i][0], world.m[i][1], world.m[i][2]};
		const float length = Math::Length(axis);
		if (!std::isfinite(length) || length <= 1e-6f) return false;
		axes[i] = Math::Multiply(axis, 1.0f / length);
	}
	if (std::abs(Math::Dot(axes[0], axes[1])) > 1e-4f ||
		std::abs(Math::Dot(axes[1], axes[2])) > 1e-4f ||
		std::abs(Math::Dot(axes[2], axes[0])) > 1e-4f ||
		Math::Dot(axes[0], Math::Cross(axes[1], axes[2])) <= 0) return false;
	basis = MakeIdentity4x4();
	for (size_t i = 0; i < axes.size(); ++i) {
		basis.m[i][0] = axes[i].x;
		basis.m[i][1] = axes[i].y;
		basis.m[i][2] = axes[i].z;
	}
	return true;
}

OBBCollider::OBB OBBCollider::GetOBB() const {
	OBB obb{};
	obb.center = GetWorldCenter();
	obb.halfSize = {
		halfSize_.x * GetWorldAxisScale(0),
		halfSize_.y * GetWorldAxisScale(1),
		halfSize_.z * GetWorldAxisScale(2)
	};

	const Matrix4x4 fallbackMatrix = MakeIdentity4x4();
	const Matrix4x4& worldMatrix =
		GetWorldMatrix() ? *GetWorldMatrix() : fallbackMatrix;
	const auto& q = localAxisRotation_;
	if (q.x != 0 || q.y != 0 || q.z != 0) {
		Matrix4x4 basis;
		if (TryGetRotationBasis(worldMatrix, basis)) {
			// row-vector規約。親の各軸の長さはhalfSizeで適用済みなので、向きだけを合成する。
			const Matrix4x4 rotated = Multiply(MakeRotateMatrix(q), basis);
			for (size_t i = 0; i < obb.axis.size(); ++i) {
				obb.axis[i] = {rotated.m[i][0], rotated.m[i][1], rotated.m[i][2]};
			}
			return obb;
		}
	}
	obb.axis[0] = GetMatrixAxis(worldMatrix, 0);
	obb.axis[1] = GetMatrixAxis(worldMatrix, 1);
	obb.axis[2] = GetMatrixAxis(worldMatrix, 2);

	return obb;
}
