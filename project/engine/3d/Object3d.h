// 役割: モデルインスタンスのTransform、材質、Animation状態、描画を管理する。
#pragma once
#include <optional>
#include <array>
#include "../scene/SceneRuntimePreparation.h"
#include <cstdint>
#include <string>
#include <fstream>
#include <sstream>
#include <cassert>
#include <memory>
#include <span>
#include <vector>
#include "../math/Vector2.h"
#include "../math/Vector3.h"
#include "../math/Vector4.h"
#include "../math/Matrix4x4.h"
#include "../math/Transform.h"
#include "Object3dCommon.h"
#include "Skeleton.h"
#include "SkinCluster.h"
#include <d3d12.h> 

class Model;
class Camera;

class Object3d{
private://インナークラス

	//座標変換行列データ
	struct TransformationMatrix{
		Matrix4x4 WVP;
		Matrix4x4 World;
	};

	struct CameraForGPU {
		Vector3 worldPosition;
		float environmentCoefficient;
	};

	struct ShadowTransformationMatrix {
		Matrix4x4 WVP;
	};

	struct Material {
		Vector4 color;
		int32_t enableLighting;
		float emissiveIntensity;
		float padding[2];
		Matrix4x4 uvTransform;
		Vector4 emissiveColor;
		float shininess;
		float dissolveAmount;
		float dissolveEdgeWidth;
		float dissolveNoiseScale;
	};

	struct MaterialSlotResource {
		ID3D12Resource* resource = nullptr;
		Material* data = nullptr;
		Vector4 modelColor = { 1.0f, 1.0f, 1.0f, 1.0f };
		bool colorOverrideEnabled = false;
		Vector4 colorOverride = { 1.0f, 1.0f, 1.0f, 1.0f };
		D3D12_GPU_DESCRIPTOR_HANDLE textureOverride{};
		std::string textureOverrideKey;
	};

public: //公開メンバ関数
	// Sceneの親・物理・Bindingが実体と内部Transformを借りる。
	Object3d() = default;
	Object3d(const Object3d&) = delete;
	Object3d& operator=(const Object3d&) = delete;
	Object3d(Object3d&&) = delete;
	Object3d& operator=(Object3d&&) = delete;

	struct MaterialOverride {
		std::string materialName;
		bool enabled = false;
		bool colorOverrideEnabled = false;
		Vector4 color = { 1.0f, 1.0f, 1.0f, 1.0f };
		std::string texturePath;
	};

	// GPU address/元Objectへの参照を含まない確定表示値。資源cacheは採取から適用まで不変が前提。
	struct ReplayMaterial {
		Vector4 color{}, emissiveColor{};
		Matrix4x4 uvTransform{};
		int32_t enableLighting = 0;
		float emissiveIntensity = 0, shininess = 0;
		float dissolveAmount = 0, dissolveEdgeWidth = 0, dissolveNoiseScale = 0;
		std::string textureKey;
	};
	struct ReplayJoint {
		std::string name;
		int32_t parent = -1;
		QuaternionTransform transform{};
	};
	struct ReplayPose {
		std::string modelKey, environmentKey;
		// root animation/親/出現補正をすべて含む。適用時に再合成しない。
		Matrix4x4 renderWorld{};
		std::vector<ReplayJoint> joints;
		std::vector<ReplayMaterial> materials;
		float environmentCoefficient = 0;
		Object3dCommon::CullMode cullMode = Object3dCommon::CullMode::kBack;
	};
    struct ReplayBounds { Vector3 min{}, max{}; bool valid = false; };
    // GPU readbackなし。cache内の頂点/共通weightからworld姿勢のboundsを計算する。
    static bool ComputeReplayBounds(const ReplayPose& pose, ReplayBounds& out);
	// Update後の確定姿勢だけを値コピー。assetKeyは現在modelのcache key。
	// 未確定Animation/由来不明texture/非有限値はfalse、out不変。時計/GPU dispatchなし。
	// 採取前の保守的なCPU見積り。配列を確保せずoverflow/未解決modelを拒否する。
	bool EstimateReplayPoseBytes(const std::string& assetKey, uint64_t& out) const;
	bool CaptureReplayPose(const std::string& assetKey, ReplayPose& out) const;
	// 同じmodelを設定済みの表示専用Objectで使用。全検証後に自分の描画資源だけへ適用。
	// 適用後の材質/Transform setterと論理World/Joint getterは使わず、Camera/描画だけを使う。
	// 成功後Update/UpdateForCameraは投影のみ更新し、UpdateAnimationは時計を進めない。
	// GPU前frame完了後・当該frameの最初の影描画前に呼ぶ。SetModelで専用状態を解除。
	// texture同keyの差替え検出/資源保持は延期。拒否時は既存表示を保持する。
	bool ApplyReplayPose(const ReplayPose& pose);
	// 事前準備した剛体破片にだけ適用。材質順は原本と同じで末尾の断面材質は個別に保持する。
	bool ApplyRigidFracturePose(const ReplayPose& source, const Matrix4x4& world);
	// 命中時刻のObject Worldへ、確定済みの剛体モデルルートと表示差分を合成する。
	bool TryResolveRigidFractureWorld(const Matrix4x4& objectWorld, Matrix4x4& out) const;
	// Main Update専用。前の描画完了後、次の影と主ビューより前に両パスで使うWorldを置く。
	void SetRigidFractureWorld(const Matrix4x4& world);

