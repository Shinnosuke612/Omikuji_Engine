// 役割: Object3dの更新、アニメーション遷移、モデル描画を実装する。
#include <limits>
#include "Object3d.h"
#include "Object3dCommon.h"
#include "../base/DirectXCommon.h"
#include "../2d/TextureManager.h"
#include "ModelManager.h"
#include "Model.h"
#include "Camera.h"
#include "SrvManager.h"
#include "../debug/DebugRenderer.h"
#include "../utility/Logger.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <exception>
#include <utility>

namespace {

Vector4 MultiplyColor(const Vector4& left, const Vector4& right) {
	return {
		left.x * right.x,
		left.y * right.y,
		left.z * right.z,
		left.w * right.w
	};
}

bool IsSameColor(const Vector4& left, const Vector4& right) {
	return left.x == right.x && left.y == right.y &&
		left.z == right.z && left.w == right.w;
}

} // namespace

namespace {
template<class T>
bool CreateMappedObjectBuffer(DirectXCommon& dx, Microsoft::WRL::ComPtr<ID3D12Resource>& buffer, T*& data) {
	Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
	void* mapped = nullptr;
	if (!dx.TryCreateBufferResource(sizeof(T), candidate) || !candidate ||
		FAILED(candidate->Map(0, nullptr, &mapped)) || !mapped) return false;
	buffer = std::move(candidate);
	data = static_cast<T*>(mapped);
	return true;
}
}

bool Object3d::CreateBaseResources(Object3dCommon& common, CameraForGPU initialCamera) {
	auto* dx = common.GetDxCommon();
	if (!dx) return false;
	decltype(baseResources_) buffers;
	TransformationMatrix* transformData = nullptr;
	CameraForGPU* viewData = nullptr;
	ShadowTransformationMatrix* shadowData = nullptr;
	if (!CreateMappedObjectBuffer(*dx, buffers[0], transformData) ||
		!CreateMappedObjectBuffer(*dx, buffers[1], viewData) ||
		!CreateMappedObjectBuffer(*dx, buffers[2], shadowData)) return false;
	*transformData = {MakeIdentity4x4(), MakeIdentity4x4()};
	*viewData = initialCamera;
	*shadowData = {MakeIdentity4x4()};
	baseResources_ = std::move(buffers);
	transformationMatrixData = transformData;
	cameraData = viewData;
	shadowTransformationMatrixData = shadowData;
	return true;
}

bool Object3d::Initialize(Object3dCommon* common) {
	if (object3dCommon || !common || !CreateBaseResources(*common, {{0,0,-10}, 0})) return false;
	try {
		environmentTextureFilePath_ = "resources/rostock_laage_airport_4k.dds";
		TextureManager::GetInstance()->LoadTexture(environmentTextureFilePath_);
	} catch (const std::exception&) {
		baseResources_ = {};
		transformationMatrixData = nullptr;
		cameraData = nullptr;
		shadowTransformationMatrixData = nullptr;
		return false;
	}

	transform = { {1.0f,1.0f,1.0f},{0.0f,0.0f,0.0f},{0.0f,0.0f,0.0f} };
	camera = common->GetDefaultCamera();
	object3dCommon = common;
	return true;
}

bool Object3d::BeginPreparedInitialize(Object3dCommon& common, Camera& candidateCamera,
	Model* preparedModel, const std::string& key, std::string& diagnostic) {
	auto& textures = *TextureManager::GetInstance();
	if (object3dCommon || !common.GetDxCommon() || !textures.HasTexture(key) ||
		!textures.GetSrvHandleGPU(key).ptr || !textures.GetMetaData(key).IsCubemap()) {
		diagnostic = "Object3d requires an unused instance, a device and a published environment cube.";
		return false;
	}
	try {
		const size_t count = preparedModel ? preparedModel->GetMaterialSlots().size() : 0;
		materialOwners_.resize(count);
		materialSlots_.resize(count);
		materialResourcesForDraw_.resize(count);
		materialTexturesForDraw_.resize(count);
		environmentTextureFilePath_ = key;
	} catch (const std::exception&) {
		preparedStage_ = -1;
		diagnostic = "Failed to allocate prepared Object3d storage.";
		return false;
	}
	object3dCommon = &common;
	camera = &candidateCamera;
	model = preparedModel;
	transform = {{1,1,1},{0,0,0},{0,0,0}};
	preparedStage_ = 1;
	diagnostic.clear();
	return true;
}

RuntimePrepareStep Object3d::StepPreparedInitialize(SceneRuntimePrepareBudget& remaining, std::string& diagnostic) {
	using Step = RuntimePrepareStep;
	diagnostic.clear();
	if (preparedStage_ == 6) return Step::Ready;
	if (preparedStage_ <= 0) {
		diagnostic = "Object3d preparation was not started or failed.";
		return Step::Failed;
	}
	if (!remaining.maxCopyBytes) return Step::Pending;
	// 確保後にコピー予算が足りなければ、同じバッファを次回へ持ち越す。
	const auto prepare = [&](auto& resource, auto*& data, size_t bytes) {
		if (!resource) {
			if (!remaining.maxResourceCreates) return false;
			--remaining.maxResourceCreates;
			if (!CreateMappedObjectBuffer(*object3dCommon->GetDxCommon(), resource, data)) {
				preparedStage_ = -1;
				diagnostic = "Failed to create or map a prepared Object3d buffer.";
				return false;
			}
		}
		if (remaining.maxCopyBytes < bytes) return false;
		remaining.maxCopyBytes -= bytes;
		return true;
	};
	const auto pendingOrFailed = [&] { return preparedStage_ < 0 ? Step::Failed : Step::Pending; };
	switch (preparedStage_) {
	case 1:
		if (!prepare(baseResources_[0], transformationMatrixData, sizeof(TransformationMatrix))) return pendingOrFailed();
		*transformationMatrixData = {MakeIdentity4x4(), MakeIdentity4x4()};
		break;
	case 2:
		if (!prepare(baseResources_[1], cameraData, sizeof(CameraForGPU))) return pendingOrFailed();
		*cameraData = {{0,0,-10}, 0};
		break;
	case 3:
		if (!prepare(baseResources_[2], shadowTransformationMatrixData, sizeof(ShadowTransformationMatrix))) return pendingOrFailed();
		*shadowTransformationMatrixData = {MakeIdentity4x4()};
		break;
	case 4:
		if (preparedMaterialIndex_ < materialSlots_.size()) {
			const auto i = preparedMaterialIndex_;
			auto& material = materialSlots_[i];
			if (!prepare(materialOwners_[i], material.data, sizeof(Material))) return pendingOrFailed();
			*material.data = {};
			material.resource = materialOwners_[i].Get();
			material.modelColor = model->GetMaterialSlots()[i].baseColor;
			UpdateMaterialResource(i);
			if (++preparedMaterialIndex_ < materialSlots_.size()) return Step::Progress;
		}
		break;
	case 5:
		try {
			animationPlayer_.SetAnimations(model ? &model->GetAnimations() : nullptr);
			skeleton_ = model ? CreateSkeleton(model->GetRootNode()) : Skeleton{};
			if (model && model->HasSkinning()) {
				// 頂点は公開済みModelから借り、変形用バッファは個体ごとに描画開始前に揃える。
				auto cluster = std::make_shared<SkinCluster>();
				if (!cluster->TryInitializeReplay(object3dCommon->GetDxCommon(), SrvManager::GetInstance(), skeleton_, *model)) {
					preparedStage_ = -1;
					diagnostic = "Failed to initialize skinning resources for the prepared Object3d.";
					return Step::Failed;
				}
				skinCluster_ = std::move(cluster);
			}
		} catch (const std::exception&) {
			preparedStage_ = -1;
			diagnostic = "Failed to initialize the prepared Object3d animation state.";
			return Step::Failed;
		}
		animationPoseDirty_ = true;
		skinningDispatchPending_ = true;
		break;
	default: return Step::Failed;
	}
	++preparedStage_;
	return preparedStage_ == 6 ? Step::Ready : Step::Progress;
}

void Object3d::Update(){
	UpdateInternal();
}

