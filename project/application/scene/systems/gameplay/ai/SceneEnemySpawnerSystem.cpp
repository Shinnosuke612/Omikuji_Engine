// 役割: 敵Prefabの生成/再利用と出現時計を所有し、参加制限を値snapshotで公開する。
#include "SceneEnemySpawnerSystem.h"

#include "../../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../../engine/scene/SceneTransformResolver.h"
#include "../../../../../engine/3d/ModelManager.h"
#include "../../../../../engine/collision/OBBCollider.h"
#include "../../../../../engine/collision/SphereCollider.h"
#include "../../../../../engine/math/Math.h"
#include "../../../../../engine/math/Quaternion.h"
#include "../../../../../engine/utility/EditableResourcePath.h"
#include "../../../../../engine/utility/StringUtility.h"
#include "../../../../../engine/utility/Logger.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>
#include <utility>
#if defined(DEVELOPMENT)
#include <format>
#endif

namespace {
	bool WithinBranch(const SceneDocument& document, uint64_t id, uint64_t rootId) {
		for (size_t depth = 0; id && depth <= document.GetEntities().size(); ++depth) {
			if (id == rootId) return true;
			const auto* entity = document.FindEntity(id);
			if (!entity) return false;
			id = entity->parentId;
		}
		return false;
	}
	bool ActiveInHierarchy(const SceneDocument& document, uint64_t id) {
		for (size_t depth = 0; id && depth <= document.GetEntities().size(); ++depth) {
			const auto* entity = document.FindEntity(id);
			if (!entity || !entity->active) return false;
			id = entity->parentId;
		}
		return id == 0;
	}
	bool ValidSettings(const SceneEnemySpawnPoint& settings) {
		return (settings.spawnAppearance == "Instant" || settings.spawnAppearance == "ScaleUp") &&
			(settings.spawnCurve == "Linear" || settings.spawnCurve == "EaseOutCubic") &&
			std::isfinite(settings.spawnStartScale) && settings.spawnStartScale >= 0.0f &&
			settings.spawnStartScale <= 1.0f && std::isfinite(settings.spawnDuration) &&
			(settings.spawnAppearance != "ScaleUp" || settings.spawnDuration > 0.0f);
	}

	bool Finite(const Vector3& p) {
		return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
	}

	bool SameSpawnViewSource(const SceneDistributedSpawnView& a, const SceneDistributedSpawnView& b) {
		return std::tie(a.sceneInstance, a.documentGeneration, a.cameraEntity, a.cameraPath, a.firstPerson, a.aspect) ==
			std::tie(b.sceneInstance, b.documentGeneration, b.cameraEntity, b.cameraPath, b.firstPerson, b.aspect);
	}

	template<class IncludePoint>
	void IncludeTransformedBox(const Vector3& min, const Vector3& max, const Matrix4x4& world, IncludePoint includePoint) {
		for (float x : {min.x, max.x}) for (float y : {min.y, max.y}) for (float z : {min.z, max.z}) {
			includePoint(Vector3{
				x * world.m[0][0] + y * world.m[1][0] + z * world.m[2][0] + world.m[3][0],
				x * world.m[0][1] + y * world.m[1][1] + z * world.m[2][1] + world.m[3][1],
				x * world.m[0][2] + y * world.m[1][2] + z * world.m[2][2] + world.m[3][2]});
		}
	}

	bool OutsideSpawnView(const Vector3& min, const Vector3& max, const Matrix4x4& vp) {
		// D3Dクリップ空間の各半空間でAABBの支持点を評価する。近平面をまたぐ候補は可視扱い。
		const auto support = [&](size_t axis, float signedAxis, float w, bool maximum) {
			float value = signedAxis * vp.m[3][axis] + w * vp.m[3][3];
			const float lo[] = {min.x, min.y, min.z};
			const float hi[] = {max.x, max.y, max.z};
			for (size_t i = 0; i < 3; ++i) {
				const float n = signedAxis * vp.m[i][axis] + w * vp.m[i][3];
				value += n * ((n >= 0.0f) == maximum ? hi[i] : lo[i]);
			}
			return value;
		};
		constexpr float boundary = 0.001f;
		if (support(2, 1.0f, 0.0f, true) < -boundary) return true;
		if (support(2, 1.0f, 0.0f, false) <= boundary) return false;
		if (support(2, -1.0f, 1.0f, true) < -boundary) return true;
		constexpr float margin = 1.10f;
		for (size_t axis : {0u, 1u}) for (float sign : {-1.0f, 1.0f}) {
			if (support(axis, sign, margin, true) < -boundary) return true;
		}
		return false;
	}
	// 外部所有のTransform/戦闘参照を持つPrefabを、半分だけ停止した状態で生成しない。
	bool SupportedBranch(const SceneDocument& document, uint64_t rootId, bool wholeDocument = true) {
		bool hasMesh = false;
		auto internal = [&](uint64_t id, const std::string& name) {
			if (!id && name.empty()) return true;
			const auto* target = id ? document.FindEntity(id) : document.FindEntityByName(name);
			return target && WithinBranch(document, target->id, rootId);
		};
		for (const auto& entity : document.GetEntities()) {
			if (!WithinBranch(document, entity.id, rootId)) {
				if (wholeDocument) return false;
				continue;
			}
			for (const auto& c : entity.components) {
				if (!c.enabled) continue;
				if (c.type == "MeshRenderer" && !c.modelPath.empty()) hasMesh = true;
				if (c.type == "PlayerBehavior" || c.type == "Camera" || c.type == "CameraPath" ||
					c.type == "EnemySpawner" || c.type == "GameFlowDirector" || c.type == "MenuPanel" || c.type == "Projectile") return false;
				if (c.type == "PrefabAnimator") for (const auto& clip : c.prefabAnimationClips) for (const auto& track : clip.tracks)
					if (!internal(track.targetEntityId, track.targetEntityName)) return false;
				if (c.type == "HitBox" && !internal(c.hitBoxOwnerEntityId, c.hitBoxOwnerEntityName)) return false;
				if (c.type == "HurtBox" && !internal(c.hurtBoxStatsEntityId, c.hurtBoxStatsEntityName)) return false;
				if (c.type == "BoneAttachment" && !internal(c.boneAttachmentTargetEntityId, c.boneAttachmentTargetEntityName)) return false;
				if (c.type == "EnemyBehavior" && !internal(c.enemyAttackHitBoxEntityId, c.enemyAttackHitBoxEntityName)) return false;
				if (c.type == "StateMachine") for (const auto& state : c.stateMachineStates) for (const auto& parameter : state.parameters)
					if (parameter.type == "Entity" && !internal(parameter.entityId, parameter.entityName)) return false;
				if (c.type == "AttackSet") for (const auto& attack : c.attackDefinitions) {
					if (!internal(attack.animationTargetEntityId, attack.animationTargetEntityName) ||
						!internal(attack.hitBoxEntityId, attack.hitBoxEntityName)) return false;
					for (const auto& window : attack.hitWindows) if (!internal(window.hitBoxEntityId, window.hitBoxEntityName)) return false;
					for (const auto& effect : attack.effectEvents) if (!internal(effect.spawnEntityId, effect.spawnEntityName)) return false;
				}
			}
		}
		return hasMesh;
	}
}

void SceneEnemySpawnerSystem::Fail(SceneSpawnPointKey spawnerId, Runtime& runtime,
	ScenePreparationDiagnosticCode code, const std::string& detail) {
	if (runtime.stopped) return;
	runtime.stopped = true;
	runtime.cancelPending = true;
	runtime.finiteWave.preparationReady = false;
	if (runtime.finiteWave.state == FiniteWaveState::Running) runtime.finiteWave.state = FiniteWaveState::Failed;
	runtime.finiteWave.diagnostic = detail;
	if (spawnerId.pointId) runtime.finiteWave.diagnostic += " pointId=" + std::to_string(spawnerId.pointId);
	diagnostic_ = { code, documentGeneration_, spawnerId.spawnerEntityId, ++diagnosticSerial_, runtime.finiteWave.diagnostic };
}

void SceneEnemySpawnerSystem::CancelPending(SceneDocument& document, Runtime& runtime) {
	if (!runtime.cancelPending) return;
	for (auto& instance : runtime.instances) {
		if (instance.appearance == AppearanceState::Prepared || instance.appearance == AppearanceState::Growing ||
			instance.appearance == AppearanceState::FullSizePending || instance.holdUntilGameplay) {
			if (auto* root = document.FindEntity(instance.rootEntityId)) root->active = false;
			else for (const auto& [id, baseline] : instance.baselineEntities) {
				(void)baseline;
				if (auto* remaining = document.FindEntity(id)) remaining->active = false;
			}
			instance.appearance = AppearanceState::Retired;
			instance.holdUntilGameplay = false;
			instance.scale = 1.0f;
		}
	}
	runtime.cancelPending = false;
}

