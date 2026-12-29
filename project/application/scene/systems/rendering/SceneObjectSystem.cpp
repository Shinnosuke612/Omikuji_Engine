// 役割: 描画ComponentをObject3d/Spriteへ反映し、実行時の所有関係を管理する。
#include "SceneObjectSystem.h"
#include "../../../../engine/utility/Logger.h"
#include "../gameplay/combat/SceneAttackRunnerSystem.h"
#include "../../../../engine/scene/SceneReplayPresentation.h"
#include "../replay/SceneReplayHistorySystem.h"
#include <limits>

#if defined(DEVELOPMENT)
#include "../camera/SceneCameraSystem.h"
#endif
#include "../physics/ScenePhysicsSystem.h"
#include "../../../../engine/2d/Sprite.h"
#include "../../../../engine/base/SceneRenderTarget.h"
#include "../../../../engine/2d/SpriteCommon.h"
#include "../../../../engine/2d/TextureManager.h"
#include "../../../../engine/3d/Camera.h"
#include "../../../../engine/3d/ModelManager.h"
#include "../../../../engine/3d/Model.h"
#include "../../../../engine/3d/ModelFracture.h"
#include "../../../../engine/3d/Object3d.h"
#include "../../../../engine/3d/Object3dCommon.h"
#include "../../../../engine/agent/AgentSettingsResolver.h"
#include "../../../../engine/math/Math.h"
#include "../../../../engine/scene/SceneDocument.h"
#include "../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../engine/scene/SceneTransformResolver.h"
#include "../../../../engine/scene/SceneUILayout.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <functional>
#if defined(DEVELOPMENT)
#include <format>
#endif
#include <new>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace {
	using AgentSettingsResolver::ResolveAgentBehaviorSettings;
	using SceneEntityQuery::FindEnabledComponent;
	using SceneEntityQuery::HasComponent;
	using SceneEntityQuery::IsEntityActiveInHierarchy;
	using SceneTransformResolver::ResolveScene2DTransform;

#if defined(DEVELOPMENT)
	// TEMP: 路地裏のロード比較後に撤去する。Stepの外で予算待ちした時間は作業量へ含めない。
	struct AlleyObjectWork {
		using Clock = std::chrono::steady_clock;
		SceneAlleyObjectTiming* timing = nullptr;
		Clock::time_point start{};
		bool local, ready;

		AlleyObjectWork(const SceneRuntimePrepareBudget& budget, uint64_t entity, bool localWork, bool marksReady = false)
			: local(localWork), ready(marksReady) {
			if (!budget.alleyObjectTimings) return;
			const auto found = budget.alleyObjectTimings->find(entity);
			if (found == budget.alleyObjectTimings->end()) return;
			timing = &found->second;
			start = Clock::now();
			if (timing->started == Clock::time_point{}) timing->started = start;
		}
		~AlleyObjectWork() {
			if (!timing) return;
			const auto end = Clock::now();
			(local ? timing->localWork : timing->bindingWork) += end - start;
			if (ready) timing->ready = end;
		}
	};
#endif

	std::string BuildMaterialOverrideSignature(
		const std::vector<SceneMeshMaterialOverride>& overrides
	) {
		std::ostringstream stream;
		for (const SceneMeshMaterialOverride& override : overrides) {
			stream << override.materialName << '|'
				<< override.enabled << '|'
				<< override.colorOverrideEnabled << '|'
				<< override.color.x << ',' << override.color.y << ','
				<< override.color.z << ',' << override.color.w << '|'
				<< override.texturePath << ';';
		}
		return stream.str();
	}

	std::vector<Object3d::MaterialOverride> BuildObjectMaterialOverrides(
		const std::vector<SceneMeshMaterialOverride>& overrides
	) {
		std::vector<Object3d::MaterialOverride> result;
		result.reserve(overrides.size());
		for (const auto& value : overrides) {
			result.push_back({value.materialName, value.enabled, value.colorOverrideEnabled,
				value.color, value.texturePath});
		}
		return result;
	}

	void SyncModelLocalTransform(const SceneDocument& document, const SceneEntity& entity, Object3d& object) {
		auto& transform = object.GetTransform();
		const auto local = SceneTransformResolver::ResolveVisualLocalTransform(document, entity);
		transform.scale = local.scale;
		transform.rotate = MakeEulerFromQuaternion(local.rotate);
		transform.translate = local.translate;
		transform.useQuaternionRotation = true;
		transform.quaternionRotate = local.rotate;
	}

	Object3dCommon::CullMode ToObjectCullMode(const std::string& cullMode) {
		if (cullMode == "None") {
			return Object3dCommon::CullMode::kNone;
		}
		if (cullMode == "Front") {
			return Object3dCommon::CullMode::kFront;
		}
		return Object3dCommon::CullMode::kBack;
	}
}

// 原本内のIDはこの描画群の中だけで有効。タイトル本体のIDと同じ値でもよい。
struct SceneObjectSystem::VisualBackground {
	std::shared_ptr<const SceneDocument> source;
	std::unique_ptr<SceneDocument> document;
	SceneObjectSystem objects;
	std::vector<SceneRuntimeObjectBinding> reflectionBindings;
	std::string failure;
	bool ready = false;
#if defined(DEVELOPMENT)
	// 原本IDは別Sceneにも存在するため、この背景インスタンスの作業だけを集計する。
	std::unordered_map<uint64_t, SceneAlleyObjectTiming> placements;
	std::unordered_map<uint64_t, std::chrono::steady_clock::duration> modelLoads;
	bool synchronous = false;

	void ReportPlacements() const {
		using std::chrono::duration_cast;
		using std::chrono::microseconds;
		try {
			for (const auto& entity : document->GetEntities()) {
				const auto& timing = placements.at(entity.id);
				const auto load = modelLoads.find(entity.id);
				const auto modelTime = load == modelLoads.end() ? std::chrono::steady_clock::duration{} : load->second;
				const auto* mesh = FindEnabledComponent(entity, "MeshRenderer");
				// 同期Objectの初期化・材質差替に伴う画像取得は配置側に含む。モデル読込は別列。
				Logger::TryEnqueueUploadTrace(std::format("[TitlePlacement] route={} entity={} kind={} authoring_path=\"{}\" placement_host_us={} model_load_call_host_us={}\n",
					synchronous ? "sync" : "staged", entity.id, mesh ? "model" : "transform", mesh ? mesh->modelPath : "",
					duration_cast<microseconds>(timing.localWork + timing.bindingWork - modelTime).count(),
					duration_cast<microseconds>(modelTime).count()));
			}
		} catch (...) { Logger::NoteUploadTraceDrop(); }
	}
#endif
};

SceneObjectSystem::VisualBackground* SceneObjectSystem::ResolveVisualBackground(const SceneDocument& document) {
	auto source = document.GetResolvedVisualBackground();
	if (!source) {
		visualBackground_.reset();
		return nullptr;
	}
	if (!visualBackground_ || visualBackground_->source != source) {
		auto next = std::make_unique<VisualBackground>();
		next->document = source->CloneForRuntimeDetach();
		next->source = std::move(source);
#if defined(DEVELOPMENT)
		for (const auto& entity : next->document->GetEntities()) next->placements.try_emplace(entity.id);
#endif
		visualBackground_ = std::move(next);
	}
	return visualBackground_.get();
}

bool SceneObjectSystem::IsVisualBackgroundReady(const SceneDocument& document, std::string& diagnostic) const {
	diagnostic.clear();
	const auto& source = document.GetResolvedVisualBackground();
	if (!source) {
		if (!document.GetVisualReference()) return true;
		diagnostic = "Title scenery: the referenced source has not been resolved.";
		return false;
	}
	if (!visualBackground_ || visualBackground_->source != source) return false;
	diagnostic = visualBackground_->failure;
	return visualBackground_->ready;
}

const std::vector<SceneRuntimeObjectBinding>& SceneObjectSystem::VisualBackgroundRenderBindings() const {
	static const std::vector<SceneRuntimeObjectBinding> empty;
	return visualBackground_ && visualBackground_->ready ? visualBackground_->reflectionBindings : empty;
}

void SceneObjectSystem::FinishVisualBackground(VisualBackground& background) {
	auto& textures = *TextureManager::GetInstance();
	const auto published = [&](const std::string& key) {
		return textures.HasTexture(key) && textures.GetSrvHandleGPU(key).ptr;
	};
	constexpr auto environment = "resources/rostock_laage_airport_4k.dds";
	if (!published(environment) || !textures.GetMetaData(environment).IsCubemap()) {
		background.failure = "Referenced scenery requires a published environment cube.";
		return;
	}
	for (const auto& entity : background.document->GetEntities()) {
		const auto* mesh = FindEnabledComponent(entity, "MeshRenderer");
		if (!mesh || !IsEntityActiveInHierarchy(*background.document, entity)) continue;
		const auto* object = background.objects.FindObject(entity.id);
		const auto* model = ModelManager::GetInstance()->FindModel(mesh->modelPath);
		if (!object || !object->HasDrawableModel() || !model) {
			background.failure = "Referenced scenery #" + std::to_string(entity.id) + " is missing its model: " + mesh->modelPath;
			return;
		}
		if (model->HasMaterialLoadFailure()) {
			background.failure = "Referenced scenery has a missing source material texture: " + mesh->modelPath;
			return;
		}
		for (const auto& slot : model->GetMaterialSlots()) {
			if (!slot.textureFilePath.empty() && !published(slot.textureFilePath)) {
				background.failure = "Referenced scenery material is unavailable: " + slot.textureFilePath;
				return;
			}
			const auto replacement = std::find_if(mesh->meshMaterialOverrides.begin(), mesh->meshMaterialOverrides.end(),
				[&](const auto& item) { return item.enabled && !item.materialName.empty() && item.materialName == slot.name; });
			if (replacement != mesh->meshMaterialOverrides.end() && !replacement->texturePath.empty() &&
				!published(replacement->texturePath)) {
				background.failure = "Referenced scenery material override is unavailable: " + replacement->texturePath;
				return;
			}
		}
	}
	// 描画対象を全て確認してから公開する。途中のObjectは影・他のviewにも公開しない。
	background.objects.BuildBindings(*background.document, background.reflectionBindings);
	background.ready = true;
#if defined(DEVELOPMENT)
	background.ReportPlacements();
#endif
}

void SceneObjectSystem::SyncVisualBackground(const SceneDocument& document, ScenePhysicsSystem& physics) {
	auto* background = ResolveVisualBackground(document);
	if (!background || background->ready || !background->failure.empty()) return;
#if defined(DEVELOPMENT)
	background->synchronous = true;
#endif
	background->objects.SyncModelsInternal(background->document.get(), physics, 0.0f, true, false, false, nullptr, background);
	FinishVisualBackground(*background);
}

namespace {
	constexpr size_t kAfterimageActors = 4, kAfterimagePoses = 3;
	constexpr size_t kAfterimageSlots = kAfterimageActors * kAfterimagePoses;
	constexpr uint64_t kAfterimageCpuBytes = 2ull * 1024 * 1024, kAfterimageGpuBytes = 32ull * 1024 * 1024;
	constexpr float kAfterimageMovementSquared = 0.02f * 0.02f;

	Vector3 AfterimagePosition(const Matrix4x4& matrix) {
		return {matrix.m[3][0], matrix.m[3][1], matrix.m[3][2]};
	}

	float AfterimageDistanceSquared(const Vector3& first, const Vector3& second) {
		const float x = first.x - second.x, y = first.y - second.y, z = first.z - second.z;
		return x * x + y * y + z * z;
	}

	bool AfterimageInView(const Matrix4x4& localToClip, Vector3 minimum, Vector3 maximum) {
		// 骨の先がbind姿勢の外へ出るため、モデルの最大辺の半分を全軸へ足す。
		const float margin = 0.5f * (std::max)({maximum.x - minimum.x, maximum.y - minimum.y, maximum.z - minimum.z});
		if (!std::isfinite(margin) || margin < 0.0f) return false;
		uint32_t outsideAllCorners = 0x3f;
		for (uint32_t corner = 0; corner < 8; ++corner) {
			const Vector3 p{(corner & 1) ? maximum.x + margin : minimum.x - margin,
				(corner & 2) ? maximum.y + margin : minimum.y - margin,
				(corner & 4) ? maximum.z + margin : minimum.z - margin};
			std::array<float, 4> clip{};
			for (size_t axis = 0; axis < clip.size(); ++axis) {
				clip[axis] = p.x * localToClip.m[0][axis] + p.y * localToClip.m[1][axis] +
					p.z * localToClip.m[2][axis] + localToClip.m[3][axis];
				if (!std::isfinite(clip[axis])) return false;
			}
			const auto [x, y, z, w] = clip;
			const uint32_t outside = (x < -w ? 1u : 0u) | (x > w ? 2u : 0u) |
				(y < -w ? 4u : 0u) | (y > w ? 8u : 0u) | (z < 0.0f ? 16u : 0u) | (z > w ? 32u : 0u);
			outsideAllCorners &= outside;
		}
		return outsideAllCorners == 0;
	}
}

struct SceneObjectSystem::AfterimageState {
	struct Sample {
		Object3d::ReplayPose pose;
		double observedAt = 0;
		uint64_t serial = 0, cpuBytes = 0;
	};
	struct Track {
		uint64_t actor = 0, model = 0, incarnation = 0;
		double nextCapture = 0;
		Vector3 lastPosition{};
		std::array<Sample, kAfterimagePoses> samples;
	};
	struct Slot {
		std::unique_ptr<Object3d> object;
		std::string modelKey;
		uint64_t bytes = 0, sample = 0;
	};
	std::array<Track, kAfterimageActors> tracks;
	std::array<Slot, kAfterimageSlots> slots;
	SceneWeaponSwapAfterimageSettings settings;
	uint64_t instance = 0, generation = 0, swap = 0, drawnSerial = 0, nextSample = 0;
	double clock = 0;
	uint64_t player = 0;
};

// ModelをObject3dより先に宣言し、参照する描画個体を先に破棄する。
struct SceneObjectSystem::FractureState {
	static constexpr size_t kCopies = 2, kMaxAssets = 8, kMaxPieces = 96;
	static constexpr float kLifetime = 1.2f;
	static constexpr uint64_t kMaxPreparedBytes = 96ull * 1024 * 1024;
	struct Motion {
		Matrix4x4 initial{};
		Vector3 velocity{}, spin{};
	};
	struct Piece {
		Vector3 pivot{};
		std::shared_ptr<Model> model;
		std::array<std::unique_ptr<Object3d>, kCopies> objects;
		std::array<Motion, kCopies> motion;
	};
	struct Group {
		uint64_t order = 0;
		float age = 0.0f;
		bool active = false;
	};
	struct Event {
		const Object3d* source = nullptr; // 同一通知の比較だけ。破壊後は間接参照しない。
		uint64_t serial = 0;
	};
	struct Asset {
		std::string sourceModelKey;
		const Model* sourceModel = nullptr;
		float initialSpeedScale = 1.0f;
		std::vector<Piece> pieces;
		std::array<Group, kCopies> groups;
		std::array<Event, 16> recent{};
		size_t nextRecent = 0;
	};
	std::unordered_map<std::string, Asset> assets;
	size_t preparedPieces = 0;
	uint64_t preparedBytes = 0, nextOrder = 0;
};

