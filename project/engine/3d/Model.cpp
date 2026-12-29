// 役割: モデルのメッシュ描画、材質設定、Skinning描画を実装する。
#include "Model.h"
#include "ModelCommon.h"
#include "ModelFormat.h"
#include "PmxLoader.h"
#include "AssimpUnicodeIO.h"
#include "../base/DirectXCommon.h"
#include "../2d/TextureManager.h"
#include "../utility/Logger.h"
#include "../utility/EditableResourcePath.h"
#include "../utility/StringUtility.h"
#include <Windows.h>
#include <bcrypt.h>
#include <DirectXTex.h>
#include <assimp/Importer.hpp>
#include <assimp/scene.h>
#include <assimp/postprocess.h>
#include <assimp/version.h>
#include "../../externals/nlohmann/json.hpp"
#include <filesystem>
#include <exception>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstddef>
#include <functional>
#include <iterator>
#include <limits>
#include <string_view>
#include <utility>
#if defined(DEVELOPMENT)
#include <format>
#endif
#pragma comment(lib, "bcrypt.lib")

namespace {

constexpr const char* kDefaultModelTexture = "resources/human/white.png";
constexpr char kOfficeSource[] = "resources/alley/modern_office/modern_office_building.glb";
constexpr char kOfficeTexture[] = "embedded0#base-color-rgb";
constexpr char kOfficeRecipe[] = "assimp-glb-wic-gray-rgba8-srgb-full-mips-v1";
constexpr size_t kOfficeFileLimit = 128 * 1024 * 1024;

bool IsOfficeCookModel(const std::filesystem::path& modelPath) {
	const auto modelFolder = modelPath.parent_path();
	const auto alley = modelFolder.parent_path();
	return modelPath.filename() == L"modern_office_building.glb" && modelFolder.filename() == L"modern_office" &&
		alley.filename() == L"alley" && alley.parent_path().filename() == L"resources";
}

// 読込専用view。元GLBはAssimpの読込前から開き、ハッシュ照合まで差替えと書込を抑止する。
class OfficeCookFile {
public:
	OfficeCookFile() = default;
	OfficeCookFile(const OfficeCookFile&) = delete;
	OfficeCookFile& operator=(const OfficeCookFile&) = delete;
	~OfficeCookFile() {
		if (data) UnmapViewOfFile(data);
		if (mapping_ != nullptr) CloseHandle(mapping_);
		if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
	}
	bool Open(const std::filesystem::path& path, size_t limit) {
		file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		LARGE_INTEGER length{};
		if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &length) || length.QuadPart <= 0 ||
			static_cast<uint64_t>(length.QuadPart) > limit) return false;
		size = static_cast<size_t>(length.QuadPart);
		mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
		if (!mapping_) return false;
		data = static_cast<const uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, size));
		return data != nullptr;
	}
	const uint8_t* data = nullptr;
	size_t size = 0;
private:
	HANDLE file_ = INVALID_HANDLE_VALUE;
	HANDLE mapping_ = nullptr;
};

bool MatchesOfficeSha256(const OfficeCookFile& file, std::string_view expected) {
	if (!file.data || expected.size() != 64) return false;
	uint8_t hash[32]{};
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
	// BCryptHashの入力型は可変ポインタだが、ハッシュ入力を書き換えない。
	const auto status = BCryptHash(algorithm, nullptr, 0, const_cast<PUCHAR>(file.data),
		static_cast<ULONG>(file.size), hash, static_cast<ULONG>(sizeof(hash)));
	BCryptCloseAlgorithmProvider(algorithm, 0);
	if (status < 0) return false;
	constexpr char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < sizeof(hash); ++i) {
		if (expected[i * 2] != hex[hash[i] >> 4] || expected[i * 2 + 1] != hex[hash[i] & 15]) return false;
	}
	return true;
}

bool IsDirectOfficeCookPath(const std::filesystem::path& path) {
	std::error_code error;
	return std::filesystem::canonical(path, error) == path && !error;
}

const char* TryRegisterOfficeCook(TextureManager& textures, const std::string& key, const OfficeCookFile& glb,
	const std::filesystem::path& manifestPath) {
	constexpr size_t side = 4096;
	constexpr size_t levels = 13;
	constexpr size_t ddsSize = 89'478'632;
	using nlohmann::json;
	try {
		OfficeCookFile manifest;
		if (!manifest.Open(manifestPath, 64 * 1024)) return "manifest-unreadable";
		const auto document = json::parse(manifest.data, manifest.data + manifest.size);
		if (document.at("schemaVersion") != 1 || document.at("recipeVersion") != kOfficeRecipe ||
			document.at("sourceModel") != kOfficeSource || document.at("directXTexVersion") != DIRECTX_TEX_VERSION ||
			document.at("assimpVersion") != json::array({aiGetVersionMajor(), aiGetVersionMinor(), aiGetVersionPatch()}))
			return "recipe-mismatch";
		const auto& entries = document.at("textures");
		if (!entries.is_array() || entries.size() != 1) return "entry-count";
		const auto& entry = entries.at(0);
		if (entry.at("key") != kOfficeTexture || entry.at("usage") != "base-color-rgb" ||
			entry.at("format") != "DXGI_FORMAT_R8G8B8A8_UNORM_SRGB" ||
			entry.at("width") != side || entry.at("height") != side || entry.at("mipLevels") != levels ||
			entry.at("byteSize") != ddsSize) return "entry-mismatch";

		const auto relative = entry.at("file").get<std::string>();
		constexpr std::string_view prefix = "generations/";
		constexpr std::string_view suffix = "/embedded0-base-color-rgb.dds";
		if (!relative.starts_with(prefix) || !relative.ends_with(suffix) ||
			relative.size() != prefix.size() + 36 + suffix.size() ||
			relative.substr(prefix.size(), 36).find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos)
			return "dds-path";
		const auto ddsPath = (manifestPath.parent_path() / relative).lexically_normal();
		if (!IsDirectOfficeCookPath(ddsPath)) return "dds-missing-or-redirected";
		OfficeCookFile dds;
		if (!dds.Open(ddsPath, ddsSize) || dds.size != ddsSize) return "dds-size";
		if (!MatchesOfficeSha256(glb, document.at("sourceSha256").get<std::string>())) return "source-hash";
		if (!MatchesOfficeSha256(dds, entry.at("sha256").get<std::string>())) return "dds-hash";
		return textures.TryRegisterPrecomputedSrgbDds(key, dds.data, dds.size, side, side, levels)
			? nullptr : "dds-decode-or-register";
	} catch (const json::exception&) {
		return "manifest-json";
	} catch (const std::exception&) {
		return "prepared-read-error";
	}
}

bool IsGrayscalePng(const uint8_t* data, size_t size) {
	// PNGシグネチャに続くIHDRのカラータイプ0だけを対象にする。
	constexpr uint8_t header[] = {
		137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'
	};
	return data && size >= 33 &&
		std::memcmp(data, header, sizeof(header)) == 0 && data[25] == 0;
}

