// 役割: SceneRenderTargetのGPUリソース生成と状態遷移を実装する。
#include "SceneRenderTarget.h"

#include <algorithm>
#include <cassert>
#include <new>
#include <utility>

#include <d3dx12.h>

#include "DirectXCommon.h"
#include "RenderFormats.h"
#include "../3d/SrvManager.h"

SceneRenderTarget::~SceneRenderTarget() {
	assert(!readOnlyDepthSource_ && !depthBorrowed_);
	ReleaseOcclusionResources();
	ReleaseDescriptors();
}

void SceneRenderTarget::ReleaseDescriptors() {
	if (srvManager_) {
		if (depthSrvIndex_ != SrvManager::kInvalidIndex) {
			srvManager_->Free(depthSrvIndex_);
			depthSrvIndex_ = SrvManager::kInvalidIndex;
		}
		if (srvIndex_ != SrvManager::kInvalidIndex) {
			srvManager_->Free(srvIndex_);
			srvIndex_ = SrvManager::kInvalidIndex;
		}
	}
	srvManager_ = nullptr;
}

bool SceneRenderTarget::Initialize(
	DirectXCommon* dxCommon,
	SrvManager* srvManager,
	uint32_t width,
	uint32_t height
) {
	Desc desc{};
	desc.width = width;
	desc.height = height;
	return Initialize(dxCommon, srvManager, desc);
}

bool SceneRenderTarget::Initialize(
	DirectXCommon* dxCommon,
	SrvManager* srvManager,
	const Desc& desc
) {
	assert(dxCommon);
	assert(srvManager);
	if (!dxCommon || !srvManager || initialized_) {
		return false;
	}

	uint32_t srvIndex = SrvManager::kInvalidIndex;
	if (!srvManager->TryAllocate(srvIndex)) {
		return false;
	}
	srvManager_ = srvManager;
	srvIndex_ = srvIndex;

	uint32_t depthSrvIndex = SrvManager::kInvalidIndex;
	if (desc.createDepth && !srvManager->TryAllocate(depthSrvIndex)) {
		ReleaseDescriptors();
		return false;
	}

	dxCommon_ = dxCommon;
	depthSrvIndex_ = depthSrvIndex;
	format_ = desc.format;
	createDepth_ = desc.createDepth;
	for (uint32_t index = 0; index < 4; ++index) {
		clearColor_[index] = desc.clearColor[index];
	}
	// bool初期化の失敗をcallerへ返すため、assert付きhelperを経由しない。
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heapDesc.NumDescriptors = 1;
	HRESULT heapResult = dxCommon_->GetDevice()->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap_));
	bool heapsReady = SUCCEEDED(heapResult) && rtvHeap_;
	if (heapsReady && createDepth_) {
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
		heapDesc.NumDescriptors = 2;
		heapResult = dxCommon_->GetDevice()->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsvHeap_));
		heapsReady = SUCCEEDED(heapResult) && dsvHeap_;
	}

	width_ = (std::max)(desc.width, 1u);
	height_ = (std::max)(desc.height, 1u);
	if (!heapsReady || !CreateResources()) {
		colorResource_.Reset();
		depthResource_.Reset();
		rtvHeap_.Reset();
		dsvHeap_.Reset();
		ReleaseDescriptors();
		dxCommon_ = nullptr;
		return false;
	}
	initialized_ = true;
	return true;
}

void SceneRenderTarget::Resize(uint32_t width, uint32_t height) {
	width = std::clamp(width, 1u, 4096u);
	height = std::clamp(height, 1u, 4096u);
	if (!initialized_ || readOnlyDepthSource_ || depthBorrowed_ || (width_ == width && height_ == height)) {
		return;
	}

	// 主ビューのResizeは前のDIRECT描画の完了後に行う。借用DSVも元画像より先に捨てる。
	ReleaseOcclusionResources();
	width_ = width;
	height_ = height;
	colorResource_.Reset();
	depthResource_.Reset();
	colorReadable_ = true;
	depthReadable_ = false;
	if (!CreateResources()) {
		initialized_ = false;
	}
}

void SceneRenderTarget::Begin() {
	Begin(true, true);
}