void SceneEnemySpawnerSystem::AdvanceInstances(SceneDocument& document, SceneSpawnPointKey spawnerId,
	Runtime& runtime, float deltaTime, bool gameplayAllowed) {
	for (auto& instance : runtime.instances) {
		if (instance.appearance == AppearanceState::Prepared) continue;
		const bool pending = instance.appearance == AppearanceState::Growing ||
			instance.appearance == AppearanceState::FullSizePending || instance.holdUntilGameplay;
		if (!pending) continue;
		bool valid = ActiveInHierarchy(document, instance.rootEntityId);
		size_t branchCount = 0;
		for (const auto& entity : document.GetEntities()) if (WithinBranch(document, entity.id, instance.rootEntityId)) ++branchCount;
		valid = valid && branchCount == instance.baselineEntities.size();
		for (const auto& [id, baseline] : instance.baselineEntities) {
			const auto* entity = document.FindEntity(id);
			valid = valid && entity && entity->parentId == baseline.parentId &&
				(id == instance.rootEntityId || !baseline.active || entity->active);
		}
		if (!valid) {
			if (runtime.run != SceneFiniteSpawnRun::Phase && !runtime.holdUntilGameplay &&
				!ActiveInHierarchy(document, instance.rootEntityId)) {
				// 戦闘開始後に消えた未討伐の個体は、有限枠の空きを返す。
				instance.appearance = AppearanceState::Retired;
				instance.holdUntilGameplay = false;
				continue;
			}
			Fail(spawnerId, runtime, ScenePreparationDiagnosticCode::InstanceLost, "Spawn branch was removed, disabled or reparented");
			break;
		}
		if (gameplayAllowed) instance.holdUntilGameplay = false;
		if (!(deltaTime > 0.0f)) continue;
		if (instance.appearance == AppearanceState::FullSizePending) {
			instance.appearance = AppearanceState::Ready;
		} else if (instance.appearance == AppearanceState::Growing) {
			instance.elapsed = (std::min)(instance.elapsed + deltaTime, instance.duration);
			const float u = std::clamp(instance.elapsed / instance.duration, 0.0f, 1.0f);
			const float remaining = 1.0f - u;
			const float amount = instance.easeOut ? 1.0f - remaining * remaining * remaining : u;
			instance.scale = instance.startScale + (1.0f - instance.startScale) * amount;
			if (instance.elapsed >= instance.duration) {
				instance.scale = 1.0f;
				instance.appearance = AppearanceState::FullSizePending;
				if (instance.waveGeneration && instance.waveGeneration == runtime.finiteWave.generation &&
					runtime.finiteWave.appearanceCompletedCount < (std::numeric_limits<int>::max)())
					++runtime.finiteWave.appearanceCompletedCount;
			}
		}
	}
	CancelPending(document, runtime);
}

void SceneEnemySpawnerSystem::RefreshStatus(const SceneDocument& document, Runtime& runtime) {
	auto& status = runtime.finiteWave;
	if (status.state != FiniteWaveState::Running) { status.preparationReady = false; return; }
	status.activeCount = 0;
	status.presentingCount = 0;
	runtime.milestoneUncountedActive = 0;
	int waveActiveCount = 0;
	for (const auto& instance : runtime.instances) {
		const auto* root = document.FindEntity(instance.rootEntityId);
		if (!root || !root->active || instance.appearance == AppearanceState::Prepared) continue;
		++status.activeCount;
		if (runtime.run != SceneFiniteSpawnRun::Phase && instance.waveGeneration == status.generation && !instance.milestoneKillCounted)
			++runtime.milestoneUncountedActive;
		if (instance.waveGeneration == status.generation) ++waveActiveCount;
		if (instance.waveGeneration == status.generation && (instance.appearance == AppearanceState::Growing ||
			instance.appearance == AppearanceState::FullSizePending)) ++status.presentingCount;
	}
	const int preparationCount = runtime.run == SceneFiniteSpawnRun::Phase ? status.requestedCount : runtime.openingCount;
	status.preparationReady = status.activatedCount == preparationCount &&
		status.appearanceCompletedCount == preparationCount && status.presentingCount == 0 &&
		status.activeCount == preparationCount && waveActiveCount == preparationCount;
	const int spent = runtime.run != SceneFiniteSpawnRun::Phase ? runtime.milestoneConfirmedKills : status.activatedCount;
	if (status.requestedCount > 0 && spent >= status.requestedCount && status.activeCount == 0) {
		status.state = FiniteWaveState::Complete;
		status.preparationReady = false;
	}
}

void SceneEnemySpawnerSystem::Update(SceneDocument& document, float deltaTime) {
	Update(document, SceneSpawnUpdateContext{ deltaTime, deltaTime, true, {} });
}