bool RegisterEmbeddedTexture(TextureManager& textures, const Model::EmbeddedTextureSource& source) {
	const auto* data = source.bytes.data();
	const size_t size = source.bytes.size();
	if (!source.expandGrayscaleBaseColor) {
		return textures.LoadTextureFromMemory(source.key, data, size, source.formatHint);
	}
	if (textures.HasTexture(source.key)) return true;

	TextureManager::DecodedTexture color;
#if defined(DEVELOPMENT)
	const auto grayStart = TitleAssetTrace::Start();
#endif
	switch (TextureManager::TryDecodeGrayscaleBaseColorPng(data, size, color)) {
	case TextureManager::GrayscaleBaseColorDecodeStatus::Expanded: {
#if defined(DEVELOPMENT)
		TitleAssetTrace::Finish(grayStart, "image_grayscale_decode_expand", source.key, color.image.GetPixelsSize());
#endif
		const auto& metadata = color.metadata;
		return textures.UpdateTextureFromPixels(source.key, color.image.GetPixels(),
			static_cast<uint32_t>(metadata.width), static_cast<uint32_t>(metadata.height), metadata.format);
	}
	case TextureManager::GrayscaleBaseColorDecodeStatus::UseOriginalPng:
		return textures.LoadTextureFromMemory(source.key, data, size, "png");
	case TextureManager::GrayscaleBaseColorDecodeStatus::Failed:
		return false;
	}
	return false;
}

// 同名のディレクトリを持つ別の場所のモデルは従来の経路で読む。
bool IsAlleyResource(const std::filesystem::path& modelPath) {
	const auto alleyRoot = EditableResourcePath::ResolveResource("alley");
	if (alleyRoot.empty()) {
		return false;
	}
	const auto relative = modelPath.lexically_relative(alleyRoot);
	return !relative.empty() && *relative.begin() != ".." &&
		*relative.begin() != ".";
}

struct StaticMeshInstance {
	uint32_t meshIndex;
	aiMatrix4x4 transform;
	aiMatrix3x3 normalTransform;
	bool reverseWinding;
};

bool IsFiniteVector(const aiVector3D& value) {
	return std::isfinite(value.x) && std::isfinite(value.y) &&
		std::isfinite(value.z);
}

Matrix4x4 ConvertAssimpMatrix(const aiMatrix4x4& matrix) {
	// Keep the inverse bind pose exact while converting RH/column-vector data.
	const float source[4][4] = {
		{ matrix.a1, matrix.a2, matrix.a3, matrix.a4 },
		{ matrix.b1, matrix.b2, matrix.b3, matrix.b4 },
		{ matrix.c1, matrix.c2, matrix.c3, matrix.c4 },
		{ matrix.d1, matrix.d2, matrix.d3, matrix.d4 }
	};
	const float handedness[4] = { -1.0f, 1.0f, 1.0f, 1.0f };

	Matrix4x4 result{};
	for (uint32_t row = 0; row < 4; ++row) {
		for (uint32_t column = 0; column < 4; ++column) {
			result.m[row][column] =
				handedness[row] *
				source[column][row] *
				handedness[column];
		}
	}
	return result;
}

constexpr float kBoundsLimit = (std::numeric_limits<float>::max)();
constexpr Model::LocalBounds kEmptyBounds{
	{kBoundsLimit, kBoundsLimit, kBoundsLimit},
	{-kBoundsLimit, -kBoundsLimit, -kBoundsLimit},
};

void ExpandLocalBounds(Model::LocalBounds& bounds, const Vector4& position) {
	bounds.minimum.x = (std::min)(bounds.minimum.x, position.x);
	bounds.minimum.y = (std::min)(bounds.minimum.y, position.y);
	bounds.minimum.z = (std::min)(bounds.minimum.z, position.z);
	bounds.maximum.x = (std::max)(bounds.maximum.x, position.x);
	bounds.maximum.y = (std::max)(bounds.maximum.y, position.y);
	bounds.maximum.z = (std::max)(bounds.maximum.z, position.z);
}

std::optional<Model::LocalBounds> CalculateVendingGlassLocalBounds(const Model::ModelData& model) {
	if (!model.vendingGlassMaterialIndex) return std::nullopt;
	Model::LocalBounds bounds = kEmptyBounds;
	bool hasVertex = false;
	// DrawWithMaterialSlotsと同じIndex範囲からガラスの境界を求める。
	for (const auto& mesh : model.subMeshes) {
		if (model.vendingGlassMaterialIndex != mesh.materialIndex) continue;
		const size_t first = mesh.firstIndex;
		if (first > model.indices.size() || mesh.indexCount > model.indices.size() - first) return std::nullopt;
		for (size_t i = first; i < first + mesh.indexCount; ++i) {
			const auto index = model.indices[i];
			if (index >= model.vertices.size()) return std::nullopt;
			ExpandLocalBounds(bounds, model.vertices[index].position);
		}
		hasVertex |= mesh.indexCount != 0;
	}
	return hasVertex ? std::optional{bounds} : std::nullopt;
}

} // namespace

