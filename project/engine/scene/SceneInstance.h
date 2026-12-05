// 役割: 1回のロードで生成されたScene本体と、そのロード固有IDを所有する。
#pragma once

#include <memory>
#include <string>

#include "SceneEntityReference.h"
#include "SceneRuntimePreparation.h"

class BaseScene;
class SceneDocument;
class SceneManager;

// 同じSceneアセットを複数回ロードしても、SceneInstanceIdで別個に識別する。
class SceneInstance final
{
public:
	~SceneInstance();

	SceneInstance(const SceneInstance&) = delete;
	SceneInstance& operator=(const SceneInstance&) = delete;

	SceneInstanceId GetId() const {
		return id_;
	}
	const std::string& GetSceneId() const {
		return sceneId_;
	}
	const std::string& GetInstanceKey() const {
		return instanceKey_;
	}
	SceneDocument* GetDocument() {
		return document_;
	}
	const SceneDocument* GetDocument() const {
		return document_;
	}
	bool IsPersistent() const {
		return persistent_;
	}
	// タイトル演出の資源を揃えた実行Instanceだけが、最初のゲーム画面を時刻0で保持する。
	void HoldForOpeningFrame() noexcept { openingFramePending_ = true; }
	bool IsOpeningFramePending() const noexcept { return openingFramePending_; }
	// 同期初期化・初回更新で確定した失敗をGameが表示する。最初の原因を保持し、失敗状態で受付を開かない。
	void FailOpeningFrame(std::string diagnostic);
	const std::string& GetOpeningError() const noexcept { return openingError_; }

private:
	friend class SceneManager;

	// 現在のInstanceが実際に提示された証跡をManagerが照合した後にだけ解除する。
	void AcceptOpeningFrame() noexcept { if (openingError_.empty()) openingFramePending_ = false; }

	SceneInstance(
		SceneInstanceId id,
		std::string sceneId,
		std::string instanceKey,
		std::unique_ptr<BaseScene> scene
	);

	void Initialize(SceneManager* sceneManager);
	bool BeginPreparedRuntime(SceneManager* sceneManager);
	bool BeginProgressiveEdit(SceneManager* sceneManager);
	RuntimePrepareStep StepPreparedRuntime(const SceneRuntimePrepareBudget&, std::string& diagnostic);
	void Finalize();
	void BindDocument(SceneDocument* document);
	void OwnDocument(std::unique_ptr<SceneDocument> document);
	void SetPersistent(bool persistent);
	void DetachDocument();
	BaseScene* GetScene() const {
		return scene_.get();
	}

	SceneInstanceId id_ = kInvalidSceneInstanceId;
	std::string sceneId_;
	std::string instanceKey_;
	std::unique_ptr<BaseScene> scene_;
	std::unique_ptr<SceneDocument> ownedDocument_;
	SceneDocument* document_ = nullptr;
	bool initialized_ = false;
	bool openingFramePending_ = false;
	std::string openingError_;
	bool preparing_ = false;
	bool progressiveEdit_ = false;
	bool persistent_ = false;
};