void SceneEnemySpawnerSystem::Update(SceneDocument& document, const SceneSpawnUpdateContext& context) {
	if (documentGeneration_ != 0 && documentGeneration_ != document.GetContentGeneration()) Clear();
	documentGeneration_ = document.GetContentGeneration();
	if (diagnostic_.serial && diagnostic_.documentGeneration == 0) diagnostic_.documentGeneration = documentGeneration_;
	const float sourceDelta = context.gameplayAllowed ? context.gameplayDeltaTime : context.presentationDeltaTime;
	const float elapsed = std::isfinite(sourceDelta) ? (std::max)(sourceDelta, 0.0f) : 0.0f;
	// 通常列挙から消えたSpawnerも、取消と破損検出だけは取りこぼさない。
	for (auto& [id, runtime] : runtimes_) {
		if (context.blockedEntityIds.contains(id.spawnerEntityId)) continue;
		CancelPending(document, runtime);
		const auto resolved = ResolveEnemySpawnPoint(document, id);
		const bool pending = std::any_of(runtime.instances.begin(), runtime.instances.end(), [](const Instance& i) {
			return i.appearance == AppearanceState::Growing || i.appearance == AppearanceState::FullSizePending || i.holdUntilGameplay;
		});
		if ((pending || runtime.finiteWave.state == FiniteWaveState::Running) &&
			(!resolved || !ActiveInHierarchy(document, id.spawnerEntityId)))
			Fail(id, runtime, ScenePreparationDiagnosticCode::InvalidReference, "Spawner is no longer active");
		const bool preparing = std::find(context.preparationSpawnPoints.begin(), context.preparationSpawnPoints.end(), id) != context.preparationSpawnPoints.end();
		const bool distributed = runtime.run == SceneFiniteSpawnRun::DistributedMilestones;
		if (context.gameplayAllowed && runtime.run != SceneFiniteSpawnRun::Phase &&
			(!distributed || (!context.distributedSuspended && elapsed > 0.0f))) runtime.holdUntilGameplay = false;
		if (!runtime.stopped && (!distributed || !context.distributedSuspended)) AdvanceInstances(document, id, runtime,
			context.gameplayAllowed || preparing ? elapsed : 0.0f, context.gameplayAllowed);
		CancelPending(document, runtime);
		RefreshStatus(document, runtime);
	}
	std::vector<SceneSpawnPointKey> spawnerIds;
	for (const auto& entity : document.GetEntities()) {
		if (context.blockedEntityIds.contains(entity.id)) continue;
		const auto* spawner = SceneEntityQuery::FindEnabledComponent(entity, "EnemySpawner");
		if (!spawner) continue;
		const auto consider = [&](SceneSpawnPointKey key, bool useAutoStart) {
			const auto found = runtimes_.find(key);
			const bool finite = found != runtimes_.end() && found->second.finiteWave.state == FiniteWaveState::Running;
			if (found != runtimes_.end() && (found->second.run == SceneFiniteSpawnRun::DistributedMilestones ||
				(!finite && found->second.run != SceneFiniteSpawnRun::Phase))) return;
			if (!finite && !useAutoStart) return;
			if (!context.gameplayAllowed && (!finite ||
				std::find(context.preparationSpawnPoints.begin(), context.preparationSpawnPoints.end(), key) ==
					context.preparationSpawnPoints.end())) return;
			spawnerIds.push_back(key);
		};
		consider({entity.id, 0}, spawner->enemySpawnerSpawnPoints.empty() && spawner->enemySpawnerAutoStart &&
			(!spawner->enemySpawnerPrefabPath.empty() || spawner->enemySpawnerSpawnAppearance != "Instant"));
		if (spawner->enemySpawnerSpawnPoints.empty() || !ActiveInHierarchy(document, entity.id)) continue;
		for (const auto& point : spawner->enemySpawnerSpawnPoints) {
			if (!point.pointId) continue;
			consider({entity.id, point.pointId}, point.autoStart &&
				(!point.prefabPath.empty() || point.spawnAppearance != "Instant"));
		}
	}
	for (const auto spawnerId : spawnerIds) {
		const auto point = ResolveEnemySpawnPoint(document, spawnerId);
		if (!point) continue;
		// InstantiatePrefabでDocument配列が再配置される前に、参照していた設定/位置を値で固定する。
		const auto& settings = point->settings;
		Runtime& runtime = runtimes_[spawnerId];
		if (runtime.stopped) continue;
		if (!ValidSettings(settings)) { Fail(spawnerId, runtime, ScenePreparationDiagnosticCode::InvalidSettings, "Invalid spawn appearance settings"); continue; }
		if (settings.spawnAppearance == "ScaleUp") {
			if (!ActiveInHierarchy(document, spawnerId.spawnerEntityId) || settings.prefabPath.empty()) {
				Fail(spawnerId, runtime, ScenePreparationDiagnosticCode::InvalidReference, settings.prefabPath); continue;
			}
			if (runtime.validatedPrefabPath != settings.prefabPath) {
				SceneDocument prefab;
				const auto path = EditableResourcePath::ResolveResource(StringUtility::ToPath(settings.prefabPath));
				const bool loaded = prefab.Load(StringUtility::ToUtf8(path));
				uint64_t rootId = 0;
				for (const auto& entity : prefab.GetEntities()) if (entity.parentId == 0) {
					if (rootId) { rootId = 0; break; }
					rootId = entity.id;
				}
				if (!loaded || !rootId) { Fail(spawnerId, runtime, ScenePreparationDiagnosticCode::SpawnFailed, settings.prefabPath); continue; }
				if (!SupportedBranch(prefab, rootId)) { Fail(spawnerId, runtime, ScenePreparationDiagnosticCode::UnsupportedPrefab, settings.prefabPath); continue; }
				runtime.validatedPrefabPath = settings.prefabPath;
			}
			if (context.gameplayAllowed && elapsed <= 0.0f) continue;
		}
		if (runtime.finiteWave.state == FiniteWaveState::Running) {
			UpdateFiniteWave(document, spawnerId, settings, runtime, elapsed);
			continue;
		}
		if (!context.gameplayAllowed || !settings.autoStart) continue;
		std::erase_if(runtime.instances, [&](const Instance& instance) { return !document.FindEntity(instance.rootEntityId); });
		int alive = 0;
		Instance* reusable = nullptr;
		for (auto& instance : runtime.instances) {
			const auto* root = document.FindEntity(instance.rootEntityId);
			if (root->active) ++alive; else if (!reusable) reusable = &instance;
		}
		const int initial = (std::max)(settings.initialCount, 0);
		const int maxAlive = (std::max)(settings.maxAlive, initial);
		const bool needsInitial = runtime.spawnedInitial < initial;
		runtime.timer = (std::max)(runtime.timer - elapsed, 0.0f);
		if (alive >= maxAlive || (!needsInitial && runtime.timer > 0.0f)) continue;
		const float angle = static_cast<float>(runtime.spawnIndex) * 2.39996323f;
		const float radius = (std::max)(settings.radius, 0.0f);
		const Vector3& origin = settings.position;
		const Vector3 position = { origin.x + std::cos(angle) * radius, origin.y, origin.z + std::sin(angle) * radius };
		if (!ActivateInstance(document, spawnerId, settings, runtime, reusable, position, false)) continue;
		if (needsInitial) ++runtime.spawnedInitial;
		++runtime.spawnIndex;
		runtime.timer = (std::max)(settings.interval, 0.0f);
	}
	if (context.distributedSettings) UpdateDistributed(document, context, elapsed);
	for (auto& [id, runtime] : runtimes_) { (void)id; CancelPending(document, runtime); RefreshStatus(document, runtime); }
}

bool SceneEnemySpawnerSystem::ActivateInstance(SceneDocument& document, SceneSpawnPointKey spawnerId,
	const SceneEnemySpawnPoint& settings, Runtime& runtime, Instance* reusable, const Vector3& position, bool finite, bool prepared) {
#if defined(DEVELOPMENT)
	const auto prefabStart = EnemySpawnTrace::Clock::now();
	double prefabMs = 0;
#endif
	Instance* activated = reusable;
	if (reusable) {
		if (!RestoreInstance(document, *reusable, position)) activated = nullptr;
#if defined(DEVELOPMENT)
		prefabMs = std::chrono::duration<double, std::milli>(EnemySpawnTrace::Clock::now() - prefabStart).count();
#endif
	} else {
		const uint64_t id = document.InstantiatePrefab(settings.prefabPath, 0, true);
#if defined(DEVELOPMENT)
		prefabMs = std::chrono::duration<double, std::milli>(EnemySpawnTrace::Clock::now() - prefabStart).count();
#endif
		if (auto* root = document.FindEntity(id)) {
			runtime.instances.push_back(CaptureInstance(document, id));
			activated = &runtime.instances.back();
			root->transform.translate = position;
		}
	}
	if (!activated) {
		if (!prepared && (finite || settings.spawnAppearance == "ScaleUp")) Fail(spawnerId, runtime, ScenePreparationDiagnosticCode::SpawnFailed, settings.prefabPath);
		return false;
	}
	activated->activationSerial = ++activationSerial_;
	activated->waveGeneration = finite ? runtime.finiteWave.generation : 0;
	activated->elapsed = 0.0f;
	activated->startScale = settings.spawnStartScale;
	activated->duration = settings.spawnDuration;
	activated->easeOut = settings.spawnCurve == "EaseOutCubic";
	activated->scaleUp = settings.spawnAppearance == "ScaleUp";
	activated->holdUntilGameplay = finite && runtime.holdUntilGameplay;
	activated->milestoneKillCounted = false;
	activated->appearance = prepared ? AppearanceState::Prepared : activated->scaleUp ? AppearanceState::Growing : AppearanceState::Ready;
	activated->scale = prepared ? 0.0f : activated->scaleUp ? activated->startScale : 1.0f;
	if (!reusable && (prepared || activated->scaleUp || activated->holdUntilGameplay)) {
		for (const auto& [id, baseline] : activated->baselineEntities) { (void)baseline; resetEntityIds_.push_back(id); }
	}
	// 名前だけの参照は、複数Instanceの展開後に別branchを指す可能性も検証する。
	if (activated->scaleUp && !SupportedBranch(document, activated->rootEntityId, false)) {
		if (prepared) {
			if (auto* root = document.FindEntity(activated->rootEntityId)) root->active = false;
			activated->appearance = AppearanceState::Retired;
		} else Fail(spawnerId, runtime, ScenePreparationDiagnosticCode::UnsupportedPrefab, settings.prefabPath);
		return false;
	}
	if (finite && !prepared && !activated->scaleUp && runtime.finiteWave.appearanceCompletedCount < (std::numeric_limits<int>::max)())
		++runtime.finiteWave.appearanceCompletedCount;
#if defined(DEVELOPMENT)
	if (EnemySpawnTrace::IsFrameOpen()) {
		const auto filename = StringUtility::ToPath(settings.prefabPath).filename();
		const char* kind = filename == L"SimpleEnemy.prefab.json" ? "small" :
			filename == L"HeavyEnemy.prefab.json" ? "large" : nullptr;
		if (kind) {
			std::vector<uint64_t> branch;
			uint64_t brawlerId = 0;
			for (const auto& [id, entity] : activated->baselineEntities) {
				branch.push_back(id);
				const auto* mesh = SceneEntityQuery::FindEnabledComponent(entity, "MeshRenderer");
				if (mesh && StringUtility::ToPath(mesh->modelPath).filename() == L"Brawler.glb") brawlerId = id;
			}
			if (brawlerId) EnemySpawnTrace::RecordSpawn(document.GetContentGeneration(),
				activated->rootEntityId, kind, reusable != nullptr, prefabMs, std::move(branch), brawlerId);
		}
	}
#endif
	return true;
}

