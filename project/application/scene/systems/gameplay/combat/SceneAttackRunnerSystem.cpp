// 役割: AttackSetからコピーした定義を評価し、Combatが読むHitBoxの実行時値だけを更新する。
#include "../../../../../engine/scene/SceneAttackHitGeometryEvaluator.h"
#include "SceneAttackRunnerSystem.h"
#include "SceneStatSystem.h"
#include "SceneCombatSystem.h"
#include "../../physics/ScenePhysicsSystem.h"
#include "../../../../../engine/collision/OBBCollider.h"
#include "../../../../../engine/collision/SphereCollider.h"
#include "../../../../../engine/scene/ScenePrefabAnimationEvaluator.h"

#include "../../animation/ScenePrefabAnimationSystem.h"
#include "../../../SceneRuntimeObjectBinding.h"
#include "../../../../../engine/3d/Object3d.h"
#include "../../../../../engine/math/Math.h"
#include "../../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../../engine/scene/SceneTransformResolver.h"
#include "../../../../../engine/scene/SceneValidator.h"
#include "../../../../player/Player.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <unordered_set>
#include <utility>
#if defined(_DEBUG) || defined(DEVELOPMENT)
#include "../../../../../engine/debug/DebugRenderer.h"
#endif
#if defined(DEVELOPMENT)
#include <format>
#include "../../../../../engine/utility/Logger.h"
#endif

namespace {
bool ResolveWeaponAttack(const SceneDocument& document, uint64_t root, SceneAttackDefinition& attack,
	const std::unordered_set<uint64_t>* pausedGroundAnimators = nullptr) {
	const auto bind = [&](uint64_t& id, std::string& name, bool required) {
		if (!id && name.empty()) return !required;
		const auto within = [&](uint64_t target) {
			return target == root || document.IsDescendantOf(target, root);
		};
		if (id) {
			if (!document.FindEntity(id) || !within(id)) return false;
		} else {
			for (const auto& candidate : document.GetEntities()) if (candidate.name == name && within(candidate.id)) {
				if (id) return false;
				id = candidate.id;
			}
			if (!id) return false;
		}
		name.clear();
		return true;
	};
	if (!bind(attack.animationTargetEntityId, attack.animationTargetEntityName, false)) return false;
	const auto* animationOwner = document.FindEntity(attack.animationTargetEntityId ? attack.animationTargetEntityId : root);
	const auto* animator = animationOwner ? SceneEntityQuery::FindComponent(*animationOwner, "PrefabAnimator") : nullptr;
	if (animator && !animator->enabled && (!pausedGroundAnimators || !pausedGroundAnimators->contains(animationOwner->id))) return false;
	if (!animator || attack.animation.empty() || std::count_if(animator->prefabAnimationClips.begin(), animator->prefabAnimationClips.end(),
		[&](const auto& clip) { return clip.name == attack.animation; }) != 1) return false;
	for (auto& window : attack.hitWindows) {
		if (!bind(window.hitBoxEntityId, window.hitBoxEntityName, true)) return false;
		const auto* entity = document.FindEntity(window.hitBoxEntityId);
		if (!entity || !SceneEntityQuery::FindEnabledComponent(*entity, "HitBox") ||
			!SceneEntityQuery::FindEnabledComponent(*entity, "OBBCollider")) return false;
	}
	for (auto& effect : attack.effectEvents) {
		if (!bind(effect.spawnEntityId, effect.spawnEntityName, false)) return false;
	}
	return true;
}

const SceneAttackDefinition* FindEquippedAttack(const SceneDocument& document, uint64_t root, const std::string& name) {
	const auto* weapon = document.FindEntity(root);
	const auto* set = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "AttackSet") : nullptr;
	if (!set || name.empty() || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *weapon)) return nullptr;
	const SceneAttackDefinition* result = nullptr;
	for (const auto& attack : set->attackDefinitions) if (attack.name == name) {
		if (result) return nullptr;
		result = &attack;
	}
	return result;
}

bool AttackGeometryTarget(const SceneDocument& document, const SceneEntity* entity, const SceneAttackHitWindow& window) {
	if (!entity) return false;
	if (!document.FindEntity(window.hitBoxEntityId)) {
		int matches = 0;
		for (const auto& candidate : document.GetEntities()) if (candidate.name == window.hitBoxEntityName) ++matches;
		if (matches != 1) return false;
	}
	int hitBoxes = 0, colliders = 0;
	for (const auto& c : entity->components) {
		if (c.type == "HitBox") { if (!c.enabled) return false; ++hitBoxes; }
		if (c.type == "OBBCollider") { if (!c.enabled || !c.colliderIsTrigger) return false; ++colliders; }
		if (c.enabled && (c.type == "HurtBox" || c.type == "PhysicsBody")) return false;
	}
	if (hitBoxes != 1 || colliders != 1) return false;
	for (const auto& owner : document.GetEntities()) for (const auto& c : owner.components) {
		if (!c.enabled || c.type != "EnemyBehavior") continue;
		const auto* target = document.FindEntity(c.enemyAttackHitBoxEntityId);
		if (!target && !c.enemyAttackHitBoxEntityName.empty()) target = document.FindEntityByName(c.enemyAttackHitBoxEntityName);
		if (target && target->id == entity->id) return false;
	}
	return true;
}
	SceneComponent* FindHitBox(SceneEntity& entity) {
		return SceneEntityQuery::FindComponent(entity, "HitBox");
	}

	void ClampHalfSize(Vector3& halfSize) {
		halfSize.x = (std::max)(halfSize.x, 0.001f);
		halfSize.y = (std::max)(halfSize.y, 0.001f);
		halfSize.z = (std::max)(halfSize.z, 0.001f);
	}
}

#if defined(DEVELOPMENT)
void SceneAttackRunnerSystem::TraceSkippedHitWindows(uint64_t generation, uint64_t owner, uint64_t execution,
	int loop, std::string_view attack, std::span<const SceneAttackHitWindow> windows,
	float previous, float current, bool previousWasSampled) {
	if (!std::isfinite(previous) || !std::isfinite(current) || current <= previous) return;
	std::vector<size_t> crossed;
	for (size_t i = 0; i < windows.size(); ++i) {
		const auto& window = windows[i];
		if (!std::isfinite(window.startTime) || !std::isfinite(window.endTime) ||
			window.startTime < 0.0f || window.endTime <= window.startTime) continue;
		if ((previous < window.startTime || (!previousWasSampled && previous == window.startTime)) &&
			window.endTime <= current) crossed.push_back(i);
	}
	std::stable_sort(crossed.begin(), crossed.end(), [&](size_t a, size_t b) {
		return windows[a].startTime < windows[b].startTime;
	});
	for (const size_t i : crossed) {
		const auto& window = windows[i];
		Logger::Log(std::format(
			"[AttackWindowSkip] generation={} owner={} execution={} loop={} attack={} window={} box={} "
			"previous={:.7f} current={:.7f} start={:.7f} end={:.7f}\n",
			generation, owner, execution, loop, attack, i, window.hitBoxEntityId,
			previous, current, window.startTime, window.endTime));
	}
}
#endif

bool SceneAttackRunnerSystem::CanStartEquippedAttack(const SceneDocument& document, uint64_t weaponId,
	const std::string& attackName, const std::unordered_set<uint64_t>* pausedGroundAnimators) {
	const auto* definition = FindEquippedAttack(document, weaponId, attackName);
	if (!definition) return false;
	const auto* set = SceneEntityQuery::FindEnabledComponent(*document.FindEntity(weaponId), "AttackSet");
	if (set->attackSetSpearCombo.enabled) {
		const auto& settings = set->attackSetSpearCombo;
		if (!settings.IsValid()) return false;
		std::unordered_set<uint64_t> boxes;
		for (const char* stage : {"Attack1", "Attack2", "Attack3"}) {
			const auto* def = FindEquippedAttack(document, weaponId, stage);
			if (!def || def->hitWindows.size() != 1 || def->loopEnabled || def->bodyAnimation.empty()) return false;
			auto copy = *def;
			if (!ResolveWeaponAttack(document, weaponId, copy, pausedGroundAnimators)) return false;
			const auto& w = copy.hitWindows.front();
			if (!boxes.insert(w.hitBoxEntityId).second || !std::isfinite(w.startTime) || !std::isfinite(w.endTime) ||
				!std::isfinite(GetDuration(copy)) || w.payloadSource != "HitBox" || w.startTime < 0 || !(w.endTime > w.startTime) ||
				w.endTime > GetDuration(copy) || (copy.name == "Attack1" && settings.throwReleaseSeconds >= w.endTime)) return false;
		}
	}
	auto attack = *definition;
	return ResolveWeaponAttack(document, weaponId, attack, pausedGroundAnimators);
}

bool SceneAttackRunnerSystem::Start(
	SceneDocument& document,
	uint64_t ownerEntityId,
	uint64_t attackSetEntityId,
	const std::string& attackName,
	const SceneRunUpgradeModifiers& upgrades,
	bool equippedWeapon
) {
	if (deathContinuation_ || ownerEntityId == 0 || attackSetEntityId == 0 || attackName.empty()) {
		return false;
	}
	SceneEntity* attackSetEntity = document.FindEntity(attackSetEntityId);
	const SceneComponent* attackSet = attackSetEntity
		? SceneEntityQuery::FindEnabledComponent(*attackSetEntity, "AttackSet")
		: nullptr;
	if (!attackSet) {
		return false;
	}
	const auto definition = std::find_if(
		attackSet->attackDefinitions.begin(), attackSet->attackDefinitions.end(),
		[&attackName](const SceneAttackDefinition& candidate) {
			return candidate.name == attackName;
		}
	);
	if (definition == attackSet->attackDefinitions.end()) {
		return false;
	}
	auto attack = *definition;
	if (equippedWeapon && (!FindEquippedAttack(document, attackSetEntityId, attackName) ||
		!ResolveWeaponAttack(document, attackSetEntityId, attack))) return false;
	Runtime runtime{};
	const auto* owner = equippedWeapon && attackSet->attackSetSwordBackflip.enabled
		? document.FindEntity(ownerEntityId) : nullptr;
	if (owner && SceneEntityQuery::FindEnabledComponent(*owner, "PlayerBehavior") &&
		!*SceneValidator::SwordBackflipIssue(*attackSet, attackSet->attackSetSwordBackflip, owner)) {
		runtime.swordBackflip = attackSet->attackSetSwordBackflip;
		if (CanCarrySwordBackflipAnchor(ownerEntityId, attackSetEntityId, document.GetContentGeneration(), attackName)) {
			const auto& previous = runtimes_.at(ownerEntityId);
			if (previous.swordBackflip == runtime.swordBackflip) {
				runtime.swordAnchor = previous.swordAnchor;
				if (runtime.swordAnchor) {
					runtime.axesCaptured = true;
					runtime.startFacingEvaluated = true;
					runtime.forward = runtime.startForward = runtime.swordAnchor->forward;
					runtime.right = {runtime.forward.z, 0.0f, -runtime.forward.x};
				}
			}
		} else if (CanCarrySwordDive(ownerEntityId, attackSetEntityId, document.GetContentGeneration(), attackName)) {
			const auto& previous = runtimes_.at(ownerEntityId);
			if (previous.swordBackflip != runtime.swordBackflip) return false;
			runtime.swordAnchor = previous.swordAnchor;
			runtime.swordDive = true;
			runtime.startFacingEvaluated = true;
		} else if (attackName == runtime.swordBackflip.diveAttackName) {
			return false;
		}
	}
	if (equippedWeapon && attackSet->attackSetSpearCombo.enabled) {
		if (!CanStartEquippedAttack(document, attackSetEntityId, attackName)) return false;
		runtime.spear = attackSet->attackSetSpearCombo;
		runtime.spearRange = upgrades.ForOwner(ownerEntityId).attackRange;
		if (attackName != "Attack1") {
			if (!CanContinueSpear(ownerEntityId, attackSetEntityId, document.GetContentGeneration(), attackName)) return false;
			const auto& previous = runtimes_.at(ownerEntityId);
			runtime.center = previous.center;
			runtime.centerValid = true;
			runtime.releaseBasis = previous.releaseBasis;
			runtime.launchDirection = previous.launchDirection;
			runtime.terminalLocal = previous.terminalLocal;
			runtime.axesCaptured = true;
			runtime.forward = runtime.startForward = previous.forward;
			runtime.right = previous.right;
			runtime.startFacingEvaluated = true;
		}
	}
	if (const auto existing = runtimes_.find(ownerEntityId); existing != runtimes_.end()) {
		DeactivateActiveWindows(document, existing->second);
		runtimes_.erase(existing);
	}
	runtime.documentGeneration = document.GetContentGeneration();
	runtime.attackSetEntityId = attackSetEntityId;
	// 実行中にAuthoring Documentが再配置・編集されても攻撃時系列を変えない。
	runtime.definition = std::move(attack);
	runtime.recoveryTiming = RecoveryTiming(runtime.definition, runtime.spear.enabled ? 1.0f : upgrades.ForOwner(ownerEntityId).recovery);
	SceneEntity* animationTarget = ResolveEntity(
		document,
		runtime.definition.animationTargetEntityId,
		runtime.definition.animationTargetEntityName
	);
	runtime.animationTargetEntityId = animationTarget
		? animationTarget->id
		: attackSetEntityId;
	SceneEntity* facingTarget = ResolveEntity(
		document,
		runtime.definition.facingTargetEntityId,
		runtime.definition.facingTargetEntityName
	);
	runtime.facingTargetEntityId = facingTarget ? facingTarget->id : 0;
	runtime.attackExecutionId = nextAttackExecutionId_++;
	if (nextAttackExecutionId_ == 0) {
		nextAttackExecutionId_ = 1;
	}
	runtime.started = true;
	runtimes_[ownerEntityId] = std::move(runtime);
	return true;
}

