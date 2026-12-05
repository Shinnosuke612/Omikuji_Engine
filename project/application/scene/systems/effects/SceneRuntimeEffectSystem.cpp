// 役割: 攻撃EffectのResource解決とParticleコンポーネントの発生・持続を実装する。
#include "SceneRuntimeEffectSystem.h"

#include "../../SceneRuntimeObjectBinding.h"
#include "../../../../engine/math/Math.h"
#include "../../../../engine/particle/ParticleEffectResource.h"
#include "../../../../engine/particle/ParticleManager.h"
#include "../../../../engine/scene/SceneDocument.h"
#include "../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../engine/scene/SceneTransformResolver.h"
#include "../physics/ScenePhysicsSystem.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace {
	bool IsGroundWeaponMarker(const SceneDocument& document, const SceneEntity& entity) {
		if (entity.name != "GroundWeaponMarker") return false;
		const auto* weapon = document.FindEntity(entity.parentId);
		return weapon && SceneEntityQuery::HasComponent(*weapon, "PickupWeapon");
	}
	Vector3 WorldOrigin(const Matrix4x4& world) {
		return {world.m[3][0], world.m[3][1], world.m[3][2]};
	}

	bool IsFinitePosition(const Vector3& position) {
		return std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z);
	}

	bool SameParticleRule(const SceneParticleRule& left, const SceneParticleRule& right) {
		return left.particleTrigger == right.particleTrigger && left.particleEffectPath == right.particleEffectPath &&
			left.particleSpawnOffset.x == right.particleSpawnOffset.x && left.particleSpawnOffset.y == right.particleSpawnOffset.y &&
			left.particleSpawnOffset.z == right.particleSpawnOffset.z && left.particleAttackName == right.particleAttackName &&
			left.particleAttackTime == right.particleAttackTime && left.particleSpawnEntityId == right.particleSpawnEntityId &&
			left.particleSpawnEntityName == right.particleSpawnEntityName &&
			left.particleKnockbackVelocityMultiplier == right.particleKnockbackVelocityMultiplier &&
			left.particleFollowSourceTranslation == right.particleFollowSourceTranslation &&
			left.particleMoveVelocityMode == right.particleMoveVelocityMode &&
			left.particleEmissionMode == right.particleEmissionMode && left.particleDurationSeconds == right.particleDurationSeconds &&
			left.particleMovementSource == right.particleMovementSource && left.particleMovementMode == right.particleMovementMode &&
			left.particleMovementCooldownSeconds == right.particleMovementCooldownSeconds;
	}
	constexpr float kMovementStartSpeed = 0.01f;
	constexpr float kMovementStopSpeed = 0.005f;
	constexpr const char* kDefaultHitParticlePath =
		"resources/particles/core_burst.json";

	Vector3 TransformCoord(const Vector3& value, const Matrix4x4& matrix) {
		const float x = value.x * matrix.m[0][0] + value.y * matrix.m[1][0] +
			value.z * matrix.m[2][0] + matrix.m[3][0];
		const float y = value.x * matrix.m[0][1] + value.y * matrix.m[1][1] +
			value.z * matrix.m[2][1] + matrix.m[3][1];
		const float z = value.x * matrix.m[0][2] + value.y * matrix.m[1][2] +
			value.z * matrix.m[2][2] + matrix.m[3][2];
		const float w = value.x * matrix.m[0][3] + value.y * matrix.m[1][3] +
			value.z * matrix.m[2][3] + matrix.m[3][3];
		const float inverseW = std::abs(w) > 0.000001f ? 1.0f / w : 1.0f;
		return { x * inverseW, y * inverseW, z * inverseW };
	}

	void EmitCpuParticle(const std::string& particleEffectPath, const Vector3& position) {
		ParticleEffectDesc effect{};
		if (
			particleEffectPath.empty() ||
			!ParticleEffectResource::Load(particleEffectPath, effect) ||
			effect.simulationType != ParticleSimulationType::kCPU
		) {
			return;
		}
		// CreateEmitterは同名Groupを消去するため、既存粒子を保つPrepare+Emitを使う。
		if (!ParticleEffectResource::PrepareParticleGroup(effect, false)) {
			return;
		}
		ParticleManager::GetInstance()->Emit(
			effect.name,
			position,
			effect.emitter.spawnSize,
			effect.emitter.count,
			effect.behavior,
			effect.emitter.spawnRegion
		);
	}
}

void SceneRuntimeEffectSystem::CaptureParticleDamageBaseline(const SceneDocument& document, const SceneHealthSystem& health) {
	particleDamageBaseline_.clear();
	for (const auto& entity : document.GetEntities()) {
		const auto* component = SceneEntityQuery::FindComponent(entity, "Particle");
		const auto started = startedParticleEntities_.find(entity.id);
		// Combat前に不在を観測した場合も、同じ番号の再追加に旧発火を引き継がない。
		if (started != startedParticleEntities_.end() && (!component || started->second.componentLocalId != component->localId)) {
			startedParticleEntities_.erase(started);
		}
		if (component && component->enabled &&
			std::any_of(component->particleRules.begin(), component->particleRules.end(), [](const SceneParticleRule& rule) {
				return (rule.particleTrigger == "OnDamageReceived" || rule.particleTrigger == "OnPlayerDamageReceived") &&
					!rule.particleEffectPath.empty();
			})) {
			particleDamageBaseline_.emplace(entity.id, ParticleDamageBaseline{component->localId, health.DamageRevision(entity.id)});
		}
	}
}

void SceneRuntimeEffectSystem::SpawnComponentParticles(const SceneDocument& document, const SceneHealthSystem& health,
	const std::unordered_set<uint64_t>& playerDamageReceivers, uint64_t playerEntityId,
	const std::vector<SceneAppliedKnockback>& appliedKnockbacks) {
	for (const auto& entity : document.GetEntities()) {
		if (IsGroundWeaponMarker(document, entity)) continue;
		const auto* component = SceneEntityQuery::FindComponent(entity, "Particle");
		if (!component) continue;
		const auto started = startedParticleEntities_.find(entity.id);
		const bool sameComponentStarted = started != startedParticleEntities_.end() && started->second.componentLocalId == component->localId;
		// 無効中も同一コンポーネントなら発火済みを保持する。
		if (sameComponentStarted) started->second.seen = true;
		if (!component->enabled || component->particleRules.empty()) continue;

		const bool cpuStarted = sameComponentStarted;
		const bool gpuStarted = sameComponentStarted && started->second.gpuStarted;
		const bool playStart = (!cpuStarted || (componentGpuStepOpen_ && !gpuStarted)) &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, entity);
		const auto baseline = particleDamageBaseline_.find(entity.id);
		// 実被弾はComponentごとに一回観測し、残っている対象の致死打もRevision差分で拾う。
		const bool damageReceived = baseline != particleDamageBaseline_.end() &&
			baseline->second.componentLocalId == component->localId &&
			SceneEntityQuery::FindEnabledComponent(entity, "Health") &&
			health.DamageRevision(entity.id) > baseline->second.damageRevision;
		const bool playerDamageReceived = damageReceived && playerDamageReceivers.contains(entity.id);
		const auto launch = std::find_if(appliedKnockbacks.begin(), appliedKnockbacks.end(), [&](const SceneAppliedKnockback& applied) {
			return playerEntityId && applied.attackerEntityId == playerEntityId && applied.healthReceiverEntityId == entity.id;
		});
		const bool playerKnockback = launch != appliedKnockbacks.end() && SceneEntityQuery::FindEnabledComponent(entity, "Health");
		if (!playStart && !damageReceived && !playerKnockback) continue;

		bool inspectedPlayStart = false;
		// 両条件が成立した場合も、行を一回だけ走査して配列順に発生する。
		for (size_t row = 0; row < component->particleRules.size(); ++row) {
			const auto& rule = component->particleRules[row];
			if (rule.particleEffectPath.empty()) continue;
			if (playStart && rule.particleTrigger == "OnPlayStart") {
				inspectedPlayStart = true;
				const auto* effect = FindComponentEffect(rule.particleEffectPath);
				const bool gpu = effect && effect->simulationType == ParticleSimulationType::kGPU;
				// CPUの開始を先に拾った停止stepでも、GPUの開始は次の正のLive stepに残す。
				if (gpu ? (gpuStarted || !componentGpuStepOpen_) : cpuStarted) continue;
				StartComponentParticle(document, entity, *component, row, entity);
			} else if (damageReceived && rule.particleTrigger == "OnDamageReceived") {
				StartComponentParticle(document, entity, *component, row, entity);
			} else if (playerDamageReceived && rule.particleTrigger == "OnPlayerDamageReceived") {
				StartComponentParticle(document, entity, *component, row, entity);
			} else if (playerKnockback && rule.particleTrigger == "OnPlayerKnockback") {
				StartComponentParticle(document, entity, *component, row, entity, &launch->horizontalVelocity);
			}
		}
		if (inspectedPlayStart) {
			startedParticleEntities_.insert_or_assign(entity.id, StartedParticle{component->localId, true,
				gpuStarted || componentGpuStepOpen_});
		}
	}
	particleDamageBaseline_.clear();
	for (auto it = startedParticleEntities_.begin(); it != startedParticleEntities_.end();) {
		if (!it->second.seen) {
			it = startedParticleEntities_.erase(it);
		} else {
			it->second.seen = false;
			++it;
		}
	}
}