void Object3d::UpdateAnimation(float deltaTime) {
	if (replayPoseActive_) return;
	if (
		deltaTime > 0.0f &&
		!locomotionPose_ &&
		animationPlayer_.IsEnabled() &&
		animationPlayer_.IsPlaying()
	) {
		animationPoseDirty_ = true;
	}
	animationPlayer_.Update(deltaTime);
}

void Object3d::UpdateForCamera(Camera* camera) {
	this->camera = camera;
	UpdateInternal();
}

void Object3d::UpdateInternal() {
	if (replayPoseActive_) {
		// ReplayのWorldは既にroot/親/表示補正込み。別ViewでもPoseを再評価しない。
		transformationMatrixData->WVP = camera ? Multiply(transformationMatrixData->World, camera->GetViewProjectionMatrix()) : transformationMatrixData->World;
		if (camera) cameraData->worldPosition = camera->GetTranslate();
		return;
	}
	objectWorldMatrix_ = transform.useQuaternionRotation
		? MakeAffineMatrix(
			transform.scale,
			transform.quaternionRotate,
			transform.translate
		)
		: MakeAffineMatrix(
			transform.scale,
			transform.rotate,
			transform.translate
		);
	if (hasParentMatrixOverride_) {
		objectWorldMatrix_ = Multiply(
			objectWorldMatrix_,
			parentMatrixOverride_
		);
	} else if (parent_) {
		objectWorldMatrix_ = Multiply(
			objectWorldMatrix_,
			parent_->objectWorldMatrix_
		);
	}
	const Matrix4x4& worldMatrix = objectWorldMatrix_;

	// ModelのRootNode行列を適用する
	Matrix4x4 modelWorldMatrix = worldMatrix;
	if (model) {
		Matrix4x4 localMatrix = model->HasSkinning()
			? MakeIdentity4x4()
			: model->GetRootNodeLocalMatrix();
		if (animationPoseDirty_) {
			UpdateAnimationPose();
		}

		if (skeleton_.IsValid()) {
			if (!model->HasSkinning()) {
				localMatrix =
					skeleton_.joints[skeleton_.root].skeletonSpaceMatrix;
			}
		}
		modelWorldMatrix = Multiply(localMatrix, worldMatrix);
	}

	// 0倍率も有効。逆行列を作らず、モデルと影の頂点だけを出現原点へ縮退させる。
	modelWorldMatrix = Multiply(modelWorldMatrix, renderWorldDelta_);
	Matrix4x4 worldViewProjectionMatrix;
	if (camera) {
		const Matrix4x4& viewProjectionMatrix = camera->GetViewProjectionMatrix();
		worldViewProjectionMatrix = Multiply(modelWorldMatrix, viewProjectionMatrix);
	}
	else {
		worldViewProjectionMatrix = modelWorldMatrix;
	}

	transformationMatrixData->WVP = worldViewProjectionMatrix;
	transformationMatrixData->World = modelWorldMatrix;

	if (camera) {
		cameraData->worldPosition = camera->GetTranslate();
	}
}

bool Object3d::SetModel(Model* candidate, std::span<const MaterialOverride> overrides) {
	if (!object3dCommon || !object3dCommon->GetDxCommon() ||
		(preparedStage_ != 0 && preparedStage_ != 6)) return false;
	decltype(materialOwners_) owners;
	decltype(materialSlots_) slots;
	decltype(materialResourcesForDraw_) drawResources;
	decltype(materialTexturesForDraw_) drawTextures;
	Skeleton skeleton;
	std::shared_ptr<SkinCluster> cluster;
	try {
		const auto count = candidate ? candidate->GetMaterialSlots().size() : 0;
		owners.resize(count);
		slots.resize(count);
		drawResources.resize(count);
		drawTextures.resize(count);
#if defined(DEVELOPMENT)
		{
			EnemySpawnTrace::Timer allocation(EnemySpawnTrace::Stage::GpuAllocate);
#endif
		for (size_t i = 0; i < count; ++i) {
			auto& slot = slots[i];
			if (!CreateMappedObjectBuffer(*object3dCommon->GetDxCommon(), owners[i], slot.data)) return false;
			*slot.data = {};
			slot.resource = owners[i].Get();
			const auto& material = candidate->GetMaterialSlots()[i];
			slot.modelColor = material.baseColor;
		}
#if defined(DEVELOPMENT)
		}
#endif
		for (size_t i = 0; i < count && !overrides.empty(); ++i) {
			auto& slot = slots[i];
			const auto& material = candidate->GetMaterialSlots()[i];
			const auto match = std::find_if(overrides.begin(), overrides.end(), [&](const MaterialOverride& entry) {
				return entry.enabled && !entry.materialName.empty() && entry.materialName == material.name;
			});
			if (match == overrides.end()) continue;
			slot.colorOverrideEnabled = match->colorOverrideEnabled;
			slot.colorOverride = match->color;
			if (match->texturePath.empty()) continue;
			auto& textures = *TextureManager::GetInstance();
			if (!textures.LoadTexture(match->texturePath) || !textures.HasTexture(match->texturePath)) return false;
			slot.textureOverride = textures.GetSrvHandleGPU(match->texturePath);
			if (!slot.textureOverride.ptr) return false;
			slot.textureOverrideKey = match->texturePath;
		}
		if (candidate) skeleton = CreateSkeleton(candidate->GetRootNode());
		if (candidate && candidate->HasSkinning()) {
			cluster = std::make_shared<SkinCluster>();
			if (!cluster->TryInitializeReplay(object3dCommon->GetDxCommon(),
				SrvManager::GetInstance(), skeleton, *candidate)) return false;
		}
	} catch (const std::exception&) {
		return false;
	}

	// 以前の描画が読む材質とClusterは主DIRECTの参照が保持する。
	attackBodyClip_.reset();
	ClearLocomotionPose();
	replayPoseActive_ = false;
	if (model != candidate) fractureModelOwner_.reset();
	model = candidate;
	materialOwners_.swap(owners);
	materialSlots_.swap(slots);
	materialResourcesForDraw_.swap(drawResources);
	materialTexturesForDraw_.swap(drawTextures);
	UpdateMaterialResources();
	animationPlayer_.SetAnimations(model ? &model->GetAnimations() : nullptr);
	skeleton_ = std::move(skeleton);
	skinCluster_ = std::move(cluster);
	animationPoseDirty_ = true;
	skinningDispatchPending_ = true;
	return true;
}

void Object3d::SetFractureModelOwner(const std::shared_ptr<Model>& owner) {
	if (owner && owner.get() == model) fractureModelOwner_ = owner;
}

void Object3d::UpdateAnimationPose() {
	if (!model || !skeleton_.IsValid()) {
		animationPoseDirty_ = false;
		return;
	}

	const Animation* animation = animationPlayer_.GetCurrentAnimation();
	if (const Animation* attack = attackBodyClip_ ? animationPlayer_.GetClip(*attackBodyClip_) : nullptr) {
		ApplyAnimation(skeleton_, *attack, attackBodyTime_);
	} else if (ApplyLocomotionPose(skeleton_)) {
		// 通常移動は既存Animatorの再生設定から独立した下位サンプル。
	} else if (animationPlayer_.IsEnabled() && animation) {
		if (const Animation* previous =
			animationPlayer_.GetPreviousAnimation()) {
			ApplyAnimationBlend(
				skeleton_,
				*previous,
				animationPlayer_.GetPreviousTime(),
				*animation,
				animationPlayer_.GetTime(),
				animationPlayer_.GetBlendWeight()
			);
		} else {
			ApplyAnimation(
				skeleton_,
				*animation,
				animationPlayer_.GetTime()
			);
		}
	} else {
		ResetSkeletonPose(skeleton_);
	}

	UpdateSkeleton(skeleton_);
	if (skinCluster_) {
		skinCluster_->Update(skeleton_);
		skinningDispatchPending_ = true;
	}
	animationPoseDirty_ = false;
}