float SceneAttackRunnerSystem::GetDuration(const SceneAttackDefinition& definition) {
	return (std::max)(definition.windup + definition.activeTime + definition.recovery, 0.0f);
}

SceneAttackRecoveryTiming SceneAttackRunnerSystem::RecoveryTiming(const SceneAttackDefinition& definition, float multiplier) {
	const float duration = GetDuration(definition);
	SceneAttackRecoveryTiming timing{duration, duration, 1};
	if (!std::isfinite(duration) || !std::isfinite(multiplier) || multiplier <= 0 || multiplier >= 1) return timing;
	float protectedEnd = definition.windup + definition.activeTime;
	if (!std::isfinite(protectedEnd)) return timing;
	for (const auto& window : definition.hitWindows) {
		if (!std::isfinite(window.startTime) || !std::isfinite(window.endTime)) return timing;
		if (window.endTime > window.startTime && window.endTime > 0 && window.startTime < duration)
			protectedEnd = (std::max)(protectedEnd, window.endTime);
	}
	for (const auto& effect : definition.effectEvents) {
		if (!std::isfinite(effect.time)) return timing;
		// 元の時計で発火しないイベントは、短縮可能な末尾を狭める根拠にしない。
		if (effect.time > duration ||
			(effect.particleEffectPath.empty() && effect.groundEffectType == "None" && effect.groundPrefabPath.empty())) continue;
		protectedEnd = (std::max)(protectedEnd, effect.time);
	}
	return {duration, std::clamp(protectedEnd, 0.0f, duration), multiplier};
}

SceneEntity* SceneAttackRunnerSystem::ResolveEntity(
	SceneDocument& document,
	uint64_t entityId,
	const std::string& entityName
) {
	if (entityId != 0) {
		if (SceneEntity* entity = document.FindEntity(entityId)) {
			return entity;
		}
	}
	return entityName.empty() ? nullptr : document.FindEntityByName(entityName);
}

void SceneAttackRunnerSystem::ResolvePlanarAxes(
	const SceneRuntimeObjectBinding* binding,
	Vector3& forward,
	Vector3& right
) {
	if (!binding || !binding->object) {
		forward = { 0.0f, 0.0f, 1.0f };
		right = { 1.0f, 0.0f, 0.0f };
		return;
	}
	const Matrix4x4& world = binding->object->GetWorldMatrix();
	forward = { world.m[2][0], 0.0f, world.m[2][2] };
	const float forwardLength = std::sqrt(forward.x * forward.x + forward.z * forward.z);
	if (forwardLength <= 0.0001f) {
		forward = { 0.0f, 0.0f, 1.0f };
	} else {
		forward = Math::Multiply(forward, 1.0f / forwardLength);
	}
	right = { forward.z, 0.0f, -forward.x };
}

void SceneAttackRunnerSystem::DeactivateWindow(
	SceneDocument& document,
	ActiveWindow& activeWindow
) {
	if (activeWindow.geometry.valid && keyedActiveCount_ > 0) --keyedActiveCount_;
	if (activeWindow.geometry.valid && activeWindow.geometry.generation != document.GetContentGeneration()) return;
	SceneEntity* entity = document.FindEntity(activeWindow.entityId);
	if (!entity) {
		return;
	}
	// disabledでも同じComponentなら復元。差替えられたComponentへは書かない。
	if (activeWindow.geometry.valid) {
		const auto& snapshot = activeWindow.geometry;
		const auto* owner = FindHitBox(*entity);
		if (owner && owner->hitBoxAttackExecutionId != snapshot.executionId) return;
		for (auto& c : entity->components) if (c.localId == snapshot.colliderId && c.type == "OBBCollider" && c.colliderShape == snapshot.shape) {
			c.colliderOffset = snapshot.offset;
			c.colliderSizeMultiplier = snapshot.halfSize;
			c.colliderSphereRadius = snapshot.radius;
			if (snapshot.shape == "Box") c.hitGeometryBoxRotation = snapshot.rotation;
		}
	}
	SceneComponent* hitBox = FindHitBox(*entity);
	if (activeWindow.usesLegacyPayload) {
		const HitBoxSnapshot& snapshot = activeWindow.legacySnapshot;
		entity->active = snapshot.active;
		if (hitBox) {
			hitBox->hitBoxDamage = snapshot.damage;
			hitBox->hitBoxPoiseDamage = snapshot.poiseDamage;
			hitBox->hitBoxKnockback = snapshot.knockback;
			hitBox->hitBoxVerticalKnockback = snapshot.verticalKnockback;
			hitBox->hitBoxHitStopDuration = snapshot.hitStopDuration;
			hitBox->hitBoxReactionTag = snapshot.reactionTag;
			hitBox->hitBoxKnockbackDirectionMode = snapshot.knockbackDirectionMode;
			hitBox->hitBoxKnockbackLocalDirection = snapshot.knockbackLocalDirection;
			hitBox->hitBoxHitPolicy = snapshot.hitPolicy;
			hitBox->hitBoxTargetCooldown = snapshot.targetCooldown;
		}
		if (snapshot.hasColliderHalfSizeSnapshot) {
			if (SceneComponent* collider = SceneEntityQuery::FindComponent(*entity, "OBBCollider");
				collider && collider->enabled && collider->colliderShape == "Box") {
				collider->colliderSizeMultiplier = snapshot.colliderHalfSize;
			}
		}
	} else {
		// 専用HitBoxは保存時inactiveが契約。キー形状は上で復元し、Payloadは保持。
		entity->active = false;
	}
	if (hitBox) {
		hitBox->hitBoxAttackExecutionId = 0;
		hitBox->hitBoxReactionPriority = 0xffffffffu;
	}
}

void SceneAttackRunnerSystem::DeactivateActiveWindows(
	SceneDocument& document,
	Runtime& runtime
) {
	for (ActiveWindow& activeWindow : runtime.activeWindows) {
		DeactivateWindow(document, activeWindow);
	}
	runtime.activeWindows.clear();
}

void SceneAttackRunnerSystem::UpdateHitWindows(
	SceneDocument& document,
	Runtime& runtime
) {
	struct DesiredWindow {
		size_t windowIndex = 0;
		SceneEntity* entity = nullptr;
		SceneComponent* hitBox = nullptr;
	};
	std::vector<DesiredWindow> desiredWindows;
	std::unordered_set<uint64_t> usedHitBoxEntities;
	for (size_t windowIndex = 0;
		windowIndex < runtime.definition.hitWindows.size();
		++windowIndex) {
		if (runtime.swordDive && windowIndex != runtime.swordBackflip.impactWindowIndex) continue;
		const SceneAttackHitWindow& window = runtime.definition.hitWindows[windowIndex];
		if (runtime.time < window.startTime || runtime.time >= window.endTime) {
			continue;
		}
		SceneEntity* entity = ResolveEntity(
			document, window.hitBoxEntityId, window.hitBoxEntityName
		);
		SceneComponent* hitBox = entity ? FindHitBox(*entity) : nullptr;
		if (!entity || !hitBox || !usedHitBoxEntities.insert(entity->id).second) {
			continue;
		}
		const bool keyed = !window.geometryTrack.keys.empty();
		if (keyed && (runtime.documentGeneration != document.GetContentGeneration() || runtime.invalidGeometryTargets.contains(entity->id))) continue;
		auto* collider = SceneEntityQuery::FindEnabledComponent(*entity,"OBBCollider");
		SceneAttackHitGeometryEvaluator::Issue issue;
		if (keyed && (!AttackGeometryTarget(document,entity,window) || !collider ||
			!SceneAttackHitGeometryEvaluator::Validate(window,GetDuration(runtime.definition),collider->colliderShape,issue))) continue;
		if (keyed) {
			bool replaced = false;
			for (const auto& active : runtime.activeWindows) if (active.entityId == entity->id && active.geometry.valid &&
				(active.geometry.colliderId != collider->localId || active.geometry.shape != collider->colliderShape)) replaced = true;
			if (replaced) { runtime.invalidGeometryTargets.insert(entity->id); continue; }
			SceneAttackHitGeometryEvaluator::Sample sample;
			if (!SceneAttackHitGeometryEvaluator::SampleTrack(window.geometryTrack,runtime.time,sample,issue)) continue;
		}
		bool conflict = false;
		if (keyed || keyedActiveCount_ > 0) for (const auto& [id, other] : runtimes_) {
			(void)id;
			if (&other == &runtime) continue;
			for (const auto& active : other.activeWindows) if (active.entityId == entity->id && (keyed || active.geometry.valid)) conflict = true;
		}
		if (conflict) continue;
		desiredWindows.push_back({ windowIndex, entity, hitBox });
	}

	auto remainsActive = [&desiredWindows](const ActiveWindow& activeWindow) {
		return std::any_of(
			desiredWindows.begin(), desiredWindows.end(),
			[&activeWindow](const DesiredWindow& desired) {
				return desired.windowIndex == activeWindow.windowIndex &&
					desired.entity->id == activeWindow.entityId;
			}
		);
	};
	for (auto iterator = runtime.activeWindows.begin();
		iterator != runtime.activeWindows.end();) {
		if (remainsActive(*iterator)) {
			++iterator;
			continue;
		}
		DeactivateWindow(document, *iterator);
		iterator = runtime.activeWindows.erase(iterator);
	}

	for (const DesiredWindow& desired : desiredWindows) {
		const bool alreadyActive = std::any_of(
			runtime.activeWindows.begin(), runtime.activeWindows.end(),
			[&desired](const ActiveWindow& activeWindow) {
				return activeWindow.windowIndex == desired.windowIndex &&
					activeWindow.entityId == desired.entity->id;
			}
		);
		const auto& geometryWindow = runtime.definition.hitWindows[desired.windowIndex];
		if (!geometryWindow.geometryTrack.keys.empty()) {
			auto* collider = SceneEntityQuery::FindComponent(*desired.entity,"OBBCollider");
			SceneAttackHitGeometryEvaluator::Sample sample;
			SceneAttackHitGeometryEvaluator::Issue issue;
			if (!SceneAttackHitGeometryEvaluator::SampleTrack(geometryWindow.geometryTrack,runtime.time,sample,issue)) continue;
			GeometrySnapshot snapshot;
			if (!alreadyActive) snapshot = {true,document.GetContentGeneration(),collider->localId,runtime.attackExecutionId,
				collider->colliderShape,collider->colliderOffset,collider->colliderSizeMultiplier,collider->colliderSphereRadius,
				collider->hitGeometryBoxRotation};
			collider->colliderOffset = sample.offset;
			if (sample.shape == "Box") {
				collider->colliderSizeMultiplier = sample.halfSize;
				collider->hitGeometryBoxRotation = sample.rotation;
			} else collider->colliderSphereRadius = sample.radius;
			if (alreadyActive) continue; // 形状更新だけでは命中serialを増やさない。
			ActiveWindow active;
			active.windowIndex = desired.windowIndex;
			active.entityId = desired.entity->id;
			active.geometry = snapshot;
			++keyedActiveCount_;
			desired.entity->active = true;
			++desired.hitBox->hitBoxAttackWindowSerial;
			desired.hitBox->hitBoxAttackExecutionId = runtime.attackExecutionId;
			desired.hitBox->hitBoxReactionPriority = static_cast<uint32_t>(desired.windowIndex);
			runtime.activeWindows.push_back(std::move(active));
			continue;
		}
		if (alreadyActive) continue;
		const SceneAttackHitWindow& window =
			runtime.definition.hitWindows[desired.windowIndex];
		ActiveWindow activeWindow{};
		activeWindow.windowIndex = desired.windowIndex;
		activeWindow.entityId = desired.entity->id;
		activeWindow.usesLegacyPayload = window.payloadSource != "HitBox";
		if (activeWindow.usesLegacyPayload) {
			SceneComponent* collider = SceneEntityQuery::FindComponent(
				*desired.entity, "OBBCollider"
			);
			const bool overrideColliderHalfSize = window.overrideHitBoxHalfSize &&
				collider && collider->enabled && collider->colliderShape == "Box";
			activeWindow.legacySnapshot = {
				desired.entity->id,
				desired.entity->active,
				desired.hitBox->hitBoxDamage,
				desired.hitBox->hitBoxPoiseDamage,
				desired.hitBox->hitBoxKnockback,
				desired.hitBox->hitBoxVerticalKnockback,
				desired.hitBox->hitBoxHitStopDuration,
				desired.hitBox->hitBoxReactionTag,
				desired.hitBox->hitBoxKnockbackDirectionMode,
				desired.hitBox->hitBoxKnockbackLocalDirection,
				desired.hitBox->hitBoxHitPolicy,
				desired.hitBox->hitBoxTargetCooldown,
				overrideColliderHalfSize,
				overrideColliderHalfSize ? collider->colliderSizeMultiplier : Vector3{}
			};
			if (overrideColliderHalfSize) {
				Vector3 halfSize = window.hitBoxHalfSize;
				ClampHalfSize(halfSize);
				collider->colliderSizeMultiplier = halfSize;
			}
			desired.hitBox->hitBoxDamage = window.damage;
			desired.hitBox->hitBoxPoiseDamage = window.poiseDamage;
			desired.hitBox->hitBoxKnockback = window.knockback;
			desired.hitBox->hitBoxVerticalKnockback = window.verticalKnockback;
			desired.hitBox->hitBoxHitStopDuration = window.hitStopDuration;
			desired.hitBox->hitBoxReactionTag = window.reactionTag;
			desired.hitBox->hitBoxKnockbackDirectionMode = window.knockbackDirectionMode;
			desired.hitBox->hitBoxKnockbackLocalDirection = window.knockbackLocalDirection;
			desired.hitBox->hitBoxHitPolicy = window.hitPolicy;
			desired.hitBox->hitBoxTargetCooldown = window.targetCooldown;
		}
		desired.entity->active = true;
		++desired.hitBox->hitBoxAttackWindowSerial;
		desired.hitBox->hitBoxAttackExecutionId = runtime.attackExecutionId;
		desired.hitBox->hitBoxReactionPriority =
			static_cast<uint32_t>(desired.windowIndex);
		runtime.activeWindows.push_back(std::move(activeWindow));
	}
}