void SceneEnemySpawnerSystem::BeginFiniteWave(SceneSpawnPointKey spawnerEntityId, uint64_t generation, int requestedCount,
	bool holdUntilGameplay, int openingCount, SceneFiniteSpawnRun run) {
	Runtime& runtime = runtimes_[spawnerEntityId];
	auto& status = runtime.finiteWave;
	if (status.generation == generation && status.state != FiniteWaveState::Idle) return;
	if (status.state == FiniteWaveState::Running) {
		Fail(spawnerEntityId, runtime, ScenePreparationDiagnosticCode::WaveMismatch, "A different finite wave generation is already running"); return;
	}
	if (runtime.stopped) return;
	status = {};
	status.generation = generation;
	status.requestedCount = requestedCount;
	status.openingCount = openingCount;
	status.state = FiniteWaveState::Running;
	runtime.openingCount = openingCount;
	runtime.run = run;
	runtime.milestoneConfirmedKills = 0;
	runtime.milestoneUncountedActive = 0;
	if (!generation || openingCount < 0 || requestedCount <= 0 || openingCount > requestedCount) {
		Fail(spawnerEntityId, runtime, ScenePreparationDiagnosticCode::InvalidSettings, "Finite wave generation and count must be positive"); return;
	}
	runtime.holdUntilGameplay = holdUntilGameplay;
	runtime.timer = 0.0f;
	runtime.spawnIndex = 0;
}

SceneEnemySpawnerSystem::FiniteWaveStatus SceneEnemySpawnerSystem::GetFiniteWaveStatus(SceneSpawnPointKey spawnerEntityId) const {
	const auto found = runtimes_.find(spawnerEntityId);
	return found == runtimes_.end() ? FiniteWaveStatus{} : found->second.finiteWave;
}

std::optional<uint64_t> SceneEnemySpawnerSystem::GetActivationSerial(const SceneDocument& document, uint64_t rootId) const {
	if (!rootId || documentGeneration_ != document.GetContentGeneration()) return std::nullopt;
	for (const auto& [id, runtime] : runtimes_) {
		(void)id;
		for (const auto& instance : runtime.instances) {
			if (instance.rootEntityId != rootId) continue;
			if (!instance.activationSerial || instance.appearance != AppearanceState::Ready) return std::nullopt;
			return instance.activationSerial;
		}
	}
	return uint64_t{0};
}

void SceneEnemySpawnerSystem::ConfirmMilestoneKill(uint64_t rootId, uint64_t activation) {
	if (!activation) return;
	for (auto& [id, runtime] : runtimes_) {
		(void)id;
		if (runtime.run == SceneFiniteSpawnRun::Phase || runtime.finiteWave.state != FiniteWaveState::Running) continue;
		for (auto& instance : runtime.instances) {
			if (instance.rootEntityId != rootId || instance.activationSerial != activation ||
				instance.waveGeneration != runtime.finiteWave.generation || instance.milestoneKillCounted) continue;
			instance.milestoneKillCounted = true;
			if (instance.ringSlot >= 0) runtime.slots[static_cast<size_t>(instance.ringSlot)].spent = true;
			++runtime.milestoneConfirmedKills;
			return;
		}
	}
}

bool SceneEnemySpawnerSystem::OwnsMilestoneSlot(uint64_t rootId, uint64_t activation) const {
	if (!activation) return false;
	for (const auto& [id, runtime] : runtimes_) {
		(void)id;
		if (runtime.run == SceneFiniteSpawnRun::Phase || runtime.finiteWave.state != FiniteWaveState::Running) continue;
		if (std::any_of(runtime.instances.begin(), runtime.instances.end(), [&](const Instance& instance) {
			return instance.rootEntityId == rootId && instance.activationSerial == activation &&
				instance.waveGeneration == runtime.finiteWave.generation && !instance.milestoneKillCounted;
		})) return true;
	}
	return false;
}

void SceneEnemySpawnerSystem::RetireMilestoneDeathsWithoutPresentation(
	SceneDocument& document, const std::function<bool(const SceneEntity&)>& shouldRetire) {
	if (documentGeneration_ != document.GetContentGeneration()) return;
	for (auto& [id, runtime] : runtimes_) {
		(void)id;
		if (runtime.run == SceneFiniteSpawnRun::Phase || runtime.holdUntilGameplay || runtime.finiteWave.state != FiniteWaveState::Running) continue;
		for (auto& instance : runtime.instances) {
			if (instance.waveGeneration != runtime.finiteWave.generation || instance.appearance == AppearanceState::Prepared) continue;
			auto* root = document.FindEntity(instance.rootEntityId);
			if (!root || !root->active || !shouldRetire(*root)) continue;
			root->active = false;
			instance.appearance = AppearanceState::Retired;
		}
	}
}

void SceneEnemySpawnerSystem::StopFiniteWave(SceneSpawnPointKey spawnerEntityId) {
	const auto found = runtimes_.find(spawnerEntityId);
	if (found == runtimes_.end()) return;
	found->second.finiteWave.state = FiniteWaveState::Idle;
	found->second.finiteWave.activeCount = 0;
	found->second.finiteWave.presentingCount = 0;
	found->second.finiteWave.preparationReady = false;
	found->second.finiteWave.diagnostic.clear();
	found->second.cancelPending = true;
	found->second.timer = 0.0f;
}

void SceneEnemySpawnerSystem::UpdateFiniteWave(SceneDocument& document, SceneSpawnPointKey spawnerEntity,
	const SceneEnemySpawnPoint& spawner, Runtime& runtime, float deltaTime) {
	auto& status = runtime.finiteWave;
	const int spawnLimit = runtime.run != SceneFiniteSpawnRun::Phase && runtime.holdUntilGameplay ? runtime.openingCount : status.requestedCount;
	if (runtime.holdUntilGameplay && spawnLimit > spawner.maxAlive) {
		Fail(spawnerEntity, runtime, ScenePreparationDiagnosticCode::CapacityExceeded, "Initial preparation count exceeds max alive"); return;
	}
	std::erase_if(runtime.instances, [&](const Instance& instance) { return !document.FindEntity(instance.rootEntityId); });
	RefreshStatus(document, runtime);
	if (status.state != FiniteWaveState::Running) return;
	Instance* reusable = nullptr;
	for (auto& instance : runtime.instances) {
		const auto* root = document.FindEntity(instance.rootEntityId);
		if (root && !root->active) { reusable = &instance; break; }
	}
	runtime.timer = (std::max)(runtime.timer - deltaTime, 0.0f);
	// 討伐済み＋生存中の未討伐枠で総数を制限し、環境消滅で割当を失わない。
	const bool managingBattle = runtime.run != SceneFiniteSpawnRun::Phase && !runtime.holdUntilGameplay;
	const int reserved = managingBattle ? runtime.milestoneUncountedActive : status.activatedCount;
	const int spent = managingBattle ? runtime.milestoneConfirmedKills : 0;
	if (reserved >= spawnLimit - spent ||
		status.activeCount >= (std::max)(spawner.maxAlive, 1) || runtime.timer > 0.0f) return;
	const float angle = static_cast<float>(runtime.spawnIndex) * 2.39996323f;
	const float radius = (std::max)(spawner.radius, 0.0f);
	const Vector3& origin = spawner.position;
	const Vector3 position = { origin.x + std::cos(angle) * radius, origin.y, origin.z + std::sin(angle) * radius };
	if (!ActivateInstance(document, spawnerEntity, spawner, runtime, reusable, position, true)) return;
	if (status.activatedCount < (std::numeric_limits<int>::max)()) ++status.activatedCount;
	++runtime.spawnIndex;
	runtime.timer = (std::max)(spawner.interval, 0.0f);
}

bool SceneEnemySpawnerSystem::PrepareDistributedLayout(const SceneResolvedEnemySpawnPoint& resolved, Runtime& runtime) {
	const auto& settings = resolved.settings;
	if (!runtime.slots.empty()) return runtime.distributedPrefab == settings.prefabPath;
	const auto& path = settings.prefabPath;
	const auto& origin = resolved.distributedOrigin;
	if (!ValidSettings(settings) || path.empty() || !Finite(origin) ||
		!std::isfinite(settings.radius) || settings.radius < 0.0f) return false;
	if (!LoadDistributedBounds(path)) return false;
	runtime.distributedPrefab = path;
	runtime.slots.reserve(runtime.finiteWave.requestedCount);
	// 既存の黄金角を生成・復元で共用し、Run中のリング番号と座標を固定する。
	for (int i = 0; i < runtime.finiteWave.requestedCount; ++i) {
		const float angle = static_cast<float>(i) * 2.39996323f;
		const Vector3 point{origin.x + std::cos(angle) * settings.radius,
			origin.y, origin.z + std::sin(angle) * settings.radius};
		if (!Finite(point)) return false;
		runtime.slots.push_back({point});
	}
	return true;
}

