// 役割: Scene固有パーティクルの初期化、更新、Editor操作、破棄を実装する。
#include "SceneParticleSystem.h"

#include "../../../../engine/base/ImGuiManager.h"
#include "../../../../engine/io/Input.h"
#include "../../../../engine/particle/ParticleEffectResource.h"
#include "../../../../engine/particle/ParticleEmitter.h"
#include "../../../../engine/particle/ParticleManager.h"

namespace {
	constexpr const char* kPrimaryEffectPath =
		"resources/particles/core_burst.json";
	constexpr const char* kSecondaryEffectPath =
		"resources/particles/ring_burst.json";
}

SceneParticleSystem::~SceneParticleSystem() {
	Finalize();
}

void SceneParticleSystem::Initialize(Camera* camera) {
	Finalize();
	ParticleManager* particleManager = ParticleManager::GetInstance();
	particleManager->SetCamera(camera);
	particleManager->SetGpuParticleEnabled(true);

	ParticleEffectDesc effect;
	if (ParticleEffectResource::Load(kPrimaryEffectPath, effect)) {
		primaryEmitter_ = ParticleEffectResource::CreateEmitter(effect);
	}
	if (ParticleEffectResource::Load(kSecondaryEffectPath, effect)) {
		secondaryEmitter_ = ParticleEffectResource::CreateEmitter(effect);
	}
}

void SceneParticleSystem::Update(
	const std::string& sceneId,
	bool editing
) {
	Input* input = Input::GetInstance();
	const auto* imgui = ImGuiManager::GetInstance();
	// 専用タブで入力している間は、旧Scene側の素材切替を発火させない。
	if (editing && (!imgui || !imgui->IsParticleEditInputFocused()) && input && input->TriggerKey(DIK_SPACE)) {
		ParticleManager::GetInstance()->CycleSceneParticleAssets(sceneId);
	}
	auto* particles = ParticleManager::GetInstance();
	constexpr float kNormalParticleStep = 1.0f / 60.0f;
	const float step = editing ? kNormalParticleStep : particles->GetGameplayParticleStep(kNormalParticleStep);
	if (primaryEmitter_) {
		primaryEmitter_->Update(step);
	}
	if (secondaryEmitter_) {
		secondaryEmitter_->Update(step);
	}
	particles->UpdateSceneParticles(sceneId);
}

void SceneParticleSystem::DrawEditor(const std::string& sceneId) {
#if defined(_DEBUG) || defined(DEVELOPMENT)
	// 素材の下書きと専用PreviewはEditorの画面側で管理する。
	ParticleManager::GetInstance()->DrawSceneParticleImGui(
		sceneId,
		"Scene Particles"
	);
#else
	(void)sceneId;
#endif
}

void SceneParticleSystem::Finalize() {
	delete primaryEmitter_;
	primaryEmitter_ = nullptr;
	delete secondaryEmitter_;
	secondaryEmitter_ = nullptr;
}