std::vector<SceneAttackTimeInterval> SceneAttackRunnerSystem::Advance(
	SceneDocument& document,
	ScenePrefabAnimationSystem& prefabAnimationSystem,
	float deltaTime,
	const std::unordered_set<uint64_t>& blockedEntityIds,
	std::vector<SceneSkippedAttackWindow>* skipped
) {
	std::vector<SceneAttackTimeInterval> intervals;
	for (auto iterator = runtimes_.begin(); iterator != runtimes_.end();) {
		const uint64_t ownerEntityId = iterator->first;
		if (blockedEntityIds.contains(ownerEntityId)) { ++iterator; continue; }
		Runtime& runtime = iterator->second;
		SceneEntity* owner = document.FindEntity(ownerEntityId);
		if (!owner || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner)) {
			DeactivateActiveWindows(document, runtime);
			iterator = runtimes_.erase(iterator);
			continue;
		}
		if (!runtime.animationStarted && !runtime.swordDive) {
			SceneEntity* animationTarget =
				document.FindEntity(runtime.animationTargetEntityId);
			if (animationTarget && !runtime.definition.animation.empty()) {
				prefabAnimationSystem.Play(
					document, animationTarget->id, runtime.definition.animation, true, 0.1f
				);
			}
			runtime.animationStarted = true;
		}
		runtime.previousTime = runtime.time;
		const float safeDeltaTime = (std::max)(deltaTime, 0.0f);
		runtime.elapsedTime += safeDeltaTime;
		runtime.time = (std::min)(
			runtime.time + safeDeltaTime,
			runtime.recoveryTiming.Duration()
		);
		if (runtime.swordDive && !runtime.swordImpact) {
			const float impact = runtime.definition.hitWindows[runtime.swordBackflip.impactWindowIndex].startTime;
			const float holdPose = (std::max)(0.0f, impact - 0.05f);
			// 帰還時間へ予備姿勢を合わせ、支持床が確定するまでは着弾の手前に留める。
			if (runtime.swordDivePoseSeconds > 0.0f)
				runtime.time = runtime.previousTime + safeDeltaTime / runtime.swordDivePoseSeconds * holdPose;
			runtime.time = (std::min)(runtime.time, holdPose);
		}
		// 終端やループの巻き戻しより前に、実際に進んだ区間を渡す。
		if (runtime.time > runtime.previousTime) {
			if (!runtime.swordDive && runtime.definition.cameraShake && !runtime.shakeIssued) {
				const auto& shake = *runtime.definition.cameraShake;
				const float time = runtime.recoveryTiming.MapTime(shake.time);
				if (shake.IsValid(GetDuration(runtime.definition)) &&
					(time == 0.0f ? runtime.previousTime == 0.0f : runtime.previousTime < time && time <= runtime.time)) {
					runtime.shakeIssued = true;
					attackShakeRequests_.push_back({runtime.documentGeneration, ownerEntityId, runtime.attackSetEntityId,
						runtime.attackExecutionId, shake.strength, shake.duration});
				}
			}
			if (skipped && !runtime.spear.enabled && !runtime.swordDive) for (size_t index = 0; index < runtime.definition.hitWindows.size(); ++index) {
				const auto& window = runtime.definition.hitWindows[index];
				if (!std::isfinite(window.startTime) || !std::isfinite(window.endTime) ||
					window.startTime < 0.0f || window.endTime <= window.startTime ||
					window.endTime > runtime.time || window.startTime < runtime.previousTime ||
					(window.startTime == runtime.previousTime && runtime.previousTime > 0.0f)) continue;
				const auto* box = ResolveEntity(document, window.hitBoxEntityId, window.hitBoxEntityName);
				if (!box || blockedEntityIds.contains(box->id) || runtime.invalidGeometryTargets.contains(box->id)) continue;
				bool shadowed = false;
				for (size_t earlier = 0; earlier < index; ++earlier) {
					const auto& first = runtime.definition.hitWindows[earlier];
					if (first.startTime > window.startTime || first.endTime <= window.startTime) continue;
					if (ResolveEntity(document, first.hitBoxEntityId, first.hitBoxEntityName) == box) {
						shadowed = true;
						break;
					}
				}
				if (shadowed) continue;
				const auto* collider = SceneEntityQuery::FindEnabledComponent(*box, "OBBCollider");
				if (!collider || !collider->colliderIsTrigger || !SceneEntityQuery::FindEnabledComponent(*box, "HitBox")) continue;
				if (!window.geometryTrack.keys.empty()) {
					SceneAttackHitGeometryEvaluator::Issue issue;
					if (!AttackGeometryTarget(document, box, window) ||
						!SceneAttackHitGeometryEvaluator::Validate(window, GetDuration(runtime.definition), collider->colliderShape, issue)) continue;
				}
				const auto* payload = SceneEntityQuery::FindEnabledComponent(*box, "HitBox");
				SceneSkippedAttackWindow sample{ownerEntityId, box->id, runtime.attackExecutionId, static_cast<uint32_t>(index),
					window.startTime - runtime.previousTime, window, runtime.definition.bodyAnimation, *collider, *payload};
				// 同じBoxが直前の区間で借用されていれば、そちらの上書き前の値を使う。
				for (const auto& active : runtime.activeWindows) if (active.entityId == box->id) {
					if (active.geometry.valid) {
						sample.colliderBaseline->colliderOffset = active.geometry.offset;
						sample.colliderBaseline->colliderSizeMultiplier = active.geometry.halfSize;
						sample.colliderBaseline->colliderSphereRadius = active.geometry.radius;
						sample.colliderBaseline->hitGeometryBoxRotation = active.geometry.rotation;
					}
					if (active.usesLegacyPayload) {
						auto& hit = *sample.payloadBaseline;
						const auto& base = active.legacySnapshot;
						hit.hitBoxDamage = base.damage;
						hit.hitBoxPoiseDamage = base.poiseDamage;
						hit.hitBoxKnockback = base.knockback;
						hit.hitBoxVerticalKnockback = base.verticalKnockback;
						hit.hitBoxHitStopDuration = base.hitStopDuration;
						hit.hitBoxReactionTag = base.reactionTag;
						hit.hitBoxKnockbackDirectionMode = base.knockbackDirectionMode;
						hit.hitBoxKnockbackLocalDirection = base.knockbackLocalDirection;
						hit.hitBoxHitPolicy = base.hitPolicy;
						hit.hitBoxTargetCooldown = base.targetCooldown;
						if (base.hasColliderHalfSizeSnapshot)
							sample.colliderBaseline->colliderSizeMultiplier = base.colliderHalfSize;
					}
				}
				skipped->push_back(std::move(sample));
			}
#if defined(DEVELOPMENT)
			TraceSkippedHitWindows(runtime.documentGeneration, ownerEntityId, runtime.attackExecutionId,
				runtime.loopCount, runtime.definition.name, runtime.definition.hitWindows,
				runtime.previousTime, runtime.time, runtime.previousTime > 0.0f);
#endif
			intervals.push_back({runtime.attackSetEntityId, runtime.documentGeneration, runtime.definition.name,
				runtime.previousTime <= 0.0f, runtime.previousTime, runtime.time,
				ownerEntityId, runtime.attackExecutionId, runtime.loopCount, runtime.recoveryTiming,
				runtime.animationTargetEntityId, runtime.definition.animation});
			if (!runtime.swingAudioIssued && !runtime.definition.swingAudioClipPath.empty()) {
				const float authoredTime = runtime.definition.swingAudioTime;
				if (std::isfinite(authoredTime) && authoredTime >= 0.0f && authoredTime <= GetDuration(runtime.definition)) {
					const float cueTime = runtime.recoveryTiming.MapTime(authoredTime);
					// 終端を含む通過区間で取得する。ループでも実行IDを共有するので一回だけ。
					const bool crossed = cueTime == 0.0f ? runtime.previousTime == 0.0f :
						runtime.previousTime < cueTime && cueTime <= runtime.time;
					if (crossed) {
						runtime.swingAudioIssued = true;
						swingAudioRequests_.push_back({runtime.documentGeneration, ownerEntityId,
							runtime.attackSetEntityId, runtime.attackExecutionId, runtime.definition.swingAudioClipPath});
					}
				}
			}
		}
		for (const SceneAttackEffectEvent& effect : runtime.definition.effectEvents) {
			if ((runtime.spear.enabled && runtime.definition.name == "Attack3") || runtime.swordDive) continue; // 床接触時にのみ発火する。
			const bool crossedEffectTime = effect.time <= 0.0f
				? runtime.previousTime <= 0.0f && runtime.time > 0.0f
				: runtime.previousTime < effect.time && effect.time <= runtime.time;
			if (
				!crossedEffectTime ||
				(effect.particleEffectPath.empty() && effect.groundEffectType == "None" && effect.groundPrefabPath.empty())
			) {
				continue;
			}
			SceneEntity* spawnEntity = ResolveEntity(
				document, effect.spawnEntityId, effect.spawnEntityName
			);
			effectRequests_.push_back({
				ownerEntityId,
				spawnEntity ? spawnEntity->id : runtime.attackSetEntityId,
				effect.particleEffectPath,
				effect.localOffset,
				effect.groundPrefabPath,
				effect.groundProbeDistance,
				effect.groundPrefabLifetime,
				effect.groundEffectType,
				effect.groundCrackRadius,
				effect.groundCrackPrimaryBranchCount,
				effect.groundCrackSegmentsPerBranch,
				effect.groundCrackBranchProbability,
				effect.groundCrackWidth,
				effect.groundCrackLifetime,
				effect.groundCrackSurfaceOffset
			});
		}
		if (runtime.swordDive) DeactivateActiveWindows(document, runtime);
		else if (!runtime.spear.enabled) UpdateHitWindows(document, runtime);
		if (runtime.time >= runtime.recoveryTiming.Duration()) {
			DeactivateActiveWindows(document, runtime);
			const bool loopLimitReached = runtime.definition.loopMaxCount > 0 &&
				runtime.loopCount >= runtime.definition.loopMaxCount;
			const bool timeoutReached = runtime.definition.loopSafetyTimeout > 0.0f &&
				runtime.elapsedTime >= runtime.definition.loopSafetyTimeout;
			if (runtime.definition.loopEnabled && runtime.loopRequested && !runtime.finishWithoutLoop &&
				!loopLimitReached && !timeoutReached) {
				runtime.time = 0.0f;
				runtime.previousTime = 0.0f;
				runtime.appliedMotionProgress = 0.0f;
				runtime.animationStarted = false;
				++runtime.loopCount;
				++iterator;
				continue;
			}
			runtime.finished = !runtime.swordAnchor || runtime.definition.name != runtime.swordBackflip.launchAttackName ||
				runtime.swordAirEnded;
		}
		++iterator;
	}
	return intervals;
}