	// 新規の表示専用instanceだけ。失敗したinstanceは描画せず破棄する。cacheをLoadしない。
	bool TryInitializeReplay(Object3dCommon* common, const ReplayPose& pose, bool useDefaultCamera = true);
	// 確定した表示Worldと、cache内のローカル境界だけを読む。
	bool TryGetAfterimageGeometry(Matrix4x4& world, Vector3& minimum, Vector3& maximum) const;
	// 表示専用Object一枠のD3D割当サイズ。共有モデル・テクスチャを含まない。
	bool EstimateAfterimageGpuBytes(uint64_t& bytes) const;
	// ReplayPoseを適用済みの専用枠を、主HDRへ深度読取のみで描く。
	void DrawAfterimage(const Camera& view, float opacity);

	//初期化
	// main専用。公開済み資源を借用し、Readyまで描画しない。
	bool BeginPreparedInitialize(Object3dCommon& common, Camera& candidateCamera, Model* preparedModel, const std::string& publishedEnvironmentKey,
		std::string& diagnostic);
	RuntimePrepareStep StepPreparedInitialize(SceneRuntimePrepareBudget& remaining, std::string& diagnostic);
	bool TrySetPreparedEnvironmentMap(const std::string& publishedKey, float coefficient);
	bool TrySetPreparedMaterialOverrides(const std::vector<MaterialOverride>& resolvedOverrides);
	// 基本CBが揃った時だけ成功する。失敗した個体を更新・公開しない。
	bool Initialize(Object3dCommon* object3dCommon);
	//更新
	void Update();
	void UpdateAnimation(float deltaTime);
	void UpdateForCamera(Camera* camera);
	//描画
	void Draw();
	// この描画だけに適用する画素被覆率。材質と影の状態には保存しない。
	void DrawWithCoverage(float coverage);
	// 分離可能なガラスを通常物から外し、透過順の位置で一度だけ提出する。
	bool HasVendingGlassSubset() const;
	void DrawWithoutVendingGlass();
	void DrawVendingGlass();
	// 代表点のビュー空間Zを返す。境界またはガラス用PSOが未準備ならfalse。
	bool TryGetFadeSortDepth(const Matrix4x4& view, bool glass, float& depth) const;
	// 通常と同じ材質・姿勢を提出し、補助パスでは計算済みの頂点を使う。
	void DrawForOcclusion(Object3dCommon::OcclusionPass pass, bool tag, float coverage = 1.0f);
	bool HasDrawableModel() const { return model != nullptr; }
	// Editorのstatic mesh虚像専用。通常alpha/Depth test、Depthへの書込みなし。
	void DrawEditorGhost();
	// モデルが一致する編集専用Objectのスキニングパレットに、評価済みの骨姿勢を転送する。
	// Update後・Draw前に呼ぶ。Skeletonを借りるのは呼出中のみで、ゲームの再生器には登録しない。
	bool ApplyEditorSkinPose(const Model& expectedModel, const Skeleton& pose);
	void DrawShadow(const Matrix4x4& lightViewProjection);
	void DrawSkeletonDebug(
		bool drawJointNames = false,
		bool drawJointAxes = true,
		float jointRadius = 0.025f,
		float axisLength = 0.08f
	) const;
	//setter
	// 一致するoverrideの画像も揃った場合にだけモデル状態を交換する。nullptrは明示的な解除。
	bool SetModel(Model* model, std::span<const MaterialOverride> overrides = {});
	// 通常キャッシュに属さない破片のModelだけ、借用先を描画完了まで保持できるようにする。
	void SetFractureModelOwner(const std::shared_ptr<Model>& owner);
	// setter
	void SetScale(const Vector3& scale){ transform.scale = scale; }
	void SetRotate(const Vector3& rotate){
		transform.rotate = rotate;
		transform.useQuaternionRotation = false;
	}
	void SetRotateQuaternion(const Quaternion& rotate);
	void ClearRotateQuaternion() { transform.useQuaternionRotation = false; }
	void SetTranslate(const Vector3& translate){transform.translate = translate;}
	bool SetModel(const std::string& filePath, std::span<const MaterialOverride> overrides = {});
	void SetCamera(Camera* camera){ this->camera = camera; }
	void SetParent(const Object3d* parent) { parent_ = parent; }
	// ワールド空間の描画補正。論理World/骨参照/親子Transformには適用しない。
	void SetRenderWorldDelta(const Matrix4x4& matrix) { renderWorldDelta_ = matrix; }
	void SetParentMatrixOverride(const Matrix4x4& matrix) {
		parentMatrixOverride_ = matrix;
		hasParentMatrixOverride_ = true;
	}
	void ClearParentMatrixOverride() { hasParentMatrixOverride_ = false; }
	void SetCullMode(Object3dCommon::CullMode cullMode) {
		cullMode_ = cullMode;
	}
	void SetEnvironmentMap(const std::string& textureFilePath, float coefficient);
	void SetEnvironmentCoefficient(float coefficient);
	void SetAnimationEnabled(bool enabled) {
		animationPlayer_.SetEnabled(enabled);
		animationPoseDirty_ = true;
	}
	void SetAnimationPlaying(bool isPlaying) {
		animationPlayer_.SetPlaying(isPlaying);
	}
	// モデルに対応する素材だけを個体に取り込む。再読込で一覧と再生時刻をリセットする。
	void SetAnimatorBoneClips(const std::string& modelPath, const std::vector<std::string>& paths);
	void ClearAnimationSelection() {
		animationPlayer_.ClearSelection();
		animationPoseDirty_ = true;
	}
	void SetAnimationLoop(bool isLooping) { animationPlayer_.SetLooping(isLooping); }
	void SetAnimationSpeed(float speed) { animationPlayer_.SetSpeed(speed); }
	void SetAnimationTime(float time) {
		animationPlayer_.SetTime(time);
		animationPoseDirty_ = true;
	}
	void SetAnimationBlendCurve(AnimationBlendCurve curve) {
		animationPlayer_.SetBlendCurve(curve);
		animationPoseDirty_ = true;
	}
	bool PlayAnimation(size_t clipIndex, float transitionDuration = 0.0f, bool restart = true) {
		const bool played = animationPlayer_.Play(
			clipIndex,
			transitionDuration,
			restart
		);
		if (played) {
			CancelWeaponBreakLocomotionReturn();
			locomotionReturn_.reset();
		}
		animationPoseDirty_ |= played;
		return played;
	}
	void SetColor(const Vector4& color);
	void SetEnableLighting(bool enableLighting);
	void SetEmissive(float intensity, const Vector4& color = { 1.0f, 1.0f, 1.0f, 1.0f });
	void SetDissolve(
		float amount,
		float edgeWidth = 0.08f,
		float noiseScale = 6.0f
	);
	void SetMaterialOverrides(const std::vector<MaterialOverride>& overrides);
	void SetTextureOverride(D3D12_GPU_DESCRIPTOR_HANDLE handle);
	void ClearTextureOverride();
	uint64_t GetTextureOverridePtr() const {
		return textureOverrideHandle_.ptr;
	}