bool Object3d::ApplyEditorSkinPose(const Model& expectedModel, const Skeleton& pose) {
	if (model != &expectedModel || !skinCluster_ || !skinCluster_->IsValid() ||
		!pose.IsValid() || pose.joints.size() != skeleton_.joints.size()) return false;
	for (size_t i = 0; i < pose.joints.size(); ++i) {
		const Joint& joint = pose.joints[i];
		if (joint.name != skeleton_.joints[i].name || joint.parent != skeleton_.joints[i].parent) return false;
		for (const auto& row : joint.skeletonSpaceMatrix.m)
			for (float value : row) if (!std::isfinite(value)) return false;
	}
	skinCluster_->Update(pose);
	skinningDispatchPending_ = true;
	return true;
}

void Object3d::DispatchSkinningIfNeeded() {
	if (
		!skinningDispatchPending_ ||
		!skinCluster_ ||
		!skinCluster_->IsValid()
	) {
		return;
	}
	object3dCommon->DispatchSkinning(*skinCluster_);
	skinningDispatchPending_ = false;
}

void Object3d::SetRotateQuaternion(const Quaternion& rotate) {
	transform.quaternionRotate = Normalize(rotate);
	transform.useQuaternionRotation = true;
}

void Object3d::Draw(){
	DrawInternal(false, 1.0f);
}

void Object3d::DrawWithCoverage(float coverage) {
	DrawInternal(false, std::clamp(coverage, 0.0f, 1.0f));
}

bool Object3d::HasVendingGlassSubset() const {
	return model && (!skinCluster_ || !skinCluster_->IsValid()) && model->HasVendingGlass();
}

void Object3d::DrawWithoutVendingGlass() {
	DrawInternal(false, 1.0f, {}, false, MainMaterialPass::WithoutGlass);
}

void Object3d::DrawVendingGlass() {
	DrawInternal(false, 1.0f, {}, false, MainMaterialPass::GlassOnly);
}

bool Object3d::TryGetFadeSortDepth(const Matrix4x4& view, bool glass, float& depth) const {
	if (!model || (glass && !object3dCommon->HasVendingGlassPipeline(cullMode_))) return false;
	Vector3 minimum{}, maximum{};
	const bool hasBounds = glass ? model->GetVendingGlassLocalBounds(minimum, maximum) :
		model->GetLocalBounds(minimum, maximum);
	if (!hasBounds) return false;
	const Vector3 center{
		(minimum.x + maximum.x) * 0.5f,
		(minimum.y + maximum.y) * 0.5f,
		(minimum.z + maximum.z) * 0.5f,
	};
	// 頂点描画に使うワールド行列で、境界中心を主カメラのビュー空間へ変換する。
	const Matrix4x4& world = transformationMatrixData->World;
	const Vector3 worldCenter{
		center.x * world.m[0][0] + center.y * world.m[1][0] + center.z * world.m[2][0] + world.m[3][0],
		center.x * world.m[0][1] + center.y * world.m[1][1] + center.z * world.m[2][1] + world.m[3][1],
		center.x * world.m[0][2] + center.y * world.m[1][2] + center.z * world.m[2][2] + world.m[3][2],
	};
	depth = worldCenter.x * view.m[0][2] + worldCenter.y * view.m[1][2] +
		worldCenter.z * view.m[2][2] + view.m[3][2];
	return std::isfinite(depth);
}

void Object3d::DrawForOcclusion(Object3dCommon::OcclusionPass pass, bool tag, float coverage) {
	DrawInternal(false, coverage, pass, tag);
}

void Object3d::DrawEditorGhost() {
#if defined(_DEBUG) || defined(DEVELOPMENT)
	if (!model || model->HasSkinning()) return;
	DrawInternal(true, 1.0f);
#endif
}

void Object3d::DrawAfterimage(const Camera& view, float opacity) {
	if (!replayPoseActive_ || !object3dCommon->HasAfterimagePipeline(cullMode_) ||
		!std::isfinite(opacity) || opacity <= 0.0f) return;
	transformationMatrixData->WVP = Multiply(transformationMatrixData->World, view.GetViewProjectionMatrix());
	cameraData->worldPosition = view.GetTranslate();
	DrawInternal(false, 1.0f, {}, false, MainMaterialPass::Normal, (std::min)(opacity, 1.0f));
}

const Object3d::ColorConstants* Object3d::PrepareColorConstants() {
	auto& dx = *object3dCommon->GetDxCommon();
	const uint64_t epoch = dx.GetSpriteDrawEpoch();
	if (colorEpoch_ != epoch) {
		colorEpoch_ = epoch;
		usedColorConstants_ = 0;
	}
	const auto& transformValue = *transformationMatrixData;
	const auto& cameraValue = *cameraData;
	for (size_t i = 0; i < usedColorConstants_; ++i) {
		const auto& slot = colorConstants_[i];
		// 配列と確定済みのフィールドだけを比較し、構造体のpaddingには依存しない。
		if (std::memcmp(slot.transformValue.WVP.m, transformValue.WVP.m, sizeof(transformValue.WVP.m)) == 0 &&
			std::memcmp(slot.transformValue.World.m, transformValue.World.m, sizeof(transformValue.World.m)) == 0 &&
			slot.cameraValue.worldPosition.x == cameraValue.worldPosition.x &&
			slot.cameraValue.worldPosition.y == cameraValue.worldPosition.y &&
			slot.cameraValue.worldPosition.z == cameraValue.worldPosition.z &&
			slot.cameraValue.environmentCoefficient == cameraValue.environmentCoefficient) return &slot;
	}
	if (usedColorConstants_ == colorConstants_.size()) {
		ColorConstants slot;
		if (!CreateMappedObjectBuffer(dx, slot.transform, slot.transformData) ||
			!CreateMappedObjectBuffer(dx, slot.camera, slot.cameraData)) return nullptr;
		try {
			colorConstants_.push_back(std::move(slot));
		} catch (const std::exception&) {
			return nullptr;
		}
	}
	auto& slot = colorConstants_[usedColorConstants_++];
	*slot.transformData = slot.transformValue = transformValue;
	*slot.cameraData = slot.cameraValue = cameraValue;
	return &slot;
}

void Object3d::DrawInternal(bool editorGhost, float coverage,
	std::optional<Object3dCommon::OcclusionPass> occlusion, bool tag, MainMaterialPass materialPass, float afterimageOpacity) {
	if (!model || !transformationMatrixData || !cameraData ||
		(preparedStage_ != 0 && preparedStage_ != 6)) {
		return;
	}

	auto* dx = object3dCommon->GetDxCommon();
	auto* commandList = dx->GetCommandList();
	if (!commandList) return;
	const auto* constants = PrepareColorConstants();
	const bool skinned = skinCluster_ && skinCluster_->IsValid();
	if (!constants || !dx->TryRetainObjectDraw(constants->transform.Get(), constants->camera.Get(),
		materialResourcesForDraw_, skinned ? skinCluster_ : nullptr, fractureModelOwner_)) return;
	using Pass = Object3dCommon::OcclusionPass;
	if (editorGhost) {
		object3dCommon->SetEditorGhostRenderState(cullMode_);
	} else {
		if (!occlusion || *occlusion == Pass::MainColor || *occlusion == Pass::FadeLayer) {
			if (skinCluster_ && skinCluster_->IsValid()) DispatchSkinningIfNeeded();
		}
		if (afterimageOpacity > 0.0f) object3dCommon->SetAfterimageRenderState(cullMode_, afterimageOpacity);
		else if (occlusion) object3dCommon->SetOcclusionRenderState(cullMode_, *occlusion, tag);
		else object3dCommon->SetCommonRenderState(cullMode_);
	}

	// 署名の設定後にコマンドへ値を記録し、監視ビューと材質CBを共有したままにする。
	if (coverage < 1.0f) {
		commandList->SetGraphicsRoot32BitConstant(9, std::bit_cast<uint32_t>(coverage), 0);
	}

	// 座標変換行列CBufferの場所を設定
	commandList->SetGraphicsRootConstantBufferView(1, constants->transform->GetGPUVirtualAddress());

	commandList->SetGraphicsRootConstantBufferView(4, constants->camera->GetGPUVirtualAddress());

	commandList->SetGraphicsRootDescriptorTable(
		7,
		TextureManager::GetInstance()->GetSrvHandleGPU(environmentTextureFilePath_)
	);

	if (skinCluster_ && skinCluster_->IsValid()) {
		model->DrawWithVertexBufferAndMaterialSlots(
			skinCluster_->GetSkinnedVertexBufferView(),
			materialResourcesForDraw_,
			materialTexturesForDraw_
		);
	}
	else {
		using Subset = Model::MaterialSubset;
		// 色と補助深度で同じ材質分割を使い、建物の窓は通常材質のまま提出する。
		const bool splitVendingGlass = !editorGhost && afterimageOpacity == 0.0f &&
			(!occlusion || *occlusion != Pass::BuildingDepth) &&
			HasVendingGlassSubset() && object3dCommon->HasVendingGlassPipeline(cullMode_);
		if (materialPass != MainMaterialPass::GlassOnly) {
			model->DrawWithMaterialSlots(materialResourcesForDraw_, materialTexturesForDraw_, nullptr,
				splitVendingGlass ? Subset::WithoutVendingGlass : Subset::All);
		}
		if (splitVendingGlass && materialPass != MainMaterialPass::WithoutGlass &&
			(!occlusion || *occlusion == Pass::MainColor)) {
			// ルート署名を替えず、自販機本体と手前の不透明物が作った深度に対して合成する。
			object3dCommon->SetVendingGlassPipeline(cullMode_);
			model->DrawWithMaterialSlots(materialResourcesForDraw_, materialTexturesForDraw_,
				nullptr, Subset::VendingGlassOnly);
			if (occlusion) object3dCommon->SetOcclusionRenderState(cullMode_, *occlusion, tag);
			else object3dCommon->SetCommonRenderState(cullMode_);
		}
	}
}

