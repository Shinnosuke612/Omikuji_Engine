// 役割: EnvironmentとWaterVolume Componentを実行時の環境描画へ反映する。
#include "SceneEnvironmentSystem.h"

#include "../../../../engine/2d/TextureManager.h"
#include "../../../../engine/3d/Camera.h"
#include "../../../../engine/3d/Object3d.h"
#include "../../../../engine/3d/Object3dCommon.h"
#include "../../../../engine/3d/Skybox.h"
#include "../../../../engine/effect/WaterSurfaceRenderer.h"
#include "../../../../engine/scene/SceneDocument.h"
#include "../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../engine/scene/SceneTransformResolver.h"
#include "../../../../engine/utility/EditableResourcePath.h"
#include "../../../../engine/utility/StringUtility.h"

#include <algorithm>
#include <filesystem>
#include <utility>

namespace {
	float ResolveReflectionIntensity(
		const SceneComponent* meshRenderer,
		float environmentDefault
	) {
		if (
			meshRenderer &&
			meshRenderer->meshEnvironmentReflectionOverride
		) {
			return std::clamp(
				meshRenderer->meshEnvironmentReflectionIntensity,
				0.0f,
				1.0f
			);
		}
		return std::clamp(environmentDefault, 0.0f, 1.0f);
	}
}

SceneEnvironmentSystem::SceneEnvironmentSystem() = default;

SceneEnvironmentSystem::~SceneEnvironmentSystem() {
	Finalize();
}

void SceneEnvironmentSystem::Initialize(DirectXCommon* dxCommon) {
	Finalize();
	waterSurfaceRenderer_ = std::make_unique<WaterSurfaceRenderer>();
	waterSurfaceRenderer_->Initialize(dxCommon);
}

