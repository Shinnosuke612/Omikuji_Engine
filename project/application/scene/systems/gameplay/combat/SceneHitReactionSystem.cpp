// 役割: Poise被弾とDeathPresentationをCombat判定から分離して評価する。
#include "SceneHitReactionSystem.h"

#include "../ai/SceneEnemySystem.h"
#include "../state/SceneStateMachineSystem.h"
#include "SceneStatSystem.h"
#include "../../../SceneRuntimeObjectBinding.h"
#include "../../../../../engine/physics/PhysicsBody.h"
#include "../../../../../engine/scene/SceneDocument.h"
#include "../../../../../engine/scene/SceneEntityQuery.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace {
	struct ReactionKey {
		uint64_t targetEntityId = 0;
		uint64_t attackExecutionId = 0;

		bool operator==(const ReactionKey& other) const {
			return targetEntityId == other.targetEntityId &&
				attackExecutionId == other.attackExecutionId;
		}
	};

	struct ReactionKeyHash {
		size_t operator()(const ReactionKey& key) const {
			return std::hash<uint64_t>{}(key.targetEntityId) ^
				(std::hash<uint64_t>{}(key.attackExecutionId) << 1);
		}
	};
}

bool SceneHitReactionSystem::TryApplyWeaponFlightStagger(SceneDocument& document, uint64_t enemyId,
	SceneEnemySystem& enemies, SceneStateMachineSystem& states) {
	auto* enemy = document.FindEntity(enemyId);
	if (!enemy || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *enemy) ||
		!SceneEntityQuery::FindEnabledComponent(*enemy, "EnemyBehavior") ||
		HasPendingDeactivation(enemyId) || IsKnockbackActive(enemyId) || states.HasPendingTransition(enemyId)) return false;
	const auto* reaction = SceneEntityQuery::FindEnabledComponent(*enemy, "HitReaction");
	const auto* machine = SceneEntityQuery::FindEnabledComponent(*enemy, "StateMachine");
	if (!reaction || !machine || reaction->hitReactionStateName.empty() ||
		!std::isfinite(reaction->hitReactionStateDuration) || reaction->hitReactionStateDuration < 0) return false;
	const auto& name = reaction->hitReactionStateName;
	// 同じ被弾状態への要求は再進入しない。受理済み演出だけが重なるのを防ぐ。
	const auto* current = states.GetCurrentState(enemyId);
	if (current && *current == name) return false;
	if (std::none_of(machine->stateMachineStates.begin(), machine->stateMachineStates.end(),
		[&](const auto& state) { return state.name == name; })) return false;
	if (!states.RequestState(enemyId, name)) return false;
	enemies.InterruptForParry(document, enemyId, reaction->hitReactionStateDuration);
	return true;
}

void SceneHitReactionSystem::AdvanceRecoveries(
	SceneStatSystem& statSystem,
	float deltaTime
) {
	for (auto iterator = poiseRecoveries_.begin();
		iterator != poiseRecoveries_.end();) {
		iterator->second.remainingTime -= (std::max)(deltaTime, 0.0f);
		if (iterator->second.remainingTime > 0.0f) {
			++iterator;
			continue;
		}
		statSystem.Modify(
			iterator->first,
			iterator->second.statId,
			"RestoreToMax",
			0.0f
		);
		iterator = poiseRecoveries_.erase(iterator);
	}
}

