// 役割: 実行プロファイルに対応するBaseScene派生クラスを生成する。
#pragma once

#include "../../engine/scene/AbstractSceneFactory.h"

class GameCameraPreferences;

class SceneFactory : public AbstractSceneFactory {
public:
	explicit SceneFactory(GameCameraPreferences& cameraPreferences) : cameraPreferences_(cameraPreferences) {}
	BaseScene* CreateScene(const std::string& runtimeProfile) override;

private:
	GameCameraPreferences& cameraPreferences_;
};
