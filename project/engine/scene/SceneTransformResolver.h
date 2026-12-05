// 役割: HierarchyからEntityの2Dおよび3DワールドTransformを解決する。
#pragma once

#include "../math/Matrix4x4.h"
#include "../math/Transform.h"

class SceneDocument;
struct SceneEntity;

namespace SceneTransformResolver {
	// 演出根の制作オフセットにだけ着弾面を合成する。保存するローカルTRSは書き換えない。
	QuaternionTransform ResolveVisualLocalTransform(const SceneDocument& document, const SceneEntity& entity);
	Transform ResolveScene2DTransform(
		const SceneDocument& document,
		const SceneEntity& entity
	);

	Matrix4x4 ResolveSceneWorldMatrix(
		const SceneDocument& document,
		const SceneEntity& entity
	);

	Transform ResolveScene3DTransform(
		const SceneDocument& document,
		const SceneEntity& entity
	);
}