void SceneHitReactionSystem::Update(
	SceneDocument& document,
	const std::vector<SceneRuntimeObjectBinding>& bindings,
	SceneStatSystem& statSystem,
	SceneStateMachineSystem& stateMachineSystem,
	const std::vector<SceneCombatHitEvent>& events,
	float deltaTime,
	const std::vector<SceneHitReactionDecision>& decisions
) {
	// Bodyへの書込みは次FrameのPhysics直前へ分離した。
	static_cast<void>(bindings);
	for (auto iterator = pendingDeactivateTimes_.begin();
		iterator != pendingDeactivateTimes_.end();) {
		iterator->second -= deltaTime;
		if (iterator->second > 0.0f) {
			++iterator;
			continue;
		}
		if (SceneEntity* entity = document.FindEntity(iterator->first)) {
			entity->active = false;
		}
		iterator = pendingDeactivateTimes_.erase(iterator);
	}
	std::unordered_map<ReactionKey, size_t, ReactionKeyHash> reactionWinners;
	for (size_t eventIndex = 0; eventIndex < events.size(); ++eventIndex) {
		const SceneCombatHitEvent& event = events[eventIndex];
		if (event.attackExecutionId == 0) {
			continue;
		}
		const ReactionKey key{ event.targetEntityId, event.attackExecutionId };
		const auto found = reactionWinners.find(key);
		if (found == reactionWinners.end() ||
			event.reactionPriority < events[found->second].reactionPriority) {
			reactionWinners[key] = eventIndex;
		}
	}

	for (size_t eventIndex = 0; eventIndex < events.size(); ++eventIndex) {
		const SceneCombatHitEvent& event = events[eventIndex];
		const ReactionKey reactionKey{ event.targetEntityId, event.attackExecutionId };
		SceneHitReactionDecision decision{event.acceptedHitSerial};
		for (const auto& candidate : decisions) if (candidate.acceptedHitSerial == event.acceptedHitSerial) { decision = candidate; break; }
		const bool suppressed = decision.policy == SceneHitReactionPolicy::Suppress;
		const bool forced = decision.policy == SceneHitReactionPolicy::Interrupt;
		const bool isReactionWinner = !suppressed && (forced || event.attackExecutionId == 0 ||
			reactionWinners.at(reactionKey) == eventIndex);
		SceneEntity* target = document.FindEntity(event.targetEntityId);
		if (!target || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *target)) {
			continue;
		}
		const SceneComponent* reaction =
			SceneEntityQuery::FindEnabledComponent(*target, "HitReaction");
		const SceneComponent* death =
			SceneEntityQuery::FindEnabledComponent(*target, "DeathPresentation");
		const bool hasStateMachine =
			SceneEntityQuery::FindEnabledComponent(*target, "StateMachine") != nullptr;
		// custom耐性で反応を抑えても、Poiseの回復時計は一度だけ開始する。
		if (decision.managePoiseRecovery && reaction && event.poiseValid && event.poiseDamage > 0 &&
			event.poiseStatId == reaction->hitReactionPoiseStatId &&
			event.poiseAfter <= event.poiseMinimum && !poiseRecoveries_.contains(target->id)) {
			const float delay = (std::max)(0.0f, reaction->hitReactionPoiseRecoveryDelay);
			if (delay > 0) poiseRecoveries_[target->id] = {reaction->hitReactionPoiseStatId, delay};
			else statSystem.Modify(target->id, reaction->hitReactionPoiseStatId, "RestoreToMax", 0);
		}
		if (isReactionWinner && reaction &&
			(event.knockback > 0.0f || event.verticalKnockback > 0.0f)) {
			const float amount = event.knockback *
				reaction->hitReactionKnockbackMultiplier;
			const float verticalAmount = event.verticalKnockback *
				reaction->hitReactionKnockbackMultiplier;
			if (verticalAmount > 0.0f) {
				for (const SceneRuntimeObjectBinding& binding : bindings) {
					if (
						binding.entity != target ||
						!binding.body ||
						binding.body->type != PhysicsBodyType::Dynamic ||
						binding.body->freezePositionY
					) {
						continue;
					}
					// YはこのHit確定時だけ設定する。以後の重力・接地はPhysicsが所有する。
					binding.body->velocity.y = (std::max)(
						binding.body->velocity.y,
						verticalAmount
					);
					break;
				}
			}
			const float duration = (std::max)(
				reaction->hitReactionStateDuration,
				0.0f
			);
			if (duration > 0.0f) {
				// CombatはPhysics後に評価される。ここでは次FrameのPhysics直前に
				// 適用する速度を予約し、EnemyBehaviorの速度書込みで消えないようにする。
				knockbackRuntimes_[target->id] = {
					{
						event.knockbackDirection.x * amount,
						0.0f,
						event.knockbackDirection.z * amount
					},
					duration,
					duration,
					event.healthReceiverEntityId && std::isfinite(event.actualHpDamage) && event.actualHpDamage > 0.0f
						? SceneAppliedKnockback{event.acceptedHitSerial, event.contentGeneration, event.attackerEntityId, event.healthReceiverEntityId}
						: SceneAppliedKnockback{}
				};
			}
		}
		if (death && statSystem.IsAtMin(target->id, event.healthStatId)) {
			const bool newlyDead = !pendingDeactivateTimes_.contains(target->id);
			if (!newlyDead) {
				continue;
			}
			poiseRecoveries_.erase(target->id);
			// StateMachine未設定のPrefabへ要求を残さず、演出なしの
			// Pool用敵でもDeactivateだけは確実に完了させる。
			if (hasStateMachine && !death->deathPresentationStateName.empty()) {
				stateMachineSystem.RequestState(
					target->id,
					death->deathPresentationStateName
				);
			}
			pendingDeactivateTimes_[target->id] =
				(std::max)(death->deathPresentationDeactivateDelay, 0.0f);
			// 新規死亡は旧素材が未設定でもParticle側へ通知する。
			deathEffectRequests_.push_back({target->id, death->deathPresentationEffectPath});
		} else if (isReactionWinner && reaction) {
			bool shouldReact = false;
			if (reaction->hitReactionTriggerMode == "PoiseBreak") {
				const bool newlyBroken =
					event.poiseDamage > 0.0f &&
					statSystem.IsAtMin(
						target->id,
						reaction->hitReactionPoiseStatId
					) &&
					!poiseRecoveries_.contains(target->id);
				if (newlyBroken) {
					shouldReact = true;
					const float recoveryDelay = (std::max)(
						reaction->hitReactionPoiseRecoveryDelay,
						0.0f
					);
					if (recoveryDelay <= 0.0f) {
						statSystem.Modify(
							target->id,
							reaction->hitReactionPoiseStatId,
							"RestoreToMax",
							0.0f
						);
					} else {
						poiseRecoveries_[target->id] = {
							reaction->hitReactionPoiseStatId,
							recoveryDelay
						};
					}
				}
			} else {
				shouldReact = event.poiseDamage >=
					reaction->hitReactionMinimumPoiseDamage;
			}
			if (
				(shouldReact || forced) &&
				hasStateMachine &&
				!reaction->hitReactionStateName.empty()
			) {
				stateMachineSystem.RequestState(
					target->id,
					reaction->hitReactionStateName
				);
			}
		}
	}
}