void SceneRuntimeEffectSystem::SpawnAttackTimeParticles(const SceneDocument& document, const std::vector<SceneAttackTimeInterval>& intervals) {
	for (const auto& interval : intervals) {
		if (interval.documentGeneration != document.GetContentGeneration() ||
			!std::isfinite(interval.previousTime) || !std::isfinite(interval.currentTime)) continue;
		const auto* attackSetEntity = document.FindEntity(interval.attackSetEntityId);
		if (!attackSetEntity || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *attackSetEntity)) continue;
		const auto* component = SceneEntityQuery::FindEnabledComponent(*attackSetEntity, "Particle");
		if (!component) continue;
		for (size_t row = 0; row < component->particleRules.size(); ++row) {
			const auto& rule = component->particleRules[row];
			if (rule.particleTrigger != "OnAttackTime" || rule.particleAttackName != interval.attackName ||
				rule.particleEffectPath.empty() || !std::isfinite(rule.particleAttackTime) || rule.particleAttackTime < 0.0f) continue;
			// 新形式だけ実行の回復補正を適用する。既存CPU/GPU行の発火時刻は従来どおり。
			const bool raymarch = FindRaymarchEffect(rule.particleEffectPath) != nullptr;
			if (raymarch && rule.particleAttackTime > interval.recoveryTiming.authoredDuration) continue;
			const float time = raymarch ? interval.recoveryTiming.MapTime(rule.particleAttackTime) : rule.particleAttackTime;
			const bool crossed = time == 0.0f ? interval.fromStart :
				interval.previousTime < time && time <= interval.currentTime;
			if (!crossed) continue;

			const SceneEntity* spawnEntity = attackSetEntity;
			if (rule.particleSpawnEntityId || !rule.particleSpawnEntityName.empty()) {
				spawnEntity = rule.particleSpawnEntityId ? document.FindEntity(rule.particleSpawnEntityId) : nullptr;
				if (!spawnEntity && !rule.particleSpawnEntityName.empty()) spawnEntity = document.FindEntityByName(rule.particleSpawnEntityName);
			}
			if (!spawnEntity || spawnEntity->folder) continue;
			if (raymarch) {
				if (attackRaymarchRequests_.size() < 64)
					attackRaymarchRequests_.push_back({interval.documentGeneration, attackSetEntity->id,
						component->localId, spawnEntity->id, row, rule});
			} else {
				StartComponentParticle(document, *attackSetEntity, *component, row, *spawnEntity);
			}
		}
	}
}

void SceneRuntimeEffectSystem::UpdateEquippedAttackParticles(const SceneDocument& document,
	const SceneAttackTimeInterval* interval, uint64_t weaponIncarnation, const EquippedAttackParticleOrigin& resolveOrigin) {
	if (!interval || !weaponIncarnation || interval->documentGeneration != document.GetContentGeneration()) {
		equippedAttackEmitters_.clear();
		equippedParticleExecution_ = 0;
		return;
	}
	if (equippedParticleGeneration_ != interval->documentGeneration || equippedParticleExecution_ != interval->executionId ||
		equippedParticleWeapon_ != interval->attackSetEntityId || equippedParticleIncarnation_ != weaponIncarnation ||
		equippedParticleLoop_ != interval->loopCount) {
		equippedAttackEmitters_.clear();
		equippedParticleGeneration_ = interval->documentGeneration;
		equippedParticleExecution_ = interval->executionId;
		equippedParticleWeapon_ = interval->attackSetEntityId;
		equippedParticleIncarnation_ = weaponIncarnation;
		equippedParticleLoop_ = interval->loopCount;
	}
	const auto* weapon = document.FindEntity(interval->attackSetEntityId);
	const auto* component = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "Particle") : nullptr;
	if (!component) { equippedAttackEmitters_.clear(); return; }
	for (size_t row = 0; row < component->particleRules.size(); ++row) {
		const auto& rule = component->particleRules[row];
		if (rule.particleTrigger != "WhileEquippedAttackEmit" || rule.particleAttackName != interval->attackName ||
			!std::isfinite(rule.particleAttackTime) || !std::isfinite(rule.particleAttackEndTime) ||
			rule.particleAttackTime < 0.0f || rule.particleAttackEndTime <= rule.particleAttackTime ||
			rule.particleAttackEndTime > interval->recoveryTiming.authoredDuration) continue;
		const float start = interval->recoveryTiming.MapTime(rule.particleAttackTime);
		const float end = interval->recoveryTiming.MapTime(rule.particleAttackEndTime);
		if (interval->currentTime >= end) { equippedAttackEmitters_.erase(row); continue; }
		const float step = interval->currentTime - (std::max)(interval->previousTime, start);
		if (step <= 0.0f && !(interval->currentTime == start && interval->previousTime < start)) continue;
		const auto* effect = FindComponentEffect(rule.particleEffectPath);
		if (!effect || effect->simulationType != ParticleSimulationType::kCPU ||
			!std::isfinite(effect->emitter.frequency) || effect->emitter.frequency <= 0.0f) continue;
		const auto origin = resolveOrigin(rule);
		auto& emitter = equippedAttackEmitters_[row];
		if (!emitter.started) {
			if (origin && IsFinitePosition(*origin)) {
				emitter.started = EmitComponentParticles(rule, *effect, *origin, effect->emitter.count, nullptr, std::nullopt);
			}
			continue;
		}
		emitter.seconds += step;
		const double cycles = std::floor(emitter.seconds / effect->emitter.frequency);
		if (cycles < 1.0) continue;
		// 発生点が欠けた周期も消費し、床復帰時にまとめて出さない。
		emitter.seconds = std::fmod(emitter.seconds, effect->emitter.frequency);
		const auto count = static_cast<uint32_t>((std::min)(cycles * effect->emitter.count,
			static_cast<double>((std::numeric_limits<uint32_t>::max)())));
		if (origin && IsFinitePosition(*origin))
			EmitComponentParticles(rule, *effect, *origin, count, nullptr, std::nullopt);
	}
}

void SceneRuntimeEffectSystem::FlushAttackRaymarchVolumes(const SceneDocument& document,
	const RaymarchWorldResolver& renderWorld) {
	// Startの世代切替でクリアされても、当該Updateの要求を走査中に無効化しない。
	auto requests = std::exchange(attackRaymarchRequests_, {});
	for (const auto& request : requests) {
		if (request.generation != document.GetContentGeneration()) continue;
		const auto* owner = document.FindEntity(request.owner);
		const auto* source = document.FindEntity(request.source);
		const auto* component = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "Particle") : nullptr;
		if (!component || !source || component->localId != request.component || request.row >= component->particleRules.size() ||
			!SameParticleRule(request.rule, component->particleRules[request.row])) continue;
		const auto* effect = FindRaymarchEffect(request.rule.particleEffectPath);
		if (!effect) continue;
		const auto world = renderWorld(source->id);
		StartRaymarchVolume(document, *owner, *component, request.row, *source, *effect, false, world ? &*world : nullptr);
	}
}

void SceneRuntimeEffectSystem::BeginComponentGpuStep(const SceneDocument* document, uint64_t sceneInstance, float liveDelta) {
	auto* particles = ParticleManager::GetInstance();
	const auto generation = document ? document->GetContentGeneration() : 0;
	if (componentGpuSceneInstance_ != sceneInstance || componentGpuDocumentGeneration_ != generation) {
		particles->DiscardComponentGpuBursts(componentGpuSceneInstance_);
		componentGpuRules_.clear();
		componentGpuSceneInstance_ = sceneInstance;
		componentGpuDocumentGeneration_ = generation;
	}
	componentGpuStepOpen_ = document && sceneInstance != 0 && std::isfinite(liveDelta) && liveDelta > 0.0f;
	if (sceneInstance != 0) particles->BeginComponentGpuBursts(sceneInstance, componentGpuStepOpen_ ? liveDelta : 0.0f);
	if (!componentGpuStepOpen_) return;
	std::erase_if(componentGpuRules_, [&](const ComponentGpuRule& tracked) {
		const auto* owner = document->FindEntity(tracked.key.ownerEntity);
		const auto* source = document->FindEntity(tracked.key.sourceEntity);
		if (!owner && tracked.fixedOnDeath) return false;
		const auto* component = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "Particle") : nullptr;
		const bool invalid = !component || component->localId != tracked.key.componentLocalId ||
			tracked.key.row >= component->particleRules.size() || !SameParticleRule(tracked.rule, component->particleRules[tracked.key.row]) ||
			(!tracked.fixedOnDeath && (!source || !SceneEntityQuery::IsEntityActiveInHierarchy(*document, *source) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(*document, *owner)));
		if (invalid) particles->CancelComponentGpuBurst(tracked.key);
		return invalid;
	});
}

