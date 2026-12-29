// 役割: Modern Officeの埋込色画像一枚を変換し、画素が一致した全段DDSと試作目録を公開する。
#include <Windows.h>
#include <bcrypt.h>
#include <objbase.h>
#include <DirectXTex.h>
#include <assimp/Importer.hpp>
#include <assimp/material.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <assimp/version.h>
#include "../../project/externals/nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using nlohmann::json;
constexpr char kSourceModel[] = "resources/alley/modern_office/modern_office_building.glb";
constexpr char kTextureKey[] = "embedded0#base-color-rgb";
constexpr char kDdsName[] = "embedded0-base-color-rgb.dds";
constexpr char kRecipe[] = "assimp-glb-wic-gray-rgba8-srgb-full-mips-v1";
constexpr size_t kMaxImageSide = 4096;
constexpr size_t kMaxInputBytes = 128 * 1024 * 1024;
constexpr auto kFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

void Require(bool condition, const char* message) {
	if (!condition) throw std::runtime_error(message);
}

std::vector<uint8_t> ReadBytes(const fs::path& path, size_t limit) {
	Require(fs::is_regular_file(path), "Expected a regular input file.");
	std::ifstream input(path, std::ios::binary | std::ios::ate);
	Require(static_cast<bool>(input), "Cannot open input.");
	const auto length = static_cast<std::streamoff>(input.tellg());
	Require(length > 0 && static_cast<uint64_t>(length) <= limit, "Input file is empty or too large.");
	std::vector<uint8_t> result(static_cast<size_t>(length));
	input.seekg(0);
	Require(static_cast<bool>(input.read(reinterpret_cast<char*>(result.data()), length)), "Cannot read the complete input.");
	Require(input.peek() == std::char_traits<char>::eof() && !input.bad(), "Input changed during reading.");
	return result;
}

std::string Sha256(std::vector<uint8_t>& bytes) {
	std::array<UCHAR, 32> hash{};
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	Require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0, "Cannot open SHA-256 provider.");
	const auto status = BCryptHash(algorithm, nullptr, 0, bytes.data(), static_cast<ULONG>(bytes.size()),
		hash.data(), static_cast<ULONG>(hash.size()));
	BCryptCloseAlgorithmProvider(algorithm, 0);
	Require(status >= 0, "Cannot hash input.");
	std::string result;
	result.reserve(hash.size() * 2);
	constexpr char digits[] = "0123456789abcdef";
	for (const auto byte : hash) {
		result.push_back(digits[byte >> 4]);
		result.push_back(digits[byte & 15]);
	}
	return result;
}

struct ComApartment {
	HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	~ComApartment() { if (SUCCEEDED(status)) CoUninitialize(); }
};

const aiTexture& FindColorImage(const aiScene& scene) {
	// Model.cppと同じBASE_COLOR優先・DIFFUSE代用で、実際の色材質に使われる埋込0だけを採る。
	for (unsigned index = 0; index < scene.mNumMaterials; ++index) {
		if (!scene.mMaterials[index]) continue;
		const aiMaterial& material = *scene.mMaterials[index];
		for (const auto type : {aiTextureType_BASE_COLOR, aiTextureType_DIFFUSE}) {
			aiString path;
			if (material.GetTextureCount(type) == 0 || material.GetTexture(type, 0, &path) != AI_SUCCESS) continue;
			if (std::string_view(path.C_Str()) == "*0") {
				Require(scene.mNumTextures > 0 && scene.mTextures && scene.mTextures[0], "Missing embedded texture 0.");
				return *scene.mTextures[0];
			}
			break;
		}
	}
	throw std::runtime_error("No material binds embedded texture 0 as its first base color.");
}