SceneObjectSystem::SceneObjectSystem() = default;

SceneObjectSystem::~SceneObjectSystem() {
	Finalize();
}

void SceneObjectSystem::BeginPreparedModels(Camera& camera) noexcept {
	preparedCamera_ = &camera;
	preparedModelCursor_ = 0;
}

RuntimePrepareStep SceneObjectSystem::StepPreparedModels(const SceneDocument& document,
	ScenePhysicsSystem& physics, const SceneRuntimePrepareBudget& budget, std::string& diagnostic) {
	using Step = RuntimePrepareStep;
	if (!preparedCamera_) return Step::Unsupported;
	if (!budget.maxItems || std::chrono::steady_clock::now() >= budget.deadline) return Step::Pending;
	if (!preparedIndexed_) {
		preparedDocumentGeneration_ = document.GetContentGeneration();
		preparedEntityCount_ = document.GetEntities().size();
		preparedModelStates_.resize(preparedEntityCount_, 0);
		preparedScanRemaining_ = preparedEntityCount_;
		preparedIndexed_ = true;
		if (budget.metrics) budget.metrics->entities = preparedEntityCount_;
		return Step::Progress;
	}
	if (document.GetContentGeneration() != preparedDocumentGeneration_ || document.GetEntities().size() != preparedEntityCount_) {
		diagnostic = "Destination document changed during Object preparation."; return Step::Failed;
	}
	if (preparedLocalReady_ == preparedEntityCount_) {
		auto* background = ResolveVisualBackground(document);
		if (!background) return IsVisualBackgroundReady(document, diagnostic) ? Step::Ready : Step::Failed;
		auto& objects = background->objects;
		if (!objects.preparedCamera_) objects.BeginPreparedModels(*preparedCamera_);
		auto remaining = budget;
		remaining.metrics = nullptr;
#if defined(DEVELOPMENT)
		remaining.alleyObjectTimings = &background->placements;
#endif
		// 背景にも通常候補と同じ公開済みモデル・画像の条件を課す。
		const auto step = objects.StepPreparedModels(*background->document, physics, remaining, diagnostic);
		if (step == Step::Failed || step == Step::Unsupported) background->failure = diagnostic;
		return step;
	}
	const auto waitForAsset = [&](const std::string& reason) {
		if (budget.allowRuntimeFinalize) { diagnostic = reason; return Step::Failed; }
		return Step::WaitingForAssets;
	};
	// 完了barrierへ入った時は一度最終再scanする。以後の依存欠落を無限待機にしない。
	if (budget.allowRuntimeFinalize && !preparedFinalScan_) {
		preparedFinalScan_ = true; preparedScanRemaining_ = preparedEntityCount_;
	}
	auto& textures = *TextureManager::GetInstance();
	constexpr auto environment = "resources/rostock_laage_airport_4k.dds";
	if (!textures.HasTexture(environment) || !textures.GetSrvHandleGPU(environment).ptr || !textures.GetMetaData(environment).IsCubemap()) {
		if (budget.metrics) ++budget.metrics->waitEnvironment;
		return waitForAsset("Published destination environment cube is missing or invalid.");
	}
	if (!preparedObject_) {
		if (preparedAssetRevision_ != budget.assetRevision) {
			preparedAssetRevision_ = budget.assetRevision;
			preparedScanRemaining_ = preparedEntityCount_;
		}
		if (!preparedScanRemaining_) return waitForAsset("Destination object dependencies remain unavailable after the final asset scan.");
		const size_t index = preparedModelCursor_;
		--preparedScanRemaining_;
		preparedModelCursor_ = (index + 1) % preparedEntityCount_;
		if (preparedModelStates_[index] == 2) return Step::Progress;
		const auto& entity = document.GetEntities()[index];
		const auto* mesh = FindEnabledComponent(entity, "MeshRenderer");
		const auto path = mesh ? mesh->modelPath : std::string{};
		auto* model = path.empty() ? nullptr : ModelManager::GetInstance()->FindModel(path);
		if (!path.empty() && !model) {
			if (budget.metrics) ++budget.metrics->waitModel;
			if (budget.allowRuntimeFinalize) return waitForAsset("Published destination model is missing: " + path);
			return preparedScanRemaining_ ? Step::Progress : Step::WaitingForAssets;
		}
		// cache公開後の実slotだけを見る。未準備をnull Model/白画像で補わない。
		bool missing = false;
		if (model) for (const auto& slot : model->GetMaterialSlots()) {
			if (!slot.textureFilePath.empty() && (!textures.HasTexture(slot.textureFilePath) || !textures.GetSrvHandleGPU(slot.textureFilePath).ptr)) missing = true;
			if (mesh) {
				const auto found = std::find_if(mesh->meshMaterialOverrides.begin(), mesh->meshMaterialOverrides.end(), [&](const auto& item) {
					return item.enabled && !item.materialName.empty() && item.materialName == slot.name;
				});
				if (found != mesh->meshMaterialOverrides.end() && !found->texturePath.empty() &&
					(!textures.HasTexture(found->texturePath) || !textures.GetSrvHandleGPU(found->texturePath).ptr)) missing = true;
			}
		}
		if (missing) {
			if (budget.metrics) ++budget.metrics->waitTexture;
			if (budget.allowRuntimeFinalize) return waitForAsset("Published destination material texture is missing: " + path);
			return preparedScanRemaining_ ? Step::Progress : Step::WaitingForAssets;
		}
#if defined(DEVELOPMENT)
		AlleyObjectWork alleyWork(budget, entity.id, true);
#endif
		auto object = std::make_unique<Object3d>();
		if (!object->BeginPreparedInitialize(*Object3dCommon::GetInstance(), *preparedCamera_, model, environment, diagnostic)) return Step::Failed;
		preparedObject_ = std::move(object);
		preparedModelCursor_ = index; // 作成途中は一件だけを専有し、同じ個体へ再Beginしない。
		preparedModelStates_[index] = 1;
		if (budget.metrics) {
			++budget.metrics->localStarted;
			if (std::find(preparedModelStates_.begin(), preparedModelStates_.begin() + index, uint8_t{0}) != preparedModelStates_.begin() + index) ++budget.metrics->skippedAhead;
			budget.metrics->lastEntity = entity.id; budget.metrics->lastIndex = index; budget.metrics->action = "object_begin";
		}
		return Step::Progress;
	}
#if defined(DEVELOPMENT)
	AlleyObjectWork alleyWork(budget, document.GetEntities()[preparedModelCursor_].id, true);
#endif
	auto remaining = budget;
	const auto step = preparedObject_->StepPreparedInitialize(remaining, diagnostic);
	if (step != Step::Ready) return step;
	const size_t index = preparedModelCursor_;
	const auto& entity = document.GetEntities()[index];
	const auto* mesh = FindEnabledComponent(entity, "MeshRenderer");
	auto& transform = preparedObject_->GetTransform();
	const auto local = SceneTransformResolver::ResolveVisualLocalTransform(document, entity);
	transform.scale = local.scale;
	transform.rotate = MakeEulerFromQuaternion(local.rotate);
	transform.translate = local.translate;
	transform.useQuaternionRotation = true; transform.quaternionRotate = local.rotate;
	preparedObject_->SetCullMode(HasComponent(entity, "WaterVolume") ? Object3dCommon::CullMode::kNone : mesh ? ToObjectCullMode(mesh->meshCullMode) : Object3dCommon::CullMode::kBack);
	std::vector<Object3d::MaterialOverride> overrides;
	if (mesh) for (const auto& value : mesh->meshMaterialOverrides) overrides.push_back({value.materialName,value.enabled,value.colorOverrideEnabled,value.color,value.texturePath});
	if (!preparedObject_->TrySetPreparedMaterialOverrides(overrides)) { diagnostic = "Prepared material override is unavailable."; return Step::Failed; }
	auto [position, inserted] = models_.try_emplace(entity.id);
	if (!inserted) { diagnostic = "Duplicate destination Runtime object."; return Step::Failed; }
	auto& runtime = position->second;
	runtime.object = std::move(preparedObject_);
	runtime.modelPath = mesh ? mesh->modelPath : std::string{};
	runtime.hasRenderer = !runtime.modelPath.empty();
	runtime.materialOverrideSignature = mesh ? BuildMaterialOverrideSignature(mesh->meshMaterialOverrides) : BuildMaterialOverrideSignature({});
	preparedModelStates_[index] = 2; ++preparedLocalReady_;
	preparedModelCursor_ = (index + 1) % preparedEntityCount_;
	if (budget.metrics) {
		++budget.metrics->localReady;
		budget.metrics->lastEntity = entity.id; budget.metrics->lastIndex = index; budget.metrics->action = "object_local_ready";
	}
	return Step::Progress;
}

RuntimePrepareStep SceneObjectSystem::StepPreparedModelBindings(SceneDocument& document,
	ScenePhysicsSystem& physics, const SceneRuntimePrepareBudget& budget, std::string& diagnostic) {
	using Step = RuntimePrepareStep;
	if (!budget.allowRuntimeFinalize) return Step::WaitingForAssets;
	if (!budget.maxItems || std::chrono::steady_clock::now() >= budget.deadline) return Step::Pending;
	if (auto* background = ResolveVisualBackground(document); background && !background->ready) {
		if (!background->failure.empty()) { diagnostic = background->failure; return Step::Failed; }
		auto remaining = budget;
		remaining.metrics = nullptr;
#if defined(DEVELOPMENT)
		remaining.alleyObjectTimings = &background->placements;
#endif
		auto result = background->objects.StepPreparedModelBindings(*background->document, physics, remaining, diagnostic);
		if (result == Step::Ready) {
			FinishVisualBackground(*background);
			if (background->ready) return Step::Progress;
			diagnostic = background->failure;
			return Step::Failed;
		}
		if (result == Step::Failed || result == Step::Unsupported) background->failure = diagnostic;
		return result;
	}
	if (!preparedIndexed_ || preparedLocalReady_ != preparedEntityCount_ ||
		document.GetContentGeneration() != preparedDocumentGeneration_ || document.GetEntities().size() != preparedEntityCount_) {
		diagnostic = "Destination Objects or document are not ready for binding."; return Step::Failed;
	}
	const auto& entities = document.GetEntities();
	if (preparedBindingStage_ == PreparedBindingStage::Ready) return Step::Ready;
	if (preparedBindingStage_ == PreparedBindingStage::World) {
		// 再帰のenter/exitを保持し、文書root順と親優先・循環打切りを従来どおり再現する。
		if (preparedWorldStack_.empty()) {
			if (preparedBindingCursor_ == entities.size()) {
				preparedBindingStage_ = PreparedBindingStage::Ready;
				return Step::Ready;
			}
			preparedWorldStack_.push_back({entities[preparedBindingCursor_++].id,false});
			return Step::Progress;
		}
		auto& frame = preparedWorldStack_.back();
		const uint64_t id = frame.first;
		const auto* entity = document.FindEntity(id);
		auto* object = id ? FindObject(id) : nullptr;
		if (!frame.second) {
			if (!entity || !object || preparedWorldDone_.contains(id) || preparedWorldVisiting_.contains(id)) {
				preparedWorldStack_.pop_back(); return Step::Progress;
			}
			preparedWorldVisiting_.insert(id); frame.second = true;
			if (entity->parentId && FindObject(entity->parentId)) preparedWorldStack_.push_back({entity->parentId,false});
			return Step::Progress;
		}
#if defined(DEVELOPMENT)
		AlleyObjectWork alleyWork(budget, id, false, true);
#endif
		if (IsEntityActiveInHierarchy(document,*entity)) {
			if (preparedInitialPose_.contains(id)) object->UpdateAnimation(0.0f);
			object->Update();
		}
		preparedWorldVisiting_.erase(id); preparedWorldDone_.insert(id); preparedWorldStack_.pop_back();
		return Step::Progress;
	}
	if (preparedBindingCursor_ == entities.size()) {
		preparedBindingCursor_ = 0;
		preparedBindingStage_ = preparedBindingStage_ == PreparedBindingStage::Verify ? PreparedBindingStage::Settings :
			preparedBindingStage_ == PreparedBindingStage::Settings ? PreparedBindingStage::Parents : PreparedBindingStage::World;
		return Step::Progress;
	}
	const size_t index = preparedBindingCursor_++;
	const auto& entity = entities[index];
	auto* runtime = FindModelRuntime(entity.id);
	if (!runtime || !runtime->object) { diagnostic = "Prepared Runtime object is missing."; return Step::Failed; }
#if defined(DEVELOPMENT)
	AlleyObjectWork alleyWork(budget, entity.id, false);
#endif
	if (budget.metrics) { budget.metrics->lastEntity = entity.id; budget.metrics->lastIndex = index; }
	if (preparedBindingStage_ == PreparedBindingStage::Verify) {
		const auto* mesh = FindEnabledComponent(entity,"MeshRenderer");
		if (runtime->modelPath != (mesh ? mesh->modelPath : std::string{}) ||
			runtime->hasRenderer != !runtime->modelPath.empty() || runtime->materialOverrideSignature !=
			(mesh ? BuildMaterialOverrideSignature(mesh->meshMaterialOverrides) : BuildMaterialOverrideSignature({}))) {
			diagnostic = "Destination model or material signature changed."; return Step::Failed;
		}
	} else if (preparedBindingStage_ == PreparedBindingStage::Settings) {
		// 身元の採番も文書順。先行構築の完了順に依存させない。
		runtime->replayIncarnation = nextReplayIncarnation_++;
		SyncModelSettings(&document,entity,*runtime,physics,true,false,false,preparedInitialPose_);
	} else runtime->object->SetParent(entity.parentId ? FindObject(entity.parentId) : nullptr);
	return Step::Progress;
}


void SceneObjectSystem::SyncModels(
	SceneDocument* document,
	ScenePhysicsSystem& physicsSystem,
	float deltaTime,
	bool allowAnimatorAutoPlay,
	bool editing,
	const SceneAttackRunnerSystem* attacks
) {
	SyncModelsInternal(document, physicsSystem, deltaTime, allowAnimatorAutoPlay, editing, true, attacks);
}

void SceneObjectSystem::SyncModelsForTransition(
	SceneDocument* document, ScenePhysicsSystem& physicsSystem
) {
	// 許可flagの切替はPlayAnimationを再実行するため、Runtimeのtrueを保ち時計だけ止める。
	SyncModelsInternal(document, physicsSystem, 0.0f, true, false, false);
}