std::optional<ParticleManager::ComponentGpuRow> SceneRuntimeEffectSystem::QueueComponentGpuBurst(
	const SceneDocument& document, const SceneEntity& owner, const SceneComponent& component, size_t row,
	const SceneEntity& source, const ParticleEffectDesc& effect, const Vector3& position, bool fixedOnDeath) {
	if (!componentGpuStepOpen_ || componentGpuDocumentGeneration_ != document.GetContentGeneration()) return std::nullopt;
	const auto& rule = component.particleRules[row];
	auto tracked = std::find_if(componentGpuRules_.begin(), componentGpuRules_.end(), [&](const ComponentGpuRule& value) {
		return value.key.ownerEntity == owner.id && value.key.componentLocalId == component.localId && value.key.row == row;
	});
	auto* particles = ParticleManager::GetInstance();
	if (tracked != componentGpuRules_.end() && (tracked->key.sourceEntity != source.id ||
		tracked->fixedOnDeath != fixedOnDeath || !SameParticleRule(tracked->rule, rule))) {
		particles->CancelComponentGpuBurst(tracked->key);
		componentGpuRules_.erase(tracked);
		tracked = componentGpuRules_.end();
	}
	const bool newRule = tracked == componentGpuRules_.end();
	const auto key = newRule ? ParticleManager::ComponentGpuRow{componentGpuSceneInstance_, componentGpuDocumentGeneration_,
		owner.id, source.id, component.localId, row, ++componentGpuRuleSerial_} : tracked->key;
	if (particles->QueueComponentGpuBurst(key, effect, position, effect.emitter.count) !=
		ParticleManager::ComponentGpuBurstResult::Accepted) return std::nullopt;
	if (newRule) componentGpuRules_.push_back({key, rule, fixedOnDeath});
	return key;
}

bool SceneRuntimeEffectSystem::StartComponentParticle(const SceneDocument& document, const SceneEntity& owner,
	const SceneComponent& component, size_t row, const SceneEntity& source, const Vector3* horizontalKnockback, bool onDeath,
	const Vector3* movementDelta, const DeathParticleSourceSample* deathSource) {
	const auto& rule = component.particleRules[row];
	const bool charge = rule.particleTrigger == "WhileEnemyChargeWindup";
	const bool timed = !charge && rule.particleEmissionMode == "Timed";
	const bool sustained = timed || charge;
	const bool backwardSide = rule.particleTrigger == "OnMove" && rule.particleMoveVelocityMode == "BackwardRandomSide";
	if (rule.particleEffectPath.empty() || (!sustained && rule.particleEmissionMode != "Once")) return false;
	if (const auto* volume = FindRaymarchEffect(rule.particleEffectPath))
		return StartRaymarchVolume(document, owner, component, row, source, *volume, onDeath);
	if (rule.particleTrigger == "OnMove" && rule.particleMoveVelocityMode != "Material" &&
		(!backwardSide || timed || !movementDelta)) return false;
	if (timed && (!std::isfinite(rule.particleDurationSeconds) || rule.particleDurationSeconds <= 0.0f)) return false;
	if (sustained && !onDeath && std::any_of(componentEmitters_.begin(), componentEmitters_.end(), [&](const ComponentEmitter& emitter) {
		return !emitter.fixedPosition && emitter.ownerId == owner.id && emitter.componentLocalId == component.localId &&
			emitter.row == row && SameParticleRule(emitter.rule, rule);
	})) return false; // 同じ生存期間の行は再発火しても残り時間を更新しない。

	const auto* effect = FindComponentEffect(rule.particleEffectPath);
	if (!effect || (sustained && (!std::isfinite(effect->emitter.frequency) || effect->emitter.frequency <= 0.0f))) return false;
	const auto world = SceneTransformResolver::ResolveSceneWorldMatrix(document, source);
	const Vector3 position = TransformCoord(rule.particleSpawnOffset, world);
	std::optional<ParticleManager::ComponentGpuRow> gpuRow;
	std::shared_ptr<ParticleManager::SourceTranslation> deathFollow;
	if (effect->simulationType == ParticleSimulationType::kGPU) {
		if (backwardSide || !componentGpuStepOpen_ || !IsFinitePosition(position) ||
			(!onDeath && !SceneEntityQuery::IsEntityActiveInHierarchy(document, source))) return false;
		gpuRow = QueueComponentGpuBurst(document, owner, component, row, source, *effect, position, onDeath);
		// 枠拒否を同じ移動開始で反復せず、既存の次の発火機会まで待つ。
		if (!gpuRow) return true;
	} else {
		std::optional<ParticleManager::SourceTranslationAtSpawn> sourceTranslation;
		if (rule.particleFollowSourceTranslation && !onDeath)
			sourceTranslation = CaptureParticleSourceTranslation(document, source, world);
		if (onDeath && deathSource && rule.particleFollowSourceTranslation && IsFinitePosition(position)) {
			const auto generation = document.GetContentGeneration();
			auto& tracked = deathParticleSources_[source.id];
			if (!tracked.translation || tracked.documentGeneration != generation ||
				tracked.incarnation != deathSource->incarnation || tracked.poolActivation != deathSource->poolActivation) {
				tracked = {generation, deathSource->incarnation, deathSource->poolActivation,
					std::make_shared<ParticleManager::SourceTranslation>()};
				tracked.translation->origin = deathSource->origin;
			}
			deathFollow = tracked.translation;
			sourceTranslation = ParticleManager::SourceTranslationAtSpawn{
				deathFollow, deathSource->origin, deathFollow->publication};
		}
		if (backwardSide) return EmitBackwardSideBurst(*effect, position, *movementDelta, sourceTranslation);
		if (!EmitComponentParticles(rule, *effect, position, effect->emitter.count, horizontalKnockback, sourceTranslation)) return false;
	}
	if (sustained && (onDeath || !deathParticleOwners_.contains(owner.id))) {
		ComponentEmitter emitter;
		emitter.ownerId = owner.id;
		emitter.componentLocalId = component.localId;
		emitter.sourceId = source.id;
		emitter.row = row;
		emitter.rule = rule;
		emitter.gpuRow = gpuRow;
		if (deathFollow) {
			// 死亡時のオフセットはワールドに固定し、追加放出では表示元の並進だけを加える。
			emitter.deathFollowOffset = Math::Subtract(position, deathSource->origin);
			emitter.deathFollowSource = std::move(deathFollow);
			emitter.deathFollowJustStarted = true;
		} else if (onDeath) emitter.fixedPosition = position;
		if (horizontalKnockback) emitter.horizontalKnockback = *horizontalKnockback;
		componentEmitters_.push_back(std::move(emitter));
	}
	return true;
}

void SceneRuntimeEffectSystem::SpawnDeathParticles(const SceneDocument& document, uint64_t entityId) {
	StartDeathParticles(document, entityId, nullptr);
}

void SceneRuntimeEffectSystem::StartDeathParticles(const SceneDocument& document, uint64_t entityId,
	const DeathParticleSourceResolver* resolveSource) {
	movementOwners_.erase(entityId);
	std::erase_if(raymarchVolumes_, [entityId](const auto& volume) {
		return !volume.fixedOnDeath && (volume.owner == entityId || volume.source == entityId);
	});
	const auto* owner = document.FindEntity(entityId);
	const auto* component = owner ? SceneEntityQuery::FindComponent(*owner, "Particle") : nullptr;
	std::erase_if(componentEmitters_, [entityId](const ComponentEmitter& emitter) {
		if (emitter.fixedPosition || emitter.deathFollowSource ||
			(emitter.ownerId != entityId && emitter.sourceId != entityId)) return false;
		if (emitter.gpuRow) ParticleManager::GetInstance()->CancelComponentGpuBurst(*emitter.gpuRow);
		return true;
	});
	if (!component || !deathParticleOwners_.insert(entityId).second || !component->enabled) return;
	std::optional<DeathParticleSourceSample> deathSource;
	bool resolved = false;
	for (size_t row = 0; row < component->particleRules.size(); ++row) {
		const auto& rule = component->particleRules[row];
		if (rule.particleTrigger != "OnDeath") continue;
		if (!resolved && resolveSource && rule.particleFollowSourceTranslation) {
			deathSource = (*resolveSource)(entityId);
			resolved = true;
		}
		StartComponentParticle(document, *owner, *component, row, *owner, nullptr, true, nullptr,
			deathSource ? &*deathSource : nullptr);
	}
}

