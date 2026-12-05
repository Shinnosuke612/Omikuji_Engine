// 役割: 武器ごとの点対を独立した三角形帯にし、提出完了済みのUpload領域から描画する。
#include "WeaponTrailRenderer.h"

#include <algorithm>
#include <cmath>
#include <utility>
#include <d3dcompiler.h>
#include "../3d/SrvManager.h"
#include "../base/RenderFormats.h"
#include "../math/Math.h"

namespace {
using Microsoft::WRL::ComPtr;
constexpr size_t kStrips = 8;
constexpr size_t kPairs = 96;
struct Vertex { Vector3 world; float u, v, fade; };
constexpr size_t kVertexBytes = 2 * kPairs * kStrips * sizeof(Vertex);
constexpr size_t kIndexBytes = 6 * (kPairs - 1) * kStrips * sizeof(uint16_t);

bool Finite(Vector3 p) {
	return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

bool MakeRoot(ID3D12Device& device, ComPtr<ID3D12RootSignature>& root) {
	D3D12_DESCRIPTOR_RANGE srv{};
	srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srv.NumDescriptors = 1;
	D3D12_ROOT_PARAMETER params[3]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[0].Constants = {0, 0, 16};
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[1].Constants = {1, 0, 4};
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[2].DescriptorTable = {1, &srv};
	params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_STATIC_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC desc{};
	desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	desc.NumParameters = 3;
	desc.pParameters = params;
	desc.NumStaticSamplers = 1;
	desc.pStaticSamplers = &sampler;
	ComPtr<ID3DBlob> bytes, error;
	if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, &error))) return false;
	return SUCCEEDED(device.CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(), IID_PPV_ARGS(&root)));
}

bool MakePipelines(DirectXCommon& dx, ID3D12RootSignature* root, ComPtr<ID3D12PipelineState>& alpha,
	ComPtr<ID3D12PipelineState>& add, std::string& diagnostic) {
	ComPtr<IDxcBlob> vs, ps;
	if (!dx.TryCompileShader(L"resources/shaders/WeaponTrail.VS.hlsl", L"vs_6_0", vs, diagnostic) ||
		!dx.TryCompileShader(L"resources/shaders/WeaponTrail.PS.hlsl", L"ps_6_0", ps, diagnostic)) return false;
	const D3D12_INPUT_ELEMENT_DESC input[] = {
		{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, world), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, u), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, offsetof(Vertex, fade), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
	p.pRootSignature = root;
	p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	p.InputLayout = {input, _countof(input)};
	p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	p.RasterizerState.DepthClipEnable = TRUE;
	p.DepthStencilState.DepthEnable = TRUE;
	p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
	p.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
	p.SampleDesc.Count = 1;
	p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	p.NumRenderTargets = 1;
	p.RTVFormats[0] = RenderFormats::kSceneHdrFormat;
	p.DSVFormat = RenderFormats::kDepthDsvFormat;
	auto& blend = p.BlendState.RenderTarget[0];
	// 主HDRのalphaは保持し、色にだけ素材のalphaを適用する。
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
	blend.BlendEnable = TRUE;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
	blend.DestBlendAlpha = D3D12_BLEND_ONE;
	blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
	if (FAILED(dx.GetDevice()->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&alpha)))) return false;
	blend.DestBlend = D3D12_BLEND_ONE;
	return SUCCEEDED(dx.GetDevice()->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&add)));
}

// GPU uploadメモリは読み戻さない。片端だけが静止する場合も有効な側の三角形を残す。
void EmitTriangle(uint16_t*& out, uint16_t a, uint16_t b, uint16_t c, Vector3 p, Vector3 q, Vector3 r) {
	const Vector3 cross = Math::Cross(Math::Subtract(q, p), Math::Subtract(r, p));
	const float areaSquared = Math::Dot(cross, cross);
	if (!std::isfinite(areaSquared) || areaSquared <= 1e-16f) return;
	*out++ = a;
	*out++ = b;
	*out++ = c;
}

void BuildStrip(const WeaponTrailStrip& strip, float now, Vertex* vertices, uint16_t*& out) {
	auto points = strip.samples.last((std::min)(strip.samples.size(), kPairs));
	// 不正な入力の前後をつなぎ直すと別区間を横切るため、その帯ごと省く。
	for (size_t i = 0; i < points.size(); ++i) {
		const auto& s = points[i];
		if (!Finite(s.baseWorld) || !Finite(s.tipWorld) || !std::isfinite(s.timeSeconds) ||
			!std::isfinite(s.distance) || s.timeSeconds > now ||
			(i && (s.timeSeconds <= points[i-1].timeSeconds || s.distance < points[i-1].distance))) return;
	}
	const float oldest = now - strip.lifetimeSeconds;
	WeaponTrailSample previous{};
	for (size_t i = 0; i < points.size(); ++i) {
		auto s = points[i];
		if (s.timeSeconds <= oldest) {
			if (i+1 == points.size() || points[i+1].timeSeconds <= oldest) continue;
			// 寿命境界を跨ぐ線分の開始点を補間し、古い領域へ三角形を伸ばさない。
			const auto& next = points[i+1];
			const float t = (oldest - s.timeSeconds) / (next.timeSeconds - s.timeSeconds);
			auto lerp = [t](Vector3 a, Vector3 b) -> Vector3 {
				return {std::lerp(a.x,b.x,t), std::lerp(a.y,b.y,t), std::lerp(a.z,b.z,t)};
			};
			s.baseWorld = lerp(s.baseWorld, next.baseWorld);
			s.tipWorld = lerp(s.tipWorld, next.tipWorld);
			s.distance = std::lerp(s.distance, next.distance, t);
			s.timeSeconds = oldest;
		}
		const auto base = static_cast<uint16_t>(2*i);
		const auto tip = static_cast<uint16_t>(base+1);
		const float fade = std::clamp(1.0f - (now - s.timeSeconds) / strip.lifetimeSeconds, 0.0f, 1.0f);
		vertices[base] = {s.baseWorld, s.distance, 0, fade};
		vertices[tip] = {s.tipWorld, s.distance, 1, fade};
		if (i && points[i].timeSeconds > oldest) {
			EmitTriangle(out, base-2, base-1, base, previous.baseWorld, previous.tipWorld, s.baseWorld);
			EmitTriangle(out, base, base-1, tip, s.baseWorld, previous.tipWorld, s.tipWorld);
		}
		previous = s;
	}
}
}