	// getter（参照返しが軽くて安全）
	const Vector3& GetScale() const{return transform.scale;}
	const Vector3& GetRotate() const{return transform.rotate;}
	const Vector3& GetTranslate() const{return transform.translate;}
	const Quaternion& GetRotateQuaternion() const {
		return transform.quaternionRotate;
	}
	bool UsesQuaternionRotation() const {
		return transform.useQuaternionRotation;
	}
	const Transform& GetTransform() const { return transform; }
	Transform& GetTransform() { return transform; }
	const Matrix4x4& GetWorldMatrix() const { return objectWorldMatrix_; }
	// 描画に提出するモデル→ワールドを値で取得する。未確定・非有限のPoseは返さない。
	bool TryGetRenderWorldMatrix(Matrix4x4& out) const;
	bool HasAnimation() const;
	bool IsAnimationEnabled() const { return animationPlayer_.IsEnabled(); }
	bool IsAnimationPlaying() const { return animationPlayer_.IsPlaying(); }
	bool IsAnimationLooping() const { return animationPlayer_.IsLooping(); }
	bool IsAnimationTransitioning() const { return animationPlayer_.IsTransitioning(); }
	float GetAnimationSpeed() const { return animationPlayer_.GetSpeed(); }
	float GetAnimationTime() const { return animationPlayer_.GetTime(); }
	float GetAnimationBlendWeight() const { return animationPlayer_.GetBlendWeight(); }
	float GetAnimationDuration() const;
	size_t GetAnimationClipCount() const;
	size_t GetAnimationClipIndex() const {
		return animationPlayer_.GetCurrentClipIndex();
	}
	const std::string& GetAnimationClipName(size_t clipIndex) const;
	// 独立した通常移動のループ。攻撃サンプルと既存Animatorの時計を変更しない。
	bool AdvanceLocomotionPose(size_t clipIndex, float rate, float deltaTime, float transitionDuration);
	// 上位姿勢に譲る時は最後の攻撃サンプルを復帰Blendに残す。
	bool ClearLocomotionPose(bool preserveReturnPose = false);
	// 攻撃時計の絶対秒で骨姿勢だけを差し替える。通常Animatorの選択・時計は継続する。
	// nullptrは解除。normalizedTimeならclipの長さに対する0..1で指定し、選択成功時だけtrue。
	bool SampleAttackBody(const std::string* clipName, float time, bool normalizedTime = false);
	// 破壊で攻撃を終了したPoseを、次の有効な通常移動Blendが始まるまで見た目に保つ。
	void BeginWeaponBreakLocomotionReturn();
	// 新しい上位姿勢が入った場合だけ、進行中または開始待ちの破壊Blendを破棄する。
	void CancelWeaponBreakLocomotionReturn();
	// 一時判定専用。GPU更新や再生器の変更を伴わずモデル局所の骨姿勢を評価する。
	bool SampleJointLocalForContact(const std::string& joint, const std::string& attackClip,
		float attackTime, float deltaTime, Matrix4x4& result) const;
	AnimationBlendCurve GetAnimationBlendCurve() const {
		return animationPlayer_.GetBlendCurve();
	}
	const Skeleton* GetSkeleton() const {
		return skeleton_.IsValid() ? &skeleton_ : nullptr;
	}
	bool TryGetJointWorldMatrix(
		const std::string& jointName,
		Matrix4x4& worldMatrix
	) const;
private: //非公開メンバ関数
	enum class MainMaterialPass { Normal, WithoutGlass, GlassOnly };
	void DrawInternal(bool editorGhost, float coverage, std::optional<Object3dCommon::OcclusionPass> occlusion = {},
		bool tag = false, MainMaterialPass materialPass = MainMaterialPass::Normal, float afterimageOpacity = 0.0f);

