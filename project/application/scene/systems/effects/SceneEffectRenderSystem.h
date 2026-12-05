// 役割: SceneのLightningと水面前後に分かれるEffect描画を管理する。
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "SceneRuntimeEffectSystem.h"
#include "../../../../engine/scene/SceneMovementBounds.h"
#include "../../../../engine/scene/SceneRuntimePreparation.h"

class Camera;
class DirectXCommon;
class LightningRenderer;
class GroundCrackRenderer;
class MovementBoundaryRenderer;
class SceneDocument;
class SceneEnvironmentSystem;
class SceneObjectSystem;

// Lightning/GroundCrack Rendererを所有し、共有ParticleManagerとSpriteの描画順を調停する。
// deferForegroundEffects_は水面屈折の前後へEffectを分けるための一時的な描画契約。
class SceneEffectRenderSystem {
public:
	SceneEffectRenderSystem();
	~SceneEffectRenderSystem();

	void Initialize(DirectXCommon* dxCommon);
	RuntimePrepareStep StepPreparedBoundary(DirectXCommon&, const SceneRuntimePrepareBudget&, std::string&);
	// 候補所有のRendererだけを進める。Ready前にSpawn/Drawへ出さない。
	RuntimePrepareStep StepPreparedGroundCracks(DirectXCommon&, const SceneRuntimePrepareBudget&, std::string&);
	void Update(float deltaTime);
	// Runtimeが確定した値を所有する。Drawでは位置や表示濃度を再評価しない。
	void SetMovementBoundary(SceneMovementBoundsFrame frame);
	void BeginRenderFrame(uint64_t serial);
	void SpawnGroundCracks(const std::vector<SceneGroundCrackSpawnRequest>& requests);
	void SetDeferForegroundEffects(bool defer) {
		deferForegroundEffects_ = defer;
	}
	// 保持条件は描画する各Viewから渡す。水面前後のPassでも同じ条件をGPU粒子へ届ける。
	// componentGpuSceneは主画面のScene識別。Gameの主画面記録区間だけ専用実体を描く。
	void DrawScenePass(
		SceneDocument* document,
		Camera* camera,
		uint64_t skipEntityId,
		SceneEnvironmentSystem& environmentSystem,
		SceneObjectSystem& objectSystem,
		bool advanceGpuSimulation = true, bool drawSharedParticles = true, uint64_t componentGpuScene = 0
	);
	void DrawForegroundPass(
		SceneDocument* document,
		Camera* camera,
		uint64_t skipEntityId,
		SceneEnvironmentSystem& environmentSystem,
		SceneObjectSystem& objectSystem,
		bool advanceGpuSimulation = true, bool drawSharedParticles = true, uint64_t componentGpuScene = 0
	);
	void Finalize();

private:
	void DrawParticles(
		const SceneDocument* document,
		Camera* camera,
		bool foreground,
		bool advanceGpuSimulation, uint64_t componentGpuScene
	) const;

	std::unique_ptr<LightningRenderer> lightningRenderer_;
	std::unique_ptr<GroundCrackRenderer> groundCrackRenderer_;
	std::unique_ptr<MovementBoundaryRenderer> boundaryRenderer_;
	SceneMovementBoundsFrame boundaryFrame_;
	bool deferForegroundEffects_ = false;
};
