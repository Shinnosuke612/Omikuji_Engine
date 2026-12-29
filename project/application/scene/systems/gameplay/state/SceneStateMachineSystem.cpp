// 役割: State遷移を遅延確定し、移動・攻撃・被弾・死亡の組み込み行動を提供する。
#include "SceneStateMachineSystem.h"

#include "../combat/SceneAttackRunnerSystem.h"
#include "../../animation/ScenePrefabAnimationSystem.h"
#include "../../../../../engine/3d/Object3d.h"
#include "../../../../../engine/io/Input.h"
#include "../../../../../engine/math/Math.h"
#include "../../../../../engine/math/Quaternion.h"
#include "../../../../../engine/physics/PhysicsBody.h"
#include "../../../../../engine/scene/SceneDocument.h"
#include "../../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../player/Player.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <unordered_set>
#include <utility>

namespace {
	const SceneStateParameter* FindParameter(
		const SceneStateDefinition& state,
		const std::string& name
	) {
		const auto found = std::find_if(
			state.parameters.begin(),
			state.parameters.end(),
			[&](const SceneStateParameter& parameter) {
				return parameter.name == name;
			}
		);
		return found == state.parameters.end() ? nullptr : &*found;
	}

	BYTE ResolveKey(const std::string& keyName) {
		const auto key = SceneComboBranches::CanonicalInput(keyName);
		if (key == "Enter") return DIK_RETURN;
		if (key == "Space") return DIK_SPACE;
		if (key == "Escape") return DIK_ESCAPE;
		if (key == "Tab") return DIK_TAB;
		if (key.size() == 1 && key[0] >= 'A' && key[0] <= 'Z') {
			static const BYTE letters[] = {
				DIK_A, DIK_B, DIK_C, DIK_D, DIK_E, DIK_F, DIK_G,
				DIK_H, DIK_I, DIK_J, DIK_K, DIK_L, DIK_M, DIK_N,
				DIK_O, DIK_P, DIK_Q, DIK_R, DIK_S, DIK_T, DIK_U,
				DIK_V, DIK_W, DIK_X, DIK_Y, DIK_Z
			};
			return letters[key[0] - 'A'];
		}
		return 0;
	}

	bool ResolveMouseButton(
		const std::string& inputName,
		Input::MouseButton& button
	) {
		const auto key = SceneComboBranches::CanonicalInput(inputName);
		if (key == "Mouse Left") button = Input::MouseButton::Left;
		else if (key == "Mouse Right") button = Input::MouseButton::Right;
		else if (key == "Mouse Middle") button = Input::MouseButton::Middle;
		else return false;
		return true;
	}

	std::string GetAttackInput(StateContext& context) {
		const std::string input = context.GetString("AttackInput");
		return input.empty()
			? context.GetString("AttackKey", "J")
			: input;
	}

	bool ComboButtonDown(const std::string& name) {
		auto* input = Input::GetInstance();
		if (!input) return false;
		Input::MouseButton mouse{};
		if (ResolveMouseButton(name, mouse)) return input->PushMouse(mouse);
		const auto key = ResolveKey(name);
		return key && input->PushKey(key);
	}

	const SceneAttackDefinition* ResolveAttackDefinition(StateContext& context) {
		SceneEntity* target = context.GetEntityParameter("AnimationTarget");
		const SceneComponent* attackSet = target
			? SceneEntityQuery::FindEnabledComponent(*target, "AttackSet")
			: nullptr;
		if (!attackSet) { return nullptr; }
		const std::string name = context.GetString("AttackName", context.GetString("Animation"));
		auto found = std::find_if(attackSet->attackDefinitions.begin(), attackSet->attackDefinitions.end(),
			[&](const SceneAttackDefinition& attack) { return attack.name == name; });
		return found == attackSet->attackDefinitions.end() ? nullptr : &*found;
	}

	bool IsWeaponAttackAction(const std::string& action) {
		return action == "Builtin.MeleeComboAttack" || action == "Builtin.MeleeAttack" ||
			action == "Builtin.SpinStartAttack" || action == "Builtin.SpinLoopAttack";
	}

	std::string WeaponAttackName(const SceneStateDefinition& state) {
		if (const auto* value = FindParameter(state, "AttackName")) return value->stringValue;
		if (state.actionId == "Builtin.SpinStartAttack") return "SpinStart";
		if (state.actionId == "Builtin.SpinLoopAttack") return "SpinLoop";
		if (const auto* value = FindParameter(state, "Animation")) return value->stringValue;
		return {};
	}


	float ApplyStateEasing(float value, const std::string& easing) {
		value = std::clamp(value, 0.0f, 1.0f);
		if (easing == "Linear") {
			return value;
		}
		if (easing == "EaseIn") {
			return value * value * value;
		}
		if (easing == "EaseOut") {
			return Math::EaseOutCubic(value);
		}
		if (easing == "EaseInOut") {
			return value < 0.5f
				? 4.0f * value * value * value
				: 1.0f - std::pow(-2.0f * value + 2.0f, 3.0f) * 0.5f;
		}
		return Math::SmoothStep(value);
	}

	void ResolvePlanarAttackAxes(
		StateContext& context,
		Vector3& forward,
		Vector3& right
	) {
		Matrix4x4 rotation = MakeRotateMatrix(context.GetEntity().transform.rotate);
		const Matrix4x4& basis = context.GetRuntimeObject()
			? context.GetRuntimeObject()->GetWorldMatrix()
			: rotation;
		forward = { basis.m[2][0], 0.0f, basis.m[2][2] };
		right = { basis.m[0][0], 0.0f, basis.m[0][2] };
		forward = Math::Length(forward) > 0.0001f
			? Math::Normalize(forward)
			: Vector3{ 0.0f, 0.0f, 1.0f };
		right = Math::Length(right) > 0.0001f
			? Math::Normalize(right)
			: Vector3{ 1.0f, 0.0f, 0.0f };
	}

	bool PlayReturnPrefabAnimation(StateContext& context) {
		SceneEntity* animationTarget =
			context.GetEntityParameter("AnimationTarget");
		const std::string returnAnimation =
			context.GetString("ReturnAnimation", "Idle");
		if (!animationTarget || returnAnimation.empty()) {
			return false;
		}
		return context.PlayPrefabAnimation(
			animationTarget,
			returnAnimation,
			true,
			(std::max)(context.GetFloat("ReturnAnimationBlend", 0.15f), 0.0f)
		);
	}

	bool AnimatesEquippedWeaponScale(StateContext& context, const SceneEntity& weapon) {
		const auto* animator = SceneEntityQuery::FindEnabledComponent(weapon, "PrefabAnimator");
		const auto* attack = ResolveAttackDefinition(context);
		if (!animator || !attack || attack->animation.empty()) return false;
		const auto clip = std::find_if(animator->prefabAnimationClips.begin(), animator->prefabAnimationClips.end(),
			[&](const auto& value) { return value.name == attack->animation; });
		if (clip == animator->prefabAnimationClips.end()) return false;
		return std::any_of(clip->tracks.begin(), clip->tracks.end(), [&](const auto& track) {
			if (track.property != "LocalScale" || track.keyframes.size() < 2) return false;
			const auto* target = context.ResolveEntityReference(track.targetEntityId, track.targetEntityName);
			if (target != &weapon && (track.targetEntityId || !track.targetEntityName.empty())) return false;
			const auto& first = track.keyframes.front().value;
			return std::any_of(track.keyframes.begin() + 1, track.keyframes.end(), [&](const auto& key) {
				return key.value.x != first.x || key.value.y != first.y || key.value.z != first.z;
			});
		});
	}

	const SceneStateDefinition* FindState(
		const SceneComponent& machine,
		const std::string& stateName
	) {
		const auto found = std::find_if(
			machine.stateMachineStates.begin(),
			machine.stateMachineStates.end(),
			[&](const SceneStateDefinition& state) {
				return state.name == stateName;
			}
		);
		return found == machine.stateMachineStates.end() ? nullptr : &*found;
	}

