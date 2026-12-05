// 役割: Runtime Sceneのパーティクル状態、更新、Editor操作を管理する。
#pragma once

#include <string>

class Camera;
class ParticleEmitter;

// Scene固有Emitterを所有し、GPU粒子本体は共有ParticleManagerへ委譲する。
class SceneParticleSystem {
public:
	~SceneParticleSystem();

	void Initialize(Camera* camera);
	void Update(const std::string& sceneId, bool editing);
	void DrawEditor(const std::string& sceneId);
	void Finalize();

private:
	ParticleEmitter* primaryEmitter_ = nullptr;
	ParticleEmitter* secondaryEmitter_ = nullptr;
};