	struct ColorConstants {
		Microsoft::WRL::ComPtr<ID3D12Resource> transform, camera;
		TransformationMatrix* transformData = nullptr;
		CameraForGPU* cameraData = nullptr;
		TransformationMatrix transformValue{};
		CameraForGPU cameraValue{};
	};
	const ColorConstants* PrepareColorConstants();
	bool CreateBaseResources(Object3dCommon& common, CameraForGPU initialCamera);
	void UpdateMaterialResources();
	void UpdateMaterialResource(size_t index);
	void UpdateAnimationPose();
	bool ApplyLocomotionPose(Skeleton& pose, float extraTime = 0.0f) const;
	void DispatchSkinningIfNeeded();
	void UpdateInternal();
private://メンバ変数
	// 変換・カメラ・影の基本CBと、モデル交換単位の個体材質を別々に所有する。
	std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 3> baseResources_;
	std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> materialOwners_;
	std::vector<ColorConstants> colorConstants_;
	uint64_t colorEpoch_ = 0;
	size_t usedColorConstants_ = 0;
	bool replayPoseActive_ = false;
	int preparedStage_ = 0;
	std::size_t preparedMaterialIndex_ = 0;
	Transform transform;
	Matrix4x4 objectWorldMatrix_ = MakeIdentity4x4();
	Matrix4x4 renderWorldDelta_ = MakeIdentity4x4();
	const Object3d* parent_ = nullptr;
	Matrix4x4 parentMatrixOverride_ = MakeIdentity4x4();
	bool hasParentMatrixOverride_ = false;