	class BuiltinIdleState final : public IEntityStateAction {
	public:
		void Update(StateContext& context, float) override {
			context.StopHorizontalMovement();
			const std::string attackState = context.GetString("AttackState");
			if (
				!attackState.empty() &&
				context.IsInputTriggered(GetAttackInput(context))
			) {
				context.StopHorizontalMovement();
				context.RequestState(attackState);
				return;
			}
			if (context.HasMoveInput()) {
				context.RequestState(context.GetString("MoveState", "Move"));
			}
		}
	};

	class BuiltinMoveState final : public IEntityStateAction {
	public:
		void Update(StateContext& context, float) override {
			const std::string attackState = context.GetString("AttackState");
			if (
				!attackState.empty() &&
				context.IsInputTriggered(GetAttackInput(context))
			) {
				context.StopHorizontalMovement();
				context.RequestState(attackState);
				return;
			}
			Vector3 move{};
			if (context.IsKeyDown("W")) move.z += 1.0f;
			if (context.IsKeyDown("S")) move.z -= 1.0f;
			if (context.IsKeyDown("A")) move.x -= 1.0f;
			if (context.IsKeyDown("D")) move.x += 1.0f;
			if (Math::Length(move) <= 0.0001f) {
				context.StopHorizontalMovement();
				context.RequestState(context.GetString("IdleState", "Idle"));
				return;
			}
			// PlayerBehaviorはCamera相対移動を先に計算済みなので、その速度を維持する。
			if (!SceneEntityQuery::HasComponent(
				context.GetEntity(), "PlayerBehavior"
			)) {
				move = Math::Multiply(
					Math::Normalize(move),
					(std::max)(context.GetFloat("Speed", 6.0f), 0.0f)
				);
				context.SetHorizontalVelocity(move.x, move.z, StateContext::HorizontalMotionSource::Locomotion);
			}
		}
	};

	SceneAttackRecoveryTiming LegacyRecoveryTiming(StateContext& context) {
		SceneAttackDefinition definition;
		definition.windup = (std::max)(context.GetFloat("Windup", 0.15f), 0.0f);
		definition.activeTime = (std::max)(context.GetFloat("ActiveTime", 0.2f), 0.0f);
		definition.recovery = (std::max)(context.GetFloat("Recovery", 0.35f), 0.0f);
		return SceneAttackRunnerSystem::RecoveryTiming(definition, context.GetRecoveryMultiplier());
	}

	class BuiltinMeleeAttackState final : public IEntityStateAction {
	public:
		void Enter(StateContext& context) override {
			previousHitSample_.reset();
			recoveryTiming_ = LegacyRecoveryTiming(context);
			context.SetEntityActive(context.GetEntityParameter("HitBox"), false);
			const std::string animation = context.GetString("Animation");
			if (!animation.empty()) {
				SceneEntity* animationTarget =
					context.GetEntityParameter("AnimationTarget");
				if (animationTarget) {
					context.PlayPrefabAnimation(
						animationTarget,
						animation,
						true,
						(std::max)(
							context.GetFloat("AnimationBlendIn", 0.1f),
							0.0f
						)
					);
				} else {
					context.PlayAnimation(animation, true);
				}
			}
		}

		void Update(StateContext& context, float) override {
			context.StopHorizontalMovement();
			const float windup = (std::max)(context.GetFloat("Windup", 0.15f), 0.0f);
			const float activeTime = (std::max)(
				context.GetFloat("ActiveTime", 0.2f), 0.0f
			);
			const float time = context.GetStateTime();
			previousHitSample_ = time;
			context.SetEntityActive(
				context.GetEntityParameter("HitBox"),
				time >= windup && time < windup + activeTime
			);
			if (time >= recoveryTiming_.Duration()) {
				PlayReturnPrefabAnimation(context);
				context.RequestState(context.GetString("ReturnState", "Idle"));
			}
		}

		void Exit(StateContext& context) override {
			context.SetEntityActive(context.GetEntityParameter("HitBox"), false);
		}
	private:
		void CollectSkippedHitWindows(StateContext& context, std::vector<SceneSkippedAttackWindow>& skipped) const override {
			const auto* box = context.GetEntityParameter("HitBox");
			const float previous = previousHitSample_.value_or(0.0f);
			const float current = context.GetStateTime();
			SceneAttackHitWindow window{};
			window.startTime = (std::max)(context.GetFloat("Windup", 0.15f), 0.0f);
			window.endTime = window.startTime + (std::max)(context.GetFloat("ActiveTime", 0.2f), 0.0f);
			if (!box || !std::isfinite(current) || !std::isfinite(window.endTime) || current <= previous ||
				window.endTime <= window.startTime || window.endTime > current || window.startTime < previous ||
				(previousHitSample_ && window.startTime == previous)) return;
			window.hitBoxEntityId = box->id;
			skipped.push_back({context.GetEntity().id, box->id, 0, 0, window.startTime - previous, std::move(window)});
		}
		std::optional<float> previousHitSample_;
		SceneAttackRecoveryTiming recoveryTiming_{};
	};

	class BuiltinMeleeComboAttackState final : public IEntityStateAction {
	public:
		void Enter(StateContext& context) override {
			comboQueued_ = false;
			reservedState_.clear();
			conditional_ = false;
			heldStarts_.clear();
			provisionalInput_.clear();
			endHold_.reset();
			holdReserved_ = false;
			hasHolds_ = context.HasComboHolds();
			// 初段を発動した押下も、この攻撃内の保持として開始する。
			if (hasHolds_) context.TrackComboHolds(heldStarts_, 0.0f, true);
			lastMotionAmount_ = 0.0f;
			activeHitWindowIndex_ = -1;
			previousLegacyHitSample_.reset();
			activeHitBox_ = nullptr;
			hasAttackDefinition_ = false;
			runnerAttack_ = false;
			weaponAttackFailed_ = false;
			SceneEntity* animationTarget =
				context.GetEntityParameter("AnimationTarget");
			if (
				animationTarget &&
				ResolveAttackDefinition(context) &&
				context.StartAttack(
					animationTarget,
					context.GetString("AttackName", context.GetString("Animation"))
				)
			) {
				runnerAttack_ = true;
				return;
			}
			if (context.UsesPickupWeapon()) {
				weaponAttackFailed_ = true;
				return;
			}
			recoveryTiming_ = hasAttackDefinition_
				? SceneAttackRunnerSystem::RecoveryTiming(attackDefinition_, context.GetRecoveryMultiplier())
				: LegacyRecoveryTiming(context);
			// 旧Clipが直接HitBoxを操作する場合、AttackSetなしでは終端を証明できない。
			// 判定を途中で切らないため、その経路だけ全区間を保護する。
			if (!hasAttackDefinition_ && context.GetBool("AnimateHitBox", false))
				recoveryTiming_.protectedEnd = recoveryTiming_.authoredDuration;
			// 攻撃中のCamera操作で突進軌道が曲がらないよう、開始時の向きを固定する。
			ResolvePlanarAttackAxes(context, forward_, right_);
			context.SetEntityActive(context.GetEntityParameter("HitBox"), false);
			const std::string animation = hasAttackDefinition_
				? attackDefinition_.animation
				: context.GetString("Animation");
			if (animation.empty()) {
				return;
			}
			SceneEntity* legacyAnimationTarget =
				context.GetEntityParameter("AnimationTarget");
			if (legacyAnimationTarget) {
				context.PlayPrefabAnimation(
					legacyAnimationTarget,
					animation,
					true,
					(std::max)(
						context.GetFloat("AnimationBlendIn", 0.1f),
						0.0f
					)
				);
			} else {
				context.PlayAnimation(animation, true);
			}
		}