void SceneObjectSystem::SyncModelSettings(SceneDocument* document, const SceneEntity& entity,
	ModelRuntime& runtime, ScenePhysicsSystem& physicsSystem, bool allowAnimatorAutoPlay,
	bool editing, bool advanceAnimation, std::unordered_set<uint64_t>& initialAnimationPoseIds) {
	const auto* meshRenderer = FindEnabledComponent(entity, "MeshRenderer");
	const SceneComponent* animator =
		FindEnabledComponent(entity, "Animator");
	// Pool再有効化は新しいclip時刻0から。停止中の通常Frameでは再生設定を切り替えない。
	for (const auto& visual : spawnFrame_.visuals) {
		uint64_t id = entity.id;
		for (size_t depth = 0; id && depth <= document->GetEntities().size(); ++depth) {
			if (id == visual.rootEntityId) {
				if (runtime.spawnActivationSerial != visual.activationSerial) runtime.animatorInitialized = false;
				runtime.spawnActivationSerial = visual.activationSerial;
				break;
			}
			const auto* parent = document->FindEntity(id);
			id = parent ? parent->parentId : 0;
		}
	}
	static const std::vector<std::string> noClips;
	const auto& clipPaths = animator ? animator->animatorBoneClipPaths : noClips;
	// 通常と段階構築の設定入口を共用する。Playへ入るときは編集で保存された同じパスの中身も読み直す。
	const bool enteringPlay = runtime.animatorInitialized && !runtime.animatorAutoPlayAllowed && allowAnimatorAutoPlay;
	if (!deathContinuation_ && (runtime.animatorBoneClipPaths != clipPaths || (!clipPaths.empty() && enteringPlay))) {
		runtime.object->SetAnimatorBoneClips(runtime.modelPath, clipPaths);
		runtime.animatorBoneClipPaths = clipPaths;
		runtime.animatorInitialized = false;
	}
	const bool hasAnimator = animator && runtime.object->HasAnimation();
	const size_t clipCount = runtime.object->GetAnimationClipCount();
	const int requestedClip = animator ? animator->animatorDefaultClip : 0;
	// 旧データの既定番号の丸め方を維持する。登録済み外部素材の欠番には別の素材を割り当てない。
	const int defaultClip = clipPaths.empty() && clipCount > 0
		? std::clamp(requestedClip, 0, static_cast<int>(clipCount - 1))
		: (std::max)(requestedClip, 0);
	const AnimationBlendCurve blendCurve =
		animator && animator->animatorBlendCurve == "Linear"
		? AnimationBlendCurve::Linear
		: AnimationBlendCurve::SmoothStep;
	const bool initializeAnimator = !runtime.animatorInitialized;
	if (initializeAnimator) {
		initialAnimationPoseIds.insert(entity.id);
	}

	// 継続中はAuthoring同期によるClip再開始を禁止する。
	if (!deathContinuation_) {
		if (
			!runtime.animatorInitialized ||
			(advanceAnimation && (runtime.hasAnimator != hasAnimator ||
				runtime.animatorAutoPlayAllowed != allowAnimatorAutoPlay))
		) {
			runtime.object->SetAnimationEnabled(hasAnimator);
			if (hasAnimator) {
				runtime.object->SetAnimationLoop(animator->animatorLoop);
				runtime.object->SetAnimationSpeed(animator->animatorSpeed);
				runtime.object->SetAnimationBlendCurve(blendCurve);
				const bool selected = runtime.object->PlayAnimation(
					static_cast<size_t>(defaultClip),
					0.0f,
					true
				);
				if (!selected && !clipPaths.empty()) runtime.object->ClearAnimationSelection();
				runtime.object->SetAnimationPlaying(
					(selected || clipPaths.empty()) && allowAnimatorAutoPlay && animator->animatorPlayOnStart
				);
			}
			runtime.animatorInitialized = true;
			runtime.animatorAutoPlayAllowed = allowAnimatorAutoPlay;
		} else if (hasAnimator && advanceAnimation) {
			if (runtime.animatorPlayOnStart != animator->animatorPlayOnStart) {
				runtime.object->SetAnimationPlaying(
					allowAnimatorAutoPlay && animator->animatorPlayOnStart
				);
			}
			if (runtime.animatorBlendCurve != animator->animatorBlendCurve) {
				runtime.object->SetAnimationBlendCurve(blendCurve);
			}
			if (runtime.animatorLoop != animator->animatorLoop) {
				runtime.object->SetAnimationLoop(animator->animatorLoop);
			}
			if (runtime.animatorSpeed != animator->animatorSpeed) {
				runtime.object->SetAnimationSpeed(animator->animatorSpeed);
			}
			if (runtime.animatorDefaultClip != defaultClip) {
				const bool selected = runtime.object->PlayAnimation(
					static_cast<size_t>(defaultClip),
					(std::max)(animator->animatorTransitionDuration, 0.0f),
					true
				);
				if (!selected && !clipPaths.empty()) runtime.object->ClearAnimationSelection();
			}
		}
		if (advanceAnimation || initializeAnimator) {
			runtime.hasAnimator = hasAnimator;
		}
		if (animator && (advanceAnimation || initializeAnimator)) {
			runtime.animatorPlayOnStart = animator->animatorPlayOnStart;
			runtime.animatorLoop = animator->animatorLoop;
			runtime.animatorSpeed = animator->animatorSpeed;
			runtime.animatorDefaultClip = defaultClip;
			runtime.animatorTransitionDuration =
				animator->animatorTransitionDuration;
			runtime.animatorBlendCurve = animator->animatorBlendCurve;
		}
	} else if (!runtime.animatorInitialized) {
		runtime.object->SetAnimationPlaying(false);
		deathParticipants_.erase(entity.id);
	}

	SyncModelLocalTransform(*document, entity, *runtime.object);
	const bool isWaterVolume = HasComponent(entity, "WaterVolume");
	runtime.object->SetCullMode(
		isWaterVolume
			? Object3dCommon::CullMode::kNone
			: (
				meshRenderer
					? ToObjectCullMode(meshRenderer->meshCullMode)
					: Object3dCommon::CullMode::kBack
			)
	);
	if (isWaterVolume) {
		runtime.object->SetColor({ 0.08f, 0.48f, 0.95f, 0.34f });
		runtime.object->SetEnableLighting(false);
		runtime.object->SetEnvironmentCoefficient(0.0f);
		runtime.object->SetEmissive(
			0.18f,
			{ 0.30f, 0.78f, 1.0f, 1.0f }
		);
	} else if (const SceneComponent* agentBehavior =
		FindEnabledComponent(entity, "AgentBehavior")) {
		const SceneComponent resolvedAgentBehavior =
			ResolveAgentBehaviorSettings(
				*document,
				entity,
				*agentBehavior
			);
		runtime.object->SetColor(
			resolvedAgentBehavior.agentVisualColor
		);
		runtime.object->SetEnableLighting(
			resolvedAgentBehavior.agentEnableLighting
		);
		runtime.object->SetEnvironmentCoefficient(0.05f);
		runtime.object->SetEmissive(
			resolvedAgentBehavior.agentEnableLighting ? 0.0f : 0.12f,
			resolvedAgentBehavior.agentVisualColor
		);
	} else if (const SceneComponent* agentAttractor =
		FindEnabledComponent(entity, "AgentAttractor")) {
		runtime.object->SetColor(agentAttractor->attractorVisualColor);
		runtime.object->SetEnableLighting(true);
		runtime.object->SetEnvironmentCoefficient(0.08f);
		runtime.object->SetEmissive(
			0.05f,
			agentAttractor->attractorVisualColor
		);
	} else if (HasComponent(entity, "MonitorRenderer")) {
		runtime.object->SetColor({ 1.0f, 1.0f, 1.0f, 1.0f });
		runtime.object->SetEnableLighting(false);
		runtime.object->SetEnvironmentCoefficient(0.0f);
		runtime.object->SetEmissive(0.0f);
	} else {
		runtime.object->SetColor({ 1.0f, 1.0f, 1.0f, 1.0f });
		runtime.object->SetEnableLighting(true);
		runtime.object->SetEmissive(0.0f);
	}

	const std::vector<SceneMeshMaterialOverride> emptyMaterialOverrides;
	const std::vector<SceneMeshMaterialOverride>& materialOverrides =
		meshRenderer
			? meshRenderer->meshMaterialOverrides
			: emptyMaterialOverrides;
	const std::string materialOverrideSignature =
		BuildMaterialOverrideSignature(materialOverrides);
	if (runtime.materialOverrideSignature != materialOverrideSignature) {
		runtime.object->SetMaterialOverrides(BuildObjectMaterialOverrides(materialOverrides));
		runtime.materialOverrideSignature = materialOverrideSignature;
	}
	if (HasComponent(entity, "PlayerBehavior")) {
		runtime.object->SetDissolve(0.0f);
	}

	SyncModelPhysics(entity, runtime, physicsSystem, editing);
}

void SceneObjectSystem::SyncModelPhysics(const SceneEntity& entity, ModelRuntime& runtime,
	ScenePhysicsSystem& physicsSystem, bool editing) {
	SyncColliderSettings(entity, runtime);
	const SceneComponent* physicsBody = FindEnabledComponent(entity, "PhysicsBody");
	const bool wasPhysicsBody = runtime.hasPhysicsBody;
	runtime.hasPhysicsBody = physicsBody != nullptr;
	if (physicsBody) {
		physicsSystem.ApplyBodyComponent(runtime.physicsBody, *physicsBody, runtime.object.get(),
			runtime.collider, !wasPhysicsBody || editing);
	} else {
		runtime.physicsBody.syncTransform = {};
	}
}

void SceneObjectSystem::SyncColliderSettings(const SceneEntity& entity, ModelRuntime& runtime, const Matrix4x4* world) {
	const SceneComponent* obbCollider =
		FindEnabledComponent(entity, "OBBCollider");
	runtime.hasCollider = obbCollider != nullptr;
	if (obbCollider) {
		Collider* runtimeCollider = obbCollider->colliderShape == "Sphere"
			? static_cast<Collider*>(&runtime.sphereCollider)
			: static_cast<Collider*>(&runtime.boxCollider);
		runtimeCollider->SetWorldMatrix(world ? world : &runtime.object->GetWorldMatrix());
		runtimeCollider->SetOffset(obbCollider->colliderOffset);
		runtimeCollider->SetTrigger(obbCollider->colliderIsTrigger);
		runtimeCollider->SetActive(obbCollider->colliderActive);
		runtimeCollider->SetCollisionAttribute(obbCollider->colliderLayer);
		runtimeCollider->SetCollisionMask(obbCollider->colliderMask);
		if (obbCollider->colliderShape == "Sphere") {
			runtime.sphereCollider.SetRadius(
				(std::max)(obbCollider->colliderSphereRadius, 0.001f)
			);
		} else {
			runtime.boxCollider.SetLocalAxisRotation(obbCollider->hitGeometryBoxRotation);
			runtime.boxCollider.SetHalfSize({
				(std::max)(
					std::abs(obbCollider->colliderSizeMultiplier.x),
					0.001f
				),
				(std::max)(
					std::abs(obbCollider->colliderSizeMultiplier.y),
					0.001f
				),
				(std::max)(
					std::abs(obbCollider->colliderSizeMultiplier.z),
					0.001f
				)
			});
		}
		runtime.collider = runtimeCollider;
		runtime.colliderDebugColor = obbCollider->colliderDebugColor;
		runtime.colliderDebugVisible = obbCollider->colliderDebugVisible;
		runtime.colliderDebugDrawMode =
			obbCollider->colliderDebugDrawMode;
		runtime.colliderDebugSegments =
			static_cast<uint32_t>(obbCollider->colliderDebugSegments);
	} else {
		runtime.collider = nullptr;
	}

}

