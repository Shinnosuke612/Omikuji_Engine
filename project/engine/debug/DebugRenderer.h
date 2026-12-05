// 役割: 線、球、OBBなどの実行時デバッグ形状を収集して描画する。
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <d3d12.h>
#include <wrl.h>

#include "../math/Matrix4x4.h"
#include "../math/Vector3.h"
#include "../math/Vector4.h"

class Camera;
class DirectXCommon;

class DebugRenderer {
public:
	struct WorldLabel {
		Vector3 position{};
		Vector4 color{ 1.0f, 1.0f, 1.0f, 1.0f };
		std::string text;
	};

	static DebugRenderer* GetInstance();
	// プレビュー用の線分・転送領域を専有し、描画パイプラインだけを共有する。
	// 呼出側は最後のGPU提出が完了するまで返されたインスタンスを保持する。
	std::unique_ptr<DebugRenderer> CreatePreviewRenderer(uint32_t maxVertexCount) const;
	~DebugRenderer() = default;

	void Initialize(
		DirectXCommon* dxCommon,
		uint32_t maxVertexCount = 131072
	);
	void Finalize();
	void Clear();
	// RenderTargetごとの3D形状分離に使用し、Scene View用Labelは保持する。
	void ClearGeometry();

	void AddLine(
		const Vector3& start,
		const Vector3& end,
		const Vector4& color
	);
	// モデル等のDepth Bufferで遮蔽されるEditor補助線を追加する。
	// 既存AddLineの常時前面表示とは別Queue／Pipelineで描画する。
	void AddDepthTestedLine(
		const Vector3& start,
		const Vector3& end,
		const Vector4& color
	);
	void AddSphere(
		const Vector3& center,
		float radius,
		const Vector4& color,
		uint32_t segments = 12
	);
	void AddOBB(
		const Vector3& center,
		const std::array<Vector3, 3>& axis,
		const Vector3& halfSize,
		const Vector4& color
	);
	void AddSolidSphere(
		const Vector3& center,
		float radius,
		const Vector4& color,
		uint32_t segments = 12
	);
	void AddSolidOBB(
		const Vector3& center,
		const std::array<Vector3, 3>& axis,
		const Vector3& halfSize,
		const Vector4& color
	);
	void AddAxis(const Matrix4x4& worldMatrix, float length);
	void AddWorldLabel(
		const Vector3& position,
		const std::string& text,
		const Vector4& color = { 1.0f, 1.0f, 1.0f, 1.0f }
	);
	const std::vector<WorldLabel>& GetWorldLabels() const {
		return worldLabels_;
	}

	void Draw(const Camera* camera);

private:
	// SceneとPrefab Previewが同一Command List内で描画しても、後のUploadが
	// 先に記録したDrawのVertex／Camera内容を上書きしない数を確保する。
	static constexpr uint32_t kDrawSlotCount = 2;
	static constexpr uint32_t kCameraSlotSize = 256;

	struct Vertex {
		Vector3 position;
		Vector4 color;
	};

	struct CameraData {
		Matrix4x4 viewProjection;
	};

	DebugRenderer() = default;
	DebugRenderer(const DebugRenderer&) = delete;
	DebugRenderer& operator=(const DebugRenderer&) = delete;

	void CreateRootSignature();
	void CreateGraphicsPipeline();
	void CreateResources();
	void AddTriangle(
		const Vector3& a,
		const Vector3& b,
		const Vector3& c,
		const Vector4& color
	);

	DirectXCommon* dxCommon_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipelineState_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> depthTestedPipelineState_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> solidPipelineState_;
	Microsoft::WRL::ComPtr<ID3D12Resource> vertexResource_;
	Microsoft::WRL::ComPtr<ID3D12Resource> depthTestedVertexResource_;
	Microsoft::WRL::ComPtr<ID3D12Resource> solidVertexResource_;
	Microsoft::WRL::ComPtr<ID3D12Resource> cameraResource_;
	Vertex* mappedVertices_ = nullptr;
	Vertex* mappedDepthTestedVertices_ = nullptr;
	Vertex* mappedSolidVertices_ = nullptr;
	uint8_t* mappedCameraData_ = nullptr;
	D3D12_VERTEX_BUFFER_VIEW vertexBufferView_{};
	D3D12_VERTEX_BUFFER_VIEW depthTestedVertexBufferView_{};
	D3D12_VERTEX_BUFFER_VIEW solidVertexBufferView_{};
	std::vector<Vertex> vertices_;
	std::vector<Vertex> depthTestedVertices_;
	std::vector<Vertex> solidVertices_;
	std::vector<WorldLabel> worldLabels_;
	uint32_t maxVertexCount_ = 0;
	uint32_t drawSlotIndex_ = 0;
	bool isInitialized_ = false;
};