		void Update(StateContext& context, float deltaTime) override {
			context.StopHorizontalMovement();
			if (weaponAttackFailed_) {
				context.RequestState(context.GetString("ReturnState", "Idle"));
				return;
			}
			if (endHold_) {
				UpdateEndHold(context, deltaTime);
				return;
			}
			if (runnerAttack_) {
				if (context.TryQueueSwordDive(GetAttackInput(context))) return;
				const float time = context.GetAttackTime();
				const float transitionTime = (std::max)(
					context.GetAttackTimeParameter("ComboTransitionTime", context.GetAttackDuration()),
					0.0f
				);
				const float windowStart = std::clamp(
					context.GetAttackTimeParameter("ComboWindowStart", 0.0f),
					0.0f,
					transitionTime
				);
				const float windowEnd = std::clamp(
					context.GetAttackTimeParameter("ComboWindowEnd", transitionTime),
					windowStart,
					transitionTime
				);
				const float inputStart = (std::max)(
					windowStart - (std::max)(context.GetFloat("ComboInputBuffer", 0.15f), 0.0f),
					0.0f
				);
				if (context.IsFinishingBrokenWeaponAttack()) {
					if (context.IsAttackFinished()) context.RequestState(context.GetString("ReturnState", "Idle"));
					return;
				}
				QueueCombo(context, time, inputStart, windowEnd);
				if (!context.IsAttackFinished() && time < transitionTime) {
					return;
				}
				if (BeginEndHold(context, (std::min)(time, transitionTime))) return;
				FinishCombo(context);
				return;
			}
			const float windup = hasAttackDefinition_ ? attackDefinition_.windup : (std::max)(context.GetFloat("Windup", 0.15f), 0.0f);
			const float activeTime = hasAttackDefinition_ ? attackDefinition_.activeTime : (std::max)(context.GetFloat("ActiveTime", 0.2f), 0.0f);
			const float recovery = hasAttackDefinition_ ? attackDefinition_.recovery : (std::max)(context.GetFloat("Recovery", 0.35f), 0.0f);
			const float stateDuration = windup + activeTime + recovery;
			const float time = context.GetStateTime();
			SceneEntity* fallbackHitBox = context.GetEntityParameter("HitBox");
#if defined(DEVELOPMENT)
			if (time > 0.0f) {
				const float previous = previousLegacyHitSample_.value_or(0.0f);
				const auto trace = [&](std::span<const SceneAttackHitWindow> windows) {
					SceneAttackRunnerSystem::TraceSkippedHitWindows(context.GetDocumentGenerationForTrace(),
						context.GetEntity().id, 0, 0, context.GetString("AttackName", context.GetString("Animation")),
						windows, previous, time, previousLegacyHitSample_.has_value());
				};
				if (hasAttackDefinition_ && !attackDefinition_.hitWindows.empty()) {
					trace(attackDefinition_.hitWindows);
				} else if (fallbackHitBox && !context.GetBool("AnimateHitBox", false)) {
					SceneAttackHitWindow window{};
					window.startTime = windup;
					window.endTime = windup + activeTime;
					window.hitBoxEntityId = fallbackHitBox->id;
					trace(std::span<const SceneAttackHitWindow>(&window, 1));
				}
			}
#endif
			previousLegacyHitSample_ = time;
			if (hasAttackDefinition_ && !attackDefinition_.hitWindows.empty()) {
				const auto activeWindow = std::find_if(
					attackDefinition_.hitWindows.begin(),
					attackDefinition_.hitWindows.end(),
					[time](const SceneAttackHitWindow& window) {
						return time >= window.startTime && time < window.endTime;
					}
				);
				const int activeWindowIndex = activeWindow == attackDefinition_.hitWindows.end()
					? -1
					: static_cast<int>(activeWindow - attackDefinition_.hitWindows.begin());
				SceneEntity* hitBox = activeWindowIndex >= 0
					? context.ResolveEntityReference(
						activeWindow->hitBoxEntityId,
						activeWindow->hitBoxEntityName
					)
					: nullptr;
				if (!hitBox && activeWindowIndex >= 0) {
					hitBox = fallbackHitBox;
				}
				if (activeHitBox_ && activeHitBox_ != hitBox) {
					context.SetEntityActive(activeHitBox_, false);
				}
				activeHitBox_ = hitBox;
				context.SetEntityActive(hitBox, activeWindowIndex >= 0);
				if (hitBox && activeWindowIndex >= 0) {
					for (SceneComponent& component : hitBox->components) {
						if (component.type != "HitBox") { continue; }
						if (activeWindowIndex != activeHitWindowIndex_) {
							++component.hitBoxAttackWindowSerial;
						}
						component.hitBoxDamage = activeWindow->damage;
						component.hitBoxPoiseDamage = activeWindow->poiseDamage;
						component.hitBoxKnockback = activeWindow->knockback;
						component.hitBoxReactionTag = activeWindow->reactionTag;
						component.hitBoxKnockbackDirectionMode =
							activeWindow->knockbackDirectionMode;
						component.hitBoxKnockbackLocalDirection =
							activeWindow->knockbackLocalDirection;
						break;
					}
				}
				activeHitWindowIndex_ = activeWindowIndex;
			} else if (!context.GetBool("AnimateHitBox", false)) {
				context.SetEntityActive(
					fallbackHitBox,
					time >= windup && time < windup + activeTime
				);
			}

			const float motionStart = hasAttackDefinition_ ? windup : (std::max)(context.GetFloat("MotionStart", 0.0f), 0.0f);
			const float motionDuration = hasAttackDefinition_ ? (std::max)(attackDefinition_.activeTime, 0.0001f) : (std::max)(context.GetFloat("MotionDuration", stateDuration), 0.0001f);
			const float motionProgress = ApplyStateEasing(
				(time - motionStart) / motionDuration,
				hasAttackDefinition_ ? attackDefinition_.motionEasing : context.GetString("MotionEasing", "SmoothStep")
			);
			const float motionDelta = motionProgress - lastMotionAmount_;
			lastMotionAmount_ = motionProgress;
			if (deltaTime > 0.0001f && std::abs(motionDelta) > 0.000001f) {
				// Transformを直接進めず速度へ変換し、既存Physicsの衝突解決を維持する。
				const Vector3 displacement = Math::Add(
					Math::Multiply(
						forward_,
						(hasAttackDefinition_ ? attackDefinition_.forwardDistance : context.GetFloat("ForwardDistance")) * motionDelta
					),
					Math::Multiply(
						right_,
						(hasAttackDefinition_ ? attackDefinition_.sideDistance : context.GetFloat("SideDistance")) * motionDelta
					)
				);
				context.SetHorizontalVelocity(
					displacement.x / deltaTime,
					displacement.z / deltaTime
				);
			}

			const float transitionTime = (std::max)(
				context.GetAttackTimeParameter("ComboTransitionTime", recoveryTiming_.Duration(), &recoveryTiming_),
				0.0f
			);
			const float windowStart = std::clamp(
				context.GetAttackTimeParameter("ComboWindowStart", windup, &recoveryTiming_),
				0.0f,
				transitionTime
			);
			const float windowEnd = std::clamp(
				context.GetAttackTimeParameter("ComboWindowEnd", transitionTime, &recoveryTiming_),
				windowStart,
				transitionTime
			);
			const float inputBuffer = (std::max)(
				context.GetFloat("ComboInputBuffer", 0.15f),
				0.0f
			);
			const float inputStart = (std::max)(
				windowStart - inputBuffer,
				0.0f
			);
			QueueCombo(context, time, inputStart, windowEnd);
			if (time < transitionTime) {
				return;
			}

			if (BeginEndHold(context, transitionTime)) return;
			FinishCombo(context);
		}

		void Exit(StateContext& context) override {
			if (weaponAttackFailed_) return;
			if (runnerAttack_) {
				context.StopAttack();
				runnerAttack_ = false;
				return;
			}
			context.SetEntityActive(activeHitBox_, false);
			context.SetEntityActive(context.GetEntityParameter("HitBox"), false);
			activeHitBox_ = nullptr;
		}

