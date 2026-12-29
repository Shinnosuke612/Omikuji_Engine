// 役割: モデルリソースの読み込み、キャッシュ、取得を管理する。
#pragma once
#include "Model.h"
#include "../base/PreparedResourceStatus.h"
#include <map>
#include <string>
#include <memory>
#include <unordered_set>

class Model;
class ModelCommon;
class DirectXCommon;

class ModelManager{
private:
	static ModelManager* instance;

	ModelManager();
	// ModelCommonの完全型が見えるcpp側で、unique_ptrの破棄を定義する。
	~ModelManager();
	ModelManager(ModelManager&) = delete;
	ModelManager& operator=(ModelManager&) = delete;

public:

	// 初回の非null参照だけを受け付ける。同じDXでの再呼出しは無操作、null/別DXは診断して状態を保持する。
	void Initialize(DirectXCommon* dxCommon);

	//シングルトンインスタンスの取得
	static ModelManager* GetInstance();
	//終了
	void Finalize();

	/// <summary>
	/// モデルファイルの読み込み
	/// </summary>
	/// <param name="filePath">モデルファイルのパス</param>
	void LoadModel(const std::string& filePath);
	void ClearFailedModelCache();
	// main専用。既存ModelCommonを渡し、準備処理の所有を呼出元へ返す。
	bool TryBeginPrepared(Model::PreparedModelData&, std::unique_ptr<ModelBuild>&, std::string& diagnostic);
	// Readyから取得したModelだけを公開。Publishedだけがinputを消費する。
	PreparedPublishStatus TryPublishPreparedModel(const std::string& modelKey,
		std::unique_ptr<Model>& input, std::string& diagnostic);

	/// <summary>
	/// モデルの検索
	/// </summary>
	/// <param name="filePath">モデルファイルのパス</param>
	/// <returns>モデル</returns>
	Model* FindModel(const std::string& filePath);

private:
	friend class SceneManager;
	// 段階ロードの依存重複排除にも、実行時キャッシュと同じキーを使う。
	static std::string NormalizeModelKey(const std::string& filePath);
	// キャッシュ内のModelより後に破棄するため、所有する共通部を先に宣言する。
	std::unique_ptr<ModelCommon> modelCommon;
	//モデルデータ
	std::map < std::string, std::unique_ptr<Model> > models;
	// 未対応形式や破損ファイルの毎フレーム再読み込みを防ぐ
	std::unordered_set<std::string> failedModels;
};