void SceneRuntimeEffectSystem::AdvanceComponentEmitters(const SceneDocument& document, float ownerDelta, float deathDelta) {
	// 通常は戦闘秒、死亡継続中はそのワールドの進行分。描画やPauseからは進めない。
	if (std::isfinite(deathDelta) && deathDelta > 0.0f) {
		for (auto& volume : raymarchVolumes_) volume.draw.elapsedSeconds += deathDelta;
	}
	std::erase_if(raymarchVolumes_, [](const auto& volume) { return volume.draw.elapsedSeconds >= volume.lifetime; });
	std::erase_if(deathParticleOwners_, [&](uint64_t id) { return !document.FindEntity(id); });
	for (auto it = componentEmitters_.begin(); it != componentEmitters_.end();) {
		auto& emitter = *it;
		// 移動・溜めの行は物理とCombatで継続条件が確定してから進める。
		if (emitter.deathFollowSource || emitter.rule.particleTrigger == "OnMove" ||
			emitter.rule.particleTrigger == "WhileEnemyChargeWindup") { ++it; continue; }
		const auto* owner = emitter.fixedPosition ? nullptr : document.FindEntity(emitter.ownerId);
		const auto* component = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "Particle") : nullptr;
		const auto* source = emitter.fixedPosition ? nullptr : document.FindEntity(emitter.sourceId);
		if (!emitter.fixedPosition && (!component || !source || component->localId != emitter.componentLocalId ||
			emitter.row >= component->particleRules.size() || !SameParticleRule(emitter.rule, component->particleRules[emitter.row]) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner))) {
			it = componentEmitters_.erase(it);
			continue;
		}
		const float delta = emitter.fixedPosition ? deathDelta : ownerDelta;
		if (AdvanceComponentEmitter(emitter, document, source, delta)) ++it;
		else it = componentEmitters_.erase(it);
	}
}

bool SceneRuntimeEffectSystem::AdvanceComponentEmitter(ComponentEmitter& emitter, const SceneDocument& document,
	const SceneEntity* source, float delta, const ParticleManager::SourceTranslationAtSpawn* deathFollow) {
	if (!std::isfinite(delta) || delta <= 0.0f) return true;
	if (emitter.gpuRow) {
		if (!componentGpuStepOpen_) return true;
		if (std::none_of(componentGpuRules_.begin(), componentGpuRules_.end(), [&](const ComponentGpuRule& tracked) {
			return tracked.key == *emitter.gpuRow;
		})) return false;
	}
	const auto* effect = FindComponentEffect(emitter.rule.particleEffectPath);
	if (!effect) return false;
	const bool charge = emitter.rule.particleTrigger == "WhileEnemyChargeWindup";
	const double duration = charge ? std::numeric_limits<double>::infinity() : emitter.rule.particleDurationSeconds;
	const double frequency = effect->emitter.frequency;
	emitter.elapsed = (std::min)(duration, emitter.elapsed + delta);
	// 0.1秒×3と0.3秒など、保存floatの精度で終了と等しい間隔は除く。
	double last = std::floor(emitter.elapsed / frequency);
	if (!charge) {
		const double exclusiveEnd = (duration + std::nextafter(emitter.rule.particleDurationSeconds, 0.0f)) * 0.5;
		last = (std::min)(last, std::ceil(exclusiveEnd / frequency) - 1.0);
	}
	if (last > emitter.lastInterval) {
		// 同じUpdateで越えた回数をまとめ、既存Emitの粒子容量で打ち切る。
		const double due = (last - emitter.lastInterval) * effect->emitter.count;
		const auto count = static_cast<uint32_t>((std::min)(due, static_cast<double>((std::numeric_limits<uint32_t>::max)())));
		Vector3 position{};
		std::optional<ParticleManager::SourceTranslationAtSpawn> sourceTranslation;
		if (deathFollow) {
			position = Math::Add(deathFollow->origin, emitter.deathFollowOffset);
			sourceTranslation = *deathFollow;
		} else if (emitter.fixedPosition) {
			position = *emitter.fixedPosition;
		} else {
			const auto world = SceneTransformResolver::ResolveSceneWorldMatrix(document, *source);
			position = TransformCoord(emitter.rule.particleSpawnOffset, world);
			if (!emitter.gpuRow && emitter.rule.particleFollowSourceTranslation)
				sourceTranslation = CaptureParticleSourceTranslation(document, *source, world);
		}
		if (emitter.gpuRow) {
			if (ParticleManager::GetInstance()->QueueComponentGpuBurst(*emitter.gpuRow, *effect, position, count) !=
				ParticleManager::ComponentGpuBurstResult::Accepted) return false;
		} else {
			EmitComponentParticles(emitter.rule, *effect, position, count,
				emitter.horizontalKnockback ? &*emitter.horizontalKnockback : nullptr, sourceTranslation);
		}
		emitter.lastInterval = last;
	}
	return emitter.elapsed < duration;
}

void SceneRuntimeEffectSystem::UpdateChargeParticles(const SceneDocument& document, float delta,
	const std::function<bool(uint64_t)>& isWindingUp) {
	if (!std::isfinite(delta) || delta <= 0.0f) return;
	// 通常の持続発生より後で更新し、同じフレームで中断・死亡した敵には最後の一吹きを出さない。
	for (auto it = componentEmitters_.begin(); it != componentEmitters_.end();) {
		auto& emitter = *it;
		if (emitter.rule.particleTrigger != "WhileEnemyChargeWindup") { ++it; continue; }
		const auto* owner = document.FindEntity(emitter.ownerId);
		const auto* component = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "Particle") : nullptr;
		if (component && component->localId == emitter.componentLocalId && emitter.row < component->particleRules.size() &&
			SameParticleRule(emitter.rule, component->particleRules[emitter.row]) &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner) && isWindingUp(owner->id) &&
			AdvanceComponentEmitter(emitter, document, owner, delta)) ++it;
		else it = componentEmitters_.erase(it);
	}
	for (const auto& owner : document.GetEntities()) {
		const auto* component = SceneEntityQuery::FindEnabledComponent(owner, "Particle");
		if (!component || deathParticleOwners_.contains(owner.id)) continue;
		for (size_t row = 0; row < component->particleRules.size(); ++row) {
			if (component->particleRules[row].particleTrigger != "WhileEnemyChargeWindup") continue;
			if (!SceneEntityQuery::IsEntityActiveInHierarchy(document, owner) || !isWindingUp(owner.id)) break;
			StartComponentParticle(document, owner, *component, row, owner);
		}
	}
}

void SceneRuntimeEffectSystem::ForgetParticleMovement(uint64_t entityId) {
	if (movementOwners_.erase(entityId) == 0) return;
	std::erase_if(componentEmitters_, [entityId](const ComponentEmitter& emitter) {
		if (emitter.rule.particleTrigger != "OnMove" || emitter.ownerId != entityId) return false;
		if (emitter.gpuRow) ParticleManager::GetInstance()->CancelComponentGpuBurst(*emitter.gpuRow);
		return true;
	});
}