	private:
		void CollectSkippedHitWindows(StateContext& context, std::vector<SceneSkippedAttackWindow>& skipped) const override {
			if (runnerAttack_ || weaponAttackFailed_ || endHold_) return;
			const float previous = previousLegacyHitSample_.value_or(0.0f);
			const float current = context.GetStateTime();
			if (!std::isfinite(current) || current <= previous) return;
			const auto* fallback = context.GetEntityParameter("HitBox");
			const auto add = [&](SceneAttackHitWindow window, uint32_t index) {
				if (!std::isfinite(window.startTime) || !std::isfinite(window.endTime) ||
					window.startTime < previous || window.startTime < 0.0f || window.endTime > current ||
					window.endTime <= window.startTime || (previousLegacyHitSample_ && window.startTime == previous)) return;
				const auto* box = context.ResolveEntityReference(window.hitBoxEntityId, window.hitBoxEntityName);
				if (!box) box = fallback;
				if (!box) return;
				skipped.push_back({context.GetEntity().id, box->id, 0, index, window.startTime - previous, std::move(window)});
			};
			if (hasAttackDefinition_ && !attackDefinition_.hitWindows.empty()) {
				for (size_t i = 0; i < attackDefinition_.hitWindows.size(); ++i) {
					auto window = attackDefinition_.hitWindows[i];
					// 旧ActionのPayloadはWindow値。形状キーはこのActionで適用していない。
					window.payloadSource = "LegacyAction";
					window.geometryTrack.keys.clear();
					window.overrideHitBoxHalfSize = false;
					add(std::move(window), static_cast<uint32_t>(i));
				}
			} else if (fallback && !context.GetBool("AnimateHitBox", false)) {
				SceneAttackHitWindow window{};
				window.startTime = hasAttackDefinition_ ? attackDefinition_.windup : (std::max)(context.GetFloat("Windup", 0.15f), 0.0f);
				window.endTime = window.startTime + (hasAttackDefinition_ ? attackDefinition_.activeTime : (std::max)(context.GetFloat("ActiveTime", 0.2f), 0.0f));
				window.hitBoxEntityId = fallback->id;
				add(std::move(window), 0);
			}
		}

		struct EndHold {
			std::string input;
			std::string target;
			float remaining;
			bool released = false;
		};

		bool BeginEndHold(StateContext& context, float endTime) {
			if (provisionalInput_.empty() || !comboQueued_ || conditional_ || !context.AcceptsGameplayInput()) return false;
			const auto held = heldStarts_.find(provisionalInput_);
			if (held == heldStarts_.end() || held->second != provisionalTime_) return false;
			const std::unordered_map<std::string, float> press{*held};
			float remaining = 0.0f;
			auto target = context.SelectComboBranch(&press, endTime, &remaining);
			if (target.empty()) return false;
			if (remaining <= 0.0f) {
				reservedState_ = std::move(target);
				conditional_ = true;
				return false;
			}

			// 攻撃時刻は既存の終了点で止める。ここから先は分岐の残時間だけを扱う。
			if (runnerAttack_ && !context.IsAttackFinished()) context.StopAttack();
			if (!runnerAttack_) {
				context.SetEntityActive(activeHitBox_, false);
				context.SetEntityActive(context.GetEntityParameter("HitBox"), false);
				activeHitBox_ = nullptr;
			}
			PlayReturnPrefabAnimation(context);
			endHold_ = EndHold{provisionalInput_, std::move(target), remaining};
			return true;
		}

		void UpdateEndHold(StateContext& context, float deltaTime) {
			if (context.IsGuardHeld() || !context.AcceptsGameplayInput()) {
				SuspendComboInput(true);
			} else {
				// 新しい押下は受付外。停止中に観測した解放も短押しとして扱う。
				const bool released = endHold_->released || !context.IsInputDown(endHold_->input) ||
					context.IsInputTriggered(endHold_->input);
				if (!released) {
					endHold_->remaining -= deltaTime;
					if (endHold_->remaining > 0.0f) return;
					if (context.CanEnterComboBranch(endHold_->target)) {
						reservedState_ = endHold_->target;
						conditional_ = true;
					}
				}
				endHold_.reset();
			}
			FinishCombo(context);
		}

		void FinishCombo(StateContext& context) {
			if (ConsumeCombo(context)) return;
			// 次段がなければIdle Clipへ戻す。次段は現在Poseから直接Cross Fadeする。
			PlayReturnPrefabAnimation(context);
			context.RequestState(context.GetString("ReturnState", "Idle"));
		}

		void SuspendComboInput(bool discard) override {
			if (!hasHolds_) return;
			if (discard) {
				DiscardComboReservation();
			} else {
				std::erase_if(heldStarts_, [](const auto& row) { return !ComboButtonDown(row.first); });
				if (endHold_ && !ComboButtonDown(endHold_->input)) endHold_->released = true;
			}
		}

		void DiscardComboReservation() override {
			heldStarts_.clear();
			comboQueued_ = conditional_ = holdReserved_ = false;
			reservedState_.clear();
			provisionalInput_.clear();
			if (endHold_) endHold_->released = true;
		}

		void QueueCombo(StateContext& context, float time, float start, float end) {
			if (context.IsGuardHeld()) {
				comboQueued_ = conditional_ = false;
				reservedState_.clear();
				heldStarts_.clear();
				holdReserved_ = false;
				return;
			}
			if (hasHolds_ && !context.AcceptsGameplayInput()) {
				SuspendComboInput(true);
				return;
			}
			if (hasHolds_ && !holdReserved_) context.TrackComboHolds(heldStarts_, time);
			if (time < start || holdReserved_) return;
			if (!heldStarts_.empty()) {
				// 一更新で受付終端を越えても、終端までに成立した連続保持を拾う。
				const auto hold = context.SelectComboBranch(&heldStarts_, (std::min)(time, end));
				if (!hold.empty()) {
					reservedState_ = hold;
					comboQueued_ = conditional_ = holdReserved_ = true;
					return;
				}
			}
			if (comboQueued_ || time > end) return;
			if (context.HasComboBranches()) {
				reservedState_ = context.SelectComboBranch();
				conditional_ = !reservedState_.empty();
				if (conditional_) {
					comboQueued_ = true;
					return;
				}
			}
			const auto next = context.NextAttackState();
			if (next.empty() || !context.IsInputTriggered(GetAttackInput(context))) return;
			comboQueued_ = true;
			// 行がない旧データだけは、従来どおり遷移時のNextStateを参照する。
			if (context.HasComboBranches()) reservedState_ = next;
			const auto input = SceneComboBranches::CanonicalInput(GetAttackInput(context));
			const auto held = heldStarts_.find(input);
			if (held != heldStarts_.end() && held->second == time) {
				provisionalInput_ = input;
				provisionalTime_ = time;
			}
		}

		bool ConsumeCombo(StateContext& context) {
			if (!comboQueued_) return false;
			comboQueued_ = false;
			const auto next = reservedState_.empty() ? context.NextAttackState() : reservedState_;
			if (next.empty()) return false;
			if (context.UsesPickupWeapon() ? !context.CanEnterEquippedAttack(next) :
				(conditional_ && !context.CanEnterComboBranch(next))) return false;
			context.RequestState(next);
			return true;
		}

		std::string reservedState_;
		std::string provisionalInput_;
		float provisionalTime_ = 0.0f;
		std::optional<EndHold> endHold_;
		std::unordered_map<std::string, float> heldStarts_;
		bool hasHolds_ = false, holdReserved_ = false;
		bool conditional_ = false;
		bool comboQueued_ = false;
		bool runnerAttack_ = false;
		bool weaponAttackFailed_ = false;
		bool hasAttackDefinition_ = false;
		SceneAttackDefinition attackDefinition_{};
		SceneAttackRecoveryTiming recoveryTiming_{};
		int activeHitWindowIndex_ = -1;
		std::optional<float> previousLegacyHitSample_;
		SceneEntity* activeHitBox_ = nullptr;
		float lastMotionAmount_ = 0.0f;
		Vector3 forward_{ 0.0f, 0.0f, 1.0f };
		Vector3 right_{ 1.0f, 0.0f, 0.0f };
	};

	class BuiltinReactionAnimationState final : public IEntityStateAction {
	public:
		void Enter(StateContext& context) override {
			context.StopHorizontalMovement();
			Play(context, "Animation", "Hit");
		}

		void Update(StateContext& context, float) override {
			context.StopHorizontalMovement();
			const float duration = (std::max)(
				context.GetFloat("Duration", 0.2f),
				0.0f
			);
			if (context.GetStateTime() < duration) {
				return;
			}
			Play(context, "ReturnAnimation", "Idle");
			context.RequestState(context.GetString("ReturnState", "Idle"));
		}

