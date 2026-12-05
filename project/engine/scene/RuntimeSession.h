// 役割: Runtime専用起動で単一の実行用SceneDocumentを所有する。
#pragma once

#include "SceneDocument.h"
#include "SceneExecutionContext.h"
#include "SceneRuntimeDocumentState.h"

class SceneCatalog;
class RuntimeSession final : public SceneExecutionContext {
public:
	bool Initialize(
		const std::string& sceneId,
		const std::string& sceneFilePath,
		const SceneCatalog* catalog = nullptr
	);
	bool LoadRuntimeScene(
		const std::string& sceneId,
		const std::string& sceneFilePath
	) override;

	void ExchangePreparedRuntime(std::unique_ptr<SceneRuntimeDocumentState>& state) noexcept override;
	SceneDocument& GetActiveDocument() override { return *runtime_->document; }
	const SceneDocument& GetActiveDocument() const override { return *runtime_->document; }
	const std::string& GetActiveSceneId() const override { return runtime_->sceneId; }
	const std::string& GetActiveSceneFilePath() const override {
		return runtime_->filePath;
	}
	const std::string& GetLastLoadError() const override { return lastLoadError_; }
	bool IsEditing() const override { return false; }
	bool IsPlaying() const override { return true; }
	bool IsPaused() const override { return false; }

private:
	const SceneCatalog* catalog_ = nullptr; // 実行中のプロジェクトの素材ルートを持つ。所有はBootstrapの呼出元。
	std::unique_ptr<SceneRuntimeDocumentState> runtime_ = std::unique_ptr<SceneRuntimeDocumentState>(
		new SceneRuntimeDocumentState{std::make_unique<SceneDocument>(), {}, {}});
	std::string lastLoadError_;
};