void SceneRenderTarget::Begin(bool clearColor, bool clearDepth) {
	if (!initialized_ || readOnlyDepthSource_ || depthBorrowed_) {
		return;
	}

	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = colorResource_.Get();
	barrier.Transition.Subresource =
		D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = colorReadable_
		? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
		: D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter =
		D3D12_RESOURCE_STATE_RENDER_TARGET;
	if (colorReadable_) {
		dxCommon_->GetCommandList()->ResourceBarrier(1, &barrier);
		colorReadable_ = false;
	}

	if (createDepth_ && depthReadable_) {
		barrier.Transition.pResource = depthResource_.Get();
		barrier.Transition.StateBefore =
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		barrier.Transition.StateAfter =
			D3D12_RESOURCE_STATE_DEPTH_WRITE;
		dxCommon_->GetCommandList()->ResourceBarrier(1, &barrier);
		depthReadable_ = false;
	}

	const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle =
		rtvHeap_->GetCPUDescriptorHandleForHeapStart();
	D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle{};
	D3D12_CPU_DESCRIPTOR_HANDLE* dsvHandlePtr = nullptr;
	if (createDepth_) {
		dsvHandle = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
		dsvHandlePtr = &dsvHandle;
	}
	dxCommon_->GetCommandList()->OMSetRenderTargets(
		1,
		&rtvHandle,
		false,
		dsvHandlePtr
	);

	if (clearColor) {
		dxCommon_->GetCommandList()->ClearRenderTargetView(
			rtvHandle,
			clearColor_,
			0,
			nullptr
		);
	}
	if (createDepth_ && clearDepth) {
		dxCommon_->GetCommandList()->ClearDepthStencilView(
			dsvHandle,
			D3D12_CLEAR_FLAG_DEPTH,
			1.0f,
			0,
			0,
			nullptr
		);
	}

	D3D12_VIEWPORT viewport{};
	viewport.Width = static_cast<float>(width_);
	viewport.Height = static_cast<float>(height_);
	viewport.MinDepth = 0.0f;
	viewport.MaxDepth = 1.0f;
	dxCommon_->GetCommandList()->RSSetViewports(1, &viewport);

	D3D12_RECT scissorRect{};
	scissorRect.right = static_cast<LONG>(width_);
	scissorRect.bottom = static_cast<LONG>(height_);
	dxCommon_->GetCommandList()->RSSetScissorRects(1, &scissorRect);
}

void SceneRenderTarget::End() {
	if (!initialized_ || depthBorrowed_) {
		return;
	}
	EndReadOnlyDepthOverlay();

	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = colorResource_.Get();
	barrier.Transition.Subresource =
		D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore =
		D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter =
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	dxCommon_->GetCommandList()->ResourceBarrier(1, &barrier);
	colorReadable_ = true;

	if (createDepth_) {
		barrier.Transition.pResource = depthResource_.Get();
		barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
		barrier.Transition.StateAfter =
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		dxCommon_->GetCommandList()->ResourceBarrier(1, &barrier);
		depthReadable_ = true;
	}
}

D3D12_GPU_DESCRIPTOR_HANDLE SceneRenderTarget::GetSrvGpuHandle() const {
	if (!initialized_) {
		return {};
	}
	return srvManager_->GetGPUDescriptorHandle(srvIndex_);
}

D3D12_GPU_DESCRIPTOR_HANDLE
SceneRenderTarget::GetDepthSrvGpuHandle() const {
	if (!initialized_ || !createDepth_) {
		return {};
	}
	return srvManager_->GetGPUDescriptorHandle(depthSrvIndex_);
}

D3D12_GPU_DESCRIPTOR_HANDLE SceneRenderTarget::GetDepthSrvForHdrOverlay(
	const DirectXCommon& dx, const SceneRenderTarget& depthSource) const {
	if (!initialized_ || colorReadable_ || createDepth_ || format_ != RenderFormats::kSceneHdrFormat ||
		!depthSource.initialized_ || !depthSource.colorReadable_ || !depthSource.depthReadable_ || depthSource.depthBorrowed_ ||
		dxCommon_ != &dx || dxCommon_ != depthSource.dxCommon_ || srvManager_ != depthSource.srvManager_ ||
		width_ != depthSource.width_ || height_ != depthSource.height_) return {};
	// どちらも固定の単一サンプル。元深度はEnd後のSRV状態を維持し、DSVは結合しない。
	return depthSource.GetDepthSrvGpuHandle();
}

