// 役割: 親子関係をたどり、循環を防ぎながらワールドTransformを計算する。
#include "SceneTransformResolver.h"

#include "SceneDocument.h"
#include "../math/Math.h"

#include <cmath>
#include <cstdint>
#include <unordered_set>

namespace {
	Transform ResolveScene2DTransformRecursive(
		const SceneDocument& document,
		const SceneEntity& entity,
		std::unordered_set<uint64_t>& visited
	) {
		Transform result{};
		result.scale = entity.transform.scale;
		result.rotate = MakeEulerFromQuaternion(entity.transform.rotate);
		result.translate = entity.transform.translate;
		if (entity.parentId == 0 || !visited.insert(entity.id).second) {
			return result;
		}

		const SceneEntity* parent = document.FindEntity(entity.parentId);
		if (!parent) {
			return result;
		}

		const Transform parentTransform = ResolveScene2DTransformRecursive(
			document,
			*parent,
			visited
		);
		const float scaledX = result.translate.x * parentTransform.scale.x;
		const float scaledY = result.translate.y * parentTransform.scale.y;
		const float cosine = std::cos(parentTransform.rotate.z);
		const float sine = std::sin(parentTransform.rotate.z);
		result.translate.x =
			parentTransform.translate.x + scaledX * cosine - scaledY * sine;
		result.translate.y =
			parentTransform.translate.y + scaledX * sine + scaledY * cosine;
		result.rotate.z += parentTransform.rotate.z;
		result.scale.x *= parentTransform.scale.x;
		result.scale.y *= parentTransform.scale.y;
		return result;
	}

	Matrix4x4 ResolveSceneWorldMatrixRecursive(
		const SceneDocument& document,
		const SceneEntity& entity,
		std::unordered_set<uint64_t>& visited
	) {
		const auto pose = SceneTransformResolver::ResolveVisualLocalTransform(document, entity);
		const Matrix4x4 local = MakeAffineMatrix(pose.scale, pose.rotate, pose.translate);
		if (entity.parentId == 0 || !visited.insert(entity.id).second) {
			return local;
		}

		const SceneEntity* parent = document.FindEntity(entity.parentId);
		if (!parent) {
			return local;
		}
		return Multiply(
			local,
			ResolveSceneWorldMatrixRecursive(document, *parent, visited)
		);
	}
}

namespace SceneTransformResolver {
	QuaternionTransform ResolveVisualLocalTransform(const SceneDocument& document, const SceneEntity& entity) {
		const auto& reference = document.GetVisualReference();
		if (!reference || reference->shotRootId != entity.id || !document.GetResolvedVisualBackground()) {
			return entity.transform;
		}
		// 剣とカメラの距離は制作単位のまま保つ。壁の非一様scaleは面上の位置にだけ影響する。
		const auto& frame = document.GetVisualSurfaceFrame();
		const Vector3 unit{1.0f, 1.0f, 1.0f};
		const auto pose = Multiply(MakeAffineMatrix(unit, entity.transform.rotate, entity.transform.translate),
			MakeAffineMatrix(unit, frame.rotate, frame.translate));
		return {entity.transform.scale, MakeQuaternionFromRotationMatrix(pose),
			{pose.m[3][0], pose.m[3][1], pose.m[3][2]}};
	}

	Transform ResolveScene2DTransform(
		const SceneDocument& document,
		const SceneEntity& entity
	) {
		std::unordered_set<uint64_t> visited;
		return ResolveScene2DTransformRecursive(document, entity, visited);
	}

	Matrix4x4 ResolveSceneWorldMatrix(
		const SceneDocument& document,
		const SceneEntity& entity
	) {
		std::unordered_set<uint64_t> visited;
		return ResolveSceneWorldMatrixRecursive(document, entity, visited);
	}

	Transform ResolveScene3DTransform(
		const SceneDocument& document,
		const SceneEntity& entity
	) {
		const Matrix4x4 world = ResolveSceneWorldMatrix(document, entity);
		Transform result{};
		result.scale = entity.transform.scale;
		result.rotate = MakeEulerFromQuaternion(entity.transform.rotate);
		result.translate = entity.transform.translate;
		result.useQuaternionRotation = true;
		result.quaternionRotate = entity.transform.rotate;
		Vector3 scale{};
		Quaternion rotate = MakeIdentityQuaternion();
		Vector3 translate{};
		if (DecomposeAffineMatrix(world, scale, rotate, translate)) {
			result.scale = scale;
			result.rotate = MakeEulerFromQuaternion(rotate);
			result.translate = translate;
			result.quaternionRotate = rotate;
		}
		return result;
	}
}