	private:
		static void Play(
			StateContext& context,
			const char* parameter,
			const char* fallback
		) {
			const std::string animation = context.GetString(parameter, fallback);
			if (animation.empty()) {
				return;
			}
			if (SceneEntity* target = context.GetEntityParameter("AnimationTarget")) {
				context.PlayPrefabAnimation(
					target,
					animation,
					true,
					(std::max)(context.GetFloat("AnimationBlend", 0.05f), 0.0f)
				);
			} else {
				context.PlayAnimation(animation, true);
			}
		}
	};

	class BuiltinSpinLoopAttackState final : public IEntityStateAction {
	public:
		void DiscardComboReservation() override { followupDiscarded_ = true; }
		void Enter(StateContext& context) override {
			SceneEntity* target = context.GetEntityParameter("AnimationTarget");
			started_ = target && context.StartAttack(
				target, context.GetString("AttackName", "SpinLoop")
			);
		}
		void Update(StateContext& context, float) override {
			context.StopHorizontalMovement();
			if (context.IsFinishingBrokenWeaponAttack()) {
				if (context.IsAttackFinished()) context.RequestState(context.GetString("ReturnState", "Idle"));
				return;
			}
			if (!started_) {
				context.RequestState(context.UsesPickupWeapon() ? context.GetString("ReturnState", "Idle") :
					context.GetString("FailureState", "SpinFinish"));
				return;
			}
			const bool held = context.IsInputDown(
				context.GetString("Input", "MouseLeft")
			);
			if (context.IsGuardHeld() || context.IsInputHitStunned() || followupDiscarded_) {
				context.SetAttackLoopRequested(false);
				if (context.IsAttackFinished()) context.RequestState(context.GetString("ReturnState", "Idle"));
				return;
			}
			context.SetAttackLoopRequested(held);
			if (!held || context.IsAttackFinished()) {
				const auto next = context.GetString("FinishState", "SpinFinish");
				if (!context.UsesPickupWeapon() || context.CanEnterEquippedAttack(next)) context.RequestState(next);
				else if (context.IsAttackFinished()) context.RequestState(context.GetString("ReturnState", "Idle"));
			}
		}
		void Exit(StateContext& context) override { context.StopAttack(); }
	private:
		bool started_ = false;
		bool followupDiscarded_ = false;
	};

	class BuiltinSpinStartAttackState final : public IEntityStateAction {
	public:
		void DiscardComboReservation() override { followupDiscarded_ = true; }
		void Enter(StateContext& context) override {
			SceneEntity* target = context.GetEntityParameter("AnimationTarget");
			started_ = target && context.StartAttack(
				target, context.GetString("AttackName", "SpinStart")
			);
		}
		void Update(StateContext& context, float) override {
			context.StopHorizontalMovement();
			if (!started_) {
				context.RequestState(context.GetString("FailureState", "Idle"));
				return;
			}
			if (!context.IsAttackFinished()) {
				return;
			}
			if (context.IsGuardHeld() || context.IsInputHitStunned() || followupDiscarded_) {
				context.StopAttack();
				context.RequestState(context.GetString("ReturnState", "Idle"));
				return;
			}
			const bool held = context.IsInputDown(
				context.GetString("Input", "MouseLeft")
			);
			const auto next = context.GetString(
				held ? "LoopState" : "FinishState",
				held ? "SpinLoop" : "SpinFinish"
			);
			context.RequestState(!context.UsesPickupWeapon() || context.CanEnterEquippedAttack(next)
				? next : context.GetString("ReturnState", "Idle"));
		}
	private:
		bool started_ = false;
		bool followupDiscarded_ = false;
	};

	class BuiltinDeathAnimationState final : public IEntityStateAction {
	public:
		void Enter(StateContext& context) override {
			context.StopHorizontalMovement();
			const std::string animation = context.GetString("Animation", "Dead");
			if (animation.empty()) {
				return;
			}
			if (SceneEntity* target = context.GetEntityParameter("AnimationTarget")) {
				context.PlayPrefabAnimation(
					target,
					animation,
					true,
					(std::max)(context.GetFloat("AnimationBlend", 0.05f), 0.0f)
				);
			} else {
				context.PlayAnimation(animation, true);
			}
		}

		void Update(StateContext& context, float) override {
			context.StopHorizontalMovement();
		}
	};

	void RegisterBuiltinStates() {
		EntityStateRegistry& registry = EntityStateRegistry::GetInstance();
		if (!registry.Contains("Builtin.Idle")) {
			registry.Register<BuiltinIdleState>("Builtin.Idle");
		}
		if (!registry.Contains("Builtin.Move")) {
			registry.Register<BuiltinMoveState>("Builtin.Move");
		}
		if (!registry.Contains("Builtin.MeleeAttack")) {
			registry.Register<BuiltinMeleeAttackState>("Builtin.MeleeAttack");
		}
		if (!registry.Contains("Builtin.MeleeComboAttack")) {
			registry.Register<BuiltinMeleeComboAttackState>(
				"Builtin.MeleeComboAttack"
			);
		}
		if (!registry.Contains("Builtin.ReactionAnimation")) {
			registry.Register<BuiltinReactionAnimationState>(
				"Builtin.ReactionAnimation"
			);
		}
		if (!registry.Contains("Builtin.SpinLoopAttack")) {
			registry.Register<BuiltinSpinLoopAttackState>("Builtin.SpinLoopAttack");
		}
		if (!registry.Contains("Builtin.SpinStartAttack")) {
			registry.Register<BuiltinSpinStartAttackState>("Builtin.SpinStartAttack");
		}
		if (!registry.Contains("Builtin.DeathAnimation")) {
			registry.Register<BuiltinDeathAnimationState>(
				"Builtin.DeathAnimation"
			);
		}
	}
}

StateContext::StateContext(
	SceneDocument& document,
	SceneEntity& entity,
	Object3d* object,
	PhysicsBody* body,
	SceneAttackRunnerSystem& attackRunnerSystem,
	ScenePrefabAnimationSystem& prefabAnimationSystem,
	const SceneStateDefinition& state,
	float stateTime,
	std::string& requestedState,
	bool acceptGameplayInput,
	const SceneRunUpgradeModifiers& upgrades,
	SceneParticleMovementObservation* movement
) :
	document_(document),
	entity_(entity),
	object_(object),
	body_(body),
	attackRunnerSystem_(attackRunnerSystem),
	prefabAnimationSystem_(prefabAnimationSystem),
	state_(state),
	stateTime_(stateTime),
	requestedState_(requestedState),
	acceptGameplayInput_(acceptGameplayInput),
	upgrades_(upgrades),
	movement_(movement) {}

SceneEntity& StateContext::GetEntity() const { return entity_; }
#if defined(DEVELOPMENT)
uint64_t StateContext::GetDocumentGenerationForTrace() const { return document_.GetContentGeneration(); }
#endif

float StateContext::GetFloat(const std::string& name, float fallback) const {
	const SceneStateParameter* parameter = FindParameter(state_, name);
	return parameter ? parameter->floatValue : fallback;
}

int StateContext::GetInt(const std::string& name, int fallback) const {
	const SceneStateParameter* parameter = FindParameter(state_, name);
	return parameter ? parameter->intValue : fallback;
}

bool StateContext::GetBool(const std::string& name, bool fallback) const {
	const SceneStateParameter* parameter = FindParameter(state_, name);
	return parameter ? parameter->boolValue : fallback;
}

std::string StateContext::GetString(
	const std::string& name,
	const std::string& fallback
) const {
	const SceneStateParameter* parameter = FindParameter(state_, name);
	return parameter ? parameter->stringValue : fallback;
}

SceneEntity* StateContext::GetEntityParameter(const std::string& name) const {
	if (usesWeaponPickup_ && name == "AnimationTarget" && IsWeaponAttackAction(state_.actionId))
		return document_.FindEntity(equippedWeaponId_);
	const SceneStateParameter* parameter = FindParameter(state_, name);
	if (!parameter) {
		return nullptr;
	}
	return ResolveEntityReference(parameter->entityId, parameter->entityName);
}