RuntimePrepareStep SceneEnvironmentSystem::StepPreparedSkybox(const SceneDocument& document, Camera& camera,
	const std::vector<SceneRuntimeObjectBinding>& bindings, const SceneRuntimePrepareBudget& budget, std::string& error) {
	const SceneComponent* environment = nullptr;
	for (const auto& entity : document.GetEntities()) {
		if (!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
		environment = SceneEntityQuery::FindEnabledComponent(entity, "Environment");
		if (environment) break;
	}
	if (!environment || !environment->environmentSkyboxEnabled) return RuntimePrepareStep::Ready;
	if (!skybox_) {
		if (!preparingSkybox_) {
			const auto requested = StringUtility::ToPath(environment->environmentSkyboxPath.empty() ?
				"resources/rostock_laage_airport_4k.dds" : environment->environmentSkyboxPath);
			environmentSourcePath_ = StringUtility::ToUtf8(requested.is_absolute() ?
				EditableResourcePath::ToProjectRelative(requested) : requested);
			auto extension = requested.extension().wstring();
			const bool hdr = CompareStringOrdinal(extension.c_str(), -1, L".hdr", -1, TRUE) == CSTR_EQUAL;
			environmentMapPath_ = hdr ? TextureManager::MakeEnvironmentTextureKey(environmentSourcePath_) : environmentSourcePath_;
			auto skybox = std::make_unique<Skybox>();
			if (!skybox->BeginPreparedInitialize(*Object3dCommon::GetInstance(), camera, environmentMapPath_, error)) {
				return RuntimePrepareStep::Failed;
			}
			preparingSkybox_ = std::move(skybox);
		}
		for (;;) {
			auto remaining = budget;
			const auto result = preparingSkybox_->StepPreparedInitialize(remaining, error);
			if (result == RuntimePrepareStep::Ready) break;
			if (result != RuntimePrepareStep::Pending) return result;
			// 下位で同期処理の進捗がある場合だけ次の段階を実行する。
			if (remaining.maxItems == budget.maxItems &&
				remaining.maxResourceCreates == budget.maxResourceCreates &&
				remaining.maxCopyBytes == budget.maxCopyBytes) return result;
		}
		const float intensity = (std::max)(0.0f, environment->environmentSkyboxIntensity);
		preparingSkybox_->SetScale({100.0f, 100.0f, 100.0f});
		preparingSkybox_->SetColor({intensity, intensity, intensity, 1.0f});
		skybox_ = std::move(preparingSkybox_);
		reflectionIntensity_ = std::clamp(environment->environmentReflectionIntensity, 0.0f, 1.0f);
	}
	if (preparedBindingCursor_ == bindings.size()) return RuntimePrepareStep::Ready;
	if (!budget.maxItems) return RuntimePrepareStep::Pending;
	// bindingのカーソルが必ず進むため、cache済みcubemapの適用を一括で終える。
	while (preparedBindingCursor_ < bindings.size()) {
		const auto& binding = bindings[preparedBindingCursor_++];
		if (binding.entity && binding.object) {
			const bool monitor = SceneEntityQuery::HasComponent(*binding.entity, "MonitorRenderer");
			const auto* mesh = SceneEntityQuery::FindEnabledComponent(*binding.entity, "MeshRenderer");
			if (!binding.object->TrySetPreparedEnvironmentMap(environmentMapPath_,
				monitor ? 0.0f : ResolveReflectionIntensity(mesh, reflectionIntensity_))) {
				error = "Prepared environment cubemap is unavailable: " + environmentMapPath_;
				return RuntimePrepareStep::Failed;
			}
			if (monitor) binding.object->SetEnableLighting(false);
		}
	}
	return RuntimePrepareStep::Ready;
}

void SceneEnvironmentSystem::SyncProgressiveEditSkybox(const SceneDocument& document) {
	if (editSkyboxGeneration_ != document.GetContentGeneration()) {
		editSkyboxGeneration_ = document.GetContentGeneration();
		preparingSkybox_.reset();
		failedEditSkybox_.clear();
	}
	const SceneComponent* environment = nullptr;
	for (const auto& entity : document.GetEntities()) {
		if (!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
		environment = SceneEntityQuery::FindEnabledComponent(entity, "Environment");
		if (environment) break;
	}
	std::string key;
	if (environment && environment->environmentSkyboxEnabled) {
		const auto path = StringUtility::ToPath(environment->environmentSkyboxPath.empty() ?
			"resources/rostock_laage_airport_4k.dds" : environment->environmentSkyboxPath);
		key = StringUtility::ToUtf8(path.is_absolute() ? EditableResourcePath::ToProjectRelative(path) : path);
		const auto extension = path.extension().wstring();
		if (CompareStringOrdinal(extension.c_str(), -1, L".hdr", -1, TRUE) == CSTR_EQUAL)
			key = TextureManager::MakeEnvironmentTextureKey(key);
	}
	if (key != environmentMapPath_) {
		skybox_.reset();
		preparingSkybox_.reset();
		failedEditSkybox_.clear();
		environmentMapPath_ = std::move(key);
	}
	reflectionIntensity_ = environment ? std::clamp(environment->environmentReflectionIntensity, 0.0f, 1.0f) : 0.0f;
	if (skybox_ && environment) {
		const auto intensity = (std::max)(0.0f, environment->environmentSkyboxIntensity);
		skybox_->SetColor({intensity, intensity, intensity, 1.0f});
	}
}

void SceneEnvironmentSystem::ApplyProgressiveEditReflections(const std::vector<SceneRuntimeObjectBinding>& bindings) const {
	auto* textures = TextureManager::GetInstance();
	const bool publishedCube = !environmentMapPath_.empty() && textures->HasTexture(environmentMapPath_) &&
		textures->GetSrvHandleGPU(environmentMapPath_).ptr && textures->GetMetaData(environmentMapPath_).IsCubemap();
	for (const auto& binding : bindings) {
		if (!binding.entity || !binding.object) continue;
		const auto* mesh = SceneEntityQuery::FindEnabledComponent(*binding.entity, "MeshRenderer");
		const bool monitor = SceneEntityQuery::HasComponent(*binding.entity, "MonitorRenderer");
		if (!publishedCube || monitor) {
			binding.object->SetEnvironmentCoefficient(0.0f);
			continue;
		}
		const auto intensity = ResolveReflectionIntensity(mesh, reflectionIntensity_);
		if (!binding.object->TrySetPreparedEnvironmentMap(environmentMapPath_, intensity)) {
			// スキンの通常Objectにも、mainで公開確認済みの同じキーを設定する。
			binding.object->SetEnvironmentMap(environmentMapPath_, intensity);
		}
	}
}

RuntimePrepareStep SceneEnvironmentSystem::StepProgressiveEditSkybox(Camera& camera,
	SceneRuntimePrepareBudget& budget, std::string& error) {
	using Step = RuntimePrepareStep;
	if (environmentMapPath_.empty() || skybox_ || failedEditSkybox_ == environmentMapPath_) return Step::Ready;
	auto* textures = TextureManager::GetInstance();
	if (!textures->HasTexture(environmentMapPath_)) return Step::WaitingForAssets;
	if (!preparingSkybox_) {
		auto skybox = std::make_unique<Skybox>();
		if (!skybox->BeginPreparedInitialize(*Object3dCommon::GetInstance(), camera, environmentMapPath_, error)) {
			failedEditSkybox_ = environmentMapPath_;
			return Step::Failed;
		}
		preparingSkybox_ = std::move(skybox);
		return Step::Progress;
	}
	const auto step = preparingSkybox_->StepPreparedInitialize(budget, error);
	if (step == Step::Ready) {
		preparingSkybox_->SetScale({100.0f, 100.0f, 100.0f});
		skybox_ = std::move(preparingSkybox_);
		return Step::Progress;
	}
	if (step == Step::Failed || step == Step::Unsupported) {
		failedEditSkybox_ = environmentMapPath_;
		preparingSkybox_.reset();
	}
	return step;
}

void SceneEnvironmentSystem::PrepareProgressiveEditWater(const SceneDocument& document, DirectXCommon* dx) {
	if (waterSurfaceRenderer_ || !dx) return;
	for (const auto& entity : document.GetEntities()) {
		if (!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
		const auto* water = SceneEntityQuery::FindEnabledComponent(entity, "WaterVolume");
		if (!water || !water->waterSurfaceEnabled) continue;
		auto renderer = std::make_unique<WaterSurfaceRenderer>();
		renderer->Initialize(dx);
		waterSurfaceRenderer_ = std::move(renderer);
		return;
	}
}

void SceneEnvironmentSystem::Sync(
	const SceneDocument* document,
	const std::vector<SceneRuntimeObjectBinding>& bindings
) {
	const SceneComponent* environment = nullptr;
	if (document) {
		for (const SceneEntity& entity : document->GetEntities()) {
			if (!SceneEntityQuery::IsEntityActiveInHierarchy(*document, entity)) {
				continue;
			}
			environment =
				SceneEntityQuery::FindEnabledComponent(entity, "Environment");
			if (environment) {
				break;
			}
		}
	}

	bool skyboxEnabled = false;
	std::string requestedPath;
	float skyboxIntensity = 1.0f;
	float requestedReflectionIntensity = 0.3f;
	if (environment) {
		skyboxEnabled = environment->environmentSkyboxEnabled;
		requestedPath = environment->environmentSkyboxPath.empty()
			? "resources/rostock_laage_airport_4k.dds"
			: environment->environmentSkyboxPath;
		skyboxIntensity =
			(std::max)(0.0f, environment->environmentSkyboxIntensity);
		requestedReflectionIntensity = std::clamp(
			environment->environmentReflectionIntensity,
			0.0f,
			1.0f
		);
	}

	std::string texturePath;
	if (skyboxEnabled && !requestedPath.empty()) {
		const std::filesystem::path requestedFilePath =
			StringUtility::ToPath(requestedPath);
		texturePath = requestedFilePath.is_absolute()
			? StringUtility::ToUtf8(
				EditableResourcePath::ToProjectRelative(requestedFilePath)
			)
			: requestedPath;
	}

	if (!skyboxEnabled || texturePath.empty()) {
		skybox_.reset();
		environmentSourcePath_.clear();
		environmentMapPath_.clear();
		reflectionIntensity_ = 0.0f;
	} else if (texturePath != environmentSourcePath_) {
		std::string runtimeTextureKey;
		if (TextureManager::GetInstance()->LoadEnvironmentTexture(texturePath, runtimeTextureKey)) {
			// 変換/登録に成功したkeyだけをSkyboxとObjectへ同時に反映する。
			auto skybox = std::make_unique<Skybox>();
			skybox->Initialize(Object3dCommon::GetInstance(), runtimeTextureKey);
			skybox->SetScale({ 100.0f, 100.0f, 100.0f });
			skybox_ = std::move(skybox);
			environmentSourcePath_ = texturePath;
			environmentMapPath_ = runtimeTextureKey;
			reflectionIntensity_ = requestedReflectionIntensity;
		}
	} else {
		reflectionIntensity_ = requestedReflectionIntensity;
	}

	if (skybox_) {
		skybox_->SetColor({
			skyboxIntensity,
			skyboxIntensity,
			skyboxIntensity,
			1.0f
		});
	}

	// ObjectはEditor操作で再生成されるため、反射設定は現在のbindingsへ毎回適用する。
	for (const SceneRuntimeObjectBinding& binding : bindings) {
		if (!binding.entity || !binding.object) {
			continue;
		}
		const SceneComponent* meshRenderer =
			SceneEntityQuery::FindEnabledComponent(
				*binding.entity,
				"MeshRenderer"
			);
		const bool monitorSurface =
			SceneEntityQuery::HasComponent(*binding.entity, "MonitorRenderer");
		if (environmentMapPath_.empty()) {
			// Drawは反射0でもSRVを参照するため、既存の有効keyへ空keyを上書きしない。
			binding.object->SetEnvironmentCoefficient(0.0f);
		} else {
			binding.object->SetEnvironmentMap(
				environmentMapPath_,
				monitorSurface
					? 0.0f
					: ResolveReflectionIntensity(
						meshRenderer,
						reflectionIntensity_
					)
			);
		}
		if (monitorSurface) {
			binding.object->SetEnableLighting(false);
		}
	}
}

bool SceneEnvironmentSystem::TryGetWaterTime(const SceneDocument& document, float& out) const {
	if (!waterSurfaceRenderer_) return false;
	for (const auto& entity : document.GetEntities()) {
		const auto* water = SceneEntityQuery::FindEnabledComponent(entity, "WaterVolume");
		if (water && water->waterSurfaceEnabled && SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) {
			out = waterSurfaceRenderer_->GetTime(); return true;
		}
	}
	return false;
}

void SceneEnvironmentSystem::Update(float deltaTime) {
	if (waterSurfaceRenderer_) {
		waterSurfaceRenderer_->Update(deltaTime);
	}
}

void SceneEnvironmentSystem::ApplyRenderCamera(Camera* camera) {
	if (skybox_) {
		skybox_->SetCamera(camera);
		skybox_->Update();
	}
}

void SceneEnvironmentSystem::DrawSkybox() {
	if (skybox_) {
		skybox_->Draw();
	}
}

void SceneEnvironmentSystem::DrawWaterSurfaces(
	const SceneDocument& document,
	Camera* camera,
	uint64_t skipEntityId
) {
	if (!waterSurfaceRenderer_ || !camera) {
		return;
	}

	for (const SceneEntity& entity : document.GetEntities()) {
		if (
			entity.id == skipEntityId ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)
		) {
			continue;
		}
		const SceneComponent* waterVolume =
			SceneEntityQuery::FindEnabledComponent(entity, "WaterVolume");
		if (!waterVolume) {
			continue;
		}

		const Transform transform =
			SceneTransformResolver::ResolveScene3DTransform(document, entity);
		const Vector3 center{
			transform.translate.x + waterVolume->waterOffset.x,
			transform.translate.y + waterVolume->waterOffset.y,
			transform.translate.z + waterVolume->waterOffset.z
		};
		const Vector3 halfSize{
			(std::max)(waterVolume->waterHalfSize.x, 0.05f),
			(std::max)(waterVolume->waterHalfSize.y, 0.05f),
			(std::max)(waterVolume->waterHalfSize.z, 0.05f)
		};

		WaterSurfaceRenderer::Settings settings{};
		settings.enabled = waterVolume->waterSurfaceEnabled;
		settings.baseColor = waterVolume->waterSurfaceBaseColor;
		settings.highlightColor = waterVolume->waterSurfaceHighlightColor;
		settings.alpha = waterVolume->waterSurfaceAlpha;
		settings.waveScale = waterVolume->waterSurfaceWaveScale;
		settings.normalStrength = waterVolume->waterSurfaceNormalStrength;
		settings.fresnelPower = waterVolume->waterSurfaceFresnelPower;
		waterSurfaceRenderer_->Draw(camera, center, halfSize, settings);
	}
}

void SceneEnvironmentSystem::DrawEditor(SceneDocument& document) {
	const auto generatedSkybox = starFieldGenerator_.DrawImGui("Environment");
	if (
		!generatedSkybox ||
		!TextureManager::GetInstance()->ReloadTexture(*generatedSkybox)
	) {
		return;
	}

	SceneComponent* targetEnvironment = nullptr;
	for (SceneEntity& entity : document.GetEntities()) {
		SceneComponent* environment =
			SceneEntityQuery::FindComponent(entity, "Environment");
		if (environment) {
			targetEnvironment = environment;
			break;
		}
	}
	if (!targetEnvironment) {
		SceneEntity& entity = document.CreateEntity("Environment");
		document.AddComponent(entity.id, "Environment");
		targetEnvironment = &entity.components.back();
	}
	targetEnvironment->environmentSkyboxEnabled = true;
	targetEnvironment->environmentSkyboxPath =
		StringUtility::ToUtf8(EditableResourcePath::ToProjectRelative(
			StringUtility::ToPath(*generatedSkybox)
		));
	document.MarkDirty();
}

void SceneEnvironmentSystem::Finalize() {
	preparingSkybox_.reset();
	preparedBindingCursor_ = 0;
	failedEditSkybox_.clear();
	editSkyboxGeneration_ = 0;
	if (waterSurfaceRenderer_) {
		waterSurfaceRenderer_->Finalize();
		waterSurfaceRenderer_.reset();
	}
	skybox_.reset();
	environmentSourcePath_.clear();
	environmentMapPath_.clear();
	reflectionIntensity_ = 0.3f;
}

SceneEnvironmentSystem::ReplaySnapshot SceneEnvironmentSystem::CaptureReplayEnvironment(const SceneDocument& document) const {
    ReplaySnapshot result;
    if (skybox_) { result.skyboxKey = skybox_->GetTextureKey(); result.skyboxColor = skybox_->GetColor(); }
    if (!waterSurfaceRenderer_) return result;
    for (const auto& entity : document.GetEntities()) {
        const auto* water = SceneEntityQuery::FindEnabledComponent(entity, "WaterVolume");
        if (!water || !water->waterSurfaceEnabled || !SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
        const auto transform = SceneTransformResolver::ResolveScene3DTransform(document, entity);
        ReplayWater value;
        value.center = {transform.translate.x+water->waterOffset.x, transform.translate.y+water->waterOffset.y, transform.translate.z+water->waterOffset.z};
        value.halfSize = {(std::max)(water->waterHalfSize.x,0.05f), (std::max)(water->waterHalfSize.y,0.05f), (std::max)(water->waterHalfSize.z,0.05f)};
        value.settings.baseColor = water->waterSurfaceBaseColor;
        value.settings.highlightColor = water->waterSurfaceHighlightColor;
        value.settings.alpha = water->waterSurfaceAlpha;
        value.settings.waveScale = water->waterSurfaceWaveScale;
        value.settings.normalStrength = water->waterSurfaceNormalStrength;
        value.settings.fresnelPower = water->waterSurfaceFresnelPower;
        result.waters.push_back(value);
    }
    return result;
}