void SceneHitReactionSystem::ApplyMotionOverrides(
	const SceneDocument& document,
	const std::vector<SceneRuntimeObjectBinding>& bindings,
	float deltaTime,
	std::vector<SceneAppliedKnockback>& appliedKnockbacks,
	SceneParticleMovementObservation* movement, bool parryPass
) {
	for (auto iterator = knockbackRuntimes_.begin();
		iterator != knockbackRuntimes_.end();) {
		if (iterator->second.parry != parryPass) { ++iterator; continue; }
		const SceneEntity* entity = document.FindEntity(iterator->first);
		if (!entity || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *entity)) {
			iterator = knockbackRuntimes_.erase(iterator);
			continue;
		}

		PhysicsBody* body = nullptr;
		for (const SceneRuntimeObjectBinding& binding : bindings) {
			if (binding.entity == entity) {
				body = binding.body;
				break;
			}
		}
		if (!body) {
			iterator = knockbackRuntimes_.erase(iterator);
			continue;
		}

		const float duration = (std::max)(iterator->second.duration, 0.0001f);
		const float rate = std::clamp(
			iterator->second.remainingTime / duration,
			0.0f,
			1.0f
		);
		// この時点ではEnemy/Agent/StateMachineの速度決定が完了している。
		// 加算では追跡速度に打ち消されるため、被弾中のXZ移動はReactionが所有する。
		if (parryPass) {
			// Yは最初のPhysics更新で消費し、その後の落下・接地はPhysicsに任せる。
			const float launchSpeed = std::exchange(iterator->second.velocity.y, 0.0f);
			if (launchSpeed > 0.0f && body->type == PhysicsBodyType::Dynamic && !body->freezePositionY) {
				body->velocity.y = (std::max)(body->velocity.y, launchSpeed);
			}
		}
		body->velocity.x = iterator->second.velocity.x * rate;
		body->velocity.z = iterator->second.velocity.z * rate;
		if (movement) movement->voluntaryVelocity.erase(body);
		const auto pending = std::exchange(iterator->second.pendingLaunch, SceneAppliedKnockback{});
		if (pending.acceptedHitSerial && pending.documentGeneration == document.GetContentGeneration() &&
			body->type == PhysicsBodyType::Dynamic && body->transform) {
			// Physicsが拘束軸をゼロにするため、通知にも移動できる軸だけを載せる。
			const float x = body->freezePositionX ? 0.0f : body->velocity.x;
			const float z = body->freezePositionZ ? 0.0f : body->velocity.z;
			if (std::isfinite(x) && std::isfinite(z) && (x != 0.0f || z != 0.0f)) {
				auto launch = pending;
				launch.horizontalVelocity = {x, 0.0f, z};
				appliedKnockbacks.push_back(launch);
			}
		}

		iterator->second.remainingTime -= (std::max)(deltaTime, 0.0f);
		if (iterator->second.remainingTime <= 0.0f) {
			iterator = knockbackRuntimes_.erase(iterator);
		} else {
			++iterator;
		}
	}
}