bool SceneEnemySpawnerSystem::LoadDistributedBounds(const std::string& path) {
	if (!distributedBounds_.contains(path)) {
		SceneDocument prefab;
		const auto resolved = EditableResourcePath::ResolveResource(StringUtility::ToPath(path));
		if (!prefab.Load(StringUtility::ToUtf8(resolved))) return false;
		const SceneEntity* root = nullptr;
		for (const auto& entity : prefab.GetEntities()) if (!entity.parentId) {
			if (root) return false;
			root = &entity;
		}
		if (!root || !SupportedBranch(prefab, root->id)) return false;
		const float inf = (std::numeric_limits<float>::infinity)();
		PrefabBounds bounds{{inf, inf, inf}, {-inf, -inf, -inf}, {}};
		bounds.solidBottom = inf;
		bounds.rootRotation = root->transform.rotate;
		bounds.enemyRoot = SceneEntityQuery::FindEnabledComponent(*root, "EnemyBehavior") != nullptr;
		const auto include = [&](const Vector3& point) {
			bounds.min = {(std::min)(bounds.min.x, point.x), (std::min)(bounds.min.y, point.y), (std::min)(bounds.min.z, point.z)};
			bounds.max = {(std::max)(bounds.max.x, point.x), (std::max)(bounds.max.y, point.y), (std::max)(bounds.max.z, point.z)};
		};
		for (const auto& entity : prefab.GetEntities()) {
			if (!ActiveInHierarchy(prefab, entity.id)) continue;
			auto world = SceneTransformResolver::ResolveSceneWorldMatrix(prefab, entity);
			world.m[3][0] -= root->transform.translate.x;
			world.m[3][1] -= root->transform.translate.y;
			world.m[3][2] -= root->transform.translate.z;
			if (const auto* mesh = SceneEntityQuery::FindEnabledComponent(entity, "MeshRenderer"); mesh && !mesh->modelPath.empty()) {
				auto* models = ModelManager::GetInstance();
				if (!models->FindModel(mesh->modelPath)) models->LoadModel(mesh->modelPath);
				const auto* model = models->FindModel(mesh->modelPath);
				Vector3 min, max;
				if (!model || !model->GetLocalBounds(min, max) || !Finite(min) || !Finite(max)) return false;
				IncludeTransformedBox(min, max, world, include);
			}
			const auto* colliderSettings = SceneEntityQuery::FindEnabledComponent(entity, "OBBCollider");
			if (!colliderSettings || !colliderSettings->colliderActive) continue;
			SphereCollider sphere;
			OBBCollider box;
			sphere.SetRadius((std::max)(colliderSettings->colliderSphereRadius, 0.001f));
			box.SetHalfSize({(std::max)(std::abs(colliderSettings->colliderSizeMultiplier.x), 0.001f),
				(std::max)(std::abs(colliderSettings->colliderSizeMultiplier.y), 0.001f),
				(std::max)(std::abs(colliderSettings->colliderSizeMultiplier.z), 0.001f)});
			box.SetLocalAxisRotation(colliderSettings->hitGeometryBoxRotation);
			Collider& collider = colliderSettings->colliderShape == "Sphere" ? static_cast<Collider&>(sphere) : static_cast<Collider&>(box);
			collider.SetWorldMatrix(&world);
			collider.SetOffset(colliderSettings->colliderOffset);
			ColliderSweepShape shape;
			if (!CaptureColliderSweepShape(collider, shape)) return false;
			Vector3 half{shape.radius, shape.radius, shape.radius};
			if (shape.type == Collider::Type::OBB) {
				const auto& a = shape.axis;
				const auto& h = shape.halfSize;
				half = {std::abs(a[0].x) * h.x + std::abs(a[1].x) * h.y + std::abs(a[2].x) * h.z,
					std::abs(a[0].y) * h.x + std::abs(a[1].y) * h.y + std::abs(a[2].y) * h.z,
					std::abs(a[0].z) * h.x + std::abs(a[1].z) * h.y + std::abs(a[2].z) * h.z};
			}
			include(Math::Subtract(shape.center, half));
			include(Math::Add(shape.center, half));
			if (!colliderSettings->colliderIsTrigger) {
				bounds.solidShapes.push_back(shape);
				bounds.solidBottom = (std::min)(bounds.solidBottom, shape.center.y - half.y);
			}
		}
		if (!Finite(bounds.min) || !Finite(bounds.max) || bounds.solidShapes.empty()) return false;
		distributedBounds_.emplace(path, std::move(bounds));
	}
	return true;
}

void SceneEnemySpawnerSystem::SetSpecialAmbush(std::optional<SpecialAmbush> ambush) {
	specialAmbush_ = std::move(ambush);
}

Vector3 SceneEnemySpawnerSystem::AmbushRootPosition(const SpecialAmbush& ambush) const {
	auto position = ambush.position;
	// 出現点は足元。実PrefabのSolid底面に合わせ、通常個体のrootピボットをそのまま使用する。
	position.y -= distributedBounds_.at(ambush.prefabPath).solidBottom;
	position.y += 0.001f;
	return position;
}

bool SceneEnemySpawnerSystem::CanPrepareAmbush(const PendingGroup& group, const SceneDistributedSpawnWorld& world) const {
	const auto& ambush = *group.ambush;
	const bool recovery = runtimes_.at(group.spawner).slots[group.slots.front()].published;
	if (!recovery && (!specialAmbush_ || specialAmbush_->site != ambush.site ||
		specialAmbush_->prefabPath != ambush.prefabPath)) return false;
	if (!world.ambushHasSupport || !world.ambushHasSupport(ambush.supportFloorId, ambush.position)) return false;
	const auto boundsEntry = distributedBounds_.find(ambush.prefabPath);
	if (!distributedView_ || !previousDistributedView_ || boundsEntry == distributedBounds_.end()) return false;
	const auto& bounds = boundsEntry->second;
	const auto base = bounds.rootRotation;
	const auto undo = MakeRotateMatrix({-base.x, -base.y, -base.z, base.w});
	auto pose = Multiply(undo, MakeRotateMatrix(ambush.rotation));
	const auto position = AmbushRootPosition(ambush);
	pose.m[3][0] = position.x;
	pose.m[3][1] = position.y;
	pose.m[3][2] = position.z;
	const float inf = (std::numeric_limits<float>::infinity)();
	Vector3 min{inf, inf, inf}, max{-inf, -inf, -inf};
	IncludeTransformedBox(bounds.min, bounds.max, pose, [&](const Vector3& point) {
		min = {(std::min)(min.x, point.x), (std::min)(min.y, point.y), (std::min)(min.z, point.z)};
		max = {(std::max)(max.x, point.x), (std::max)(max.y, point.y), (std::max)(max.z, point.z)};
	});
	if (!OutsideSpawnView(min, max, distributedView_->viewProjection) ||
		!OutsideSpawnView(min, max, previousDistributedView_->viewProjection)) return false;
	const auto rotate = [&](const Vector3& v) {
		return Vector3{v.x * pose.m[0][0] + v.y * pose.m[1][0] + v.z * pose.m[2][0],
			v.x * pose.m[0][1] + v.y * pose.m[1][1] + v.z * pose.m[2][1],
			v.x * pose.m[0][2] + v.y * pose.m[1][2] + v.z * pose.m[2][2]};
	};
	for (auto shape : bounds.solidShapes) {
		shape.center = Math::Add(rotate(shape.center), position);
		for (auto& axis : shape.axis) axis = rotate(axis);
		shape.attribute = shape.mask = 0xffffffffu;
		if (!world.ambushStaticShapeClear || !world.ambushStaticShapeClear(shape)) return false;
		for (const auto& blocker : world.occupied) {
			ColliderSweepHit hit;
			if (SweepColliderTranslation(shape, {}, blocker, {}, hit) != ColliderSweepResult::Miss) return false;
		}
	}
	return true;
}

void SceneEnemySpawnerSystem::SetDistributedView(std::optional<SceneDistributedSpawnView> view) {
	const bool continuous = view && distributedView_ && SameSpawnViewSource(*view, *distributedView_);
	previousDistributedView_ = continuous ? distributedView_ : std::nullopt;
	distributedView_ = std::move(view);
}

