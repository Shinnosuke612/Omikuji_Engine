// 役割: ワールド発光ボリュームを選別し、HDRへの深度参照付き積分を提出する。
#include "RaymarchVolumeRenderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include <d3dx12.h>

#include "../3d/Camera.h"
#include "../base/DirectXCommon.h"
#include "../base/RenderFormats.h"
#include "../base/SceneRenderTarget.h"
#include "../math/Vector4.h"
#include "../math/Math.h"
#include "../utility/Logger.h"

namespace {
constexpr size_t kMaxDrawVolumes = 24;
// 1080p全面の32ステップを基準にし、大きなターゲットは最低品質の全面一枚まで広げる。
constexpr uint64_t kBasePixelStepBudget = 64ull * 1024 * 1024;
constexpr uint64_t kMaxPixelStepBudget = 128ull * 1024 * 1024;
constexpr uint32_t kMaxSteps = 32, kMinSteps = 8;

// HLSLと同じ16バイト行。Root constantsに置くため、DrawごとのUpload領域を持たない。
struct DrawConstants {
	Matrix4x4 inverseViewProjection;
	Matrix4x4 worldToLocal;
	Vector3 color;
	float intensity;
	Vector3 flow;
	float elapsedSeconds;
	float radius, halfLength, density, edgeThickness;
	float noiseAmount, noiseFrequency;
	uint32_t width, height;
	uint32_t steps, seed;
	uint32_t padding[2];
};
static_assert(sizeof(DrawConstants) == 52 * sizeof(uint32_t));
constexpr uint32_t kConstantCount = static_cast<uint32_t>(sizeof(DrawConstants) / sizeof(uint32_t));

struct Candidate {
	const RaymarchVolumeDrawItem* item = nullptr;
	Matrix4x4 worldToLocal{};
	D3D12_RECT rect{};
	uint64_t pixels = 0;
	double distanceSquared = 0.0;
	bool cameraInside = false;
};

bool IsFinite(const Vector3& v) {
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool IsFinite(const Vector4& v) {
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}

Vector4 Transform(const Vector3& v, const Matrix4x4& m) {
	return {
		v.x * m.m[0][0] + v.y * m.m[1][0] + v.z * m.m[2][0] + m.m[3][0],
		v.x * m.m[0][1] + v.y * m.m[1][1] + v.z * m.m[2][1] + m.m[3][1],
		v.x * m.m[0][2] + v.y * m.m[1][2] + v.z * m.m[2][2] + m.m[3][2],
		v.x * m.m[0][3] + v.y * m.m[1][3] + v.z * m.m[2][3] + m.m[3][3]
	};
}

bool TryInverse(const Matrix4x4& m, Matrix4x4& inverse) {
	// 小さな非一様スケールでも、絶対行列式の閾値で一律に捨てない。
	double rows[4][8]{};
	for (size_t y = 0; y < 4; ++y) {
		for (size_t x = 0; x < 4; ++x) {
			if (!std::isfinite(m.m[y][x])) return false;
			rows[y][x] = m.m[y][x];
		}
		rows[y][y + 4] = 1.0;
	}
	for (size_t column = 0; column < 4; ++column) {
		size_t pivot = column;
		for (size_t y = column + 1; y < 4; ++y) {
			if (std::abs(rows[y][column]) > std::abs(rows[pivot][column])) pivot = y;
		}
		const double divisor = rows[pivot][column];
		if (divisor == 0.0 || !std::isfinite(divisor)) return false;
		if (pivot != column) std::swap(rows[pivot], rows[column]);
		for (double& value : rows[column]) value /= divisor;
		for (size_t y = 0; y < 4; ++y) {
			if (y == column) continue;
			const double factor = rows[y][column];
			for (size_t x = 0; x < 8; ++x) rows[y][x] -= factor * rows[column][x];
		}
	}
	for (size_t y = 0; y < 4; ++y) for (size_t x = 0; x < 4; ++x) {
		inverse.m[y][x] = static_cast<float>(rows[y][x + 4]);
		if (!std::isfinite(inverse.m[y][x])) return false;
	}
	// floatとしてGPUへ渡した後にも、逆変換として使える精度が残ることを確認する。
	for (size_t y = 0; y < 4; ++y) for (size_t x = 0; x < 4; ++x) {
		double result = 0.0;
		for (size_t i = 0; i < 4; ++i) result += static_cast<double>(m.m[y][i]) * inverse.m[i][x];
		if (std::abs(result - (x == y ? 1.0 : 0.0)) > 0.005) return false;
	}
	return true;
}

bool IsValidVolume(const RaymarchVolumeDrawItem& item) {
	const auto& m = item.localToWorld.m;
	return item.id && m[0][3] == 0.0f && m[1][3] == 0.0f && m[2][3] == 0.0f && m[3][3] == 1.0f &&
		(item.shape == RaymarchVolumeShape::Sphere ||
			(item.shape == RaymarchVolumeShape::Capsule && std::isfinite(item.halfLength) && item.halfLength >= 0.0f)) &&
		std::isfinite(item.radius) && item.radius > 0.0f &&
		std::isfinite(item.edgeThickness) && item.edgeThickness > 0.0f && item.edgeThickness <= item.radius &&
		IsFinite(item.color) && item.color.x >= 0.0f && item.color.y >= 0.0f && item.color.z >= 0.0f &&
		(item.color.x > 0.0f || item.color.y > 0.0f || item.color.z > 0.0f) &&
		std::isfinite(item.intensity) && item.intensity > 0.0f && std::isfinite(item.density) && item.density > 0.0f &&
		std::isfinite(item.noiseAmount) && item.noiseAmount >= 0.0f && item.noiseAmount <= 1.0f &&
		std::isfinite(item.noiseFrequency) && item.noiseFrequency > 0.0f &&
		IsFinite(item.flow) && std::isfinite(item.elapsedSeconds) && item.elapsedSeconds >= 0.0f;
}

bool TryProjectBounds(const Matrix4x4& localToClip, const Vector3& extent,
	uint32_t width, uint32_t height, bool cameraInside, D3D12_RECT& out) {
	uint32_t outside = 0x3f;
	bool crossesNear = false;
	float minX = 1.0f, minY = 1.0f, maxX = -1.0f, maxY = -1.0f;
	for (uint32_t i = 0; i < 8; ++i) {
		const auto clip = Transform({(i & 1) ? extent.x : -extent.x, (i & 2) ? extent.y : -extent.y,
			(i & 4) ? extent.z : -extent.z}, localToClip);
		if (!IsFinite(clip)) return false;
		outside &= (clip.x < -clip.w ? 1u : 0u) | (clip.x > clip.w ? 2u : 0u) |
			(clip.y < -clip.w ? 4u : 0u) | (clip.y > clip.w ? 8u : 0u) |
			(clip.z < 0.0f ? 16u : 0u) | (clip.z > clip.w ? 32u : 0u);
		if (clip.w <= 0.0f || clip.z <= 0.0f) {
			crossesNear = true;
			continue;
		}
		const float x = std::clamp(clip.x / clip.w, -1.0f, 1.0f);
		// NDCから下向きの画面Yへ反転する。
		const float y = std::clamp(-clip.y / clip.w, -1.0f, 1.0f);
		minX = (std::min)(minX, x);
		maxX = (std::max)(maxX, x);
		minY = (std::min)(minY, y);
		maxY = (std::max)(maxY, y);
	}
	if (outside) return false;
	if (cameraInside || crossesNear) {
		out = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
		return true;
	}
	const auto toPixel = [](float ndc, uint32_t extent) { return (ndc * 0.5f + 0.5f) * static_cast<float>(extent); };
	out = {
		static_cast<LONG>(std::floor(toPixel(minX, width))),
		static_cast<LONG>(std::floor(toPixel(minY, height))),
		static_cast<LONG>(std::ceil(toPixel(maxX, width))),
		static_cast<LONG>(std::ceil(toPixel(maxY, height)))
	};
	return out.left < out.right && out.top < out.bottom;
}

bool TryMakeCandidate(const RaymarchVolumeDrawItem& item, const Camera& camera,
	uint32_t width, uint32_t height, Candidate& out) {
	if (!IsValidVolume(item) || !TryInverse(item.localToWorld, out.worldToLocal)) return false;
	const float halfLength = item.shape == RaymarchVolumeShape::Capsule ? item.halfLength : 0.0f;
	const float verticalExtent = item.radius + halfLength;
	if (!std::isfinite(verticalExtent) || verticalExtent > 1000.0f) return false;
	const auto eye = Transform(camera.GetTranslate(), out.worldToLocal);
	if (!IsFinite(eye)) return false;
	const double x = eye.x, z = eye.z, y = (std::max)(0.0, std::abs(static_cast<double>(eye.y)) - halfLength);
	out.cameraInside = x * x + y * y + z * z <= static_cast<double>(item.radius) * item.radius;
	if (!TryProjectBounds(Multiply(item.localToWorld, camera.GetViewProjectionMatrix()),
		{item.radius, verticalExtent, item.radius}, width, height, out.cameraInside, out.rect)) return false;
	const auto& t = item.localToWorld.m[3];
	const double dx = static_cast<double>(t[0]) - camera.GetTranslate().x;
	const double dy = static_cast<double>(t[1]) - camera.GetTranslate().y;
	const double dz = static_cast<double>(t[2]) - camera.GetTranslate().z;
	out.distanceSquared = dx * dx + dy * dy + dz * dz;
	out.pixels = static_cast<uint64_t>(out.rect.right - out.rect.left) * (out.rect.bottom - out.rect.top);
	out.item = &item;
	return true;
}

bool HigherPriority(const Candidate& a, const Candidate& b) {
	if (a.cameraInside != b.cameraInside) return a.cameraInside;
	if (a.distanceSquared != b.distanceSquared) return a.distanceSquared < b.distanceSquared;
	return a.item->id < b.item->id;
}

constexpr size_t kTrailPointLimit = 12;
constexpr size_t kTrailTriangleLimit = 2 * (kTrailPointLimit - 1);
constexpr uint32_t kTrailDrawCapacity = 4; // 同じ試写Rendererを攻撃と素材で使う場合も別領域。
constexpr uint64_t kTrailEvaluationBudget = 16ull * 1024 * 1024;

struct TrailTriangle {
	Vector4 a, b, c; // Wは帯と共通の年齢減衰。
};
struct TrailConstants {
	Matrix4x4 inverseViewProjection;
	Vector4 color;
	Vector4 minimum; // W: halfThickness
	Vector4 maximum; // W: edgeSoftness
	uint32_t width, height, steps, triangleCount;
	float intensity, padding[3];
	std::array<TrailTriangle, kTrailTriangleLimit> triangles;
};
static_assert(sizeof(TrailConstants) == 144 + kTrailTriangleLimit * 48);
constexpr size_t kTrailUploadStride = (sizeof(TrailConstants) + 255) & ~size_t{255};

struct TrailCandidate {
	TrailConstants data{};
	D3D12_RECT rect{};
	uint64_t pixels = 0;
	float newest = 0.0f;
};

bool MakeTrailCandidate(const RaymarchTrailVolumeItem& item, float now, const Camera& camera,
	uint32_t width, uint32_t height, TrailCandidate& out) {
	const auto& overlay = item.overlay;
	if (!std::isfinite(now) || !IsFinite(item.color) || item.color.w <= 0.0f ||
		!std::isfinite(item.lifetimeSeconds) || item.lifetimeSeconds <= 0.0f ||
		!std::isfinite(overlay.halfThickness) || overlay.halfThickness <= 0.0f ||
		!std::isfinite(overlay.edgeSoftness) || overlay.edgeSoftness < 0.0f || overlay.edgeSoftness > overlay.halfThickness ||
		!std::isfinite(overlay.emissionIntensity) || overlay.emissionIntensity <= 0.0f) return false;
	auto samples = item.samples;
	const float oldest = now - item.lifetimeSeconds;
	while (samples.size() >= 2 && samples[1].timeSeconds <= oldest) samples = samples.subspan(1);
	while (!samples.empty() && samples.back().timeSeconds > now) samples = samples.first(samples.size() - 1);
	if (samples.size() < 2 || samples.back().timeSeconds <= oldest) return false;
	for (size_t i = 0; i < samples.size(); ++i) {
		const auto& s = samples[i];
		if (!IsFinite(s.baseWorld) || !IsFinite(s.tipWorld) || !std::isfinite(s.timeSeconds) ||
			(i && s.timeSeconds <= samples[i-1].timeSeconds)) return false;
	}

	// 帯と同じ寿命境界まで補間してから、簡略化の対象にする。
	auto firstPoint = samples.front();
	if (firstPoint.timeSeconds < oldest) {
		const auto& next = samples[1];
		const float fraction = (oldest - firstPoint.timeSeconds) / (next.timeSeconds - firstPoint.timeSeconds);
		firstPoint.baseWorld = Math::Lerp(firstPoint.baseWorld, next.baseWorld, fraction);
		firstPoint.tipWorld = Math::Lerp(firstPoint.tipWorld, next.tipWorld, fraction);
		firstPoint.timeSeconds = oldest;
	}
	const auto pointAt = [&](size_t index) -> const WeaponTrailSample& { return index == 0 ? firstPoint : samples[index]; };

	// 始終点を保持し、時刻に沿う直線近似との差が最も大きな点を順に戻す。
	std::array<size_t, kTrailPointLimit> indices{};
	indices[1] = samples.size() - 1;
	size_t selected = 2;
	while (selected < indices.size() && selected < samples.size()) {
		float bestError = -1.0f;
		size_t insertAt = 0, chosen = 0;
		for (size_t i = 1; i < selected; ++i) {
			const auto& first = pointAt(indices[i - 1]);
			const auto& last = pointAt(indices[i]);
			for (size_t j = indices[i-1] + 1; j < indices[i]; ++j) {
				const auto& point = samples[j];
				const float t = (point.timeSeconds - first.timeSeconds) / (last.timeSeconds - first.timeSeconds);
				const auto baseError = Math::Subtract(point.baseWorld, Math::Lerp(first.baseWorld, last.baseWorld, t));
				const auto tipError = Math::Subtract(point.tipWorld, Math::Lerp(first.tipWorld, last.tipWorld, t));
				const float error = Math::Dot(baseError, baseError) + Math::Dot(tipError, tipError);
				if (error > bestError) { bestError = error; insertAt = i; chosen = j; }
			}
		}
		if (bestError < 0.0f) break;
		std::move_backward(indices.begin() + insertAt, indices.begin() + selected, indices.begin() + selected + 1);
		indices[insertAt] = chosen;
		++selected;
	}
	auto& data = out.data;
	const auto lower = [](float a, float b) { return (std::min)(a, b); };
	const auto higher = [](float a, float b) { return (std::max)(a, b); };
	const auto add = [&](Vector4 a, Vector4 b, Vector4 c) {
		const Vector3 ab{b.x - a.x, b.y - a.y, b.z - a.z};
		const Vector3 ac{c.x - a.x, c.y - a.y, c.z - a.z};
		const auto normal = Math::Cross(ab, ac);
		if (!(Math::Dot(normal, normal) > 1.0e-12f)) return;
		if (!data.triangleCount) {
			data.minimum = data.maximum = a;
		}
		for (Vector4 v : {a, b, c}) {
			data.minimum.x = lower(data.minimum.x, v.x);
			data.minimum.y = lower(data.minimum.y, v.y);
			data.minimum.z = lower(data.minimum.z, v.z);
			data.maximum.x = higher(data.maximum.x, v.x);
			data.maximum.y = higher(data.maximum.y, v.y);
			data.maximum.z = higher(data.maximum.z, v.z);
		}
		data.triangles[data.triangleCount++] = {a,b,c};
	};
	const auto vertex = [&](const WeaponTrailSample& sample, Vector3 point) {
		return Vector4{point.x, point.y, point.z, std::clamp(1.0f - (now - sample.timeSeconds) / item.lifetimeSeconds, 0.0f, 1.0f)};
	};
	for (size_t i = 1; i < selected; ++i) {
		const auto& p = pointAt(indices[i - 1]);
		const auto& n = pointAt(indices[i]);
		add(vertex(p,p.baseWorld), vertex(p,p.tipWorld), vertex(n,n.baseWorld));
		add(vertex(n,n.baseWorld), vertex(p,p.tipWorld), vertex(n,n.tipWorld));
	}
	if (!data.triangleCount) return false;
	const float t = overlay.halfThickness;
	data.minimum = {data.minimum.x-t,data.minimum.y-t,data.minimum.z-t,t};
	data.maximum = {data.maximum.x+t,data.maximum.y+t,data.maximum.z+t,overlay.edgeSoftness};
	const Vector3 center{(data.minimum.x+data.maximum.x)*0.5f,(data.minimum.y+data.maximum.y)*0.5f,(data.minimum.z+data.maximum.z)*0.5f};
	const Vector3 extent{data.maximum.x-center.x,data.maximum.y-center.y,data.maximum.z-center.z};
	if (!IsFinite(center) || !IsFinite(extent) ||
		!TryProjectBounds(Multiply(MakeTranslateMatrix(center),camera.GetViewProjectionMatrix()), extent, width, height, false, out.rect)) return false;
	data.color = item.color;
	data.intensity = overlay.emissionIntensity;
	out.pixels = static_cast<uint64_t>(out.rect.right-out.rect.left) * (out.rect.bottom-out.rect.top);
	out.newest = samples.back().timeSeconds;
	return true;
}

} // namespace

bool RaymarchVolumeRenderer::Initialize(DirectXCommon& dx) {
	if (pipeline_) return dx_ == &dx;
	auto* device = dx.GetDevice();
	if (!device) return false;

	const CD3DX12_DESCRIPTOR_RANGE depthRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
	CD3DX12_ROOT_PARAMETER params[2];
	params[0].InitAsConstants(kConstantCount, 0, 0, D3D12_SHADER_VISIBILITY_PIXEL);
	params[1].InitAsDescriptorTable(1, &depthRange, D3D12_SHADER_VISIBILITY_PIXEL);
	const CD3DX12_ROOT_SIGNATURE_DESC rootDesc(_countof(params), params);
	Microsoft::WRL::ComPtr<ID3DBlob> rootBlob, rootError;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &rootError)) ||
		FAILED(device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
		Logger::Log("[RaymarchVolume] Root signature creation failed.\n");
		return false;
	}

	Microsoft::WRL::ComPtr<IDxcBlob> vs, ps;
	std::string diagnostic;
	if (!dx.TryCompileShader(L"resources/shaders/Fullscreen.VS.hlsl", L"vs_6_0", vs, diagnostic) ||
		!dx.TryCompileShader(L"resources/shaders/RaymarchVolume.PS.hlsl", L"ps_6_0", ps, diagnostic)) {
		Logger::Log("[RaymarchVolume] " + diagnostic);
		return false;
	}

	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root.Get();
	desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	desc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	auto& blend = desc.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = D3D12_BLEND_ONE;
	blend.DestBlend = D3D12_BLEND_ONE;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
	desc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	desc.DepthStencilState.DepthEnable = FALSE;
	desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.StencilEnable = FALSE;
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = RenderFormats::kSceneHdrFormat;
	desc.SampleDesc.Count = 1;
	desc.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;

	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)))) {
		Logger::Log("[RaymarchVolume] HDR pipeline creation failed.\n");
		return false;
	}
	dx_ = &dx;
	root_ = std::move(root);
	pipeline_ = std::move(pipeline);
	InitializeTrailPipeline(desc);
	return true;
}