void SceneRuntimeEffectSystem::UpdateMovementParticles(const SceneDocument& document, const SceneParticleMovementFrame& frame) {
	if (!frame.sceneInstanceId || frame.documentGeneration != document.GetContentGeneration() ||
		!std::isfinite(frame.worldDelta) || frame.worldDelta <= 0.0f) return;
	if (movementSceneInstanceId_ != frame.sceneInstanceId || movementDocumentGeneration_ != frame.documentGeneration) {
		movementOwners_.clear();
		std::erase_if(componentEmitters_, [](const ComponentEmitter& emitter) { return emitter.rule.particleTrigger == "OnMove"; });
		movementSceneInstanceId_ = frame.sceneInstanceId;
		movementDocumentGeneration_ = frame.documentGeneration;
	}

	for (const auto& sample : frame.samples) {
		const auto* owner = document.FindEntity(sample.entityId);
		const auto* component = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "Particle") : nullptr;
		const auto horizontalSpeed = [delta = frame.worldDelta](const Vector3& displacement) {
			return std::hypot(static_cast<double>(displacement.x), static_cast<double>(displacement.z)) / delta;
		};
		const double speedAll = horizontalSpeed(sample.worldDeltaXZ);
		const double speedVoluntary = horizontalSpeed(sample.voluntaryDeltaXZ);
		if (!sample.continuous || !std::isfinite(speedAll) || !std::isfinite(speedVoluntary) ||
			!component || owner->folder || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner) ||
			deathParticleOwners_.contains(sample.entityId)) {
			ForgetParticleMovement(sample.entityId);
			continue;
		}

		const auto& rules = component->particleRules;
		if (std::none_of(rules.begin(), rules.end(), [](const SceneParticleRule& rule) { return rule.particleTrigger == "OnMove"; })) {
			ForgetParticleMovement(owner->id);
			continue;
		}
		auto state = movementOwners_.find(owner->id);
		if (state != movementOwners_.end()) {
			if (state->second.seen) continue;
			// 並び替えや他の行の変更も含め、設定リストが変われば行番号についた旧状態を捨てる。
			if (state->second.componentLocalId != component->localId ||
				!std::equal(rules.begin(), rules.end(), state->second.rules.begin(), state->second.rules.end(), SameParticleRule)) {
				ForgetParticleMovement(owner->id);
				state = movementOwners_.end();
			}
		}
		if (state == movementOwners_.end()) {
			state = movementOwners_.emplace(owner->id, MovementOwner{
				component->localId, rules, std::vector<MovementRow>(rules.size()), true
			}).first;
		}
		state->second.seen = true;

		for (size_t row = 0; row < rules.size(); ++row) {
			const auto& rule = rules[row];
			if (rule.particleTrigger != "OnMove") continue;
			const bool repeat = rule.particleMovementMode == "Repeat";
			const bool voluntary = rule.particleMovementSource == "Voluntary";
			if ((!voluntary && rule.particleMovementSource != "All") ||
				(!repeat && rule.particleMovementMode != "OnStart") ||
				(repeat && (!std::isfinite(rule.particleMovementCooldownSeconds) || rule.particleMovementCooldownSeconds <= 0.0f))) continue;

			const double speed = voluntary ? speedVoluntary : speedAll;
			auto& movement = state->second.rows[row];
			auto emitter = std::find_if(componentEmitters_.begin(), componentEmitters_.end(), [&](const ComponentEmitter& existing) {
				return existing.rule.particleTrigger == "OnMove" && existing.ownerId == owner->id && existing.row == row;
			});
			if (speed <= kMovementStopSpeed) {
				movement = {MovementRow::Phase::Stopped};
				if (emitter != componentEmitters_.end()) {
					if (emitter->gpuRow) ParticleManager::GetInstance()->CancelComponentGpuBurst(*emitter->gpuRow);
					componentEmitters_.erase(emitter);
				}
				continue;
			}
			if (movement.phase == MovementRow::Phase::AwaitStop) {
				// 未観測の開始を補わず、繰り返しだけは実測した継続時間から途中参加する。
				if (!repeat || (speed < kMovementStartSpeed && movement.observedMovingSeconds == 0.0)) continue;
				movement.observedMovingSeconds += frame.worldDelta;
				if (movement.observedMovingSeconds < rule.particleMovementCooldownSeconds) continue;
			} else if (movement.phase == MovementRow::Phase::Stopped && speed < kMovementStartSpeed) continue;
			movement.phase = MovementRow::Phase::Moving;
			if (movement.started && repeat) {
				movement.cooldownRemaining = (std::max)(0.0, movement.cooldownRemaining - frame.worldDelta);
			}

			if (emitter != componentEmitters_.end()) {
				if (AdvanceComponentEmitter(*emitter, document, owner, frame.worldDelta)) continue;
				componentEmitters_.erase(emitter);
			}
			if (movement.started && (!repeat || movement.cooldownRemaining > 0.0)) continue;
			// 大きなstepでも間隔を遡らず、素材と発生位置が受理された時点から次を数える。
			const auto& movementDelta = voluntary ? sample.voluntaryDeltaXZ : sample.worldDeltaXZ;
			if (StartComponentParticle(document, *owner, *component, row, *owner, nullptr, false, &movementDelta)) {
				movement.started = true;
				movement.cooldownRemaining = repeat ? rule.particleMovementCooldownSeconds : 0.0;
			}
		}
	}

	std::erase_if(movementOwners_, [](const auto& entry) { return !entry.second.seen; });
	for (auto& [id, state] : movementOwners_) {
		(void)id;
		state.seen = false;
	}
	std::erase_if(componentEmitters_, [&](const ComponentEmitter& emitter) {
		return emitter.rule.particleTrigger == "OnMove" && !movementOwners_.contains(emitter.ownerId);
	});
}

const ParticleEffectDesc* SceneRuntimeEffectSystem::FindComponentEffect(const std::string& path) {
	auto cached = particleEffects_.find(path);
	if (cached == particleEffects_.end()) {
		std::optional<ParticleEffectDesc> effect;
		ParticleEffectDesc loaded;
		if (ParticleEffectResource::LoadComponentParticleEffect(path, loaded)) {
			if (loaded.simulationType == ParticleSimulationType::kCPU) {
				// 攻撃粒子と設定を共有しない。CPUのコンポーネント行は同じ素材参照のGroupへ追加する。
				loaded.name = "SceneParticleComponent:" + path;
			}
			effect.emplace(std::move(loaded));
		}
		cached = particleEffects_.emplace(path, std::move(effect)).first;
	}
	return cached->second ? &*cached->second : nullptr;
}

const RaymarchVolumeEffectDesc* SceneRuntimeEffectSystem::FindRaymarchEffect(const std::string& path) {
	if (auto it = particleEffects_.find(path); it != particleEffects_.end() && it->second) return nullptr;
	if (auto it = raymarchEffects_.find(path); it != raymarchEffects_.end())
		return it->second ? &*it->second : nullptr;
	RaymarchVolumeEffectDesc effect;
	auto& cache = raymarchEffects_[path];
	if (ParticleEffectResource::LoadRaymarchVolumeEffect(path, effect)) cache = effect;
	return cache ? &*cache : nullptr;
}

bool SceneRuntimeEffectSystem::StartRaymarchVolume(const SceneDocument& document, const SceneEntity& owner,
	const SceneComponent& component, size_t row, const SceneEntity& source,
	const RaymarchVolumeEffectDesc& effect, bool fixedOnDeath, const Matrix4x4* renderWorld
) {
	const auto& rule = component.particleRules[row];
	if (!rule.AcceptsRaymarchVolume()) return false;
	if (!fixedOnDeath && (deathParticleOwners_.contains(owner.id) ||
		!SceneEntityQuery::IsEntityActiveInHierarchy(document, source))) return false;
	if (raymarchGeneration_ != document.GetContentGeneration()) {
		ClearRaymarchVolumes();
		raymarchGeneration_ = document.GetContentGeneration();
	}
	const bool timed = rule.particleEmissionMode == "Timed";
	const float lifetime = timed ? rule.particleDurationSeconds : effect.lifetimeSeconds;
	if (!std::isfinite(lifetime) || lifetime <= 0.0f || raymarchVolumes_.size() >= 64) return false;
	if (timed && std::any_of(raymarchVolumes_.begin(), raymarchVolumes_.end(), [&](const auto& value) {
		return value.owner == owner.id && value.component == component.localId && value.row == row;
	})) return true; // 移動の再成立は受理済みとして扱い、同じボリュームの満了を延長しない。
	const Matrix4x4 sourceWorld = renderWorld ? *renderWorld : SceneTransformResolver::ResolveSceneWorldMatrix(document, source);
	const Vector3 origin = TransformCoord(rule.particleSpawnOffset, sourceWorld);
	const Vector3 sourceOrigin{sourceWorld.m[3][0], sourceWorld.m[3][1], sourceWorld.m[3][2]};
	const float determinant = Determinant(sourceWorld);
	if (!IsFinitePosition(origin) || !IsFinitePosition(sourceOrigin) ||
		!std::isfinite(determinant) || std::abs(determinant) < 0.000001f) return false;
	Matrix4x4 world = sourceWorld;
	world.m[3][0] = origin.x; world.m[3][1] = origin.y; world.m[3][2] = origin.z;
	RaymarchVolumeDrawItem draw{++raymarchSerial_, world, effect.shape, effect.radius, effect.capsuleHalfLength,
		effect.color, effect.emissionIntensity, effect.density, effect.edgeThickness, effect.noiseAmount,
		effect.noiseFrequency, effect.flowVelocity};
	raymarchVolumes_.push_back({draw, rule, owner.id, component.localId, source.id, row,
		sourceOrigin, origin, lifetime, fixedOnDeath, renderWorld != nullptr});
	return true;
}

void SceneRuntimeEffectSystem::PublishRaymarchVolumes(const SceneDocument& document, const RaymarchWorldResolver& renderWorld) {
	raymarchDrawItems_.clear();
	if (raymarchGeneration_ != document.GetContentGeneration()) {
		ClearRaymarchVolumes();
		return;
	}
	std::erase_if(raymarchVolumes_, [&](LiveRaymarchVolume& volume) {
		if (!volume.fixedOnDeath) {
			const auto* owner = document.FindEntity(volume.owner);
			const auto* source = document.FindEntity(volume.source);
			const auto* component = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "Particle") : nullptr;
			if (!component || !source || component->localId != volume.component ||
				volume.row >= component->particleRules.size() || !SameParticleRule(volume.rule, component->particleRules[volume.row]) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, *source)) return true;
			if (volume.rule.particleFollowSourceTranslation) {
				const auto rendered = volume.usesRenderWorld ? renderWorld(source->id) : std::nullopt;
				if (volume.usesRenderWorld && !rendered) return true;
				const auto current = rendered ? *rendered : SceneTransformResolver::ResolveSceneWorldMatrix(document, *source);
				const Vector3 translation{current.m[3][0], current.m[3][1], current.m[3][2]};
				const auto origin = Math::Add(volume.volumeOrigin, Math::Subtract(translation, volume.sourceOrigin));
				if (!IsFinitePosition(origin)) return true;
				volume.draw.localToWorld.m[3][0] = origin.x;
				volume.draw.localToWorld.m[3][1] = origin.y;
				volume.draw.localToWorld.m[3][2] = origin.z;
			}
		}
		raymarchDrawItems_.push_back(volume.draw);
		return false;
	});
}