std::vector<SceneAttackAudioRequest> SceneAttackRunnerSystem::ConsumeSwingAudioRequests() {
	return std::exchange(swingAudioRequests_, {});
}

std::optional<SceneAttackAudioRequest> SceneAttackRunnerSystem::ConsumeHitAudioRequest(const SceneCombatHitEvent& hit) {
	if (!hit.acceptedHitSerial || !hit.attackExecutionId ||
		!std::isfinite(hit.actualHpDamage) || hit.actualHpDamage <= 0.0f) return std::nullopt;
	const auto found = runtimes_.find(hit.attackerEntityId);
	if (found == runtimes_.end()) return std::nullopt;
	auto& runtime = found->second;
	// 最終窓の受付は時計の完了後にも届く。finishedでも同じ実行なら受け取る。
	if (runtime.documentGeneration != hit.contentGeneration || runtime.attackExecutionId != hit.attackExecutionId ||
		runtime.deathContinuing || runtime.hitAudioIssued || runtime.definition.hitAudioClipPath.empty()) return std::nullopt;
	runtime.hitAudioIssued = true;
	return SceneAttackAudioRequest{runtime.documentGeneration, hit.attackerEntityId, runtime.attackSetEntityId,
		runtime.attackExecutionId, runtime.definition.hitAudioClipPath};
}

std::vector<SceneAttackEffectRequest>
SceneAttackRunnerSystem::ConsumeEffectRequests() {
	std::vector<SceneAttackEffectRequest> result = std::move(effectRequests_);
	effectRequests_.clear();
	return result;
}

void SceneAttackRunnerSystem::ApplyMotion(
	SceneDocument& document,
	const std::vector<SceneRuntimeObjectBinding>& bindings,
	Player* player,
	const Vector3& playerInputDirection,
	float deltaTime,
	SceneParticleMovementObservation* movement
) {
	if (deltaTime <= 0.0001f) {
		return;
	}
	for (auto& [ownerEntityId, runtime] : runtimes_) {
		if (!runtime.started || runtime.finished) {
			continue;
		}
		const auto binding = std::find_if(
			bindings.begin(), bindings.end(),
			[ownerEntityId](const SceneRuntimeObjectBinding& candidate) {
				return candidate.entity && candidate.entity->id == ownerEntityId;
			}
		);
		if (
			binding == bindings.end() ||
			!binding->entity ||
			!binding->object
		) {
			continue;
		}
		// Playerは表示側bindingと別のBodyをPhysicsへ登録する。同じ実体へ水平移動を渡す。
		auto* motionBody = player && binding->object == player->GetObject()
			? &player->GetPhysicsBody() : binding->body;
		if (!motionBody) continue;
		if (runtime.swordDive) continue; // 再突入の実BodyはPhysics直前の専用入力が所有する。
		if (!runtime.axesCaptured) {
			ResolvePlanarAxes(&*binding, runtime.forward, runtime.right);
			runtime.startForward = runtime.forward;
			runtime.axesCaptured = true;
		}
		// 方向ベクトルは更新し、実Playerの体向きへの反映だけを分離する。
		const bool bodyFacingLocked = player && binding->object == player->GetObject() && player->IsAttackBodyFacingLocked();
		const bool usesPlayerInputFacing =
			runtime.definition.facingMode == "InputDirection" &&
			player &&
			binding->object == player->GetObject() &&
			Math::Length(playerInputDirection) > 0.0001f;
		if (!runtime.preCorrectionForward && usesPlayerInputFacing) {
			runtime.forward = Math::Normalize(playerInputDirection);
			runtime.right = { runtime.forward.z, 0.0f, -runtime.forward.x };
			// ロックしていない実行主体では従来どおり入力方向を反映する。
			if (!bodyFacingLocked) binding->object->SetRotate({
				0.0f,
				std::atan2(runtime.forward.x, runtime.forward.z),
				0.0f
			});
		}
		if (!runtime.preCorrectionForward && runtime.definition.facingMode == "TargetDirection") {
			if (SceneEntity* target = document.FindEntity(runtime.facingTargetEntityId)) {
				Vector3 direction = Math::Subtract(
					SceneTransformResolver::ResolveScene3DTransform(document, *target).translate,
					SceneTransformResolver::ResolveScene3DTransform(document, *binding->entity).translate
				);
				direction.y = 0.0f;
				if (Math::Length(direction) > 0.0001f) {
					runtime.forward = Math::Normalize(direction);
					runtime.right = { runtime.forward.z, 0.0f, -runtime.forward.x };
					if (!bodyFacingLocked) binding->object->SetRotate({
						0.0f,
						std::atan2(runtime.forward.x, runtime.forward.z),
						0.0f
					});
				}
			}
		} else if (!runtime.preCorrectionForward && runtime.definition.facingMode == "RotateByAngle") {
			const float duration = (std::max)(GetDuration(runtime.definition), 0.0001f);
			const float angle = runtime.definition.facingRotateAngle *
				std::clamp(runtime.time / duration, 0.0f, 1.0f);
			runtime.forward = {
				runtime.startForward.x * std::cos(angle) + runtime.startForward.z * std::sin(angle),
				0.0f,
				-runtime.startForward.x * std::sin(angle) + runtime.startForward.z * std::cos(angle)
			};
			runtime.right = { runtime.forward.z, 0.0f, -runtime.forward.x };
			if (!bodyFacingLocked) binding->object->SetRotate({
				0.0f,
				std::atan2(runtime.forward.x, runtime.forward.z),
				0.0f
			});
		}
		const float progress = MotionProgress(runtime);
		const float motionDelta = progress - runtime.appliedMotionProgress;
		runtime.appliedMotionProgress = progress;
		if (std::abs(motionDelta) <= 0.000001f) {
			continue;
		}
		const Vector3 displacement = Math::Add(
			Math::Multiply(runtime.forward, runtime.definition.forwardDistance * motionDelta),
			Math::Multiply(runtime.right, runtime.definition.sideDistance * motionDelta)
		);
		motionBody->velocity.x = displacement.x / deltaTime;
		motionBody->velocity.z = displacement.z / deltaTime;
		if (movement) movement->voluntaryVelocity.erase(motionBody);
	}
}

bool SceneAttackRunnerSystem::IsRunning(uint64_t ownerEntityId) const {
	const auto found = runtimes_.find(ownerEntityId);
	return found != runtimes_.end() && !found->second.finished;
}

bool SceneAttackRunnerSystem::IsRunning(uint64_t ownerEntityId, uint64_t attackSetEntityId,
	const std::string& attackName, uint64_t documentGeneration) const {
	const auto found = runtimes_.find(ownerEntityId);
	if (found == runtimes_.end() || deathContinuation_) return false;
	const auto& runtime = found->second;
	return runtime.started && !runtime.finished && !runtime.deathContinuing &&
		runtime.documentGeneration == documentGeneration && runtime.attackSetEntityId == attackSetEntityId &&
		runtime.definition.name == attackName;
}

std::optional<Vector3> SceneAttackRunnerSystem::ResolvePlayerStartFacing(const SceneDocument& document,
	const SceneEntity& owner, const Object3d& object, const Vector3& moveInput, const SceneStatSystem& stats,
	const std::unordered_set<uint64_t>& spawnBlocked, const std::unordered_set<uint64_t>& deathBlocked) {
	const auto found = runtimes_.find(owner.id);
	if (found == runtimes_.end() || deathContinuation_) return {};
	auto& run = found->second;
	const auto& attack = run.definition;
	const bool inputAtStart = attack.facingMode == "InputDirectionAtStart";
	if (!run.started || run.finished || run.deathContinuing || run.startFacingEvaluated ||
		run.documentGeneration != document.GetContentGeneration() || (!attack.softLockEnabled && !inputAtStart)) return {};
	run.startFacingEvaluated = true;
	const bool canLock = attack.softLockEnabled && attack.softLockDistance > 0.0f &&
		SceneAttackDefinition::IsValidSoftLock(attack.softLockDistance, attack.softLockMaxAngleDegrees);

	const auto& world = object.GetWorldMatrix();
	const Vector3 forward{world.m[2][0], 0.0f, world.m[2][2]};
	const float forwardLength = Math::Length(forward);
	if (!std::isfinite(forwardLength) || forwardLength <= 0.0001f) return {};
	const Vector3 input{moveInput.x, 0.0f, moveInput.z};
	const float inputLength = Math::Length(input);
	const bool hasInput = std::isfinite(inputLength) && inputLength > 0.0001f;
	const Vector3 axis = hasInput ? input : forward;
	const double limit = attack.softLockMaxAngleDegrees * std::numbers::pi / 180.0;
	// 距離はワールド3D、角度と移動軸は水平。同角度だけ距離、IDの順で決める。
	double bestAngle = limit, bestDistance = attack.softLockDistance;
	uint64_t bestId = 0;
	Vector3 best{};
	for (const auto& target : document.GetEntities()) {
		if (!canLock) break;
		const auto* enemy = SceneEntityQuery::FindEnabledComponent(target, "EnemyBehavior");
		if (!enemy || spawnBlocked.contains(target.id) || deathBlocked.contains(target.id) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, target) ||
			stats.IsAtMin(target.id, enemy->enemyHealthStatId) ||
			!SceneCombatSystem::IsGuardOpponent(document, owner, target)) continue;
		const auto position = SceneTransformResolver::ResolveScene3DTransform(document, target).translate;
		const double x = double(position.x) - world.m[3][0], z = double(position.z) - world.m[3][2];
		const double horizontal = std::hypot(x, z);
		const double distance = std::hypot(horizontal, double(position.y) - world.m[3][1]);
		if (!std::isfinite(distance) || horizontal <= 0.0001 || distance > attack.softLockDistance) continue;
		const double angle = std::atan2(std::abs(x * axis.z - z * axis.x), x * axis.x + z * axis.z);
		if (angle > bestAngle || (bestId && angle == bestAngle &&
			(distance > bestDistance || (distance == bestDistance && target.id >= bestId)))) continue;
		bestAngle = angle;
		bestDistance = distance;
		bestId = target.id;
		best = {static_cast<float>(x / horizontal), 0.0f, static_cast<float>(z / horizontal)};
	}
	if (!bestId && (!inputAtStart || !hasInput)) return {};
	if (!bestId) best = Math::Multiply(input, 1.0f / inputLength);

	run.combatFocusTarget = bestId;
	run.preCorrectionForward = Math::Multiply(forward, 1.0f / forwardLength);
	run.forward = run.startForward = best;
	run.right = {best.z, 0.0f, -best.x};
	run.axesCaptured = true;
	return best;
}

