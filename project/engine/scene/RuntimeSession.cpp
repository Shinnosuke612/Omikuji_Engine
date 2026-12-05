// 役割: Runtime専用のSceneDocument読込と遷移時の差し替えを実装する。
#include "RuntimeSession.h"
#include "SceneCatalog.h"

#include <utility>

bool RuntimeSession::Initialize(
	const std::string& sceneId,
	const std::string& sceneFilePath,
	const SceneCatalog* catalog
) {
	catalog_ = catalog;
	return LoadRuntimeScene(sceneId, sceneFilePath);
}

bool RuntimeSession::LoadRuntimeScene(
	const std::string& sceneId,
	const std::string& sceneFilePath
) {
	if (sceneId.empty() || sceneFilePath.empty()) {
		return false;
	}

	SceneDocument loadedDocument;
	if (!loadedDocument.Load(sceneFilePath)) {
		lastLoadError_ = loadedDocument.GetLastLoadError();
		return false;
	}
	if (loadedDocument.GetVisualReference()) {
		if (!catalog_) {
			lastLoadError_ = "Scene catalog is unavailable for the visual reference.";
			return false;
		}
		if (!PrepareSceneVisualReference(loadedDocument, *catalog_, lastLoadError_)) return false;
	}
	loadedDocument.MarkClean();
	*runtime_->document = std::move(loadedDocument);
	runtime_->sceneId = sceneId;
	runtime_->filePath = sceneFilePath;
	lastLoadError_.clear();
	return true;
}

void RuntimeSession::ExchangePreparedRuntime(std::unique_ptr<SceneRuntimeDocumentState>& state) noexcept {
	runtime_.swap(state);
	lastLoadError_.clear();
}