namespace {
DXGI_FORMAT ToResourceFormat(DXGI_FORMAT format) {
	if (format == RenderFormats::kDisplayFormat) {
		return RenderFormats::kDisplayResourceFormat;
	}
	return format;
}
}

void SceneRenderTarget::ReleaseOcclusionResources() {
	fadeLayer_.reset();
	occlusionObjects_.reset();
	occlusionDsvHeap_.Reset();
	occlusionBuildingDepth_.Reset();
	occlusionReadOnlyMainDsv_ = {};
	if (occlusionBuildingSrvIndex_ != SrvManager::kInvalidIndex) {
		srvManager_->Free(occlusionBuildingSrvIndex_);
		occlusionBuildingSrvIndex_ = SrvManager::kInvalidIndex;
	}
}

bool SceneRenderTarget::PrepareOcclusion() {
	if (!initialized_ || colorReadable_ || depthReadable_ || !depthResource_ ||
		format_ != RenderFormats::kSceneHdrFormat ||
		depthResource_->GetDesc().SampleDesc.Count != 1 || colorResource_->GetDesc().SampleDesc.Count != 1) return false;
	if (occlusionObjects_) return true;

	Desc objectsDesc{};
	objectsDesc.width = width_;
	objectsDesc.height = height_;
	objectsDesc.format = DXGI_FORMAT_R8_UNORM;
	for (auto& channel : objectsDesc.clearColor) channel = 0.0f;
	std::unique_ptr<SceneRenderTarget> objects(new (std::nothrow) SceneRenderTarget);
	if (!objects || !objects->Initialize(dxCommon_, srvManager_, objectsDesc)) return false;

	auto* device = dxCommon_->GetDevice();
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	heapDesc.NumDescriptors = 2;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;
	if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&views)))) return false;
	Microsoft::WRL::ComPtr<ID3D12Resource> buildingDepth;
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_CLEAR_VALUE clear{};
	clear.Format = RenderFormats::kDepthDsvFormat;
	clear.DepthStencil.Depth = 1.0f;
	const auto depthDesc = depthResource_->GetDesc();
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depthDesc,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear, IID_PPV_ARGS(&buildingDepth)))) return false;

	uint32_t buildingSrvIndex = SrvManager::kInvalidIndex;
	if (!srvManager_->TryAllocate(buildingSrvIndex)) return false;
	if (!srvManager_->CreateSRVforTexture2D(buildingSrvIndex, buildingDepth.Get(), RenderFormats::kDepthSrvFormat, 1)) {
		srvManager_->Free(buildingSrvIndex);
		return false;
	}
	const auto buildingDsv = views->GetCPUDescriptorHandleForHeapStart();
	auto mainReadOnlyDsv = buildingDsv;
	mainReadOnlyDsv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
	dsv.Format = RenderFormats::kDepthDsvFormat;
	dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	device->CreateDepthStencilView(buildingDepth.Get(), &dsv, buildingDsv);
	dsv.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
	device->CreateDepthStencilView(depthResource_.Get(), &dsv, mainReadOnlyDsv);

	occlusionBuildingSrvIndex_ = buildingSrvIndex;
	occlusionReadOnlyMainDsv_ = mainReadOnlyDsv;
	occlusionDsvHeap_ = std::move(views);
	occlusionBuildingDepth_ = std::move(buildingDepth);
	occlusionObjects_ = std::move(objects);
	return true;
}

bool SceneRenderTarget::PrepareFadeLayer() {
	if (!initialized_ || colorReadable_ || depthReadable_ || !colorResource_ || !depthResource_ ||
		format_ != RenderFormats::kSceneHdrFormat ||
		depthResource_->GetDesc().SampleDesc.Count != 1 || colorResource_->GetDesc().SampleDesc.Count != 1) return false;
	if (fadeLayer_) return true;

	Desc desc{};
	desc.width = width_;
	desc.height = height_;
	desc.format = format_;
	for (auto& channel : desc.clearColor) channel = 0.0f;
	std::unique_ptr<SceneRenderTarget> layer(new (std::nothrow) SceneRenderTarget);
	if (!layer || !layer->Initialize(dxCommon_, srvManager_, desc)) return false;
	fadeLayer_ = std::move(layer);
	return true;
}

