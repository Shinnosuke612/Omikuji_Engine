// 役割: 水面屈折の前後関係を保ちながらParticle、Sprite、Lightningを描画する。
#include "SceneEffectRenderSystem.h"

#include "../rendering/SceneEnvironmentSystem.h"
#include "../rendering/SceneObjectSystem.h"
#include "../../../../engine/effect/GroundCrackRenderer.h"
#include "../../../../engine/effect/MovementBoundaryRenderer.h"
#include <utility>
#include "../../../../engine/3d/Camera.h"
#include "../../../../engine/effect/LightningRenderer.h"
#include "../../../../engine/particle/ParticleManager.h"
#include "../../../../engine/scene/SceneDocument.h"
#include "../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../engine/scene/SceneTransformResolver.h"

#include <algorithm>
#include <cmath>

namespace {
	using SceneEntityQuery::FindEnabledComponent;
	using SceneEntityQuery::IsEntityActiveInHierarchy;

	bool TryBuildWaterParticleDrawFilter(
		const SceneDocument& document,
		Camera* camera,
		ParticleManager::WaterDrawFilter& filter
	) {
		if (
			!camera ||
			!document.GetPostProcessSettings().waterRefractionEnabled
		) {
			return false;
		}

		const Vector3 cameraPosition = camera->GetTranslate();
		for (const SceneEntity& entity : document.GetEntities()) {
			if (!IsEntityActiveInHierarchy(document, entity)) {
				continue;
			}
			const SceneComponent* waterVolume =
				FindEnabledComponent(entity, "WaterVolume");
			if (!waterVolume) {
				continue;
			}

			const Transform transform =
				SceneTransformResolver::ResolveScene3DTransform(
					document,
					entity
				);
			const Vector3 center{
				transform.translate.x + waterVolume->waterOffset.x,
				transform.translate.y + waterVolume->waterOffset.y,
				transform.translate.z + waterVolume->waterOffset.z
			};
			const Vector3 halfSize{
				(std::max)(waterVolume->waterHalfSize.x, 0.001f),
				(std::max)(waterVolume->waterHalfSize.y, 0.001f),
				(std::max)(waterVolume->waterHalfSize.z, 0.001f)
			};
			if (
				std::abs(cameraPosition.x - center.x) <= halfSize.x &&
				std::abs(cameraPosition.y - center.y) <= halfSize.y &&
				std::abs(cameraPosition.z - center.z) <= halfSize.z
			) {
				return false;
			}

			filter.cameraPosition = cameraPosition;
			filter.waterCenter = center;
			filter.waterHalfSize = halfSize;
			return true;
		}

		return false;
	}
}

SceneEffectRenderSystem::SceneEffectRenderSystem() = default;

SceneEffectRenderSystem::~SceneEffectRenderSystem() {
	Finalize();
}

void SceneEffectRenderSystem::Initialize(DirectXCommon* dxCommon) {
	Finalize();
	if (!dxCommon) {
		return;
	}
	lightningRenderer_ = std::make_unique<LightningRenderer>();
	lightningRenderer_->Initialize(dxCommon);
	groundCrackRenderer_ = std::make_unique<GroundCrackRenderer>();
	groundCrackRenderer_->Initialize(dxCommon);
	boundaryRenderer_ = std::make_unique<MovementBoundaryRenderer>(dxCommon);
}

RuntimePrepareStep SceneEffectRenderSystem::StepPreparedBoundary(DirectXCommon& dx,
	const SceneRuntimePrepareBudget& budget, std::string& diagnostic) {
	if (!boundaryRenderer_) boundaryRenderer_ = std::make_unique<MovementBoundaryRenderer>(&dx);
	for (;;) {
		auto remaining = budget;
		const auto step = boundaryRenderer_->StepPrepared(remaining, diagnostic);
		if (step == RuntimePrepareStep::Ready) break;
		if (step != RuntimePrepareStep::Pending) return step;
		// 下位で同期処理の進捗がある場合だけ次の段階を実行する。
		if (remaining.maxItems == budget.maxItems &&
			remaining.maxResourceCreates == budget.maxResourceCreates &&
			remaining.maxCopyBytes == budget.maxCopyBytes) return step;
	}
	return RuntimePrepareStep::Ready;
}

RuntimePrepareStep SceneEffectRenderSystem::StepPreparedGroundCracks(DirectXCommon& dx,
	const SceneRuntimePrepareBudget& budget, std::string& diagnostic) {
	if (!groundCrackRenderer_) {
		auto renderer = std::make_unique<GroundCrackRenderer>();
		if (!renderer->BeginPrepared(dx, diagnostic)) return RuntimePrepareStep::Failed;
		groundCrackRenderer_ = std::move(renderer);
	}
	for (;;) {
		auto remaining = budget;
		const auto step = groundCrackRenderer_->StepPrepared(remaining, diagnostic);
		if (step == RuntimePrepareStep::Ready) break;
		if (step != RuntimePrepareStep::Pending) return step;
		// 下位で同期処理の進捗がある場合だけ次の段階を実行する。
		if (remaining.maxItems == budget.maxItems &&
			remaining.maxResourceCreates == budget.maxResourceCreates &&
			remaining.maxCopyBytes == budget.maxCopyBytes) return step;
	}
	return RuntimePrepareStep::Ready;
}

void SceneEffectRenderSystem::SetMovementBoundary(SceneMovementBoundsFrame frame) {
	boundaryFrame_ = std::move(frame);
}

