// 役割: スプライトの頂点更新と描画コマンド設定を実装する。
#include "Sprite.h"
#include <algorithm>
#include <exception>
#include <cstring>
#include <utility>
#include "SpriteCommon.h"
#include "../base/DirectXCommon.h"
#include "TextureManager.h"
namespace {
template<class T>
bool CreateMappedSpriteBuffer(DirectXCommon& dx, size_t bytes,
	Microsoft::WRL::ComPtr<ID3D12Resource>& resource, T*& data) {
	Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
	void* mapped = nullptr;
	// 描画時のスナップショットが、Mapした頂点と定数をCPUから読み取る。
	const D3D12_RANGE readRange{0, bytes};
	if (!dx.TryCreateBufferResource(bytes, candidate) || !candidate ||
		FAILED(candidate->Map(0, &readRange, &mapped)) || !mapped) {
		return false;
	}
	resource = std::move(candidate);
	data = static_cast<T*>(mapped);
	return true;
}

bool HasSpriteTexture(TextureManager& textures, const std::string& key) {
	if (!textures.HasTexture(key) || !textures.GetSrvHandleGPU(key).ptr) return false;
	const auto& metadata = textures.GetMetaData(key);
	return metadata.width != 0 && metadata.height != 0;
}
}

bool Sprite::Initialize(SpriteCommon* spriteCommon, std::string textureFilePath) {
	auto* dx = spriteCommon ? spriteCommon->GetDxCommon() : nullptr;
	if (spriteCommon_ || !dx || !dx->GetDevice() ||
		!HasSpriteTexture(*TextureManager::GetInstance(), textureFilePath)) {
		return false;
	}

	Microsoft::WRL::ComPtr<ID3D12Resource> vertices, material, matrices, indices;
	VertexData* mappedVertices = nullptr;
	Material* mappedMaterial = nullptr;
	TransformationMatrix* mappedMatrices = nullptr;
	uint32_t* mappedIndices = nullptr;
	if (!CreateMappedSpriteBuffer(*dx, sizeof(VertexData) * 6, vertices, mappedVertices) ||
		!CreateMappedSpriteBuffer(*dx, sizeof(Material), material, mappedMaterial) ||
		!CreateMappedSpriteBuffer(*dx, sizeof(TransformationMatrix), matrices, mappedMatrices) ||
		!CreateMappedSpriteBuffer(*dx, sizeof(uint32_t) * 6, indices, mappedIndices)) {
		return false;
	}

	std::fill_n(mappedVertices, 6, VertexData{});
	*mappedMaterial = {};
	mappedMaterial->color = {1,1,1,1};
	mappedMaterial->uvTransform = MakeIdentity4x4();
	*mappedMatrices = {MakeIdentity4x4(), MakeIdentity4x4()};
	const uint32_t initialIndices[] = {0,1,2,1,4,2};
	std::memcpy(mappedIndices, initialIndices, sizeof(initialIndices));
	indices->Unmap(0, nullptr);

	textureFilePath_ = std::move(textureFilePath);
	transform = {{1,1,1},{0,0,0},{0,0,0}};
	vertexBufferView = {vertices->GetGPUVirtualAddress(), sizeof(VertexData) * 6, sizeof(VertexData)};
	indexBufferView = {indices->GetGPUVirtualAddress(), sizeof(initialIndices), DXGI_FORMAT_R32_UINT};
	bufferResources_[0] = std::move(vertices);
	bufferResources_[1] = std::move(indices);
	bufferResources_[2] = std::move(material);
	bufferResources_[3] = std::move(matrices);
	vertexData = mappedVertices;
	materialData = mappedMaterial;
	transformationMatrixData = mappedMatrices;
	AdjustTextureSize();
	spriteCommon_ = spriteCommon;
	return true;
}

bool Sprite::BeginPreparedInitialize(SpriteCommon& common, const std::string& key, std::string& diagnostic) {
	auto& textures = *TextureManager::GetInstance();
	if (spriteCommon_ || !common.GetDxCommon() || !HasSpriteTexture(textures, key)) {
		diagnostic = "Sprite requires an unused instance, a device and a published texture key.";
		return false;
	}
	try {
		textureFilePath_ = key;
	} catch (const std::exception&) {
		diagnostic = "Failed to retain the prepared Sprite texture key.";
		return false;
	}
	spriteCommon_ = &common;
	transform = {{1,1,1},{0,0,0},{0,0,0}};
	preparedStage_ = 1;
	diagnostic.clear();
	return true;
}