void SceneRenderTarget::BeginFadeLayer() {
	fadeLayer_->Begin();
}

void SceneRenderTarget::BeginFadeLayerComposite(D3D12_GPU_DESCRIPTOR_HANDLE (&inputs)[4]) {
	fadeLayer_->End();
	auto* list = dxCommon_->GetCommandList();
	const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(depthResource_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
		D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	list->ResourceBarrier(1, &barrier);
	const auto rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
	list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	inputs[0] = fadeLayer_->GetSrvGpuHandle();
	inputs[1] = fadeLayer_->GetDepthSrvGpuHandle();
	inputs[2] = inputs[1]; // このPSは建物補助深度(t5)を参照しない。
	inputs[3] = GetDepthSrvGpuHandle();
}

void SceneRenderTarget::ClearOcclusionStencil() {
	dxCommon_->GetCommandList()->ClearDepthStencilView(dsvHeap_->GetCPUDescriptorHandleForHeapStart(),
		D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
}

void SceneRenderTarget::BeginOcclusionObjects() {
	occlusionObjects_->Begin();
}

void SceneRenderTarget::BeginOcclusionBuildings() {
	occlusionObjects_->End();
	auto* list = dxCommon_->GetCommandList();
	const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(occlusionBuildingDepth_.Get(),
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(1, &barrier);
	const auto dsv = occlusionDsvHeap_->GetCPUDescriptorHandleForHeapStart();
	list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
	list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
}

void SceneRenderTarget::BeginOcclusionComposite(D3D12_GPU_DESCRIPTOR_HANDLE (&inputs)[4], bool useStencil) {
	auto* list = dxCommon_->GetCommandList();
	const auto depthRead = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	const D3D12_RESOURCE_BARRIER barriers[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(occlusionBuildingDepth_.Get(),
			D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(depthResource_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depthRead)
	};
	list->ResourceBarrier(_countof(barriers), barriers);
	const auto rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
	list->OMSetRenderTargets(1, &rtv, FALSE, useStencil ? &occlusionReadOnlyMainDsv_ : nullptr);
	inputs[0] = occlusionObjects_->GetSrvGpuHandle();
	inputs[1] = occlusionObjects_->GetDepthSrvGpuHandle();
	inputs[2] = srvManager_->GetGPUDescriptorHandle(occlusionBuildingSrvIndex_);
	inputs[3] = GetDepthSrvGpuHandle();
}

void SceneRenderTarget::EndOcclusionComposite() {
	const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(depthResource_.Get(),
		D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	dxCommon_->GetCommandList()->ResourceBarrier(1, &barrier);
	// 同じ主HDRをクリアせず再結合してviewportとscissorも復元する。
	Begin(false, false);
}

bool SceneRenderTarget::TryBeginReadOnlyDepthOverlay(SceneRenderTarget& depthSource) {
	if (!initialized_ || colorReadable_ || createDepth_ || format_ != RenderFormats::kDisplayFormat ||
		readOnlyDepthSource_ || !depthSource.initialized_ || !depthSource.colorReadable_ || !depthSource.depthReadable_ ||
		depthSource.depthBorrowed_ || depthSource.format_ != RenderFormats::kSceneHdrFormat ||
		dxCommon_ != depthSource.dxCommon_ || width_ != depthSource.width_ || height_ != depthSource.height_) return false;

	auto* list = dxCommon_->GetCommandList();
	const auto rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
	auto dsv = depthSource.dsvHeap_->GetCPUDescriptorHandleForHeapStart();
	dsv.ptr += dxCommon_->GetDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	// 直前のCopy等が深度SRVを使う契約を残し、深度とStencilの両方を読取専用で結合する。
	const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(depthSource.depthResource_.Get(),
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_DEPTH_READ);
	list->ResourceBarrier(1, &barrier);
	list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
	readOnlyDepthSource_ = &depthSource;
	depthSource.depthBorrowed_ = true;
	return true;
}

void SceneRenderTarget::EndReadOnlyDepthOverlay() {
	if (!readOnlyDepthSource_) return;
	auto* list = dxCommon_->GetCommandList();
	const auto rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
	// HUDは表示色のみ。同じRTVを維持して借用DSVを外してからSRV単独状態へ戻す。
	list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(readOnlyDepthSource_->depthResource_.Get(),
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_DEPTH_READ,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	list->ResourceBarrier(1, &barrier);
	readOnlyDepthSource_->depthBorrowed_ = false;
	readOnlyDepthSource_ = nullptr;
}

bool SceneRenderTarget::CreateResources() {
	D3D12_HEAP_PROPERTIES heapProperties{};
	heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC colorDesc{};
	colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	colorDesc.Width = width_;
	colorDesc.Height = height_;
	colorDesc.DepthOrArraySize = 1;
	colorDesc.MipLevels = 1;
	colorDesc.Format = ToResourceFormat(format_);
	colorDesc.SampleDesc.Count = 1;
	colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	D3D12_CLEAR_VALUE colorClearValue{};
	colorClearValue.Format = format_;
	for (uint32_t index = 0; index < 4; ++index) {
		colorClearValue.Color[index] = clearColor_[index];
	}

	HRESULT result = dxCommon_->GetDevice()->CreateCommittedResource(
		&heapProperties,
		D3D12_HEAP_FLAG_NONE,
		&colorDesc,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		&colorClearValue,
		IID_PPV_ARGS(&colorResource_)
	);
	if (FAILED(result) || !colorResource_ || !rtvHeap_) {
		return false;
	}

	D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
	rtvDesc.Format = format_;
	rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	dxCommon_->GetDevice()->CreateRenderTargetView(
		colorResource_.Get(),
		&rtvDesc,
		rtvHeap_->GetCPUDescriptorHandleForHeapStart()
	);

	if (!createDepth_) {
		return srvManager_->CreateSRVforTexture2D(
			srvIndex_,
			colorResource_.Get(),
			format_,
			1
		);
	}

	D3D12_RESOURCE_DESC depthDesc{};
	depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	depthDesc.Width = width_;
	depthDesc.Height = height_;
	depthDesc.DepthOrArraySize = 1;
	depthDesc.MipLevels = 1;
	depthDesc.Format = RenderFormats::kDepthResourceFormat;
	depthDesc.SampleDesc.Count = 1;
	depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

	D3D12_CLEAR_VALUE depthClearValue{};
	depthClearValue.Format = RenderFormats::kDepthDsvFormat;
	depthClearValue.DepthStencil.Depth = 1.0f;

	result = dxCommon_->GetDevice()->CreateCommittedResource(
		&heapProperties,
		D3D12_HEAP_FLAG_NONE,
		&depthDesc,
		D3D12_RESOURCE_STATE_DEPTH_WRITE,
		&depthClearValue,
		IID_PPV_ARGS(&depthResource_)
	);
	if (FAILED(result) || !depthResource_ || !dsvHeap_) {
		return false;
	}

	D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
	dsvDesc.Format = RenderFormats::kDepthDsvFormat;
	dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	dxCommon_->GetDevice()->CreateDepthStencilView(
		depthResource_.Get(),
		&dsvDesc,
		dsvHeap_->GetCPUDescriptorHandleForHeapStart()
	);

	// Resizeでも同じheapに新しい深度を指す二種類のDSVを書き直す。
	auto readOnlyDsv = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
	readOnlyDsv.ptr += dxCommon_->GetDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	dsvDesc.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
	dxCommon_->GetDevice()->CreateDepthStencilView(depthResource_.Get(), &dsvDesc, readOnlyDsv);

	const bool colorSrvCreated = srvManager_->CreateSRVforTexture2D(
		srvIndex_,
		colorResource_.Get(),
		format_,
		1
	);
	const bool depthSrvCreated = srvManager_->CreateSRVforTexture2D(
		depthSrvIndex_,
		depthResource_.Get(),
		RenderFormats::kDepthSrvFormat,
		1
	);
	return colorSrvCreated && depthSrvCreated;
}
