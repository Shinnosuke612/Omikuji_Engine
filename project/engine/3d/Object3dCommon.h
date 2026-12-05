// 役割: Object3d全体で共有する描画状態と既定Cameraを管理する。
#pragma once
#include <d3dx12.h>
#include "../math/Vector3.h"
#include "../math/Vector4.h"
class DirectXCommon;
class Camera;
class SkinCluster;

class Object3dCommon{
public: //メンバ関数
	enum class CullMode {
		kNone,
		kBack,
		kFront,
		kCount
	};

	// シングルトンインスタンスの取得
	static Object3dCommon* GetInstance();

	// コピー禁止
	Object3dCommon(const Object3dCommon&) = delete;
	Object3dCommon& operator=(const Object3dCommon&) = delete;

	//初期化
	void Initialize(DirectXCommon* dxCommon);
	//共通描画設定
	void SetCommonRenderState();
	void SetCommonRenderState(CullMode cullMode);
	// 現在のObject3Dルート署名とbindingを維持し、ガラスPSOだけへ切り替える。
	// 利用可否は色と補助深度の描画前に同じCullModeで確認する。
	bool HasVendingGlassPipeline(CullMode cullMode) const;
	void SetVendingGlassPipeline(CullMode cullMode);
	// 主HDRと通常深度が結合済みのときだけ使う。根本の照明バインドは通常モデルと共通。
	bool HasAfterimagePipeline(CullMode cullMode) const;
	void SetAfterimageRenderState(CullMode cullMode, float opacity);
	// 通常PSOと同じbindingで、Editor虚像のDepth writeだけを無効にする。
	void SetEditorGhostRenderState(CullMode cullMode);
	enum class OcclusionPass { MainColor, ObjectDepthTag, BuildingDepth, FadeLayer };
	enum class OcclusionCompositePass { LegacyOutline, ContinuousOutline, FadeLayer };
	// 専用PSO一式を用意できる場合だけ主ビューから使う。
	bool IsOcclusionReady() const { return occlusionReady_; }
	void SetOcclusionRenderState(CullMode cullMode, OcclusionPass pass, bool tag);
	bool IsContinuousFadeReady(bool withOutline) const {
		return fadeReady_ && (!withOutline || continuousOutlinePipeline_.Get() != nullptr);
	}
	void DrawOcclusionComposite(const D3D12_GPU_DESCRIPTOR_HANDLE (&inputs)[4],
		OcclusionCompositePass pass = OcclusionCompositePass::LegacyOutline);
	void SetSkinningRenderState();
	void SetSkinningRenderState(CullMode cullMode);
	// Shadow passのCullModeに対応するPSOを設定する。既定Backは既存callerとの互換用。
	void SetShadowRenderState(CullMode cullMode = CullMode::kBack);
	void SetSkinningShadowRenderState(CullMode cullMode = CullMode::kBack);
	void DispatchSkinning(SkinCluster& skinCluster);

public:
	
	//setter
	void SetDefaultCamera(Camera* camera){ this->defaultCamera = camera; }

	//getter
	DirectXCommon* GetDxCommon() const{return dxCommon_;}
	Camera* GetDefaultCamera() const{ return defaultCamera; }

	// Skybox用描画設定
	void SetSkyboxRenderState();

private://非公開メンバ関数
	Object3dCommon() = default;
	~Object3dCommon() = default;

	//ルートシグネチャの作成
	void MakeRootSignature();
	//グラフィックパイプラインの生成
	void GenerateGraphicsPipeline();
	void GenerateSkinningGraphicsPipeline();
	void GenerateOcclusionPipelines(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& modelDesc);
	void GenerateSkinningComputePipeline();

	// Skybox用グラフィックパイプラインの生成
	void GenerateSkyboxGraphicsPipeline();
	void GenerateShadowGraphicsPipeline();
	void GenerateSkinningShadowGraphicsPipeline();
	void MakeShadowRootSignature();

	// どこか共通ヘルパに
	inline D3D12_STATIC_SAMPLER_DESC MakeStaticSamplerS0();

	void CreateLightingResource();

private://メンバ変数

	//処理用にDirectXCommonを保持する
	DirectXCommon* dxCommon_ = nullptr;
	//ルートシグネチャ
	Microsoft::WRL::ComPtr < ID3D12RootSignature> rootSignature_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> graphicsPipelineStates_
		[static_cast<uint32_t>(CullMode::kCount)];
	Microsoft::WRL::ComPtr<ID3D12PipelineState> vendingGlassPipelineStates_
		[static_cast<uint32_t>(CullMode::kCount)];
	Microsoft::WRL::ComPtr<ID3D12PipelineState> occlusionPipelineStates_[4][static_cast<uint32_t>(CullMode::kCount)];
	Microsoft::WRL::ComPtr<ID3D12RootSignature> occlusionCompositeRoot_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> occlusionCompositePipeline_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> fadeCompositePipeline_, continuousOutlinePipeline_;
	bool occlusionReady_ = false;
	bool fadeReady_ = false;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> afterimagePipelineStates_[static_cast<uint32_t>(CullMode::kCount)];
	Microsoft::WRL::ComPtr<ID3D12PipelineState> editorGhostPipelineStates_
		[static_cast<uint32_t>(CullMode::kCount)];
	Microsoft::WRL::ComPtr<ID3D12PipelineState> skinningPipelineStates_
		[static_cast<uint32_t>(CullMode::kCount)];
	Microsoft::WRL::ComPtr<ID3D12RootSignature> skinningComputeRootSignature_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> skinningComputePipelineState_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> shadowRootSignature_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> shadowPipelineStates_
		[static_cast<uint32_t>(CullMode::kCount)];
	Microsoft::WRL::ComPtr<ID3D12PipelineState> skinningShadowPipelineStates_
		[static_cast<uint32_t>(CullMode::kCount)];
	//デフォルトカメラ
	Camera* defaultCamera = nullptr;

	Microsoft::WRL::ComPtr<ID3D12PipelineState> skyboxPipelineState_ = nullptr;

private://メンバクラス
	enum class BlendMode{
		//!< ブレンドなし
		kBlendModeNone,
		//!< 通常アルファブレンド
		kBlendModeNormal,
		//!< 加算
		kBlendModeAdd,
		//!< 減算
		kBlendModeSubtract,
		//!< 乗算
		kBlendModeMultiply,
		//!< スクリーン
		kBlendModeScreen,
		//利用してはいけない
		kCountOfBlendMode,
	};
};