void SceneObjectSystem::SyncModelsInternal(
	SceneDocument* document,
	ScenePhysicsSystem& physicsSystem,
	float deltaTime,
	bool allowAnimatorAutoPlay,
	bool editing,
	bool advanceAnimation,
	const SceneAttackRunnerSystem* attacks,
	[[maybe_unused]] VisualBackground* measuredBackground
) {
	// Entity IDを安定キーにし、Model変更時だけRuntime一式を作り直す。
	if (!document) {
		visualBackground_.reset();
		ClearModels();
		return;
	}
	SyncVisualBackground(*document, physicsSystem);

#if defined(DEVELOPMENT)
	SceneRuntimePrepareBudget timingBudget{};
	if (measuredBackground) timingBudget.alleyObjectTimings = &measuredBackground->placements;
#endif

	std::unordered_set<uint64_t> requiredIds;
	if (spawnFrame_.documentGeneration != document->GetContentGeneration()) spawnFrame_ = {};
	modelDocument_ = spawnFrame_.documentGeneration != 0 ? document : nullptr;
	std::unordered_set<uint64_t> initialAnimationPoseIds;
	for (const SceneEntity& entity : document->GetEntities()) {
#if defined(DEVELOPMENT)
		AlleyObjectWork placement(timingBudget, entity.id, true);
#endif
		const SceneComponent* meshRenderer =
			FindEnabledComponent(entity, "MeshRenderer");
		const std::string modelPath = meshRenderer
			? meshRenderer->modelPath
			: std::string{};
		const bool hasRenderer = !modelPath.empty();
		requiredIds.insert(entity.id);
		auto found = models_.find(entity.id);
		const bool firstModel = found == models_.end();
		if (firstModel || found->second.modelPath != modelPath || found->second.hasRenderer != hasRenderer) {
#if defined(DEVELOPMENT)
			EnemySpawnTrace::ObjectScope spawnTrace(document->GetContentGeneration(), entity.id);
#endif
			ModelRuntime unpublished{};
			auto& runtime = firstModel ? unpublished : found->second;
			std::string nextPath;
			std::string nextSignature;
			const auto prepare = [&]() {
				try {
					if (firstModel) {
#if defined(DEVELOPMENT)
						EnemySpawnTrace::Timer construction(EnemySpawnTrace::Stage::ObjectCreate);
#endif
						unpublished.object = std::make_unique<Object3d>();
						if (!unpublished.object->Initialize(Object3dCommon::GetInstance())) {
							Logger::Log("Object3d buffer initialization failed for entity " + std::to_string(entity.id) + "\n");
							return false;
						}
					}
					static const std::vector<SceneMeshMaterialOverride> noOverrides;
					const auto& sourceOverrides = meshRenderer ? meshRenderer->meshMaterialOverrides : noOverrides;
					nextPath = modelPath;
					nextSignature = BuildMaterialOverrideSignature(sourceOverrides);
					if (!hasRenderer) return firstModel || runtime.object->SetModel(nullptr);
					const auto overrides = BuildObjectMaterialOverrides(sourceOverrides);
#if defined(DEVELOPMENT)
					const auto loadStart = measuredBackground ? AlleyObjectWork::Clock::now() : AlleyObjectWork::Clock::time_point{};
#endif
					ModelManager::GetInstance()->LoadModel(modelPath);
#if defined(DEVELOPMENT)
					if (measuredBackground) measuredBackground->modelLoads[entity.id] = AlleyObjectWork::Clock::now() - loadStart;
#endif
					return runtime.object->SetModel(modelPath, overrides);
				} catch (const std::exception&) {
					return false;
				}
			};
			if (!prepare()) {
				if (!firstModel) {
					// モデルの設定を再試行する間も、既存個体の移動と物理同期は続ける。
					SyncModelLocalTransform(*document, entity, *runtime.object);
					SyncModelPhysics(entity, runtime, physicsSystem, editing);
				}
				continue;
			}

			// 公開済みのObject、Collider、Bodyを動かさず、成功したモデルの識別だけを更新する。
			runtime.modelPath.swap(nextPath);
			runtime.materialOverrideSignature.swap(nextSignature);
			runtime.hasRenderer = hasRenderer;
			runtime.replayIncarnation = nextReplayIncarnation_++;
			runtime.animatorInitialized = false;
			runtime.animatorBoneClipPaths.clear();
			if (firstModel) found = models_.emplace(entity.id, std::move(unpublished)).first;
		}

		SyncModelSettings(document, entity, found->second, physicsSystem,
			allowAnimatorAutoPlay, editing, advanceAnimation, initialAnimationPoseIds);
		float attackTime = 0.0f;
		const auto* clip = attacks && found->second.hasAnimator
			? attacks->GetBodyAnimation(entity.id, document->GetContentGeneration(), attackTime) : nullptr;
		found->second.object->SampleAttackBody(clip, attackTime);
	}

	for (auto iterator = models_.begin(); iterator != models_.end();) {
		if (!requiredIds.contains(iterator->first)) {
			iterator = models_.erase(iterator);
		} else {
			++iterator;
		}
	}

	auto resolveObject = [this](uint64_t entityId) -> Object3d* {
		return entityId == 0 ? nullptr : FindObject(entityId);
	};
	for (const SceneEntity& entity : document->GetEntities()) {
#if defined(DEVELOPMENT)
		AlleyObjectWork placement(timingBudget, entity.id, false);
#endif
		if (Object3d* object = resolveObject(entity.id)) {
			object->SetParent(resolveObject(entity.parentId));
		}
	}

	std::unordered_set<uint64_t> updatedIds;
	std::unordered_set<uint64_t> updatingIds;
	std::function<void(uint64_t)> updateEntity;
	updateEntity = [&](uint64_t entityId) {
		if (updatedIds.contains(entityId) || updatingIds.contains(entityId)) {
			return;
		}
		const SceneEntity* entity = document->FindEntity(entityId);
		Object3d* object = resolveObject(entityId);
		if (!entity || !object) {
			return;
		}
		updatingIds.insert(entityId);
		if (resolveObject(entity->parentId)) {
			updateEntity(entity->parentId);
		}
#if defined(DEVELOPMENT)
		// 親のワールド更新は再帰先で計上済み。
		AlleyObjectWork placement(timingBudget, entityId, false, true);
#endif
		if (IsEntityActiveInHierarchy(*document, *entity)) {
			if ((advanceAnimation && !spawnFrame_.blockedEntityIds.contains(entityId)) || initialAnimationPoseIds.contains(entityId)) {
				if (!deathContinuation_ || deathParticipants_.contains(entityId)) {
					object->UpdateAnimation(spawnFrame_.blockedEntityIds.contains(entityId) ? 0.0f : deltaTime);
				}
			}
			object->Update();
		}
		updatingIds.erase(entityId);
		updatedIds.insert(entityId);
	};
	for (const SceneEntity& entity : document->GetEntities()) {
		updateEntity(entity.id);
	}
	ApplySpawnPresentation();
}

RuntimePrepareStep SceneObjectSystem::StepPreparedSprites(const SceneDocument& document,
	const SceneRuntimePrepareBudget& budget, std::string& diagnostic) {
	if (preparedSpriteCursor_ == document.GetEntities().size()) return RuntimePrepareStep::Ready;
	if (!budget.maxItems) return RuntimePrepareStep::Pending;
	while (preparedSpriteCursor_ < document.GetEntities().size()) {
		const auto& entity = document.GetEntities()[preparedSpriteCursor_];
		const auto* renderer = FindEnabledComponent(entity, "SpriteRenderer");
		if (!renderer || renderer->texturePath.empty()) {
			++preparedSpriteCursor_;
			continue;
		}
		if (!preparedSprite_) {
			auto sprite = std::make_unique<Sprite>();
			if (!sprite->BeginPreparedInitialize(*SpriteCommon::GetInstance(), renderer->texturePath, diagnostic)) {
				return RuntimePrepareStep::Failed;
			}
			preparedSprite_ = std::move(sprite);
		}
		for (;;) {
			auto remaining = budget;
			const auto step = preparedSprite_->StepPreparedInitialize(remaining, diagnostic);
			if (step == RuntimePrepareStep::Ready) break;
			if (step != RuntimePrepareStep::Pending) return step;
			// 同期資源作成/copyの進捗がある間だけ続行。未消費のPendingは待機点として戻す。
			if (remaining.maxItems == budget.maxItems &&
				remaining.maxResourceCreates == budget.maxResourceCreates &&
				remaining.maxCopyBytes == budget.maxCopyBytes) return step;
		}
		const Transform transform = ResolveScene2DTransform(document, entity);
		preparedSprite_->SetPosition({ transform.translate.x, transform.translate.y });
		preparedSprite_->SetRotation(transform.rotate.z);
		preparedSprite_->SetSize({ renderer->spriteSize.x * transform.scale.x, renderer->spriteSize.y * transform.scale.y });
		preparedSprite_->SetAnchorPoint(renderer->spriteAnchor);
		preparedSprite_->SetColor(renderer->spriteColor);
		preparedSprite_->SetIsFlipX(renderer->spriteFlipX);
		preparedSprite_->SetIsFlipY(renderer->spriteFlipY);
		if (!SceneUILayout::IsUIEntity(document, entity) && IsEntityActiveInHierarchy(document, entity)) {
			preparedSprite_->Update();
		}
		auto [position, inserted] = sprites_.try_emplace(entity.id);
		if (!inserted) {
			diagnostic = "Destination entity has a duplicate Runtime sprite.";
			return RuntimePrepareStep::Failed;
		}
		position->second.texturePath = renderer->texturePath;
		position->second.sprite = std::move(preparedSprite_);
		++preparedSpriteCursor_;
	}
	return RuntimePrepareStep::Ready;
}

bool SceneObjectSystem::HasProgressiveEditObject(const SceneDocument& document, uint64_t id, bool sprite) const {
	const auto* entity = document.FindEntity(id);
	if (!entity || (!IsEntityActiveInHierarchy(document, *entity) &&
		(!sprite || !SceneUILayout::IsUIEntity(document, *entity)))) return false;
	if (sprite) {
		const auto found = sprites_.find(id);
		const auto* renderer = FindEnabledComponent(*entity, "SpriteRenderer");
		return found != sprites_.end() && renderer && renderer->texturePath == found->second.texturePath;
	}
	const auto found = models_.find(id);
	const auto* mesh = FindEnabledComponent(*entity, "MeshRenderer");
	return found != models_.end() && found->second.hasRenderer && mesh && !HasComponent(*entity, "WaterVolume") &&
		mesh->modelPath == found->second.modelPath &&
		BuildMaterialOverrideSignature(mesh->meshMaterialOverrides) == found->second.materialOverrideSignature;
}

void SceneObjectSystem::SyncProgressiveEditMeshValues(const SceneDocument& document, const SceneEntity& entity,
	const SceneComponent& mesh, ModelRuntime& model) {
	auto& transform = model.object->GetTransform();
	const auto local = SceneTransformResolver::ResolveVisualLocalTransform(document, entity);
	transform.scale = local.scale;
	transform.translate = local.translate;
	transform.useQuaternionRotation = true;
	transform.quaternionRotate = local.rotate;
	model.object->SetCullMode(ToObjectCullMode(mesh.meshCullMode));
	model.object->SetEnableLighting(!HasComponent(entity, "MonitorRenderer"));
	// 親が未描画でもDocumentの階層から正しいworldを解決する。
	if (const auto* parent = document.FindEntity(entity.parentId))
		model.object->SetParentMatrixOverride(SceneTransformResolver::ResolveSceneWorldMatrix(document, *parent));
	else model.object->ClearParentMatrixOverride();
	model.object->Update();
	SyncColliderSettings(entity, model); // Debug形状だけ反映し、PhysicsBodyは作らない。
}

void SceneObjectSystem::SyncProgressiveEditValues(const SceneDocument& document) {
	const auto findVisible = [&](uint64_t id) -> const SceneEntity* {
		const auto* entity = document.FindEntity(id);
		return entity && IsEntityActiveInHierarchy(document, *entity) ? entity : nullptr;
	};
	for (auto it = models_.begin(); it != models_.end();) {
		const auto* entity = findVisible(it->first);
		const auto* mesh = entity ? FindEnabledComponent(*entity, "MeshRenderer") : nullptr;
		auto& model = it->second;
		if (!mesh || HasComponent(*entity, "WaterVolume") || mesh->modelPath != model.modelPath ||
			BuildMaterialOverrideSignature(mesh->meshMaterialOverrides) != model.materialOverrideSignature) {
			it = models_.erase(it);
			continue;
		}
		SyncProgressiveEditMeshValues(document, *entity, *mesh, model);
		++it;
	}
	for (auto it = sprites_.begin(); it != sprites_.end();) {
		const auto* entity = document.FindEntity(it->first);
		if (entity && !IsEntityActiveInHierarchy(document, *entity) && !SceneUILayout::IsUIEntity(document, *entity))
			entity = nullptr;
		const auto* renderer = entity ? FindEnabledComponent(*entity, "SpriteRenderer") : nullptr;
		if (!renderer || renderer->texturePath != it->second.texturePath) {
			it = sprites_.erase(it);
			continue;
		}
		auto& sprite = *it->second.sprite;
		const auto transform = ResolveScene2DTransform(document, *entity);
		sprite.SetPosition({transform.translate.x, transform.translate.y});
		sprite.SetRotation(transform.rotate.z);
		sprite.SetSize({renderer->spriteSize.x * transform.scale.x, renderer->spriteSize.y * transform.scale.y});
		sprite.SetAnchorPoint(renderer->spriteAnchor);
		sprite.SetColor(renderer->spriteColor);
		sprite.SetIsFlipX(renderer->spriteFlipX);
		sprite.SetIsFlipY(renderer->spriteFlipY);
		if (!SceneUILayout::IsUIEntity(document, *entity)) sprite.Update();
		++it;
	}
	const auto requiresColliderPreview = [&](const SceneEntity& entity) {
		return !models_.contains(entity.id) && FindEnabledComponent(entity, "OBBCollider") &&
			IsEntityActiveInHierarchy(document, entity);
	};
	std::erase_if(editColliderPreviews_, [&](const auto& value) {
		const auto* entity = document.FindEntity(value.first);
		return !entity || !requiresColliderPreview(*entity);
	});
	for (const auto& entity : document.GetEntities()) {
		if (!requiresColliderPreview(entity)) continue;
		auto& preview = editColliderPreviews_[entity.id];
		preview.world = SceneTransformResolver::ResolveSceneWorldMatrix(document, entity);
		SyncColliderSettings(entity, preview.settings, &preview.world);
	}
}