uint64_t SceneAttackRunnerSystem::GetCombatFocusTarget(uint64_t owner, uint64_t generation) const {
	const auto it = runtimes_.find(owner);
	if (it == runtimes_.end() || deathContinuation_) return 0;
	const auto& run = it->second;
	return run.started && !run.finished && !run.deathContinuing && run.documentGeneration == generation
		? run.combatFocusTarget : 0;
}

void SceneAttackRunnerSystem::InvalidateCombatFocusTarget(uint64_t owner) {
	if (auto found = runtimes_.find(owner); found != runtimes_.end()) found->second.combatFocusTarget = 0;
}

std::optional<Vector3> SceneAttackRunnerSystem::GetComboForward(uint64_t owner, uint64_t generation) const {
	const auto found = runtimes_.find(owner);
	if (found == runtimes_.end() || deathContinuation_ || found->second.documentGeneration != generation) return {};
	return found->second.preCorrectionForward;
}

bool SceneAttackRunnerSystem::IsSpearAction(uint64_t owner, uint64_t generation) const {
	const auto it = runtimes_.find(owner);
	return !deathContinuation_ && it != runtimes_.end() && it->second.spear.enabled &&
		it->second.started && !it->second.deathContinuing && it->second.documentGeneration == generation;
}

bool SceneAttackRunnerSystem::CanContinueSpear(uint64_t owner, uint64_t weapon, uint64_t generation,
	const std::string& next) const {
	if (!IsSpearAction(owner, generation)) return false;
	const auto& run = runtimes_.at(owner);
	return run.attackSetEntityId == weapon && run.finished && !run.finishWithoutLoop && run.centerValid &&
		((run.definition.name == "Attack1" && next == "Attack2") ||
		 (run.definition.name == "Attack2" && next == "Attack3"));
}

bool SceneAttackRunnerSystem::CanCarrySwordBackflipAnchor(uint64_t owner, uint64_t weapon, uint64_t generation,
	const std::string& next) const {
	const auto found = runtimes_.find(owner);
	if (deathContinuation_ || found == runtimes_.end()) return false;
	const auto& run = found->second;
	return weapon && run.attackSetEntityId == weapon && run.documentGeneration == generation &&
		run.swordBackflip.enabled && run.finished && !run.finishWithoutLoop && !run.deathContinuing &&
		run.definition.name == run.swordBackflip.anchorAttackName && next == run.swordBackflip.launchAttackName;
}

void SceneAttackRunnerSystem::ObserveSwordBackflipAnchor(const SceneDocument& document, const ScenePhysicsSystem& physics,
	const PhysicsBody& body, uint64_t owner, uint64_t weapon, bool continuous) {
	const auto found = runtimes_.find(owner);
	if (found == runtimes_.end()) return;
	auto& run = found->second;
	if (run.swordAnchorObserved ||
		!CanCarrySwordBackflipAnchor(owner, weapon, document.GetContentGeneration(), run.swordBackflip.launchAttackName)) return;
	run.swordAnchorObserved = true;
	SceneStaticRaycastHit support;
	if (!continuous || !run.axesCaptured || !physics.TryGetPlayerStaticSupport(body, support)) return;
	run.swordAnchor = Runtime::SwordBackflipAnchor{support.position, run.forward, support.entityId};
}

std::optional<float> SceneAttackRunnerSystem::SwordLaunchFraction(uint64_t owner, uint64_t generation, float delta) const {
	const auto found = runtimes_.find(owner);
	if (found == runtimes_.end() || !std::isfinite(delta) || delta <= 0.0f) return std::nullopt;
	const auto& run = found->second;
	if (!run.swordAnchor || run.documentGeneration != generation || run.swordLaunchAttempted || run.deathContinuing ||
		run.definition.name != run.swordBackflip.launchAttackName || run.time < run.swordBackflip.launchTime) return std::nullopt;
	return std::clamp((run.swordBackflip.launchTime - run.previousTime) / delta, 0.0f, 1.0f);
}

bool SceneAttackRunnerSystem::IsSwordAirAction(uint64_t owner, uint64_t generation) const {
	const auto found = runtimes_.find(owner);
	if (found == runtimes_.end()) return false;
	const auto& run = found->second;
	return run.documentGeneration == generation && !run.finished && !run.deathContinuing && run.swordAnchor &&
		((run.swordDive && !run.swordImpact) ||
			(run.definition.name == run.swordBackflip.launchAttackName && !run.swordAirEnded));
}

bool SceneAttackRunnerSystem::LaunchSwordBackflip(const SceneDocument& document, const ScenePhysicsSystem& physics,
	PhysicsBody& body, uint64_t owner) {
	auto& run = runtimes_.at(owner);
	run.swordLaunchAttempted = true;
	SceneStaticRaycastHit support;
	if (run.documentGeneration != document.GetContentGeneration() ||
		!physics.TryGetPlayerStaticSupport(body, support)) {
		run.swordAirEnded = true;
		return false;
	}
	body.velocity.y = run.swordBackflip.launchUpwardSpeed;
	body.isGrounded = false;
	return true;
}

std::string SceneAttackRunnerSystem::QueueSwordDive(uint64_t owner, uint64_t generation) {
	const auto it = runtimes_.find(owner);
	if (it == runtimes_.end()) return {};
	auto& run = it->second;
	if (!run.swordAnchor || run.documentGeneration != generation || !run.swordAirborne || run.swordAirEnded ||
		run.swordDiveQueued || run.deathContinuing || run.definition.name != run.swordBackflip.launchAttackName ||
		run.time < run.swordBackflip.inputStartTime || run.previousTime > run.swordBackflip.inputEndTime) return {};
	run.swordDiveQueued = true;
	return run.swordBackflip.diveStateName;
}

bool SceneAttackRunnerSystem::CanCarrySwordDive(uint64_t owner, uint64_t weapon, uint64_t generation, const std::string& next) const {
	const auto it = runtimes_.find(owner);
	if (it == runtimes_.end()) return false;
	const auto& run = it->second;
	return run.swordAnchor && run.swordDiveQueued && run.swordAirborne && !run.swordAirEnded &&
		!run.deathContinuing && run.documentGeneration == generation && run.attackSetEntityId == weapon &&
		next == run.swordBackflip.diveAttackName;
}

void SceneAttackRunnerSystem::PrepareSwordDive(const SceneDocument& document, const ScenePhysicsSystem& physics,
	PhysicsBody& body, uint64_t owner, float delta) {
	const auto it = runtimes_.find(owner);
	if (it == runtimes_.end() || !std::isfinite(delta) || delta <= 0.0f) return;
	auto& run = it->second;
	if (!run.swordDive || run.documentGeneration != document.GetContentGeneration() || run.swordImpact || run.finished) return;
	body.velocity.x = body.velocity.z = 0.0f;
	ColliderSweepShape shape;
	SceneStaticRaycastHit floor;
	const auto& anchor = *run.swordAnchor;
	const Vector3 probe = Math::Add(anchor.groundPosition, {0.0f, 0.05f, 0.0f});
	body.SynchronizeTransform();
	if (!body.collider || !CaptureColliderSweepShape(*body.collider, shape) ||
		!physics.RaycastStatic(probe, {0, -1, 0}, 0.1f, floor) || floor.entityId != anchor.floorId || floor.normal.y <= 0.0f) {
		run.finished = true;
		return;
	}
	const Vector3 difference{anchor.groundPosition.x - shape.center.x, 0.0f, anchor.groundPosition.z - shape.center.z};
	const float distance = Math::Length(difference);
	if (!std::isfinite(distance)) { run.finished = true; return; }
	const float speed = run.swordBackflip.diveSpeed;
	std::optional<float> entryVertical;
	if (run.swordDiveRemaining <= 0.0f) {
		run.swordDiveRemaining = distance / speed + run.recoveryTiming.Duration();
		if (!std::isfinite(run.swordDiveRemaining)) { run.finished = true; return; }
		const float physicsStep = PhysicsWorld::EffectiveStepDelta(delta);
		const float travelTime = (std::max)(distance / speed + physicsStep, physicsStep);
		if (travelTime <= 0.0f) { run.finished = true; return; }
		run.swordDivePoseSeconds = travelTime;
		const float halfHeight = shape.type == Collider::Type::Sphere ? shape.radius :
			std::abs(shape.axis[0].y) * shape.halfSize.x + std::abs(shape.axis[1].y) * shape.halfSize.y +
			std::abs(shape.axis[2].y) * shape.halfSize.z;
		// 帰還前に床へ落ち切らないよう、水平到達時刻と実重力から最初の鉛直速度を一度決める。
		const float gravity = body.useGravity ? physics.GetGravity().y * body.gravityScale : 0.0f;
		const float vertical = (floor.position.y - (shape.center.y - halfHeight)) / travelTime - 0.5f * gravity * travelTime;
		if (std::isfinite(vertical)) entryVertical = std::clamp(vertical, -speed, speed);
	}
	run.swordDiveRemaining -= delta;
	if (run.swordDiveRemaining <= 0.0f) { run.finished = true; return; }
	if (distance <= 0.0001f) {
		if (entryVertical) body.velocity.y = *entryVertical;
		return;
	}
	const float seconds = PhysicsWorld::EffectiveStepDelta(delta);
	if (seconds <= 0.0f) return;
	const auto move = Math::Multiply(difference, (std::min)(1.0f, speed * seconds / distance));
	float fraction = 1.0f;
	if (physics.SweepStaticShape(shape, move, fraction) && fraction < 1.0f) {
		run.finished = true;
		return;
	}
	if (entryVertical) body.velocity.y = *entryVertical;
	body.velocity.x = move.x / seconds;
	body.velocity.z = move.z / seconds;
}

uint64_t SceneAttackRunnerSystem::SampleSwordDiveWeapon(SceneDocument& document, uint64_t owner) const {
	const auto it = runtimes_.find(owner);
	if (it == runtimes_.end()) return 0;
	const auto& run = it->second;
	if (!run.swordDive || run.finished || run.documentGeneration != document.GetContentGeneration()) return 0;
	const auto* weapon = document.FindEntity(run.animationTargetEntityId);
	const auto* animator = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "PrefabAnimator") : nullptr;
	if (!animator) return 0;
	const auto clip = std::find_if(animator->prefabAnimationClips.begin(), animator->prefabAnimationClips.end(),
		[&](const auto& value) { return value.name == run.definition.animation; });
	if (clip == animator->prefabAnimationClips.end()) return 0;
	const std::unordered_set<uint64_t> targets{weapon->id};
	ScenePrefabAnimationEvaluator::ApplyDeathContinuationClip(document, weapon->id, *clip, run.time, targets);
	return weapon->id;
}

