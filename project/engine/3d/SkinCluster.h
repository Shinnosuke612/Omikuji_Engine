// 役割: Skinning用のJointPaletteと頂点Weight情報を定義する。
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <d3d12.h>
#include <wrl.h>

#include "../math/Matrix4x4.h"

class DirectXCommon;
class Model;
class SrvManager;
struct Skeleton;
struct SkinInfluenceData;

class SkinCluster {
public:
	SkinCluster() = default;
	~SkinCluster();
	SkinCluster(const SkinCluster&) = delete;
	SkinCluster& operator=(const SkinCluster&) = delete;
	SkinCluster(SkinCluster&&) = delete;
	SkinCluster& operator=(SkinCluster&&) = delete;

	static constexpr uint32_t kMaxInfluence = 4;

	struct VertexInfluence {
		std::array<float, kMaxInfluence> weights{};
		std::array<uint32_t, kMaxInfluence> jointIndices{};
	};

	struct PaletteWell {
		Matrix4x4 skeletonSpaceMatrix;
		Matrix4x4 skeletonSpaceInverseTransposeMatrix;
	};

	struct SkinningInformation {
		uint32_t numVertices = 0;
		float padding[3]{};
	};

	void Initialize(
		DirectXCommon* dxCommon,
		SrvManager* srvManager,
		const Skeleton& skeleton,
		const Model& model
	);
    // 新規instance専用。失敗時は描画せず破棄。既存Initializeの呼出契約は維持。
    bool TryInitializeReplay(DirectXCommon* dx, SrvManager* srv, const Skeleton& skeleton, const Model& model);
	void Update(const Skeleton& skeleton);
	void TransitionOutputResource(
		ID3D12GraphicsCommandList* commandList,
		D3D12_RESOURCE_STATES stateAfter
	);

	const D3D12_VERTEX_BUFFER_VIEW& GetInfluenceBufferView() const {
		return influenceBufferView_;
	}
	const D3D12_VERTEX_BUFFER_VIEW& GetSkinnedVertexBufferView() const {
		return skinnedVertexBufferView_;
	}
	uint32_t GetPaletteSrvIndex() const { return paletteSrvIndex_; }
	uint32_t GetInputVertexSrvIndex() const { return inputVertexSrvIndex_; }
	uint32_t GetInfluenceSrvIndex() const { return influenceSrvIndex_; }
	uint32_t GetOutputVertexUavIndex() const { return outputVertexUavIndex_; }
	ID3D12Resource* GetSkinningInformationResource() const {
		return skinningInformationResource_.Get();
	}
	uint32_t GetVertexCount() const {
		return mappedSkinningInformation_
			? mappedSkinningInformation_->numVertices
			: 0;
	}
	bool IsValid() const {
		return sharedInfluences_ && influenceResource_ != nullptr &&
			paletteResource_ != nullptr &&
			outputVertexResource_ != nullptr &&
			skinningInformationResource_ != nullptr;
	}

private:
	friend class Model;
	static void BuildInfluences(const Skeleton&, const Model&, SkinInfluenceData&);
	bool InitializeInternal(DirectXCommon*, SrvManager*, const Skeleton&, const Model&, bool recoverable);
	// SkinClusterが確保したslotだけを返却し、再返却を防ぐ。
	void ReleaseDescriptors();
	static void AddInfluence(
		VertexInfluence& influence,
		float weight,
		uint32_t jointIndex
	);

	SrvManager* srvManager_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12Resource> influenceResource_;
	D3D12_VERTEX_BUFFER_VIEW influenceBufferView_{};
	uint32_t influenceSrvIndex_ = UINT32_MAX;

	Microsoft::WRL::ComPtr<ID3D12Resource> paletteResource_;
	PaletteWell* mappedPalette_ = nullptr;
	uint32_t paletteSrvIndex_ = UINT32_MAX;
	uint32_t inputVertexSrvIndex_ = UINT32_MAX;
	Microsoft::WRL::ComPtr<ID3D12Resource> outputVertexResource_;
	D3D12_VERTEX_BUFFER_VIEW skinnedVertexBufferView_{};
	uint32_t outputVertexUavIndex_ = UINT32_MAX;
	D3D12_RESOURCE_STATES outputVertexResourceState_ =
		D3D12_RESOURCE_STATE_COMMON;
	Microsoft::WRL::ComPtr<ID3D12Resource> skinningInformationResource_;
	SkinningInformation* mappedSkinningInformation_ = nullptr;
	uint32_t jointCount_ = 0;
	std::shared_ptr<const SkinInfluenceData> sharedInfluences_;
};

// Modelが再初期化されても、既存の個体が参照中の旧データは寿命を保つ。
struct SkinInfluenceData {
	std::vector<SkinCluster::VertexInfluence> vertices;
	std::vector<Matrix4x4> inverseBind;
};