SceneEntity* StateContext::ResolveEntityReference(
	uint64_t entityId,
	const std::string& entityName
) const {
	if (entityId != 0) {
		if (SceneEntity* entity = document_.FindEntity(entityId)) {
			return entity;
		}
	}
	return entityName.empty()
		? nullptr
		: document_.FindEntityByName(entityName);
}

bool StateContext::IsKeyDown(const std::string& keyName) const {
	if (!acceptGameplayInput_) return false;
	Input* input = Input::GetInstance();
	const BYTE key = ResolveKey(keyName);
	return input && key != 0 && input->PushKey(key);
}

bool StateContext::IsKeyTriggered(const std::string& keyName) const {
	if (!acceptGameplayInput_) return false;
	Input* input = Input::GetInstance();
	const BYTE key = ResolveKey(keyName);
	return input && key != 0 && input->TriggerKey(key);
}

bool StateContext::IsInputDown(const std::string& inputName) const {
	if (guardOwnsRight_ && SceneComboBranches::CanonicalInput(inputName) == "Mouse Right") return false;
	if (!acceptGameplayInput_) return false;
	Input* input = Input::GetInstance();
	if (!input) {
		return false;
	}
	Input::MouseButton mouseButton{};
	if (ResolveMouseButton(inputName, mouseButton)) {
		return input->PushMouse(mouseButton);
	}
	const BYTE key = ResolveKey(inputName);
	return key != 0 && input->PushKey(key);
}

bool StateContext::IsInputTriggered(const std::string& inputName) const {
	if (guardOwnsRight_ && SceneComboBranches::CanonicalInput(inputName) == "Mouse Right") return false;
	if (!acceptGameplayInput_) return false;
	Input* input = Input::GetInstance();
	if (!input) {
		return false;
	}
	Input::MouseButton mouseButton{};
	if (ResolveMouseButton(inputName, mouseButton)) {
		return input->TriggerMouse(mouseButton);
	}
	const BYTE key = ResolveKey(inputName);
	return key != 0 && input->TriggerKey(key);
}

bool StateContext::HasMoveInput() const {
	if (!acceptGameplayInput_) return false;
	Input* input = Input::GetInstance();
	return input && (
		input->PushKey(DIK_W) || input->PushKey(DIK_A) ||
		input->PushKey(DIK_S) || input->PushKey(DIK_D)
	);
}

std::string StateContext::NextAttackState() const {
	if (attackRunnerSystem_.IsSpearAction(entity_.id, document_.GetContentGeneration())) {
		if (state_.name == "Attack2") return "Attack3";
	}
	return GetString("NextState");
}

bool StateContext::HasComboBranches() const {
	if (attackRunnerSystem_.IsSpearAction(entity_.id, document_.GetContentGeneration())) return false;
	return realPlayer_ && !state_.comboBranches.empty();
}

bool StateContext::CanEnterComboBranch(const std::string& target) const {
	if (usesWeaponPickup_) return realPlayer_ && CanEnterEquippedAttack(target);
	return realPlayer_ && !SceneComboBranches::ResolveAttackName(document_, entity_, state_, target).empty();
}

bool StateContext::CanEnterEquippedAttack(const std::string& target) const {
	if (!usesWeaponPickup_ || finishBrokenWeapon_) return false;
	if (attackRunnerSystem_.IsSpearAction(entity_.id, document_.GetContentGeneration()) &&
		!attackRunnerSystem_.CanContinueSpear(entity_.id, equippedWeaponId_, document_.GetContentGeneration(), target)) return false;
	const auto* machine = SceneEntityQuery::FindEnabledComponent(entity_, "StateMachine");
	const auto* state = machine ? FindState(*machine, target) : nullptr;
	return state && IsWeaponAttackAction(state->actionId) && state->actionId != "Builtin.MeleeAttack" &&
		SceneAttackRunnerSystem::CanStartEquippedAttack(document_, equippedWeaponId_, WeaponAttackName(*state));
}

bool StateContext::HasComboHolds() const {
	return HasComboBranches() && std::any_of(state_.comboBranches.begin(), state_.comboBranches.end(),
		[](const auto& row) { return row.triggerMode == "Hold"; });
}

void StateContext::TrackComboHolds(std::unordered_map<std::string, float>& pressedAt, float attackTime, bool entering) const {
	std::erase_if(pressedAt, [&](const auto& row) { return !IsInputDown(row.first); });
	for (const auto& row : state_.comboBranches) {
		if (row.triggerMode != "Hold" || !IsInputTriggered(row.input) || !IsInputDown(row.input)) continue;
		const auto input = SceneComboBranches::CanonicalInput(row.input);
		if (!entering || (!input.empty() && input == comboEntryInput_)) pressedAt[input] = attackTime;
	}
}

std::string StateContext::SelectComboBranch(const std::unordered_map<std::string, float>* pressedAt,
	float holdSampleTime, float* pendingSeconds) const {
	if (!HasComboBranches() || !acceptGameplayInput_) return {};
	const auto& world = object_->GetWorldMatrix();
	Vector3 forward{world.m[2][0], 0.0f, world.m[2][2]};
	if (const auto before = attackRunnerSystem_.GetComboForward(entity_.id, document_.GetContentGeneration()))
		forward = *before;
	std::string direction;
	if (Math::Length(forward) > 0.0001f) {
		forward = Math::Normalize(forward);
		const float z = playerMoveInput_.x * forward.x + playerMoveInput_.z * forward.z;
		const float x = playerMoveInput_.x * forward.z - playerMoveInput_.z * forward.x;
		if (std::isfinite(x) && std::isfinite(z) && (std::max)(std::abs(x), std::abs(z)) > 0.0001f)
			direction = std::abs(z) >= std::abs(x) ? (z >= 0 ? "Forward" : "Back") : (x >= 0 ? "Right" : "Left");
	}
	// 同順位の異なる遷移先は競合。低順位のAnyへ落とさず、通常派生へ委ねる。
	for (const std::string& match : {direction, std::string("Any")}) {
		if (match.empty()) continue;
		std::string selected;
		float selectedRemaining = 0.0f;
		for (size_t i = 0; i < state_.comboBranches.size(); ++i) {
			const auto& row = state_.comboBranches[i];
			if (row.direction != match || row.triggerMode != (pressedAt ? "Hold" : "Press")) continue;
			float remaining = 0.0f;
			if (pressedAt) {
				const auto held = pressedAt->find(SceneComboBranches::CanonicalInput(row.input));
				if (held == pressedAt->end()) continue;
				remaining = row.holdSeconds - (holdSampleTime - held->second);
				if (!pendingSeconds && remaining > 0.0f) continue;
			} else if (!IsInputTriggered(row.input)) continue;
			if (!SceneComboBranches::RowIssue(document_, entity_, state_, i).empty()) continue;
			if (!selected.empty() && selected != row.nextState) return {};
			selected = row.nextState;
			selectedRemaining = remaining;
		}
		if (!selected.empty()) {
			if (pendingSeconds) *pendingSeconds = selectedRemaining;
			return selected;
		}
	}
	return {};
}

void StateContext::SetHorizontalVelocity(float x, float z, HorizontalMotionSource source) {
	if (body_) {
		body_->velocity.x = x;
		body_->velocity.z = z;
		if (movement_) {
			if (source == HorizontalMotionSource::Locomotion) movement_->voluntaryVelocity[body_] = {x, 0.0f, z};
			else movement_->voluntaryVelocity.erase(body_);
		}
	}
}

void StateContext::StopHorizontalMovement() {
	SetHorizontalVelocity(0.0f, 0.0f);
}

void StateContext::SetEntityActive(SceneEntity* entity, bool active) {
	if (entity) {
		entity->active = active;
	}
}

bool StateContext::PlayAnimation(const std::string& clipName, bool restart) {
	if (object_) {
		for (size_t index = 0; index < object_->GetAnimationClipCount(); ++index) {
			if (object_->GetAnimationClipName(index) == clipName) {
				return object_->PlayAnimation(index, 0.1f, restart);
			}
		}
	}
	return prefabAnimationSystem_.Play(
		document_, entity_.id, clipName, restart
	);
}