bool SceneAttackRunnerSystem::FinishSwordAirPhysics(SceneDocument& document, const ScenePhysicsSystem& physics,
	PhysicsBody& body, uint64_t owner, bool continuous) {
	const auto it = runtimes_.find(owner);
	if (it == runtimes_.end()) return false;
	auto& run = it->second;
	if (!run.swordAnchor || run.documentGeneration != document.GetContentGeneration() || run.finished) return false;
	if (!run.swordDive) {
		if (!run.swordLaunchAttempted || run.swordAirEnded) return false;
		if (!continuous || body.isGrounded) {
			run.swordAirEnded = true;
			run.swordDiveQueued = false;
			body.velocity.x = body.velocity.z = 0.0f;
			if (continuous && body.isGrounded && run.time < run.swordBackflip.inputEndTime)
				run.swordEarlyLandingTime = run.time;
		} else run.swordAirborne = true;
		return false;
	}
	if (run.swordImpact || (continuous && !body.isGrounded)) return false;
	SceneStaticRaycastHit support;
	const auto& target = run.swordAnchor->groundPosition;
	if (!continuous || !physics.TryGetPlayerStaticSupport(body, support) || support.entityId != run.swordAnchor->floorId ||
		std::abs(support.position.y - target.y) > 0.05f ||
		std::hypot(support.position.x - target.x, support.position.z - target.z) > 0.5f) {
		run.finished = true;
		return false;
	}
	run.swordImpact = true;
	run.time = run.definition.hitWindows[run.swordBackflip.impactWindowIndex].startTime;
	UpdateHitWindows(document, run);
	if (run.definition.cameraShake && !run.shakeIssued &&
		run.definition.cameraShake->IsValid(GetDuration(run.definition)) &&
		std::abs(run.definition.cameraShake->time - run.time) <= 0.0001f) {
		const auto& shake = *run.definition.cameraShake;
		run.shakeIssued = true;
		attackShakeRequests_.push_back({run.documentGeneration, owner, run.attackSetEntityId, run.attackExecutionId,
			shake.strength, shake.duration});
	}
	for (const auto& effect : run.definition.effectEvents) {
		if (std::abs(effect.time - run.time) > 0.0001f) continue;
		effectRequests_.push_back({owner, run.attackSetEntityId, effect.particleEffectPath, effect.localOffset,
			effect.groundPrefabPath, effect.groundProbeDistance, effect.groundPrefabLifetime, effect.groundEffectType,
			effect.groundCrackRadius, effect.groundCrackPrimaryBranchCount, effect.groundCrackSegmentsPerBranch,
			effect.groundCrackBranchProbability, effect.groundCrackWidth, effect.groundCrackLifetime,
			effect.groundCrackSurfaceOffset, Math::Add(support.position, effect.localOffset)});
	}
	return true;
}

std::vector<SceneAttackRunnerSystem::AttackShakeRequest> SceneAttackRunnerSystem::ConsumeAttackShakes() {
	return std::exchange(attackShakeRequests_, {});
}

std::optional<Vector3> SceneAttackRunnerSystem::GetSpearVortexCenter(const SceneAttackTimeInterval& interval) const {
	if (!MatchesAttackPose(interval)) return std::nullopt;
	const auto& run = runtimes_.at(interval.ownerId);
	return run.spear.enabled && run.definition.name == "Attack2" && run.centerValid
		? std::optional<Vector3>{run.center} : std::nullopt;
}

namespace {
Vector3 SpearPosition(const Matrix4x4& basis, const Vector3& local) {
	const auto world = Multiply(MakeTranslateMatrix(local), basis);
	return {world.m[3][0], world.m[3][1], world.m[3][2]};
}

bool SpearOccluded(const ScenePhysicsSystem& physics, Vector3 origin, Vector3 target, uint64_t targetSolid = 0) {
	const Vector3 path = Math::Subtract(target, origin);
	const float distance = Math::Length(path);
	SceneStaticRaycastHit wall;
	return distance > 0.002f && physics.RaycastStatic(origin, path, distance - 0.001f, wall,
		[targetSolid](uint64_t id) { return targetSolid && id == targetSolid; });
}

// 判定子は通常のOverlapへ出さず、この実行のWindowと形状キーで一時形状を作る。
bool SpearShape(const SceneComponent& collider, const SceneAttackHitWindow& window, float time,
	const Matrix4x4& world, ColliderSweepShape& shape) {
	SceneAttackHitGeometryEvaluator::Sample key{};
	key.shape = collider.colliderShape;
	key.offset = collider.colliderOffset;
	key.halfSize = collider.colliderSizeMultiplier;
	key.radius = collider.colliderSphereRadius;
	key.rotation = collider.hitGeometryBoxRotation;
	if (!window.geometryTrack.keys.empty()) {
		SceneAttackHitGeometryEvaluator::Issue issue;
		if (!SceneAttackHitGeometryEvaluator::SampleTrack(window.geometryTrack, time, key, issue)) return false;
	}
	OBBCollider box;
	SphereCollider sphere;
	box.SetHalfSize(key.halfSize);
	box.SetLocalAxisRotation(key.rotation);
	sphere.SetRadius(key.radius);
	auto& value = key.shape == "Sphere" ? static_cast<Collider&>(sphere) : static_cast<Collider&>(box);
	value.SetWorldMatrix(&world);
	value.SetOffset(key.offset);
	value.SetCollisionAttribute(collider.colliderLayer);
	value.SetCollisionMask(collider.colliderMask);
	return CaptureColliderSweepShape(value, shape);
}

void CollectSpearContacts(const SceneDocument& document, const ScenePhysicsSystem& physics,
	const std::vector<SceneRuntimeObjectBinding>& bindings, const std::unordered_set<uint64_t>& blocked,
	uint64_t owner, uint64_t box, SceneComponent payload, const ColliderSweepShape& shape, Vector3 path,
	float begin, float end, bool wallAtEnd, float range, std::vector<SceneSampledAttackContact>& out,
	const SceneAttackHitGeometryEvaluator::SpearSphere* ellipsoid = nullptr) {
	auto expanded = shape;
	if (!ellipsoid) {
		expanded.radius *= range;
		expanded.halfSize = Math::Multiply(expanded.halfSize, range);
	}
	for (const auto& b : bindings) {
		if (!b.entity || !b.collider || !b.collider->IsActive() || blocked.contains(b.entityId) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, *b.entity)) continue;
		const bool fracture = !b.collider->IsTrigger() && SceneCombatSystem::IsFractureTarget(*b.entity);
		if (!fracture && !SceneEntityQuery::FindEnabledComponent(*b.entity, "HurtBox")) continue;
		ColliderSweepShape target;
		ColliderSweepHit hit;
		if (!CaptureColliderSweepShape(*b.collider, target)) continue;
		auto attack = expanded;
		if (fracture) SceneCombatSystem::SetFractureContactLayers(attack, target);
		if (ellipsoid) {
			if (!(attack.mask & target.attribute) || !(target.mask & attack.attribute) ||
				!SceneAttackHitGeometryEvaluator::IntersectSpearSphere(*ellipsoid, target, hit)) continue;
		} else if (SweepColliderTranslation(attack, path, target, {}, hit) != ColliderSweepResult::Hit) continue;
		if (!fracture && wallAtEnd && hit.fraction >= 1.0f - 0.0001f) continue;
		const auto targetSolid = fracture ? b.entityId : 0;
		if (SpearOccluded(physics, shape.center, hit.position, targetSolid) ||
			SpearOccluded(physics, hit.position, target.center, targetSolid)) continue;
		out.push_back({owner, box, b.entityId, begin + (end - begin) * hit.fraction,
			hit.position, hit.normal, payload, true});
	}
}

#if defined(_DEBUG) || defined(DEVELOPMENT)
void DrawSpearSphere(const SceneAttackHitGeometryEvaluator::SpearSphere& area) {
	const std::array<float, 3> half{area.halfAxes.x, area.halfAxes.y, area.halfAxes.z};
	auto* debug = DebugRenderer::GetInstance();
	constexpr int segments = 24;
	for (size_t i = 0; i < area.axis.size(); ++i) {
		const size_t j = (i + 1) % area.axis.size();
		auto previous = Math::Add(area.center, Math::Multiply(area.axis[i], half[i]));
		for (int step = 1; step <= segments; ++step) {
			const float angle = 2.0f * std::numbers::pi_v<float> * float(step) / segments;
			const auto next = Math::Add(area.center, Math::Add(
				Math::Multiply(area.axis[i], std::cos(angle) * half[i]),
				Math::Multiply(area.axis[j], std::sin(angle) * half[j])));
			debug->AddLine(previous, next, {1.0f, 0.65f, 0.2f, 1.0f});
			previous = next;
		}
	}
}
#endif

void CollectSpearAreaContacts(const SceneDocument& document, const ScenePhysicsSystem& physics,
	const std::vector<SceneRuntimeObjectBinding>& bindings, const std::unordered_set<uint64_t>& blocked,
	uint64_t owner, uint64_t box, const SceneComponent& payload, const ColliderSweepShape& shape,
	const Vector3& launchDirection, const Vector3& axisScale, float shapeTime, float fraction, float range,
	std::vector<SceneSampledAttackContact>& out) {
	const bool unitAxes = axisScale.x == 1.0f && axisScale.y == 1.0f && axisScale.z == 1.0f;
#if defined(_DEBUG) || defined(DEVELOPMENT)
	const bool draw = document.GetDebugSettings().showColliders;
#else
	constexpr bool draw = false;
#endif
	SceneAttackHitGeometryEvaluator::SpearSphere area{};
	const bool resolved = (!unitAxes || draw) && shape.type == Collider::Type::Sphere &&
		SceneAttackHitGeometryEvaluator::ResolveSpearSphere(shape.center, launchDirection, shape.radius, axisScale, range, shapeTime, area);
	if (!unitAxes && !resolved) return;
#if defined(_DEBUG) || defined(DEVELOPMENT)
	if (draw && resolved) DrawSpearSphere(area);
#endif
	// 旧値は従来の球接触と同じ接触点を使い、非等倍のときだけ楕円体を照会する。
	CollectSpearContacts(document, physics, bindings, blocked, owner, box, payload, shape, {},
		fraction, fraction, false, range, out, unitAxes ? nullptr : &area);
}
}