void SceneEffectRenderSystem::BeginRenderFrame(uint64_t serial) {
	if (boundaryRenderer_) boundaryRenderer_->BeginFrame(serial);
}

void SceneEffectRenderSystem::Update(float deltaTime) {
	if (!lightningRenderer_) {
		// 候補経由のSceneでも、発生したひびの寿命を進める。
		if (groundCrackRenderer_) groundCrackRenderer_->Update(deltaTime);
		return;
	}

	ParticleManager::LightningEvent event{};
	while (ParticleManager::GetInstance()->ConsumeLightningEvent(event)) {
		LightningRenderer::Settings settings =
			lightningRenderer_->GetSettings();
		settings.start = event.start;
		settings.end = event.end;
		settings.coreColor = event.desc.coreColor;
		settings.branchColor = event.desc.branchColor;
		settings.jitter = event.desc.jitter;
		settings.branchLength = event.desc.branchLength;
		settings.branchProbability = event.desc.branchProbability;
		settings.thickness = event.desc.thickness;
		settings.duration = event.desc.duration;
		settings.segmentCount = event.desc.segmentCount;
		settings.seed = event.seed;
		lightningRenderer_->Trigger(settings);
	}
	lightningRenderer_->Update(deltaTime);
	if (groundCrackRenderer_) { groundCrackRenderer_->Update(deltaTime); }
}

void SceneEffectRenderSystem::SpawnGroundCracks(
	const std::vector<SceneGroundCrackSpawnRequest>& requests
) {
	if (!groundCrackRenderer_) { return; }
	for (const SceneGroundCrackSpawnRequest& request : requests) {
		groundCrackRenderer_->Spawn({
			request.position, request.normal, request.radius,
			request.primaryBranchCount, request.segmentsPerBranch,
			request.branchProbability, request.width, request.lifetime,
			request.surfaceOffset, request.seed
		});
	}
}

void SceneEffectRenderSystem::DrawScenePass(
	SceneDocument* document,
	Camera* camera,
	uint64_t skipEntityId,
	SceneEnvironmentSystem& environmentSystem,
	SceneObjectSystem& objectSystem,
	bool advanceGpuSimulation, bool drawSharedParticles, uint64_t componentGpuScene
) {
	// 通常構成では水面を先に描き、前景分離時は合成Passへ描画を遅延する。
	if (!deferForegroundEffects_ && document) {
		environmentSystem.DrawWaterSurfaces(
			*document,
			camera,
			skipEntityId
		);
	}

	if (lightningRenderer_) {
		lightningRenderer_->Draw(camera);
	}
	if (groundCrackRenderer_) { groundCrackRenderer_->Draw(camera); }
	if (boundaryRenderer_) boundaryRenderer_->Draw(camera, boundaryFrame_);

	if (deferForegroundEffects_) {
		if (drawSharedParticles) DrawParticles(document, camera, false, advanceGpuSimulation, componentGpuScene);
	} else {
		if (drawSharedParticles) DrawParticles(document, camera, true, advanceGpuSimulation, componentGpuScene);
		if (camera && document) {
			objectSystem.DrawSprites(*document, skipEntityId);
		}
	}
}

void SceneEffectRenderSystem::DrawForegroundPass(
	SceneDocument* document,
	Camera* camera,
	uint64_t skipEntityId,
	SceneEnvironmentSystem& environmentSystem,
	SceneObjectSystem& objectSystem,
	bool advanceGpuSimulation, bool drawSharedParticles, uint64_t componentGpuScene
) {
	if (!camera) {
		return;
	}

	if (deferForegroundEffects_ && document) {
		environmentSystem.DrawWaterSurfaces(
			*document,
			camera,
			skipEntityId
		);
	}
	if (drawSharedParticles) DrawParticles(document, camera, true, advanceGpuSimulation, componentGpuScene);
	if (document) {
		objectSystem.DrawSprites(*document, skipEntityId);
	}
}

void SceneEffectRenderSystem::DrawParticles(
	const SceneDocument* document,
	Camera* camera,
	bool foreground,
	bool advanceGpuSimulation, uint64_t componentGpuScene
) const {
	if (!camera) {
		return;
	}

	ParticleManager* particleManager = ParticleManager::GetInstance();
	ParticleManager::WaterDrawFilter filter{};
	if (
		deferForegroundEffects_ &&
		document &&
		TryBuildWaterParticleDrawFilter(*document, camera, filter)
	) {
		filter.mode = foreground
			? ParticleManager::WaterDrawMode::kForeground
			: ParticleManager::WaterDrawMode::kRefracted;
		particleManager->RefreshCpuParticleInstancesForCamera(camera, filter);
		particleManager->Draw(!foreground, advanceGpuSimulation);
		if (!foreground && componentGpuScene && document)
			particleManager->DrawComponentGpuFrame(componentGpuScene, document->GetContentGeneration(), camera);
		return;
	}

	if (foreground) {
		particleManager->RefreshCpuParticleInstancesForCamera(camera);
		particleManager->Draw(true, advanceGpuSimulation);
		if (componentGpuScene && document)
			particleManager->DrawComponentGpuFrame(componentGpuScene, document->GetContentGeneration(), camera);
	}
}

void SceneEffectRenderSystem::Finalize() {
	boundaryFrame_ = {};
	boundaryRenderer_.reset();
	if (groundCrackRenderer_) {
		groundCrackRenderer_->Finalize();
		groundCrackRenderer_.reset();
	}
	if (lightningRenderer_) {
		lightningRenderer_->Finalize();
		lightningRenderer_.reset();
	}
	deferForegroundEffects_ = false;
}