RuntimePrepareStep SceneObjectSystem::StepProgressiveEditObjects(const SceneDocument& document, Camera& camera,
	SceneRuntimePrepareBudget& budget, bool firstFramePresented, std::string& diagnostic) {
	using Step = RuntimePrepareStep;
	const auto hasTime = [&] { return budget.maxItems && std::chrono::steady_clock::now() < budget.deadline; };
	if (!hasTime()) return Step::Pending;
	if (editObjectGeneration_ != document.GetContentGeneration()) {
		editObjectGeneration_ = document.GetContentGeneration();
		editCandidate_ = {};
		editObjectCursor_ = 0;
		editPublishedBuildings_.clear();
		failedEditMeshes_.clear();
		failedEditSprites_.clear();
	}
	auto& textures = *TextureManager::GetInstance();
	const auto published = [&](const std::string& key) {
		return textures.HasTexture(key) && textures.GetSrvHandleGPU(key).ptr != 0;
	};
	const auto failed = [](const auto& failures, uint64_t id, const std::string& signature) {
		const auto found = failures.find(id);
		return found != failures.end() && found->second == signature;
	};
	auto& candidate = editCandidate_;
	constexpr auto environment = "resources/rostock_laage_airport_4k.dds";
#if defined(DEVELOPMENT)
	const auto isStaticBuilding = [&](const SceneEntity& entity, const std::string& modelPath) {
		// 現行の街で建物として登録済みのモデル種だけ。配置の祖先が動く枝も除く。
		if (!SceneCameraSystem::IsAlleyCameraOccluder(modelPath)) return false;
		const SceneEntity* node = &entity;
		for (size_t depth = 0; node && depth < document.GetEntities().size(); ++depth) {
			if (HasComponent(*node, "PhysicsBody") || HasComponent(*node, "Animator") ||
				HasComponent(*node, "PrefabAnimator") || HasComponent(*node, "PickupWeapon") ||
				HasComponent(*node, "PlayerBehavior") || HasComponent(*node, "EnemyBehavior") ||
				HasComponent(*node, "WaterVolume") || HasComponent(*node, "MonitorRenderer")) return false;
			if (!node->parentId) return true;
			node = document.FindEntity(node->parentId);
		}
		return false;
	};
#else
	const auto isStaticBuilding = [](const SceneEntity&, const std::string&) { return false; };
#endif
	const auto stepCandidate = [&](bool building) -> Step {
		const auto* entity = document.FindEntity(candidate.id);
		const auto* renderer = entity && (IsEntityActiveInHierarchy(document, *entity) ||
			(!candidate.mesh && SceneUILayout::IsUIEntity(document, *entity))) ?
			FindEnabledComponent(*entity, candidate.mesh ? "MeshRenderer" : "SpriteRenderer") : nullptr;
		const bool matches = renderer && (candidate.mesh ?
			!HasComponent(*entity, "WaterVolume") && renderer->modelPath == candidate.key &&
				BuildMaterialOverrideSignature(renderer->meshMaterialOverrides) == candidate.material :
			renderer->texturePath == candidate.key);
		if (!matches) { candidate = {}; return Step::Progress; }
		if (building && !hasTime()) return Step::Pending;
		auto result = candidate.mesh ? candidate.mesh->StepPreparedInitialize(budget, diagnostic) :
			candidate.sprite->StepPreparedInitialize(budget, diagnostic);
		// 静的MeshのProgressは次段へ進んだことを示す。Pendingなら残りGPU枠不足で次の更新へ返す。
		while (candidate.mesh && result == Step::Progress && hasTime())
			result = candidate.mesh->StepPreparedInitialize(budget, diagnostic);
		if (result == Step::Pending || result == Step::Progress) return result;
		if (result == Step::Ready && candidate.mesh) {
			if (building && !hasTime()) return Step::Pending; // 完了済み候補の公開だけを次の更新へ回す。
			std::vector<Object3d::MaterialOverride> overrides;
			for (const auto& v : renderer->meshMaterialOverrides)
				overrides.push_back({v.materialName, v.enabled, v.colorOverrideEnabled, v.color, v.texturePath});
			if (candidate.mesh->TrySetPreparedMaterialOverrides(overrides)) {
				auto& model = models_[candidate.id];
				model.modelPath = std::move(candidate.key);
				model.materialOverrideSignature = std::move(candidate.material);
				model.hasRenderer = true;
				model.object = std::move(candidate.mesh);
				SyncProgressiveEditMeshValues(document, *entity, *renderer, model);
			} else {
				diagnostic = "Prepared material override is unavailable.";
				result = Step::Failed;
			}
		} else if (result == Step::Ready) {
			sprites_.insert_or_assign(candidate.id, SpriteRuntime{std::move(candidate.sprite), std::move(candidate.key)});
		}
		if (result != Step::Ready) {
			if (candidate.mesh) failedEditMeshes_[candidate.id] = candidate.key + '\n' + candidate.material;
			else failedEditSprites_[candidate.id] = candidate.key;
		}
		candidate = {};
		return result;
	};

	const auto& entities = document.GetEntities();
	const auto findNext = [&](size_t& cursor, size_t& scanRemaining, const Model* sameModel) -> Step {
		while (scanRemaining && hasTime()) {
			--scanRemaining;
			const auto& entity = entities[cursor % entities.size()];
			cursor = (cursor + 1) % entities.size();
			const bool active = IsEntityActiveInHierarchy(document, entity);
			if (!active && !SceneUILayout::IsUIEntity(document, entity)) continue;
			const auto* mesh = FindEnabledComponent(entity, "MeshRenderer");
			if (active && mesh && !mesh->modelPath.empty() && !models_.contains(entity.id) && !HasComponent(entity, "WaterVolume")) {
				auto* model = ModelManager::GetInstance()->FindModel(mesh->modelPath);
				if (sameModel && (model != sameModel || !isStaticBuilding(entity, mesh->modelPath))) continue;
				const auto material = BuildMaterialOverrideSignature(mesh->meshMaterialOverrides);
				const auto signature = mesh->modelPath + '\n' + material;
				if (model && !failed(failedEditMeshes_, entity.id, signature)) {
					bool ready = published(environment) && textures.GetMetaData(environment).IsCubemap();
					for (const auto& slot : model->GetMaterialSlots()) {
						if (!slot.textureFilePath.empty() && !published(slot.textureFilePath)) ready = false;
						const auto override = std::find_if(mesh->meshMaterialOverrides.begin(), mesh->meshMaterialOverrides.end(),
							[&](const auto& v) { return v.enabled && !v.materialName.empty() && v.materialName == slot.name; });
						if (override != mesh->meshMaterialOverrides.end() && !override->texturePath.empty() &&
							!published(override->texturePath)) ready = false;
					}
					if (ready && model->HasSkinning() && firstFramePresented && !sameModel) {
						// スキン資源は初回描画後に一個体だけ既存の初期化で作る。
						auto object = std::make_unique<Object3d>();
						if (!object->Initialize(Object3dCommon::GetInstance()) || !object->SetModel(model)) {
							failedEditMeshes_[entity.id] = signature;
							diagnostic = "Failed to initialize Object3d for the prepared skinned model.";
							return Step::Failed;
						}
						object->SetCamera(&camera);
						std::vector<Object3d::MaterialOverride> overrides;
						for (const auto& v : mesh->meshMaterialOverrides)
							overrides.push_back({v.materialName, v.enabled, v.colorOverrideEnabled, v.color, v.texturePath});
						object->SetMaterialOverrides(overrides);
						auto& runtime = models_[entity.id];
						runtime.modelPath = mesh->modelPath;
						runtime.materialOverrideSignature = material;
						runtime.hasRenderer = true;
						runtime.object = std::move(object);
						return Step::Progress;
					}
					if (ready && !model->HasSkinning()) {
						if (sameModel && !hasTime()) return Step::Pending;
						auto object = std::make_unique<Object3d>();
						if (!object->BeginPreparedInitialize(*Object3dCommon::GetInstance(), camera, model, environment, diagnostic)) {
							failedEditMeshes_[entity.id] = signature;
							return Step::Failed;
						}
						candidate = {entity.id, mesh->modelPath, material, std::move(object), {}, sameModel != nullptr};
						return Step::Progress;
					}
				}
			}
			if (sameModel) continue;
			const auto* sprite = FindEnabledComponent(entity, "SpriteRenderer");
			if (sprite && !sprite->texturePath.empty() && !sprites_.contains(entity.id) &&
				!failed(failedEditSprites_, entity.id, sprite->texturePath) && published(sprite->texturePath)) {
				auto object = std::make_unique<Sprite>();
				if (!object->BeginPreparedInitialize(*SpriteCommon::GetInstance(), sprite->texturePath, diagnostic)) {
					failedEditSprites_[entity.id] = sprite->texturePath;
					return Step::Failed;
				}
				candidate = {entity.id, sprite->texturePath, {}, {}, std::move(object)};
				return Step::Progress;
			}
		}
		return hasTime() ? Step::WaitingForAssets : Step::Pending;
	};

	const bool finishingEarlierBatch = candidate.fromSameModelBatch;
	if (!candidate.id) {
		size_t remaining = entities.size();
		const auto next = findNext(editObjectCursor_, remaining, nullptr);
		if (next != Step::Progress || !candidate.mesh) return next;
	}
	if (!candidate.mesh) {
		const auto step = stepCandidate(false);
		return step == Step::Ready ? Step::Progress : step;
	}

	const auto* sameModel = ModelManager::GetInstance()->FindModel(candidate.key);
	const auto* firstEntity = document.FindEntity(candidate.id);
	const bool building = sameModel && !sameModel->HasSkinning() && firstEntity && isStaticBuilding(*firstEntity, candidate.key);
	const bool allowBatch = building && firstFramePresented && !finishingEarlierBatch && editPublishedBuildings_.contains(sameModel);
	if (building && firstFramePresented) {
		constexpr uint32_t kMaxBuildingItems = 2;
		constexpr uint32_t kMaxBuildingResourceCreates = 32;
		constexpr uint32_t kObjectBuffers = 3; // World、Camera、Shadow。材質は一スロットに一CB。
		// 一つのobject laneの開始時にだけ拡張。以後は同じ絶対期限とコピー枠を全段・全個体で使う。
		budget.maxItems = allowBatch ? kMaxBuildingItems : 1u;
		const auto materialSlots = (std::min)(sameModel->GetMaterialSlots().size(), static_cast<size_t>(kMaxBuildingResourceCreates));
		const auto creates = budget.maxItems * (kObjectBuffers + static_cast<uint32_t>(materialSlots));
		budget.maxResourceCreates = (std::min)(kMaxBuildingResourceCreates, creates);
	}
	// 追加探査では通常の巡回位置を動かさず、次の更新で他の対象へ戻る。
	size_t batchCursor = editObjectCursor_, batchScanRemaining = entities.size();
	while (hasTime()) {
		const auto step = stepCandidate(building);
		if (step != Step::Ready) return step;
		--budget.maxItems;
		if (!building) return Step::Progress;
		// 初回の一棟と持越しの追加個体は単独で公開して、通常巡回へ明け渡す。
		editPublishedBuildings_.insert(sameModel);
		if (!allowBatch || !hasTime() || !budget.maxResourceCreates || !budget.maxCopyBytes) return Step::Progress;
		const auto next = findNext(batchCursor, batchScanRemaining, sameModel);
		if (next == Step::WaitingForAssets || next == Step::Pending) return Step::Progress;
		if (next != Step::Progress) return next;
	}
	return Step::Pending;
}

void SceneObjectSystem::SyncSprites(const SceneDocument* document) {
	if (!document) {
		ClearSprites();
		return;
	}

	auto& textures = *TextureManager::GetInstance();
	std::unordered_set<uint64_t> requiredIds;
	for (const SceneEntity& entity : document->GetEntities()) {
		// 通常Playでも地上武器を含めて先にHUD画像を揃える。装備や描画からは読み込まない。
		if (const auto* weapon = FindEnabledComponent(entity, "PickupWeapon");
			weapon && !weapon->pickupWeaponIconTexturePath.empty()) {
			textures.LoadTexture(weapon->pickupWeaponIconTexturePath);
		}
		const SceneComponent* spriteRenderer =
			FindEnabledComponent(entity, "SpriteRenderer");
		if (!spriteRenderer || spriteRenderer->texturePath.empty()) {
			continue;
		}

		requiredIds.insert(entity.id);
		auto found = sprites_.find(entity.id);
		if (
			found != sprites_.end() &&
			found->second.texturePath != spriteRenderer->texturePath
		) {
			sprites_.erase(found);
			found = sprites_.end();
		}

		if (found == sprites_.end()) {
			if (!textures.LoadTexture(spriteRenderer->texturePath)) continue;
			SpriteRuntime runtime{};
			runtime.sprite = std::make_unique<Sprite>();
			if (!runtime.sprite->Initialize(
				SpriteCommon::GetInstance(),
				spriteRenderer->texturePath
			)) continue;
			runtime.texturePath = spriteRenderer->texturePath;
			found = sprites_.emplace(entity.id, std::move(runtime)).first;
		}

		Sprite* sprite = found->second.sprite.get();
		const Transform transform = ResolveScene2DTransform(*document, entity);
		sprite->SetPosition({ transform.translate.x, transform.translate.y });
		sprite->SetRotation(transform.rotate.z);
		sprite->SetSize({
			spriteRenderer->spriteSize.x * transform.scale.x,
			spriteRenderer->spriteSize.y * transform.scale.y
		});
		sprite->SetAnchorPoint(spriteRenderer->spriteAnchor);
		sprite->SetColor(spriteRenderer->spriteColor);
		sprite->SetIsFlipX(spriteRenderer->spriteFlipX);
		sprite->SetIsFlipY(spriteRenderer->spriteFlipY);
		if (!SceneUILayout::IsUIEntity(*document, entity) && IsEntityActiveInHierarchy(*document, entity)) {
			sprite->Update();
		}
	}

	for (auto iterator = sprites_.begin(); iterator != sprites_.end();) {
		if (!requiredIds.contains(iterator->first)) {
			iterator = sprites_.erase(iterator);
		} else {
			++iterator;
		}
	}
}

void SceneObjectSystem::BuildBindings(
	SceneDocument& document,
	std::vector<SceneRuntimeObjectBinding>& bindings
) {
	// 外部Systemへ渡す参照なので、所有コンテナの再配置後に必ず作り直す。
	bindings.clear();
	bindings.reserve(document.GetEntities().size());
	for (SceneEntity& entity : document.GetEntities()) {
		ModelRuntime* runtime = FindModelRuntime(entity.id);
		if (!runtime) {
			continue;
		}
		bindings.push_back(SceneRuntimeObjectBinding{
			entity.id,
			&entity,
			runtime->object.get(),
			runtime->hasCollider ? runtime->collider : nullptr,
		runtime->hasPhysicsBody
				? &runtime->physicsBody
				: nullptr
		});
	}
}

void SceneObjectSystem::ClearWeaponSwapAfterimages() {
	// この入口とFinalizeはUpdate/遷移境界で使う。前回PostDrawの完了前には呼ばない。
	afterimages_.reset();
}

void SceneObjectSystem::ResetWeaponSwapAfterimageActor(uint64_t entityId) {
	if (!afterimages_) return;
	for (auto& track : afterimages_->tracks) {
		if (track.actor == entityId || track.model == entityId) track = {};
	}
}