bool Model::Initialize(
	ModelCommon* modelCommon,
	const std::filesystem::path& modelFilePath
) {
	if (!modelCommon || !modelCommon->GetDxCommon() || !bufferResources_.empty()) return false;
	this->modelCommon = modelCommon;
	PreparedModelData prepared;
	std::vector<std::string> diagnostics;
	auto* textureManager = TextureManager::GetInstance();
	const auto normalModelPath = modelFilePath.lexically_normal();
	std::string officeKey;
	std::filesystem::path officeManifest;
	std::optional<OfficeCookFile> officeSource;
	const char* officeFallback = "manifest-missing-or-redirected";
#if defined(DEVELOPMENT)
	TitleAssetTrace::Clock::duration officeSetup{};
#endif
	if (IsOfficeCookModel(normalModelPath)) {
		officeKey = StringUtility::ToUtf8(normalModelPath) + "#" + kOfficeTexture;
		if (!textureManager->HasTexture(officeKey)) {
#if defined(DEVELOPMENT)
			const auto setupStart = TitleAssetTrace::Clock::now();
#endif
			try {
				// 同期ローダーが選択したGLBを起点にし、別の素材ルートへ解決し直さない。
				officeManifest = (std::filesystem::canonical(normalModelPath).parent_path() / "prepared/manifest.json").lexically_normal();
				if (IsDirectOfficeCookPath(officeManifest) && !officeSource.emplace().Open(normalModelPath, kOfficeFileLimit)) {
					officeSource.reset();
					officeFallback = "source-unreadable";
				}
			} catch (const std::exception&) {
				officeSource.reset();
				officeFallback = "prepared-path-error";
			}
#if defined(DEVELOPMENT)
			officeSetup = TitleAssetTrace::Clock::now() - setupStart;
#endif
		}
	}
#if defined(DEVELOPMENT)
	const auto parseStart = TitleAssetTrace::Start();
#endif
	const bool parsed = TryPrepareModelData(
		modelFilePath, IsAlleyResource(normalModelPath), prepared, diagnostics);
#if defined(DEVELOPMENT)
	if (parseStart != TitleAssetTrace::Clock::time_point{}) {
		try { TitleAssetTrace::Finish(parseStart, "model_parse", StringUtility::ToUtf8(modelFilePath)); }
		catch (...) { Logger::NoteUploadTraceDrop(); }
	}
#endif
	for (const auto& diagnostic : diagnostics) Logger::Log(diagnostic);
	if (!parsed) return false;

	bool officeAttempted = false;
	// 材質順で登録し、成功した画像だけを最終材質に反映する。
	for (const auto& binding : prepared.embeddedBindings) {
		const auto& source = prepared.embeddedTextures[binding.sourceIndex];
		bool registered = false;
		if (!officeAttempted && !officeKey.empty() && source.key == officeKey && source.expandGrayscaleBaseColor) {
			officeAttempted = true;
#if defined(DEVELOPMENT)
			const auto start = TitleAssetTrace::Clock::now();
#endif
			const bool cached = textureManager->HasTexture(source.key);
			if (!cached && officeSource) officeFallback = TryRegisterOfficeCook(*textureManager, source.key, *officeSource, officeManifest);
			officeSource.reset();
#if defined(DEVELOPMENT)
			const auto fallbackStart = TitleAssetTrace::Clock::now();
#endif
			registered = cached || !officeFallback || RegisterEmbeddedTexture(*textureManager, source);
#if defined(DEVELOPMENT)
			const auto finished = TitleAssetTrace::Clock::now();
			try {
				using namespace std::chrono;
				Logger::Log(std::format("[OfficeMipRead] route={} reason={} ok={} prepared_us={} legacy_us={} key=\"{}\"\n",
					cached ? "cache" : !officeFallback ? "prepared" : "legacy", cached || !officeFallback ? "-" : officeFallback,
					registered, duration_cast<microseconds>(officeSetup + (fallbackStart - start)).count(),
					duration_cast<microseconds>(finished - fallbackStart).count(), source.key));
			} catch (...) { Logger::NoteUploadTraceDrop(); }
#endif
		} else {
			registered = RegisterEmbeddedTexture(*textureManager, source);
		}
		if (registered) {
			prepared.model.materials[binding.materialIndex].textureFilePath = source.key;
		} else {
			prepared.model.materialLoadFailure = true;
			if (source.expandGrayscaleBaseColor) Logger::Log("Failed to expand grayscale model base color: " + source.key + "\n");
		}
	}
	officeSource.reset();
	// 再初期化では旧メッシュのウェイトを新しい頂点へ持ち越さない。
	{
		const std::lock_guard lock(skinInfluencesMutex_);
		skinInfluences_.clear();
		modelData = std::move(prepared.model);
	}
	animations_ = std::move(prepared.animations);
#if defined(DEVELOPMENT)
	const auto buildStart = TitleAssetTrace::Start();
#endif
	const bool buffersReady = TryCreateRenderBuffers();
#if defined(DEVELOPMENT)
	if (buildStart != TitleAssetTrace::Clock::time_point{}) {
		try { TitleAssetTrace::Finish(buildStart, "model_buffers", StringUtility::ToUtf8(modelFilePath)); }
		catch (...) { Logger::NoteUploadTraceDrop(); }
	}
#endif
	if (!buffersReady) {
		Logger::Log("Failed to create or map model buffers.\n");
		return false;
	}

	for (MaterialSlot& material : modelData.materials) {
		if (
			!material.textureFilePath.empty() &&
			textureManager->LoadTexture(material.textureFilePath)
		) {
			continue;
		}

		// テクスチャ未指定は材質色をそのまま使える白画像へ、読込失敗はUVチェッカーへ退避する。
		const bool hasSpecifiedTexture = !material.textureFilePath.empty();
		modelData.materialLoadFailure |= hasSpecifiedTexture;
		material.textureFilePath = hasSpecifiedTexture
			? "resources/uvChecker.png"
			: kDefaultModelTexture;
		textureManager->LoadTexture(material.textureFilePath);
	}
	return true;
}
void Model::Draw(const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView) {
	DrawWithMaterial(nullptr, influenceBufferView);
}

bool Model::GetLocalBounds(Vector3& boundsMin, Vector3& boundsMax) const {
	const auto& bounds = modelData.localBounds;
	boundsMin = bounds ? bounds->minimum : Vector3{};
	boundsMax = bounds ? bounds->maximum : Vector3{};
	return bounds.has_value();
}

bool Model::GetVendingGlassLocalBounds(Vector3& boundsMin, Vector3& boundsMax) const {
	const auto& bounds = modelData.vendingGlassLocalBounds;
	if (!bounds) return false;
	boundsMin = bounds->minimum;
	boundsMax = bounds->maximum;
	return true;
}

void Model::DrawWithMaterial(
	ID3D12Resource* materialOverride,
	const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView
) {
	DrawWithMaterialAndTexture(materialOverride, {}, influenceBufferView);
}

void Model::DrawWithMaterialAndTexture(
	ID3D12Resource* materialOverride,
	D3D12_GPU_DESCRIPTOR_HANDLE textureOverride,
	const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView
) {
	auto* commandList = modelCommon->GetDxCommon()->GetCommandList();
	if (influenceBufferView) {
		const D3D12_VERTEX_BUFFER_VIEW vertexBufferViews[] = {
			vertexBufferView,
			*influenceBufferView
		};
		commandList->IASetVertexBuffers(0, 2, vertexBufferViews);
	}
	else {
		commandList->IASetVertexBuffers(0, 1, &vertexBufferView);
	}
	commandList->IASetIndexBuffer(&indexBufferView);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	// マテリアルCBufferの場所を設定
	ID3D12Resource* materialToBind =
		materialOverride ? materialOverride : nullptr;
	for (const SubMesh& subMesh : modelData.subMeshes) {
		const uint32_t materialIndex = (std::min)(
			subMesh.materialIndex,
			static_cast<uint32_t>(materialResources.size() - 1)
		);
		ID3D12Resource* subMeshMaterial = materialToBind
			? materialToBind
			: materialResources[materialIndex];
		commandList->SetGraphicsRootConstantBufferView(
			0,
			subMeshMaterial->GetGPUVirtualAddress()
		);
		const D3D12_GPU_DESCRIPTOR_HANDLE textureHandle = textureOverride.ptr != 0
			? textureOverride
			: TextureManager::GetInstance()->GetSrvHandleGPU(
				modelData.materials[materialIndex].textureFilePath
			);
		commandList->SetGraphicsRootDescriptorTable(2, textureHandle);
		commandList->DrawIndexedInstanced(
			subMesh.indexCount, 1, subMesh.firstIndex, 0, 0
		);
	}
}

void Model::DrawWithMaterialSlots(
	const std::vector<ID3D12Resource*>& materialOverrides,
	const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE>& textureOverrides,
	const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView,
	MaterialSubset subset
) {
	auto* commandList = modelCommon->GetDxCommon()->GetCommandList();
	if (influenceBufferView) {
		const D3D12_VERTEX_BUFFER_VIEW vertexBufferViews[] = {
			vertexBufferView, *influenceBufferView
		};
		commandList->IASetVertexBuffers(0, 2, vertexBufferViews);
	} else {
		commandList->IASetVertexBuffers(0, 1, &vertexBufferView);
	}
	commandList->IASetIndexBuffer(&indexBufferView);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	for (const SubMesh& subMesh : modelData.subMeshes) {
		// 対象材質に該当する範囲だけを分け、残りの描画順を保つ。
		const bool glass = modelData.vendingGlassMaterialIndex == subMesh.materialIndex;
		if (subset == MaterialSubset::WithoutVendingGlass && glass) continue;
		if (subset == MaterialSubset::VendingGlassOnly && !glass) continue;
		const uint32_t materialIndex = (std::min)(
			subMesh.materialIndex,
			static_cast<uint32_t>(materialResources.size() - 1)
		);
		ID3D12Resource* material = materialIndex < materialOverrides.size() &&
			materialOverrides[materialIndex]
			? materialOverrides[materialIndex]
			: materialResources[materialIndex];
		const D3D12_GPU_DESCRIPTOR_HANDLE textureOverride =
			materialIndex < textureOverrides.size()
				? textureOverrides[materialIndex]
				: D3D12_GPU_DESCRIPTOR_HANDLE{};
		const D3D12_GPU_DESCRIPTOR_HANDLE textureHandle = textureOverride.ptr != 0
			? textureOverride
			: TextureManager::GetInstance()->GetSrvHandleGPU(
				modelData.materials[materialIndex].textureFilePath
			);
		commandList->SetGraphicsRootConstantBufferView(
			0, material->GetGPUVirtualAddress()
		);
		commandList->SetGraphicsRootDescriptorTable(2, textureHandle);
		commandList->DrawIndexedInstanced(
			subMesh.indexCount, 1, subMesh.firstIndex, 0, 0
		);
	}
}