void Object3d::DrawShadow(const Matrix4x4& lightViewProjection) {
	if (!model || !transformationMatrixData || !shadowTransformationMatrixData ||
		(preparedStage_ != 0 && preparedStage_ != 6)) {
		return;
	}
	if (materialDissolveAmount_ >= 0.98f) {
		return;
	}

	auto* dx = object3dCommon->GetDxCommon();
	auto* commandList = dx->GetCommandList();
	const bool skinned = skinCluster_ && skinCluster_->IsValid();
	if (!commandList || !dx->TryRetainObjectDraw(baseResources_[2].Get(), nullptr, {},
		skinned ? skinCluster_ : nullptr, fractureModelOwner_)) return;

	shadowTransformationMatrixData->WVP = Multiply(transformationMatrixData->World, lightViewProjection);
	if (skinCluster_ && skinCluster_->IsValid()) {
		DispatchSkinningIfNeeded();
	}
	// スキニング済み頂点Bufferを渡すため、ShadowMap.VS と同じ入力レイアウトを使う。
	// SkinningShadowMap.VS は未スキニング頂点/Influence/Paletteを前提にしており、
	// ここで選ぶと未バインドの入力を参照して巨大な三角形をShadowMapへ書き込む。
	object3dCommon->SetShadowRenderState(cullMode_);
	commandList->SetGraphicsRootConstantBufferView(
		0,
		baseResources_[2]->GetGPUVirtualAddress()
	);

	if (skinCluster_ && skinCluster_->IsValid()) {
		model->DrawForShadowWithVertexBuffer(
			skinCluster_->GetSkinnedVertexBufferView()
		);
	}
	else {
		model->DrawForShadow();
	}
}

void Object3d::DrawSkeletonDebug(
	bool drawJointNames,
	bool drawJointAxes,
	float jointRadius,
	float axisLength
) const {
#if defined(_DEBUG) || defined(DEVELOPMENT)
	if (!skeleton_.IsValid() || !camera || !transformationMatrixData) {
		return;
	}

	DebugRenderer* debugRenderer = DebugRenderer::GetInstance();
	const Vector4 lineColor = { 1.0f, 0.65f, 0.12f, 1.0f };
	const Vector4 jointColor = { 0.2f, 0.85f, 1.0f, 1.0f };
	const Vector4 rootColor = { 1.0f, 0.95f, 0.35f, 1.0f };
	const Matrix4x4 objectWorldMatrix = Multiply(objectWorldMatrix_, renderWorldDelta_);

	std::vector<Matrix4x4> jointWorldMatrices(skeleton_.joints.size());
	for (const Joint& joint : skeleton_.joints) {
		jointWorldMatrices[joint.index] = Multiply(
			joint.skeletonSpaceMatrix,
			objectWorldMatrix
		);
	}

	for (const Joint& joint : skeleton_.joints) {
		const Matrix4x4& jointWorldMatrix =
			jointWorldMatrices[joint.index];
		const Vector3 jointPosition = {
			jointWorldMatrix.m[3][0],
			jointWorldMatrix.m[3][1],
			jointWorldMatrix.m[3][2]
		};

		debugRenderer->AddSphere(
			jointPosition,
			joint.index == skeleton_.root
				? jointRadius * 1.35f
				: jointRadius,
			joint.index == skeleton_.root ? rootColor : jointColor
		);
		if (drawJointNames) {
			// Screen座標への投影はScene画像Rectを所有するImGuiManagerへ委譲する。
			debugRenderer->AddWorldLabel(
				jointPosition,
				joint.name,
				{ 1.0f, 1.0f, 1.0f, 1.0f }
			);
		}

		if (drawJointAxes) {
			debugRenderer->AddAxis(jointWorldMatrix, axisLength);
		}

		if (joint.parent.has_value()) {
			const Matrix4x4& parentWorldMatrix =
				jointWorldMatrices[*joint.parent];
			const Vector3 parentPosition = {
				parentWorldMatrix.m[3][0],
				parentWorldMatrix.m[3][1],
				parentWorldMatrix.m[3][2]
			};
			debugRenderer->AddLine(
				parentPosition,
				jointPosition,
				lineColor
			);
		}
	}

#else
	(void)drawJointNames;
	(void)drawJointAxes;
	(void)jointRadius;
	(void)axisLength;
#endif
}

bool Object3d::SetModel(const std::string& filePath, std::span<const MaterialOverride> overrides) {
#if defined(DEVELOPMENT)
	EnemySpawnTrace::Timer setModel(EnemySpawnTrace::Stage::SetModel);
#endif
	auto* candidate = ModelManager::GetInstance()->FindModel(filePath);
	return candidate && SetModel(candidate, overrides);
}

bool Object3d::HasAnimation() const {
	return animationPlayer_.HasAnimations();
}

float Object3d::GetAnimationDuration() const {
	return animationPlayer_.GetDuration();
}

void Object3d::SetAnimatorBoneClips(const std::string& modelPath, const std::vector<std::string>& paths) {
	attackBodyClip_.reset();
	ClearLocomotionPose();
	std::vector<Animation> clips(paths.size());
	std::vector<std::string> names;
	for (size_t i = 0; i < paths.size(); ++i) {
		std::string diagnostic;
		if (model && BoneClipAsset::LoadForAnimator(paths[i], modelPath, *model, names, clips[i], diagnostic)) {
			names.push_back(clips[i].name);
		} else {
			// 空スロットを残すので壊れた素材の後続クリップも同じ番号で再生できる。
			Logger::Log("Animator [" + modelPath + "] " + paths[i] + ": " +
				(model ? diagnostic : "No model is available.") + "\n");
		}
	}
	animationPlayer_.SetAnimations(model ? &model->GetAnimations() : nullptr, std::move(clips));
	animationPoseDirty_ = true;
}

bool Object3d::SampleAttackBody(const std::string* clipName, float time, bool normalizedTime) {
	std::optional<size_t> selected;
	float seconds = time;
	if (clipName && !clipName->empty() && model && model->HasSkinning() && std::isfinite(time)) {
		for (size_t index = 0; index < GetAnimationClipCount(); ++index) {
			if (GetAnimationClipName(index) == *clipName) {
				selected = index;
				const float duration = animationPlayer_.GetClip(index)->duration;
				seconds = normalizedTime ? std::clamp(time, 0.0f, 1.0f) * duration : std::clamp(time, 0.0f, duration);
				break;
			}
		}
	}
	if (selected) CancelWeaponBreakLocomotionReturn();
	if (attackBodyClip_ != selected || (selected && attackBodyTime_ != seconds)) {
		attackBodyClip_ = selected;
		attackBodyTime_ = seconds;
		animationPoseDirty_ = true;
	}
	if (selected) locomotionReturn_ = LocomotionSample{*selected, seconds, 0.0f};
	return selected.has_value();
}