void SceneObjectSystem::UpdateWeaponSwapAfterimages(const SceneDocument& document,
	const SceneWeaponSwapAfterimageSettings& settings, uint64_t sceneInstance, uint64_t swapSerial,
	float realDelta, bool hitStopped, const Camera& camera, uint64_t playerRoot,
	const std::unordered_set<uint64_t>& liveEnemyRoots, uint64_t skipEntityId, bool hidePlayerModel) try {
	const uint64_t generation = document.GetContentGeneration();
	if (!settings.enabled || !settings.IsValid() || settings.opacity == 0.0f || !sceneInstance || !generation || !swapSerial) {
		ClearWeaponSwapAfterimages();
		return;
	}
	if (afterimages_ && (afterimages_->instance != sceneInstance || afterimages_->generation != generation ||
		afterimages_->swap != swapSerial || afterimages_->settings != settings)) ClearWeaponSwapAfterimages();
	if (!afterimages_) {
		afterimages_ = std::make_unique<AfterimageState>();
		afterimages_->instance = sceneInstance;
		afterimages_->generation = generation;
		afterimages_->swap = swapSerial;
		afterimages_->settings = settings;
	}
	auto& state = *afterimages_;
	state.player = playerRoot;
	const bool advance = !hitStopped && std::isfinite(realDelta) && realDelta > 0.0f;
	if (advance) state.clock += realDelta;

	struct Candidate {
		uint64_t actor, model;
		const ModelRuntime* runtime;
		Vector3 position;
		float distance;
	};
	std::array<Candidate, kAfterimageActors> selected{};
	size_t count = 0;
	const auto nearer = [&](const Candidate& a, const Candidate& b) {
		if ((a.actor == playerRoot) != (b.actor == playerRoot)) return a.actor == playerRoot;
		if (a.distance != b.distance) return a.distance < b.distance;
		return a.actor < b.actor;
	};
	for (const auto& entity : document.GetEntities()) {
		const auto* runtime = FindModelRuntime(entity.id);
		if (!runtime || !runtime->hasRenderer || !runtime->object || entity.id == skipEntityId ||
			!IsEntityActiveInHierarchy(document, entity)) continue;
		const SceneEntity* node = &entity;
		uint64_t actor = 0;
		for (size_t depth = 0; node && depth < document.GetEntities().size(); ++depth) {
			if (node->id == skipEntityId || spawnFrame_.blockedEntityIds.contains(node->id) ||
				node->name == "GroundWeaponMarker" || HasComponent(*node, "PickupWeapon") ||
				HasComponent(*node, "HitBox") || HasComponent(*node, "HurtBox") || HasComponent(*node, "WaterVolume")) break;
			if (FindEnabledComponent(*node, "PlayerBehavior") || FindEnabledComponent(*node, "EnemyBehavior")) {
				if ((node->id == playerRoot && !hidePlayerModel) || liveEnemyRoots.contains(node->id)) actor = node->id;
				break;
			}
			node = document.FindEntity(node->parentId);
		}
		if (!actor) continue;
		Matrix4x4 world{};
		Vector3 minimum{}, maximum{};
		if (!runtime->object->TryGetAfterimageGeometry(world, minimum, maximum) ||
			!AfterimageInView(Multiply(world, camera.GetViewProjectionMatrix()), minimum, maximum)) continue;
		const Vector3 position = AfterimagePosition(world);
		const float distance = AfterimageDistanceSquared(position, camera.GetTranslate());
		if (!std::isfinite(distance)) continue;
		const Candidate candidate{actor, entity.id, runtime, position, distance};
		auto end = selected.begin() + count;
		auto same = std::find_if(selected.begin(), end, [actor](const Candidate& value) { return value.actor == actor; });
		if (same != end) {
			// rootにMeshがなければ子Visualを選ぶ。装備などは祖先の判定で除外済み。
			if (entity.id != actor && (same->model == actor || same->model <= entity.id)) continue;
			*same = candidate;
		} else if (count < selected.size()) {
			selected[count++] = candidate;
		} else {
			if (!nearer(candidate, selected.back())) continue;
			selected.back() = candidate;
		}
		std::sort(selected.begin(), selected.begin() + count, nearer);
	}

	const auto matches = [](const AfterimageState::Track& track, const Candidate& candidate) {
		return track.actor == candidate.actor && track.model == candidate.model &&
			track.incarnation == candidate.runtime->replayIncarnation;
	};
	uint64_t cpuBytes = 0;
	for (auto& track : state.tracks) {
		if (!track.actor) continue;
		if (std::none_of(selected.begin(), selected.begin() + count, [&](const Candidate& c) { return matches(track, c); })) {
			track = {};
			continue;
		}
		for (auto& sample : track.samples) {
			if (sample.serial && state.clock - sample.observedAt >= settings.lifetimeSeconds) sample = {};
			cpuBytes += sample.cpuBytes;
		}
	}
	const auto trackFor = [&](const Candidate& c) -> AfterimageState::Track& {
		return *std::find_if(state.tracks.begin(), state.tracks.end(), [&](const auto& track) { return matches(track, c); });
	};
	for (size_t i = 0; i < count; ++i) {
		const auto& c = selected[i];
		if (std::none_of(state.tracks.begin(), state.tracks.end(), [&](const auto& track) { return matches(track, c); })) {
			auto& empty = *std::find_if(state.tracks.begin(), state.tracks.end(), [](const auto& track) { return !track.actor; });
			empty.actor = c.actor;
			empty.model = c.model;
			empty.incarnation = c.runtime->replayIncarnation;
			empty.lastPosition = c.position;
			empty.nextCapture = state.clock + settings.intervalSeconds;
			continue;
		}
		auto& track = trackFor(c);
		if (!advance || state.clock < track.nextCapture ||
			AfterimageDistanceSquared(track.lastPosition, c.position) < kAfterimageMovementSquared) continue;
		track.nextCapture = state.clock + settings.intervalSeconds;
		uint64_t estimate = 0;
		if (!c.runtime->object->EstimateReplayPoseBytes(c.runtime->modelPath, estimate) ||
			estimate > (kAfterimageCpuBytes - cpuBytes) / 2) continue;
		Object3d::ReplayPose pose;
		if (!c.runtime->object->CaptureReplayPose(c.runtime->modelPath, pose)) continue;
		auto& oldest = *std::min_element(track.samples.begin(), track.samples.end(), [](const auto& a, const auto& b) {
			return a.serial < b.serial;
		});
		// 置換前の姿勢と適用中の一時コピーも上限内に収める。
		cpuBytes = cpuBytes - oldest.cpuBytes + estimate * 2;
		oldest = {std::move(pose), state.clock, ++state.nextSample, estimate * 2};
		track.lastPosition = c.position;
	}
	if (!advance) return;

	// 前の主frameのGPU完了後だけ、枠のCB・skinned VBを書き換え／解放する。
	for (auto& slot : state.slots) {
		if (!slot.sample) continue;
		const bool live = std::any_of(state.tracks.begin(), state.tracks.end(), [&](const auto& track) {
			return std::any_of(track.samples.begin(), track.samples.end(), [&](const auto& sample) {
				return sample.serial == slot.sample;
			});
		});
		if (!live) slot.sample = 0;
	}
	for (size_t i = 0; i < count; ++i) {
		const auto& c = selected[i];
		auto& track = trackFor(c);
		AfterimageState::Sample* newest = nullptr;
		for (auto& sample : track.samples) {
			if (!sample.serial || (newest && sample.serial <= newest->serial)) continue;
			if (std::none_of(state.slots.begin(), state.slots.end(), [&](const auto& slot) { return slot.sample == sample.serial; }))
				newest = &sample;
		}
		if (!newest) continue;
		auto findIdle = [&](const auto& predicate) {
			return std::find_if(state.slots.begin(), state.slots.end(), [&](const auto& slot) { return !slot.sample && predicate(slot); });
		};
		auto reusable = findIdle([&](const auto& slot) { return slot.object && slot.modelKey == newest->pose.modelKey; });
		if (reusable != state.slots.end()) {
			if (reusable->object->ApplyReplayPose(newest->pose)) reusable->sample = newest->serial;
			else *newest = {};
			return;
		}
		uint64_t allocation = 0;
		if (!c.runtime->object->EstimateAfterimageGpuBytes(allocation) || allocation > kAfterimageGpuBytes) continue;
		auto free = findIdle([](const auto& slot) { return !slot.object; });
		if (free == state.slots.end()) free = findIdle([](const auto&) { return true; });
		if (free == state.slots.end()) continue;
		uint64_t bytes = 0, liveBytes = 0;
		for (const auto& slot : state.slots) {
			bytes += slot.bytes;
			if (slot.sample) liveBytes += slot.bytes;
		}
		if (allocation > kAfterimageGpuBytes - liveBytes) continue;
		bytes -= free->bytes;
		*free = {};
		// 未使用の異種モデル枠は、この更新で再利用できないので先に予算を戻す。
		for (auto& slot : state.slots) {
			if (allocation <= kAfterimageGpuBytes - bytes) break;
			if (slot.sample || !slot.object) continue;
			bytes -= slot.bytes;
			slot = {};
		}
		if (allocation > kAfterimageGpuBytes - bytes) continue;
		auto object = std::make_unique<Object3d>();
		if (object->TryInitializeReplay(Object3dCommon::GetInstance(), newest->pose, false)) {
			*free = {std::move(object), newest->pose.modelKey, allocation, newest->serial};
		} else {
			*newest = {};
		}
		return;
	}
} catch (const std::bad_alloc&) {
	ClearWeaponSwapAfterimages();
}

void SceneObjectSystem::DrawWeaponSwapAfterimages(const SceneDocument& document, const Camera& camera,
	uint64_t renderSerial, uint64_t skipEntityId, bool hidePlayerModel, float progress) {
	if (!std::isfinite(progress) || progress <= 0.0f || !afterimages_ || !renderSerial || afterimages_->drawnSerial == renderSerial ||
		afterimages_->generation != document.GetContentGeneration()) return;
	auto& state = *afterimages_;
	state.drawnSerial = renderSerial;
	// 入りの進行度は描画時の不透明度だけに掛け、採取や寿命の時計には渡さない。
	const float opacity = state.settings.opacity * (std::min)(progress, 1.0f);
	struct Draw { Object3d* object; float depth, opacity; uint64_t serial; };
	std::array<Draw, kAfterimageSlots> draws{};
	size_t count = 0;
	for (const auto& track : state.tracks) {
		if (!track.actor || track.actor == skipEntityId || track.model == skipEntityId ||
			(hidePlayerModel && track.actor == state.player) || spawnFrame_.blockedEntityIds.contains(track.model)) continue;
		const auto* entity = document.FindEntity(track.model);
		const auto* runtime = FindModelRuntime(track.model);
		if (!entity || !IsEntityActiveInHierarchy(document, *entity) || !runtime ||
			runtime->replayIncarnation != track.incarnation) continue;
		for (const auto& sample : track.samples) {
			if (!sample.serial) continue;
			const float fade = static_cast<float>(1.0 - (state.clock - sample.observedAt) / state.settings.lifetimeSeconds);
			if (fade <= 0.0f) continue;
			const auto slot = std::find_if(state.slots.begin(), state.slots.end(), [&](const auto& s) { return s.sample == sample.serial; });
			if (slot == state.slots.end()) continue;
			const float depth = Multiply(sample.pose.renderWorld, camera.GetViewMatrix()).m[3][2];
			if (std::isfinite(depth)) draws[count++] = {slot->object.get(), depth, opacity * fade, sample.serial};
		}
	}
	std::sort(draws.begin(), draws.begin() + count, [](const Draw& a, const Draw& b) {
		return a.depth != b.depth ? a.depth > b.depth : a.serial < b.serial;
	});
	for (size_t i = 0; i < count; ++i) draws[i].object->DrawAfterimage(camera, draws[i].opacity);
}

void SceneObjectSystem::ObserveReplaySubjects(const SceneDocument& document) {
	for (auto& [id, runtime] : models_) {
		const auto* entity = document.FindEntity(id);
		const bool active = entity && SceneEntityQuery::IsEntityActiveInHierarchy(document, *entity);
		if (active && !runtime.replayActive) runtime.replayIncarnation = nextReplayIncarnation_++;
		runtime.replayActive = active;
	}
}
void SceneObjectSystem::ResetReplayEntity(uint64_t id) {
	ResetWeaponSwapAfterimageActor(id);
	if (auto* runtime = FindModelRuntime(id)) runtime->replayIncarnation = nextReplayIncarnation_++;
}
bool SceneObjectSystem::EstimateReplayFrameBytes(const SceneDocument& document, uint64_t& out, uint64_t originOwner) const {
	uint64_t bytes = sizeof(SceneReplayFrame) * 4 + 256; // move中のframe値/末尾nodeの同時存在も含む。
	const auto limit = (std::numeric_limits<uint64_t>::max)();
	for (const auto& entity : document.GetEntities()) {
		const auto* runtime = FindModelRuntime(entity.id);
		if (!runtime || !runtime->hasRenderer || !IsEntityActiveInHierarchy(document, entity) || HasComponent(entity, "WaterVolume")) continue;
		uint64_t poseBytes = 0;
		if (!runtime->object || !runtime->object->EstimateReplayPoseBytes(runtime->modelPath, poseBytes)) return false;
		const uint64_t metadata = sizeof(SceneReplaySubject) * 4 + 128;
		if (poseBytes > limit - metadata || bytes > limit - poseBytes - metadata) return false;
		bytes += poseBytes + metadata;
        // posed boundsはt=0の死亡対象groupだけ。全対象・全sampleへ余分な予約を課さない。
        if (!originOwner || (entity.id != originOwner && !document.IsDescendantOf(entity.id,originOwner))) continue;
        const auto* cached = ModelManager::GetInstance()->FindModel(runtime->modelPath);
        if (!cached) return false;
        const uint64_t vertexScratch = uint64_t(cached->GetVertexCount()) * sizeof(SkinCluster::VertexInfluence);
        if (poseBytes > (limit-vertexScratch)/2) return false;
        const uint64_t boundsScratch = vertexScratch + poseBytes * 2;
        if (bytes > limit - boundsScratch) return false;
        bytes += boundsScratch;
	}
	out = bytes; return true;
}
bool SceneObjectSystem::CaptureReplaySubjects(const SceneDocument& document, SceneReplayHistorySystem& history, SceneReplayFrame& frame) const {
	size_t count = 0;
	for (const auto& entity : document.GetEntities()) {
		const auto* runtime = FindModelRuntime(entity.id);
		if (runtime && runtime->hasRenderer && IsEntityActiveInHierarchy(document, entity) && !HasComponent(entity, "WaterVolume")) ++count;
	}
	frame.subjects.reserve(count);
	for (const auto& entity : document.GetEntities()) {
		const auto* runtime = FindModelRuntime(entity.id);
		if (!runtime || !runtime->hasRenderer || !IsEntityActiveInHierarchy(document, entity) || HasComponent(entity, "WaterVolume")) continue;
		Object3d::ReplayPose pose;
		if (!runtime->object || !runtime->object->CaptureReplayPose(runtime->modelPath, pose)) return false;
		// 一人称のCamera用非表示は採取対象から除かない。影の対象条件も通常modelと共通。
		frame.subjects.push_back({entity.id, runtime->replayIncarnation, true, true,
			history.SharePose(entity.id, runtime->replayIncarnation, std::move(pose))});
        if (history.Status().sampleCount == 0 && (entity.id == frame.identity.owner ||
            document.IsDescendantOf(entity.id, frame.identity.owner))) {
            SceneReplayOriginSubject origin; origin.entityId=entity.id;
            if (!Object3d::ComputeReplayBounds(*frame.subjects.back().pose, origin.bounds)) return false;
            frame.originSubjects.push_back(origin);
        }
	}
	return true;
}

bool SceneObjectSystem::PrepareModelFractureFile(const std::string& fracturePath, const std::string& sourceModelKey,
	Camera& camera, std::string& diagnostic) {
	auto* source = ModelManager::GetInstance()->FindModel(sourceModelKey);
	if (!source) {
		diagnostic = "Fracture requires a published source model.";
		return false;
	}
	if (fractures_) {
		const auto found = fractures_->assets.find(fracturePath);
		if (found != fractures_->assets.end()) {
			diagnostic = found->second.sourceModel == source ? "" : "Fracture key belongs to another source.";
			return diagnostic.empty();
		}
	}
	ModelFracture::Asset asset;
	return ModelFracture::Load(fracturePath, sourceModelKey, source->GetModelData(), asset, diagnostic) &&
		PrepareModelFracture(fracturePath, asset, sourceModelKey, camera, diagnostic);
}