DirectX::ScratchImage BuildReferenceMipChain(const std::vector<uint8_t>& input) {
	Assimp::Importer importer;
	constexpr unsigned flags = aiProcess_FlipWindingOrder | aiProcess_FlipUVs | aiProcess_Triangulate | aiProcess_GenSmoothNormals;
	// SHA-256とImporterで同じGLBのスナップショットを使用する。
	const auto* scene = importer.ReadFileFromMemory(input.data(), input.size(), flags, "glb");
	Require(scene != nullptr, "Assimp could not import the GLB snapshot.");
	const auto& embedded = FindColorImage(*scene);
	const auto* bytes = reinterpret_cast<const uint8_t*>(embedded.pcData);
	constexpr uint8_t pngHeader[]{137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
	Require(embedded.mHeight == 0 && bytes && embedded.mWidth >= 33 &&
		std::memcmp(bytes, pngHeader, sizeof(pngHeader)) == 0 && bytes[25] == 0,
		"Embedded texture 0 is not a grayscale PNG used as base color.");
	const auto pngSize = [bytes](size_t i) {
		return (uint32_t{bytes[i]} << 24) | (uint32_t{bytes[i + 1]} << 16) | (uint32_t{bytes[i + 2]} << 8) | bytes[i + 3];
	};
	const size_t width = pngSize(16), height = pngSize(20);
	Require(width > 0 && height > 0 && width <= kMaxImageSide && height <= kMaxImageSide, "PNG dimensions exceed the pilot limit.");
	DirectX::ScratchImage gray;
	Require(SUCCEEDED(DirectX::LoadFromWICMemory(bytes, embedded.mWidth, DirectX::WIC_FLAGS_DEFAULT_SRGB, nullptr, gray)), "WIC could not decode the PNG.");
	const auto* source = gray.GetImage(0, 0, 0);
	Require(source && source->pixels && source->width == width && source->height == height, "Unexpected WIC image dimensions.");
	const bool is16Bit = source->format == DXGI_FORMAT_R16_UNORM;
	const size_t sourcePixelBytes = is16Bit ? 2 : 1;
	Require((is16Bit || source->format == DXGI_FORMAT_R8_UNORM) && source->rowPitch >= width * sourcePixelBytes,
		"WIC did not return the runtime grayscale expansion input format.");
	DirectX::ScratchImage rgba;
	Require(SUCCEEDED(rgba.Initialize2D(kFormat, width, height, 1, 1)), "Cannot allocate RGBA8 sRGB pixels.");
	const auto* target = rgba.GetImage(0, 0, 0);
	Require(target && target->pixels && target->rowPitch == width * 4, "Unexpected RGBA8 image layout.");
	// TextureManagerの灰色展開と同じ丸め・不透明alpha・sRGBフィルターを使う。
	for (size_t y = 0; y < height; ++y) {
		const auto* in = source->pixels + y * source->rowPitch;
		auto* out = target->pixels + y * target->rowPitch;
		for (size_t x = 0; x < width; ++x, in += sourcePixelBytes, out += 4) {
			uint8_t value = *in;
			if (is16Bit) {
				uint16_t gray16;
				std::memcpy(&gray16, in, sizeof(gray16));
				value = static_cast<uint8_t>((gray16 + 128u) / 257u);
			}
			out[0] = out[1] = out[2] = value;
			out[3] = 255;
		}
	}
	DirectX::ScratchImage mips;
	Require(SUCCEEDED(DirectX::GenerateMipMaps(rgba.GetImages(), rgba.GetImageCount(), rgba.GetMetadata(),
		DirectX::TEX_FILTER_SRGB, 0, mips)), "Cannot generate the runtime sRGB mip chain.");
	size_t fullMipCount = 1;
	for (size_t side = std::max(width, height); side > 1; side /= 2) ++fullMipCount;
	Require(mips.GetMetadata().mipLevels == fullMipCount && mips.GetImageCount() == fullMipCount,
		"Mip generation did not reach the 1x1 level.");
	return mips;
}

bool SameMetadata(const DirectX::TexMetadata& actual, const DirectX::TexMetadata& expected) {
	return actual.dimension == DirectX::TEX_DIMENSION_TEXTURE2D && actual.arraySize == 1 && actual.depth == 1 &&
		!actual.IsCubemap() && actual.format == kFormat && actual.width == expected.width &&
		actual.height == expected.height && actual.mipLevels == expected.mipLevels;
}

void CompareAllMips(const DirectX::ScratchImage& reference, const std::vector<uint8_t>& dds) {
	DirectX::TexMetadata header{};
	Require(SUCCEEDED(DirectX::GetMetadataFromDDSMemory(dds.data(), dds.size(), DirectX::DDS_FLAGS_NONE, header)) &&
		SameMetadata(header, reference.GetMetadata()), "DDS header does not match the reference.");
	DirectX::ScratchImage reloaded;
	Require(SUCCEEDED(DirectX::LoadFromDDSMemory(dds.data(), dds.size(), DirectX::DDS_FLAGS_NONE, nullptr, reloaded)) &&
		SameMetadata(reloaded.GetMetadata(), reference.GetMetadata()) && reloaded.GetImageCount() == reference.GetImageCount(),
		"Cannot reload the complete DDS chain.");
	for (size_t mip = 0; mip < header.mipLevels; ++mip) {
		const auto* a = reference.GetImage(mip, 0, 0);
		const auto* b = reloaded.GetImage(mip, 0, 0);
		Require(a && b && a->pixels && b->pixels && a->width == b->width && a->height == b->height &&
			a->format == kFormat && b->format == kFormat, "Mip dimensions or format do not match.");
		const size_t rowBytes = a->width * 4;
		Require(a->rowPitch >= rowBytes && b->rowPitch >= rowBytes &&
			a->slicePitch / a->rowPitch >= a->height && b->slicePitch / b->rowPitch >= b->height, "Invalid mip row layout.");
		for (size_t row = 0; row < a->height; ++row) {
			if (std::memcmp(a->pixels + row * a->rowPitch, b->pixels + row * b->rowPitch, rowBytes) != 0)
				throw std::runtime_error("Pixel mismatch at mip " + std::to_string(mip) + ", row " + std::to_string(row));
		}
		std::cout << "mip " << mip << ": " << a->width << 'x' << a->height << ", " << rowBytes << " bytes/row, equal\n";
	}
}

std::string NewGeneration() {
	GUID id{};
	Require(SUCCEEDED(CoCreateGuid(&id)), "Cannot create a generation ID.");
	wchar_t value[39]{};
	Require(StringFromGUID2(id, value, 39) == 39, "Cannot format a generation ID.");
	return fs::path(std::wstring_view(value + 1, 36)).string();
}

fs::path DdsPath(const fs::path& output, const std::string& relative) {
	constexpr std::string_view prefix = "generations/";
	const std::string suffix = std::string("/") + kDdsName;
	Require(relative.starts_with(prefix) && relative.ends_with(suffix) && relative.size() == prefix.size() + 36 + suffix.size(),
		"Unexpected DDS location in manifest.");
	const auto generation = relative.substr(prefix.size(), 36);
	Require(generation.find_first_not_of("0123456789abcdefABCDEF-") == std::string::npos, "Invalid DDS generation ID.");
	const auto path = (output / relative).lexically_normal();
	Require(fs::weakly_canonical(path) == path, "DDS path uses a redirect.");
	return path;
}

json Manifest(const std::string& sourceHash, const std::string& relative, const std::string& ddsHash,
	size_t bytes, const DirectX::TexMetadata& metadata) {
	return {{"schemaVersion", 1}, {"recipeVersion", kRecipe},
		{"assimpVersion", {aiGetVersionMajor(), aiGetVersionMinor(), aiGetVersionPatch()}},
		{"directXTexVersion", DIRECTX_TEX_VERSION}, {"sourceModel", kSourceModel}, {"sourceSha256", sourceHash},
		{"textures", json::array({{{"key", kTextureKey}, {"usage", "base-color-rgb"}, {"file", relative},
			{"sha256", ddsHash}, {"byteSize", bytes}, {"width", metadata.width}, {"height", metadata.height},
			{"format", "DXGI_FORMAT_R8G8B8A8_UNORM_SRGB"}, {"mipLevels", metadata.mipLevels}}})}};
}

void PublishManifest(const fs::path& output, const fs::path& generation, const json& manifest) {
	const auto pending = generation / "manifest.pending";
	std::ofstream file(pending, std::ios::binary);
	Require(static_cast<bool>(file), "Cannot create the staged manifest.");
	file << manifest.dump(2) << '\n';
	file.close();
	Require(static_cast<bool>(file), "Cannot finish the staged manifest.");
	// DDSと照合が完了してから目録だけを交換し、それまでは旧世代を参照可能にする。
	Require(MoveFileExW(pending.c_str(), (output / "manifest.json").c_str(),
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE, "Cannot publish the manifest.");
}
}

int wmain(int argc, wchar_t* argv[]) {
	if (argc != 3 || (std::wstring_view(argv[1]) != L"--cook" && std::wstring_view(argv[1]) != L"--verify")) {
		std::cerr << "Usage: ModernOfficeCook.exe --cook|--verify <repository-root>\n";
		return 2;
	}
	try {
		const ComApartment com;
		Require(SUCCEEDED(com.status), "Cannot initialize WIC's COM apartment.");
		const auto root = fs::canonical(argv[2]);
		Require(fs::is_regular_file(root / "game.project.json"), "Select the CG3 repository root.");
		const auto output = (root / ".ai-work/verification/runtime/office-mip-cook").lexically_normal();
		Require(fs::weakly_canonical(output) == output, "Verification directory uses a redirect.");
		std::string sourceHash;
		DirectX::ScratchImage mips;
		{
			auto glb = ReadBytes(root / "project" / kSourceModel, kMaxInputBytes);
			sourceHash = Sha256(glb);
			mips = BuildReferenceMipChain(glb);
		}
		const bool cook = std::wstring_view(argv[1]) == L"--cook";
		json recorded;
		std::string relative;
		if (cook) relative = "generations/" + NewGeneration() + "/" + kDdsName;
		else {
			const auto bytes = ReadBytes(output / "manifest.json", 64 * 1024);
			recorded = json::parse(bytes.begin(), bytes.end());
			relative = recorded.at("textures").at(0).at("file").get<std::string>();
		}
		const auto ddsPath = DdsPath(output, relative);
		if (cook) {
			fs::create_directories(ddsPath.parent_path().parent_path());
			Require(fs::create_directory(ddsPath.parent_path()), "Output generation already exists.");
			Require(SUCCEEDED(DirectX::SaveToDDSFile(mips.GetImages(), mips.GetImageCount(), mips.GetMetadata(),
				DirectX::DDS_FLAGS_FORCE_DX10_EXT, ddsPath.c_str())), "Cannot write the DDS.");
		}
		auto dds = ReadBytes(ddsPath, kMaxInputBytes);
		CompareAllMips(mips, dds);
		const auto manifest = Manifest(sourceHash, relative, Sha256(dds), dds.size(), mips.GetMetadata());
		if (cook) PublishManifest(output, ddsPath.parent_path(), manifest);
		else Require(recorded == manifest, "Manifest does not match the source, recipe or DDS.");
		std::cout << (cook ? "Published: " : "Verified: ") << relative << " (" << dds.size() << " bytes)\n";
		return 0;
	} catch (const std::exception& error) {
		std::cerr << "ModernOfficeCook: " << error.what() << '\n';
		return 1;
	}
}