void SceneEnemySpawnerSystem::DiscardDistributedViewIfSourceChanged(const std::optional<SceneDistributedSpawnView>& source) {
	if (!source || (distributedView_ && !SameSpawnViewSource(*source, *distributedView_))) SetDistributedView(std::nullopt);
}

bool SceneEnemySpawnerSystem::CanPrepareGroup(const Runtime& runtime, const std::vector<size_t>& slots,
	const SceneDistributedSpawnSettings& settings, const SceneDistributedSpawnWorld& world, double& closestDistanceSq
#if defined(DEVELOPMENT)
	, const char** rejectedBy
#endif
) const {
	const auto reject = [&]([[maybe_unused]] const char* reason) {
#if defined(DEVELOPMENT)
		if (rejectedBy) *rejectedBy = reason;
#endif
		return false;
	};
	if (!distributedView_ || !previousDistributedView_ || !Finite(world.playerPosition)) return reject("camera_history");
	const auto& bounds = distributedBounds_.at(runtime.distributedPrefab);
	closestDistanceSq = (std::numeric_limits<double>::infinity)();
	for (size_t index : slots) {
		const auto& point = runtime.slots[index].position;
		const double dx = double(point.x) - world.playerPosition.x, dz = double(point.z) - world.playerPosition.z;
		const double distanceSq = dx * dx + dz * dz;
		if (distanceSq < double(settings.minDistance) * settings.minDistance) return reject("too_near");
		if (distanceSq > double(settings.maxDistance) * settings.maxDistance) return reject("too_far");
		closestDistanceSq = (std::min)(closestDistanceSq, distanceSq);
		const auto min = Math::Add(point, bounds.min), max = Math::Add(point, bounds.max);
		if (!OutsideSpawnView(min, max, distributedView_->viewProjection) ||
			!OutsideSpawnView(min, max, previousDistributedView_->viewProjection)) return reject("in_view");
		for (auto shape : bounds.solidShapes) {
			shape.center = Math::Add(shape.center, point);
			for (const auto& blocker : world.occupied) {
				ColliderSweepHit hit;
				if (SweepColliderTranslation(shape, {}, blocker, {}, hit) != ColliderSweepResult::Miss) return reject("occupied");
			}
		}
	}
	return true;
}

void SceneEnemySpawnerSystem::CancelDistributedPreparation(SceneDocument& document) {
	if (!pendingGroup_) return;
	if (auto found = runtimes_.find(pendingGroup_->spawner); found != runtimes_.end()) {
		auto& runtime = found->second;
		if (const uint64_t root = pendingGroup_->preparedAmbushRoot;
			root && root != runtime.slots[pendingGroup_->slots.front()].root) {
			// 公開直前は他SystemもEntity配列を参照中。枝は非表示でプールへ返す。
			for (auto& instance : runtime.instances)
				if (instance.rootEntityId == root) instance.ringSlot = -1;
		}
		for (auto& instance : runtime.instances) {
			if (instance.appearance != AppearanceState::Prepared) continue;
			if (auto* root = document.FindEntity(instance.rootEntityId)) root->active = false;
			instance.appearance = AppearanceState::Retired;
			instance.holdUntilGameplay = false;
		}
		runtime.eligibleSince = 0;
	}
	pendingGroup_.reset();
}

void SceneEnemySpawnerSystem::FailDistributedPreparation(SceneDocument& document, const char* reason, size_t missing) {
	const auto id = pendingGroup_->spawner;
	const bool opening = pendingGroup_->opening;
	std::string detail = std::string("DistributedOffscreen: ") + reason + ", missing " + std::to_string(missing);
	if (!opening && id.pointId) detail += " pointId=" + std::to_string(id.pointId);
	CancelDistributedPreparation(document);
	if (opening) Fail(id, runtimes_.at(id), ScenePreparationDiagnosticCode::SpawnFailed, detail);
	else diagnostic_ = {ScenePreparationDiagnosticCode::SpawnFailed, documentGeneration_, id.spawnerEntityId, ++diagnosticSerial_, detail};
}

bool SceneEnemySpawnerSystem::IsDistributedPreparationEntity(uint64_t entity) const {
	if (!pendingGroup_) return false;
	const auto& instances = runtimes_.at(pendingGroup_->spawner).instances;
	return std::any_of(instances.begin(), instances.end(), [&](const Instance& instance) {
		return instance.appearance == AppearanceState::Prepared && instance.baselineEntities.contains(entity);
	});
}