bool WeaponTrailRenderer::Initialize(DirectXCommon& dx, std::string& diagnostic) {
	diagnostic.clear();
	if (dx_ || !dx.GetDevice()) {
		diagnostic = "Weapon trail initialization requires an unused renderer and a device.";
		return false;
	}
	// 失敗時は未使用状態を保ち、準備済みの別フレームが参照する資源を置換しない。
	ComPtr<ID3D12RootSignature> root;
	ComPtr<ID3D12PipelineState> alpha, add;
	std::array<Slot, 3> slots{};
	if (!MakeRoot(*dx.GetDevice(), root) || !MakePipelines(dx, root.Get(), alpha, add, diagnostic)) {
		if (diagnostic.empty()) diagnostic = "Failed to prepare the weapon trail graphics pipeline.";
		return false;
	}
	const D3D12_RANGE noRead{0, 0};
	for (auto& slot : slots) {
		void* mapped = nullptr;
		if (!dx.TryCreateBufferResource(kVertexBytes + kIndexBytes, slot.upload) ||
			FAILED(slot.upload->Map(0, &noRead, &mapped))) {
			diagnostic = "Failed to allocate or map a weapon trail upload buffer.";
			return false;
		}
		slot.mapped = static_cast<std::byte*>(mapped);
	}
	root_ = std::move(root);
	alpha_ = std::move(alpha);
	add_ = std::move(add);
	slots_ = std::move(slots);
	dx_ = &dx;
	return true;
}

void WeaponTrailRenderer::Draw(const Matrix4x4& viewProjection, std::span<const WeaponTrailStrip> strips,
	float nowSeconds, uint64_t recordingSerial, uint64_t completedSerial) {
	if (!dx_ || strips.empty() || recordingSerial <= completedSerial || !std::isfinite(nowSeconds)) return;
	auto slot = std::find_if(slots_.begin(), slots_.end(),
		[completedSerial](const Slot& candidate) { return candidate.serial <= completedSerial; });
	auto* list = dx_->GetCommandList();
	auto* srv = SrvManager::GetInstance();
	if (slot == slots_.end() || !list || !srv || !srv->GetDescriptorHeap()) return;
	auto* vertices = reinterpret_cast<Vertex*>(slot->mapped);
	auto* indices = reinterpret_cast<uint16_t*>(slot->mapped + kVertexBytes);
	auto* end = indices;
	for (size_t i = 0; i < (std::min)(strips.size(), kStrips); ++i) {
		const auto& strip = strips[i];
		const auto c = strip.color;
		if (strip.samples.size() < 2 || !std::isfinite(strip.lifetimeSeconds) || strip.lifetimeSeconds <= 0 ||
			strip.lifetimeSeconds > 0.5f || !Finite({c.x,c.y,c.z}) || !std::isfinite(c.w) || c.w <= 0 ||
			(strip.blend != WeaponTrailBlend::Alpha && strip.blend != WeaponTrailBlend::Add) ||
			!srv->IsAllocated(strip.textureSrvIndex)) continue;
		const auto first = end;
		const auto baseVertex = static_cast<INT>(i * 2 * kPairs);
		BuildStrip(strip, nowSeconds, vertices + baseVertex, end);
		if (end == first) continue;
		if (first == indices) {
			slot->serial = recordingSerial;
			const auto address = slot->upload->GetGPUVirtualAddress();
			const D3D12_VERTEX_BUFFER_VIEW vb{address, static_cast<UINT>(kVertexBytes), sizeof(Vertex)};
			const D3D12_INDEX_BUFFER_VIEW ib{address + kVertexBytes, static_cast<UINT>(kIndexBytes), DXGI_FORMAT_R16_UINT};
			srv->PreDraw();
			list->SetGraphicsRootSignature(root_.Get());
			list->SetGraphicsRoot32BitConstants(0, 16, &viewProjection, 0);
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			list->IASetVertexBuffers(0, 1, &vb);
			list->IASetIndexBuffer(&ib);
		}
		list->SetPipelineState(strip.blend == WeaponTrailBlend::Add ? add_.Get() : alpha_.Get());
		list->SetGraphicsRoot32BitConstants(1, 4, &strip.color, 0);
		list->SetGraphicsRootDescriptorTable(2, srv->GetGPUDescriptorHandle(strip.textureSrvIndex));
		list->DrawIndexedInstanced(static_cast<UINT>(end-first), 1, static_cast<UINT>(first-indices), baseVertex, 0);
	}
}