bool StateContext::PlayPrefabAnimation(
	SceneEntity* target,
	const std::string& clipName,
	bool restart,
	float transitionDuration
) {
	return target && prefabAnimationSystem_.Play(
		document_, target->id, clipName, restart, transitionDuration
	);
}

bool StateContext::StartAttack(
	SceneEntity* attackSetEntity,
	const std::string& attackName
) {
	if (usesWeaponPickup_ && (finishBrokenWeapon_ || !attackSetEntity ||
		attackSetEntity->id != equippedWeaponId_ ||
		!SceneEntityQuery::IsEntityActiveInHierarchy(document_, *attackSetEntity))) return false;
	return attackSetEntity && attackRunnerSystem_.Start(
		document_, entity_.id, attackSetEntity->id, attackName, upgrades_, usesWeaponPickup_
	);
}

void StateContext::StopAttack() {
	if (preserveAttackOnExit_) return;
	if (attackRunnerSystem_.IsSpearAction(entity_.id, document_.GetContentGeneration())) {
		if (!attackRunnerSystem_.IsFinished(entity_.id)) PlayReturnPrefabAnimation(*this);
	} else if (usesWeaponPickup_ && !finishBrokenWeapon_ && attackRunnerSystem_.GetExecutionId(entity_.id)) {
		auto* weapon = GetEntityParameter("AnimationTarget");
		const auto* pickup = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "PickupWeapon") : nullptr;
		if (pickup && AnimatesEquippedWeaponScale(*this, *weapon) && PlayReturnPrefabAnimation(*this)) {
			// 戻りClipにScaleキーがない場合も、拡大はこの攻撃の外へ持ち越さない。
			weapon->transform.scale = pickup->pickupWeaponMountScale;
		}
	}
	attackRunnerSystem_.Stop(document_, entity_.id);
}

bool StateContext::IsAttackFinished() const {
	return attackRunnerSystem_.IsFinished(entity_.id);
}

bool StateContext::TryQueueSwordDive(const std::string& attackInput) {
	if (!realPlayer_ || !usesWeaponPickup_ || finishBrokenWeapon_ || !AcceptsGameplayInput() ||
		!IsInputTriggered(attackInput)) return false;
	const auto next = attackRunnerSystem_.QueueSwordDive(entity_.id, document_.GetContentGeneration());
	if (next.empty()) return false;
	RequestState(next);
	return true;
}

float StateContext::GetAttackTime() const {
	return attackRunnerSystem_.GetTime(entity_.id);
}

float StateContext::GetAttackDuration() const {
	return attackRunnerSystem_.GetDuration(entity_.id);
}

float StateContext::GetRecoveryMultiplier() const {
	return upgrades_.ForOwner(entity_.id).recovery;
}

float StateContext::GetAttackTimeParameter(const std::string& name, float fallback,
	const SceneAttackRecoveryTiming* legacyTiming) const {
	if (name == "ComboTransitionTime" && attackRunnerSystem_.IsSpearAction(entity_.id, document_.GetContentGeneration())) return GetAttackDuration();
	const auto* parameter = FindParameter(state_, name);
	if (!parameter) return fallback;
	return legacyTiming ? legacyTiming->MapTime(parameter->floatValue)
		: attackRunnerSystem_.MapRecoveryTime(entity_.id, parameter->floatValue);
}

void StateContext::SetAttackLoopRequested(bool requested) {
	attackRunnerSystem_.SetLoopRequested(entity_.id, requested);
}

void StateContext::RequestState(const std::string& stateName) {
	if (!stateName.empty()) {
		requestedState_ = stateName;
	}
}

EntityStateRegistry& EntityStateRegistry::GetInstance() {
	static EntityStateRegistry instance;
	return instance;
}

void EntityStateRegistry::Register(const std::string& actionId, Factory factory) {
	if (!actionId.empty() && factory) {
		factories_[actionId] = std::move(factory);
	}
}

bool EntityStateRegistry::Contains(const std::string& actionId) const {
	return factories_.contains(actionId);
}

std::unique_ptr<IEntityStateAction> EntityStateRegistry::Create(
	const std::string& actionId
) const {
	const auto found = factories_.find(actionId);
	return found == factories_.end() ? nullptr : found->second();
}

SceneStateMachineSystem::SceneStateMachineSystem() {
	RegisterBuiltinStates();
}