void SceneEnemySpawnerSystem::UpdateDistributed(SceneDocument& document, const SceneSpawnUpdateContext& context, float elapsed) {
	if (context.distributedSuspended) return;
	const auto& settings = *context.distributedSettings;
	const bool opening = !context.gameplayAllowed;
	int active = 0;
	for (auto& [id, runtime] : runtimes_) {
		if (runtime.run != SceneFiniteSpawnRun::DistributedMilestones || runtime.finiteWave.state != FiniteWaveState::Running) continue;
		const auto resolved = ResolveEnemySpawnPoint(document, id);
		if (!resolved || !PrepareDistributedLayout(*resolved, runtime))
			Fail(id, runtime, ScenePreparationDiagnosticCode::InvalidSettings, "DistributedOffscreen: prefab/ring bounds");
		active += runtime.finiteWave.activeCount;
	}
	if (opening && context.preparationSpawnPoints.empty()) return;
	if (!(elapsed > 0.0f)) return;
	if (!opening) distributedCooldown_ = (std::max)(0.0f, distributedCooldown_ - elapsed);
	// 停止やCamera切替後は新しい二枚を待ち、古いカメラを理由に仮確保を取り消さない。
	if (!opening && (!distributedView_ || !previousDistributedView_)) return;
	++distributedUpdate_;

	{
		const int reserved = pendingGroup_ ? static_cast<int>(pendingGroup_->slots.size()) : 0;
		std::optional<PendingGroup> selected;
		std::tuple<uint64_t, double, SceneSpawnPointKey> best{};
		if (!opening && !pendingGroup_ && distributedCooldown_ <= 0.0f &&
			active < settings.concurrentLimit && context.distributedWorld) {
			bool newAmbush = specialAmbush_ && !specialAmbushPublished_ &&
				!unusableAmbushPrefabs_.contains(specialAmbush_->prefabPath);
			if (newAmbush && (!LoadDistributedBounds(specialAmbush_->prefabPath) ||
				!distributedBounds_.at(specialAmbush_->prefabPath).enemyRoot)) {
				unusableAmbushPrefabs_.insert(specialAmbush_->prefabPath);
				newAmbush = false;
			}
			for (auto& [id, runtime] : runtimes_) {
				if (runtime.run != SceneFiniteSpawnRun::DistributedMilestones ||
					runtime.finiteWave.state != FiniteWaveState::Running || context.blockedEntityIds.contains(id.spawnerEntityId)) continue;
				const auto resolved = ResolveEnemySpawnPoint(document, id);
				if (!resolved || !ActiveInHierarchy(document, id.spawnerEntityId) ||
					runtime.finiteWave.activeCount >= resolved->settings.maxAlive)
					continue;
				// 振替元は既存の通常小型。振替先と報酬の区分はPrefab名で判定しない。
				const bool donor = newAmbush &&
					StringUtility::ToPath(resolved->settings.prefabPath).filename() == L"SimpleEnemy.prefab.json";
				for (size_t index = 0; index < runtime.slots.size(); ++index) {
					const auto& slot = runtime.slots[index];
					if (slot.spent || (slot.root && ActiveInHierarchy(document, slot.root)) ||
						(!slot.ambush && (!donor || slot.published))) continue;
					PendingGroup candidate{id, {index}, 0, false, slot.ambush ? slot.ambush : specialAmbush_};
					if ((!selected || id < selected->spawner) && CanPrepareAmbush(candidate, *context.distributedWorld))
						selected = std::move(candidate);
					break;
				}
			}
			if (selected) {
				pendingGroup_ = std::move(selected);
				selected.reset();
			}
		}
		for (auto& [id, runtime] : runtimes_) {
			if (runtime.run != SceneFiniteSpawnRun::DistributedMilestones || runtime.finiteWave.state != FiniteWaveState::Running) continue;
			if (pendingGroup_ && pendingGroup_->spawner == id) continue;
			const auto resolved = ResolveEnemySpawnPoint(document, id);
			if (!resolved || context.blockedEntityIds.contains(id.spawnerEntityId) || !ActiveInHierarchy(document, id.spawnerEntityId) ||
				(opening && (!runtime.openingCount || runtime.firstGroupPublished ||
					std::find(context.preparationSpawnPoints.begin(), context.preparationSpawnPoints.end(), id) ==
						context.preparationSpawnPoints.end()))) {
				runtime.eligibleSince = 0;
				continue;
			}
			std::vector<size_t> slots;
			for (size_t index = 0; index < runtime.slots.size(); ++index) {
				const auto& slot = runtime.slots[index];
				if (slot.spent || slot.ambush || (slot.root && ActiveInHierarchy(document, slot.root))) continue;
				slots.push_back(index);
			}
			const auto count = static_cast<int>(slots.size());
			double distanceSq = 0.0;
			if (!count || count > settings.concurrentLimit - active - reserved || count > resolved->settings.maxAlive - runtime.finiteWave.activeCount ||
				(!opening && (!context.distributedWorld || !CanPrepareGroup(runtime, slots, settings, *context.distributedWorld, distanceSq)))) {
				runtime.eligibleSince = 0;
				continue;
			}
			if (!runtime.eligibleSince) runtime.eligibleSince = distributedUpdate_;
			const auto key = std::make_tuple(runtime.eligibleSince, distanceSq, id);
			if (!pendingGroup_ && distributedCooldown_ <= 0.0f && (!selected || key < best)) {
				best = key;
				selected = PendingGroup{id, std::move(slots), 0, opening};
			}
		}
		if (selected) pendingGroup_ = std::move(selected);
	}
	if (!pendingGroup_) return;
	auto& group = *pendingGroup_;
	auto& runtime = runtimes_.at(group.spawner);
	const auto resolved = ResolveEnemySpawnPoint(document, group.spawner);
	double distanceSq = 0.0;
	if (!resolved || runtime.finiteWave.state != FiniteWaveState::Running || !ActiveInHierarchy(document, group.spawner.spawnerEntityId) ||
		context.blockedEntityIds.contains(group.spawner.spawnerEntityId) || group.opening != opening ||
		static_cast<int>(group.slots.size()) > settings.concurrentLimit - active ||
		static_cast<int>(group.slots.size()) > resolved->settings.maxAlive - runtime.finiteWave.activeCount ||
		(!opening && (!context.distributedWorld || !(group.ambush ? CanPrepareAmbush(group, *context.distributedWorld) :
			CanPrepareGroup(runtime, group.slots, settings, *context.distributedWorld, distanceSq))))) {
		CancelDistributedPreparation(document);
		return;
	}
	if (group.prepared == group.slots.size()) return;
	const auto index = group.slots[group.prepared];
	auto& slot = runtime.slots[index];
	std::erase_if(runtime.instances, [&](const Instance& instance) { return !document.FindEntity(instance.rootEntityId); });
	const auto intact = [&](const Instance& instance) {
		return std::all_of(instance.baselineEntities.begin(), instance.baselineEntities.end(),
			[&](const auto& entry) { return document.FindEntity(entry.first) != nullptr; });
	};
	auto reusable = std::find_if(runtime.instances.begin(), runtime.instances.end(),
		[&](const Instance& instance) { return instance.rootEntityId == slot.root; });
	if (group.ambush && (!slot.published || reusable == runtime.instances.end() || !intact(*reusable)))
		reusable = std::find_if(runtime.instances.begin(), runtime.instances.end(), [&](const Instance& instance) {
			return instance.ringSlot < 0 && instance.appearance == AppearanceState::Retired &&
				instance.specialPrefabPath == group.ambush->prefabPath && intact(instance);
		});
	const bool compatible = reusable != runtime.instances.end() && reusable->specialAmbush == group.ambush.has_value();
	const bool reusing = compatible && intact(*reusable);
	if (!reusing && compatible) {
		// 退場時に子が削除された枝は復元できない。同じリング枠だけを新しい枝で回復する。
		reusable->appearance = AppearanceState::Retired;
		reusable->ringSlot = -1;
	}
	auto spawnSettings = resolved->settings; // Prefab追加でDocumentの配列が再配置される。
	if (group.ambush) spawnSettings.prefabPath = group.ambush->prefabPath;
	const auto position = group.ambush ? AmbushRootPosition(*group.ambush) : slot.position;
	if (!ActivateInstance(document, group.spawner, spawnSettings, runtime, reusing ? &*reusable : nullptr, position, true, true)) {
		FailDistributedPreparation(document, "prefab activation", group.slots.size() - group.prepared);
		return;
	}
	auto& instance = reusing ? *reusable : runtime.instances.back();
	instance.ringSlot = static_cast<int>(index);
	instance.specialAmbush = group.ambush.has_value();
	if (group.ambush) {
		instance.specialPrefabPath = group.ambush->prefabPath;
		group.preparedAmbushRoot = instance.rootEntityId;
		document.FindEntity(instance.rootEntityId)->transform.rotate = group.ambush->rotation;
	} else {
		slot.root = instance.rootEntityId;
	}
	++group.prepared;
}

void SceneEnemySpawnerSystem::PublishDistributed(SceneDocument& document, const SceneDistributedSpawnSettings& settings,
	const std::optional<SceneDistributedSpawnWorld>& world,
	const std::function<bool(const SceneEntity&)>& synchronized) {
	if (!pendingGroup_) return;
	const auto& group = *pendingGroup_;
	auto& runtime = runtimes_.at(group.spawner);
	if (runtime.finiteWave.state != FiniteWaveState::Running) {
		CancelDistributedPreparation(document);
		return;
	}
	if (group.prepared != group.slots.size()) return;
	int active = 0;
	for (auto& [id, site] : runtimes_) {
		(void)id;
		if (site.run != SceneFiniteSpawnRun::DistributedMilestones) continue;
		RefreshStatus(document, site);
		active += site.finiteWave.activeCount;
	}
	const auto resolved = ResolveEnemySpawnPoint(document, group.spawner);
	const int count = static_cast<int>(group.slots.size());
	if (!resolved || !ActiveInHierarchy(document, group.spawner.spawnerEntityId) ||
		count > settings.concurrentLimit - active || count > resolved->settings.maxAlive - runtime.finiteWave.activeCount) {
		CancelDistributedPreparation(document);
		return;
	}
	if (!group.opening && (!distributedView_ || !previousDistributedView_)) return;
	double distanceSq = 0.0;
	if (!group.opening && (!world || !(group.ambush ? CanPrepareAmbush(group, *world) :
		CanPrepareGroup(runtime, group.slots, settings, *world, distanceSq)))) {
		CancelDistributedPreparation(document);
		return;
	}
	size_t ready = 0;
	for (const auto& instance : runtime.instances) {
		if (instance.appearance != AppearanceState::Prepared || instance.waveGeneration != runtime.finiteWave.generation) continue;
		if (!ActiveInHierarchy(document, instance.rootEntityId)) continue;
		const bool complete = std::all_of(instance.baselineEntities.begin(), instance.baselineEntities.end(),
			[&](const auto& baseline) {
				const auto* entity = document.FindEntity(baseline.first);
				return entity && entity->parentId == baseline.second.parentId &&
					(!baseline.second.active || (entity->active && synchronized(*entity)));
			});
		if (complete) ++ready;
	}
	if (ready != group.slots.size()) {
		FailDistributedPreparation(document, "object synchronization", group.slots.size() - ready);
		return;
	}
	for (size_t index : group.slots) runtime.slots[index].published = true;
	if (group.ambush) {
		auto& slot = runtime.slots[group.slots.front()];
		for (auto& instance : runtime.instances) {
			if (instance.rootEntityId == slot.root && instance.rootEntityId != group.preparedAmbushRoot)
				instance.ringSlot = -1;
		}
		slot.root = group.preparedAmbushRoot;
		slot.ambush = group.ambush;
		specialAmbushPublished_ = true;
	}
	// 全員同時に描画だけを解放。Growing/FullSizePendingを通過するまで次更新の戦闘参加は保留する。
	for (auto& instance : runtime.instances) {
		if (instance.appearance != AppearanceState::Prepared) continue;
		instance.appearance = instance.scaleUp ? AppearanceState::Growing : AppearanceState::FullSizePending;
		instance.scale = instance.scaleUp ? instance.startScale : 1.0f;
		if (!instance.scaleUp) ++runtime.finiteWave.appearanceCompletedCount;
		++runtime.finiteWave.activatedCount;
	}
	runtime.firstGroupPublished = true;
	runtime.eligibleSince = 0;
	if (!group.opening) distributedCooldown_ = 0.75f;
#if defined(DEVELOPMENT)
	distributedPublishedForTrace_ = true;
#endif
	pendingGroup_.reset();
	RefreshStatus(document, runtime);
}