void SceneAttackRunnerSystem::UpdateSpearWorld(SceneDocument& document, const ScenePhysicsSystem& physics,
	const std::vector<SceneRuntimeObjectBinding>& bindings, const std::unordered_set<uint64_t>& blocked,
	float delta, std::vector<SceneSampledAttackContact>& contacts, std::unordered_map<uint64_t, Vector3>& pulls) {
	if (!(delta > 0) || deathContinuation_) return;
	const auto firstContact = contacts.size();
	for (auto& [ownerId, run] : runtimes_) {
		if (!IsSpearAction(ownerId, document.GetContentGeneration()) || blocked.contains(ownerId) ||
			run.time <= run.previousTime) continue;
		auto* weapon = document.FindEntity(run.attackSetEntityId);
		const auto* owner = document.FindEntity(ownerId);
		if (!weapon || !owner || !weapon->parentId || !document.IsDescendantOf(weapon->id, ownerId)) continue;
		const auto* parent = document.FindEntity(weapon->parentId);
		if (!parent) continue;
		const auto basis = SceneTransformResolver::ResolveSceneWorldMatrix(document, *parent);
		if (std::abs(Determinant(basis)) < 0.000001f) continue;
		const auto& w = run.definition.hitWindows.front();
		const auto* box = document.FindEntity(w.hitBoxEntityId);
		const auto* col = box ? SceneEntityQuery::FindEnabledComponent(*box, "OBBCollider") : nullptr;
		const auto* hit = box ? SceneEntityQuery::FindEnabledComponent(*box, "HitBox") : nullptr;
		if (!col || !hit) continue;
		const auto& cfg = run.spear;
		const auto pose = weapon->transform;
		auto world = Multiply(MakeAffineMatrix(pose.scale, pose.rotate, pose.translate), run.releaseBasis);
		Vector3 position = run.center;
		const bool launch = run.definition.name == "Attack1";
		const bool vortex = run.definition.name == "Attack2";
		const auto& def = run.definition;
		const auto frameFraction = [&](float time) { return std::clamp((time - run.previousTime) / delta, 0.0f, 1.0f); };
		auto payload = *hit;
		payload.hitBoxOwnerEntityId = ownerId;
		payload.hitBoxAttackExecutionId = payload.hitBoxAttackWindowSerial = run.attackExecutionId;
		payload.hitBoxReactionPriority = 0;
		if (launch) {
			if (run.time < cfg.throwReleaseSeconds) continue;
			if (!run.released) {
				const auto* animator = SceneEntityQuery::FindEnabledComponent(*weapon, "PrefabAnimator");
				if (!animator) continue;
				const auto clip = std::find_if(animator->prefabAnimationClips.begin(), animator->prefabAnimationClips.end(),
					[&](const auto& c) { return c.name == def.animation; });
				if (clip == animator->prefabAnimationClips.end()) continue;
				// 一更新で発射時刻をまたいでも、発射元と方向は指定時刻のキーから採取する。
				const std::unordered_set<uint64_t> target{weapon->id};
				ScenePrefabAnimationEvaluator::ApplyDeathContinuationClip(document, weapon->id, *clip, cfg.throwReleaseSeconds, target);
				run.releaseLocal = weapon->transform.translate;
				ScenePrefabAnimationEvaluator::ApplyDeathContinuationClip(document, weapon->id, *clip, clip->duration, target);
				run.terminalLocal = weapon->transform.translate;
				weapon->transform = pose;
				run.releaseBasis = basis;
				run.center = run.launchOrigin = SpearPosition(basis, run.releaseLocal);
				const auto end = SpearPosition(basis, run.terminalLocal);
				const auto direction = Math::Subtract(end, run.launchOrigin);
				if (Math::Length(direction) < 0.001f) continue;
				run.launchDirection = Math::Normalize(direction);
				run.released = true;
			}
			world = Multiply(MakeAffineMatrix(pose.scale, pose.rotate, pose.translate), run.releaseBasis);
			const auto previous = run.center;
			const auto distanceAt = [&](float t) { return std::clamp((t - cfg.throwReleaseSeconds) * cfg.throwSpeed, 0.0f, cfg.throwDistance); };
			const float oldDistance = run.travelled;
			float step = run.halted ? 0 : (std::max)(0.0f, distanceAt(run.time) - oldDistance);
			world.m[3][0] = previous.x; world.m[3][1] = previous.y; world.m[3][2] = previous.z;
			ColliderSweepShape tip;
			if (!SpearShape(*col, w, std::clamp(run.time, w.startTime, w.endTime), world, tip)) continue;
			float barrier = 1;
			// 穂先だけが壁の反対側から評価される手元閉塞も検出する。槍モデルの柄尻はlocal Z=+0.864。
			auto solid = tip;
			if (solid.type == Collider::Type::OBB) {
				const auto rear = SpearPosition(world, {0, 0, 0.864f});
				const float back = Math::Dot(Math::Subtract(rear, solid.center), solid.axis[2]);
				const float extension = (std::max)(0.0f, back-solid.halfSize.z)*0.5f;
				solid.center = Math::Add(solid.center, Math::Multiply(solid.axis[2], extension));
				solid.halfSize.z += extension;
			}
			if (step > 0 && physics.SweepStaticShape(solid, Math::Multiply(run.launchDirection, step), barrier)) {
				step *= std::clamp(barrier, 0.0f, 1.0f);
				run.halted = true;
			}
			run.travelled += step;
			position = run.center = Math::Add(previous, Math::Multiply(run.launchDirection, step));
			run.centerValid = run.travelled > 0.001f;
			const float t0 = (std::max)({run.previousTime, w.startTime, cfg.throwReleaseSeconds});
			const float t1 = (std::min)(run.time, w.endTime);
			if (t1 > t0 && step > 0) {
				const float start = distanceAt(t0) - oldDistance;
				const float finish = (std::min)(distanceAt(t1) - oldDistance, step);
				if (finish > start) {
					tip.center = Math::Add(tip.center, Math::Multiply(run.launchDirection, start));
					CollectSpearContacts(document, physics, bindings, blocked, ownerId, box->id, payload,
						tip, Math::Multiply(run.launchDirection, finish-start), frameFraction(t0),
						frameFraction(cfg.throwReleaseSeconds + (oldDistance+finish)/cfg.throwSpeed),
						run.halted && finish == step, run.spearRange, contacts);
				}
			}
		} else if (vortex) {
			const float active = (std::max)(0.0f, (std::min)(run.time, 0.56f) - (std::max)(run.previousTime, 0.08f));
			if (active > 0) for (const auto& b : bindings) {
				if (!b.body || b.body->type != PhysicsBodyType::Dynamic || !b.entity || blocked.contains(b.entityId) ||
					!SceneEntityQuery::FindEnabledComponent(*b.entity, "EnemyBehavior") ||
					!SceneEntityQuery::IsEntityActiveInHierarchy(document, *b.entity) ||
					!SceneCombatSystem::IsGuardOpponent(document, *owner, *b.entity)) continue;
				const auto p = SceneTransformResolver::ResolveScene3DTransform(document, *b.entity).translate;
				auto dir = Math::Subtract(position, p);
				if (std::abs(dir.y) > cfg.suctionMaxHeightDifference) continue;
				dir.y = 0;
				const float length = Math::Length(dir);
				if (length < 0.001f || length > cfg.suctionRadius || SpearOccluded(physics, position, p)) continue;
				const float speed = cfg.suctionSpeed * std::clamp(1.0f / (std::max)(b.body->mass, 0.001f), 0.35f, 1.0f);
				pulls[b.entityId] = Math::Multiply(dir, (std::min)(length, speed*active) / (length*delta));
			}
		} else {
			// 05クリップの上昇頂点・落下開始・引抜き区間。局所の地面Y=0を実際の床へ置換する。
			const float descent = 0.34f, withdraw = 0.52f;
			const float tipLength = 2.78f;
			if (run.previousTime == 0) {
				run.apex = cfg.riseHeight;
				ColliderSweepShape clearance;
				clearance.type = Collider::Type::Sphere;
				clearance.attribute = col->colliderLayer; clearance.mask = col->colliderMask;
				clearance.center = position; clearance.radius = 0.3f;
				float fraction = 1;
				if (physics.SweepStaticShape(clearance, {0,cfg.riseHeight+tipLength,0}, fraction))
					run.apex = (std::max)(0.0f, (cfg.riseHeight+tipLength)*fraction-tipLength);
				SceneStaticRaycastHit floor;
				const auto above = Math::Add(position, Vector3{0, (std::min)(run.apex, cfg.riseSpeed*descent), 0});
				run.floorValid = run.apex > 0.001f && physics.RaycastStatic(above, {0,-1,0}, cfg.floorProbeDistance, floor) &&
					floor.normal.y >= 0.5f && above.y > floor.position.y + tipLength;
				if (run.floorValid) run.floorPoint = floor.position;
			}
			const float height = (std::min)(run.apex, cfg.riseSpeed * (std::min)(run.time, descent));
			position.y += height;
			const float impact = run.floorValid ? descent + (position.y-run.floorPoint.y-tipLength)/cfg.fallSpeed : def.windup;
			bool impactNow = false;
			if (run.time >= descent) {
				position.y -= cfg.fallSpeed*((std::min)(run.time,(std::max)(descent,impact))-descent);
				impactNow = run.floorValid && !run.landed && run.time >= impact && impact < def.windup+def.activeTime+def.recovery;
				if (impactNow) {
					run.landed = true;
					for (const auto& e : def.effectEvents) if (!e.particleEffectPath.empty()) {
						SceneAttackEffectRequest fx{};
						fx.ownerEntityId = ownerId; fx.spawnEntityId = box->id; fx.particleEffectPath = e.particleEffectPath;
						fx.worldPosition = Math::Add(run.floorPoint,e.localOffset);
						effectRequests_.push_back(std::move(fx));
					}
				}
			}
			if (impactNow) {
				ColliderSweepShape sphere;
				if (SpearShape(*col,w,w.startTime,MakeTranslateMatrix(run.floorPoint),sphere)) {
					// 床面の自己遮蔽を避け、表示とダメージのXZを一致させる。
					sphere.center.y += 0.015f;
					CollectSpearAreaContacts(document, physics, bindings, blocked, ownerId, box->id, payload, sphere,
						run.launchDirection, def.sphereAxisScale, w.startTime, frameFraction(impact), run.spearRange, contacts);
				}
			}
			if (run.time > withdraw) {
				const float blend = std::clamp((run.time-withdraw)/(0.90f-withdraw),0.0f,1.0f);
				auto home = SpearPosition(basis,pose.translate);
				const auto rest = SpearPosition(basis,{run.terminalLocal.x,tipLength,run.terminalLocal.z});
				position = Math::Add(home,Math::Multiply(Math::Subtract(position,rest),1.0f-blend));
			}
		}
		if (vortex && run.time >= w.startTime && run.previousTime < w.endTime) {
			ColliderSweepShape area;
			const float shapeTime = std::clamp(run.time, w.startTime, w.endTime);
			if (SpearShape(*col, w, shapeTime, MakeTranslateMatrix(position), area))
				CollectSpearAreaContacts(document, physics, bindings, blocked, ownerId, box->id, payload, area,
					run.launchDirection, def.sphereAxisScale, shapeTime, frameFraction(w.startTime), run.spearRange, contacts);
		}
		world.m[3][0] = position.x; world.m[3][1] = position.y; world.m[3][2] = position.z;
		const auto local = Multiply(world, Inverse(basis));
		QuaternionTransform corrected;
		if (DecomposeAffineMatrix(local,corrected.scale,corrected.rotate,corrected.translate)) weapon->transform = corrected;
	}
	std::stable_sort(contacts.begin()+firstContact,contacts.end(),[](const auto& a,const auto& b){
		return a.fraction == b.fraction ? a.hurtBoxId < b.hurtBoxId : a.fraction < b.fraction;
	});
}

bool SceneAttackRunnerSystem::IsInGuardRecovery(uint64_t ownerEntityId) const {
	const auto it = runtimes_.find(ownerEntityId);
	if (it == runtimes_.end() || !it->second.started || it->second.deathContinuing) return false;
	const auto& run = it->second;
	float end = run.definition.windup + run.definition.activeTime;
	for (const auto& window : run.definition.hitWindows) end = (std::max)(end, window.endTime);
	return run.time >= run.recoveryTiming.MapTime(end);
}

bool SceneAttackRunnerSystem::IsFinished(uint64_t ownerEntityId) const {
	const auto found = runtimes_.find(ownerEntityId);
	return found != runtimes_.end() && found->second.finished;
}

void SceneAttackRunnerSystem::FinishWithoutLoop(uint64_t ownerEntityId) {
	const auto found = runtimes_.find(ownerEntityId);
	if (found == runtimes_.end()) return;
	auto& runtime = found->second;
	runtime.finishWithoutLoop = true;
	// CombatはAdvanceの後。巻き戻した直後なら新しい周回の姿勢・効果はまだ始まっていない。
	if (runtime.loopCount > 0 && runtime.time == 0.0f && !runtime.animationStarted) runtime.finished = true;
}

uint64_t SceneAttackRunnerSystem::GetExecutionId(uint64_t ownerEntityId) const {
	const auto found = runtimes_.find(ownerEntityId);
	return found == runtimes_.end() ? 0 : found->second.attackExecutionId;
}

bool SceneAttackRunnerSystem::MatchesAttackPose(const SceneAttackTimeInterval& interval) const {
	const auto it = runtimes_.find(interval.ownerId);
	if (it == runtimes_.end()) return false;
	const auto& run = it->second;
	return !run.deathContinuing && run.documentGeneration == interval.documentGeneration &&
		run.attackExecutionId == interval.executionId && run.attackSetEntityId == interval.attackSetEntityId &&
		run.loopCount == interval.loopCount && run.time == interval.currentTime;
}

const std::string* SceneAttackRunnerSystem::GetBodyAnimation(uint64_t owner, uint64_t generation, float& time) const {
	const auto it = runtimes_.find(owner);
	if (it == runtimes_.end()) return nullptr;
	const auto& attack = it->second;
	// 遷移直前の終端姿勢も1回評価し、SpinStartからLoopへの間に待機姿勢を挟まない。
	if (!attack.started || attack.documentGeneration != generation || attack.definition.bodyAnimation.empty() ||
		(deathContinuation_ && !attack.deathContinuing) ||
		(attack.finished && (attack.deathContinuing || attack.previousTime >= attack.time))) return nullptr;
	time = attack.time;
	if (attack.swordEarlyLandingTime) {
		// 早く接地した時は通常の時計を変えず、骨の再生だけを短く着地姿勢へ進める。
		const float landingProgress = Math::SmoothStep(std::clamp((time - *attack.swordEarlyLandingTime) / 0.05f, 0.0f, 1.0f));
		time = std::lerp(time, GetDuration(attack.definition), landingProgress);
	}
	return &attack.definition.bodyAnimation;
}

float SceneAttackRunnerSystem::GetTime(uint64_t ownerEntityId) const {
	const auto found = runtimes_.find(ownerEntityId);
	return found == runtimes_.end() ? 0.0f : found->second.time;
}