RuntimePrepareStep Sprite::StepPreparedInitialize(SceneRuntimePrepareBudget& remaining, std::string& diagnostic) {
	using Step = RuntimePrepareStep;
	diagnostic.clear();
	if (preparedStage_ == 5) return Step::Ready;
	if (preparedStage_ <= 0) {
		diagnostic = "Sprite preparation was not started or failed.";
		return Step::Failed;
	}
	if (!remaining.maxCopyBytes) return Step::Pending;
	// 確保後にcopy枠が尽きても、所有bufferとMapを次回へ持ち越す。
	const auto prepare = [&](auto& resource, auto*& data, size_t bytes) {
		if (!resource) {
			if (!remaining.maxResourceCreates) return false;
			--remaining.maxResourceCreates;
			if (!CreateMappedSpriteBuffer(*spriteCommon_->GetDxCommon(), bytes, resource, data)) {
				preparedStage_ = -1;
				diagnostic = "Sprite upload buffer creation or mapping failed.";
				return false;
			}
		}
		if (remaining.maxCopyBytes < bytes) return false;
		remaining.maxCopyBytes -= bytes;
		return true;
	};
	const auto pendingOrFailed = [&] { return preparedStage_ < 0 ? Step::Failed : Step::Pending; };
	switch (preparedStage_) {
	case 1: {
		if (!prepare(bufferResources_[0], vertexData, sizeof(VertexData) * 6)) return pendingOrFailed();
		vertexBufferView = {bufferResources_[0]->GetGPUVirtualAddress(), sizeof(VertexData) * 6, sizeof(VertexData)};
		std::fill_n(vertexData, 6, VertexData{});
		break;
	}
	case 2: {
		if (!prepare(bufferResources_[1], indexData, sizeof(uint32_t) * 6)) return pendingOrFailed();
		indexBufferView = {bufferResources_[1]->GetGPUVirtualAddress(), sizeof(uint32_t) * 6, DXGI_FORMAT_R32_UINT};
		const uint32_t indices[] = {0,1,2,1,4,2};
		std::memcpy(indexData, indices, sizeof(indices));
		bufferResources_[1]->Unmap(0, nullptr);
		indexData = nullptr;
		break;
	}
	case 3: {
		if (!prepare(bufferResources_[2], materialData, sizeof(Material))) return pendingOrFailed();
		*materialData = {};
		materialData->color = {1,1,1,1};
		materialData->uvTransform = MakeIdentity4x4();
		break;
	}
	case 4: {
		if (!prepare(bufferResources_[3], transformationMatrixData, sizeof(TransformationMatrix))) return pendingOrFailed();
		*transformationMatrixData = {MakeIdentity4x4(), MakeIdentity4x4()};
		AdjustTextureSize();
		break;
	}
	default: return Step::Failed;
	}
	++preparedStage_;
	return preparedStage_ == 5 ? Step::Ready : Step::Pending;
}

void Sprite::Update(){

	float left = 0.0f - anchorPoint.x;
	float right = 1.0f - anchorPoint.x;
	float top = 0.0f - anchorPoint.y;
	float bottom = 1.0f - anchorPoint.y;

	//左右反転
	if(isFlipX_){
		left = -left;
		right = -right;
	}
	//上下反転
	if(isFlipY_){
		top = -top;
		bottom = -bottom;
	}

	const DirectX::TexMetadata& metadata =
		TextureManager::GetInstance()->GetMetaData(textureFilePath_);
	float tex_left = textureLeftTop_.x / metadata.width;
	float tex_right = (textureLeftTop_.x + textureSize_.x) / metadata.width;
	float tex_top = textureLeftTop_.y / metadata.height;
	float tex_bottom = (textureLeftTop_.y + textureSize_.y) / metadata.height;

	// 左下
	vertexData[0].position = { left, bottom, 0.0f, 1.0f };
	vertexData[0].texcoord = { tex_left,tex_bottom };
	vertexData[0].normal = { 0.0f,0.0f,-1.0f };
	// 上
	vertexData[1] = {left,  top, 0.0f, 1.0f };
	vertexData[1].texcoord = { tex_left,tex_top };
	vertexData[1].normal = { 0.0f,0.0f,-1.0f };
	// 右下
	vertexData[2] = { right, bottom, 0.0f, 1.0f };
	vertexData[2].texcoord = { tex_right,tex_bottom };
	vertexData[2].normal = { 0.0f,0.0f,-1.0f };

	//二枚目
	// 左下
	vertexData[3].position = { right, top, 0.0f, 1.0f };
	vertexData[3].texcoord = { tex_left,tex_top };
	vertexData[3].normal = { 0.0f,0.0f,-1.0f };
	// 上
	vertexData[4] = { right,  top, 0.0f, 1.0f };
	vertexData[4].texcoord = { tex_right,tex_top };
	vertexData[4].normal = { 0.0f,0.0f,-1.0f };
	// 右下
	vertexData[5] = { right, bottom, 0.0f, 1.0f };
	vertexData[5].texcoord = { tex_right,tex_bottom };
	vertexData[5].normal = { 0.0f,0.0f,-1.0f };

	vertexData[0].normal = { 0.0f,0.0f,-1.0f };

	transform.translate = { position.x,position.y,0.0f };
	transform.rotate = { 0.0f,0.0f,rotation };
	transform.scale = { size.x,size.y,1.0f };

	Matrix4x4 worldMatrixSprite = MakeAffineMatrix(transform.scale, transform.rotate, transform.translate);
	Matrix4x4 viewMatrixSprite = MakeIdentity4x4();
	Matrix4x4 projectionMatrixSprite = MakeOrthographicMatrix(0.0f, 0.0f, float(WinApp::kClientWidth), float(WinApp::kClientHeight), 0.0f, 100.0f);
	Matrix4x4 worldViewProjectionMatrixSprite = Multiply(worldMatrixSprite, Multiply(viewMatrixSprite, projectionMatrixSprite));

	transformationMatrixData->WVP = worldViewProjectionMatrixSprite;
	transformationMatrixData->World = MakeIdentity4x4();
}

