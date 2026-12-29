// 役割: メッシュ、材質、Skeleton、Animationを持つモデルリソースを定義する。
#pragma once
#include <filesystem>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <wrl.h>
#include "../math/Vector2.h"
#include "../math/Vector3.h"
#include "../math/Vector4.h"
#include "../math/Matrix4x4.h"
#include "../math/Transform.h"
#include "Animation.h"
#include <d3d12.h> 
class ModelCommon;
class aiNode;
class ModelManager;
class ModelBuild;
struct Skeleton;
struct SkinInfluenceData;
enum class PreparedBuildStep { Pending, Ready, Failed };
struct ModelBuildBudget {
	uint64_t maxCopyBytes = 0;
	uint32_t maxResources = 0;
};
class Model{
public:
	struct Node {
		QuaternionTransform transform;
		Matrix4x4 localMatrix;
		std::string name;
		std::vector<Node> children;
	};

	struct VertexWeightData {
		float weight = 0.0f;
		uint32_t vertexIndex = 0;
	};

	struct JointWeightData {
		Matrix4x4 inverseBindPoseMatrix = MakeIdentity4x4();
		std::vector<VertexWeightData> vertexWeights;
	};

	using SkinClusterData = std::map<std::string, JointWeightData>;

	struct VertexData{
		Vector4 position;
		Vector2 texcoord;
		Vector3 normal;
	};

	// モデル内で共有する標準材質。Entityごとの上書きはObject3dが所有する。
	struct MaterialSlot {
		std::string name;
		Vector4 baseColor = { 1.0f, 1.0f, 1.0f, 1.0f };
		std::string textureFilePath;
	};

	// 共通の頂点・Indexバッファに対する描画範囲。
	struct SubMesh {
		std::string name;
		uint32_t firstIndex = 0;
		uint32_t indexCount = 0;
		uint32_t materialIndex = 0;
	};

	struct LocalBounds {
		Vector3 minimum;
		Vector3 maximum;
	};

	struct ModelData{
		std::vector<VertexData> vertices;
		std::vector<uint32_t> indices;
		std::vector<MaterialSlot> materials;
		std::vector<SubMesh> subMeshes;
		Node rootNode;
		SkinClusterData skinClusterData;
		bool hasSkinning = false;
		// CPU準備からキャッシュ公開まで、実際に使われる自販機ガラスの材質番号を保持する。
		std::optional<uint32_t> vendingGlassMaterialIndex;
		// CPU準備で確定し、同じジオメトリを使う全Object3dで共有する。
		std::optional<LocalBounds> localBounds;
		std::optional<LocalBounds> vendingGlassLocalBounds;
		// 指定された画像を代替画像に置いたModelは、厳密な表示準備の完了判定で区別する。
		bool materialLoadFailure = false;
	};

	struct EmbeddedTextureSource {
		std::string key;
		std::string formatHint;
		std::vector<uint8_t> bytes;
		bool expandGrayscaleBaseColor = false;
	};
	struct EmbeddedMaterialBinding {
		size_t materialIndex;
		size_t sourceIndex;
	};
	// Importerの寿命から独立したCPUの解析結果。画像の登録は同期入口で行う。
	struct PreparedModelData {
		ModelData model;
		std::vector<Animation> animations;
		std::vector<EmbeddedTextureSource> embeddedTextures;
		std::vector<EmbeddedMaterialBinding> embeddedBindings;
	};

	// 解決済みパスを借用する。診断を更新し、成功時だけoutを置き換える。
	static bool TryPrepareModelData(const std::filesystem::path& resolvedModelPath,
		bool isAlleyResource, PreparedModelData& out, std::vector<std::string>& diagnostics);
	// main専用。材質keyは公開済みであること。成功したBeginだけinputを消費する。
	static bool TryBeginPrepared(ModelCommon*, PreparedModelData& input,
		std::unique_ptr<ModelBuild>& out, std::string& diagnostic);
	// 一回分の予算で進める。部分資源はbuildが所有し、GPU提出/待機は行わない。
	static PreparedBuildStep StepPrepared(ModelBuild&, const ModelBuildBudget&, std::string& diagnostic);
	// Ready後に一回だけ取得する。拒否時out不変。
	static bool TryTakePrepared(ModelBuild&, std::unique_ptr<Model>& out) noexcept;

private:
	//マテリアルデータ
	struct Material {
		Vector4 color;
		int32_t enableLighting;
		float emissiveIntensity;
		float padding[2];
		Matrix4x4 uvTransform;
		Vector4 emissiveColor;
		float shininess;
		float dissolveAmount;
		float dissolveEdgeWidth;
		float dissolveNoiseScale;
	};
private://非公開メンバ関数
	// 内蔵PMXローダーまたはAssimp経由で基本モデルを読み取る。
	static bool TryParseModelFile(
		const std::filesystem::path& modelFilePath,
		bool isAlleyResource, PreparedModelData& candidate,
		std::vector<std::string>& diagnostics
	);

	bool TryCreateRenderBuffers();
	static Material MakeMaterial(const MaterialSlot&);