bool SceneObjectSystem::PrepareModelFracture(const std::string& assetKey, const ModelFracture::Asset& asset,
	const std::string& sourceModelKey, Camera& camera, std::string& diagnostic) {
	auto* manager = ModelManager::GetInstance();
	const auto* source = manager->FindModel(sourceModelKey);
	if (assetKey.empty() || !source || source != manager->FindModel(asset.sourceModel) || source->HasSkinning() ||
		source->HasVendingGlass() || source->HasMaterialLoadFailure() || source->GetMaterialSlots().size() > 8 ||
		std::any_of(source->GetMaterialSlots().begin(), source->GetMaterialSlots().end(),
			[](const Model::MaterialSlot& slot) { return slot.baseColor.w < 1.0f; })) {
		diagnostic = "Fracture requires the matching published opaque rigid source model.";
		return false;
	}

	try {
		if (!fractures_) fractures_ = std::make_unique<FractureState>();
		auto& state = *fractures_;
		if (const auto found = state.assets.find(assetKey); found != state.assets.end()) {
			diagnostic = found->second.sourceModel == source ? "" : "Fracture key belongs to another source.";
			return diagnostic.empty();
		}
		if (state.assets.size() >= FractureState::kMaxAssets ||
			asset.pieces.size() > FractureState::kMaxPieces - state.preparedPieces) {
			diagnostic = "The scene fracture resource limit was reached.";
			return false;
		}
		if (!ModelFracture::Validate(asset, source->GetModelData(), diagnostic)) return false;

		// ModelとObject3dはcommitted upload buffer。小さい定数バッファも配置粒度単位で数える。
		constexpr uint64_t align = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		const auto allocated = [align](uint64_t bytes) { return ((bytes + align - 1) / align) * align; };
		const uint64_t materials = source->GetMaterialSlots().size() + 1;
		// 破片は主ビューの一対を基本3本とは別に固定する。
		const uint64_t constants = (materials + FractureState::kCopies * (5 + materials)) * align;
		uint64_t preparedBytes = 0;
		for (const auto& piece : asset.pieces)
			preparedBytes += constants + allocated(piece.vertices.size() * sizeof(Model::VertexData)) +
				allocated(piece.indices.size() * sizeof(uint32_t));
		if (preparedBytes > FractureState::kMaxPreparedBytes - state.preparedBytes) {
			diagnostic = "The scene fracture GPU memory budget was reached.";
			return false;
		}

		constexpr char kWhite[] = "resources/human/white.png";
		constexpr char kEnvironment[] = "resources/rostock_laage_airport_4k.dds";
		auto* textures = TextureManager::GetInstance();
		if ((!textures->HasTexture(kWhite) && !textures->LoadTexture(kWhite)) || !textures->HasTexture(kEnvironment)) {
			diagnostic = "Fracture default material resources are unavailable.";
			return false;
		}

		FractureState::Asset candidate;
		candidate.sourceModel = source;
		candidate.sourceModelKey = sourceModelKey;
		candidate.initialSpeedScale = asset.initialSpeedScale;
		candidate.pieces.reserve(asset.pieces.size());
		for (const auto& piece : asset.pieces) {
			Model::PreparedModelData prepared;
			auto& data = prepared.model;
			data.vertices = piece.vertices;
			data.indices = piece.indices;
			data.subMeshes = piece.subMeshes;
			data.rootNode.localMatrix = MakeIdentity4x4();
			data.materials = source->GetMaterialSlots();
			const uint32_t cutSlot = static_cast<uint32_t>(data.materials.size());
			data.materials.push_back({"Fracture interior", asset.recipe.cutColor, kWhite});
			for (auto& range : data.subMeshes)
				if (range.materialIndex == ModelFracture::kCutMaterial) range.materialIndex = cutSlot;

			// 断面と外面を同じModelのスロットに載せ、材質上書きは各表示個体にだけ持たせる。
			const uint64_t bytes = data.vertices.size() * sizeof(Model::VertexData) + data.indices.size() * sizeof(uint32_t);
			std::unique_ptr<ModelBuild> build;
			std::unique_ptr<Model> preparedPiece;
			FractureState::Piece output;
			if (!manager->TryBeginPrepared(prepared, build, diagnostic) ||
				Model::StepPrepared(*build, {bytes + 4096, 16}, diagnostic) != PreparedBuildStep::Ready ||
				!Model::TryTakePrepared(*build, preparedPiece)) {
				if (diagnostic.empty()) diagnostic = "Fracture geometry could not be published in its preparation budget.";
				return false;
			}
			output.model = std::move(preparedPiece);
			output.pivot = piece.pivot;
			for (auto& object : output.objects) {
				object = std::make_unique<Object3d>();
				if (!object->BeginPreparedInitialize(*Object3dCommon::GetInstance(), camera, output.model.get(),
					kEnvironment, diagnostic)) return false;
				SceneRuntimePrepareBudget budget{1, 16, 4096};
				RuntimePrepareStep step;
				do {
					step = object->StepPreparedInitialize(budget, diagnostic);
				} while (step == RuntimePrepareStep::Progress);
				if (step != RuntimePrepareStep::Ready) {
					if (diagnostic.empty()) diagnostic = "A fracture draw slot exceeded its preparation budget.";
					return false;
				}
				object->SetFractureModelOwner(output.model);
			}
			candidate.pieces.push_back(std::move(output));
		}
		state.assets.emplace(assetKey, std::move(candidate));
		state.preparedPieces += asset.pieces.size();
		state.preparedBytes += preparedBytes;
		diagnostic.clear();
		return true;
	} catch (const std::bad_alloc&) {
		diagnostic = "Fracture resources could not be allocated.";
		return false;
	}
}

bool SceneObjectSystem::SpawnModelFracture(const std::string& assetKey, const Object3d& source, uint64_t eventSerial,
	const Vector3& impactPosition, const Vector3& impactDirection, const Matrix4x4* objectWorldAtContact,
	std::optional<float> previewInitialSpeedScale) {
	const auto finite = [](const Vector3& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); };
	if (!fractures_ || !eventSerial || !finite(impactPosition) || !finite(impactDirection)) return false;
	auto& state = *fractures_;
	const auto found = state.assets.find(assetKey);
	if (found == state.assets.end()) return false;
	auto& asset = found->second;
	const float initialSpeedScale = previewInitialSpeedScale.value_or(asset.initialSpeedScale);
	if (!std::isfinite(initialSpeedScale) || initialSpeedScale < 0.25f || initialSpeedScale > 4.0f) return false;
	for (const auto& event : asset.recent)
		if (event.source == &source && event.serial == eventSerial) return false;

	try {
		Object3d::ReplayPose pose;
		if (!source.CaptureReplayPose(asset.sourceModelKey, pose) ||
			std::any_of(pose.materials.begin(), pose.materials.end(),
				[](const Object3d::ReplayMaterial& slot) { return slot.color.w < 1.0f; })) return false;
		if (objectWorldAtContact && !source.TryResolveRigidFractureWorld(*objectWorldAtContact, pose.renderWorld)) return false;
		const auto oldBeforeNew = [](const FractureState::Group& a, const FractureState::Group& b) {
			if (a.active != b.active) return !a.active;
			return a.order < b.order;
		};
		const auto chosen = std::min_element(asset.groups.begin(), asset.groups.end(), oldBeforeNew);
		const size_t slot = static_cast<size_t>(chosen - asset.groups.begin());
		chosen->active = false;
		const auto unitDirection = [](const Vector3& value) {
			const float length = std::hypot(value.x, value.y, value.z);
			return std::isfinite(length) && length > 0.001f ? Math::Multiply(value, 1.0f / length) : Vector3{};
		};
		const Vector3 impulse = unitDirection(impactDirection);
		for (size_t i = 0; i < asset.pieces.size(); ++i) {
			auto& piece = asset.pieces[i];
			auto& motion = piece.motion[slot];
			// Geometryがpivot相対なので、元の描画Worldの前に戻すだけで時刻0の外面が一致する。
			motion.initial = Multiply(MakeTranslateMatrix(piece.pivot), pose.renderWorld);
			if (!piece.objects[slot]->ApplyRigidFracturePose(pose, motion.initial)) return false;
			const auto& point = motion.initial.m[3];
			const float angle = 2.39996323f * static_cast<float>(i);
			const Vector3 radial = unitDirection({point[0] - impactPosition.x, point[1] - impactPosition.y, point[2] - impactPosition.z});
			const Vector3 initialVelocity = Math::Add(Math::Add(Math::Multiply(impulse, 3.0f), Math::Multiply(radial, 2.5f)),
				{std::cos(angle) * 1.2f, 2.5f, std::sin(angle) * 1.2f});
			// 合成初速を発生時に一度だけ確定し、その後の戦闘時計や重力には倍率を掛けない。
			motion.velocity = Math::Multiply(initialVelocity, initialSpeedScale);
			motion.spin = {3.0f * std::cos(angle), 2.0f * std::sin(angle), 1.5f};
		}
		*chosen = {++state.nextOrder, 0.0f, true};
		asset.recent[asset.nextRecent++ % asset.recent.size()] = {&source, eventSerial};
		return true;
	} catch (const std::bad_alloc&) {
		return false;
	}
}

void SceneObjectSystem::AdvanceModelFractures(float combatDeltaSeconds) {
	if (!fractures_ || !std::isfinite(combatDeltaSeconds) || combatDeltaSeconds <= 0.0f) return;
	for (auto& entry : fractures_->assets) {
		auto& asset = entry.second;
		for (size_t slot = 0; slot < asset.groups.size(); ++slot) {
			auto& group = asset.groups[slot];
			if (!group.active) continue;
			group.age += combatDeltaSeconds;
			const float t = group.age;
			if (t >= FractureState::kLifetime) { group.active = false; continue; }
			for (auto& piece : asset.pieces) {
				const auto& motion = piece.motion[slot];
				auto world = motion.initial;
				const Vector3 pivot{world.m[3][0], world.m[3][1], world.m[3][2]};
				world.m[3][0] = world.m[3][1] = world.m[3][2] = 0.0f;
				// 回転は支点回りのワールド空間。原本の非一様スケールや鏡映を分解しない。
				world = Multiply(world, Multiply(MakeRotateXMatrix(motion.spin.x * t),
					Multiply(MakeRotateYMatrix(motion.spin.y * t), MakeRotateZMatrix(motion.spin.z * t))));
				world.m[3][0] = pivot.x + motion.velocity.x * t;
				world.m[3][1] = pivot.y + motion.velocity.y * t - 5.0f * t * t;
				world.m[3][2] = pivot.z + motion.velocity.z * t;
				piece.objects[slot]->SetRigidFractureWorld(world);
			}
		}
	}
}

void SceneObjectSystem::DrawModelFractures(Camera& camera) const {
	if (!fractures_) return;
	for (const auto& entry : fractures_->assets) {
		const auto& asset = entry.second;
		for (size_t slot = 0; slot < asset.groups.size(); ++slot) {
			if (!asset.groups[slot].active) continue;
			for (const auto& piece : asset.pieces) {
				auto& object = *piece.objects[slot];
				object.UpdateForCamera(&camera);
				object.Draw();
			}
		}
	}
}

void SceneObjectSystem::ClearModelFractures(bool releasePrepared) {
	// 変更／破棄は通常PostDrawが同提出を完了した後だけ。Draw中に枠を再利用しない。
	if (releasePrepared) {
		fractures_.reset();
		return;
	}
	if (!fractures_) return;
	for (auto& entry : fractures_->assets) {
		entry.second.groups = {};
		entry.second.recent = {};
		entry.second.nextRecent = 0;
	}
}

void SceneObjectSystem::ApplyRenderCamera(Camera* camera) {
	if (visualBackground_ && visualBackground_->ready) visualBackground_->objects.ApplyRenderCamera(camera);
	ApplySpawnPresentation();
	Object3dCommon::GetInstance()->SetDefaultCamera(camera);
	for (auto& [entityId, runtime] : models_) {
		(void)entityId;
		if (runtime.object) {
			runtime.object->UpdateForCamera(camera);
		}
	}
}

void SceneObjectSystem::SetSpawnPresentationFrame(SceneSpawnFrame frame) {
	spawnFrame_ = std::move(frame);
}

void SceneObjectSystem::ApplySpawnPresentation() {
	// 前Frameの対象も必ず解除する。Modelの作り直しや世代差替えへ倍率を持ち越さない。
	for (auto& [id, runtime] : models_) {
		(void)id;
		if (runtime.object) runtime.object->SetRenderWorldDelta(MakeIdentity4x4());
	}
	if (spawnFrame_.documentGeneration == 0 || !modelDocument_ || spawnFrame_.documentGeneration != modelDocument_->GetContentGeneration()) return;
	for (const auto& visual : spawnFrame_.visuals) {
		const auto* root = modelDocument_->FindEntity(visual.rootEntityId);
		const auto* rootObject = FindObject(visual.rootEntityId);
		if (!root || !root->active || !rootObject || !std::isfinite(visual.scale) || visual.scale < 0.0f || visual.scale > 1.0f) continue;
		const auto& world = rootObject->GetWorldMatrix();
		const Vector3 p{world.m[3][0], world.m[3][1], world.m[3][2]};
		const Matrix4x4 delta = Multiply(Multiply(MakeTranslateMatrix({-p.x, -p.y, -p.z}),
			MakeScaleMatrix({visual.scale, visual.scale, visual.scale})), MakeTranslateMatrix(p));
		for (const auto& entity : modelDocument_->GetEntities()) {
			uint64_t id = entity.id;
			for (size_t depth = 0; id && depth <= modelDocument_->GetEntities().size(); ++depth) {
				if (id == root->id) {
					if (auto* object = FindObject(entity.id)) object->SetRenderWorldDelta(delta);
					break;
				}
				const auto* ancestor = modelDocument_->FindEntity(id);
				id = ancestor ? ancestor->parentId : 0;
			}
		}
	}
}

void SceneObjectSystem::PrepareModelDraw() const {
	Object3dCommon::GetInstance()->SetCommonRenderState();
}