void RaymarchVolumeRenderer::InitializeTrailPipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC desc) {
	auto* device = dx_->GetDevice();
	const CD3DX12_DESCRIPTOR_RANGE depthRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
	CD3DX12_ROOT_PARAMETER params[2];
	params[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_PIXEL);
	params[1].InitAsDescriptorTable(1, &depthRange, D3D12_SHADER_VISIBILITY_PIXEL);
	const CD3DX12_ROOT_SIGNATURE_DESC rootDesc(_countof(params), params);
	Microsoft::WRL::ComPtr<ID3DBlob> blob, error;
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
		FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&trailRoot_)))) return;
	Microsoft::WRL::ComPtr<IDxcBlob> ps;
	std::string diagnostic;
	if (!dx_->TryCompileShader(L"resources/shaders/RaymarchTrailVolume.PS.hlsl", L"ps_6_0", ps, diagnostic)) {
		Logger::Log("[RaymarchTrailVolume] " + diagnostic);
		return;
	}
	desc.pRootSignature = trailRoot_.Get();
	desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&trailPipeline_)))) {
		Logger::Log("[RaymarchTrailVolume] HDR pipeline creation failed.\n");
	}
}

uint32_t RaymarchVolumeRenderer::DrawTrails(const Camera& camera, const Matrix4x4& inverseViewProjection,
	uint32_t width, uint32_t height, D3D12_GPU_DESCRIPTOR_HANDLE depth, const RaymarchTrailVolumeView& trails,
	uint64_t remaining, uint64_t recordingSerial, uint64_t completedSerial) {
	if (!trailPipeline_ || recordingSerial <= completedSerial) return 0;
	// 同じ提出内では定数を追記し、別の提出はGPU完了後にだけ上書きする。
	auto& upload = trailUploads_[recordingSerial % trailUploads_.size()];
	if (upload.serial != recordingSerial) {
		if (upload.serial > completedSerial) return 0;
		upload.serial = recordingSerial;
		upload.written = 0;
	}

	std::array<TrailCandidate, 2> selected{};
	size_t count = 0;
	for (size_t i = 0; i < (std::min)(trails.count, trails.items.size()); ++i) {
		TrailCandidate candidate;
		if (!MakeTrailCandidate(trails.items[i], trails.nowSeconds, camera, width, height, candidate)) continue;
		if (count < selected.size()) selected[count++] = candidate;
		else if (candidate.newest >= selected.back().newest) selected.back() = candidate;
		else continue;
		if (count == selected.size() && selected[1].newest > selected[0].newest) {
			std::swap(selected[0], selected[1]);
		}
	}
	auto* list = dx_->GetCommandList();
	uint64_t evaluations = kTrailEvaluationBudget;
	uint32_t draws = 0;
	for (size_t i = 0; i < count && upload.written < kTrailDrawCapacity; ++i) {
		auto& candidate = selected[i];
		auto& data = candidate.data;
		const uint64_t perStep = candidate.pixels * data.triangleCount;
		const uint32_t steps = perStep <= evaluations / 16 && candidate.pixels <= remaining / 16 ? 16 : 8;
		if (perStep > evaluations / steps || candidate.pixels > remaining / steps) continue;
		if (!upload.resource) {
			const D3D12_RANGE noRead{0, 0};
			void* mapped = nullptr;
			if (!dx_->TryCreateBufferResource(kTrailDrawCapacity * kTrailUploadStride, upload.resource) ||
				FAILED(upload.resource->Map(0, &noRead, &mapped))) {
				upload.resource.Reset();
				return draws;
			}
			upload.mapped = static_cast<std::byte*>(mapped);
		}
		data.inverseViewProjection = inverseViewProjection;
		data.width = width;
		data.height = height;
		data.steps = steps;
		const size_t offset = kTrailUploadStride * upload.written++;
		std::memcpy(upload.mapped + offset, &data, sizeof(data));
		if (!draws) {
			const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
			list->RSSetViewports(1, &viewport);
			list->SetGraphicsRootSignature(trailRoot_.Get());
			list->SetPipelineState(trailPipeline_.Get());
			list->SetGraphicsRootDescriptorTable(1, depth);
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		}
		list->RSSetScissorRects(1, &candidate.rect);
		list->SetGraphicsRootConstantBufferView(0, upload.resource->GetGPUVirtualAddress() + offset);
		list->DrawInstanced(3, 1, 0, 0);
		evaluations -= perStep * steps;
		remaining -= candidate.pixels * steps;
		++draws;
	}
	return draws;
}

