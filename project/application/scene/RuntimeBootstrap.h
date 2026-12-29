// 役割: Editorを生成せずRuntime専用SessionとSceneManagerを構築する。
#pragma once

#include <memory>
#include <string>

class AbstractSceneFactory;
class RuntimeSession;
class SceneCatalog;
struct SceneDescriptor;
class SceneManager;

class RuntimeBootstrap final {
public:
	RuntimeBootstrap();
	~RuntimeBootstrap();

	bool Initialize(
		SceneCatalog* sceneCatalog,
		AbstractSceneFactory* sceneFactory,
		const SceneDescriptor& startScene,
		std::string& errorMessage
	);

	SceneManager* GetSceneManager() const { return sceneManager_.get(); }
	RuntimeSession* GetRuntimeSession() const { return runtimeSession_.get(); }

private:
	// ManagerはSessionを借りる。逆順で破棄されるよう、Sessionを先に宣言する。
	std::unique_ptr<RuntimeSession> runtimeSession_;
	std::unique_ptr<SceneManager> sceneManager_;
};
