// 役割: シーン描画結果を保持するRenderTargetとSRVを管理する。
#pragma once

#include <cstdint>
#include <memory>

#include <d3d12.h>
#include <dxgiformat.h>
#include <wrl.h>

class DirectXCommon;
class SrvManager;

class SceneRenderTarget {
public:
	SceneRenderTarget() = default;
	~SceneRenderTarget();
	SceneRenderTarget(const SceneRenderTarget&) = delete;
	SceneRenderTarget& operator=(const SceneRenderTarget&) = delete;
	SceneRenderTarget(SceneRenderTarget&&) = delete;
	SceneRenderTarget& operator=(SceneRenderTarget&&) = delete;

	struct Desc {
		uint32_t width = 1;
		uint32_t height = 1;
		DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		bool createDepth = true;
		float clearColor[4]{ 0.1f, 0.2f, 0.8f, 1.0f };
	};

	bool Initialize(
		DirectXCommon* dxCommon,
		SrvManager* srvManager,
		uint32_t width,
		uint32_t height
	);
	bool Initialize(
		DirectXCommon* dxCommon,
		SrvManager* srvManager,
		const Desc& desc
	);
	void Resize(uint32_t width, uint32_t height);
	void Begin();
	void Begin(bool clearColor, bool clearDepth);
	void End();

	// 表示色のBegin/End内で、同寸・End済みの主HDR深度を読み取り専用で借りる。
	// 失敗時は状態不変。成功後はEndReadOnlyDepthOverlayまで両ターゲットの再利用・Resize不可。
	[[nodiscard]] bool TryBeginReadOnlyDepthOverlay(SceneRenderTarget& depthSource);
	void EndReadOnlyDepthOverlay();

	// 主HDRのBegin/End内専用。Prepare成功後に以下を記載順で使う。
	bool PrepareOcclusion();
	void ClearOcclusionStencil();
	void BeginOcclusionObjects();
	void BeginOcclusionBuildings();
	void BeginOcclusionComposite(D3D12_GPU_DESCRIPTOR_HANDLE (&inputs)[4], bool useStencil = true);
	void EndOcclusionComposite();

	// 一棟ごとに BeginFadeLayer → BeginFadeLayerComposite → EndOcclusionComposite。
	// 合成中は主色をRTV、層の色・深度と主深度をSRVにする。
	bool PrepareFadeLayer();
	void BeginFadeLayer();
	void BeginFadeLayerComposite(D3D12_GPU_DESCRIPTOR_HANDLE (&inputs)[4]);

	uint32_t GetWidth() const { return width_; }
	uint32_t GetHeight() const { return height_; }
	DXGI_FORMAT GetFormat() const { return format_; }
	D3D12_GPU_DESCRIPTOR_HANDLE GetSrvGpuHandle() const;
	D3D12_GPU_DESCRIPTOR_HANDLE GetDepthSrvGpuHandle() const;
	// 別の同寸ビュー深度を、Begin中の深度なしHDRへ合成するときだけ貸し出す。
	D3D12_GPU_DESCRIPTOR_HANDLE GetDepthSrvForHdrOverlay(const DirectXCommon& dx, const SceneRenderTarget& depthSource) const;

private:
	bool CreateResources();
	void ReleaseDescriptors();
	void ReleaseOcclusionResources();

	DirectXCommon* dxCommon_ = nullptr;
	SrvManager* srvManager_ = nullptr;

	Microsoft::WRL::ComPtr<ID3D12Resource> colorResource_;
	Microsoft::WRL::ComPtr<ID3D12Resource> depthResource_;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap_;

	uint32_t srvIndex_ = UINT32_MAX;
	uint32_t depthSrvIndex_ = UINT32_MAX;
	uint32_t width_ = 1;
	uint32_t height_ = 1;
	DXGI_FORMAT format_ = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	bool createDepth_ = true;
	float clearColor_[4]{ 0.1f, 0.2f, 0.8f, 1.0f };
	bool initialized_ = false;
	bool colorReadable_ = true;
	bool depthReadable_ = false;
	bool depthBorrowed_ = false;
	SceneRenderTarget* readOnlyDepthSource_ = nullptr;

	// 主ビューだけが必要時に作成する補助一式。同寸の間はSRVと画像を再利用する。
	std::unique_ptr<SceneRenderTarget> occlusionObjects_;
	std::unique_ptr<SceneRenderTarget> fadeLayer_;
	Microsoft::WRL::ComPtr<ID3D12Resource> occlusionBuildingDepth_;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> occlusionDsvHeap_;
	D3D12_CPU_DESCRIPTOR_HANDLE occlusionReadOnlyMainDsv_{};
	uint32_t occlusionBuildingSrvIndex_ = UINT32_MAX;
};