	Object3dCommon* object3dCommon = nullptr;


	// 基本CBにMapした書込先。
	TransformationMatrix* transformationMatrixData = nullptr;
	ShadowTransformationMatrix* shadowTransformationMatrixData = nullptr;

	//見た目用のモデル
	Model* model = nullptr;
	std::shared_ptr<Model> fractureModelOwner_;
	Skeleton skeleton_{};
	std::shared_ptr<SkinCluster> skinCluster_;
	//カメラ
	Camera* camera = nullptr;

	CameraForGPU* cameraData = nullptr;
	std::vector<MaterialSlotResource> materialSlots_;
	std::vector<ID3D12Resource*> materialResourcesForDraw_;
	std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> materialTexturesForDraw_;
	Vector4 materialColorMultiplier_ = { 1.0f, 1.0f, 1.0f, 1.0f };
	bool materialEnableLighting_ = true;
	float materialEmissiveIntensity_ = 0.0f;
	Vector4 materialEmissiveColor_ = { 1.0f, 1.0f, 1.0f, 1.0f };
	float materialDissolveAmount_ = 0.0f;
	float materialDissolveEdgeWidth_ = 0.08f;
	float materialDissolveNoiseScale_ = 6.0f;
	std::string environmentTextureFilePath_;
	AnimationPlayer animationPlayer_;
	bool animationPoseDirty_ = true;
	std::optional<size_t> attackBodyClip_;
	float attackBodyTime_ = 0;
	struct LocomotionSample { size_t clip; float seconds, rate; };
	std::optional<LocomotionSample> locomotionPose_, locomotionFrom_, locomotionReturn_;
	bool weaponBreakLocomotionReturn_ = false;
	float locomotionBlendElapsed_ = 0.0f, locomotionBlendDuration_ = 0.0f;
	// Skinning出力は姿勢が変化した時だけ更新し、同一フレームの各描画パスで共有する。
	bool skinningDispatchPending_ = true;
	D3D12_GPU_DESCRIPTOR_HANDLE textureOverrideHandle_{};
	Object3dCommon::CullMode cullMode_ = Object3dCommon::CullMode::kBack;
};