void SceneRuntimeEffectSystem::ClearRaymarchVolumes() {
	attackRaymarchRequests_.clear();
	raymarchGeneration_ = 0;
	raymarchVolumes_.clear();
	raymarchDrawItems_.clear();
}

bool SceneRuntimeEffectSystem::EmitBackwardSideBurst(const ParticleEffectDesc& effect, const Vector3& position,
	const Vector3& movementDelta, const std::optional<ParticleManager::SourceTranslationAtSpawn>& sourceTranslation) {
	// 一吹き全体の初速を差し替える移動モードはCPU素材専用。
	if (effect.simulationType != ParticleSimulationType::kCPU) return false;
	const auto& base = effect.behavior.motion.linear.baseVelocity;
	const double length = std::hypot(static_cast<double>(movementDelta.x), static_cast<double>(movementDelta.z));
	if (!IsFinitePosition(position) || effect.behavior.motion.mode != ParticleManager::MovementMode::kLinear ||
		!IsFinitePosition(base) || base.x == 0.0f || base.z == 0.0f || !std::isfinite(length) || length <= 0.0) return false;

	const double fx = movementDelta.x / length, fz = movementDelta.z / length;
	const double rear = std::abs(static_cast<double>(base.z)), sideways = std::abs(static_cast<double>(base.x));
	const double maxVelocity = (std::numeric_limits<float>::max)();
	if (std::abs(fx) * rear + std::abs(fz) * sideways > maxVelocity ||
		std::abs(fz) * rear + std::abs(fx) * sideways > maxVelocity) return false;
	// +Zへ進む場合の右は+X。極端な速度差でfloat化後に片側や後方の成分が失われる素材は発生を見送る。
	const auto velocityFor = [&](double side) -> Vector3 {
		return {static_cast<float>(-fx * rear + fz * side), base.y, static_cast<float>(-fz * rear - fx * side)};
	};
	const auto right = velocityFor(sideways), left = velocityFor(-sideways);
	const auto forwardComponent = [&](const Vector3& velocity) { return fx * velocity.x + fz * velocity.z; };
	const auto rightComponent = [&](const Vector3& velocity) { return fz * velocity.x - fx * velocity.z; };
	if (forwardComponent(right) >= 0.0 || forwardComponent(left) >= 0.0 ||
		rightComponent(right) <= 0.0 || rightComponent(left) >= 0.0 ||
		!ParticleEffectResource::PrepareParticleGroup(effect, false)) return false;

	if (!moveSideRandom_) moveSideRandom_.emplace(std::random_device{}());
	auto behavior = effect.behavior;
	auto& linear = behavior.motion.linear;
	linear.baseVelocity = std::bernoulli_distribution{}(*moveSideRandom_) ? right : left;
	// 全粒に同じ水平初速を渡し、素材の水平乱数による左右の混在を防ぐ。
	linear.velocityRandomRange.x = 0.0f;
	linear.velocityRandomRange.z = 0.0f;
	ParticleManager::GetInstance()->Emit(effect.name, position, effect.emitter.spawnSize, effect.emitter.count,
		behavior, effect.emitter.spawnRegion, sourceTranslation);
	return true;
}

bool SceneRuntimeEffectSystem::EmitComponentParticles(const SceneParticleRule& rule, const ParticleEffectDesc& effect,
	const Vector3& position, uint32_t count, const Vector3* horizontalKnockback,
	const std::optional<ParticleManager::SourceTranslationAtSpawn>& sourceTranslation) {
	if (effect.simulationType != ParticleSimulationType::kCPU || !IsFinitePosition(position)) return false;
	if (horizontalKnockback) {
		if (effect.behavior.motion.mode != ParticleManager::MovementMode::kLinear) return false;
		const auto& base = effect.behavior.motion.linear.baseVelocity;
		const double x = horizontalKnockback->x, z = horizontalKnockback->z;
		const double length = std::hypot(x, z);
		if (!std::isfinite(length) || length <= 0.0) return false;
		auto behavior = effect.behavior;
		const double maxVelocity = (std::numeric_limits<float>::max)();
		if (rule.particleKnockbackVelocityMultiplier) {
			const double multiplier = *rule.particleKnockbackVelocityMultiplier;
			if (!std::isfinite(multiplier) || multiplier < 0.0) return false;
			const double velocityX = base.x + x * multiplier;
			const double velocityZ = base.z + z * multiplier;
			if (!std::isfinite(velocityX) || std::abs(velocityX) > maxVelocity ||
				!std::isfinite(velocityZ) || std::abs(velocityZ) > maxVelocity || !std::isfinite(base.y)) return false;
			behavior.motion.linear.baseVelocity = {static_cast<float>(velocityX), base.y, static_cast<float>(velocityZ)};
		} else {
			// 旧設定は素材の速さを保ち、方向だけを水平の吹き飛びに合わせる。
			const double speed = std::hypot(static_cast<double>(base.x), static_cast<double>(base.y), static_cast<double>(base.z));
			if (!std::isfinite(speed) || speed <= 0.0 || speed > maxVelocity) return false;
			behavior.motion.linear.baseVelocity = {static_cast<float>(speed * (x / length)), 0.0f, static_cast<float>(speed * (z / length))};
		}
		if (!ParticleEffectResource::PrepareParticleGroup(effect, false)) return false;
		ParticleManager::GetInstance()->Emit(effect.name, position, effect.emitter.spawnSize, count, behavior, effect.emitter.spawnRegion, sourceTranslation);
		return true;
	}
	if (!ParticleEffectResource::PrepareParticleGroup(effect, false)) return false;
	ParticleManager::GetInstance()->Emit(effect.name, position, effect.emitter.spawnSize, count, effect.behavior, effect.emitter.spawnRegion, sourceTranslation);
	return true;
}

std::optional<ParticleManager::SourceTranslationAtSpawn> SceneRuntimeEffectSystem::CaptureParticleSourceTranslation(
	const SceneDocument& document, const SceneEntity& source, const Matrix4x4& world) {
	const Vector3 origin = WorldOrigin(world);
	if (!IsFinitePosition(origin) || !SceneEntityQuery::IsEntityActiveInHierarchy(document, source)) {
		particleSourceTranslations_.erase(source.id);
		return std::nullopt;
	}
	auto found = particleSourceTranslations_.find(source.id);
	if (found == particleSourceTranslations_.end()) {
		auto value = std::make_shared<ParticleManager::SourceTranslation>();
		value->origin = origin;
		found = particleSourceTranslations_.emplace(source.id, std::move(value)).first;
	}
	// 同じ発生行列の原点を渡し、前回の公開値との差を新生粒へ混ぜない。
	return ParticleManager::SourceTranslationAtSpawn{found->second, origin, found->second->publication};
}

void SceneRuntimeEffectSystem::PublishParticleSourceTranslations(const SceneDocument& document) {
	for (auto it = particleSourceTranslations_.begin(); it != particleSourceTranslations_.end();) {
		const auto* source = document.FindEntity(it->first);
		if (it->second.use_count() == 1 || !source || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *source)) {
			it = particleSourceTranslations_.erase(it);
			continue;
		}
		const Vector3 origin = WorldOrigin(SceneTransformResolver::ResolveSceneWorldMatrix(document, *source));
		if (!IsFinitePosition(origin)) {
			it = particleSourceTranslations_.erase(it);
			continue;
		}
		it->second->origin = origin;
		++it->second->publication;
		++it;
	}
}

void SceneRuntimeEffectSystem::UpdateDeathParticleSources(const SceneDocument& document, float delta,
	const DeathParticleSourceResolver& resolveSource) {
	if (deathParticleSources_.empty()) return;
	const bool advancing = std::isfinite(delta) && delta > 0.0f;
	std::erase_if(deathParticleSources_, [&](const auto& entry) {
		const auto& tracked = entry.second;
		if (tracked.documentGeneration != document.GetContentGeneration() || tracked.translation.use_count() == 1)
			return true;
		const auto sample = resolveSource(entry.first);
		if (!sample || sample->incarnation != tracked.incarnation || sample->poolActivation != tracked.poolActivation)
			return true;
		if (advancing) {
			tracked.translation->origin = sample->origin;
			++tracked.translation->publication;
		}
		return false;
	});
	for (auto it = componentEmitters_.begin(); it != componentEmitters_.end();) {
		auto& emitter = *it;
		if (!emitter.deathFollowSource) { ++it; continue; }
		const auto tracked = deathParticleSources_.find(emitter.sourceId);
		if (tracked == deathParticleSources_.end() || tracked->second.translation != emitter.deathFollowSource) {
			it = componentEmitters_.erase(it);
			continue;
		}
		// 発生した更新のdtは死亡より前を含むため、初回の粒に追加発生を重ねない。
		if (std::exchange(emitter.deathFollowJustStarted, false) || !advancing) { ++it; continue; }
		const auto& translation = emitter.deathFollowSource;
		const ParticleManager::SourceTranslationAtSpawn anchor{translation, translation->origin, translation->publication};
		if (AdvanceComponentEmitter(emitter, document, nullptr, delta, &anchor)) ++it;
		else it = componentEmitters_.erase(it);
	}
}

