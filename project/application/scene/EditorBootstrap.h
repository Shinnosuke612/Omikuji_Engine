// 役割: Editor起動に必要なSession、SceneManager、Sceneアセットサービスを構築する。
#pragma once

#include <memory>
#include <string>

class AbstractSceneFactory;
class EditorSession;
class SceneAssetService;
class SceneCatalog;
struct SceneDescriptor;
class SceneManager;
class SceneTemplateRegistry;

class EditorBootstrap final {
public:
	EditorBootstrap();
	~EditorBootstrap();

	bool Initialize(
		SceneCatalog* sceneCatalog,
		AbstractSceneFactory* sceneFactory,
		const SceneDescriptor& startScene,
		std::string& errorMessage
	);

	// 返すポインタは借用。各サービスの所有と破棄はBootstrapが担う。
	SceneManager* GetSceneManager() const { return sceneManager_.get(); }
	EditorSession* GetEditorSession() const { return editorSession_.get(); }
	SceneAssetService* GetSceneAssetService() const {
		return sceneAssetService_.get();
	}
	SceneTemplateRegistry* GetSceneTemplateRegistry() const {
		return sceneTemplateRegistry_.get();
	}

private:
	// 逆順破棄で、SceneManagerとAssetServiceが借りているSession・Registryを後まで残す。
	std::unique_ptr<EditorSession> editorSession_;
	std::unique_ptr<SceneTemplateRegistry> sceneTemplateRegistry_;
	std::unique_ptr<SceneAssetService> sceneAssetService_;
	std::unique_ptr<SceneManager> sceneManager_;
};