	static Node ReadNode(aiNode* aiNode);
public://公開メンバ関数
	// 未使用のModelを初期化する。失敗した候補はキャッシュに登録しない。
	bool Initialize(
		ModelCommon* modelCommon,
		const std::filesystem::path& modelFilePath
	);
	//描画
	void Draw(const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView = nullptr);
	void DrawForShadow(const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView = nullptr);
	void DrawWithMaterial(ID3D12Resource* materialOverride, const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView = nullptr);
	void DrawWithMaterialAndTexture(
		ID3D12Resource* materialOverride,
		D3D12_GPU_DESCRIPTOR_HANDLE textureOverride,
		const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView = nullptr
	);
	enum class MaterialSubset { All, WithoutVendingGlass, VendingGlassOnly };
	bool HasVendingGlass() const { return modelData.vendingGlassMaterialIndex.has_value(); }
	// PSOは呼出側が所有する。指定した材質範囲だけを元のSubMesh順で提出する。
	void DrawWithMaterialSlots(
		const std::vector<ID3D12Resource*>& materialOverrides,
		const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE>& textureOverrides,
		const D3D12_VERTEX_BUFFER_VIEW* influenceBufferView = nullptr,
		MaterialSubset subset = MaterialSubset::All
	);
	void DrawWithVertexBufferAndMaterial(
		const D3D12_VERTEX_BUFFER_VIEW& vertexBufferView,
		ID3D12Resource* materialOverride,
		D3D12_GPU_DESCRIPTOR_HANDLE textureOverride = {}
	);
	void DrawWithVertexBufferAndMaterialSlots(
		const D3D12_VERTEX_BUFFER_VIEW& vertexBufferView,
		const std::vector<ID3D12Resource*>& materialOverrides,
		const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE>& textureOverrides
	);
	void DrawForShadowWithVertexBuffer(const D3D12_VERTEX_BUFFER_VIEW& vertexBufferView);

	// getter
	// 派生素材検証用。Modelの寿命中だけ借用し、実行時キャッシュを書き換えない。
	const ModelData& GetModelData() const { return modelData; }
	const Matrix4x4& GetRootNodeLocalMatrix() const { return modelData.rootNode.localMatrix; }
	const Node& GetRootNode() const { return modelData.rootNode; }
	const std::vector<Animation>& GetAnimations() const { return animations_; }
	const std::vector<MaterialSlot>& GetMaterialSlots() const {
		return modelData.materials;
	}
	const std::vector<SubMesh>& GetSubMeshes() const {
		return modelData.subMeshes;
	}
	bool HasAnimation() const { return !animations_.empty(); }
	bool HasSkinning() const { return modelData.hasSkinning; }
	bool HasMaterialLoadFailure() const { return modelData.materialLoadFailure; }
	// バインド姿勢のSkeletonを受け取り、骨番号が一致する不変データを返す。
	std::shared_ptr<const SkinInfluenceData> GetSkinInfluences(const Skeleton& bindSkeleton) const;
	uint32_t GetVertexCount() const {
		return static_cast<uint32_t>(modelData.vertices.size());
	}
	const std::vector<VertexData>& GetVertices() const { return modelData.vertices; }
	bool GetLocalBounds(Vector3& boundsMin, Vector3& boundsMax) const;
	bool GetVendingGlassLocalBounds(Vector3& boundsMin, Vector3& boundsMax) const;
	const SkinClusterData& GetSkinClusterData() const {
		return modelData.skinClusterData;
	}
	// SkinClusterへ入力頂点を貸し出す。所有はModelに残る。
	ID3D12Resource* GetVertexResource() const { return vertexResource; }
	const D3D12_VERTEX_BUFFER_VIEW& GetVertexBufferView() const {
		return vertexBufferView;
	}
private:
	//ModelCommonのポインタ
	ModelCommon* modelCommon;
	//objファイルのデータ
	ModelData modelData;
	// 逆バインド配列の長さと、ウェイトが参照する骨名→番号の両方を照合する。
	using SkinLayout = std::pair<size_t, std::map<std::string, int32_t>>;
	mutable std::mutex skinInfluencesMutex_;
	mutable std::map<SkinLayout, std::shared_ptr<const SkinInfluenceData>> skinInfluences_;
	//バッファリソース
	ID3D12Resource* vertexResource = nullptr;
	//バッファリソース内のデータを指すポインタ
	VertexData* vertexData = nullptr;
	//バッファリソースの使い道を補足するバッファビュー
	D3D12_VERTEX_BUFFER_VIEW vertexBufferView{};
	ID3D12Resource* indexResource = nullptr;
	uint32_t* indexData = nullptr;
	D3D12_INDEX_BUFFER_VIEW indexBufferView{};

	//バッファリソース
	std::vector<ID3D12Resource*> materialResources;
	std::vector<Material*> materialDataList;
	std::vector<Animation> animations_;
	// 通常・段階初期化の所有元。頂点、インデックス、材質の順に保持し、描画側には借用だけを渡す。
	std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> bufferResources_;
	bool preparedReady_ = false;
	friend class ModelManager;
	friend class ModelBuild;
};

// main専用。取消時はその時点の未公開Modelと資源を解放する。
class ModelBuild final {
public:
	~ModelBuild();
	ModelBuild(const ModelBuild&) = delete;
	ModelBuild& operator=(const ModelBuild&) = delete;
private:
	ModelBuild();
	struct Impl;
	std::unique_ptr<Impl> impl_;
	friend class Model;
};