void Object3d::BeginWeaponBreakLocomotionReturn() {
	if (!attackBodyClip_) return;
	const LocomotionSample source{*attackBodyClip_, attackBodyTime_, 0.0f};
	ClearLocomotionPose();
	SampleAttackBody(nullptr, 0.0f);
	locomotionReturn_ = source;
	weaponBreakLocomotionReturn_ = true;
}

void Object3d::CancelWeaponBreakLocomotionReturn() {
	if (weaponBreakLocomotionReturn_) ClearLocomotionPose();
}

bool Object3d::AdvanceLocomotionPose(size_t clipIndex, float rate, float deltaTime, float transitionDuration) {
	const auto* clip = animationPlayer_.GetClip(clipIndex);
	if (!model || !model->HasSkinning() || !animationPlayer_.IsEnabled() || !clip || !clip->IsValid() ||
		!std::isfinite(clip->duration) || clip->duration <= 0.0f ||
		!std::isfinite(rate) || rate <= 0.0f || !std::isfinite(deltaTime) || deltaTime <= 0.0f) return false;
	if (!locomotionPose_ || locomotionPose_->clip != clipIndex) {
		locomotionFrom_ = locomotionPose_ ? locomotionPose_ : locomotionReturn_;
		if (!locomotionFrom_ && animationPlayer_.GetCurrentAnimation())
			locomotionFrom_ = LocomotionSample{animationPlayer_.GetCurrentClipIndex(), animationPlayer_.GetTime(), 0.0f};
		locomotionBlendElapsed_ = 0.0f;
		locomotionBlendDuration_ = std::isfinite(transitionDuration) ? (std::max)(transitionDuration, 0.0f) : 0.0f;
		locomotionPose_ = LocomotionSample{clipIndex, 0.0f, rate};
		locomotionReturn_.reset();
	}
	locomotionPose_->rate = rate;
	locomotionPose_->seconds = std::fmod(locomotionPose_->seconds + deltaTime * rate, clip->duration);
	locomotionBlendElapsed_ += deltaTime;
	if (locomotionBlendElapsed_ >= locomotionBlendDuration_) {
		locomotionFrom_.reset();
		weaponBreakLocomotionReturn_ = false;
	}
	else if (locomotionFrom_ && locomotionFrom_->rate > 0.0f) {
		const auto* from = animationPlayer_.GetClip(locomotionFrom_->clip);
		if (from && from->duration > 0.0f)
			locomotionFrom_->seconds = std::fmod(locomotionFrom_->seconds + deltaTime * locomotionFrom_->rate, from->duration);
	}
	animationPoseDirty_ = true;
	return true;
}

bool Object3d::ClearLocomotionPose(bool preserveReturnPose) {
	const bool changed = locomotionPose_.has_value() || (weaponBreakLocomotionReturn_ && !preserveReturnPose);
	animationPoseDirty_ |= changed;
	locomotionPose_.reset();
	locomotionFrom_.reset();
	if (!preserveReturnPose) {
		locomotionReturn_.reset();
		weaponBreakLocomotionReturn_ = false;
	}
	return changed;
}

bool Object3d::ApplyLocomotionPose(Skeleton& pose, float extraTime) const {
	if (!animationPlayer_.IsEnabled()) return false;
	if (!locomotionPose_) {
		// HitStop中は通常移動の更新が来ないため、Blend元の時刻を進めず描画する。
		if (!weaponBreakLocomotionReturn_ || !locomotionReturn_) return false;
		const auto* clip = animationPlayer_.GetClip(locomotionReturn_->clip);
		if (!clip || !clip->IsValid()) return false;
		ApplyAnimation(pose, *clip, locomotionReturn_->seconds);
		return true;
	}
	const auto& sample = *locomotionPose_;
	const auto* clip = animationPlayer_.GetClip(sample.clip);
	if (!clip || !clip->IsValid() || clip->duration <= 0.0f) return false;
	const float seconds = std::fmod(sample.seconds + extraTime * sample.rate, clip->duration);
	if (locomotionFrom_ && locomotionBlendDuration_ > 0.0f) {
		const auto& source = *locomotionFrom_;
		const auto* from = animationPlayer_.GetClip(source.clip);
		if (from && from->IsValid()) {
			const float fromSeconds = source.rate > 0.0f && from->duration > 0.0f ?
				std::fmod(source.seconds + extraTime * source.rate, from->duration) : source.seconds;
			float weight = std::clamp((locomotionBlendElapsed_ + extraTime) / locomotionBlendDuration_, 0.0f, 1.0f);
			if (animationPlayer_.GetBlendCurve() == AnimationBlendCurve::SmoothStep)
				weight = weight * weight * (3.0f - 2.0f * weight);
			ApplyAnimationBlend(pose, *from, fromSeconds, *clip, seconds, weight);
			return true;
		}
	}
	ApplyAnimation(pose, *clip, seconds);
	return true;
}

bool Object3d::SampleJointLocalForContact(const std::string& joint, const std::string& attackClip,
	float attackTime, float deltaTime, Matrix4x4& result) const {
	if (!model || !skeleton_.IsValid()) return false;
	const auto found = skeleton_.jointMap.find(joint);
	if (found == skeleton_.jointMap.end() || found->second < 0 ||
		static_cast<size_t>(found->second) >= skeleton_.joints.size()) return false;
	auto pose = skeleton_;
	const Animation* attack = nullptr;
	if (!attackClip.empty()) {
		for (size_t i = 0; i < animationPlayer_.GetClipCount(); ++i) {
			const auto* clip = animationPlayer_.GetClip(i);
			if (clip && clip->name == attackClip) { attack = clip; break; }
		}
	}
	if (attack) {
		ApplyAnimation(pose, *attack, std::clamp(attackTime, 0.0f, attack->duration));
	} else if (!attackBodyClip_ && ApplyLocomotionPose(pose, deltaTime)) {
		// 明示攻撃Clipがない通常サンプルは、その時刻の通常移動姿勢を使う。
	} else {
		auto player = animationPlayer_;
		player.Update(deltaTime);
		const auto* clip = player.GetCurrentAnimation();
		const auto* previous = player.GetPreviousAnimation();
		if (!player.IsEnabled() || !clip) ResetSkeletonPose(pose);
		else if (previous) ApplyAnimationBlend(pose, *previous, player.GetPreviousTime(), *clip,
			player.GetTime(), player.GetBlendWeight());
		else ApplyAnimation(pose, *clip, player.GetTime());
	}
	UpdateSkeleton(pose);
	result = pose.joints[found->second].skeletonSpaceMatrix;
	return true;
}

size_t Object3d::GetAnimationClipCount() const {
	return animationPlayer_.GetClipCount();
}

const std::string& Object3d::GetAnimationClipName(size_t clipIndex) const {
	static const std::string emptyName;
	const Animation* clip = animationPlayer_.GetClip(clipIndex);
	return clip ? clip->name : emptyName;
}

void Object3d::SetEnvironmentMap(const std::string& textureFilePath, float coefficient) {
	environmentTextureFilePath_ = textureFilePath;
	if (!environmentTextureFilePath_.empty()) {
		TextureManager::GetInstance()->LoadTexture(environmentTextureFilePath_);
	}
	SetEnvironmentCoefficient(coefficient);
}

bool Object3d::TrySetPreparedEnvironmentMap(const std::string& key, float coefficient) {
	auto& textures = *TextureManager::GetInstance();
	if (preparedStage_ != 6 || !std::isfinite(coefficient) || !textures.HasTexture(key) ||
		!textures.GetSrvHandleGPU(key).ptr || !textures.GetMetaData(key).IsCubemap()) return false;
	try {
		environmentTextureFilePath_ = key;
	} catch (const std::exception&) {
		return false;
	}
	SetEnvironmentCoefficient(coefficient);
	return true;
}

