// 役割: Object3d共通の描画初期化とRenderState設定を実装する。
#include "Object3dCommon.h"
#include "../base/RenderFormats.h"
#include "../base/DirectXCommon.h"
#include "../utility/Logger.h"
#include "SkinCluster.h"
#include "SrvManager.h"
#include <algorithm>
#include <bit>
#include <cassert>

Object3dCommon* Object3dCommon::GetInstance() {
	static Object3dCommon instance;
	return &instance;
}

namespace {
	// 通常3Dモデル用のPS b4。影は別のルート署名を使用する。
	constexpr UINT kVisibilityRootSlot = 9;
	constexpr auto kFullCoverage = std::bit_cast<uint32_t>(1.0f);

	D3D12_CULL_MODE ToD3D12CullMode(Object3dCommon::CullMode cullMode) {
		switch (cullMode) {
		case Object3dCommon::CullMode::kBack:
			return D3D12_CULL_MODE_BACK;
		case Object3dCommon::CullMode::kFront:
			return D3D12_CULL_MODE_FRONT;
		case Object3dCommon::CullMode::kNone:
		default:
			return D3D12_CULL_MODE_NONE;
		}
	}

	uint32_t ToCullIndex(Object3dCommon::CullMode cullMode) {
		const uint32_t index = static_cast<uint32_t>(cullMode);
		const uint32_t maxIndex =
			static_cast<uint32_t>(Object3dCommon::CullMode::kCount) - 1;
		return (std::min)(index, maxIndex);
	}
}

void Object3dCommon::Initialize(DirectXCommon* dxCommon) {
	assert(dxCommon);

	if (dxCommon_ == dxCommon && graphicsPipelineStates_[ToCullIndex(CullMode::kBack)]) {
		return;
	}

	dxCommon_ = dxCommon;

	GenerateGraphicsPipeline();
	GenerateSkinningGraphicsPipeline();
	GenerateSkinningComputePipeline();
	GenerateSkyboxGraphicsPipeline();
	GenerateShadowGraphicsPipeline();
	GenerateSkinningShadowGraphicsPipeline();
}

void Object3dCommon::SetCommonRenderState() {
	SetCommonRenderState(CullMode::kBack);
}