uint32_t RaymarchVolumeRenderer::Draw(const Camera& camera, const SceneRenderTarget& colorTarget,
	const SceneRenderTarget& depthSource, std::span<const RaymarchVolumeDrawItem> items,
	const RaymarchTrailVolumeView* trails, uint64_t recordingSerial, uint64_t completedSerial) {
	if (!pipeline_ || (items.empty() && (!trails || !trails->count))) return 0;
	const auto depth = colorTarget.GetDepthSrvForHdrOverlay(*dx_, depthSource);
	Matrix4x4 inverseViewProjection{};
	if (!depth.ptr || !IsFinite(camera.GetTranslate()) ||
		!TryInverse(camera.GetViewProjectionMatrix(), inverseViewProjection)) return 0;

	const uint32_t width = colorTarget.GetWidth(), height = colorTarget.GetHeight();
	std::array<Candidate, kMaxDrawVolumes> candidates{};
	size_t selected = 0;
	for (const auto& item : items) {
		Candidate candidate;
		if (!TryMakeCandidate(item, camera, width, height, candidate)) continue;
		if (selected < candidates.size()) {
			candidates[selected++] = candidate;
		} else {
			if (!HigherPriority(candidate, candidates.back())) continue;
			candidates.back() = candidate;
		}
		std::sort(candidates.begin(), candidates.begin() + selected, HigherPriority);
	}

	uint64_t pixels = 0;
	for (size_t i = 0; i < selected; ++i) pixels += candidates[i].pixels;
	const uint64_t viewportMinimum = static_cast<uint64_t>(width) * height * kMinSteps;
	const uint64_t budget = std::clamp(viewportMinimum, kBasePixelStepBudget, kMaxPixelStepBudget);
	uint32_t steps = kMaxSteps;
	while (steps > kMinSteps && pixels > budget / steps) steps /= 2;

	auto* list = dx_->GetCommandList();
	const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
	const D3D12_RECT fullRect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
	uint32_t draws = 0;
	uint64_t remaining = budget;
	for (size_t i = 0; i < selected; ++i) {
		const auto& candidate = candidates[i];
		if (candidate.pixels > remaining / steps) continue;
		if (!draws) {
			list->RSSetViewports(1, &viewport);
			list->SetGraphicsRootSignature(root_.Get());
			list->SetPipelineState(pipeline_.Get());
			list->SetGraphicsRootDescriptorTable(1, depth);
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		}
		const auto& item = *candidate.item;
		const DrawConstants constants{inverseViewProjection, candidate.worldToLocal, item.color, item.intensity,
			item.flow, item.elapsedSeconds, item.radius, item.shape == RaymarchVolumeShape::Capsule ? item.halfLength : 0.0f,
			item.density, item.edgeThickness, item.noiseAmount, item.noiseFrequency, width, height,
			steps, static_cast<uint32_t>(item.id ^ (item.id >> 32)), {}};
		list->RSSetScissorRects(1, &candidate.rect);
		list->SetGraphicsRoot32BitConstants(0, kConstantCount, &constants, 0);
		list->DrawInstanced(3, 1, 0, 0);
		remaining -= candidate.pixels * steps;
		++draws;
	}
	if (trails && trails->count) draws += DrawTrails(camera, inverseViewProjection, width, height, depth,
		*trails, remaining, recordingSerial, completedSerial);
	if (draws) list->RSSetScissorRects(1, &fullRect);
	return draws;
}
