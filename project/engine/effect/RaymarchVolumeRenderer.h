// 役割: 球・カプセル・武器帯の発光密度を、同一ビューの深度で切った区間で積分する。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include <d3d12.h>
#include <wrl.h>

#include "../math/Matrix4x4.h"
#include "../math/Vector3.h"
#include "../particle/ParticleEffectResource.h"
#include "WeaponTrailRenderer.h"

class Camera;
class DirectXCommon;
class SceneRenderTarget;

// Runtime／Previewが所有する表示値。Rendererは素材や寿命を保持しない。
struct RaymarchVolumeDrawItem {
	uint64_t id = 0;
	Matrix4x4 localToWorld = MakeIdentity4x4();
	RaymarchVolumeShape shape = RaymarchVolumeShape::Sphere;
	float radius = 0.75f;
	float halfLength = 0.60f; // ローカルY軸。球では無視。
	Vector3 color{1.0f, 1.0f, 1.0f}; // 線形HDR RGB
	float intensity = 2.0f;
	float density = 1.0f;
	float edgeThickness = 0.15f;
	float noiseAmount = 0.25f;
	float noiseFrequency = 3.0f;
	Vector3 flow{0.0f, 0.5f, 0.0f}; // ノイズのローカル単位/秒
	float elapsedSeconds = 0.0f;
};

// 同一Draw内で帯の履歴を借用する。各Itemは連続する一帯で、分断をまたがない。
struct RaymarchTrailVolumeItem {
	std::span<const WeaponTrailSample> samples;
	Vector4 color{};
	float lifetimeSeconds = 0.0f;
	WeaponTrailVolumeOverlayDesc overlay{};
};
struct RaymarchTrailVolumeView {
	std::array<RaymarchTrailVolumeItem, 8> items{};
	size_t count = 0;
	float nowSeconds = 0.0f;
};

// 一つのDIRECTデバイスに属するPSOを所有。GPU完了前に破棄しない。
class RaymarchVolumeRenderer {
public:
	[[nodiscard]] bool Initialize(DirectXCommon& dx);
	// 同寸・同カメラの元深度はEnd済み、別のHDR色ターゲットはBegin中。SRVヒープは設定済み。
	// 寿命・色コピー・Begin/Endは呼出元の責務。結果はコマンドに提出した件数。
	// 帯の履歴は呼出中だけ借用。形状定数を再利用するため、同じDIRECTキューの記録通番と完了通番を渡す。
	uint32_t Draw(const Camera& camera, const SceneRenderTarget& colorTarget, const SceneRenderTarget& depthSource,
		std::span<const RaymarchVolumeDrawItem> items, const RaymarchTrailVolumeView* trails = nullptr,
		uint64_t recordingSerial = 0, uint64_t completedSerial = 0);

private:
	DirectXCommon* dx_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
	void InitializeTrailPipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC desc);
	uint32_t DrawTrails(const Camera&, const Matrix4x4& inverseViewProjection, uint32_t width, uint32_t height,
		D3D12_GPU_DESCRIPTOR_HANDLE depth, const RaymarchTrailVolumeView&, uint64_t remaining,
		uint64_t recordingSerial, uint64_t completedSerial);
	Microsoft::WRL::ComPtr<ID3D12RootSignature> trailRoot_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> trailPipeline_;
	struct TrailUploadSlot {
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		std::byte* mapped = nullptr;
		uint64_t serial = 0;
		uint32_t written = 0;
	};
	std::array<TrailUploadSlot, 3> trailUploads_{};
};