bool SceneObjectSystem::DrawModels(
	const SceneDocument& document,
	uint64_t skipEntityId,
	bool hidePlayerModel,
	const std::unordered_map<uint64_t, float>& modelVisibility,
	SceneRenderTarget* mainTarget,
	const std::function<bool(const SceneEntity&)>& isOutlineTarget,
	const Matrix4x4* view,
	const std::function<void()>& restoreLighting
) const {
	if (visualBackground_ && visualBackground_->ready && visualBackground_->source == document.GetResolvedVisualBackground()) {
		visualBackground_->objects.DrawModels(*visualBackground_->document, 0, false, {});
	}
	auto* common = Object3dCommon::GetInstance();
	const bool canFade = view && restoreLighting && common->IsContinuousFadeReady(false);
	const bool canUseLegacy = isOutlineTarget && common->IsOcclusionReady();
	bool collect = mainTarget && !modelVisibility.empty() && (canFade || canUseLegacy);
	struct Submission {
		Object3d* object;
		uint64_t entityId;
		uint64_t fadeOwnerId;
		float coverage;
		bool building;
		bool target;
		bool deferredGlass = false;
	};
	std::vector<Submission> models;
	if (collect) {
		try {
			models.reserve(document.GetEntities().size());
		} catch (const std::bad_alloc&) {
			collect = false;
		}
	}
	bool hasBuilding = false;
	bool hasBuildingAttachments = false;
	bool hasTarget = false;
	const auto drawNormally = [](Object3d& object, float coverage) {
		if (coverage < 1.0f) object.DrawWithCoverage(coverage);
		else object.Draw();
	};
	for (const SceneEntity& entity : document.GetEntities()) {
		if (entity.id == skipEntityId || !IsEntityActiveInHierarchy(document, entity) ||
			HasComponent(entity, "WaterVolume") || (hidePlayerModel && HasComponent(entity, "PlayerBehavior"))) continue;
		auto* object = FindObject(entity.id);
		if (!object || !object->HasDrawableModel()) continue;
		auto found = modelVisibility.find(entity.id);
		// 棟直下の外壁などは親棟の判定を使う。子の境界で別のフェードを開始しない。
		if (found == modelVisibility.end() && entity.parentId && entity.parentId != skipEntityId) {
			const auto parent = modelVisibility.find(entity.parentId);
			if (parent != modelVisibility.end()) {
				const auto* owner = FindObject(parent->first);
				if (owner && owner->HasDrawableModel()) found = parent;
			}
		}
		const float coverage = found == modelVisibility.end() ? 1.0f : found->second;
		if (!(coverage > 0.0f)) continue;
		if (!collect) {
			drawNormally(*object, coverage);
			continue;
		}
		const bool building = coverage < 1.0f;
		const uint64_t fadeOwnerId = building ? found->first : 0;
		const bool target = !building && isOutlineTarget && isOutlineTarget(entity);
		hasBuilding |= building;
		hasBuildingAttachments |= building && fadeOwnerId != entity.id;
		hasTarget |= target;
		models.push_back({object, entity.id, fadeOwnerId, coverage, building, target});
	}

	if (!collect) return false;
	using Pass = Object3dCommon::OcclusionPass;
	using Composite = Object3dCommon::OcclusionCompositePass;
	const auto drawOutline = [&](bool continuous) {
		mainTarget->BeginOcclusionObjects();
		for (const auto& model : models) {
			if (!model.building) model.object->DrawForOcclusion(Pass::ObjectDepthTag, model.target);
		}
		mainTarget->BeginOcclusionBuildings();
		for (const auto& model : models) {
			if (model.building) model.object->DrawForOcclusion(Pass::BuildingDepth, false);
		}
		D3D12_GPU_DESCRIPTOR_HANDLE inputs[4]{};
		mainTarget->BeginOcclusionComposite(inputs, !continuous);
		common->DrawOcclusionComposite(inputs, continuous ? Composite::ContinuousOutline : Composite::LegacyOutline);
		mainTarget->EndOcclusionComposite();
		common->SetCommonRenderState();
	};

	struct Layer {
		size_t submissionIndex;
		float depth;
	};
	std::vector<Layer> layers;
	bool continuous = hasBuilding && canFade && common->IsContinuousFadeReady(hasTarget);
	if (continuous) {
		try {
			layers.reserve(models.size());
		} catch (const std::bad_alloc&) {
			continuous = false;
		}
	}
	if (continuous) {
		for (size_t i = 0; i < models.size(); ++i) {
			auto& model = models[i];
			model.deferredGlass = !model.building && model.object->HasVendingGlassSubset();
			if (!model.building && !model.deferredGlass) continue;
			if (model.building && model.fadeOwnerId != model.entityId) continue;
			float depth = 0.0f;
			if (!model.object->TryGetFadeSortDepth(*view, model.deferredGlass, depth)) {
				continuous = false;
				break;
			}
			layers.push_back({i, depth});
		}
	}
	// 色の提出前に補助深度を先に確保し、一時層の確保失敗時にも旧経路を使えるようにする。
	const bool outlineReady = hasBuilding && hasTarget && (continuous || canUseLegacy) &&
		mainTarget->PrepareOcclusion();
	if (continuous && (!hasTarget || outlineReady) && mainTarget->PrepareFadeLayer()) {
		std::sort(layers.begin(), layers.end(), [](const Layer& a, const Layer& b) {
			if (a.depth != b.depth) return a.depth > b.depth;
			return a.submissionIndex < b.submissionIndex;
		});
		for (const auto& model : models) {
			if (model.building) continue;
			if (model.deferredGlass) model.object->DrawWithoutVendingGlass();
			else model.object->Draw();
		}
		for (const auto& layer : layers) {
			const auto& model = models[layer.submissionIndex];
			if (model.deferredGlass) {
				model.object->DrawVendingGlass();
				continue;
			}
			mainTarget->BeginFadeLayer();
			model.object->DrawForOcclusion(Pass::FadeLayer, false, model.coverage);
			// 同じ棟の壁を別に合成すると、重なる画素にcoverageが二度掛かる。
			if (hasBuildingAttachments) {
				for (const auto& attachment : models) {
					if (attachment.fadeOwnerId == model.entityId && attachment.entityId != model.entityId) {
						attachment.object->DrawForOcclusion(Pass::FadeLayer, false, model.coverage);
					}
				}
			}
			D3D12_GPU_DESCRIPTOR_HANDLE inputs[4]{};
			mainTarget->BeginFadeLayerComposite(inputs);
			common->DrawOcclusionComposite(inputs, Composite::FadeLayer);
			mainTarget->EndOcclusionComposite();
			// フルスクリーン合成で署名が変わるため、次の材質描画の照明を戻す。
			common->SetCommonRenderState();
			restoreLighting();
		}
		if (hasTarget) drawOutline(true);
		return true;
	}

	if (canUseLegacy && outlineReady) {
		mainTarget->ClearOcclusionStencil();
		for (const auto& model : models) {
			model.object->DrawForOcclusion(Pass::MainColor, model.building, model.coverage);
		}
		drawOutline(false);
		return true;
	}
	for (const auto& model : models) drawNormally(*model.object, model.coverage);
	return false;
}

void SceneObjectSystem::DrawSprites(
	const SceneDocument& document,
	uint64_t skipEntityId
) const {
	if (sprites_.empty()) {
		return;
	}

	SpriteCommon::GetInstance()->SetCommonRenderState();
	for (const SceneEntity& entity : document.GetEntities()) {
		const auto found = sprites_.find(entity.id);
		if (
			entity.id != skipEntityId &&
			!SceneUILayout::IsUIEntity(document, entity) &&
			found != sprites_.end() &&
			IsEntityActiveInHierarchy(document, entity) &&
			found->second.sprite
		) {
			found->second.sprite->Draw();
		}
	}
}

void SceneObjectSystem::DrawUISprite(uint64_t entityId, const Matrix4x4& unitQuadToClip,
	const Vector4& color, SpriteCommon::OutputTarget target, bool editorView, std::vector<Matrix4x4>* hudQuads) const {
	const auto found = sprites_.find(entityId);
	if (found == sprites_.end() || !found->second.sprite) return;
	SpriteCommon::GetInstance()->SetCommonRenderState(target, true);
	found->second.sprite->UpdateUI(unitQuadToClip, color);
	if (found->second.sprite->Draw(editorView) && hudQuads && color.w > 0.0f) {
		hudQuads->push_back(unitQuadToClip);
	}
}

void SceneObjectSystem::CollectShadowCasters(
	const SceneDocument& document,
	bool hidePlayerModel,
	std::vector<Object3d*>& shadowCasters
) const {
	if (visualBackground_ && visualBackground_->ready && visualBackground_->source == document.GetResolvedVisualBackground()) {
		visualBackground_->objects.CollectShadowCasters(*visualBackground_->document, false, shadowCasters);
	}
	shadowCasters.reserve(shadowCasters.size() + models_.size());
	if (fractures_) {
		for (const auto& entry : fractures_->assets) {
			const auto& asset = entry.second;
			for (size_t slot = 0; slot < asset.groups.size(); ++slot)
				if (asset.groups[slot].active)
					for (const auto& piece : asset.pieces) shadowCasters.push_back(piece.objects[slot].get());
		}
	}
	for (const SceneEntity& entity : document.GetEntities()) {
		if (
			!IsEntityActiveInHierarchy(document, entity) ||
			HasComponent(entity, "WaterVolume") ||
			(hidePlayerModel && HasComponent(entity, "PlayerBehavior"))
		) {
			continue;
		}
		if (Object3d* object = FindObject(entity.id)) {
			shadowCasters.push_back(object);
		}
	}
}

Object3d* SceneObjectSystem::FindObject(uint64_t entityId) const {
	const ModelRuntime* runtime = FindModelRuntime(entityId);
	return runtime ? runtime->object.get() : nullptr;
}

Object3d* SceneObjectSystem::FindObjectByName(
	const SceneDocument* document,
	const char* name
) const {
	if (!document || !name) {
		return nullptr;
	}
	const SceneEntity* entity = document->FindEntityByName(name);
	return entity ? FindObject(entity->id) : nullptr;
}

SceneObjectSystem::ModelRuntime* SceneObjectSystem::FindModelRuntime(
	uint64_t entityId
) {
	const auto found = models_.find(entityId);
	return found == models_.end() ? nullptr : &found->second;
}

const SceneObjectSystem::ModelRuntime* SceneObjectSystem::FindModelRuntime(
	uint64_t entityId
) const {
	const auto found = models_.find(entityId);
	return found == models_.end() ? nullptr : &found->second;
}

const SceneObjectSystem::ModelRuntime* SceneObjectSystem::FindDebugColliderRuntime(uint64_t entityId) const {
	if (const auto* model = FindModelRuntime(entityId)) return model;
	const auto found = editColliderPreviews_.find(entityId);
	return found == editColliderPreviews_.end() ? nullptr : &found->second.settings;
}

void SceneObjectSystem::ClearModels() {
	ClearModelFractures(true);
	ClearWeaponSwapAfterimages();
	preparedObject_.reset();
	preparedCamera_ = nullptr;
	preparedModelCursor_ = 0;
	preparedModelStates_.clear(); preparedDocumentGeneration_ = preparedAssetRevision_ = 0;
	preparedEntityCount_ = preparedLocalReady_ = preparedScanRemaining_ = preparedBindingCursor_ = 0;
	preparedIndexed_ = preparedFinalScan_ = false; preparedBindingStage_ = PreparedBindingStage::Verify;
	preparedWorldStack_.clear(); preparedWorldDone_.clear(); preparedWorldVisiting_.clear(); preparedInitialPose_.clear();
	ClearDeathContinuation();
	spawnFrame_ = {};
	modelDocument_ = nullptr;
	models_.clear();
}

void SceneObjectSystem::ClearSprites() {
	preparedSprite_.reset();
	preparedSpriteCursor_ = 0;
	sprites_.clear();
}

void SceneObjectSystem::Finalize() {
	visualBackground_.reset();
	editCandidate_ = {};
	editObjectCursor_ = 0;
	editObjectGeneration_ = 0;
	editPublishedBuildings_.clear();
	failedEditMeshes_.clear();
	failedEditSprites_.clear();
	editColliderPreviews_.clear();
	ClearSprites();
	ClearModels();
}

void SceneObjectSystem::BeginDeathContinuation(const std::unordered_set<uint64_t>& participants,
	const std::unordered_set<uint64_t>& attackTargets) {
	ClearDeathContinuation(); deathContinuation_ = true;
	for (uint64_t id : participants) {
		auto* runtime = FindModelRuntime(id);
		if (!runtime || !runtime->object || !runtime->animatorInitialized) continue;
		deathParticipants_.insert(id);
		if (attackTargets.contains(id)) {
			deathAttackTargets_.insert(id); runtime->object->SetAnimationLoop(false);
		}
	}
}
void SceneObjectSystem::ResetDeathContinuationEntity(uint64_t id) {
	if (deathAttackTargets_.erase(id)) {
		if (auto* runtime = FindModelRuntime(id); runtime && runtime->object) runtime->object->SetAnimationLoop(runtime->animatorLoop);
	}
	deathParticipants_.erase(id);
}
void SceneObjectSystem::ClearDeathContinuation() {
	for (uint64_t id : deathAttackTargets_) {
		if (auto* runtime = FindModelRuntime(id); runtime && runtime->object) runtime->object->SetAnimationLoop(runtime->animatorLoop);
	}
	deathParticipants_.clear(); deathAttackTargets_.clear(); deathContinuation_ = false;
}

bool SceneObjectSystem::TryGetReplayFraming(const SceneDocument& document, uint64_t owner, SceneReplayFramingBasis& out) const {
    const auto* object=FindObject(owner);
    if (!object) return false;
    SceneReplayFramingBasis basis; basis.world=object->GetWorldMatrix();
    for (const auto& entity : document.GetEntities()) {
        if ((entity.id!=owner && !document.IsDescendantOf(entity.id,owner)) || !IsEntityActiveInHierarchy(document,entity) ||
            HasComponent(entity,"WaterVolume")) continue;
        const auto* runtime=FindModelRuntime(entity.id);
        if (!runtime || !runtime->hasRenderer || !runtime->object) continue;
        Object3d::ReplayPose pose; Object3d::ReplayBounds bounds;
        if (!runtime->object->CaptureReplayPose(runtime->modelPath,pose) || !Object3d::ComputeReplayBounds(pose,bounds) || !bounds.valid) return false;
        if (!basis.valid) { basis.min=bounds.min; basis.max=bounds.max; basis.valid=true; }
        else {
            basis.min={(std::min)(basis.min.x,bounds.min.x),(std::min)(basis.min.y,bounds.min.y),(std::min)(basis.min.z,bounds.min.z)};
            basis.max={(std::max)(basis.max.x,bounds.max.x),(std::max)(basis.max.y,bounds.max.y),(std::max)(basis.max.z,bounds.max.z)};
        }
    }
    if (!basis.valid) return false;
    out=basis; return true;
}

void SceneObjectSystem::RefreshTransforms(const SceneDocument& document, const std::vector<uint64_t>& changedTargets) {
	std::unordered_set<uint64_t> updated, visiting;
	std::function<void(uint64_t)> refresh = [&](uint64_t id) {
		if (updated.contains(id) || !visiting.insert(id).second) return;
		const auto* entity = document.FindEntity(id);
		auto* runtime = FindModelRuntime(id);
		if (entity && runtime && runtime->object) {
			if (entity->parentId) refresh(entity->parentId);
			auto& transform = runtime->object->GetTransform();
			const auto local = SceneTransformResolver::ResolveVisualLocalTransform(document, *entity);
			transform.translate = local.translate; transform.scale = local.scale;
			transform.useQuaternionRotation = true; transform.quaternionRotate = local.rotate;
			runtime->object->Update();
		}
		visiting.erase(id); updated.insert(id);
	};
	for (const auto& entity : document.GetEntities()) {
		for (uint64_t id : changedTargets) if (entity.id == id || document.IsDescendantOf(entity.id, id)) { refresh(entity.id); break; }
	}
}

void SceneObjectSystem::RefreshSwordLandingPose(const SceneDocument& document, uint64_t owner, uint64_t weapon,
	const SceneAttackRunnerSystem& attacks) {
	std::vector<uint64_t> roots;
	if (owner) roots.push_back(owner);
	if (weapon && weapon != owner) roots.push_back(weapon);
	for (const auto id : roots) {
		if (auto* runtime = FindModelRuntime(id); runtime && runtime->object) {
			float time = 0.0f;
			const auto* clip = runtime->hasAnimator
				? attacks.GetBodyAnimation(id, document.GetContentGeneration(), time) : nullptr;
			runtime->object->SampleAttackBody(clip, time);
		}
	}
	// 既存の親子順に骨とTransformを再計算し、後続のAttachmentに渡す。
	RefreshTransforms(document, roots);
}