bool Object3d::TrySetPreparedMaterialOverrides(const std::vector<MaterialOverride>& overrides) {
	if (preparedStage_ != 6) return false;
	auto& textures = *TextureManager::GetInstance();
	try {
		// 元slotを維持し、実際に選ぶ最初の有効な上書きだけをすべて検証する。
		auto candidate = materialSlots_;
		for (size_t i = 0; i < candidate.size(); ++i) {
			auto& slot = candidate[i];
			slot.colorOverrideEnabled = false;
			slot.textureOverride = {};
			slot.textureOverrideKey.clear();
			const auto found = std::find_if(overrides.begin(), overrides.end(), [&](const auto& item) {
				return item.enabled && !item.materialName.empty() &&
					item.materialName == model->GetMaterialSlots()[i].name;
			});
			if (found == overrides.end()) continue;
			slot.colorOverrideEnabled = found->colorOverrideEnabled;
			slot.colorOverride = found->color;
			if (!found->texturePath.empty()) {
				if (!textures.HasTexture(found->texturePath)) return false;
				slot.textureOverride = textures.GetSrvHandleGPU(found->texturePath);
				if (!slot.textureOverride.ptr) return false;
				slot.textureOverrideKey = found->texturePath;
			}
		}
		materialSlots_.swap(candidate);
	} catch (const std::exception&) {
		return false;
	}
	UpdateMaterialResources();
	return true;
}

void Object3d::SetEnvironmentCoefficient(float coefficient) {
	cameraData->environmentCoefficient = std::clamp(coefficient, 0.0f, 1.0f);
}

void Object3d::SetColor(const Vector4& color) {
	if (IsSameColor(materialColorMultiplier_, color)) {
		return;
	}
	materialColorMultiplier_ = color;
	UpdateMaterialResources();
}

bool Object3d::TryGetJointWorldMatrix(
	const std::string& jointName,
	Matrix4x4& worldMatrix
) const {
	if (!skeleton_.IsValid()) {
		return false;
	}
	const auto found = skeleton_.jointMap.find(jointName);
	if (
		found == skeleton_.jointMap.end() ||
		found->second < 0 ||
		found->second >= static_cast<int32_t>(skeleton_.joints.size())
	) {
		return false;
	}
	worldMatrix = Multiply(
		skeleton_.joints[found->second].skeletonSpaceMatrix,
		objectWorldMatrix_
	);
	return true;
}

void Object3d::SetEnableLighting(bool enableLighting) {
	if (materialEnableLighting_ == enableLighting) {
		return;
	}
	materialEnableLighting_ = enableLighting;
	UpdateMaterialResources();
}

void Object3d::SetEmissive(float intensity, const Vector4& color) {
	const float clampedIntensity = (std::max)(0.0f, intensity);
	if (materialEmissiveIntensity_ == clampedIntensity &&
		IsSameColor(materialEmissiveColor_, color)) {
		return;
	}
	materialEmissiveIntensity_ = clampedIntensity;
	materialEmissiveColor_ = color;
	UpdateMaterialResources();
}

void Object3d::SetDissolve(
	float amount,
	float edgeWidth,
	float noiseScale
) {
	const float clampedAmount = std::clamp(amount, 0.0f, 1.0f);
	const float clampedEdgeWidth = (std::max)(edgeWidth, 0.0f);
	const float clampedNoiseScale = (std::max)(noiseScale, 0.001f);
	if (materialDissolveAmount_ == clampedAmount &&
		materialDissolveEdgeWidth_ == clampedEdgeWidth &&
		materialDissolveNoiseScale_ == clampedNoiseScale) {
		return;
	}
	materialDissolveAmount_ = clampedAmount;
	materialDissolveEdgeWidth_ = clampedEdgeWidth;
	materialDissolveNoiseScale_ = clampedNoiseScale;
	UpdateMaterialResources();
}

void Object3d::SetMaterialOverrides(
	const std::vector<MaterialOverride>& overrides
) {
	for (MaterialSlotResource& materialSlot : materialSlots_) {
		materialSlot.colorOverrideEnabled = false;
		materialSlot.textureOverride = {};
		materialSlot.textureOverrideKey.clear();
		for (const MaterialOverride& override : overrides) {
			if (!override.enabled || override.materialName.empty()) {
				continue;
			}
			const size_t materialIndex = &materialSlot - materialSlots_.data();
			if (!model || materialIndex >= model->GetMaterialSlots().size() ||
				model->GetMaterialSlots()[materialIndex].name != override.materialName) {
				continue;
			}
			materialSlot.colorOverrideEnabled = override.colorOverrideEnabled;
			materialSlot.colorOverride = override.color;
			if (!override.texturePath.empty() &&
				TextureManager::GetInstance()->LoadTexture(override.texturePath)) {
				materialSlot.textureOverride =
					TextureManager::GetInstance()->GetSrvHandleGPU(override.texturePath);
				materialSlot.textureOverrideKey = override.texturePath;
			}
			break;
		}
	}
	UpdateMaterialResources();
}

void Object3d::SetTextureOverride(D3D12_GPU_DESCRIPTOR_HANDLE handle) {
	if (textureOverrideHandle_.ptr == handle.ptr) {
		return;
	}
	textureOverrideHandle_ = handle;
	UpdateMaterialResources();
}

void Object3d::ClearTextureOverride() {
	if (textureOverrideHandle_.ptr == 0) {
		return;
	}
	textureOverrideHandle_ = {};
	UpdateMaterialResources();
}

void Object3d::UpdateMaterialResources() {
	materialResourcesForDraw_.resize(materialSlots_.size());
	materialTexturesForDraw_.resize(materialSlots_.size());
	for (size_t index = 0; index < materialSlots_.size(); ++index) {
		UpdateMaterialResource(index);
	}
}

void Object3d::UpdateMaterialResource(size_t index) {
		MaterialSlotResource& materialSlot = materialSlots_[index];
		if (!materialSlot.data) {
			return;
		}
		const Vector4 baseColor = materialSlot.colorOverrideEnabled
			? materialSlot.colorOverride
			: materialSlot.modelColor;
		materialSlot.data->color = MultiplyColor(
			baseColor,
			materialColorMultiplier_
		);
		materialSlot.data->enableLighting = materialEnableLighting_ ? 1 : 0;
		materialSlot.data->emissiveIntensity = materialEmissiveIntensity_;
		materialSlot.data->uvTransform = MakeIdentity4x4();
		materialSlot.data->emissiveColor = materialEmissiveColor_;
		materialSlot.data->shininess = 40.0f;
		materialSlot.data->dissolveAmount = materialDissolveAmount_;
		materialSlot.data->dissolveEdgeWidth = materialDissolveEdgeWidth_;
		materialSlot.data->dissolveNoiseScale = materialDissolveNoiseScale_;
		materialResourcesForDraw_[index] = materialSlot.resource;
		materialTexturesForDraw_[index] = textureOverrideHandle_.ptr != 0
			? textureOverrideHandle_
			: materialSlot.textureOverride;
}