void SceneRuntimeEffectSystem::ResetParticleEntity(uint64_t entityId) {
	std::erase_if(raymarchVolumes_, [entityId](const auto& volume) {
		return volume.owner == entityId || volume.source == entityId;
	});
	std::erase_if(componentGpuRules_, [entityId](const ComponentGpuRule& tracked) {
		if (tracked.key.ownerEntity != entityId && tracked.key.sourceEntity != entityId) return false;
		ParticleManager::GetInstance()->CancelComponentGpuBurst(tracked.key);
		return true;
	});
	particleSourceTranslations_.erase(entityId);
	deathParticleSources_.erase(entityId);
	startedParticleEntities_.erase(entityId);
	particleDamageBaseline_.erase(entityId);
	deathParticleOwners_.erase(entityId);
	movementOwners_.erase(entityId);
	std::erase_if(componentEmitters_, [entityId](const ComponentEmitter& emitter) {
		return (!emitter.fixedPosition || emitter.gpuRow) && (emitter.ownerId == entityId || emitter.sourceId == entityId);
	});
}

void SceneRuntimeEffectSystem::ClearGuardParticles() {
	for (const auto& [row, ring] : guardRings_)
		ParticleManager::GetInstance()->RemoveManualParticle(ring.group, ring.handle);
	guardRings_.clear();
}

void SceneRuntimeEffectSystem::UpdateGuardParticles(const SceneDocument& document, const SceneEntity& player, float progress, bool success) {
	const auto* component = SceneEntityQuery::FindEnabledComponent(player, "Particle");
	if (progress < 0 || !component) ClearGuardParticles();
	if (!component || (progress < 0 && !success)) return;
	const auto world = SceneTransformResolver::ResolveSceneWorldMatrix(document, player);
	auto* particles = ParticleManager::GetInstance();
	for (size_t i = 0; i < component->particleRules.size(); ++i) {
		const auto& row = component->particleRules[i];
		const bool ring = progress >= 0 && row.particleTrigger == "WhilePlayerParryWindow";
		if (!ring && !(success && row.particleTrigger == "OnPlayerParry")) continue;
		const auto* effect = FindComponentEffect(row.particleEffectPath);
		const auto position = TransformCoord(row.particleSpawnOffset, world);
		if (!effect || effect->simulationType != ParticleSimulationType::kCPU || !IsFinitePosition(position)) continue;
		if (!ring) {
			EmitComponentParticles(row, *effect, position, effect->emitter.count, nullptr, std::nullopt);
			continue;
		}
		auto& active = guardRings_[i];
		if (active.handle && particles->SetManualParticle(active.group, active.handle, position, progress)) continue;
		if (!ParticleEffectResource::PrepareParticleGroup(*effect, false)) continue;
		active = {effect->name, particles->CreateManualParticle(effect->name, position, effect->behavior)};
		particles->SetManualParticle(active.group, active.handle, position, progress);
	}
}

void SceneRuntimeEffectSystem::ClearWeaponSelectionAura() {
	if (selectionAuraKey_ && selectionAuraHandle_) {
		ParticleManager::GetInstance()->RemoveSelectionAura(selectionAuraKey_->effectPath, selectionAuraHandle_);
	}
	selectionAuraHandle_ = 0;
	selectionAuraKey_.reset();
	selectionAuraDraw_ = {};
}

// Runtimeから確定済みの粒子刻みを受け取る。候補の入れ替えは0秒でも処理する。
void SceneRuntimeEffectSystem::SyncWeaponSelectionAura(const std::optional<SceneWeaponSelectionAuraKey>& key, float delta) {
	if (!key || !key->instance || !key->generation || !key->candidateId || key->effectPath.empty()) {
		ClearWeaponSelectionAura();
		return;
	}
	auto* particles = ParticleManager::GetInstance();
	if (selectionAuraKey_ != key) {
		ClearWeaponSelectionAura();
		selectionAuraKey_ = key;
		if (selectionAuraPreparedPath_ != key->effectPath) {
			// 準備失敗を成功済みパスとして残さない。次の選択確定時に再試行し、同じ選択中は回さない。
			selectionAuraPreparedPath_.clear();
			selectionAuraEffect_.reset();
			ParticleEffectDesc effect;
			if (ParticleEffectResource::LoadWeaponSelectionAuraEffect(key->effectPath, effect) &&
				particles->PrepareSelectionAura(key->effectPath, effect)) {
				selectionAuraPreparedPath_ = key->effectPath;
				selectionAuraEffect_.emplace(std::move(effect));
			}
		}
	} else {
		if (!selectionAuraHandle_ || particles->AdvanceSelectionAura(key->effectPath, selectionAuraHandle_, delta)) return;
		particles->RemoveSelectionAura(key->effectPath, selectionAuraHandle_);
		selectionAuraHandle_ = 0;
	}
	if (selectionAuraEffect_) {
		selectionAuraHandle_ = particles->StartSelectionAura(key->effectPath, selectionAuraEffect_->behavior);
		if (!selectionAuraHandle_) {
			selectionAuraPreparedPath_.clear();
			selectionAuraEffect_.reset();
		}
	}
}

bool SceneRuntimeEffectSystem::DrawWeaponSelectionAuraToDisplay(const Matrix4x4& world, const Vector3& localCenter,
	Camera* camera, uint64_t renderSerial) {
	if (!selectionAuraKey_ || !selectionAuraHandle_ || !camera || !renderSerial ||
		selectionAuraDraw_.renderSerial == renderSerial) return false;
	const auto& key = *selectionAuraKey_;
	selectionAuraDraw_ = {key.instance, key.generation, key.candidateId, renderSerial, false};
	const Vector3 center = TransformCoord(localCenter, world);
	if (IsFinitePosition(center)) {
		selectionAuraDraw_.submitted = ParticleManager::GetInstance()->DrawSelectionAuraToDisplay(
			key.effectPath, selectionAuraHandle_, center, camera);
	}
	return selectionAuraDraw_.submitted;
}

void SceneRuntimeEffectSystem::ResetParticleComponents() {
	ClearRaymarchVolumes();
	raymarchEffects_.clear();
	ClearWeaponSelectionAura();
	selectionAuraPreparedPath_.clear();
	selectionAuraEffect_.reset();
	ClearGuardParticles();
	ClearGroundWeaponMarkers();
	weaponBreakParticles_.clear();
	ParticleManager::GetInstance()->DiscardComponentGpuBursts(componentGpuSceneInstance_);
	componentGpuRules_.clear();
	componentGpuSceneInstance_ = 0;
	componentGpuDocumentGeneration_ = 0;
	componentGpuStepOpen_ = false;
	particleSourceTranslations_.clear();
	deathParticleSources_.clear();
	startedParticleEntities_.clear();
	particleDamageBaseline_.clear();
	particleEffects_.clear();
	componentEmitters_.clear();
	equippedAttackEmitters_.clear();
	equippedParticleExecution_ = 0;
	deathParticleOwners_.clear();
	movementOwners_.clear();
	movementSceneInstanceId_ = 0;
	movementDocumentGeneration_ = 0;
}