void Sprite::UpdateUI(const Matrix4x4& unitQuadToClip, const Vector4& color) {
	SetPosition({ 0.0f, 0.0f });
	SetSize({ 1.0f, 1.0f });
	SetRotation(0.0f);
	SetAnchorPoint({ 0.0f, 0.0f });
	SetColor(color);
	const bool flipX = isFlipX_;
	const bool flipY = isFlipY_;
	isFlipX_ = false;
	isFlipY_ = false;
	Update();
	isFlipX_ = flipX;
	isFlipY_ = flipY;
	// 旧経路の幾何反転は維持し、新UIだけUVを矩形内で反転する。
	const auto& metadata = TextureManager::GetInstance()->GetMetaData(textureFilePath_);
	const float horizontalSum = (2.0f * textureLeftTop_.x + textureSize_.x) / static_cast<float>(metadata.width);
	const float verticalSum = (2.0f * textureLeftTop_.y + textureSize_.y) / static_cast<float>(metadata.height);
	for (size_t index = 0; index < 6; ++index) {
		if (flipX) vertexData[index].texcoord.x = horizontalSum - vertexData[index].texcoord.x;
		if (flipY) vertexData[index].texcoord.y = verticalSum - vertexData[index].texcoord.y;
	}
	transformationMatrixData->WVP = unitQuadToClip;
}

bool Sprite::Draw(bool editorView) {
	auto* dx = spriteCommon_ ? spriteCommon_->GetDxCommon() : nullptr;
	if (!dx || !dx->GetCommandList() || !bufferResources_[1] || !vertexData || !materialData ||
		!transformationMatrixData || (preparedStage_ != 0 && preparedStage_ != 5)) return false;
	const auto texture = TextureManager::GetInstance()->GetSrvHandleGPU(textureFilePath_);
	if (!texture.ptr) return false;
	auto& pool = viewDrawPools_[editorView ? 1 : 0];
	const uint64_t epoch = dx->GetSpriteDrawEpoch();
	if (pool.epoch != epoch) {
		pool.epoch = epoch;
		pool.used = 0;
	}
	if (pool.used == pool.buffers.size()) {
		ViewDrawBuffers candidate;
		if (!dx->TryCreateBufferResource(sizeof(VertexData) * 6, candidate.vertices) ||
			!dx->TryCreateBufferResource(sizeof(Material), candidate.material) ||
			!dx->TryCreateBufferResource(sizeof(TransformationMatrix), candidate.transform)) return false;
		try {
			pool.buffers.push_back(std::move(candidate));
		} catch (const std::exception&) {
			return false;
		}
	}
	const auto& buffers = pool.buffers[pool.used];
	auto snapshot = [](ID3D12Resource* resource, const void* data, size_t bytes) {
		void* mapped = nullptr;
		const D3D12_RANGE readRange{0, 0};
		if (FAILED(resource->Map(0, &readRange, &mapped))) return false;
		if (!mapped) {
			const D3D12_RANGE noWrite{0, 0};
			resource->Unmap(0, &noWrite);
			return false;
		}
		std::memcpy(mapped, data, bytes);
		resource->Unmap(0, nullptr);
		return true;
	};
	if (!snapshot(buffers.vertices.Get(), vertexData, sizeof(VertexData) * 6) ||
		!snapshot(buffers.material.Get(), materialData, sizeof(Material)) ||
		!snapshot(buffers.transform.Get(), transformationMatrixData, sizeof(TransformationMatrix)) ||
		!dx->TryRetainSpriteDraw(bufferResources_[1].Get(), buffers.vertices.Get(),
			buffers.material.Get(), buffers.transform.Get())) return false;
	++pool.used;

	auto viewVertices = vertexBufferView;
	viewVertices.BufferLocation = buffers.vertices->GetGPUVirtualAddress();
	auto* list = dx->GetCommandList();
	list->IASetVertexBuffers(0, 1, &viewVertices);
	list->IASetIndexBuffer(&indexBufferView);
	list->SetGraphicsRootConstantBufferView(1, buffers.transform->GetGPUVirtualAddress());
	list->SetGraphicsRootConstantBufferView(0, buffers.material->GetGPUVirtualAddress());
	list->SetGraphicsRootDescriptorTable(2, texture);
	list->DrawIndexedInstanced(6, 1, 0, 0, 0);
	return true;
}

void Sprite::AdjustTextureSize(){
	const DirectX::TexMetadata& metadata = TextureManager::GetInstance()->GetMetaData(textureFilePath_);

	textureSize_.x = static_cast<float>(metadata.width);
	textureSize_.y = static_cast<float>(metadata.height);
	//画像サイズをテクスチャサイズに合わせる
	size = textureSize_;
}