void SceneHitReactionSystem::QueueParryPush(uint64_t entityId, const Vector3& velocity, float duration) {
	knockbackRuntimes_[entityId] = {velocity, duration, duration, {}, true};
}

bool SceneHitReactionSystem::IsKnockbackActive(uint64_t entityId) const {
	return knockbackRuntimes_.contains(entityId);
}

std::vector<SceneDeathEffectRequest>
SceneHitReactionSystem::ConsumeDeathEffectRequests() {
	return std::move(deathEffectRequests_);
}

void SceneHitReactionSystem::ResetEntity(uint64_t entityId) {
	deathParticipants_.erase(entityId);
	pendingDeactivateTimes_.erase(entityId);
	knockbackRuntimes_.erase(entityId);
	// Healthと反応Bodyが別Entityの場合も、再利用したIDへ前の命中通知を渡さない。
	for (auto& entry : knockbackRuntimes_) {
		auto& pending = entry.second.pendingLaunch;
		if (pending.healthReceiverEntityId == entityId || pending.attackerEntityId == entityId) {
			pending = {};
		}
	}
	poiseRecoveries_.erase(entityId);
	deathEffectRequests_.erase(
		std::remove_if(
			deathEffectRequests_.begin(), deathEffectRequests_.end(),
			[entityId](const SceneDeathEffectRequest& request) {
				return request.entityId == entityId;
			}
		),
		deathEffectRequests_.end()
	);
}

void SceneHitReactionSystem::Clear() {
	ClearDeathContinuation();
	pendingDeactivateTimes_.clear();
	knockbackRuntimes_.clear();
	poiseRecoveries_.clear();
	deathEffectRequests_.clear();
}

void SceneHitReactionSystem::DiscardBlocked(const std::unordered_set<uint64_t>& ids) {
	for (uint64_t id : ids) ResetEntity(id);
}

void SceneHitReactionSystem::BeginDeathContinuation(const std::unordered_set<uint64_t>& participants) {
	deathParticipants_ = participants;
	std::erase_if(knockbackRuntimes_, [&](const auto& entry) { return entry.second.parry || !participants.contains(entry.first); });
}
std::vector<uint64_t> SceneHitReactionSystem::ApplyDeathContinuationMotion(const SceneDocument& document,
	const std::vector<SceneRuntimeObjectBinding>& bindings, float worldDelta,
	std::vector<SceneAppliedKnockback>& appliedKnockbacks) {
	std::vector<uint64_t> before, ended;
	if (!std::isfinite(worldDelta) || worldDelta <= 0.0f) return ended;
	std::vector<SceneRuntimeObjectBinding> eligible;
	for (const auto& binding : bindings) if (deathParticipants_.contains(binding.entityId)) {
		eligible.push_back(binding);
		if (knockbackRuntimes_.contains(binding.entityId)) before.push_back(binding.entityId);
	}
	// この入口ではPoise/被弾/死亡Updateを実行しない。
	ApplyMotionOverrides(document, eligible, worldDelta, appliedKnockbacks);
	for (uint64_t id : before) if (!knockbackRuntimes_.contains(id)) ended.push_back(id);
	return ended;
}
void SceneHitReactionSystem::ClearDeathContinuation() { deathParticipants_.clear(); }