void Object3dCommon::SetCommonRenderState(CullMode cullMode) {
	dxCommon_->GetCommandList()->SetGraphicsRootSignature(rootSignature_.Get());
	dxCommon_->GetCommandList()->SetGraphicsRoot32BitConstant(kVisibilityRootSlot, kFullCoverage, 0);
	dxCommon_->GetCommandList()->SetPipelineState(
		graphicsPipelineStates_[ToCullIndex(cullMode)].Get()
	);
	dxCommon_->GetCommandList()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

bool Object3dCommon::HasVendingGlassPipeline(CullMode cullMode) const {
	return vendingGlassPipelineStates_[ToCullIndex(cullMode)].Get() != nullptr;
}

void Object3dCommon::SetVendingGlassPipeline(CullMode cullMode) {
	dxCommon_->GetCommandList()->SetPipelineState(vendingGlassPipelineStates_[ToCullIndex(cullMode)].Get());
}

bool Object3dCommon::HasAfterimagePipeline(CullMode cullMode) const {
	return afterimagePipelineStates_[ToCullIndex(cullMode)].Get() != nullptr;
}

void Object3dCommon::SetAfterimageRenderState(CullMode cullMode, float opacity) {
	auto* list = dxCommon_->GetCommandList();
	list->SetGraphicsRootSignature(rootSignature_.Get());
	list->SetGraphicsRoot32BitConstant(kVisibilityRootSlot, std::bit_cast<uint32_t>(opacity), 0);
	list->SetPipelineState(afterimagePipelineStates_[ToCullIndex(cullMode)].Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

void Object3dCommon::SetOcclusionRenderState(CullMode cullMode, OcclusionPass pass, bool tag) {
	auto* list = dxCommon_->GetCommandList();
	list->SetGraphicsRootSignature(rootSignature_.Get());
	// タグ描画だけb4のfloatを0/1として解釈する。
	const float value = pass == OcclusionPass::ObjectDepthTag && !tag ? 0.0f : 1.0f;
	list->SetGraphicsRoot32BitConstant(kVisibilityRootSlot, std::bit_cast<uint32_t>(value), 0);
	list->SetPipelineState(occlusionPipelineStates_[static_cast<size_t>(pass)][ToCullIndex(cullMode)].Get());
	if (pass == OcclusionPass::MainColor) list->OMSetStencilRef(tag ? 1u : 0u);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

void Object3dCommon::DrawOcclusionComposite(const D3D12_GPU_DESCRIPTOR_HANDLE (&inputs)[4], OcclusionCompositePass pass) {
	auto* list = dxCommon_->GetCommandList();
	list->SetGraphicsRootSignature(occlusionCompositeRoot_.Get());
	list->SetPipelineState(pass == OcclusionCompositePass::FadeLayer ? fadeCompositePipeline_.Get() :
		pass == OcclusionCompositePass::ContinuousOutline ? continuousOutlinePipeline_.Get() : occlusionCompositePipeline_.Get());
	for (UINT i = 0; i < _countof(inputs); ++i) list->SetGraphicsRootDescriptorTable(i, inputs[i]);
	if (pass == OcclusionCompositePass::LegacyOutline) list->OMSetStencilRef(1);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
	list->OMSetStencilRef(0);
}

void Object3dCommon::SetEditorGhostRenderState(CullMode cullMode) {
#if defined(_DEBUG) || defined(DEVELOPMENT)
	dxCommon_->GetCommandList()->SetGraphicsRootSignature(rootSignature_.Get());
	dxCommon_->GetCommandList()->SetGraphicsRoot32BitConstant(kVisibilityRootSlot, kFullCoverage, 0);
	dxCommon_->GetCommandList()->SetPipelineState(editorGhostPipelineStates_[ToCullIndex(cullMode)].Get());
	dxCommon_->GetCommandList()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
#endif
}

void Object3dCommon::SetSkinningRenderState() {
	SetSkinningRenderState(CullMode::kBack);
}

void Object3dCommon::SetSkinningRenderState(CullMode cullMode) {
	dxCommon_->GetCommandList()->SetGraphicsRootSignature(rootSignature_.Get());
	dxCommon_->GetCommandList()->SetGraphicsRoot32BitConstant(kVisibilityRootSlot, kFullCoverage, 0);
	dxCommon_->GetCommandList()->SetPipelineState(
		skinningPipelineStates_[ToCullIndex(cullMode)].Get()
	);
	dxCommon_->GetCommandList()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

void Object3dCommon::SetShadowRenderState(CullMode cullMode) {
	dxCommon_->GetCommandList()->SetGraphicsRootSignature(shadowRootSignature_.Get());
	dxCommon_->GetCommandList()->SetPipelineState(
		shadowPipelineStates_[ToCullIndex(cullMode)].Get()
	);
	dxCommon_->GetCommandList()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

void Object3dCommon::SetSkinningShadowRenderState(CullMode cullMode) {
	dxCommon_->GetCommandList()->SetGraphicsRootSignature(shadowRootSignature_.Get());
	dxCommon_->GetCommandList()->SetPipelineState(
		skinningShadowPipelineStates_[ToCullIndex(cullMode)].Get()
	);
	dxCommon_->GetCommandList()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

void Object3dCommon::SetSkyboxRenderState() {
	dxCommon_->GetCommandList()->SetGraphicsRootSignature(rootSignature_.Get());
	dxCommon_->GetCommandList()->SetPipelineState(skyboxPipelineState_.Get());
	dxCommon_->GetCommandList()->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

void Object3dCommon::DispatchSkinning(SkinCluster& skinCluster) {
	if (!skinningComputeRootSignature_ || !skinningComputePipelineState_) {
		return;
	}
	SrvManager* srvManager = SrvManager::GetInstance();
	if (
		!srvManager->IsAllocated(skinCluster.GetPaletteSrvIndex()) ||
		!srvManager->IsAllocated(skinCluster.GetInputVertexSrvIndex()) ||
		!srvManager->IsAllocated(skinCluster.GetInfluenceSrvIndex()) ||
		!srvManager->IsAllocated(skinCluster.GetOutputVertexUavIndex())
	) {
		return;
	}

	auto* commandList = dxCommon_->GetCommandList();
	skinCluster.TransitionOutputResource(
		commandList,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS
	);

	commandList->SetComputeRootSignature(skinningComputeRootSignature_.Get());
	commandList->SetPipelineState(skinningComputePipelineState_.Get());

	const bool descriptorsBound =
		srvManager->SetComputeRootDescriptorTable(0, skinCluster.GetPaletteSrvIndex()) &&
		srvManager->SetComputeRootDescriptorTable(1, skinCluster.GetInputVertexSrvIndex()) &&
		srvManager->SetComputeRootDescriptorTable(2, skinCluster.GetInfluenceSrvIndex()) &&
		srvManager->SetComputeRootDescriptorTable(3, skinCluster.GetOutputVertexUavIndex());
	if (!descriptorsBound) {
		return;
	}
	commandList->SetComputeRootConstantBufferView(
		4,
		skinCluster.GetSkinningInformationResource()->GetGPUVirtualAddress()
	);

	const uint32_t threadCount = 1024;
	const uint32_t dispatchX =
		(skinCluster.GetVertexCount() + threadCount - 1) / threadCount;
	commandList->Dispatch(dispatchX, 1, 1);

	D3D12_RESOURCE_BARRIER uavBarrier{};
	uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	uavBarrier.UAV.pResource = nullptr;
	commandList->ResourceBarrier(1, &uavBarrier);

	skinCluster.TransitionOutputResource(
		commandList,
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
	);
}

void Object3dCommon::MakeRootSignature(){
	HRESULT hr;
	D3D12_DESCRIPTOR_RANGE descriptorRange[4] = {};
	descriptorRange[0].BaseShaderRegister = 0;
	descriptorRange[0].NumDescriptors = 1;
	descriptorRange[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	descriptorRange[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
	descriptorRange[1].BaseShaderRegister = 1;
	descriptorRange[1].NumDescriptors = 1;
	descriptorRange[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	descriptorRange[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
	descriptorRange[2].BaseShaderRegister = 2;
	descriptorRange[2].NumDescriptors = 1;
	descriptorRange[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	descriptorRange[2].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
	descriptorRange[3].BaseShaderRegister = 0;
	descriptorRange[3].NumDescriptors = 1;
	descriptorRange[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	descriptorRange[3].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

	// RootSignature作成
	D3D12_ROOT_SIGNATURE_DESC descriptionRootSignature{};
	descriptionRootSignature.Flags =
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;


	//RootParameter作成、複数指定できるので配列。
	D3D12_ROOT_PARAMETER rootParameters[kVisibilityRootSlot + 1] = {};
	rootParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParameters[0].Descriptor.ShaderRegister = 0;
	rootParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	rootParameters[1].Descriptor.ShaderRegister = 0;
	rootParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParameters[2].DescriptorTable.pDescriptorRanges = descriptorRange;
	rootParameters[2].DescriptorTable.NumDescriptorRanges = 1;
	rootParameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParameters[3].Descriptor.ShaderRegister = 1;
	rootParameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParameters[4].Descriptor.ShaderRegister = 2;
	rootParameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParameters[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParameters[5].DescriptorTable.pDescriptorRanges = &descriptorRange[1];
	rootParameters[5].DescriptorTable.NumDescriptorRanges = 1;
	rootParameters[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParameters[6].Descriptor.ShaderRegister = 3;
	rootParameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParameters[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	rootParameters[7].DescriptorTable.pDescriptorRanges = &descriptorRange[2];
	rootParameters[7].DescriptorTable.NumDescriptorRanges = 1;
	rootParameters[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParameters[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	rootParameters[8].DescriptorTable.pDescriptorRanges = &descriptorRange[3];
	rootParameters[8].DescriptorTable.NumDescriptorRanges = 1;
	auto& visibility = rootParameters[kVisibilityRootSlot];
	visibility.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	visibility.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	visibility.Constants.ShaderRegister = 4;
	visibility.Constants.Num32BitValues = 1;

	descriptionRootSignature.pParameters = rootParameters;
	descriptionRootSignature.NumParameters = _countof(rootParameters);
	D3D12_STATIC_SAMPLER_DESC staticSamplers[2] = {};
	staticSamplers[0] = MakeStaticSamplerS0();
	staticSamplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	staticSamplers[1].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	staticSamplers[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	staticSamplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	staticSamplers[1].ShaderRegister = 1;
	staticSamplers[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	descriptionRootSignature.pStaticSamplers = staticSamplers;
	descriptionRootSignature.NumStaticSamplers = _countof(staticSamplers);

	// シリアライズしてバイナリにする
	ID3DBlob* signatureBlob = nullptr;
	ID3DBlob* errorBlob = nullptr;
	hr = D3D12SerializeRootSignature(&descriptionRootSignature,
									 D3D_ROOT_SIGNATURE_VERSION_1, &signatureBlob, &errorBlob);
	if(FAILED(hr)){
		Logger::Log(reinterpret_cast<char*>(errorBlob->GetBufferPointer()));
		assert(false);
	}

	// バイナリを元に生成

	hr = dxCommon_->GetDevice()->CreateRootSignature(0,
													 signatureBlob->GetBufferPointer(), signatureBlob->GetBufferSize(),
													 IID_PPV_ARGS(&rootSignature_));
	assert(SUCCEEDED(hr));
}

void Object3dCommon::GenerateGraphicsPipeline(){
	MakeRootSignature();
	HRESULT hr;
	//DepthStencilStateの設定
	D3D12_DEPTH_STENCIL_DESC depthStencilDesc{};
	//Depth機能を有効化する
	depthStencilDesc.DepthEnable = true;
	//書き込みします
	depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	//比較関数はLessEqual。つまり、近ければ描画される
	depthStencilDesc.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;

	//InputLayout
	D3D12_INPUT_ELEMENT_DESC inputElementDescs[3] = {};
	inputElementDescs[0].SemanticName = "POSITION";
	inputElementDescs[0].SemanticIndex = 0;
	inputElementDescs[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	inputElementDescs[0].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[1].SemanticName = "TEXCOORD";
	inputElementDescs[1].SemanticIndex = 0;
	inputElementDescs[1].Format = DXGI_FORMAT_R32G32_FLOAT;
	inputElementDescs[1].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[2].SemanticName = "NORMAL";
	inputElementDescs[2].SemanticIndex = 0;
	inputElementDescs[2].Format = DXGI_FORMAT_R32G32B32_FLOAT;
	inputElementDescs[2].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	D3D12_INPUT_LAYOUT_DESC inputLayoutDesc = {};
	inputLayoutDesc.pInputElementDescs = inputElementDescs;
	inputLayoutDesc.NumElements = _countof(inputElementDescs);

	BlendMode currentBlendMode = BlendMode::kBlendModeNormal;

	// BlendStateの設定
	D3D12_BLEND_DESC blendDesc{};
	// すべての色要素を書き込む
	blendDesc.RenderTarget[0].RenderTargetWriteMask =
		D3D12_COLOR_WRITE_ENABLE_ALL;
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	if(currentBlendMode == BlendMode::kBlendModeNormal){
		blendDesc.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
	} else if(currentBlendMode == BlendMode::kBlendModeAdd){
		blendDesc.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
	} else if(currentBlendMode == BlendMode::kBlendModeSubtract){
		blendDesc.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D12_BLEND_OP_REV_SUBTRACT;
		blendDesc.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
	} else if(currentBlendMode == BlendMode::kBlendModeMultiply){
		blendDesc.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].DestBlend = D3D12_BLEND_SRC_COLOR;
	}

	else if(currentBlendMode == BlendMode::kBlendModeScreen){
		blendDesc.RenderTarget[0].SrcBlend = D3D12_BLEND_INV_DEST_COLOR;
		blendDesc.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
	}
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;

	// RasterizerStateの設定
	D3D12_RASTERIZER_DESC rasterizerDesc{};
	// 三角形の中を塗りつぶす
	rasterizerDesc.FillMode = D3D12_FILL_MODE_SOLID;

	rasterizerDesc.DepthClipEnable = TRUE;

	// Shaderをコンパイルする
	Microsoft::WRL::ComPtr <IDxcBlob> vertexShaderBlob = dxCommon_->CompileShader(L"resources/shaders/Object3D.VS.hlsl",
																				  L"vs_6_0");
	assert(vertexShaderBlob != nullptr);

	Microsoft::WRL::ComPtr <IDxcBlob> pixelShaderBlob = dxCommon_->CompileShader(L"resources/shaders/Object3D.PS.hlsl",
																				 L"ps_6_0");
	assert(pixelShaderBlob != nullptr);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsPipelineStateDesc{};
	graphicsPipelineStateDesc.pRootSignature = rootSignature_.Get(); // RootSignature
	graphicsPipelineStateDesc.InputLayout = inputLayoutDesc;  // InputLayout
	graphicsPipelineStateDesc.VS = { vertexShaderBlob->GetBufferPointer(),
									 vertexShaderBlob->GetBufferSize() }; // VertexShader
	graphicsPipelineStateDesc.PS = { pixelShaderBlob->GetBufferPointer(),
									 pixelShaderBlob->GetBufferSize() };  // PixelShader
	graphicsPipelineStateDesc.BlendState = blendDesc;         // BlendState

	// 書き込むRTVの情報
	graphicsPipelineStateDesc.NumRenderTargets = 1;
	graphicsPipelineStateDesc.RTVFormats[0] = RenderFormats::kSceneHdrFormat;

	// 利用するトポロジ（形状）のタイプ。三角形
	graphicsPipelineStateDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

	//どのように画面に色を打ち込むかの設定（気にしなくていい）
	graphicsPipelineStateDesc.SampleDesc.Count = 1;
	graphicsPipelineStateDesc.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;

	//DepthStencilの設定
	graphicsPipelineStateDesc.DepthStencilState = depthStencilDesc;
	graphicsPipelineStateDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;

	// 材質clip後のalpha倍率は棟の一時層と同じ。残像は専用PSOで主深度を読んで合成する。
	Microsoft::WRL::ComPtr<IDxcBlob> afterimagePixel;
	std::string afterimageDiagnostic;
	if (!dxCommon_->TryCompileShader(L"resources/shaders/Object3D.PS.hlsl", L"ps_6_0",
		afterimagePixel, afterimageDiagnostic, L"FadeBuildingLayer")) {
		Logger::Log("[WeaponSwapAfterimage] " + afterimageDiagnostic);
	}

	for (
		uint32_t cullIndex = 0;
		cullIndex < static_cast<uint32_t>(CullMode::kCount);
		++cullIndex
	) {
		rasterizerDesc.CullMode =
			ToD3D12CullMode(static_cast<CullMode>(cullIndex));
		graphicsPipelineStateDesc.RasterizerState = rasterizerDesc;
		hr = dxCommon_->GetDevice()->CreateGraphicsPipelineState(
			&graphicsPipelineStateDesc,
			IID_PPV_ARGS(&graphicsPipelineStates_[cullIndex])
		);
		assert(SUCCEEDED(hr));
		// 色・深度テストは通常PSOと同じ。ガラスは奥の面の深度とStencilを残す。
		auto glassDesc = graphicsPipelineStateDesc;
		glassDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		glassDesc.DepthStencilState.StencilEnable = FALSE;
		if (FAILED(dxCommon_->GetDevice()->CreateGraphicsPipelineState(&glassDesc,
			IID_PPV_ARGS(vendingGlassPipelineStates_[cullIndex].ReleaseAndGetAddressOf())))) {
			Logger::Log("[VendingGlass] Failed to create model pipeline. Using the original model draw order.\n");
		}
		if (afterimagePixel) {
			auto afterimageDesc = glassDesc;
			afterimageDesc.PS = { afterimagePixel->GetBufferPointer(), afterimagePixel->GetBufferSize() };
			afterimageDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
			auto& target = afterimageDesc.BlendState.RenderTarget[0];
			target.BlendEnable = TRUE;
			target.SrcBlend = D3D12_BLEND_SRC_ALPHA;
			target.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
			target.BlendOp = D3D12_BLEND_OP_ADD;
			target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
			if (FAILED(dxCommon_->GetDevice()->CreateGraphicsPipelineState(&afterimageDesc,
				IID_PPV_ARGS(afterimagePipelineStates_[cullIndex].ReleaseAndGetAddressOf())))) {
				Logger::Log("[WeaponSwapAfterimage] Failed to create the character afterimage pipeline.\n");
			}
		}
#if defined(_DEBUG) || defined(DEVELOPMENT)
		// descriptorのcopyだけを変え、通常モデル/影のDepth契約を維持する。
		auto ghostDesc = graphicsPipelineStateDesc;
		ghostDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		ghostDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
		ghostDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
		ghostDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
		ghostDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
		hr = dxCommon_->GetDevice()->CreateGraphicsPipelineState(
			&ghostDesc, IID_PPV_ARGS(&editorGhostPipelineStates_[cullIndex]));
		assert(SUCCEEDED(hr));
#endif
	}
	GenerateOcclusionPipelines(graphicsPipelineStateDesc);
}

void Object3dCommon::GenerateOcclusionPipelines(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& modelDesc) {
	occlusionReady_ = false;
	fadeReady_ = false;
	continuousOutlinePipeline_.Reset();
	Microsoft::WRL::ComPtr<IDxcBlob> tag, depth, composite, fullscreen;
	std::string diagnostic;
	const auto compile = [&](const wchar_t* entry, auto& shader) {
		return dxCommon_->TryCompileShader(L"resources/shaders/Object3D.PS.hlsl", L"ps_6_0", shader, diagnostic, entry);
	};
	if (!compile(L"OcclusionTag", tag) || !compile(L"OcclusionDepth", depth) ||
		!compile(L"OcclusionComposite", composite) ||
		!dxCommon_->TryCompileShader(L"resources/shaders/Fullscreen.VS.hlsl", L"vs_6_0", fullscreen, diagnostic)) {
		Logger::Log("[Occlusion] " + diagnostic);
		return;
	}

	const D3D12_DEPTH_STENCILOP_DESC replaceOnDepthPass{
		D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
	auto colorDesc = modelDesc;
	colorDesc.DepthStencilState.StencilEnable = TRUE;
	colorDesc.DepthStencilState.StencilReadMask = 1;
	colorDesc.DepthStencilState.StencilWriteMask = 1;
	colorDesc.DepthStencilState.FrontFace = colorDesc.DepthStencilState.BackFace = replaceOnDepthPass;

	auto tagDesc = modelDesc;
	tagDesc.PS = {tag->GetBufferPointer(), tag->GetBufferSize()};
	tagDesc.RTVFormats[0] = DXGI_FORMAT_R8_UNORM;
	tagDesc.BlendState.RenderTarget[0].BlendEnable = FALSE;
	tagDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
	auto depthDesc = tagDesc;
	depthDesc.PS = {depth->GetBufferPointer(), depth->GetBufferSize()};
	depthDesc.NumRenderTargets = 0;
	depthDesc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;

	auto* device = dxCommon_->GetDevice();
	D3D12_GRAPHICS_PIPELINE_STATE_DESC passes[] = {colorDesc, tagDesc, depthDesc};
	for (size_t pass = 0; pass < _countof(passes); ++pass) {
		for (UINT cull = 0; cull < static_cast<UINT>(CullMode::kCount); ++cull) {
			passes[pass].RasterizerState.CullMode = ToD3D12CullMode(static_cast<CullMode>(cull));
			if (FAILED(device->CreateGraphicsPipelineState(&passes[pass],
				IID_PPV_ARGS(occlusionPipelineStates_[pass][cull].ReleaseAndGetAddressOf())))) {
				Logger::Log("[Occlusion] Failed to create model pipeline.\n");
				return;
			}
		}
	}

	// 輪郭時は通常物タグ・深度と建物深度を受け取り、棟の色合成時は一時HDR色・深度を借りる。
	D3D12_DESCRIPTOR_RANGE ranges[4]{};
	D3D12_ROOT_PARAMETER parameters[4]{};
	for (UINT i = 0; i < _countof(parameters); ++i) {
		ranges[i] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3 + i, 0, 0};
		parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		parameters[i].DescriptorTable = {1, &ranges[i]};
	}
	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.NumParameters = _countof(parameters);
	rootDesc.pParameters = parameters;
	Microsoft::WRL::ComPtr<ID3DBlob> signature;
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr)) ||
		FAILED(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
			IID_PPV_ARGS(occlusionCompositeRoot_.ReleaseAndGetAddressOf())))) {
		Logger::Log("[Occlusion] Failed to create composite root signature.\n");
		return;
	}

	auto compositeDesc = modelDesc;
	compositeDesc.pRootSignature = occlusionCompositeRoot_.Get();
	compositeDesc.InputLayout = {};
	compositeDesc.VS = {fullscreen->GetBufferPointer(), fullscreen->GetBufferSize()};
	compositeDesc.PS = {composite->GetBufferPointer(), composite->GetBufferSize()};
	compositeDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	compositeDesc.BlendState.RenderTarget[0].RenderTargetWriteMask =
		D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
	auto& stencil = compositeDesc.DepthStencilState;
	stencil.DepthEnable = FALSE;
	stencil.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	stencil.StencilEnable = TRUE;
	stencil.StencilReadMask = 1;
	stencil.StencilWriteMask = 0;
	stencil.FrontFace = stencil.BackFace = {
		D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
	occlusionReady_ = SUCCEEDED(device->CreateGraphicsPipelineState(&compositeDesc,
		IID_PPV_ARGS(occlusionCompositePipeline_.ReleaseAndGetAddressOf())));
	if (!occlusionReady_) Logger::Log("[Occlusion] Failed to create composite pipeline.\n");

	// 新しい層一式の失敗時も、上で準備した既存Bayer経路を使える。
	Microsoft::WRL::ComPtr<IDxcBlob> surface, blend, outline;
	if (!compile(L"FadeBuildingLayer", surface) || !compile(L"FadeBuildingComposite", blend)) {
		Logger::Log("[BuildingFade] " + diagnostic);
		return;
	}
	auto layerDesc = modelDesc;
	layerDesc.PS = {surface->GetBufferPointer(), surface->GetBufferSize()};
	// 等深度では最初に受理されたSubMeshの色を残す。
	layerDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	layerDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	layerDesc.BlendState.RenderTarget[0].BlendEnable = FALSE;
	for (UINT cull = 0; cull < static_cast<UINT>(CullMode::kCount); ++cull) {
		layerDesc.RasterizerState.CullMode = ToD3D12CullMode(static_cast<CullMode>(cull));
		if (FAILED(device->CreateGraphicsPipelineState(&layerDesc,
			IID_PPV_ARGS(occlusionPipelineStates_[static_cast<size_t>(OcclusionPass::FadeLayer)][cull].ReleaseAndGetAddressOf())))) {
			Logger::Log("[BuildingFade] Failed to create layer pipeline.\n");
			return;
		}
	}

	// 深度はSRVで読む。連続合成はいずれもDSVを結合せず、主HDRのRGBだけ更新する。
	stencil.StencilEnable = FALSE;
	compositeDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
	auto& target = compositeDesc.BlendState.RenderTarget[0];
	target.BlendEnable = TRUE;
	target.SrcBlend = D3D12_BLEND_SRC_ALPHA;
	target.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
	target.BlendOp = D3D12_BLEND_OP_ADD;
	compositeDesc.PS = {blend->GetBufferPointer(), blend->GetBufferSize()};
	fadeReady_ = SUCCEEDED(device->CreateGraphicsPipelineState(&compositeDesc,
		IID_PPV_ARGS(fadeCompositePipeline_.ReleaseAndGetAddressOf())));
	if (!fadeReady_) {
		Logger::Log("[BuildingFade] Failed to create blend pipeline.\n");
		return;
	}
	if (compile(L"FadeBuildingOutline", outline)) {
		compositeDesc.PS = {outline->GetBufferPointer(), outline->GetBufferSize()};
		if (SUCCEEDED(device->CreateGraphicsPipelineState(&compositeDesc,
			IID_PPV_ARGS(continuousOutlinePipeline_.ReleaseAndGetAddressOf())))) return;
	}
	Logger::Log("[BuildingFade] Could not prepare continuous outline pipeline.\n");
}

void Object3dCommon::GenerateSkinningGraphicsPipeline() {
	D3D12_INPUT_ELEMENT_DESC inputElementDescs[5] = {};
	inputElementDescs[0].SemanticName = "POSITION";
	inputElementDescs[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	inputElementDescs[0].InputSlot = 0;
	inputElementDescs[0].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[1].SemanticName = "TEXCOORD";
	inputElementDescs[1].Format = DXGI_FORMAT_R32G32_FLOAT;
	inputElementDescs[1].InputSlot = 0;
	inputElementDescs[1].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[2].SemanticName = "NORMAL";
	inputElementDescs[2].Format = DXGI_FORMAT_R32G32B32_FLOAT;
	inputElementDescs[2].InputSlot = 0;
	inputElementDescs[2].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[3].SemanticName = "WEIGHT";
	inputElementDescs[3].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	inputElementDescs[3].InputSlot = 1;
	inputElementDescs[3].AlignedByteOffset = 0;
	inputElementDescs[4].SemanticName = "INDEX";
	inputElementDescs[4].Format = DXGI_FORMAT_R32G32B32A32_UINT;
	inputElementDescs[4].InputSlot = 1;
	inputElementDescs[4].AlignedByteOffset = sizeof(float) * 4;

	D3D12_INPUT_LAYOUT_DESC inputLayoutDesc{};
	inputLayoutDesc.pInputElementDescs = inputElementDescs;
	inputLayoutDesc.NumElements = _countof(inputElementDescs);

	D3D12_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].RenderTargetWriteMask =
		D3D12_COLOR_WRITE_ENABLE_ALL;
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;

	D3D12_RASTERIZER_DESC rasterizerDesc{};
	rasterizerDesc.FillMode = D3D12_FILL_MODE_SOLID;
	rasterizerDesc.DepthClipEnable = TRUE;

	D3D12_DEPTH_STENCIL_DESC depthStencilDesc{};
	depthStencilDesc.DepthEnable = TRUE;
	depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	depthStencilDesc.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;

	const auto vertexShaderBlob = dxCommon_->CompileShader(
		L"resources/shaders/SkinningObject3D.VS.hlsl",
		L"vs_6_0"
	);
	const auto pixelShaderBlob = dxCommon_->CompileShader(
		L"resources/shaders/Object3D.PS.hlsl",
		L"ps_6_0"
	);
	assert(vertexShaderBlob);
	assert(pixelShaderBlob);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = rootSignature_.Get();
	pipelineDesc.InputLayout = inputLayoutDesc;
	pipelineDesc.VS = {
		vertexShaderBlob->GetBufferPointer(),
		vertexShaderBlob->GetBufferSize()
	};
	pipelineDesc.PS = {
		pixelShaderBlob->GetBufferPointer(),
		pixelShaderBlob->GetBufferSize()
	};
	pipelineDesc.BlendState = blendDesc;
	pipelineDesc.DepthStencilState = depthStencilDesc;
	pipelineDesc.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
	pipelineDesc.PrimitiveTopologyType =
		D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pipelineDesc.NumRenderTargets = 1;
	pipelineDesc.RTVFormats[0] = RenderFormats::kSceneHdrFormat;
	pipelineDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	pipelineDesc.SampleDesc.Count = 1;

	for (
		uint32_t cullIndex = 0;
		cullIndex < static_cast<uint32_t>(CullMode::kCount);
		++cullIndex
	) {
		rasterizerDesc.CullMode =
			ToD3D12CullMode(static_cast<CullMode>(cullIndex));
		pipelineDesc.RasterizerState = rasterizerDesc;
		const HRESULT hr =
			dxCommon_->GetDevice()->CreateGraphicsPipelineState(
			&pipelineDesc,
			IID_PPV_ARGS(&skinningPipelineStates_[cullIndex])
		);
		assert(SUCCEEDED(hr));
	}
}

void Object3dCommon::GenerateSkinningComputePipeline() {
	HRESULT hr;

	D3D12_DESCRIPTOR_RANGE descriptorRanges[4] = {};
	descriptorRanges[0].BaseShaderRegister = 0;
	descriptorRanges[0].NumDescriptors = 1;
	descriptorRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	descriptorRanges[0].OffsetInDescriptorsFromTableStart =
		D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
	descriptorRanges[1].BaseShaderRegister = 1;
	descriptorRanges[1].NumDescriptors = 1;
	descriptorRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	descriptorRanges[1].OffsetInDescriptorsFromTableStart =
		D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
	descriptorRanges[2].BaseShaderRegister = 2;
	descriptorRanges[2].NumDescriptors = 1;
	descriptorRanges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	descriptorRanges[2].OffsetInDescriptorsFromTableStart =
		D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
	descriptorRanges[3].BaseShaderRegister = 0;
	descriptorRanges[3].NumDescriptors = 1;
	descriptorRanges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	descriptorRanges[3].OffsetInDescriptorsFromTableStart =
		D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

	D3D12_ROOT_PARAMETER rootParameters[5] = {};
	for (uint32_t index = 0; index < 4; ++index) {
		rootParameters[index].ParameterType =
			D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParameters[index].ShaderVisibility =
			D3D12_SHADER_VISIBILITY_ALL;
		rootParameters[index].DescriptorTable.pDescriptorRanges =
			&descriptorRanges[index];
		rootParameters[index].DescriptorTable.NumDescriptorRanges = 1;
	}
	rootParameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	rootParameters[4].Descriptor.ShaderRegister = 0;

	D3D12_ROOT_SIGNATURE_DESC rootSignatureDesc{};
	rootSignatureDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	rootSignatureDesc.pParameters = rootParameters;
	rootSignatureDesc.NumParameters = _countof(rootParameters);

	ID3DBlob* signatureBlob = nullptr;
	ID3DBlob* errorBlob = nullptr;
	hr = D3D12SerializeRootSignature(
		&rootSignatureDesc,
		D3D_ROOT_SIGNATURE_VERSION_1,
		&signatureBlob,
		&errorBlob
	);
	if (FAILED(hr)) {
		Logger::Log(reinterpret_cast<char*>(errorBlob->GetBufferPointer()));
		assert(false);
	}

	hr = dxCommon_->GetDevice()->CreateRootSignature(
		0,
		signatureBlob->GetBufferPointer(),
		signatureBlob->GetBufferSize(),
		IID_PPV_ARGS(&skinningComputeRootSignature_)
	);
	assert(SUCCEEDED(hr));

	const auto computeShaderBlob = dxCommon_->CompileShader(
		L"resources/shaders/Skinning.CS.hlsl",
		L"cs_6_0"
	);
	assert(computeShaderBlob);

	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = skinningComputeRootSignature_.Get();
	pipelineDesc.CS = {
		computeShaderBlob->GetBufferPointer(),
		computeShaderBlob->GetBufferSize()
	};
	hr = dxCommon_->GetDevice()->CreateComputePipelineState(
		&pipelineDesc,
		IID_PPV_ARGS(&skinningComputePipelineState_)
	);
	assert(SUCCEEDED(hr));
}

void Object3dCommon::MakeShadowRootSignature() {
	HRESULT hr;

	D3D12_ROOT_SIGNATURE_DESC descriptionRootSignature{};
	descriptionRootSignature.Flags =
		D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

	D3D12_DESCRIPTOR_RANGE paletteRange{};
	paletteRange.BaseShaderRegister = 0;
	paletteRange.NumDescriptors = 1;
	paletteRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	paletteRange.OffsetInDescriptorsFromTableStart =
		D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

	D3D12_ROOT_PARAMETER rootParameters[2] = {};
	rootParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	rootParameters[0].Descriptor.ShaderRegister = 0;
	rootParameters[1].ParameterType =
		D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	rootParameters[1].DescriptorTable.pDescriptorRanges = &paletteRange;
	rootParameters[1].DescriptorTable.NumDescriptorRanges = 1;

	descriptionRootSignature.pParameters = rootParameters;
	descriptionRootSignature.NumParameters = _countof(rootParameters);

	ID3DBlob* signatureBlob = nullptr;
	ID3DBlob* errorBlob = nullptr;
	hr = D3D12SerializeRootSignature(
		&descriptionRootSignature,
		D3D_ROOT_SIGNATURE_VERSION_1,
		&signatureBlob,
		&errorBlob
	);
	if (FAILED(hr)) {
		Logger::Log(reinterpret_cast<char*>(errorBlob->GetBufferPointer()));
		assert(false);
	}

	hr = dxCommon_->GetDevice()->CreateRootSignature(
		0,
		signatureBlob->GetBufferPointer(),
		signatureBlob->GetBufferSize(),
		IID_PPV_ARGS(&shadowRootSignature_)
	);
	assert(SUCCEEDED(hr));
}

void Object3dCommon::GenerateShadowGraphicsPipeline() {
	MakeShadowRootSignature();

	HRESULT hr;

	D3D12_INPUT_ELEMENT_DESC inputElementDescs[3] = {};
	inputElementDescs[0].SemanticName = "POSITION";
	inputElementDescs[0].SemanticIndex = 0;
	inputElementDescs[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	inputElementDescs[0].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[1].SemanticName = "TEXCOORD";
	inputElementDescs[1].SemanticIndex = 0;
	inputElementDescs[1].Format = DXGI_FORMAT_R32G32_FLOAT;
	inputElementDescs[1].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[2].SemanticName = "NORMAL";
	inputElementDescs[2].SemanticIndex = 0;
	inputElementDescs[2].Format = DXGI_FORMAT_R32G32B32_FLOAT;
	inputElementDescs[2].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;

	D3D12_INPUT_LAYOUT_DESC inputLayoutDesc{};
	inputLayoutDesc.pInputElementDescs = inputElementDescs;
	inputLayoutDesc.NumElements = _countof(inputElementDescs);

	D3D12_DEPTH_STENCIL_DESC depthStencilDesc{};
	depthStencilDesc.DepthEnable = true;
	depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	depthStencilDesc.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;

	D3D12_RASTERIZER_DESC rasterizerDesc{};
	rasterizerDesc.FillMode = D3D12_FILL_MODE_SOLID;
	rasterizerDesc.DepthClipEnable = TRUE;
	rasterizerDesc.DepthBias = 1500;
	rasterizerDesc.SlopeScaledDepthBias = 1.5f;
	rasterizerDesc.DepthBiasClamp = 0.01f;

	Microsoft::WRL::ComPtr<IDxcBlob> vertexShaderBlob =
		dxCommon_->CompileShader(L"resources/shaders/ShadowMap.VS.hlsl", L"vs_6_0");
	assert(vertexShaderBlob != nullptr);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsPipelineStateDesc{};
	graphicsPipelineStateDesc.pRootSignature = shadowRootSignature_.Get();
	graphicsPipelineStateDesc.InputLayout = inputLayoutDesc;
	graphicsPipelineStateDesc.VS = {
		vertexShaderBlob->GetBufferPointer(),
		vertexShaderBlob->GetBufferSize()
	};
	graphicsPipelineStateDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
	graphicsPipelineStateDesc.NumRenderTargets = 0;
	graphicsPipelineStateDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	graphicsPipelineStateDesc.SampleDesc.Count = 1;
	graphicsPipelineStateDesc.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
	graphicsPipelineStateDesc.DepthStencilState = depthStencilDesc;
	graphicsPipelineStateDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;

	for (
		uint32_t cullIndex = 0;
		cullIndex < static_cast<uint32_t>(CullMode::kCount);
		++cullIndex
	) {
		rasterizerDesc.CullMode =
			ToD3D12CullMode(static_cast<CullMode>(cullIndex));
		graphicsPipelineStateDesc.RasterizerState = rasterizerDesc;
		hr = dxCommon_->GetDevice()->CreateGraphicsPipelineState(
			&graphicsPipelineStateDesc,
			IID_PPV_ARGS(&shadowPipelineStates_[cullIndex])
		);
		assert(SUCCEEDED(hr));
	}
}

void Object3dCommon::GenerateSkinningShadowGraphicsPipeline() {
	D3D12_INPUT_ELEMENT_DESC inputElementDescs[5] = {};
	inputElementDescs[0].SemanticName = "POSITION";
	inputElementDescs[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	inputElementDescs[0].InputSlot = 0;
	inputElementDescs[0].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[1].SemanticName = "TEXCOORD";
	inputElementDescs[1].Format = DXGI_FORMAT_R32G32_FLOAT;
	inputElementDescs[1].InputSlot = 0;
	inputElementDescs[1].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[2].SemanticName = "NORMAL";
	inputElementDescs[2].Format = DXGI_FORMAT_R32G32B32_FLOAT;
	inputElementDescs[2].InputSlot = 0;
	inputElementDescs[2].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
	inputElementDescs[3].SemanticName = "WEIGHT";
	inputElementDescs[3].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	inputElementDescs[3].InputSlot = 1;
	inputElementDescs[3].AlignedByteOffset = 0;
	inputElementDescs[4].SemanticName = "INDEX";
	inputElementDescs[4].Format = DXGI_FORMAT_R32G32B32A32_UINT;
	inputElementDescs[4].InputSlot = 1;
	inputElementDescs[4].AlignedByteOffset = sizeof(float) * 4;

	D3D12_INPUT_LAYOUT_DESC inputLayoutDesc{};
	inputLayoutDesc.pInputElementDescs = inputElementDescs;
	inputLayoutDesc.NumElements = _countof(inputElementDescs);

	D3D12_DEPTH_STENCIL_DESC depthStencilDesc{};
	depthStencilDesc.DepthEnable = TRUE;
	depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	depthStencilDesc.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;

	D3D12_RASTERIZER_DESC rasterizerDesc{};
	rasterizerDesc.FillMode = D3D12_FILL_MODE_SOLID;
	rasterizerDesc.DepthClipEnable = TRUE;
	rasterizerDesc.DepthBias = 1500;
	rasterizerDesc.SlopeScaledDepthBias = 1.5f;
	rasterizerDesc.DepthBiasClamp = 0.01f;

	const auto vertexShaderBlob = dxCommon_->CompileShader(
		L"resources/shaders/SkinningShadowMap.VS.hlsl",
		L"vs_6_0"
	);
	assert(vertexShaderBlob);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = shadowRootSignature_.Get();
	pipelineDesc.InputLayout = inputLayoutDesc;
	pipelineDesc.VS = {
		vertexShaderBlob->GetBufferPointer(),
		vertexShaderBlob->GetBufferSize()
	};
	pipelineDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
	pipelineDesc.DepthStencilState = depthStencilDesc;
	pipelineDesc.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
	pipelineDesc.PrimitiveTopologyType =
		D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pipelineDesc.NumRenderTargets = 0;
	pipelineDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	pipelineDesc.SampleDesc.Count = 1;

	for (
		uint32_t cullIndex = 0;
		cullIndex < static_cast<uint32_t>(CullMode::kCount);
		++cullIndex
	) {
		rasterizerDesc.CullMode =
			ToD3D12CullMode(static_cast<CullMode>(cullIndex));
		pipelineDesc.RasterizerState = rasterizerDesc;
		const HRESULT hr =
			dxCommon_->GetDevice()->CreateGraphicsPipelineState(
				&pipelineDesc,
				IID_PPV_ARGS(&skinningShadowPipelineStates_[cullIndex])
			);
		assert(SUCCEEDED(hr));
	}
}

void Object3dCommon::GenerateSkyboxGraphicsPipeline() {
	HRESULT hr;

	// DepthStencilStateの設定
	D3D12_DEPTH_STENCIL_DESC depthStencilDesc{};
	// Skybox is drawn first as a background. It should not depend on the
	// current depth buffer contents, and it must not write depth.
	depthStencilDesc.DepthEnable = false;
	depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	depthStencilDesc.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;

	D3D12_INPUT_LAYOUT_DESC inputLayoutDesc{};
	inputLayoutDesc.pInputElementDescs = nullptr;
	inputLayoutDesc.NumElements = 0;

	// BlendState
	D3D12_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

	// RasterizerState
	D3D12_RASTERIZER_DESC rasterizerDesc{};
	rasterizerDesc.CullMode = D3D12_CULL_MODE_NONE;
	rasterizerDesc.FillMode = D3D12_FILL_MODE_SOLID;
	rasterizerDesc.DepthClipEnable = FALSE;

	// Shaderをコンパイルする
	Microsoft::WRL::ComPtr<IDxcBlob> vertexShaderBlob =
		dxCommon_->CompileShader(L"resources/shaders/Skybox.VS.hlsl", L"vs_6_0");
	assert(vertexShaderBlob != nullptr);

	Microsoft::WRL::ComPtr<IDxcBlob> pixelShaderBlob =
		dxCommon_->CompileShader(L"resources/shaders/Skybox.PS.hlsl", L"ps_6_0");
	assert(pixelShaderBlob != nullptr);

	D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsPipelineStateDesc{};
	graphicsPipelineStateDesc.pRootSignature = rootSignature_.Get();
	graphicsPipelineStateDesc.InputLayout = inputLayoutDesc;
	graphicsPipelineStateDesc.VS = {
		vertexShaderBlob->GetBufferPointer(),
		vertexShaderBlob->GetBufferSize()
	};
	graphicsPipelineStateDesc.PS = {
		pixelShaderBlob->GetBufferPointer(),
		pixelShaderBlob->GetBufferSize()
	};
	graphicsPipelineStateDesc.BlendState = blendDesc;
	graphicsPipelineStateDesc.RasterizerState = rasterizerDesc;

	graphicsPipelineStateDesc.NumRenderTargets = 1;
	graphicsPipelineStateDesc.RTVFormats[0] = RenderFormats::kSceneHdrFormat;
	graphicsPipelineStateDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	graphicsPipelineStateDesc.SampleDesc.Count = 1;
	graphicsPipelineStateDesc.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
	graphicsPipelineStateDesc.DepthStencilState = depthStencilDesc;
	graphicsPipelineStateDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;

	hr = dxCommon_->GetDevice()->CreateGraphicsPipelineState(
		&graphicsPipelineStateDesc,
		IID_PPV_ARGS(&skyboxPipelineState_)
	);
	assert(SUCCEEDED(hr));
}

inline D3D12_STATIC_SAMPLER_DESC Object3dCommon::MakeStaticSamplerS0(){
	D3D12_STATIC_SAMPLER_DESC s{};
	s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	s.ShaderRegister = 0; // s0
	s.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	return s;
}