namespace {
bool ReplayFinite(const Matrix4x4& value) {
	for (const auto& row : value.m) for (float v : row) if (!std::isfinite(v)) return false;
	return true;
}
bool ReplayFinite(const Vector4& v) {
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}
bool ReplayFinite(const Vector3& v) {
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
// 入力を補正して異なる姿勢を作らず、非有限値/退化Quaternionは入口で拒否する。
bool ReplayValuesValid(const Object3d::ReplayPose& pose) {
	if (!ReplayFinite(pose.renderWorld) || !std::isfinite(pose.environmentCoefficient) ||
		pose.cullMode < Object3dCommon::CullMode::kNone || pose.cullMode >= Object3dCommon::CullMode::kCount) return false;
	for (const auto& j : pose.joints) {
		const auto& q = j.transform.rotate;
		const double length = double(q.x)*q.x + double(q.y)*q.y + double(q.z)*q.z + double(q.w)*q.w;
		if (!ReplayFinite(j.transform.scale) || !ReplayFinite(j.transform.translate) ||
			!std::isfinite(length) || length <= 0.0) return false;
	}
	for (const auto& m : pose.materials) {
		if (!ReplayFinite(m.color) || !ReplayFinite(m.emissiveColor) || !ReplayFinite(m.uvTransform) ||
			!std::isfinite(m.emissiveIntensity) || !std::isfinite(m.shininess) || !std::isfinite(m.dissolveAmount) ||
			!std::isfinite(m.dissolveEdgeWidth) || !std::isfinite(m.dissolveNoiseScale) ||
			m.dissolveAmount != pose.materials.front().dissolveAmount) return false;
	}
	return true;
}
}

bool Object3d::TryGetAfterimageGeometry(Matrix4x4& world, Vector3& minimum, Vector3& maximum) const {
	if (!model || !transformationMatrixData || animationPoseDirty_ || materialDissolveAmount_ >= 0.98f ||
		!model->GetLocalBounds(minimum, maximum)) return false;
	world = transformationMatrixData->World;
	return ReplayFinite(world);
}

bool Object3d::TryGetRenderWorldMatrix(Matrix4x4& out) const {
	if (!model || !transformationMatrixData || animationPoseDirty_ || !ReplayFinite(transformationMatrixData->World)) return false;
	out = transformationMatrixData->World;
	return true;
}

bool Object3d::EstimateAfterimageGpuBytes(uint64_t& bytes) const {
	if (!model || !object3dCommon || !object3dCommon->HasAfterimagePipeline(cullMode_)) return false;
	auto* device = object3dCommon->GetDxCommon()->GetDevice();
	if (!device) return false;
	uint64_t total = 0;
	const auto addBuffers = [&](uint64_t width, uint64_t count, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
		if (!count) return true;
		if (!width) return false;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = width;
		desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = flags;
		const uint64_t size = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
		const auto maximum = (std::numeric_limits<uint64_t>::max)();
		if (!size || size == maximum || count > (maximum - total) / size) return false;
		total += size * count;
		return true;
	};
	// 主ビュー専用の残像は、基本CBと描画時に固定する一対をそれぞれ一組使う。
	if (!addBuffers(sizeof(TransformationMatrix), 2) || !addBuffers(sizeof(CameraForGPU), 2) ||
		!addBuffers(sizeof(ShadowTransformationMatrix), 1) || !addBuffers(sizeof(Material), materialSlots_.size())) return false;
	if (model->HasSkinning()) {
		const uint64_t vertices = model->GetVertexCount();
		if (!addBuffers(sizeof(SkinCluster::PaletteWell) * skeleton_.joints.size(), 1) ||
			!addBuffers(sizeof(SkinCluster::VertexInfluence) * vertices, 1) ||
			!addBuffers(sizeof(Model::VertexData) * vertices, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
			!addBuffers(sizeof(SkinCluster::SkinningInformation), 1)) return false;
	}
	bytes = total;
	return true;
}

bool Object3d::EstimateReplayPoseBytes(const std::string& assetKey, uint64_t& out) const {
	if (!model || assetKey.empty() || ModelManager::GetInstance()->FindModel(assetKey) != model ||
		materialSlots_.size() != model->GetMaterialSlots().size()) return false;
	uint64_t bytes = sizeof(ReplayPose) + 128;
	const auto limit = (std::numeric_limits<uint64_t>::max)();
	auto add = [&](uint64_t count, uint64_t size) {
		if (count > (limit - bytes) / size) return false;
		bytes += count * size; return true;
	};
	// reserve/string容量、同時に存在する一個の採取candidateも含め余地を持たせる。
	if (!add(assetKey.size() + 32, 4) || !add(environmentTextureFilePath_.size() + 32, 4) ||
		!add(skeleton_.joints.size(), sizeof(ReplayJoint) * 4) || !add(materialSlots_.size(), sizeof(ReplayMaterial) * 4)) return false;
	for (const auto& j : skeleton_.joints) if (!add(j.name.size() + 32, 4)) return false;
	for (size_t i = 0; i < materialSlots_.size(); ++i) {
		const auto& key = materialSlots_[i].textureOverrideKey.empty() ? model->GetMaterialSlots()[i].textureFilePath : materialSlots_[i].textureOverrideKey;
		if (!add(key.size() + 32, 4)) return false;
	}
	out = bytes; return true;
}

bool Object3d::CaptureReplayPose(const std::string& assetKey, ReplayPose& out) const {
	// CaptureはCPU値のコピーのみ。未評価のAnimationをここで進めない。
	if (!model || assetKey.empty() || ModelManager::GetInstance()->FindModel(assetKey) != model ||
		animationPoseDirty_ || !transformationMatrixData || !cameraData || textureOverrideHandle_.ptr != 0 ||
		materialSlots_.size() != model->GetMaterialSlots().size()) return false;
	auto* textures = TextureManager::GetInstance();
	if (!textures->HasTexture(environmentTextureFilePath_)) return false;
	ReplayPose candidate;
	candidate.joints.reserve(skeleton_.joints.size());
	candidate.materials.reserve(materialSlots_.size());
	candidate.modelKey = assetKey;
	candidate.environmentKey = environmentTextureFilePath_;
	candidate.renderWorld = transformationMatrixData->World;
	candidate.environmentCoefficient = cameraData->environmentCoefficient;
	candidate.cullMode = cullMode_;
	for (const auto& joint : skeleton_.joints)
		candidate.joints.push_back({joint.name, joint.parent.value_or(-1), joint.transform});
	for (size_t i = 0; i < materialSlots_.size(); ++i) {
		const auto& slot = materialSlots_[i];
		if (!slot.data || (slot.textureOverride.ptr != 0 && slot.textureOverrideKey.empty())) return false;
		ReplayMaterial value;
		value.color = slot.data->color;
		value.enableLighting = slot.data->enableLighting;
		value.emissiveIntensity = slot.data->emissiveIntensity;
		value.uvTransform = slot.data->uvTransform;
		value.emissiveColor = slot.data->emissiveColor;
		value.shininess = slot.data->shininess;
		value.dissolveAmount = slot.data->dissolveAmount;
		value.dissolveEdgeWidth = slot.data->dissolveEdgeWidth;
		value.dissolveNoiseScale = slot.data->dissolveNoiseScale;
		value.textureKey = slot.textureOverrideKey.empty() ? model->GetMaterialSlots()[i].textureFilePath : slot.textureOverrideKey;
		if (!value.textureKey.empty() && !textures->HasTexture(value.textureKey)) return false;
		candidate.materials.push_back(std::move(value));
	}
	if (!ReplayValuesValid(candidate)) return false;
	out = std::move(candidate);
	return true;
}

bool Object3d::ApplyReplayPose(const ReplayPose& pose) {
	if (!model || pose.modelKey.empty() || ModelManager::GetInstance()->FindModel(pose.modelKey) != model ||
		!transformationMatrixData || !cameraData || !shadowTransformationMatrixData ||
		pose.joints.size() != skeleton_.joints.size() || pose.materials.size() != materialSlots_.size() ||
		materialTexturesForDraw_.size() != materialSlots_.size() ||
		!ReplayValuesValid(pose) || (model->HasSkinning() && (!skinCluster_ || !skinCluster_->IsValid()))) return false;
	auto* textures = TextureManager::GetInstance();
	if (!textures->HasTexture(pose.environmentKey)) return false;
	for (size_t i = 0; i < pose.materials.size(); ++i) {
		if (!materialSlots_[i].data || (!pose.materials[i].textureKey.empty() && !textures->HasTexture(pose.materials[i].textureKey))) return false;
	}
	// 骨構成と階層計算まで一時コピーで検証し、拒否時は表示先も変更しない。
	Skeleton candidate = skeleton_;
	for (size_t i = 0; i < pose.joints.size(); ++i) {
		const auto& value = pose.joints[i];
		if (value.name != candidate.joints[i].name || value.parent != candidate.joints[i].parent.value_or(-1)) return false;
		candidate.joints[i].transform = value.transform;
	}
	if (candidate.IsValid()) UpdateSkeleton(candidate);
	for (const auto& joint : candidate.joints) if (!ReplayFinite(joint.skeletonSpaceMatrix)) return false;

	skeleton_ = std::move(candidate);
	if (skinCluster_) { skinCluster_->Update(skeleton_); skinningDispatchPending_ = true; }
	animationPoseDirty_ = false;
	replayPoseActive_ = true;
	transformationMatrixData->World = pose.renderWorld;
	cullMode_ = pose.cullMode;
	environmentTextureFilePath_ = pose.environmentKey;
	cameraData->environmentCoefficient = pose.environmentCoefficient;
	textureOverrideHandle_ = {};
	for (size_t i = 0; i < pose.materials.size(); ++i) {
		const auto& value = pose.materials[i];
		auto& slot = materialSlots_[i];
		slot.data->color = value.color;
		slot.data->enableLighting = value.enableLighting;
		slot.data->emissiveIntensity = value.emissiveIntensity;
		slot.data->uvTransform = value.uvTransform;
		slot.data->emissiveColor = value.emissiveColor;
		slot.data->shininess = value.shininess;
		slot.data->dissolveAmount = value.dissolveAmount;
		slot.data->dissolveEdgeWidth = value.dissolveEdgeWidth;
		slot.data->dissolveNoiseScale = value.dissolveNoiseScale;
		slot.textureOverrideKey = value.textureKey;
		slot.textureOverride = value.textureKey.empty() ? D3D12_GPU_DESCRIPTOR_HANDLE{} : textures->GetSrvHandleGPU(value.textureKey);
		materialTexturesForDraw_[i] = slot.textureOverride;
	}
	// 影の非表示判定も、通常描画と同じ確定材質を使う。
	materialDissolveAmount_ = pose.materials.empty() ? 0.0f : pose.materials.front().dissolveAmount;
	UpdateInternal();
	return true;
}


bool Object3d::ApplyRigidFracturePose(const ReplayPose& source, const Matrix4x4& world) {
	if (preparedStage_ != 6 || !model || model->HasSkinning() || source.materials.size() + 1 != materialSlots_.size() ||
		!ReplayValuesValid(source) || !ReplayFinite(world)) return false;
	auto* textures = TextureManager::GetInstance();
	if (!textures->HasTexture(source.environmentKey)) return false;
	for (const auto& material : source.materials)
		if (!material.textureKey.empty() && !textures->HasTexture(material.textureKey)) return false;

	// 原本の確定結果を同じスロットへコピーし、共有Modelの材質や断面スロットは書き換えない。
	environmentTextureFilePath_ = source.environmentKey;
	cameraData->environmentCoefficient = source.environmentCoefficient;
	cullMode_ = source.cullMode;
	for (size_t i = 0; i < source.materials.size(); ++i) {
		const auto& m = source.materials[i];
		auto& slot = materialSlots_[i];
		*slot.data = {m.color, m.enableLighting, m.emissiveIntensity, {}, m.uvTransform, m.emissiveColor,
			m.shininess, m.dissolveAmount, m.dissolveEdgeWidth, m.dissolveNoiseScale};
		slot.textureOverrideKey = m.textureKey;
		slot.textureOverride = m.textureKey.empty() ? D3D12_GPU_DESCRIPTOR_HANDLE{} : textures->GetSrvHandleGPU(m.textureKey);
		materialTexturesForDraw_[i] = slot.textureOverride;
	}
	materialDissolveAmount_ = source.materials.empty() ? 0.0f : source.materials.front().dissolveAmount;
	replayPoseActive_ = true;
	animationPoseDirty_ = false;
	SetRigidFractureWorld(world);
	return true;
}

bool Object3d::TryResolveRigidFractureWorld(const Matrix4x4& objectWorld, Matrix4x4& out) const {
	if (!model || model->HasSkinning() || animationPoseDirty_ || !ReplayFinite(objectWorld)) return false;
	const auto& local = skeleton_.IsValid() ? skeleton_.joints[skeleton_.root].skeletonSpaceMatrix : model->GetRootNodeLocalMatrix();
	const auto world = Multiply(Multiply(local, objectWorld), renderWorldDelta_);
	if (!ReplayFinite(world)) return false;
	out = world;
	return true;
}

void Object3d::SetRigidFractureWorld(const Matrix4x4& world) {
	if (replayPoseActive_ && transformationMatrixData) transformationMatrixData->World = world;
}

bool Object3d::TryInitializeReplay(Object3dCommon* common, const ReplayPose& pose, bool useDefaultCamera) {
	if (object3dCommon || !common || !common->GetDxCommon()) return false;
	auto* cached = ModelManager::GetInstance()->FindModel(pose.modelKey);
	if (!cached || cached->GetMaterialSlots().size() != pose.materials.size() ||
		!CreateBaseResources(*common, {})) return false;
	object3dCommon = common;
	camera = useDefaultCamera ? common->GetDefaultCamera() : nullptr;
	if (!SetModel(cached)) return false;
	// Replayは収録した姿勢を適用し、モデルのアニメーションを再生しない。
	animationPlayer_.SetAnimations(nullptr);
	try {
		return ApplyReplayPose(pose);
	} catch (const std::exception&) {
		return false;
	}
}

bool Object3d::ComputeReplayBounds(const ReplayPose& pose, ReplayBounds& out) {
    auto* source = ModelManager::GetInstance()->FindModel(pose.modelKey);
    if (!source || !ReplayValuesValid(pose)) return false;
    Skeleton skeleton = CreateSkeleton(source->GetRootNode());
    if (skeleton.joints.size() != pose.joints.size()) return false;
    for (size_t i = 0; i < skeleton.joints.size(); ++i) {
        if (skeleton.joints[i].name != pose.joints[i].name ||
            skeleton.joints[i].parent.value_or(-1) != pose.joints[i].parent) return false;
    }
    // 初回の逆バインド検査にはリプレイ姿勢の適用前の骨格を渡す。
    const auto skin = source->HasSkinning() ? source->GetSkinInfluences(skeleton) : nullptr;
    for (size_t i = 0; i < skeleton.joints.size(); ++i) {
        skeleton.joints[i].transform = pose.joints[i].transform;
    }
    if (skeleton.IsValid()) UpdateSkeleton(skeleton);
    std::vector<Matrix4x4> palette;
    if (skin) {
        palette.reserve(skin->inverseBind.size());
        for (size_t i = 0; i < skin->inverseBind.size(); ++i)
            palette.push_back(Multiply(skin->inverseBind[i], skeleton.joints[i].skeletonSpaceMatrix));
    }
    auto transformPoint = [](const Vector4& v, const Matrix4x4& m) {
        return Vector4{
            v.x*m.m[0][0]+v.y*m.m[1][0]+v.z*m.m[2][0]+v.w*m.m[3][0],
            v.x*m.m[0][1]+v.y*m.m[1][1]+v.z*m.m[2][1]+v.w*m.m[3][1],
            v.x*m.m[0][2]+v.y*m.m[1][2]+v.z*m.m[2][2]+v.w*m.m[3][2], 1.0f };
    };
    ReplayBounds result;
    const auto& vertices = source->GetVertices();
    for (size_t i = 0; i < vertices.size(); ++i) {
        Vector4 position = vertices[i].position;
        if (skin) {
            const auto& influence = skin->vertices[i];
            Vector4 sum{}; float total = 0;
            for (float weight : influence.weights) { if (!std::isfinite(weight)) return false; total += weight; }
            for (size_t w = 0; total > 0 && w < SkinCluster::kMaxInfluence; ++w) {
                const float weight = influence.weights[w];
                const auto joint = influence.jointIndices[w];
                if (joint >= palette.size()) return false;
                const auto v = transformPoint(position, palette[joint]);
                sum.x += v.x*weight; sum.y += v.y*weight; sum.z += v.z*weight;
            }
            if (total > 0) position = {sum.x, sum.y, sum.z, 1};
        }
        const auto v = transformPoint(position, pose.renderWorld);
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
        if (!result.valid) { result.min = result.max = {v.x,v.y,v.z}; result.valid = true; }
        else {
            result.min = {(std::min)(result.min.x,v.x),(std::min)(result.min.y,v.y),(std::min)(result.min.z,v.z)};
            result.max = {(std::max)(result.max.x,v.x),(std::max)(result.max.y,v.y),(std::max)(result.max.z,v.z)};
        }
    }
    if (!result.valid) return false;
    out = result;
    return true;
}