void Model::DrawForShadow(
	const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView
) {
	auto* commandList = modelCommon->GetDxCommon()->GetCommandList();
	if (influenceBufferView) {
		const D3D12_VERTEX_BUFFER_VIEW vertexBufferViews[] = {
			vertexBufferView,
			*influenceBufferView
		};
		commandList->IASetVertexBuffers(0, 2, vertexBufferViews);
	}
	else {
		commandList->IASetVertexBuffers(0, 1, &vertexBufferView);
	}
	commandList->IASetIndexBuffer(&indexBufferView);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	for (const SubMesh& subMesh : modelData.subMeshes) {
		commandList->DrawIndexedInstanced(
			subMesh.indexCount, 1, subMesh.firstIndex, 0, 0
		);
	}
}

void Model::DrawWithVertexBufferAndMaterial(
	const D3D12_VERTEX_BUFFER_VIEW& customVertexBufferView,
	ID3D12Resource* materialOverride,
	D3D12_GPU_DESCRIPTOR_HANDLE textureOverride
) {
	auto* commandList = modelCommon->GetDxCommon()->GetCommandList();
	commandList->IASetVertexBuffers(0, 1, &customVertexBufferView);
	commandList->IASetIndexBuffer(&indexBufferView);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	for (const SubMesh& subMesh : modelData.subMeshes) {
		const uint32_t materialIndex = (std::min)(
			subMesh.materialIndex,
			static_cast<uint32_t>(materialResources.size() - 1)
		);
		ID3D12Resource* materialToBind = materialOverride
			? materialOverride
			: materialResources[materialIndex];
		const D3D12_GPU_DESCRIPTOR_HANDLE textureHandle = textureOverride.ptr != 0
			? textureOverride
			: TextureManager::GetInstance()->GetSrvHandleGPU(
				modelData.materials[materialIndex].textureFilePath
			);
		commandList->SetGraphicsRootConstantBufferView(
			0, materialToBind->GetGPUVirtualAddress()
		);
		commandList->SetGraphicsRootDescriptorTable(2, textureHandle);
		commandList->DrawIndexedInstanced(
			subMesh.indexCount, 1, subMesh.firstIndex, 0, 0
		);
	}
}

void Model::DrawWithVertexBufferAndMaterialSlots(
	const D3D12_VERTEX_BUFFER_VIEW& customVertexBufferView,
	const std::vector<ID3D12Resource*>& materialOverrides,
	const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE>& textureOverrides
) {
	auto* commandList = modelCommon->GetDxCommon()->GetCommandList();
	commandList->IASetVertexBuffers(0, 1, &customVertexBufferView);
	commandList->IASetIndexBuffer(&indexBufferView);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	for (const SubMesh& subMesh : modelData.subMeshes) {
		const uint32_t materialIndex = (std::min)(
			subMesh.materialIndex,
			static_cast<uint32_t>(materialResources.size() - 1)
		);
		ID3D12Resource* material = materialIndex < materialOverrides.size() &&
			materialOverrides[materialIndex]
			? materialOverrides[materialIndex]
			: materialResources[materialIndex];
		const D3D12_GPU_DESCRIPTOR_HANDLE textureOverride =
			materialIndex < textureOverrides.size()
				? textureOverrides[materialIndex]
				: D3D12_GPU_DESCRIPTOR_HANDLE{};
		const D3D12_GPU_DESCRIPTOR_HANDLE textureHandle = textureOverride.ptr != 0
			? textureOverride
			: TextureManager::GetInstance()->GetSrvHandleGPU(
				modelData.materials[materialIndex].textureFilePath
			);
		commandList->SetGraphicsRootConstantBufferView(
			0, material->GetGPUVirtualAddress()
		);
		commandList->SetGraphicsRootDescriptorTable(2, textureHandle);
		commandList->DrawIndexedInstanced(
			subMesh.indexCount, 1, subMesh.firstIndex, 0, 0
		);
	}
}

void Model::DrawForShadowWithVertexBuffer(const D3D12_VERTEX_BUFFER_VIEW& customVertexBufferView) {
	auto* commandList = modelCommon->GetDxCommon()->GetCommandList();
	commandList->IASetVertexBuffers(0, 1, &customVertexBufferView);
	commandList->IASetIndexBuffer(&indexBufferView);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	for (const SubMesh& subMesh : modelData.subMeshes) {
		commandList->DrawIndexedInstanced(
			subMesh.indexCount, 1, subMesh.firstIndex, 0, 0
		);
	}
}

bool Model::TryPrepareModelData(const std::filesystem::path& resolvedModelPath,
	bool isAlleyResource, PreparedModelData& out, std::vector<std::string>& diagnostics) {
	diagnostics.clear();
	PreparedModelData candidate;
	if (!TryParseModelFile(resolvedModelPath, isAlleyResource, candidate, diagnostics)) return false;
	// 確定したローカル形状で一度だけ求め、同期・段階ロードともメッシュと一緒に公開する。
	if (!candidate.model.vertices.empty()) {
		auto bounds = kEmptyBounds;
		for (const auto& vertex : candidate.model.vertices) {
			ExpandLocalBounds(bounds, vertex.position);
		}
		candidate.model.localBounds = bounds;
	}
	candidate.model.vendingGlassLocalBounds = CalculateVendingGlassLocalBounds(candidate.model);
	if (ModelFormat::NormalizeExtension(resolvedModelPath.extension().string()) != ".pmx") {
		std::string diagnostic;
		candidate.animations = ReadAnimationFiles(resolvedModelPath, diagnostic);
		if (!diagnostic.empty()) diagnostics.push_back(std::move(diagnostic));
	}
	out = std::move(candidate);
	return true;
}