float SceneAttackRunnerSystem::GetWeaponBreakDeadline(
	const SceneDocument& document, uint64_t owner, uint64_t weapon, uint64_t execution) const {
	const auto found = runtimes_.find(owner);
	if (found == runtimes_.end()) return 0.0f;
	const auto& run = found->second;
	if (run.documentGeneration != document.GetContentGeneration() ||
		run.attackExecutionId != execution || run.attackSetEntityId != weapon) return 0.0f;
	const auto& definition = run.definition;
	const float duration = GetDuration(definition);
	if (definition.weaponBreakMode == SceneWeaponBreakMode::Timeline) {
		return SceneAttackDefinition::IsValidWeaponBreakTime(definition.weaponBreakTime, duration)
			? run.recoveryTiming.MapTime(definition.weaponBreakTime) : 0.0f;
	}
	if (definition.weaponBreakMode != SceneWeaponBreakMode::AfterLastHitWindow) return 0.0f;
	// 槍着地は実床への接触更新に一回だけ評価される。その命中を受理した時点で最終判定済み。
	if (run.spear.enabled && definition.name == "Attack3") return 0.0f;
	float lastEnd = 0.0f;
	for (size_t i = 0; i < definition.hitWindows.size(); ++i) {
		if (run.swordDive && i != run.swordBackflip.impactWindowIndex) continue;
		const auto& window = definition.hitWindows[i];
		const auto* hitBox = document.FindEntity(window.hitBoxEntityId);
		const auto* collider = hitBox ? SceneEntityQuery::FindEnabledComponent(*hitBox, "OBBCollider") : nullptr;
		if (!std::isfinite(window.startTime) || !std::isfinite(window.endTime) ||
			window.startTime < 0.0f || window.startTime >= duration || window.endTime <= window.startTime ||
			!collider || !collider->colliderIsTrigger ||
			!SceneEntityQuery::FindEnabledComponent(*hitBox, "HitBox") ||
			run.invalidGeometryTargets.contains(hitBox->id)) continue;
		if (!window.geometryTrack.keys.empty()) {
			SceneAttackHitGeometryEvaluator::Issue issue;
			if (!AttackGeometryTarget(document, hitBox, window) ||
				!SceneAttackHitGeometryEvaluator::Validate(window, duration, collider->colliderShape, issue)) continue;
		}
		lastEnd = (std::max)(lastEnd, (std::min)(window.endTime, duration));
	}
	return run.recoveryTiming.MapTime(lastEnd);
}

float SceneAttackRunnerSystem::GetDuration(uint64_t ownerEntityId) const {
	const auto found = runtimes_.find(ownerEntityId);
	return found == runtimes_.end() ? 0.0f : found->second.recoveryTiming.Duration();
}

float SceneAttackRunnerSystem::MapRecoveryTime(uint64_t ownerEntityId, float authoredTime) const {
	const auto found = runtimes_.find(ownerEntityId);
	return found == runtimes_.end() ? authoredTime : found->second.recoveryTiming.MapTime(authoredTime);
}

void SceneAttackRunnerSystem::SetLoopRequested(
	uint64_t ownerEntityId,
	bool requested
) {
	if (const auto found = runtimes_.find(ownerEntityId); found != runtimes_.end()) {
		found->second.loopRequested = requested;
	}
}

void SceneAttackRunnerSystem::Stop(SceneDocument& document, uint64_t ownerEntityId) {
	const auto found = runtimes_.find(ownerEntityId);
	if (found == runtimes_.end()) {
		return;
	}
	deathAnimationTargets_.erase(found->second.animationTargetEntityId);
	DeactivateActiveWindows(document, found->second);
	runtimes_.erase(found);
}

void SceneAttackRunnerSystem::ResetEntity(SceneDocument& document, uint64_t entityId) {
	for (auto& [id, runtime] : runtimes_) {
		if (runtime.combatFocusTarget == entityId) runtime.combatFocusTarget = 0;
	}
	std::vector<uint64_t> owners{entityId};
	for (const auto& [id, runtime] : runtimes_) for (const auto& window : runtime.definition.hitWindows) {
		if (runtime.spear.enabled && runtime.attackSetEntityId == entityId) { owners.push_back(id); break; }
		if (!runtime.spear.enabled && window.geometryTrack.keys.empty()) continue;
		const auto* target = ResolveEntity(document,window.hitBoxEntityId,window.hitBoxEntityName);
		if (target && target->id == entityId) { owners.push_back(id); break; }
	}
	for (uint64_t id : owners) Stop(document,id);
}

void SceneAttackRunnerSystem::Clear(SceneDocument* document) {
	ClearDeathContinuation();
	if (document) {
		for (auto& [ownerEntityId, runtime] : runtimes_) {
			DeactivateActiveWindows(*document, runtime);
		}
	}
	runtimes_.clear();
	keyedActiveCount_ = 0;
	effectRequests_.clear();
	swingAudioRequests_.clear();
	attackShakeRequests_.clear();
	nextAttackExecutionId_ = 1;
}

float SceneAttackRunnerSystem::MotionProgress(const Runtime& runtime) {
	const bool backflip = runtime.swordAnchor && runtime.definition.name == runtime.swordBackflip.launchAttackName;
	if (backflip && runtime.swordAirEnded) return runtime.appliedMotionProgress;
	const float start = backflip ? runtime.swordBackflip.launchTime : runtime.definition.windup;
	const float duration = backflip ? runtime.definition.windup + runtime.definition.activeTime - start : runtime.definition.activeTime;
	const float activeDuration = (std::max)(duration, 0.0001f);
	const float rawProgress = (runtime.time - start) / activeDuration;
	float progress = std::clamp(rawProgress, 0.0f, 1.0f);
	if (runtime.definition.motionEasing == "EaseOut") {
		progress = Math::EaseOutCubic(progress);
	} else if (runtime.definition.motionEasing == "EaseIn") {
		progress = progress * progress * progress;
	} else if (runtime.definition.motionEasing == "EaseInOut") {
		progress = progress < 0.5f
		? 4.0f * progress * progress * progress
		: 1.0f - std::pow(-2.0f * progress + 2.0f, 3.0f) * 0.5f;
	} else if (runtime.definition.motionEasing != "Linear") {
		progress = Math::SmoothStep(progress);
	}
	return progress;
}

void SceneAttackRunnerSystem::BeginDeathContinuation(SceneDocument& document,
	const std::vector<SceneRuntimeObjectBinding>& bindings, const std::unordered_set<uint64_t>& participants) {
	ClearDeathContinuation();
	deathContinuation_ = true;
	effectRequests_.clear();
	for (auto& [id, runtime] : runtimes_) {
		DeactivateActiveWindows(document, runtime);
		runtime.loopRequested = false;
		if (runtime.spear.enabled) { runtime.finished = true; continue; }
		if (!runtime.started || runtime.finished || !participants.contains(id)) continue;
		runtime.deathContinuing = true;
		const auto binding = std::find_if(bindings.begin(), bindings.end(), [id](const auto& b) { return b.entityId == id; });
		if (!runtime.axesCaptured && binding != bindings.end()) {
			ResolvePlanarAxes(&*binding, runtime.forward, runtime.right);
			runtime.startForward = runtime.forward; runtime.axesCaptured = true;
		}
		if (runtime.animationStarted && participants.contains(runtime.animationTargetEntityId))
			deathAnimationTargets_.insert(runtime.animationTargetEntityId);
	}
}

std::vector<SceneAttackTimeInterval> SceneAttackRunnerSystem::AdvanceDeathContinuation(SceneDocument& document, float worldDelta) {
	deathEffectRequests_.clear(); // Frame越しに未接続の要求を蓄積しない。
	std::vector<SceneAttackTimeInterval> intervals;
	if (!deathContinuation_ || !std::isfinite(worldDelta) || worldDelta <= 0.0f) return intervals;
	for (auto& [id, runtime] : runtimes_) {
		if (!runtime.deathContinuing || runtime.finished) continue;
		const auto* owner = document.FindEntity(id);
		if (!owner || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner)) {
			runtime.deathContinuing = false; continue;
		}
		runtime.previousTime = runtime.time;
		runtime.time = (std::min)(runtime.time + worldDelta, runtime.recoveryTiming.Duration());
		if (runtime.time > runtime.previousTime) {
			intervals.push_back({runtime.attackSetEntityId, runtime.documentGeneration, runtime.definition.name,
				runtime.previousTime <= 0.0f, runtime.previousTime, runtime.time,
				id, runtime.attackExecutionId, runtime.loopCount, runtime.recoveryTiming});
		}
		for (const SceneAttackEffectEvent& effect : runtime.definition.effectEvents) {
			const bool crossedEffectTime = effect.time <= 0.0f
				? runtime.previousTime <= 0.0f && runtime.time > 0.0f
				: runtime.previousTime < effect.time && effect.time <= runtime.time;
			if (
				!crossedEffectTime ||
				(effect.particleEffectPath.empty() && effect.groundEffectType == "None" && effect.groundPrefabPath.empty())
			) {
				continue;
			}
			SceneEntity* spawnEntity = ResolveEntity(
				document, effect.spawnEntityId, effect.spawnEntityName
			);
			deathEffectRequests_.push_back({
				id,
				spawnEntity ? spawnEntity->id : runtime.attackSetEntityId,
				effect.particleEffectPath,
				effect.localOffset,
				std::string{},
				effect.groundProbeDistance,
				effect.groundPrefabLifetime,
				effect.groundEffectType,
				effect.groundCrackRadius,
				effect.groundCrackPrimaryBranchCount,
				effect.groundCrackSegmentsPerBranch,
				effect.groundCrackBranchProbability,
				effect.groundCrackWidth,
				effect.groundCrackLifetime,
				effect.groundCrackSurfaceOffset
			});
		}
		runtime.deathEndPending = runtime.time >= runtime.recoveryTiming.Duration();
	}
	return intervals;
}

std::vector<uint64_t> SceneAttackRunnerSystem::ApplyDeathContinuationMotion(SceneDocument& document,
	const std::vector<SceneRuntimeObjectBinding>& bindings, float worldDelta) {
	std::vector<uint64_t> ended;
	if (!deathContinuation_ || !std::isfinite(worldDelta) || worldDelta <= 0.0f) return ended;
	for (auto& [id, runtime] : runtimes_) {
		if (!runtime.deathContinuing || runtime.finished) continue;
		const auto found = std::find_if(bindings.begin(), bindings.end(), [id](const auto& b) { return b.entityId == id; });
		if (found == bindings.end() || !found->body || !found->object || !found->entity ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, *found->entity)) continue;
		// 設定済み回転は継続するが、入力/対象への向き直しは行わない。
		if (!runtime.preCorrectionForward && runtime.definition.facingMode == "RotateByAngle") {
			const float duration = (std::max)(GetDuration(runtime.definition), 0.0001f);
			const float angle = runtime.definition.facingRotateAngle * std::clamp(runtime.time / duration, 0.0f, 1.0f);
			runtime.forward = {runtime.startForward.x * std::cos(angle) + runtime.startForward.z * std::sin(angle), 0.0f,
				-runtime.startForward.x * std::sin(angle) + runtime.startForward.z * std::cos(angle)};
			runtime.right = {runtime.forward.z, 0.0f, -runtime.forward.x};
			found->object->SetRotate({0.0f, std::atan2(runtime.forward.x, runtime.forward.z), 0.0f});
		}
		const float progress = MotionProgress(runtime);
		const float amount = progress - runtime.appliedMotionProgress;
		const Vector3 displacement = Math::Add(Math::Multiply(runtime.forward, runtime.definition.forwardDistance * amount),
			Math::Multiply(runtime.right, runtime.definition.sideDistance * amount));
		const float vx = displacement.x / worldDelta, vz = displacement.z / worldDelta;
		// 不正な設定/極小stepから非有限速度をPhysicsへ渡さない。
		found->body->velocity.x = std::isfinite(vx) ? vx : 0.0f;
		found->body->velocity.z = std::isfinite(vz) ? vz : 0.0f;
		runtime.appliedMotionProgress = progress;
		if (runtime.deathEndPending) {
			runtime.finished = true; ended.push_back(id);
		}
	}
	return ended;
}

std::vector<SceneAttackEffectRequest> SceneAttackRunnerSystem::ConsumeDeathEffectRequests() {
	auto result = std::move(deathEffectRequests_); deathEffectRequests_.clear(); return result;
}
void SceneAttackRunnerSystem::ClearDeathContinuation() {
	deathContinuation_ = false; deathAnimationTargets_.clear(); deathEffectRequests_.clear();
	for (auto& [id, runtime] : runtimes_) { runtime.deathContinuing = false; runtime.deathEndPending = false; }
}
