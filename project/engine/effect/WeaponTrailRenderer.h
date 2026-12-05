// 役割: ゲーム・試写共通の、世界座標の武器帯を主HDRへ描画する。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <d3d12.h>
#include <wrl.h>
#include "../math/Matrix4x4.h"
#include "../math/Vector4.h"
#include "../particle/ParticleEffectResource.h"

class DirectXCommon;
using WeaponTrailBlend = WeaponTrailBlendMode;

struct WeaponTrailSample {
	Vector3 baseWorld{}, tipWorld{};
	float timeSeconds = 0;
	float distance = 0; // 採取側の累積距離。古い点の削除後もテクスチャの位相を保つ。
};

struct WeaponTrailStrip {
	std::span<const WeaponTrailSample> samples{};
	Vector4 color{1, 1, 1, 1};
	float lifetimeSeconds = 0.16f;
	WeaponTrailBlend blend = WeaponTrailBlend::Alpha;
	uint32_t textureSrvIndex = UINT32_MAX;
};

class WeaponTrailRenderer {
public:
	WeaponTrailRenderer() = default;
	WeaponTrailRenderer(const WeaponTrailRenderer&) = delete;
	WeaponTrailRenderer& operator=(const WeaponTrailRenderer&) = delete;
	// GPU所有スレッドで使用前に一度準備する。失敗時はdiagnosticを返し、再試行できる。
	bool Initialize(DirectXCommon& dx, std::string& diagnostic);
	// HDR/DSV・viewport・scissor結合後。時刻は採取と同じ秒、距離は世界単位。
	// 通番は同じDIRECTキューの提出単位（初回1）。完了済み通番までしか再利用しない。
	// 呼出元はrendererと提出した2D SRV/実体を最後のGPU完了まで保持する。
	void Draw(const Matrix4x4& viewProjection, std::span<const WeaponTrailStrip> strips,
		float nowSeconds, uint64_t recordingSerial, uint64_t completedSerial);

private:
	struct Slot {
		Microsoft::WRL::ComPtr<ID3D12Resource> upload;
		std::byte* mapped = nullptr;
		uint64_t serial = 0;
	};
	DirectXCommon* dx_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> alpha_, add_;
	std::array<Slot, 3> slots_{};
};
