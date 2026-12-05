// 役割: CPUパーティクル描画で共有するPipelineStateとRootSignatureを管理する。
#pragma once
#include <d3d12.h>
#include <d3dx12.h>
#include <wrl.h>
#include "../math/Vector2.h"
#include "../math/Vector3.h"
#include "../math/Vector4.h"
#include "../math/Matrix4x4.h"

class DirectXCommon;
class Camera;

class ParticleCommon {
private:
	static ParticleCommon* instance_;

	ParticleCommon() = default;
	~ParticleCommon() = default;
	ParticleCommon(const ParticleCommon&) = delete;
	ParticleCommon& operator=(const ParticleCommon&) = delete;

public:
	static ParticleCommon* GetInstance();
	static void DeleteInstance();

public:
	struct VertexData{
		Vector4 position;
		Vector2 texcoord;
		Vector3 normal;
		Vector4 color;
	};

	enum class BlendMode {
		kBlendModeNone,
		kBlendModeNormal,
		kBlendModeAdd,
		kBlendModeSubtract,
		kBlendModeMultiply,
		kBlendModeScreen,
		kCountOfBlendMode,
	};

	enum class CullMode {
		kNone,
		kBack,
		kFront,
		kCount,
	};

public:
	void Initialize(DirectXCommon* dxCommon);
	void ResetState();
	void SetCommonRenderState();
	// Post後のsRGB表示RTVと、借用した読取専用D24S8 DSVへの加算専用。
	[[nodiscard]] bool SetSelectionAuraDisplayRenderState(CullMode cullMode);

	void SetDefaultCamera(Camera* camera){ defaultCamera_ = camera; }

	DirectXCommon* GetDxCommon() const{ return dxCommon_; }
	Camera* GetDefaultCamera() const{ return defaultCamera_; }

	ID3D12Resource* GetVertexResource() const{ return vertexResource_.Get(); }
	const D3D12_VERTEX_BUFFER_VIEW& GetVertexBufferView() const{ return vertexBufferView_; }

	void SetBlendMode(BlendMode blendMode) { currentBlendMode_ = blendMode; }
	BlendMode GetBlendMode() const { return currentBlendMode_; }
	void SetRenderState(
		BlendMode blendMode,
		CullMode cullMode,
		bool depthTest,
		bool depthWrite
	);

private:
	void MakeRootSignature();
	void GenerateGraphicsPipeline();
	void CreateVertexResource();
	inline D3D12_STATIC_SAMPLER_DESC MakeStaticSamplerS0();

private:
	DirectXCommon* dxCommon_ = nullptr;
	Camera* defaultCamera_ = nullptr;
	bool isInitialized_ = false;

	Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> graphicsPipelineStates_
		[static_cast<uint32_t>(BlendMode::kCountOfBlendMode)]
		[static_cast<uint32_t>(CullMode::kCount)]
		[2]
		[2];
	Microsoft::WRL::ComPtr<ID3D12PipelineState> selectionAuraDisplayPipelineStates_[static_cast<uint32_t>(CullMode::kCount)];
	BlendMode currentBlendMode_ = BlendMode::kBlendModeNormal;
	CullMode currentCullMode_ = CullMode::kNone;
	bool currentDepthTest_ = true;
	bool currentDepthWrite_ = false;

	Microsoft::WRL::ComPtr<ID3D12Resource> vertexResource_;
	D3D12_VERTEX_BUFFER_VIEW vertexBufferView_{};
	VertexData* vertexData_ = nullptr;
};