bool Model::TryParseModelFile(const std::filesystem::path& requestedModelFilePath,
	bool isAlleyResource, PreparedModelData& candidate, std::vector<std::string>& diagnostics) {
	const std::filesystem::path modelFilePath =
		requestedModelFilePath.lexically_normal();
	const std::string filePath = StringUtility::ToUtf8(modelFilePath);
	const std::string extension = ModelFormat::NormalizeExtension(
		modelFilePath.extension().string()
	);
	if (ModelFormat::FindByExtension(extension) == nullptr) {
		diagnostics.push_back("Unsupported model format: " + filePath + "\n");
		return false;
	}
	const std::filesystem::path modelDirectory = modelFilePath.parent_path();
	if (extension == ".pmx") {
		PmxLoader::ModelData pmxData;
		std::string errorMessage;
		if (!PmxLoader::LoadBasic(modelFilePath, pmxData, errorMessage)) {
			diagnostics.push_back(
				"Failed to load PMX model: " + filePath +
				"\nPMX: " + errorMessage + "\n"
			);
			return false;
		}

		ModelData modelData;
		modelData.rootNode.name = pmxData.name.empty()
			? StringUtility::ToUtf8(modelFilePath.stem())
			: pmxData.name;
		modelData.rootNode.localMatrix = MakeIdentity4x4();

		// PMXの絶対座標ボーンを、既存Skeletonが扱う親相対Nodeへ変換する。
		std::vector<std::vector<size_t>> boneChildren(pmxData.bones.size());
		std::vector<size_t> rootBones;
		for (size_t boneIndex = 0; boneIndex < pmxData.bones.size(); ++boneIndex) {
			const int32_t parentIndex = pmxData.bones[boneIndex].parentIndex;
			if (parentIndex >= 0) {
				boneChildren[static_cast<size_t>(parentIndex)].push_back(boneIndex);
			}
			else {
				rootBones.push_back(boneIndex);
			}
		}

		std::function<Node(size_t)> buildBoneNode = [&](size_t boneIndex) {
			const PmxLoader::Bone& sourceBone = pmxData.bones[boneIndex];
			Node node{};
			node.name = sourceBone.name;
			node.transform.translate = sourceBone.position;
			if (sourceBone.parentIndex >= 0) {
				const Vector3& parentPosition =
					pmxData.bones[static_cast<size_t>(sourceBone.parentIndex)].position;
				node.transform.translate = {
					sourceBone.position.x - parentPosition.x,
					sourceBone.position.y - parentPosition.y,
					sourceBone.position.z - parentPosition.z
				};
			}
			node.localMatrix = MakeAffineMatrix(
				node.transform.scale,
				node.transform.rotate,
				node.transform.translate
			);
			node.children.reserve(boneChildren[boneIndex].size());
			for (const size_t childIndex : boneChildren[boneIndex]) {
				node.children.push_back(buildBoneNode(childIndex));
			}
			return node;
		};

		modelData.rootNode.children.reserve(rootBones.size());
		for (const size_t rootBoneIndex : rootBones) {
			modelData.rootNode.children.push_back(buildBoneNode(rootBoneIndex));
		}

		modelData.vertices.reserve(pmxData.vertices.size());
		for (const PmxLoader::Vertex& sourceVertex : pmxData.vertices) {
			modelData.vertices.push_back({
				{
					sourceVertex.position.x,
					sourceVertex.position.y,
					sourceVertex.position.z,
					1.0f
				},
				sourceVertex.texcoord,
				sourceVertex.normal
			});
		}
		modelData.indices = std::move(pmxData.indices);
		modelData.materials.reserve(pmxData.materials.size());
		modelData.subMeshes.reserve(pmxData.materials.size());
		uint32_t firstIndex = 0;
		for (size_t materialIndex = 0;
			materialIndex < pmxData.materials.size();
			++materialIndex) {
			const PmxLoader::Material& sourceMaterial =
				pmxData.materials[materialIndex];
			MaterialSlot material{};
			material.name = sourceMaterial.name;
			material.baseColor = sourceMaterial.baseColor;
			if (!sourceMaterial.texturePath.empty()) {
				const std::filesystem::path texturePath =
					StringUtility::ToPath(sourceMaterial.texturePath);
				material.textureFilePath = StringUtility::ToUtf8(
					(texturePath.is_absolute()
						? texturePath
						: modelDirectory / texturePath).lexically_normal()
				);
			}
			modelData.materials.push_back(std::move(material));

			SubMesh subMesh{};
			subMesh.name = sourceMaterial.name;
			subMesh.firstIndex = firstIndex;
			subMesh.indexCount = sourceMaterial.indexCount;
			subMesh.materialIndex = static_cast<uint32_t>(materialIndex);
			modelData.subMeshes.push_back(std::move(subMesh));
			firstIndex += sourceMaterial.indexCount;
		}
		candidate.model = std::move(modelData);
		return true;
	}

	Assimp::Importer importer;
	if (!importer.IsExtensionSupported(extension.c_str())) {
		diagnostics.push_back(
			"Assimp does not support this model format in the current build: " +
			filePath + "\n"
		);
		return false;
	}
	importer.SetIOHandler(new AssimpUnicodeIOSystem(modelDirectory));
	const aiScene* scene = importer.ReadFile(
		filePath.c_str(),
		aiProcess_FlipWindingOrder |
		aiProcess_FlipUVs |
		aiProcess_Triangulate |
		aiProcess_GenSmoothNormals
	);
	if (!scene) {
		diagnostics.push_back(
			"Failed to load model: " + filePath +
			"\nAssimp: " + importer.GetErrorString() + "\n"
		);
		return false;
	}
	if (!scene->HasMeshes() || !scene->mRootNode) {
		diagnostics.push_back("Model contains no mesh or root node: " + filePath + "\n");
		return false;
	}

	const bool bakeNodeTransforms = extension == ".glb" && isAlleyResource;
	const auto rejectStaticModel = [&](const std::string& reason) {
		diagnostics.push_back("Cannot load alley static GLB: " + filePath + " (" + reason + ")\n");
		return false;
	};
	std::vector<StaticMeshInstance> instances;
	if (bakeNodeTransforms) {
		if (scene->HasAnimations()) {
			return rejectStaticModel("animations are unsupported");
		}
		for (uint32_t i = 0; i < scene->mNumMeshes; ++i) {
			const aiMesh* mesh = scene->mMeshes[i];
			if (!mesh || mesh->HasBones() || mesh->mNumAnimMeshes != 0) {
				return rejectStaticModel("invalid mesh, bones, or morph targets");
			}
		}

		// Assimpの列ベクトル規約で親から合成する。同じmeshの参照も配置ごとに持つ。
		const auto collect = [&](const auto& visit, const aiNode* node,
			const aiMatrix4x4& parent) -> bool {
			if (!node) {
				return rejectStaticModel("invalid node reference");
			}
			const aiMatrix4x4 transform = parent * node->mTransformation;
			const ai_real entries[] = {
				transform.a1, transform.a2, transform.a3, transform.a4,
				transform.b1, transform.b2, transform.b3, transform.b4,
				transform.c1, transform.c2, transform.c3, transform.c4,
				transform.d1, transform.d2, transform.d3, transform.d4
			};
			if (!std::all_of(std::begin(entries), std::end(entries),
				[](ai_real value) { return std::isfinite(value); })) {
				return rejectStaticModel("non-finite node transform");
			}
			if (node->mNumMeshes != 0) {
				if (!node->mMeshes) {
					return rejectStaticModel("missing node mesh references");
				}
				aiMatrix3x3 normalTransform(transform);
				const ai_real determinant = normalTransform.Determinant();
				if (!std::isfinite(determinant) || determinant == 0) {
					return rejectStaticModel("singular node transform");
				}
				normalTransform.Inverse().Transpose();
				for (uint32_t i = 0; i < node->mNumMeshes; ++i) {
					const uint32_t index = node->mMeshes[i];
					if (index >= scene->mNumMeshes) {
						return rejectStaticModel("invalid node mesh index");
					}
					instances.push_back({index, transform, normalTransform, determinant < 0});
				}
			}
			if (node->mNumChildren != 0 && !node->mChildren) {
				return rejectStaticModel("missing child node references");
			}
			for (uint32_t i = 0; i < node->mNumChildren; ++i) {
				if (!visit(visit, node->mChildren[i], transform)) {
					return false;
				}
			}
			return true;
		};
		if (!collect(collect, scene->mRootNode, aiMatrix4x4{})) {
			return false;
		}
	}

	ModelData modelData; //構築するModelData
	if (bakeNodeTransforms) {
		// 頂点にルートを含めたため、Object3d側での再適用を防ぐ。
		modelData.rootNode.localMatrix = MakeIdentity4x4();
	} else {
		modelData.rootNode = ReadNode(scene->mRootNode);
	}
	modelData.materials.reserve(scene->mNumMaterials);
	// 頂点に渡すUVは、実際に採用した色テクスチャの材質スロットに従う。
	std::vector<unsigned int> colorUvChannels(scene->mNumMaterials, 0);
	for (uint32_t materialIndex = 0; materialIndex < scene->mNumMaterials; ++materialIndex) {
		aiMaterial* sourceMaterial = scene->mMaterials[materialIndex];
		MaterialSlot material{};
		aiString materialName;
		if (sourceMaterial->Get(AI_MATKEY_NAME, materialName) == AI_SUCCESS) {
			material.name = materialName.C_Str();
		}
		if (material.name.empty()) {
			material.name = "Material " + std::to_string(materialIndex + 1);
		}
		aiColor4D diffuseColor{};
		if (sourceMaterial->Get(AI_MATKEY_COLOR_DIFFUSE, diffuseColor) == AI_SUCCESS) {
			material.baseColor = {
				diffuseColor.r, diffuseColor.g, diffuseColor.b, diffuseColor.a
			};
		}

		const aiTextureType textureTypes[] = {
			aiTextureType_BASE_COLOR,
			aiTextureType_DIFFUSE
		};
		for (aiTextureType textureType : textureTypes) {
			if (sourceMaterial->GetTextureCount(textureType) == 0) {
				continue;
			}
			aiString textureFilePath;
			unsigned int uvChannel = 0;
			if (sourceMaterial->GetTexture(textureType, 0, &textureFilePath, nullptr, &uvChannel) != AI_SUCCESS) {
				continue;
			}
			colorUvChannels[materialIndex] = uvChannel;
			const std::string texturePath = textureFilePath.C_Str();
			if (!texturePath.empty() && texturePath.front() == '*') {
				const uint32_t textureIndex = static_cast<uint32_t>(
					std::strtoul(texturePath.c_str() + 1, nullptr, 10)
				);
				if (textureIndex < scene->mNumTextures && scene->mTextures && scene->mTextures[textureIndex]) {
					const aiTexture* embeddedTexture = scene->mTextures[textureIndex];
					std::string textureKey =
						filePath + "#embedded" + std::to_string(textureIndex);
					if (embeddedTexture->mHeight == 0) {
						const auto* data = reinterpret_cast<const uint8_t*>(embeddedTexture->pcData);
						const size_t size = embeddedTexture->mWidth;
						// DIFFUSEもBASE_COLORの代わりに選ばれた場合はモデルの色として扱う。
						const bool expandGray = (extension == ".glb" || extension == ".gltf") &&
							IsGrayscalePng(data, size);
						if (expandGray) textureKey += "#base-color-rgb";
						auto& sources = candidate.embeddedTextures;
						const auto found = std::find_if(sources.begin(), sources.end(),
							[&textureKey](const EmbeddedTextureSource& source) { return source.key == textureKey; });
						const size_t sourceIndex = static_cast<size_t>(found - sources.begin());
						if (found == sources.end()) {
							EmbeddedTextureSource source;
							source.key = std::move(textureKey);
							source.formatHint = embeddedTexture->achFormatHint;
							std::transform(source.formatHint.begin(), source.formatHint.end(), source.formatHint.begin(),
								[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
							source.expandGrayscaleBaseColor = expandGray;
							// Importer破棄後も同期登録で使うため、画像bytesを所有する。
							if (data && size) source.bytes.assign(data, data + size);
							sources.push_back(std::move(source));
						}
						candidate.embeddedBindings.push_back({materialIndex, sourceIndex});
					} else modelData.materialLoadFailure = true;
				} else modelData.materialLoadFailure = true;
			} else {
				material.textureFilePath = StringUtility::ToUtf8(
					(modelDirectory / StringUtility::ToPath(texturePath))
						.lexically_normal()
				);
			}
			break;
		}
		modelData.materials.push_back(std::move(material));
	}
	if (modelData.materials.empty()) {
		modelData.materials.push_back({});
	}

	const size_t meshCount = bakeNodeTransforms ? instances.size() : scene->mNumMeshes;
	for (size_t i = 0; i < meshCount; ++i) {
		const StaticMeshInstance* instance = bakeNodeTransforms ? &instances[i] : nullptr;
		const size_t meshIndex = instance ? instance->meshIndex : i;
		aiMesh* mesh = scene->mMeshes[meshIndex];
		if (instance && (!mesh->HasPositions() || !mesh->HasFaces())) {
			return rejectStaticModel("referenced mesh has no drawable geometry");
		}
		const aiVector3D* normals = mesh->HasNormals()
			? mesh->mNormals
			: nullptr;
		const auto channel = mesh->mMaterialIndex < colorUvChannels.size() ? colorUvChannels[mesh->mMaterialIndex] : 0u;
		const auto uvChannel = mesh->HasTextureCoords(channel) ? channel : 0u;
		const aiVector3D* textureCoordinates = mesh->HasTextureCoords(uvChannel)
			? mesh->mTextureCoords[uvChannel]
			: nullptr;
		modelData.hasSkinning =
			modelData.hasSkinning || mesh->HasBones();

		// D3D12のViewが保持するバイト数に収まることを追加前に確認する。
		if (instance && mesh->mNumVertices >
			(std::numeric_limits<UINT>::max)() / sizeof(VertexData) - modelData.vertices.size()) {
			return rejectStaticModel("vertex buffer size exceeds D3D12 view capacity");
		}
		const uint32_t vertexOffset =
			static_cast<uint32_t>(modelData.vertices.size());
		modelData.vertices.resize(
			modelData.vertices.size() + mesh->mNumVertices
		);
		for (uint32_t vertexIndex = 0;
			vertexIndex < mesh->mNumVertices;
			++vertexIndex) {
			aiVector3D position = mesh->mVertices[vertexIndex];
			aiVector3D normal = normals
				? normals[vertexIndex]
				: aiVector3D{ 0.0f, 1.0f, 0.0f };
			if (instance) {
				position = instance->transform * position;
				normal = instance->normalTransform * normal;
				const ai_real length = normal.Length();
				if (!IsFiniteVector(position) || !std::isfinite(length) || length == 0) {
					return rejectStaticModel("invalid transformed vertex or normal");
				}
				normal /= length;
			}
			// glTFではUVが任意なので、未設定メッシュは原点UVとして扱う。
			const aiVector3D texcoord = textureCoordinates
				? textureCoordinates[vertexIndex]
				: aiVector3D{};
			VertexData& vertex =
				modelData.vertices[vertexOffset + vertexIndex];
			vertex.position = {
				-position.x,
				position.y,
				position.z,
				1.0f
			};
			vertex.normal = {
				-normal.x,
				normal.y,
				normal.z
			};
			vertex.texcoord = { texcoord.x, texcoord.y };
		}

		SubMesh subMesh{};
		subMesh.name = mesh->mName.C_Str();
		subMesh.firstIndex = static_cast<uint32_t>(modelData.indices.size());
		subMesh.materialIndex = mesh->mMaterialIndex < modelData.materials.size()
			? mesh->mMaterialIndex
			: 0;
		for (uint32_t faceIndex = 0; faceIndex < mesh->mNumFaces; ++faceIndex) {
			aiFace& face = mesh->mFaces[faceIndex];
			if (face.mNumIndices != 3 || (instance && !face.mIndices)) {
				if (instance) {
					return rejectStaticModel("non-triangular face");
				}
				diagnostics.push_back(
					"Skipped a non-triangulated face while loading model: " +
					filePath + "\n"
				);
				continue;
			}
			if (instance && modelData.indices.size() >
				(std::numeric_limits<UINT>::max)() / sizeof(uint32_t) - 3) {
				return rejectStaticModel("index buffer size exceeds D3D12 view capacity");
			}
			for (uint32_t element = 0; element < face.mNumIndices; ++element) {
				// 既存のX反転に対応する面順に、ノードの鏡映分だけ補正を加える。
				const uint32_t corner = instance && instance->reverseWinding
					? 2 - element
					: element;
				const uint32_t index = face.mIndices[corner];
				if (instance && index >= mesh->mNumVertices) {
					return rejectStaticModel("invalid face vertex index");
				}
				modelData.indices.push_back(vertexOffset + index);
			}
		}
		subMesh.indexCount = static_cast<uint32_t>(modelData.indices.size()) -
			subMesh.firstIndex;
		modelData.subMeshes.push_back(std::move(subMesh));

		for (uint32_t boneIndex = 0;
			boneIndex < mesh->mNumBones;
			++boneIndex) {
			const aiBone* bone = mesh->mBones[boneIndex];
			const std::string jointName = bone->mName.C_Str();
			JointWeightData& jointWeightData =
				modelData.skinClusterData[jointName];

			jointWeightData.inverseBindPoseMatrix =
				ConvertAssimpMatrix(bone->mOffsetMatrix);

			for (uint32_t weightIndex = 0;
				weightIndex < bone->mNumWeights;
				++weightIndex) {
				const aiVertexWeight& weight =
					bone->mWeights[weightIndex];
				jointWeightData.vertexWeights.push_back({
					weight.mWeight,
					vertexOffset + weight.mVertexId
				});
			}
		}
	}

	if (modelData.vertices.empty() || modelData.indices.empty()) {
		diagnostics.push_back("Model contains no drawable geometry: " + filePath + "\n");
		return false;
	}
	// 別のモデルに同名材質があっても、ガラス用の描画はこのassetに限る。
	if (bakeNodeTransforms && modelFilePath.filename() == "jpn_vending_machine.glb" &&
		modelFilePath == EditableResourcePath::ResolveResource(
			"alley/vending_machine/jpn_vending_machine.glb").lexically_normal()) {
		const auto glass = std::find_if(modelData.subMeshes.begin(), modelData.subMeshes.end(),
			[&](const SubMesh& mesh) {
				return modelData.materials[mesh.materialIndex].name == "JIHANKI_ATLAS_GLASS";
			});
		if (glass != modelData.subMeshes.end()) modelData.vendingGlassMaterialIndex = glass->materialIndex;
	}
	candidate.model = std::move(modelData);
	return true;
}

bool Model::TryCreateRenderBuffers() {
	constexpr auto maxViewBytes = (std::numeric_limits<UINT>::max)();
	const size_t vertexCount = modelData.vertices.size();
	const size_t indexCount = modelData.indices.size();
	const size_t materialCount = modelData.materials.size();
	std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> resources;
	std::vector<ID3D12Resource*> materials;
	std::vector<Material*> mappedMaterials;
	if (!vertexCount || vertexCount > maxViewBytes / sizeof(VertexData) ||
		!indexCount || indexCount > maxViewBytes / sizeof(uint32_t) ||
		!materialCount || materialCount > maxViewBytes ||
		materialCount > (std::numeric_limits<size_t>::max)() - 2 ||
		materialCount + 2 > resources.max_size() || materialCount > materials.max_size() ||
		materialCount > mappedMaterials.max_size()) return false;

	try {
		resources.resize(materialCount + 2);
		materials.resize(materialCount);
		mappedMaterials.resize(materialCount);
	} catch (const std::exception&) {
		return false;
	}

	auto& dx = *modelCommon->GetDxCommon();
	const auto createAndMap = [&dx](size_t bytes, auto& resource, void*& mapped) {
		D3D12_RANGE readRange{0, 0};
		return dx.TryCreateBufferResource(bytes, resource) && resource &&
			SUCCEEDED(resource->Map(0, &readRange, &mapped)) && mapped;
	};

	const size_t vertexBytes = vertexCount * sizeof(VertexData);
	const size_t indexBytes = indexCount * sizeof(uint32_t);
	void* mappedVertices = nullptr;
	void* mappedIndices = nullptr;
	if (!createAndMap(vertexBytes, resources[0], mappedVertices)) return false;
	std::memcpy(mappedVertices, modelData.vertices.data(), vertexBytes);
	if (!createAndMap(indexBytes, resources[1], mappedIndices)) return false;
	std::memcpy(mappedIndices, modelData.indices.data(), indexBytes);

	for (size_t i = 0; i < materialCount; ++i) {
		auto& resource = resources[i + 2];
		void* mapped = nullptr;
		if (!createAndMap(sizeof(Material), resource, mapped)) return false;
		materials[i] = resource.Get();
		mappedMaterials[i] = static_cast<Material*>(mapped);
		*mappedMaterials[i] = MakeMaterial(modelData.materials[i]);
	}

	const D3D12_VERTEX_BUFFER_VIEW vertices{resources[0]->GetGPUVirtualAddress(),
		static_cast<UINT>(vertexBytes), sizeof(VertexData)};
	const D3D12_INDEX_BUFFER_VIEW indices{resources[1]->GetGPUVirtualAddress(),
		static_cast<UINT>(indexBytes), DXGI_FORMAT_R32_UINT};
	// 全件成功後にだけ公開する。失敗時はローカルの所有配列が未公開バッファを回収する。
	bufferResources_.swap(resources);
	vertexResource = bufferResources_[0].Get();
	vertexData = static_cast<VertexData*>(mappedVertices);
	vertexBufferView = vertices;
	indexResource = bufferResources_[1].Get();
	indexData = static_cast<uint32_t*>(mappedIndices);
	indexBufferView = indices;
	materialResources.swap(materials);
	materialDataList.swap(mappedMaterials);
	return true;
}

Model::Material Model::MakeMaterial(const MaterialSlot& slot) {
	Material material{};
	material.color = slot.baseColor;
	material.enableLighting = true;
	material.uvTransform = MakeIdentity4x4();
	material.emissiveColor = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
	material.shininess = 40.0f;
	material.dissolveEdgeWidth = 0.08f;
	material.dissolveNoiseScale = 6.0f;
	return material;
}

struct ModelBuild::Impl {
	enum class Stage { VertexBuffer, IndexBuffer, VertexCopy, IndexCopy, Materials, Ready, Failed, Taken };
	std::unique_ptr<Model> model;
	Stage stage = Stage::VertexBuffer;
	size_t copied = 0;
	size_t material = 0;
	Model::Material materialValue{};
};

ModelBuild::ModelBuild() : impl_(std::make_unique<Impl>()) {}
ModelBuild::~ModelBuild() = default;

bool Model::TryBeginPrepared(ModelCommon* common, PreparedModelData& input,
	std::unique_ptr<ModelBuild>& out, std::string& diagnostic) {
	const auto fail = [&](const char* reason) { diagnostic = reason; return false; };
	diagnostic.clear();
	const auto& source = input.model;
	constexpr auto maxViewBytes = (std::numeric_limits<UINT>::max)();
	if (!common || !common->GetDxCommon() || source.vertices.empty() || source.indices.empty() ||
		source.materials.empty() || source.subMeshes.empty() ||
		source.vertices.size() > maxViewBytes / sizeof(VertexData) ||
		source.indices.size() > maxViewBytes / sizeof(uint32_t) ||
		source.materials.size() > maxViewBytes)
		return fail("Prepared model dimensions or host are invalid.");
	for (const auto index : source.indices)
		if (index >= source.vertices.size()) return fail("Prepared model index exceeds the vertex buffer.");
	for (const auto& mesh : source.subMeshes)
		if (mesh.materialIndex >= source.materials.size() || mesh.firstIndex > source.indices.size() ||
			mesh.indexCount > source.indices.size() - mesh.firstIndex || mesh.indexCount % 3 != 0)
			return fail("Prepared submesh index range or material is invalid.");
	for (const auto& joint : source.skinClusterData) {
		for (const auto& weight : joint.second.vertexWeights)
			if (weight.vertexIndex >= source.vertices.size() || !std::isfinite(weight.weight))
				return fail("Prepared skin weight is invalid.");
	}
	auto& textures = *TextureManager::GetInstance();
	for (const auto& material : source.materials)
		if (material.textureFilePath.empty() || !textures.HasTexture(material.textureFilePath))
			return fail("A prepared model material texture has not been published.");
	try {
		auto candidate = std::unique_ptr<ModelBuild>(new ModelBuild());
		auto model = std::make_unique<Model>();
		model->modelCommon = common;
		model->materialResources.resize(source.materials.size());
		model->materialDataList.resize(source.materials.size());
		model->bufferResources_.resize(source.materials.size() + 2);
		// 可失敗の確保後にだけ入力を消費し、skin/animationを含む所有を引き継ぐ。
		static_assert(noexcept(model->modelData = std::move(input.model)));
		static_assert(noexcept(model->animations_ = std::move(input.animations)));
		model->modelData = std::move(input.model);
		model->animations_ = std::move(input.animations);
		input.embeddedTextures.clear();
		input.embeddedBindings.clear();
		candidate->impl_->model = std::move(model);
		out = std::move(candidate);
		return true;
	} catch (const std::exception&) {
		return fail("Failed to allocate a prepared model build.");
	}
}

PreparedBuildStep Model::StepPrepared(ModelBuild& build, const ModelBuildBudget& budget,
	std::string& diagnostic) {
	using Stage = ModelBuild::Impl::Stage;
	using Step = PreparedBuildStep;
	auto& state = *build.impl_;
	diagnostic.clear();
	if (state.stage == Stage::Ready) return Step::Ready;
	if (!state.model) {
		diagnostic = "The prepared model build has failed or was already taken.";
		return Step::Failed;
	}
	auto& model = *state.model;
	auto& dx = *model.modelCommon->GetDxCommon();
	auto resources = budget.maxResources;
	auto bytes = budget.maxCopyBytes;
	const auto fail = [&]() {
		state.stage = Stage::Failed;
		state.model.reset();
		diagnostic = "Failed to create or map a prepared model upload buffer.";
		return Step::Failed;
	};
	const auto allocate = [&](size_t slot, size_t size, void*& mapped) {
		auto& resource = model.bufferResources_[slot];
		D3D12_RANGE readRange{0, 0};
		return dx.TryCreateBufferResource(size, resource) && resource &&
			SUCCEEDED(resource->Map(0, &readRange, &mapped)) && mapped;
	};
	const auto copy = [&](void* destination, const void* source, size_t size) {
		const auto count = static_cast<size_t>((std::min)(bytes, static_cast<uint64_t>(size - state.copied)));
		std::memcpy(static_cast<std::byte*>(destination) + state.copied,
			static_cast<const std::byte*>(source) + state.copied, count);
		bytes -= count;
		state.copied += count;
		if (state.copied != size) return false;
		state.copied = 0;
		return true;
	};
	const size_t vertexBytes = model.modelData.vertices.size() * sizeof(VertexData);
	const size_t indexBytes = model.modelData.indices.size() * sizeof(uint32_t);
	for (;;) {
		void* mapped = nullptr;
		switch (state.stage) {
		case Stage::VertexBuffer:
			if (!resources) return Step::Pending;
			if (!allocate(0, vertexBytes, mapped)) return fail();
			--resources;
			model.vertexResource = model.bufferResources_[0].Get();
			model.vertexData = static_cast<VertexData*>(mapped);
			model.vertexBufferView = {model.vertexResource->GetGPUVirtualAddress(),
				static_cast<UINT>(vertexBytes), sizeof(VertexData)};
			state.stage = Stage::IndexBuffer;
			break;
		case Stage::IndexBuffer:
			if (!resources) return Step::Pending;
			if (!allocate(1, indexBytes, mapped)) return fail();
			--resources;
			model.indexResource = model.bufferResources_[1].Get();
			model.indexData = static_cast<uint32_t*>(mapped);
			model.indexBufferView = {model.indexResource->GetGPUVirtualAddress(),
				static_cast<UINT>(indexBytes), DXGI_FORMAT_R32_UINT};
			state.stage = Stage::VertexCopy;
			break;
		case Stage::VertexCopy:
			if (!bytes || !copy(model.vertexData, model.modelData.vertices.data(), vertexBytes)) return Step::Pending;
			state.stage = Stage::IndexCopy;
			break;
		case Stage::IndexCopy:
			if (!bytes || !copy(model.indexData, model.modelData.indices.data(), indexBytes)) return Step::Pending;
			state.stage = Stage::Materials;
			break;
		case Stage::Materials: {
			if (state.material == model.modelData.materials.size()) {
				model.preparedReady_ = true;
				state.stage = Stage::Ready;
				return Step::Ready;
			}
			if (!bytes) return Step::Pending;
			const auto i = state.material;
			if (!model.materialResources[i]) {
				if (!resources) return Step::Pending;
				if (!allocate(i + 2, sizeof(Material), mapped)) return fail();
				--resources;
				model.materialResources[i] = model.bufferResources_[i + 2].Get();
				model.materialDataList[i] = static_cast<Material*>(mapped);
				state.materialValue = MakeMaterial(model.modelData.materials[i]);
			}
			if (!copy(model.materialDataList[i], &state.materialValue, sizeof(Material))) return Step::Pending;
			++state.material;
			break;
		}
		default:
			return Step::Failed;
		}
	}
}

bool Model::TryTakePrepared(ModelBuild& build, std::unique_ptr<Model>& out) noexcept {
	auto& state = *build.impl_;
	if (state.stage != ModelBuild::Impl::Stage::Ready || !state.model) return false;
	out = std::move(state.model);
	state.stage = ModelBuild::Impl::Stage::Taken;
	return true;
}

Model::Node Model::ReadNode(aiNode* aiNode)
{
	Node result;
	aiVector3D scale;
	aiQuaternion rotate;
	aiVector3D translate;
	aiNode->mTransformation.Decompose(scale, rotate, translate);

	result.transform.scale = { scale.x, scale.y, scale.z };
	result.transform.rotate = Normalize({
		rotate.x,
		-rotate.y,
		-rotate.z,
		rotate.w
	});
	result.transform.translate = {
		-translate.x,
		translate.y,
		translate.z
	};
	result.localMatrix = MakeAffineMatrix(
		result.transform.scale,
		result.transform.rotate,
		result.transform.translate
	);
	result.name = aiNode->mName.C_Str();
	result.children.resize(aiNode->mNumChildren);
	for (uint32_t childIndex = 0; childIndex < aiNode->mNumChildren; ++childIndex) {
		result.children[childIndex] = ReadNode(aiNode->mChildren[childIndex]);
	}
	return result;
}