#if defined(DEVELOPMENT)
// DEBUG: 戦闘が途切れる理由の実機照合用。補充設計の判断と比較が済んだ時点で回収する。
bool SceneEnemySpawnerSystem::ShouldTraceDistributedSpawn(float realDelta, double battleSeconds) {
	if (std::isfinite(realDelta) && realDelta > 0.0f) {
		distributedTraceWait_ -= realDelta;
		distributedTraceRealTime_ += realDelta;
	}
	if (std::exchange(distributedPublishedForTrace_, false)) {
		distributedLastPublishTime_ = battleSeconds;
	} else if (distributedTraceWait_ > 0.0f) {
		return false;
	}
	distributedTraceWait_ = 1.0f;
	return true;
}

void SceneEnemySpawnerSystem::TraceDistributedSpawn(const SceneDocument& document, const SceneDistributedSpawnSettings& settings,
	const std::optional<SceneDistributedSpawnWorld>& world, uint64_t instance, double battleSeconds,
	uint64_t remainingKills, int nearCombatants, bool suspended) {
	int published = 0, pendingSlots = 0, eligible = 0;
	const int reserved = pendingGroup_ ? static_cast<int>(pendingGroup_->slots.size()) : 0;
	std::vector<SceneSpawnPointKey> sites;
	for (const auto& [id, runtime] : runtimes_) {
		if (runtime.run != SceneFiniteSpawnRun::DistributedMilestones || runtime.finiteWave.state != FiniteWaveState::Running) continue;
		published += runtime.finiteWave.activeCount;
		sites.push_back(id);
	}
	std::sort(sites.begin(), sites.end());
	const int freeSlots = (std::max)(0, settings.concurrentLimit - published - reserved);
	std::string candidates;
	for (const auto id : sites) {
		const auto& runtime = runtimes_.at(id);
		std::vector<size_t> slots;
		for (size_t i = 0; i < runtime.slots.size(); ++i) {
			const auto& slot = runtime.slots[i];
			if (!slot.spent && (!slot.root || !ActiveInHierarchy(document, slot.root))) slots.push_back(i);
		}
		const bool isReserved = pendingGroup_ && pendingGroup_->spawner == id;
		if (isReserved) slots = pendingGroup_->slots;
		else pendingSlots += static_cast<int>(slots.size());
		if (slots.empty()) continue;
		const auto resolved = ResolveEnemySpawnPoint(document, id);
		const char* reason = "eligible";
		double nearest = (std::numeric_limits<double>::infinity)(), farthest = 0.0;
		if (world) for (size_t i : slots) {
			const auto& p = runtime.slots[i].position;
			const auto distance = std::hypot(double(p.x) - world->playerPosition.x, double(p.z) - world->playerPosition.z);
			nearest = (std::min)(nearest, distance);
			farthest = (std::max)(farthest, distance);
		}
		const int count = static_cast<int>(slots.size());
		if (isReserved) reason = "reserved";
		else if (!resolved || !ActiveInHierarchy(document, id.spawnerEntityId)) reason = "disabled";
		else if (count > freeSlots) reason = "global_limit";
		else if (count > resolved->settings.maxAlive - runtime.finiteWave.activeCount) reason = "site_limit";
		else if (!world || !distributedBounds_.contains(runtime.distributedPrefab)) reason = "world_unavailable";
		else {
			double distanceSq = 0.0;
			if (CanPrepareGroup(runtime, slots, settings, *world, distanceSq, &reason)) ++eligible;
		}
		if (id.pointId) candidates += std::format(" {}.{}:{}:{:.1f}..{:.1f}:{}", id.spawnerEntityId, id.pointId, count, nearest, farthest, reason);
		else candidates += std::format(" {}:{}:{:.1f}..{:.1f}:{}", id.spawnerEntityId, count, nearest, farthest, reason);
	}
	const char* state = suspended ? "suspended" : pendingGroup_ ? "preparing" :
		!pendingSlots ? "finite_end" : !eligible ? "no_candidate" : distributedCooldown_ > 0 ? "cooldown" : "eligible";
	const auto pos = world ? std::format("{:.1f},{:.1f},{:.1f}", world->playerPosition.x, world->playerPosition.y, world->playerPosition.z) : "-";
	Logger::Log(std::format("[DistributedSpawn] scene={} generation={} real_update_s={:.2f} battle_s={:.2f} x_y_z={} near={} published={} reserved={} free={} remaining_kills={} waiting_slots={} eligible_groups={} cooldown_s={:.2f} since_publish_s={:.2f} state={} candidates={}\n",
		instance, document.GetContentGeneration(), distributedTraceRealTime_, battleSeconds, pos, nearCombatants, published, reserved, freeSlots,
		remainingKills, pendingSlots, eligible, distributedCooldown_, battleSeconds - distributedLastPublishTime_, state, candidates));
}
#endif

SceneSpawnFrame SceneEnemySpawnerSystem::BuildPresentationFrame(const SceneDocument& document, bool gameplayAllowed) const {
	SceneSpawnFrame frame;
	frame.documentGeneration = document.GetContentGeneration();
	if (frame.documentGeneration != documentGeneration_) return frame;
	for (const auto& [id, runtime] : runtimes_) {
		(void)id;
		for (const auto& instance : runtime.instances) {
			const auto* root = document.FindEntity(instance.rootEntityId);
			const bool prepared = instance.appearance == AppearanceState::Prepared;
			const bool growing = instance.appearance == AppearanceState::Growing || instance.appearance == AppearanceState::FullSizePending;
			const bool blocked = prepared || growing || instance.appearance == AppearanceState::Retired ||
				(instance.holdUntilGameplay && !gameplayAllowed) || (instance.scaleUp && !ActiveInHierarchy(document, instance.rootEntityId));
			if (root && (prepared || (instance.scaleUp && growing)) && ActiveInHierarchy(document, root->id))
				frame.visuals.push_back({root->id, instance.activationSerial, instance.scale});
			if (!blocked) continue;
			for (const auto& entity : document.GetEntities()) {
				if (instance.baselineEntities.contains(entity.id) || WithinBranch(document, entity.id, instance.rootEntityId)) frame.blockedEntityIds.insert(entity.id);
			}
		}
	}
	return frame;
}

std::vector<uint64_t> SceneEnemySpawnerSystem::ConsumeResetEntityIds() {
	std::vector<uint64_t> result;
	result.swap(resetEntityIds_);
	return result;
}

void SceneEnemySpawnerSystem::Clear() {
	runtimes_.clear();
	resetEntityIds_.clear();
	documentGeneration_ = 0;
	diagnostic_ = {};
	SetDistributedView(std::nullopt);
	pendingGroup_.reset();
	distributedBounds_.clear();
	unusableAmbushPrefabs_.clear();
	specialAmbush_.reset();
	specialAmbushPublished_ = false;
	distributedUpdate_ = 0;
	distributedCooldown_ = 0.0f;
#if defined(DEVELOPMENT)
	distributedTraceWait_ = 0.0f;
	distributedTraceRealTime_ = 0.0;
	distributedLastPublishTime_ = 0.0;
	distributedPublishedForTrace_ = false;
#endif
	// serialは再開始でも単調にする。残存Objectの再生resetとEditorの通知を取り違えない。
}

SceneEnemySpawnerSystem::Instance SceneEnemySpawnerSystem::CaptureInstance(const SceneDocument& document, uint64_t rootEntityId) const {
	Instance result;
	result.rootEntityId = rootEntityId;
	for (const auto& entity : document.GetEntities()) if (WithinBranch(document, entity.id, rootEntityId)) result.baselineEntities.emplace(entity.id, entity);
	return result;
}

bool SceneEnemySpawnerSystem::RestoreInstance(SceneDocument& document, const Instance& instance, const Vector3& spawnPosition) {
	if (!document.FindEntity(instance.rootEntityId) || instance.baselineEntities.empty()) return false;
	for (const auto& [id, baseline] : instance.baselineEntities) { (void)baseline; if (!document.FindEntity(id)) return false; }
	for (const auto& [id, baseline] : instance.baselineEntities) {
		*document.FindEntity(id) = baseline;
		resetEntityIds_.push_back(id);
	}
	auto* root = document.FindEntity(instance.rootEntityId);
	root->active = true;
	root->transform.translate = spawnPosition;
	return true;
}