void SceneStateMachineSystem::Update(
	SceneDocument& document,
	const std::vector<SceneRuntimeObjectBinding>& bindings,
	Player* player,
	SceneAttackRunnerSystem& attackRunnerSystem,
	ScenePrefabAnimationSystem& prefabAnimationSystem,
	float deltaTime,
	const std::unordered_set<uint64_t>& blockedEntityIds,
	bool acceptGameplayInput,
	const SceneRunUpgradeModifiers& upgrades,
	SceneParticleMovementObservation* movement,
	uint64_t inputHitStunnedOwner
) {
	auto findBinding = [&](uint64_t entityId) -> const SceneRuntimeObjectBinding* {
		const auto found = std::find_if(
			bindings.begin(), bindings.end(),
			[entityId](const SceneRuntimeObjectBinding& binding) {
				return binding.entity && binding.entity->id == entityId;
			}
		);
		return found == bindings.end() ? nullptr : &*found;
	};
	auto makeContext = [&] (
		SceneEntity& entity,
		const SceneStateDefinition& state,
		float stateTime,
		std::string& requestedState
	) {
		const SceneRuntimeObjectBinding* binding = findBinding(entity.id);
		Object3d* object = binding ? binding->object : nullptr;
		PhysicsBody* body = binding ? binding->body : nullptr;
		if (player && object && player->GetObject() == object) {
			body = &player->GetPhysicsBody();
		}
		StateContext context(
			document, entity, object, body, attackRunnerSystem, prefabAnimationSystem,
			state, stateTime, requestedState, acceptGameplayInput, upgrades, movement
		);
		context.realPlayer_ = player && object && player->GetObject() == object;
		context.usesWeaponPickup_ = entity.id == weaponOwner_;
		context.equippedWeaponId_ = context.usesWeaponPickup_ ? equippedWeapon_ : 0;
		context.finishBrokenWeapon_ = context.usesWeaponPickup_ && breakingWeapon_;
		context.guardOwnsRight_ = context.realPlayer_ && guardOwner_ == entity.id;
		context.guardHeld_ = context.guardOwnsRight_ && guardHeld_;
		context.inputHitStunned_ = entity.id == inputHitStunnedOwner;
		if (context.guardHeld_ || context.inputHitStunned_) context.acceptGameplayInput_ = false;
		if (context.realPlayer_) context.playerMoveInput_ = player->GetMoveInputDirection();
		return context;
	};
	auto transition = [&] (
		SceneEntity& entity,
		const SceneComponent& machine,
		Runtime& runtime,
		const std::string& nextState,
		bool fromAction = false, bool fromDeferred = false
	) {
		const SceneStateDefinition* next = FindState(machine, nextState);
		if (!next || next->name == runtime.currentState) {
			return;
		}
		if (entity.id == inputHitStunnedOwner && IsWeaponAttackAction(next->actionId)) return;
		if (entity.id == weaponOwner_) {
			// 終端をまたいだ判定もCombatへ渡してから、Runtime側で破壊と状態リセットを行う。
			if (breakingWeapon_ && fromAction && attackRunnerSystem.GetExecutionId(entity.id)) return;
			// 低fpsで終端と命中を同時に越えた場合も、この段のCombat/耐久処理までは実行IDを保つ。
			if (fromAction && attackRunnerSystem.IsSpearAction(entity.id, document.GetContentGeneration()) &&
				attackRunnerSystem.IsFinished(entity.id)) {
				deferredWeaponFollowup_ = nextState;
				return;
			}
			if (IsWeaponAttackAction(next->actionId)) {
				const auto name = WeaponAttackName(*next);
				if (breakingWeapon_ || next->actionId == "Builtin.MeleeAttack" ||
					!SceneAttackRunnerSystem::CanStartEquippedAttack(document, equippedWeapon_, name)) return;
				const bool needsSwordAnchor = attackRunnerSystem.CanCarrySwordBackflipAnchor(
					entity.id, equippedWeapon_, document.GetContentGeneration(), name);
				const bool swordDive = attackRunnerSystem.CanCarrySwordDive(entity.id, equippedWeapon_,
					document.GetContentGeneration(), name);
				const auto* weapon = document.FindEntity(equippedWeapon_);
				const auto* set = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "AttackSet") : nullptr;
				if (set && set->attackSetSwordBackflip.enabled && name == set->attackSetSwordBackflip.diveAttackName &&
					(!swordDive || !acceptGameplayInput || guardHeld_ || !(fromAction || fromDeferred))) return;
				if (fromAction && (deferWeaponFollowup_ || needsSwordAnchor || swordDive) && attackRunnerSystem.GetExecutionId(entity.id)) {
					deferredWeaponFollowup_ = nextState;
					return;
				}
			}
		}
		std::string ignoredRequest;
		std::string comboEntryInput;
		if (runtime.action) {
			if (const SceneStateDefinition* current =
				FindState(machine, runtime.currentState)) {
				StateContext context = makeContext(
					entity, *current, runtime.stateTime, ignoredRequest
				);
				if (fromAction && (current->actionId == "Builtin.Idle" || current->actionId == "Builtin.Move")) {
					const auto input = GetAttackInput(context);
					if (context.IsInputTriggered(input) && context.GetString("AttackState") == nextState)
						comboEntryInput = SceneComboBranches::CanonicalInput(input);
				}
				if (entity.id == weaponOwner_ && IsWeaponAttackAction(next->actionId)) {
					const auto attack = WeaponAttackName(*next);
					context.preserveAttackOnExit_ =
						attackRunnerSystem.CanContinueSpear(entity.id, equippedWeapon_, document.GetContentGeneration(), attack) ||
						((fromAction || fromDeferred) &&
							(attackRunnerSystem.CanCarrySwordBackflipAnchor(entity.id, equippedWeapon_, document.GetContentGeneration(), attack) ||
							 attackRunnerSystem.CanCarrySwordDive(entity.id, equippedWeapon_, document.GetContentGeneration(), attack)));
				}
				runtime.action->Exit(context);
			}
		}
		runtime.currentState = next->name;
		runtime.stateTime = 0.0f;
		runtime.action = EntityStateRegistry::GetInstance().Create(next->actionId);
		runtime.initialized = true;
		if (runtime.action) {
			StateContext context = makeContext(
				entity, *next, 0.0f, ignoredRequest
			);
			context.comboEntryInput_ = std::move(comboEntryInput);
			runtime.action->Enter(context);
		}
	};

	std::unordered_set<uint64_t> requiredEntities;
	for (SceneEntity& entity : document.GetEntities()) {
		const SceneComponent* machine =
			SceneEntityQuery::FindComponent(entity, "StateMachine");
		if (!machine) {
			continue;
		}
		requiredEntities.insert(entity.id);
		if (blockedEntityIds.contains(entity.id)) continue;
		Runtime& runtime = runtimes_[entity.id];
		const bool active = machine->enabled &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, entity);
		if (!active) {
			if (machine->stateMachineResetOnDisable) {
				if (runtime.action) {
					if (const SceneStateDefinition* current =
						FindState(*machine, runtime.currentState)) {
						std::string ignoredRequest;
						StateContext context = makeContext(
							entity,
							*current,
							runtime.stateTime,
							ignoredRequest
						);
						runtime.action->Exit(context);
					}
				}
				runtime = {};
			}
			continue;
		}
		if (!runtime.initialized) {
			const std::string initial = machine->stateMachineInitialState.empty() &&
				!machine->stateMachineStates.empty()
				? machine->stateMachineStates.front().name
				: machine->stateMachineInitialState;
			transition(entity, *machine, runtime, initial);
		}
		if (const auto external = externalRequests_.find(entity.id);
			external != externalRequests_.end()) {
			if (entity.id == weaponOwner_) deferredWeaponFollowup_.clear();
			transition(entity, *machine, runtime, external->second);
			externalRequests_.erase(external);
		} else if (entity.id == weaponOwner_ && !deferredWeaponFollowup_.empty()) {
			// 前回Combatの耐久消費確認を経た派生だけを開始する。
			const auto deferred = std::exchange(deferredWeaponFollowup_, std::string{});
			transition(entity, *machine, runtime, deferred, false, true);
		}
		const SceneStateDefinition* current =
			FindState(*machine, runtime.currentState);
		if (!current) {
			continue;
		}
		std::string requestedState;
		if (runtime.action) {
			StateContext context = makeContext(
				entity, *current, runtime.stateTime, requestedState
			);
			runtime.action->Update(context, deltaTime);
		}
		runtime.stateTime += (std::max)(deltaTime, 0.0f);
		if (!requestedState.empty()) {
			transition(entity, *machine, runtime, requestedState, true);
		}
	}

	for (auto iterator = runtimes_.begin(); iterator != runtimes_.end();) {
		if (!requiredEntities.contains(iterator->first)) {
			iterator = runtimes_.erase(iterator);
		} else {
			++iterator;
		}
	}
}

bool SceneStateMachineSystem::RequestState(
	uint64_t entityId,
	const std::string& stateName
) {
	if (entityId == 0 || stateName.empty()) {
		return false;
	}
	externalRequests_[entityId] = stateName;
	return true;
}

bool SceneStateMachineSystem::HasPendingTransition(uint64_t entityId) const {
	const auto requested = externalRequests_.find(entityId);
	const auto* current = GetCurrentState(entityId);
	return requested != externalRequests_.end() && (!current || requested->second != *current);
}

void SceneStateMachineSystem::CollectLegacySkippedHitWindows(SceneDocument& document, SceneAttackRunnerSystem& attacks,
	ScenePrefabAnimationSystem& animations, const std::unordered_set<uint64_t>& blocked,
	std::vector<SceneSkippedAttackWindow>& skipped) {
	for (const auto& [id, runtime] : runtimes_) {
		if (!runtime.action || blocked.contains(id) || HasPendingTransition(id)) continue;
		auto* entity = document.FindEntity(id);
		const auto* machine = entity ? SceneEntityQuery::FindEnabledComponent(*entity, "StateMachine") : nullptr;
		const auto* state = machine ? FindState(*machine, runtime.currentState) : nullptr;
		if (!state || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *entity)) continue;
		std::string ignored;
		StateContext context(document, *entity, nullptr, nullptr, attacks, animations, *state, runtime.stateTime,
			ignored, false, {}, nullptr);
		runtime.action->CollectSkippedHitWindows(context, skipped);
	}
}

void SceneStateMachineSystem::SuspendComboInput(bool discard) {
	for (auto& entry : runtimes_) if (entry.second.action) entry.second.action->SuspendComboInput(discard);
}

void SceneStateMachineSystem::DiscardComboReservation(uint64_t owner) {
	if (owner == weaponOwner_) deferredWeaponFollowup_.clear();
	const auto found = runtimes_.find(owner);
	if (found != runtimes_.end() && found->second.action) found->second.action->DiscardComboReservation();
}

const std::string* SceneStateMachineSystem::GetCurrentState(
	uint64_t entityId
) const {
	const auto found = runtimes_.find(entityId);
	return found == runtimes_.end() || !found->second.initialized
		? nullptr
		: &found->second.currentState;
}

void SceneStateMachineSystem::ResetEntity(uint64_t entityId) {
	if (entityId == weaponOwner_) deferredWeaponFollowup_.clear();
	runtimes_.erase(entityId);
	externalRequests_.erase(entityId);
}

bool SceneStateMachineSystem::OwnsLocomotionPose(const SceneDocument& document, uint64_t entityId) const {
	const auto* name = GetCurrentState(entityId);
	const auto* entity = document.FindEntity(entityId);
	const auto* machine = entity ? SceneEntityQuery::FindEnabledComponent(*entity, "StateMachine") : nullptr;
	const auto* state = name && machine ? FindState(*machine, *name) : nullptr;
	return state && state->actionId != "Builtin.Idle" && state->actionId != "Builtin.Move";
}

void SceneStateMachineSystem::Clear() {
	SetPickupWeapon(0, 0, false);
	runtimes_.clear();
	externalRequests_.clear();
}