void SceneRuntimeEffectSystem::Spawn(
	SceneDocument& document,
	const ScenePhysicsSystem& physicsSystem,
	const std::vector<SceneAttackEffectRequest>& requests
) {
	for (const SceneAttackEffectRequest& request : requests) {
		const bool useLegacyPrefab = request.groundEffectType == "Prefab" ||
			(request.groundEffectType.empty() && !request.groundPrefabPath.empty());
		const bool useProceduralCrack = request.groundEffectType == "ProceduralCrack";
		if (request.particleEffectPath.empty() && !useLegacyPrefab && !useProceduralCrack) {
			continue;
		}
		const SceneEntity* spawnEntity = document.FindEntity(request.spawnEntityId);
		if (!spawnEntity) {
			spawnEntity = document.FindEntity(request.ownerEntityId);
		}
		if (!spawnEntity && !request.worldPosition) {
			continue;
		}
		const Vector3 position = request.worldPosition ? *request.worldPosition : TransformCoord(
			request.localOffset,
			SceneTransformResolver::ResolveSceneWorldMatrix(document, *spawnEntity)
		);
		if (!IsFinitePosition(position)) continue;
		EmitCpuParticle(request.particleEffectPath, position);
		if (!useLegacyPrefab && !useProceduralCrack) {
			continue;
		}
		const float probeDistance = (std::max)(request.groundProbeDistance, 0.0f);
		SceneStaticRaycastHit groundHit{};
		const bool hasGround = physicsSystem.RaycastStatic(
			Math::Add(position, { 0.0f, probeDistance * 0.5f, 0.0f }),
			{ 0.0f, -1.0f, 0.0f },
			probeDistance,
			groundHit
		);
		if (!hasGround && !request.worldPosition) {
			continue;
		}
		if (request.worldPosition) {
			// 接触の時点で確定した世界位置を優先。既存レイは法線の取得だけに使う。
			groundHit.position = *request.worldPosition;
			if (!hasGround) groundHit.normal = {0.0f, 1.0f, 0.0f};
		}
		if (useProceduralCrack) {
			groundCrackRequests_.push_back({
				groundHit.position, groundHit.normal,
				request.groundCrackRadius, request.groundCrackPrimaryBranchCount,
				request.groundCrackSegmentsPerBranch, request.groundCrackBranchProbability,
				request.groundCrackWidth, request.groundCrackLifetime,
				request.groundCrackSurfaceOffset,
				++groundCrackSpawnSerial_ * 747796405u
			});
			continue;
		}
		if (request.groundPrefabPath.empty()) { continue; }
		const uint64_t prefabId = document.InstantiatePrefab(
			request.groundPrefabPath, 0, true
		);
		SceneEntity* prefabRoot = document.FindEntity(prefabId);
		if (!prefabRoot) {
			continue;
		}
		prefabRoot->transform.translate = groundHit.position;
		groundPrefabs_.push_back({
			prefabId,
			(std::max)(request.groundPrefabLifetime, 0.0f)
		});
	}
}

std::vector<SceneGroundCrackSpawnRequest>
SceneRuntimeEffectSystem::ConsumeGroundCrackRequests() {
	std::vector<SceneGroundCrackSpawnRequest> result = std::move(groundCrackRequests_);
	groundCrackRequests_.clear();
	return result;
}

void SceneRuntimeEffectSystem::SpawnWeaponFlightHit(const Vector3& worldPosition) {
	EmitCpuParticle(kDefaultHitParticlePath, worldPosition);
}

void SceneRuntimeEffectSystem::SpawnHitEffects(
	const std::vector<SceneCombatHitEvent>& events
) {
	for (const SceneCombatHitEvent& event : events) {
		EmitCpuParticle(kDefaultHitParticlePath, event.hitPosition);
	}
}

void SceneRuntimeEffectSystem::PrepareWeaponBreakParticle(const std::string& path) {
	if (path.empty() || weaponBreakParticles_.contains(path)) return;
	ParticleEffectDesc effect;
	if (ParticleEffectResource::LoadOneShotCpuEffect(path, effect) &&
		ParticleManager::GetInstance()->PrepareWeaponBreakBurst(path, effect))
		weaponBreakParticles_.emplace(path, std::move(effect));
}

void SceneRuntimeEffectSystem::SpawnWeaponBreakParticle(const std::string& path, const Vector3& position,
	SceneReplayParticleOwner owner, uint64_t swapSerial) {
	const auto found = weaponBreakParticles_.find(path);
	if (found == weaponBreakParticles_.end() || !IsFinitePosition(position)) return;
	const auto& effect = found->second;
	ParticleManager::GetInstance()->EmitWeaponBreakBurst(path, effect, position, owner, swapSerial);
}

void SceneRuntimeEffectSystem::UpdateGroundWeaponMarkers(const SceneDocument& document, uint64_t equippedWeaponId) {
	auto* particles = ParticleManager::GetInstance();
	const auto findRule = [&](const SceneEntity* entity) -> const SceneParticleRule* {
		if (!entity || entity->parentId == equippedWeaponId || !IsGroundWeaponMarker(document, *entity) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, *entity)) return nullptr;
		const auto* parent = document.FindEntity(entity->parentId);
		const auto* component = SceneEntityQuery::FindEnabledComponent(*entity, "Particle");
		if (!SceneEntityQuery::FindEnabledComponent(*parent, "PickupWeapon") || !component ||
			component->particleRules.size() != 1) return nullptr;
		const auto& rule = component->particleRules.front();
		return rule.particleTrigger == "OnPlayStart" && rule.particleEmissionMode == "Once" ? &rule : nullptr;
	};
	std::erase_if(groundWeaponMarkers_, [&](const auto& item) {
		const auto* rule = findRule(document.FindEntity(item.first));
		if (rule && rule->particleEffectPath == item.second.path) return false;
		particles->RemoveManualParticle(item.second.group, item.second.handle);
		return true;
	});
	for (const auto& entity : document.GetEntities()) {
		const auto* rule = findRule(&entity);
		if (!rule) continue;
		const auto* effect = FindComponentEffect(rule->particleEffectPath);
		if (!effect || effect->simulationType != ParticleSimulationType::kCPU ||
			effect->behavior.render.primitiveType != ParticleManager::PrimitiveType::kCylinder) continue;
		const auto world = SceneTransformResolver::ResolveSceneWorldMatrix(document, entity);
		const auto position = TransformCoord(rule->particleSpawnOffset, world);
		if (!IsFinitePosition(position)) continue;
		auto& marker = groundWeaponMarkers_[entity.id];
		// 地上のワールド座標に置き、武器へ追従する発生元を割り当てない。
		if (particles->SetManualParticle(marker.group, marker.handle, position, 0.0f)) continue;
		if (!ParticleEffectResource::PrepareParticleGroup(*effect, false)) continue;
		marker = {rule->particleEffectPath, effect->name,
			particles->CreateManualParticle(effect->name, position, effect->behavior)};
	}
}

void SceneRuntimeEffectSystem::ClearGroundWeaponMarkers() {
	for (const auto& entry : groundWeaponMarkers_)
		ParticleManager::GetInstance()->RemoveManualParticle(entry.second.group, entry.second.handle);
	groundWeaponMarkers_.clear();
}

void SceneRuntimeEffectSystem::RemoveGroundWeaponMarker(uint64_t markerEntityId) {
	const auto found = groundWeaponMarkers_.find(markerEntityId);
	if (found == groundWeaponMarkers_.end()) return;
	ParticleManager::GetInstance()->RemoveManualParticle(found->second.group, found->second.handle);
	groundWeaponMarkers_.erase(found);
}

void SceneRuntimeEffectSystem::SpawnDeathEffects(
	const SceneDocument& document,
	const std::vector<SceneDeathEffectRequest>& requests,
	const DeathParticleSourceResolver& resolveSource
) {
	for (const SceneDeathEffectRequest& request : requests) {
		StartDeathParticles(document, request.entityId, &resolveSource);
		if (request.particleEffectPath.empty()) continue;
		const SceneEntity* entity = document.FindEntity(request.entityId);
		if (!entity) {
			continue;
		}
		const Vector3 position = TransformCoord(
			{}, SceneTransformResolver::ResolveSceneWorldMatrix(document, *entity)
		);
		EmitCpuParticle(request.particleEffectPath, position);
	}
}

void SceneRuntimeEffectSystem::Advance(SceneDocument& document, float deltaTime) {
	const float safeDeltaTime = (std::max)(deltaTime, 0.0f);
	for (auto iterator = groundPrefabs_.begin(); iterator != groundPrefabs_.end();) {
		iterator->remainingLifetime -= safeDeltaTime;
		if (iterator->remainingLifetime > 0.0f) {
			++iterator;
			continue;
		}
		const SceneEntity* entity = document.FindEntity(iterator->rootEntityId);
		const bool runtimeOnly = entity && entity->runtimeOnly;
		const bool wasDirty = document.IsDirty();
		document.RemoveEntity(iterator->rootEntityId);
		// Play中だけの短命Prefabの回収で、Authoring Documentを未保存にしない。
		if (runtimeOnly && !wasDirty) {
			document.MarkClean();
		}
		iterator = groundPrefabs_.erase(iterator);
	}
}

void SceneRuntimeEffectSystem::Clear(SceneDocument* document) {
	ResetParticleComponents();
	if (document) {
		for (const RuntimeGroundPrefab& effect : groundPrefabs_) {
			const SceneEntity* entity = document->FindEntity(effect.rootEntityId);
			const bool runtimeOnly = entity && entity->runtimeOnly;
			const bool wasDirty = document->IsDirty();
			document->RemoveEntity(effect.rootEntityId);
			// Clearでも同じくRuntime生成物だけをAuthoring Dirty対象から外す。
			if (runtimeOnly && !wasDirty) {
				document->MarkClean();
			}
		}
	}
	groundPrefabs_.clear();
	groundCrackRequests_.clear();
}
