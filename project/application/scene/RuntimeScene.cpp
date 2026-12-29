// 役割: SceneDocumentと各Runtime Systemを連携し、更新と描画を実行する。
#include <new>
#include <stdexcept>
#include "RuntimeScene.h"

#include "../../engine/scene/SceneManager.h"
#include "../../engine/scene/SceneInstance.h"
#include "../../engine/scene/SceneExecutionContext.h"
#include "../../engine/scene/SceneDocument.h"
#include "../../engine/scene/SceneEntityQuery.h"
#include "../../engine/scene/SceneTransformResolver.h"
#include "../../engine/scene/SceneValidator.h"
#include "../../engine/scene/SceneUILayout.h"
#include "../../engine/scene/ScenePrefabAnimationEvaluator.h"
#include "../../engine/scene/SceneAttackHitGeometryEvaluator.h"
#include "../../engine/collision/OBBCollider.h"
#include "../../engine/collision/SphereCollider.h"
#include "../../engine/2d/TextureManager.h"
#include "../../engine/3d/SrvManager.h"
#include "../../engine/base/DirectXCommon.h"
#include "../../engine/effect/RaymarchVolumeRenderer.h"
#include "../../engine/utility/Logger.h"
#include "../../engine/io/Input.h"

#include "../../engine/3d/Camera.h"
#include "../../engine/3d/Model.h"
#include "../../engine/3d/ModelManager.h"
#include "../../engine/3d/Object3dCommon.h"
#include "../../engine/3d/Object3d.h"
#include "../../engine/math/Math.h"
#include "../../engine/math/Quaternion.h"
#include "../../engine/particle/ParticleManager.h"
#include "../player/Player.h"
#include <algorithm>
#include <array>
#include <utility>
#include <optional>
#include <numbers>
#include <cmath>
#include <functional>
#include <iterator>
#include <tuple>
#if defined(_DEBUG) || defined(DEVELOPMENT)
#include "../../engine/debug/DebugRenderer.h"
#endif
#include <limits>
#include <unordered_map>
#if defined(DEVELOPMENT)
#include <format>
#endif

namespace {
	constexpr float kNearbyCombatEnemyDistance = 24.0f;
	constexpr float kWeaponFlightLift = 0.25f;
	constexpr char kEnemyDirectionTexture[] = "resources/textures/ui/avenue_enemy_direction.png";
	void PrepareUpgradeHudAssets(const SceneDocument& document, SceneUIRenderSystem& renderer) {
		auto* textures = TextureManager::GetInstance();
		bool hasUpgradeSelection = false, hasHealthHud = false;
		for (const auto& entity : document.GetEntities()) {
			const auto* stat = SceneEntityQuery::FindEnabledComponent(entity, "StatTextDisplay");
			hasHealthHud |= stat && stat->statTextStatId == "hp";
			const auto* director = SceneEntityQuery::FindEnabledComponent(entity, "GameFlowDirector");
			if (!director) continue;
			hasUpgradeSelection |= director->gameFlowUpgradeSelectionPanelEntityId != 0;
			if (director->gameFlowProgressionMode == "KillMilestones" && director->gameFlowPhaseTextEntityId) {
				for (const char* path : {SceneUIRenderSystem::kMilestoneMeterOffTexture, SceneUIRenderSystem::kMilestoneMeterOnTexture})
					if (!textures->HasTexture(path)) textures->LoadTexture(path);
			}
			if (director->gameFlowProgressionMode == "KillMilestones" && director->gameFlowMilestoneUpgradeMode == "Pickup" &&
				!textures->HasTexture(SceneUIRenderSystem::kMilestonePickupHudTexture))
				textures->LoadTexture(SceneUIRenderSystem::kMilestonePickupHudTexture);
		}
		if (hasUpgradeSelection) renderer.PrepareUpgradeSelectionSparkles();
		// 数値モードで開始しても、プレイ中に電池へ切り替えられるよう先に準備する。
		if (hasHealthHud) for (const char* path : {SceneUIRenderSystem::kHealthBatteryFrameTexture, SceneUIRenderSystem::kHealthBatteryFillTexture})
			if (!textures->HasTexture(path)) textures->LoadTexture(path);
	}

	bool IsFiniteWeaponPoint(const Vector3& point) {
		return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
	}

	Vector3 WeaponFlightMountPoint(const Object3d& mountObject, const SceneComponent& weapon) {
		const auto world = Multiply(MakeTranslateMatrix(weapon.pickupWeaponMountTranslation),
			mountObject.GetWorldMatrix());
		return {world.m[3][0], world.m[3][1], world.m[3][2]};
	}

	Vector3 WeaponFlightRaisedPoint(const Vector3& origin) {
		return {origin.x, origin.y + kWeaponFlightLift, origin.z};
	}
	double WeaponPickupHorizontalDistanceSq(const Vector3& a, const Vector3& b) {
		const double x = double(a.x) - b.x;
		const double z = double(a.z) - b.z;
		return x * x + z * z;
	}
	bool InWeaponBranch(const SceneDocument& document, uint64_t entity, uint64_t root) {
		return root && (entity == root || document.IsDescendantOf(entity, root));
	}

	const SceneEntity* FindMilestoneEnemyRoot(const SceneDocument& document, uint64_t healthOwner) {
		const auto* entity = document.FindEntity(healthOwner);
		for (size_t depth = 0; entity && depth < document.GetEntities().size(); ++depth) {
			if (SceneEntityQuery::FindEnabledComponent(*entity, "EnemyBehavior")) return entity;
			entity = document.FindEntity(entity->parentId);
		}
		return nullptr;
	}

	bool UsablePickupWeapon(const SceneDocument& document, const SceneEntity& weapon) {
		const auto* item = SceneEntityQuery::FindEnabledComponent(weapon, "PickupWeapon");
		const auto* attackSet = SceneEntityQuery::FindEnabledComponent(weapon, "AttackSet");
		if (!item || item->pickupWeaponMaxDurability <= 0 || !attackSet || attackSet->attackDefinitions.empty())
			return false;
		const auto valid = [](const Vector3& v) {
			return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
		};
		const auto& scale = item->pickupWeaponMountScale;
		return valid(item->pickupWeaponMountTranslation) && valid(item->pickupWeaponMountRotation) &&
			valid(scale) && scale.x > 0 && scale.y > 0 && scale.z > 0 &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, weapon);
	}

	bool PickupLocomotionAllowed(const SceneEntity& player, const std::string* current) {
		const auto* machine = SceneEntityQuery::FindEnabledComponent(player, "StateMachine");
		if (!machine || machine->stateMachineStates.empty()) return false;
		const auto& initial = machine->stateMachineInitialState.empty() ?
			machine->stateMachineStates.front().name : machine->stateMachineInitialState;
		const auto& state = current ? *current : initial;
		return std::any_of(machine->stateMachineStates.begin(), machine->stateMachineStates.end(), [&](const auto& item) {
			return item.name == state && (item.actionId == "Builtin.Idle" || item.actionId == "Builtin.Move");
		});
	}

	std::string PickupEntryAttackName(const SceneEntity& player) {
		const auto* machine = SceneEntityQuery::FindEnabledComponent(player, "StateMachine");
		if (!machine || machine->stateMachineStates.empty()) return {};
		const auto& initial = machine->stateMachineInitialState.empty() ?
			machine->stateMachineStates.front().name : machine->stateMachineInitialState;
		std::string target;
		for (const auto& state : machine->stateMachineStates) {
			if (state.name != initial) continue;
			for (const auto& parameter : state.parameters)
				if (parameter.name == "AttackState") { target = parameter.stringValue; break; }
			break;
		}
		if (target.empty()) return {};
		for (const auto& state : machine->stateMachineStates) if (state.name == target) {
			for (const auto& parameter : state.parameters) if (parameter.name == "AttackName") return parameter.stringValue;
			for (const auto& parameter : state.parameters) if (parameter.name == "Animation") return parameter.stringValue;
		}
		return {};
	}
	struct AttackSampleAttachment {
		uint64_t targetId;
		Matrix4x4 joint, source;
		bool inheritScale, matchSource;
	};
	using AttackSampleAttachments = std::unordered_map<uint64_t, AttackSampleAttachment>;

	AttackSampleAttachments CaptureAttackSampleAttachments(const SceneDocument& document,
		const SceneObjectSystem& objects, const SceneSkippedAttackWindow& sample) {
		AttackSampleAttachments result;
		for (const auto& entity : document.GetEntities()) {
			const auto* component = SceneEntityQuery::FindEnabledComponent(entity, "BoneAttachment");
			if (!component || component->boneAttachmentJointName.empty()) continue;
			const auto* target = document.FindEntity(component->boneAttachmentTargetEntityId);
			if (!target && !component->boneAttachmentTargetEntityName.empty())
				target = document.FindEntityByName(component->boneAttachmentTargetEntityName);
			if (!target) target = document.FindEntity(entity.parentId);
			const auto* object = target ? objects.FindObject(target->id) : nullptr;
			if (!object) continue;
			AttackSampleAttachment attachment{target->id, {}, {}, component->boneAttachmentInheritScale, false};
			const auto clip = target->id == sample.ownerId ? sample.bodyAnimation : std::string{};
			if (!object->SampleJointLocalForContact(component->boneAttachmentJointName, clip,
				sample.window.startTime, sample.frameSeconds, attachment.joint)) continue;
			if (component->boneAttachmentAlignmentMode == "MatchSourceBone") {
				const auto* source = objects.FindObject(entity.id);
				attachment.matchSource = source && !component->boneAttachmentSourceJointName.empty() &&
					source->SampleJointLocalForContact(component->boneAttachmentSourceJointName, {}, 0.0f,
						sample.frameSeconds, attachment.source);
			}
			result.emplace(entity.id, attachment);
		}
		return result;
	}

	bool ResolveAttackSampleWorld(const SceneDocument& document, const SceneEntity& entity,
		const AttackSampleAttachments& attachments, size_t depth, Matrix4x4& result) {
		if (depth >= document.GetEntities().size()) return false;
		const auto local = MakeAffineMatrix(entity.transform.scale, entity.transform.rotate, entity.transform.translate);
		if (const auto* bone = SceneEntityQuery::FindEnabledComponent(entity, "BoneAttachment");
			bone && !bone->boneAttachmentJointName.empty()) {
			const auto sample = attachments.find(entity.id);
			if (sample == attachments.end()) return false;
			const auto& attachment = sample->second;
			const auto* target = document.FindEntity(attachment.targetId);
			Matrix4x4 targetWorld{};
			if (!target || !ResolveAttackSampleWorld(document, *target, attachments, depth + 1, targetWorld)) return false;
			auto jointWorld = Multiply(attachment.joint, targetWorld);
			if (!attachment.inheritScale) for (uint32_t axis = 0; axis < 3; ++axis) {
				const Vector3 direction{jointWorld.m[axis][0], jointWorld.m[axis][1], jointWorld.m[axis][2]};
				const auto normalized = Math::Length(direction) > 0.0001f ? Math::Normalize(direction) :
					Vector3{axis == 0 ? 1.0f : 0.0f, axis == 1 ? 1.0f : 0.0f, axis == 2 ? 1.0f : 0.0f};
				jointWorld.m[axis][0] = normalized.x;
				jointWorld.m[axis][1] = normalized.y;
				jointWorld.m[axis][2] = normalized.z;
			}
			result = Multiply(attachment.matchSource ? Inverse(attachment.source) : local, jointWorld);
			return true;
		}
		result = local;
		if (!entity.parentId) return true;
		const auto* parent = document.FindEntity(entity.parentId);
		Matrix4x4 parentWorld{};
		if (!parent || !ResolveAttackSampleWorld(document, *parent, attachments, depth + 1, parentWorld)) return false;
		result = Multiply(local, parentWorld);
		return true;
	}

	bool CaptureSceneColliderShape(const SceneComponent& settings, const Matrix4x4& world, ColliderSweepShape& result) {
		OBBCollider box;
		SphereCollider sphere;
		auto& collider = settings.colliderShape == "Sphere" ? static_cast<Collider&>(sphere) : static_cast<Collider&>(box);
		sphere.SetRadius((std::max)(0.001f, settings.colliderSphereRadius));
		const auto half = settings.colliderSizeMultiplier;
		box.SetHalfSize({(std::max)(0.001f, std::abs(half.x)), (std::max)(0.001f, std::abs(half.y)),
			(std::max)(0.001f, std::abs(half.z))});
		box.SetLocalAxisRotation(settings.hitGeometryBoxRotation);
		collider.SetWorldMatrix(&world);
		collider.SetOffset(settings.colliderOffset);
		collider.SetCollisionAttribute(settings.colliderLayer);
		collider.SetCollisionMask(settings.colliderMask);
		return CaptureColliderSweepShape(collider, result);
	}

	bool CaptureAttackSampleShape(const SceneDocument& document, const SceneEntity& entity,
		const SceneComponent& settings, const AttackSampleAttachments& attachments, ColliderSweepShape& result) {
		if (!settings.colliderActive || !settings.colliderIsTrigger) return false;
		Matrix4x4 world{};
		return ResolveAttackSampleWorld(document, entity, attachments, 0, world) &&
			CaptureSceneColliderShape(settings, world, result);
	}

	bool HasAttackSampleHierarchy(const SceneDocument& document, const SceneEntity& entity, bool ignoreLeafActive,
		const std::unordered_set<uint64_t>& blocked, const SceneParticleMovementObservation& movement) {
		const SceneEntity* parent = &entity;
		for (size_t depth = 0; parent && depth < document.GetEntities().size(); ++depth) {
			if ((!parent->active && (!ignoreLeafActive || parent != &entity)) || blocked.contains(parent->id) ||
				movement.discontinuous.contains(parent->id)) return false;
			if (!parent->parentId) return true;
			parent = document.FindEntity(parent->parentId);
		}
		return false;
	}

	void SampleSkippedAttack(const SceneDocument& pose, const SceneSkippedAttackWindow& skipped,
		const AttackSampleAttachments& attachments,
		const std::unordered_set<uint64_t>& blocked, const SceneParticleMovementObservation& movement,
		const SceneRunUpgradeModifiers& upgrades, float fraction, uint64_t serial,
		std::vector<SceneSampledAttackContact>& out) {
		const auto* box = pose.FindEntity(skipped.boxId);
		const auto* component = box ? SceneEntityQuery::FindEnabledComponent(*box, "HitBox") : nullptr;
		const auto* collider = box ? SceneEntityQuery::FindEnabledComponent(*box, "OBBCollider") : nullptr;
		if (!component || !collider || !HasAttackSampleHierarchy(pose, *box, true, blocked, movement)) return;
		const auto& window = skipped.window;
		auto settings = skipped.colliderBaseline.value_or(*collider);
		auto hitBox = skipped.payloadBaseline.value_or(*component);
		if (!window.geometryTrack.keys.empty()) {
			SceneAttackHitGeometryEvaluator::Sample shape;
			SceneAttackHitGeometryEvaluator::Issue issue;
			if (!SceneAttackHitGeometryEvaluator::SampleTrack(window.geometryTrack, window.startTime, shape, issue)) return;
			settings.colliderOffset = shape.offset;
			settings.colliderSizeMultiplier = shape.halfSize;
			settings.hitGeometryBoxRotation = shape.rotation;
			settings.colliderSphereRadius = shape.radius;
		}
		if (window.payloadSource != "HitBox") {
			if (window.overrideHitBoxHalfSize && settings.colliderShape == "Box")
				settings.colliderSizeMultiplier = window.hitBoxHalfSize;
			hitBox.hitBoxDamage = window.damage;
			hitBox.hitBoxPoiseDamage = window.poiseDamage;
			hitBox.hitBoxKnockback = window.knockback;
			hitBox.hitBoxReactionTag = window.reactionTag;
			hitBox.hitBoxKnockbackDirectionMode = window.knockbackDirectionMode;
			hitBox.hitBoxKnockbackLocalDirection = window.knockbackLocalDirection;
			if (window.payloadSource != "LegacyAction") {
				hitBox.hitBoxVerticalKnockback = window.verticalKnockback;
				hitBox.hitBoxHitStopDuration = window.hitStopDuration;
				hitBox.hitBoxHitPolicy = window.hitPolicy;
				hitBox.hitBoxTargetCooldown = window.targetCooldown;
			}
		}
		hitBox.hitBoxAttackWindowSerial = serial;
		hitBox.hitBoxAttackExecutionId = skipped.executionId;
		hitBox.hitBoxReactionPriority = skipped.windowIndex;
		ColliderSweepShape attackShape;
		if (!CaptureAttackSampleShape(pose, *box, settings, attachments, attackShape)) return;
		const float range = upgrades.ForOwner(skipped.ownerId).attackRange;
		attackShape.halfSize = Math::Multiply(attackShape.halfSize, range);
		attackShape.radius *= range;
		for (const auto& hurt : pose.GetEntities()) {
			const bool fracture = SceneCombatSystem::IsFractureTarget(hurt);
			if ((!fracture && !SceneEntityQuery::FindEnabledComponent(hurt, "HurtBox")) ||
				!HasAttackSampleHierarchy(pose, hurt, false, blocked, movement)) continue;
			const auto* hurtCollider = SceneEntityQuery::FindEnabledComponent(hurt, "OBBCollider");
			if (!hurtCollider || !hurtCollider->colliderActive || (!fracture && !hurtCollider->colliderIsTrigger)) continue;
			Matrix4x4 targetWorld{};
			if (!ResolveAttackSampleWorld(pose, hurt, attachments, 0, targetWorld)) continue;
			ColliderSweepShape hurtShape;
			if (!CaptureSceneColliderShape(*hurtCollider, targetWorld, hurtShape)) continue;
			auto attack = attackShape;
			if (fracture) SceneCombatSystem::SetFractureContactLayers(attack, hurtShape);
			ColliderSweepHit overlap;
			if (SweepColliderTranslation(attack, {}, hurtShape, {}, overlap) == ColliderSweepResult::Hit)
				out.push_back({skipped.ownerId, skipped.boxId, hurt.id, fraction, overlap.position, overlap.normal, hitBox});
		}
	}
	Matrix4x4 ParticleMovementWorld(const SceneDocument& document, const SceneObjectSystem& objects, const SceneEntity& owner) {
		// BoneAttachmentはDocumentに書き戻さないため、対象の実表示行列を親の基準にする。
		const SceneEntity* entity = &owner;
		for (size_t depth = 0; entity && depth < document.GetEntities().size(); ++depth) {
			if (SceneEntityQuery::FindEnabledComponent(*entity, "BoneAttachment")) {
				if (const auto* object = objects.FindObject(entity->id)) {
					Matrix4x4 result = object->GetWorldMatrix();
					const SceneEntity* child = &owner;
					Matrix4x4 suffix = MakeIdentity4x4();
					while (child != entity) {
						suffix = Multiply(suffix, MakeAffineMatrix(child->transform.scale, child->transform.rotate, child->transform.translate));
						child = document.FindEntity(child->parentId);
					}
					return Multiply(suffix, result);
				}
			}
			entity = document.FindEntity(entity->parentId);
		}
		return SceneTransformResolver::ResolveSceneWorldMatrix(document, owner);
	}

	Vector3 ParticleMovementOrigin(const SceneDocument& document, const SceneObjectSystem& objects, const SceneEntity& entity) {
		const Matrix4x4 world = ParticleMovementWorld(document, objects, entity);
		return {world.m[3][0], 0.0f, world.m[3][2]};
	}

	bool HasParticleMovementRule(const SceneEntity& entity) {
		if (entity.folder) return false;
		const auto* component = SceneEntityQuery::FindEnabledComponent(entity, "Particle");
		return component && std::any_of(component->particleRules.begin(), component->particleRules.end(),
			[](const SceneParticleRule& rule) { return rule.particleTrigger == "OnMove"; });
	}

	Vector3 ProjectVoluntaryMovement(const Vector3& voluntary, const Vector3& total) {
		const double x = total.x;
		const double z = total.z;
		const double squared = x * x + z * z;
		const double along = x * voluntary.x + z * voluntary.z;
		if (!std::isfinite(along) || !std::isfinite(squared) || squared <= 0.0 || along <= 0.0) return {};
		const auto share = static_cast<float>((std::min)(1.0, along / squared));
		return {total.x * share, 0.0f, total.z * share};
	}

	using FadeVector = std::array<double, 3>;

	double FadeDot(const FadeVector& a, const FadeVector& b) {
		return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
	}

	FadeVector FadeCross(const FadeVector& a, const FadeVector& b) {
		return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
	}

	struct BuildingFadeProbe {
		static constexpr double halfWidth = 2.0; // カメラ直前の箱の半幅と最大奥行き（ワールド単位）。
		Vector3 origin;
		FadeVector right, up, forward;
		double length, rayHalfWidth;
	};

	// 主画面のカメラごとに一度作る。直前の箱と視線帯は同じ終点で打ち切る。
	std::optional<BuildingFadeProbe> MakeBuildingFadeProbe(const Camera& camera, const Vector3& focus, float inset, float rayHalfWidth) {
		const Vector3 origin = camera.GetTranslate();
		FadeVector forward{double(focus.x) - origin.x, double(focus.y) - origin.y, double(focus.z) - origin.z};
		const double distance = std::hypot(forward[0], forward[1], forward[2]);
		if (!std::isfinite(distance) || distance <= inset) return std::nullopt;
		for (double& value : forward) value /= distance;

		const auto& world = camera.GetWorldMatrix();
		const FadeVector cameraUp{world.m[1][0], world.m[1][1], world.m[1][2]};
		FadeVector right = FadeCross(cameraUp, forward);
		if (FadeDot(right, right) < 1e-12) {
			const FadeVector alternateUp = std::abs(forward[1]) < 0.9 ? FadeVector{0, 1, 0} : FadeVector{1, 0, 0};
			right = FadeCross(alternateUp, forward);
		}
		const double rightLength = std::hypot(right[0], right[1], right[2]);
		if (!std::isfinite(rightLength) || rightLength == 0.0) return std::nullopt;
		for (double& value : right) value /= rightLength;
		return BuildingFadeProbe{origin, right, FadeCross(forward, right), forward, distance - inset, rayHalfWidth};
	}

	float BuildingVisibility(const BuildingFadeProbe& probe, const Matrix4x4& world,
		const Vector3& minimum, const Vector3& maximum, float minimumCoverage) {
		for (const auto& row : world.m) {
			for (const float value : row) {
				if (!std::isfinite(value)) return 1.0f;
			}
		}
		if (world.m[0][3] != 0.0f || world.m[1][3] != 0.0f ||
			world.m[2][3] != 0.0f || world.m[3][3] != 1.0f) return 1.0f;
		const float determinant = Determinant(world);
		if (!std::isfinite(determinant) || std::abs(determinant) < 1e-6f) return 1.0f;

		const FadeVector low{minimum.x, minimum.y, minimum.z}, high{maximum.x, maximum.y, maximum.z};
		FadeVector center{double(world.m[3][0]) - probe.origin.x, double(world.m[3][1]) - probe.origin.y,
			double(world.m[3][2]) - probe.origin.z};
		FadeVector edges[3], halfSize{};
		for (int i = 0; i < 3; ++i) {
			if (!std::isfinite(low[i]) || !std::isfinite(high[i]) || low[i] > high[i]) return 1.0f;
			edges[i] = {world.m[i][0], world.m[i][1], world.m[i][2]};
			halfSize[i] = (high[i] - low[i]) * 0.5;
			const double midpoint = (high[i] + low[i]) * 0.5;
			for (int j = 0; j < 3; ++j) center[j] += midpoint * edges[i][j];
		}

		// 旧フェード帯の2単位をカメラのすぐ前だけに使う。箱は背後へ張り出さない。
		constexpr double halfWidth = BuildingFadeProbe::halfWidth;
		const double boxDepth = (std::min)(probe.length, halfWidth);
		bool lineHits = true;
		double boxFraction = 0.0;
		double rayFraction = probe.rayHalfWidth > 0.0 ? 0.0 : 1.0;
		const auto overlaps = [&](const FadeVector& axis, double rayLateral = -1.0) {
			const double radius = halfSize[0] * std::abs(FadeDot(edges[0], axis)) +
				halfSize[1] * std::abs(FadeDot(edges[1], axis)) + halfSize[2] * std::abs(FadeDot(edges[2], axis));
			const double projectedCenter = FadeDot(center, axis);
			const double intervalMin = projectedCenter - radius, intervalMax = projectedCenter + radius;
			const double forward = FadeDot(probe.forward, axis);
			const double lineEnd = forward * probe.length;
			const double lineGap = (std::max)(intervalMin - (std::max)(0.0, lineEnd),
				(std::min)(0.0, lineEnd) - intervalMax);
			if (lineGap > 0.0) {
				lineHits = false;
				if (rayFraction < 1.0) {
					// 中心線の射影を左右の成分だけで広げる。奥行きと高さの分離軸は変えない。
					const double lateral = rayLateral >= 0.0 ? rayLateral : std::abs(FadeDot(probe.right, axis));
					const double reach = probe.rayHalfWidth * lateral;
					rayFraction = lineGap >= reach ? 1.0 : (std::max)(rayFraction, lineGap / reach);
				}
			}

			// カメラを原点に箱を相似拡大し、この軸で建物に届く最小倍率を求める。
			// 全分離軸の最大値が接触倍率。視線帯とは別に直前の箱を評価する。
			if (intervalMin > 0.0 || intervalMax < 0.0) {
				const double lateral = halfWidth * (std::abs(FadeDot(probe.right, axis)) + std::abs(FadeDot(probe.up, axis)));
				const double sign = intervalMin > 0.0 ? 1.0 : -1.0;
				const double reach = lateral + (std::max)(0.0, sign * forward * boxDepth);
				const double gap = intervalMin > 0.0 ? intervalMin : -intervalMax;
				if (gap > reach) boxFraction = 1.0;
				else boxFraction = (std::max)(boxFraction, gap / reach);
			}
			return lineHits || boxFraction < 1.0 || rayFraction < 1.0;
		};
		// 両方の箱の面法線と辺同士の外積。親の拡縮で建物がせん断されても面を正しく扱う。
		const FadeVector cameraAxes[] = {probe.forward, probe.right, probe.up};
		for (int i = 0; i < 3; ++i) {
			// 視線帯自身の軸では直交成分を厳密に0とし、極端な幅でも高さや終点を膨らませない。
			if (!overlaps(cameraAxes[i], i == 1 ? 1.0 : 0.0) ||
				!overlaps(FadeCross(edges[(i + 1) % 3], edges[(i + 2) % 3]))) return 1.0f;
			for (const auto& cameraAxis : cameraAxes) {
				if (!overlaps(FadeCross(edges[i], cameraAxis))) return 1.0f;
			}
		}
		if (lineHits) return minimumCoverage;
		const double fraction = (std::min)(boxFraction, rayFraction);
		const double fade = fraction * fraction * (3.0 - 2.0 * fraction);
		return static_cast<float>(minimumCoverage + (1.0 - minimumCoverage) * fade);
	}

	// 描画・拾得・敵案内で所有棟を共通にする。Collider専用の子は最寄りの描画物に属する。
	template<class BuildingMap>
	auto FindColliderBuilding(const SceneDocument& document, const SceneEntity* node, BuildingMap& buildings) {
		for (size_t depth = 0; node && depth < document.GetEntities().size(); ++depth) {
			const auto found = buildings.find(node->id);
			if (found != buildings.end()) return found;
			const auto* mesh = SceneEntityQuery::FindEnabledComponent(*node, "MeshRenderer");
			if ((mesh ? !mesh->modelPath.empty() : !node->modelPath.empty()) || !node->parentId) break;
			node = document.FindEntity(node->parentId);
		}
		return buildings.end();
	}

	float BuildingColliderVisibility(const BuildingFadeProbe& probe, const Collider& collider, float minimumCoverage) {
		if (collider.GetType() == Collider::Type::OBB) {
			// GetOBB() は物理・Debug表示と同じ、オフセット・ローカル回転・ワールド拡縮適用後の形状。
			const auto box = static_cast<const OBBCollider&>(collider).GetOBB();
			Matrix4x4 world{};
			for (int i = 0; i < 3; ++i) {
				world.m[i][0] = box.axis[i].x;
				world.m[i][1] = box.axis[i].y;
				world.m[i][2] = box.axis[i].z;
			}
			world.m[3][0] = box.center.x;
			world.m[3][1] = box.center.y;
			world.m[3][2] = box.center.z;
			world.m[3][3] = 1.0f;
			return BuildingVisibility(probe, world, Math::Multiply(box.halfSize, -1.0f), box.halfSize, minimumCoverage);
		}
		const auto& sphere = static_cast<const SphereCollider&>(collider);
		const Vector3 center = sphere.GetWorldCenter();
		const double radius = sphere.GetRadius();
		if (!std::isfinite(radius) || radius < 0.0 || !std::isfinite(center.x) ||
			!std::isfinite(center.y) || !std::isfinite(center.z)) return 1.0f;
		const FadeVector offset{double(center.x) - probe.origin.x, double(center.y) - probe.origin.y,
			double(center.z) - probe.origin.z};
		const double x = std::abs(FadeDot(offset, probe.right)), y = std::abs(FadeDot(offset, probe.up));
		const double z = FadeDot(offset, probe.forward);
		const auto intersects = [&](double width, double depth) {
			const double dx = (std::max)(0.0, x - width), dy = (std::max)(0.0, y - width);
			const double dz = z - std::clamp(z, 0.0, depth);
			return dx * dx + dy * dy + dz * dz <= radius * radius;
		};
		if (intersects(0.0, probe.length)) return minimumCoverage;
		constexpr double width = BuildingFadeProbe::halfWidth;
		const double depth = (std::min)(probe.length, width);
		double rayFraction = 1.0;
		if (probe.rayHalfWidth > 0.0) {
			const double dz = z - std::clamp(z, 0.0, probe.length);
			// 高さと有限区間からの距離を引き、球が接するのに必要な左右幅だけを求める。
			const double lateralRadiusSquared = radius * radius - y * y - dz * dz;
			if (lateralRadiusSquared >= 0.0) {
				const double gap = (std::max)(0.0, x - std::sqrt(lateralRadiusSquared));
				rayFraction = (std::min)(1.0, gap / probe.rayHalfWidth);
			}
		}
		double boxFraction = 1.0;
		// 球にも箱と同じ縁のフェードを適用する。箱を相似拡大したときの最初の接触を探す。
		if (intersects(width, depth)) {
			double outside = 0.0;
			for (int i = 0; i < 12; ++i) {
				const double middle = (outside + boxFraction) * 0.5;
				if (intersects(width * middle, depth * middle)) boxFraction = middle;
				else outside = middle;
			}
		}
		const double fraction = (std::min)(boxFraction, rayFraction);
		if (fraction == 1.0) return 1.0f;
		const double fade = fraction * fraction * (3.0 - 2.0 * fraction);
		return static_cast<float>(minimumCoverage + (1.0 - minimumCoverage) * fade);
	}

	bool UiEntityActive(const SceneDocument& document, const SceneEntity* entity) {
		for (size_t depth = 0; entity && entity->active && depth <= document.GetEntities().size(); ++depth) {
			if (!entity->parentId) return true;
			entity = document.FindEntity(entity->parentId);
		}
		return false;
	}

	bool SameOpenMenu(const SceneMenuSource& left, const SceneMenuSource& right) {
		return left.instanceId == right.instanceId && left.generation == right.generation &&
			left.panelId == right.panelId && left.openSerial == right.openSerial;
	}

	int CameraSensitivityPercent(const std::optional<float>& scale) {
		return static_cast<int>(std::lround(100.0 * scale.value_or(1.0f)));
	}

	bool AdjustCameraSensitivity(std::optional<float>& scale, int points) {
		const int current = CameraSensitivityPercent(scale);
		const int next = std::clamp(current + points, GameCameraPreferenceValues::minSensitivityPercent,
			GameCameraPreferenceValues::maxSensitivityPercent);
		if (next == current) return false;
		scale = static_cast<float>(next) / 100.0f;
		return true;
	}

	int CameraSensitivityRepeats(double seconds) {
		constexpr double delay = 0.35;
		constexpr double mediumStart = 0.90;
		constexpr double fastStart = 1.70;
		if (seconds < delay) return 0;
		// 経過時間の累積から今回の増分を取るため、FPSや加速段の境界で増分がずれない。
		const double slow = std::clamp(seconds - delay, 0.0, mediumStart - delay) * 8.0;
		const double medium = std::clamp(seconds - mediumStart, 0.0, fastStart - mediumStart) * 18.0;
		const double fast = (std::max)(seconds - fastStart, 0.0) * 40.0;
		return 1 + static_cast<int>(slow + medium + fast);
	}

	Transform MakeRuntimeTransform(const QuaternionTransform& source) {
		Transform result{};
		result.scale = source.scale;
		result.rotate = MakeEulerFromQuaternion(source.rotate);
		result.translate = source.translate;
		result.useQuaternionRotation = true;
		result.quaternionRotate = source.rotate;
		return result;
	}

	void SynchronizeSceneTransform(
		QuaternionTransform& destination,
		const Transform& source
	) {
		destination.scale = source.scale;
		destination.rotate = source.useQuaternionRotation
			? source.quaternionRotate
			: MakeQuaternionFromEuler(source.rotate);
		destination.translate = source.translate;
	}

	Transform GetSceneTransform(
		const SceneDocument* document,
		const char* name,
		const Transform& fallback
	) {
		const SceneEntity* entity = document
			? document->FindEntityByName(name)
			: nullptr;
		return entity ? MakeRuntimeTransform(entity->transform) : fallback;
	}

	Camera* CreateOrbitCamera() {
		Camera* camera = new Camera();
		camera->SetOrbitMode(true);
		camera->SetOrbitTarget({ 0.0f, 0.0f, 0.0f });
		camera->SetOrbitDistance(10.0f);
		camera->SetOrbitAngle(0.0f, 0.0f);
		camera->Update();
		return camera;
	}
}

bool RuntimeScene::IsPreparedDestinationDraw() const noexcept {
	return sceneManager_ && GetSceneInstanceId() &&
		sceneManager_->GetPreparedDestinationRenderInstance() == GetSceneInstanceId();
}

void RuntimeScene::ApplyRenderCamera(Camera* viewCamera) {
	objectSystem_.ApplyRenderCamera(viewCamera);
	environmentSystem_.ApplyRenderCamera(viewCamera);
	if (const auto* document = GetSceneDocument(); document && document->GetResolvedVisualBackground())
		environmentSystem_.ApplyProgressiveEditReflections(objectSystem_.VisualBackgroundRenderBindings());
	if (!IsPreparedDestinationDraw()) ParticleManager::GetInstance()->SetCamera(viewCamera);
}

Camera* RuntimeScene::GetSceneViewCamera() const {
	SceneExecutionContext* executionContext = sceneManager_
		? sceneManager_->GetExecutionContext()
		: nullptr;
	return cameraSystem_.SelectSceneViewCamera(
		camera_,
		debugCamera_,
		executionContext && executionContext->IsPaused() &&
			!(sceneManager_ && sceneManager_->IsTransitionHeld())
	);
}

bool RuntimeScene::TryGetRuntimePostProcessSettings(
	ScenePostProcessSettings& settings,
	uint64_t& generation
) const {
	settings = postProcessProfileSystem_.GetEffectiveSettings();
	generation = postProcessProfileSystem_.GetGeneration();
	return true;
}

bool RuntimeScene::TryGetWeaponSwapPostEffect(
	SceneWeaponSwapPostEffectSettings& out, uint64_t& runSerial, bool& drawAfterimages, float& fadeProgress) const {
	const auto* context = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	const auto* document = GetSceneDocument();
	const auto& view = weaponPickupView_;
	if (!(weaponSwapSlowRemaining_ > 0.0f) || !document || !sceneManager_ ||
		sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId() || sceneManager_->IsTransitionHeld() ||
		sceneManager_->IsGameExitPending() ||
		(context && (!context->IsPlaying() && !context->IsPaused())) || !view.enabled || view.equippedId ||
		view.sceneInstanceId != GetSceneInstanceId() || view.documentGeneration != document->GetContentGeneration() ||
		deathSystem_.IsDefeated() || deathSystem_.IsBlocked(view.playerId)) return false;
	const auto* player = document->FindEntity(view.playerId);
	if (!player || !SceneEntityQuery::IsEntityActiveInHierarchy(*document, *player)) return false;
	const auto* pickup = SceneEntityQuery::FindEnabledComponent(*player, "WeaponPickup");
	const auto* effect = SceneEntityQuery::FindEnabledComponent(*player, "WeaponSwapPostEffect");
	if (!pickup || !(pickup->weaponPickupBreakSwapSlow.seconds > 0.0f) ||
		!pickup->weaponPickupBreakSwapSlow.IsValid() || !effect || !effect->weaponSwapPostEffect.IsValid()) return false;
	out = effect->weaponSwapPostEffect;
	runSerial = weaponSwapSlowSerial_;
	fadeProgress = GetWeaponSwapFadeProgress();
	drawAfterimages = weaponSwapAfterimagesReady_ && out.afterimage.enabled &&
		!(context && context->IsPaused()) && !sceneManager_->IsGamePaused() && !gameFlowSystem_.IsAwaitingUpgrade();
	return true;
}

void RuntimeScene::ClearWeaponSwapAfterimages() {
	if (!weaponSwapAfterimagesReady_) return;
	weaponSwapAfterimagesReady_ = false;
	objectSystem_.ClearWeaponSwapAfterimages();
}

void RuntimeScene::UpdateWeaponSwapAfterimages(
	const SceneDocument& document, const SceneSpawnFrame& presentation, float realDelta, bool hitStopped
) {
	SceneWeaponSwapPostEffectSettings settings{};
	uint64_t run = 0;
	bool wasReady = false;
	float unusedProgress = 0.0f;
	if (!camera_ || camera_ != GetSceneViewCamera() ||
		!TryGetWeaponSwapPostEffect(settings, run, wasReady, unusedProgress) ||
		!settings.afterimage.enabled || settings.afterimage.opacity <= 0.0f) {
		ClearWeaponSwapAfterimages();
		return;
	}

	std::unordered_set<uint64_t> liveEnemies;
	for (const auto& actor : document.GetEntities()) {
		const auto* enemy = SceneEntityQuery::FindEnabledComponent(actor, "EnemyBehavior");
		if (!enemy || presentation.blockedEntityIds.contains(actor.id) || deathSystem_.IsBlocked(actor.id) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, actor)) continue;
		float hp = 0.0f, minimum = 0.0f;
		if (statSystem_.TryGet(actor.id, enemy->enemyHealthStatId, hp, &minimum) && hp > minimum) liveEnemies.insert(actor.id);
	}
	weaponSwapAfterimagesReady_ = true;
	// 公開状態更新直後のrenderWorldを採取する。描画前に行う出現倍率の反映をここでも揃える。
	objectSystem_.ApplyRenderCamera(camera_);
	objectSystem_.UpdateWeaponSwapAfterimages(document, settings.afterimage, GetSceneInstanceId(), run,
		realDelta, hitStopped, *camera_, weaponPickupView_.playerId, liveEnemies, 0, ShouldHidePlayerModelForCamera(camera_));
}

bool RuntimeScene::TryGetViewEffectClock(SceneViewEffectClock& out) const {
	const auto* document = GetSceneDocument();
	if (!document || !deathSystem_.IsDefeated() ||
		deathDocumentGeneration_ != document->GetContentGeneration() ||
		(deathWorldInstance_ != 0 && (deathWorldInstance_ != GetSceneInstanceId() ||
			deathWorldGeneration_ != document->GetContentGeneration()))) return false;
	out = { document->GetContentGeneration(), deathWorldElapsedSeconds_ };
	return true;
}

bool RuntimeScene::TryGetReplayHistoryStatus(uint64_t owner, SceneReplayHistoryStatus& out) const {
	const auto* document = GetSceneDocument();
	const auto* entity = document ? document->FindEntity(owner) : nullptr;
	if (!entity || deathDocumentGeneration_ != document->GetContentGeneration() ||
		!SceneEntityQuery::FindComponent(*entity, "DeathReplay")) return false;
	const auto& identity = replayHistory_.Identity();
	if (identity.owner && (identity.owner != owner || identity.instance != GetSceneInstanceId() ||
		identity.generation != document->GetContentGeneration())) return false;
	out = replayHistory_.Status(); out.owner = owner; return true;
}
void RuntimeScene::CaptureReplayBeforeDraw(const SceneReplayCaptureRequest& request) {
	if (replayHistory_.Status().phase != SceneReplayHistoryPhase::Recording &&
        replayHistory_.Status().phase != SceneReplayHistoryPhase::Sealed) return;
	const auto* document = GetSceneDocument();
	const auto& identity = replayHistory_.Identity();
	if (!document || !sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId() ||
		identity.instance != GetSceneInstanceId() || identity.generation != document->GetContentGeneration() ||
		identity.owner != deathReplayStarted_.owner || identity.deathSerial != deathReplayStarted_.serial) {
		FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryIdentity"); return;
	}
	const auto* context = sceneManager_->GetExecutionContext();
	if (context && context->IsEditing()) { replayHistory_.Clear(); replayBeginPending_ = replayFinalPending_ = false; return; }
	replayRender_.ExpireGpuReplayCaptureBefore(request.frameSerial);
    // Sealした描画はliveのまま。次frameの最初の影より前に専用資源を準備するだけ。
    // 3視点の適用はこの採取処理の後、PrepareReplayGameFrameで行う。
    if (replayHistory_.Status().phase == SceneReplayHistoryPhase::Sealed) {
        if (replayRender_.IsPrepared() || !replayRender_.IsGpuReplayTerminalResolved()) return;
        try {
            const auto environment = environmentSystem_.CaptureReplayEnvironment(*document);
            if (!replayRender_.Prepare(replayHistory_, Object3dCommon::GetInstance()->GetDxCommon(),
                SrvManager::GetInstance(), lightingSystem_, environment))
                FailDeathReplay(deathReplayStarted_, "DeathResponse:RenderPreparation");
        } catch (const std::bad_alloc&) { FailDeathReplay(deathReplayStarted_, "DeathResponse:RenderPreparation"); }
          catch (const std::length_error&) { FailDeathReplay(deathReplayStarted_, "DeathResponse:RenderPreparation"); }
        return;
    }
	if (!request.frameSerial || request.frameSerial == replayCapturedDraw_ || replayUpdateSerial_ == replayCapturedUpdate_ ||
		(!replayBeginPending_ && !replayFinalPending_ && replayRealSeconds_ < replayNextDue_)) return;
	try {
		uint64_t estimated = 0;
		if (!objectSystem_.EstimateReplayFrameBytes(*document, estimated, replayBeginPending_ ? identity.owner : 0)) {
			FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryPose"); return;
		}
		const SceneReplayParticleOwner particleOwner{identity.instance, identity.generation};
		const auto* particles = ParticleManager::GetInstance();
		uint64_t particleBytes = 0;
		if (!particles->EstimateReplayParticles(particleOwner, particleBytes) ||
			particleBytes > (std::numeric_limits<uint64_t>::max)() - estimated) {
			FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryBudget"); return;
		}
		estimated += particleBytes;
		if (!replayHistory_.PrepareCapture(estimated)) {
			FailDeathReplay(deathReplayStarted_, replayHistory_.Status().diagnostic); return;
		}
		// 出現補正とCPU骨格を確定。delta加算やGPU dispatchはしない。
		objectSystem_.ApplyRenderCamera(camera_);
		SceneReplayFrame frame;
		frame.identity = identity; frame.realSeconds = replayRealSeconds_;
		frame.captureDrawSerial = request.frameSerial;
		frame.worldElapsedSeconds = deathWorldElapsedSeconds_;
		frame.gameViewEffectTime = request.gameViewEffectTime;
		frame.effectivePostProcess = postProcessProfileSystem_.GetEffectiveSettings();
		float waterTime = 0;
		if (environmentSystem_.TryGetWaterTime(*document, waterTime)) frame.waterTime = waterTime;
		if (!objectSystem_.CaptureReplaySubjects(*document, replayHistory_, frame)) {
			FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryPose"); return;
		}
		if (gameFlowSystem_.ShowsTerminalMilestoneDrop()) {
			// 終端だけの金平糖はライブ表示に留め、死亡リプレイのモデル採取には残さない。
			std::erase_if(frame.subjects, [&](const auto& subject) {
				return std::any_of(milestonePickupObjects_.begin(), milestonePickupObjects_.end(), [&](const auto& entry) {
					return InWeaponBranch(*document, subject.entityId, entry.second.root);
				});
			});
		}
		// 初回・終端もモデルと同じ更新後の状態を採取。死亡前から残る同Sceneの粒子を含む。
		frame.particles = particles->CaptureReplayParticles(particleOwner);
		if (replayBeginPending_) {
			const auto* ownerObject = objectSystem_.FindObject(identity.owner);
			if (!ownerObject || !camera_) { FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryPose"); return; }
			replayOwnerBasis_ = {ownerObject->GetWorldMatrix(), camera_->GetWorldMatrix(), camera_->GetProjectionMatrix()};
		}
		frame.ownerBasis = replayOwnerBasis_;
		const bool accepted = replayFinalPending_ ? replayHistory_.Seal(std::move(frame)) : replayHistory_.Append(std::move(frame));
		if (!accepted) { FailDeathReplay(deathReplayStarted_, replayHistory_.Status().diagnostic); return; }
		replayRender_.ReserveGpuReplaySample({identity, request.frameSerial, replayRealSeconds_, replayFinalPending_}, replayHistory_);
		replayCapturedDraw_ = request.frameSerial; replayCapturedUpdate_ = replayUpdateSerial_;
		replayBeginPending_ = replayFinalPending_ = false;
		replayNextDue_ = replayRealSeconds_ + replayInterval_;
	} catch (const std::bad_alloc&) {
		FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryAllocation");
	} catch (const std::length_error&) {
		FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryBudget");
	}
}

bool RuntimeScene::QueryGpuReplayCapture(uint64_t serial, SceneReplayGpuSample& out) const noexcept {
	return replayRender_.QueryGpuReplayCapture(serial, out);
}

void RuntimeScene::RecordGpuReplayRow(const SceneReplayGpuSample& sample, const SceneReplayGpuRowView& row) noexcept {
	auto* dx = Object3dCommon::GetInstance()->GetDxCommon();
	auto* srv = SrvManager::GetInstance();
	if (dx && srv) replayRender_.RecordGpuReplayRow(sample, row, replayHistory_, *dx, *srv);
}

void RuntimeScene::CloseGpuReplayCapture(const SceneReplayGpuSample& sample) noexcept {
	replayRender_.CloseGpuReplayCapture(sample);
}

void RuntimeScene::ResolveGpuReplayCapture(uint64_t serial, const DirectFrameResult& result) noexcept {
	replayRender_.ResolveGpuReplayCapture(serial, result);
}

bool RuntimeScene::TryGetDeathReplayStatus(uint64_t owner, SceneDeathReplayStatus& out) const {
	const auto* document = GetSceneDocument();
	const auto* entity = document ? document->FindEntity(owner) : nullptr;
	if (!entity || deathDocumentGeneration_ != document->GetContentGeneration() ||
		!SceneEntityQuery::FindComponent(*entity, "DeathReplay")) return false;
	if (deathReplaySystem_.TryGetStatus(owner, out)) {
        out.gpuBytes=replayRender_.EstimatedGpuBytes(); out.descriptors=replayRender_.EstimatedDescriptors();
        if (out.diagnostic.empty()) {
            if (const auto* issue = replayRender_.GpuReplayDiagnostic()) out.diagnostic = issue;
        }
        if (out.phase==SceneDeathReplayPhase::Frozen && replayHistory_.Status().phase==SceneReplayHistoryPhase::Sealed)
            out.phase=SceneDeathReplayPhase::Preparing;
        return true;
    }
	out = { SceneDeathReplayPhase::Waiting, owner, 0.0f, {} }; return true;
}

void RuntimeScene::DrawSceneView(Camera* viewCamera, uint64_t skipEntityId, bool mainView) {
	DrawEnvironment(viewCamera);
	PrepareSceneContent(viewCamera);
	BindLighting();
	DrawPreparedSceneContentForView(viewCamera, skipEntityId, mainView);
}

std::unordered_map<uint64_t, float> RuntimeScene::FindMainViewBuildingVisibility(
	const SceneDocument& document, const Camera* viewCamera
) const {
	std::unordered_map<uint64_t, float> visibility;
	const auto* context = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	if (!viewCamera || viewCamera != GetRenderCamera() || GetSceneViewCamera() != camera_ ||
		!sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId() ||
		(context && (!context->IsPlaying() || context->IsEditing() || context->IsPaused())) ||
		sceneManager_->IsTransitionHeld() || deathSystem_.IsDefeated()) {
		return visibility;
	}
	Vector3 focus{};
	float minimumCoverage = 1.0f;
	float focusInset = 0.0f;
	float rayHalfWidth = 0.0f;
	if (!cameraSystem_.TryGetPlayerFollowFocus(document, focus, minimumCoverage, viewCamera, &focusInset, &rayHalfWidth) ||
		minimumCoverage == 1.0f) {
		return visibility;
	}
	const auto probe = MakeBuildingFadeProbe(*viewCamera, focus, focusInset, rayHalfWidth);
	if (!probe) return visibility;

	struct Building {
		const std::string* modelPath;
		bool hasCollider = false;
		float coverage = 1.0f;
	};
	std::unordered_map<uint64_t, Building> buildings;
	for (const auto& entity : document.GetEntities()) {
		const auto* renderer = SceneEntityQuery::FindEnabledComponent(entity, "MeshRenderer");
		const auto& modelPath = renderer ? renderer->modelPath : entity.modelPath;
		if (!SceneCameraSystem::IsAlleyCameraOccluder(modelPath) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) {
			continue;
		}
		buildings.emplace(entity.id, Building{&modelPath});
	}
	if (buildings.empty()) return visibility;

	const Collider* playerCollider = player_ ? player_->GetCollider() : nullptr;
	for (const auto& entity : document.GetEntities()) {
		if (!SceneEntityQuery::FindComponent(entity, "OBBCollider")) continue;
		auto owner = FindColliderBuilding(document, &entity, buildings);
		if (owner == buildings.end()) continue;
		auto& building = owner->second;
		// 設定の有無と今当たれるかを分ける。無効化やマスク変更で古いモデル箱に戻さない。
		building.hasCollider = true;
		if (building.coverage == minimumCoverage || !playerCollider ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
		const auto* runtime = objectSystem_.FindModelRuntime(entity.id);
		const Collider* collider = runtime && runtime->hasCollider ? runtime->collider : nullptr;
		if (collider && !collider->IsTrigger() && playerCollider->CanCollideWith(*collider)) {
			building.coverage = (std::min)(building.coverage,
				BuildingColliderVisibility(*probe, *collider, minimumCoverage));
		}
	}
	for (const auto& [id, building] : buildings) {
		float coverage = building.coverage;
		if (!building.hasCollider) {
			const auto* object = objectSystem_.FindObject(id);
			const auto* model = ModelManager::GetInstance()->FindModel(*building.modelPath);
			Vector3 minimum{}, maximum{};
			if (!object || !model || !model->GetLocalBounds(minimum, maximum)) continue;
			coverage = BuildingVisibility(*probe, object->GetWorldMatrix(), minimum, maximum, minimumCoverage);
		}
		if (coverage < 1.0f) visibility.emplace(id, coverage);
	}
	return visibility;
}

namespace {
	bool BelongsToFadedBuilding(const SceneDocument& document,
		const std::unordered_map<uint64_t, float>& fadedBuildings, uint64_t colliderId) {
		if (fadedBuildings.empty()) return false;
		return FindColliderBuilding(document, document.FindEntity(colliderId), fadedBuildings) != fadedBuildings.end();
	}
}

bool RuntimeScene::IsOcclusionOutlineTarget(const SceneDocument& document, const SceneEntity& entity) const {
	const auto& view = weaponPickupView_;
	const bool currentWeaponView = view.enabled && view.sceneInstanceId == GetSceneInstanceId() &&
		view.documentGeneration == document.GetContentGeneration();
	const auto* pickupPlayer = currentWeaponView ? document.FindEntity(view.playerId) : nullptr;
	const SceneEntity* weapon = nullptr;
	bool playerBranch = false;
	bool enemyBranch = false;
	const SceneEntity* node = &entity;
	for (size_t depth = 0; node && depth < document.GetEntities().size();
		++depth, node = document.FindEntity(node->parentId)) {
		if (spawnFrame_.blockedEntityIds.contains(node->id) ||
			SceneEntityQuery::HasComponent(*node, "HitBox") || SceneEntityQuery::HasComponent(*node, "HurtBox")) return false;
		const auto* parent = document.FindEntity(node->parentId);
		if (node->name == "GroundWeaponMarker" && parent && SceneEntityQuery::HasComponent(*parent, "PickupWeapon"))
			return false;
		if (!weapon && SceneEntityQuery::HasComponent(*node, "PickupWeapon")) weapon = node;
		playerBranch |= SceneEntityQuery::FindEnabledComponent(*node, "PlayerBehavior") != nullptr;
		enemyBranch |= SceneEntityQuery::FindEnabledComponent(*node, "EnemyBehavior") != nullptr;
	}
	// 武器枝を先に判定する。マウント下でもActorの子Visualとして重ねて分類しない。
	if (!weapon) return playerBranch || enemyBranch;
	if (!SceneEntityQuery::FindEnabledComponent(*weapon, "PickupWeapon")) return false;
	const bool underPlayer = pickupPlayer && InWeaponBranch(document, weapon->id, pickupPlayer->id);
	if (currentWeaponView && view.equippedId == weapon->id) return underPlayer;
	if (underPlayer || playerBranch) return false;
	// E受付条件を使わず、引き寄せ中も現在の地上モデルを提出する。
	return UsablePickupWeapon(document, *weapon);
}

void RuntimeScene::DrawPreparedSceneContentForView(
	Camera* viewCamera,
	uint64_t skipEntityId,
	bool mainView,
	SceneRenderTarget* mainTarget,
	uint64_t afterimageRenderSerial,
	bool captureWeaponSelection,
	const SceneLiveWeaponTrailDraw* weaponTrails
) {
	SceneDocument* document = GetSceneDocument();
	if (document && (!progressiveEdit_ || progressiveEditLighting_)) {
		const bool hidePlayerModel =
			ShouldHidePlayerModelForCamera(viewCamera);
		// 監視ビューと共有影に、メインの非表示を伝播させない。
		auto visibility = mainView
			? FindMainViewBuildingVisibility(*document, viewCamera)
			: std::unordered_map<uint64_t, float>{};
		if (!mainView || visibility.empty() || progressiveEdit_ || IsPreparedDestinationDraw() ||
			!sceneManager_ || sceneManager_->IsGamePaused()) mainTarget = nullptr;
		if (fractureDocument_ == document && fractureGeneration_ == document->GetContentGeneration() && !hiddenFractureModels_.empty()) {
			// フェードの親引継ぎで、壊した表示対象の子まで消すことを避ける。
			for (const auto& entity : document->GetEntities()) {
				if (!hiddenFractureModels_.contains(entity.parentId) || visibility.contains(entity.id)) continue;
				const auto parent = visibility.find(entity.parentId);
				const float coverage = parent == visibility.end() ? 1.0f : parent->second;
				visibility.emplace(entity.id, coverage);
			}
			for (const auto id : hiddenFractureModels_) visibility.insert_or_assign(id, 0.0f);
		}
		const bool composited = objectSystem_.DrawModels(*document, skipEntityId, hidePlayerModel, visibility,
			mainTarget, [this, document](const SceneEntity& entity) { return IsOcclusionOutlineTarget(*document, entity); },
			viewCamera ? &viewCamera->GetViewMatrix() : nullptr, [this] { BindLighting(); });
		if (captureWeaponSelection && viewCamera && viewCamera == GetRenderCamera() && GetSceneViewCamera() == camera_) {
			weaponSelectionRenderCamera_ = viewCamera;
			if (composited) UpdateEnemyDirectionGuide(*document, *viewCamera, visibility);
			else UpdateEnemyDirectionGuide(*document, *viewCamera, {});
			drawnWeaponPickupPose_.reset();
			const auto candidate = weaponPickupView_.candidateId;
			if (weaponPickupView_.canPickup && weaponPickupView_.documentGeneration == document->GetContentGeneration() &&
				candidate != skipEntityId) {
				if (const auto* object = objectSystem_.FindObject(candidate)) {
					const auto* source = cameraSystem_.ActiveCameraEntity(*document);
					// 次のUpdateではPhysicsやModel同期がObjectを更新するため、描画した候補の姿勢を控える。
					drawnWeaponPickupPose_ = DrawnWeaponPickupPose{
						document, document->GetContentGeneration(), candidate, object->GetWorldMatrix(),
						source ? source->id : 0, cameraSystem_.ActiveCameraPathEntityId(), cameraSystem_.IsFirstPersonMode()};
				}
			}
		}
		// 建物のフルスクリーン合成後は通常のWorld描画用に照明を再Bindする。
		if (composited) BindLighting();
		if (mainView && viewCamera && viewCamera == GetRenderCamera() && !IsPreparedDestinationDraw() &&
			(!sceneManager_ || !sceneManager_->IsDrawingEditorUIView()) &&
			fractureEffectsActive_ && fractureDocument_ == document && fractureGeneration_ == document->GetContentGeneration()) {
			objectSystem_.DrawModelFractures(*viewCamera);
			objectSystem_.PrepareModelDraw();
			BindLighting();
		}
		if (afterimageRenderSerial && weaponSwapAfterimagesReady_ && viewCamera && viewCamera == GetRenderCamera()) {
			// 建物合成後の主深度を借用し、前景の水面・粒子・文字へ進む前に残像を提出する。
			objectSystem_.DrawWeaponSwapAfterimages(*document, *viewCamera, afterimageRenderSerial,
				skipEntityId, hidePlayerModel, GetWeaponSwapFadeProgress());
			objectSystem_.PrepareModelDraw();
			BindLighting();
		}
		if (weaponTrails && viewCamera && viewCamera == GetRenderCamera() && DrawWeaponTrails(*weaponTrails, *viewCamera)) {
			objectSystem_.PrepareModelDraw();
			BindLighting();
		}
	}
	if (progressiveEdit_ && document) {
		environmentSystem_.DrawWaterSurfaces(*document, viewCamera, skipEntityId);
		objectSystem_.DrawSprites(*document, skipEntityId);
	}
	else effectRenderSystem_.DrawScenePass(
		document,
		viewCamera,
		skipEntityId,
		environmentSystem_,
		objectSystem_,
		!(sceneManager_ && sceneManager_->IsTransitionHeld()), !IsPreparedDestinationDraw(), mainView ? GetSceneInstanceId() : 0
	);
	if (document) {
		DirectXCommon* dxCommon = Object3dCommon::GetInstance()->GetDxCommon();
		textRenderSystem_.DrawScene2D(
			*document,
			dxCommon->GetClientWidth(),
			dxCommon->GetClientHeight(),
			sceneManager_ && sceneManager_->IsDrawingEditorUIView()
		);
		// UI投影は制作サイズを使い、現在のRenderTarget viewportが画面/Monitorへ拡縮する。
		// 編集packetは明示されたUI編集Viewの描画中だけ使用する。
		const auto* view = sceneManager_ && sceneManager_->IsDrawingEditorUIView() && skipEntityId == 0 &&
			viewCamera == GetSceneViewCamera() ? GetEditorUIView() : nullptr;
		if (view) DrawEditorUI(*view, "Scene2D");
		else uiRenderSystem_.Draw(*document, objectSystem_, textRenderSystem_, "Scene2D", skipEntityId);
	}
}

bool RuntimeScene::ShouldHidePlayerModelForCamera(Camera* viewCamera) const {
	return
		viewCamera == camera_ &&
		cameraSystem_.IsFirstPersonMode();
}

bool RuntimeScene::BeginProgressiveEdit() {
	auto* document = GetSceneDocument();
	// 参照背景のあるタイトルは同期Editor入口で完成した景色と一緒に公開する。
	if (!document || document->GetVisualReference() || camera_ || debugCamera_) return false;
	auto camera = std::unique_ptr<Camera>(CreateOrbitCamera());
	auto debugCamera = std::unique_ptr<Camera>(CreateOrbitCamera());
	if (!camera || !debugCamera) return false;
	// 採用までは既定Cameraや共有Runtime Systemへ接続しない。
	cameraSystem_.Reset();
	postProcessProfileSystem_.Reset(document);
	debugSystem_.LoadSettings(document);
	camera_ = camera.release();
	debugCamera_ = debugCamera.release();
	progressiveEdit_ = true;
	return true;
}

void RuntimeScene::ActivateProgressiveEdit() noexcept {
	Object3dCommon::GetInstance()->SetDefaultCamera(camera_);
	ParticleManager::GetInstance()->SetCamera(camera_);
}

void RuntimeScene::FinalizeProgressiveEdit() noexcept {
	runtimeObjectBindings_.clear();
	monitorSystem_.Finalize();
	objectSystem_.Finalize();
	environmentSystem_.Finalize();
	lightingSystem_.Finalize();
	textRenderSystem_.Finalize();
	delete std::exchange(debugCamera_, nullptr);
	delete std::exchange(camera_, nullptr);
	progressiveEdit_ = false;
	progressiveEditLighting_ = false;
	progressiveEditLightingFailed_ = false;
	progressiveEditFirstPresented_ = progressiveEditMonitorStarted_ = progressiveEditTextStarted_ = false;
	progressiveEditTextGeneration_ = progressiveEditTextRevision_ = 0;
	progressiveEditLane_ = 0;
}

void RuntimeScene::NotifyProgressiveEditFramePresented() noexcept {
	if (progressiveEdit_) progressiveEditFirstPresented_ = true;
}

bool RuntimeScene::IsProgressiveEditDrawable(uint64_t id, bool ui) const {
	const auto* document = GetSceneDocument();
	if (!progressiveEdit_ || !document) return false;
	if (!ui) return progressiveEditLighting_ && objectSystem_.HasProgressiveEditObject(*document, id, false);
	return objectSystem_.HasProgressiveEditObject(*document, id, true) || textRenderSystem_.HasDrawableText(id);
}

void RuntimeScene::StepProgressiveEdit(const SceneRuntimePrepareBudget& budget) {
	auto* document = GetSceneDocument();
	if (!progressiveEdit_ || !document || !budget.maxItems ||
		std::chrono::steady_clock::now() >= budget.deadline) return;
	std::string diagnostic;
	if (!progressiveEditLighting_ && !progressiveEditLightingFailed_) {
		const auto step = lightingSystem_.StepPrepared(*document, budget, diagnostic);
		progressiveEditLighting_ = step == RuntimePrepareStep::Ready;
		progressiveEditLightingFailed_ = step == RuntimePrepareStep::Failed || step == RuntimePrepareStep::Unsupported;
		if (progressiveEditLightingFailed_)
			preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference, document->GetContentGeneration(),
				0, ++preparationDiagnosticSerial_, std::move(diagnostic)};
		return;
	}
	if (progressiveEditFirstPresented_) {
		auto* dx = Object3dCommon::GetInstance()->GetDxCommon();
		switch (progressiveEditLane_++ % 5) {
		case 0:
			environmentSystem_.PrepareProgressiveEditWater(*document, dx);
			return;
		case 1: {
			if (!progressiveEditMonitorStarted_) {
				monitorSystem_.Initialize(dx, SrvManager::GetInstance());
				progressiveEditMonitorStarted_ = true;
			}
			std::vector<SceneRuntimeObjectBinding> bindings;
			objectSystem_.BuildBindings(*document, bindings);
			monitorSystem_.SyncProgressiveEdit(*document, bindings);
			return;
		}
		case 2:
			if (!progressiveEditTextStarted_) {
				textRenderSystem_.Initialize(dx, GetSceneAssetId() + "_" + std::to_string(GetSceneInstanceId()));
				progressiveEditTextStarted_ = true;
			}
			textRenderSystem_.SyncProgressiveEdit(*document, true);
			return;
		default:
			break;
		}
	}
	auto remaining = budget;
	environmentSystem_.SyncProgressiveEditSkybox(*document);
	auto step = environmentSystem_.StepProgressiveEditSkybox(*camera_, remaining, diagnostic);
	if (step == RuntimePrepareStep::Ready || step == RuntimePrepareStep::WaitingForAssets)
		step = objectSystem_.StepProgressiveEditObjects(*document, *camera_, remaining, progressiveEditFirstPresented_, diagnostic);
	if (step == RuntimePrepareStep::Failed || step == RuntimePrepareStep::Unsupported) {
		preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference, document->GetContentGeneration(),
			0, ++preparationDiagnosticSerial_, std::move(diagnostic)};
	}
}

bool RuntimeScene::BeginPreparedRuntime() {
	if (!GetSceneDocument() || camera_ || debugCamera_ ||
		initialPreparationStage_ != InitialPreparationStage::Idle) return false;
	initialPreparationStage_ = InitialPreparationStage::Cameras;
#if defined(DEVELOPMENT)
	if (const auto& background = GetSceneDocument()->GetResolvedVisualBackground(); background && sceneManager_)
		sceneManager_->ObserveTitleBackground(*background, false);
#endif
	return true;
}

RuntimePrepareStep RuntimeScene::StepPreparedRuntime(
	const SceneRuntimePrepareBudget& budget, std::string& diagnostic) {
	if (initialPreparationStage_ == InitialPreparationStage::Idle) return RuntimePrepareStep::Unsupported;
	if (!budget.maxItems || !budget.maxResourceCreates || !budget.maxCopyBytes) return RuntimePrepareStep::Pending;
	if (std::chrono::steady_clock::now() >= budget.deadline) return RuntimePrepareStep::Pending;
	// 一単位だけ進める。Gameの同一deadline内でProgressを再Pumpし、フレーム待ちにしない。
	if (initialPreparationStage_ == InitialPreparationStage::Cameras) {
		// 候補のcameraは局所所有。共有Object3d/Particleの既定cameraは変更しない。
		auto camera = std::unique_ptr<Camera>(CreateOrbitCamera());
		auto debugCamera = std::unique_ptr<Camera>(CreateOrbitCamera());
		if (!camera || !debugCamera) {
			diagnostic = "Destination camera preparation failed.";
			return RuntimePrepareStep::Failed;
		}
		cameraSystem_.Reset();
		postProcessProfileSystem_.Reset(GetSceneDocument());
		debugSystem_.LoadSettings(GetSceneDocument());
		camera_ = camera.release();
		debugCamera_ = debugCamera.release();
		objectSystem_.BeginPreparedModels(*camera_);
		initialPreparationStage_ = InitialPreparationStage::Objects;
		if (budget.metrics) budget.metrics->action = "camera_ready";
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Objects) {
		const auto step = objectSystem_.StepPreparedModels(*GetSceneDocument(), physicsSystem_, budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		if (budget.metrics) budget.metrics->action = "objects_local_ready";
		if (!budget.allowRuntimeFinalize) return RuntimePrepareStep::WaitingForAssets;
		initialPreparationStage_ = InitialPreparationStage::ModelBindings;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::ModelBindings) {
		const auto step = objectSystem_.StepPreparedModelBindings(*GetSceneDocument(), physicsSystem_, budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		initialPreparationStage_ = InitialPreparationStage::Player;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Player) {
		InitializeScenePlayer(GetSceneDocument());
		runtimeObjectBindings_.clear();
		runtimeObjectBindings_.reserve(GetSceneDocument()->GetEntities().size());
		initialBindingCursor_ = 0;
		initialPreparationStage_ = InitialPreparationStage::BindingReferences;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::BindingReferences) {
		auto& entities = GetSceneDocument()->GetEntities();
		if (initialBindingCursor_ < entities.size()) {
			auto& entity = entities[initialBindingCursor_++];
			auto* runtime = objectSystem_.FindModelRuntime(entity.id);
			if (!runtime || !runtime->object) { diagnostic = "Prepared binding object is missing."; return RuntimePrepareStep::Failed; }
			runtimeObjectBindings_.push_back({entity.id,&entity,runtime->object.get(),runtime->hasCollider ? runtime->collider : nullptr,
				runtime->hasPhysicsBody ? &runtime->physicsBody : nullptr});
			if (budget.metrics) { ++budget.metrics->bound; budget.metrics->action = "binding";
				budget.metrics->lastEntity = entity.id; budget.metrics->lastIndex = initialBindingCursor_-1; }
		} else initialPreparationStage_ = InitialPreparationStage::InitialPhysics;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::InitialPhysics) {
		auto* document = GetSceneDocument();
		if (document->GetVisualReference() && !SampleTitleOpeningPose(*document, diagnostic)) return RuntimePrepareStep::Failed;
		ApplyInitialBindingPhysics(*document, true);
		attachmentSystem_.Update(*document, objectSystem_, runtimeObjectBindings_);
		cameraSystem_.UpdateTransitionHold(*document, camera_, player_, runtimeObjectBindings_);
		initialPreparationStage_ = InitialPreparationStage::Environment;
		if (budget.metrics) budget.metrics->action = "ordered_bindings_done";
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Environment) {
		const auto step = environmentSystem_.StepPreparedSkybox(*GetSceneDocument(), *camera_,
			runtimeObjectBindings_, budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		initialPreparationStage_ = InitialPreparationStage::Sprites;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Sprites) {
		const auto step = objectSystem_.StepPreparedSprites(*GetSceneDocument(), budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		textRenderSystem_.Initialize(Object3dCommon::GetInstance()->GetDxCommon(),
			GetSceneAssetId() + "_" + std::to_string(GetSceneInstanceId()));
		PrepareGameFlowTextOverrides(false);
		SyncMenuPresentationForOwnDocument();
		initialPreparationStage_ = InitialPreparationStage::Text;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Text) {
		const auto step = textRenderSystem_.StepPreparedText(*GetSceneDocument(), budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		initialPreparationStage_ = InitialPreparationStage::Lighting;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Lighting) {
		const auto step = lightingSystem_.StepPrepared(*GetSceneDocument(), budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		initialPreparationStage_ = InitialPreparationStage::Boundary;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Boundary) {
		auto* dx = Object3dCommon::GetInstance()->GetDxCommon();
		const auto step = effectRenderSystem_.StepPreparedBoundary(*dx, budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		effectRenderSystem_.SetMovementBoundary(physicsSystem_.MovementBoundsFrame(*GetSceneDocument(), false));
		monitorSystem_.Initialize(dx, SrvManager::GetInstance());
		initialPreparationStage_ = InitialPreparationStage::GroundCracks;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::GroundCracks) {
		auto* dx = Object3dCommon::GetInstance()->GetDxCommon();
		const auto step = effectRenderSystem_.StepPreparedGroundCracks(*dx, budget, diagnostic);
		if (step != RuntimePrepareStep::Ready) return step;
		initialPreparationStage_ = InitialPreparationStage::Verify;
		return RuntimePrepareStep::Progress;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Verify) {
		const auto& document = *GetSceneDocument();
		if (document.GetVisualReference() && !VerifyTitleOpeningResources(document, diagnostic))
			return RuntimePrepareStep::Failed;
		for (const auto& entity : document.GetEntities()) {
			if (!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
			if (const auto* water = SceneEntityQuery::FindEnabledComponent(entity, "WaterVolume");
				water && water->waterSurfaceEnabled) {
				diagnostic = "Destination water renderer preparation is unsupported.";
				return RuntimePrepareStep::Unsupported;
			}
			if (SceneEntityQuery::FindEnabledComponent(entity, "MonitorRenderer")) {
				diagnostic = "Destination monitor preparation is unsupported.";
				return RuntimePrepareStep::Unsupported;
			}
		}
		PrepareWeaponTrailEffects(document, false);
		PrepareSceneFractures(&document);
		initialPreparationStage_ = InitialPreparationStage::Ready;
#if defined(DEVELOPMENT)
		if (const auto& background = document.GetResolvedVisualBackground(); background && sceneManager_)
			sceneManager_->ObserveTitleBackground(*background, true);
#endif
		if (budget.metrics) budget.metrics->action = "runtime_ready";
	}
	return RuntimePrepareStep::Ready;
}

void RuntimeScene::CancelPreparedRuntime() noexcept {
#if defined(DEVELOPMENT)
	if (const auto* document = GetSceneDocument(); sceneManager_ && document && document->GetVisualReference())
		sceneManager_->CancelTitleBackgroundTiming();
#endif
	// この段階では共有Runtime systemを開始していないため、通常Finalizeは行わない。
	environmentSystem_.Finalize();
	textRenderSystem_.Finalize();
	lightingSystem_.Finalize();
	effectRenderSystem_.Finalize();
	monitorSystem_.Finalize();
	physicsSystem_.Clear();
	runtimeObjectBindings_.clear();
	if (player_) {
		player_->Finalize();
		delete std::exchange(player_, nullptr);
	}
	objectSystem_.Finalize();
	delete std::exchange(debugCamera_, nullptr);
	delete std::exchange(camera_, nullptr);
	initialPreparationStage_ = InitialPreparationStage::Idle;
	initialBindingCursor_ = 0;
}

bool RuntimeScene::TryTakePreparedTextImage(PreparedSceneTextImage& out) {
	return textRenderSystem_.TryTakePreparedImage(out);
}

bool RuntimeScene::AcceptPreparedTextImage(uint64_t id, const std::string& signature, std::string& diagnostic) {
	return textRenderSystem_.AcceptPublishedImage(id, signature, diagnostic);
}

void RuntimeScene::ActivatePreparedRuntime() noexcept {
	Object3dCommon::GetInstance()->SetDefaultCamera(camera_);
	ParticleManager::GetInstance()->SetCamera(camera_);
	const auto* document = GetSceneDocument();
	const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	if (sceneInstance_ && initialPreparationStage_ == InitialPreparationStage::Ready &&
		document && document->GetVisualReference() && (!execution || execution->IsPlaying()))
		sceneInstance_->HoldForOpeningFrame();
}

bool RuntimeScene::SampleTitleOpeningPose(SceneDocument& document, std::string& diagnostic) {
	const auto& reference = document.GetVisualReference();
	const auto* root = reference ? document.FindEntity(reference->shotRootId) : nullptr;
	const auto* animator = root ? SceneEntityQuery::FindEnabledComponent(*root, "PrefabAnimator") : nullptr;
	if (root && animator && SceneEntityQuery::IsEntityActiveInHierarchy(document, *root)) {
		const auto clip = std::find_if(animator->prefabAnimationClips.begin(), animator->prefabAnimationClips.end(),
			[](const auto& candidate) { return candidate.playOnStart; });
		if (clip != animator->prefabAnimationClips.end() && !clip->tracks.empty()) {
			// 時計を進めず、最初の描画と追従Cameraの解決に同じ0秒の姿勢を渡す。
			ScenePrefabAnimationEvaluator::ApplyClip(document, root->id, *clip, 0.0f);
			objectSystem_.RefreshTransforms(document, {root->id});
			return true;
		}
	}
	diagnostic = "Title opening: start animation is unavailable.";
	return false;
}

bool RuntimeScene::VerifyTitleOpeningResources(const SceneDocument& document, std::string& diagnostic) const {
	const auto& reference = document.GetVisualReference();
	if (!reference) return true;
	if (!objectSystem_.IsVisualBackgroundReady(document, diagnostic)) {
		if (diagnostic.empty()) diagnostic = "Title opening: referenced scenery objects are not ready.";
		return false;
	}
	const auto root = reference->shotRootId;
	const auto* cameraEntity = cameraSystem_.ActiveCameraEntity(document);
	if (!camera_ || !cameraEntity || !InWeaponBranch(document, cameraEntity->id, root)) {
		diagnostic = "Title opening: the shot camera is not active.";
		return false;
	}
	for (const auto& row : camera_->GetViewProjectionMatrix().m)
		for (float value : row) if (!std::isfinite(value)) {
			diagnostic = "Title opening: the shot camera projection is invalid.";
			return false;
		}
	bool hasShotModel = false;
	auto* textures = TextureManager::GetInstance();
	const auto published = [&](const std::string& path) {
		return textures->HasTexture(path) && textures->GetSrvHandleGPU(path).ptr != 0;
	};
	for (const auto& entity : document.GetEntities()) {
		if (!InWeaponBranch(document, entity.id, root) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
		const auto* mesh = SceneEntityQuery::FindEnabledComponent(entity, "MeshRenderer");
		if (!mesh || mesh->modelPath.empty()) continue;
		const auto* object = objectSystem_.FindObject(entity.id);
		const auto* model = ModelManager::GetInstance()->FindModel(mesh->modelPath);
		if (!object || !object->HasDrawableModel() || !model || model->HasMaterialLoadFailure()) {
			diagnostic = "Title opening: the shot model is unavailable: " + mesh->modelPath;
			return false;
		}
		for (const auto& material : model->GetMaterialSlots()) {
			if (!material.textureFilePath.empty() && !published(material.textureFilePath)) {
				diagnostic = "Title opening: the shot material is unavailable: " + material.textureFilePath;
				return false;
			}
		}
		hasShotModel = true;
	}
	if (!hasShotModel) {
		diagnostic = "Title opening: the shot has no drawable model.";
		return false;
	}
	const auto& menu = menuSystem_.GetFrame();
	if (!menu.selectedItemId || !uiRenderSystem_.HasMenu(document, menu)) {
		diagnostic = "Title opening: the initial menu has no drawable selection.";
		return false;
	}
	const auto ready = [&](const auto& groups) {
		for (const auto& group : groups) for (const auto& item : group.items) {
			const auto* entity = document.FindEntity(item.entityId);
			if (!entity) continue;
			const auto* text = SceneEntityQuery::FindEnabledComponent(*entity, "TextRenderer");
			const auto* sprite = SceneEntityQuery::FindEnabledComponent(*entity, "SpriteRenderer");
			if ((text && !text->textValue.empty() && !textRenderSystem_.HasDrawableText(entity->id)) ||
				(sprite && !sprite->texturePath.empty() &&
					(!objectSystem_.HasProgressiveEditObject(document, entity->id, true) || !published(sprite->texturePath)))) {
				diagnostic = "Title opening: the visible UI resource is unavailable: " + entity->name;
				return false;
			}
		}
		return true;
	};
	return ready(SceneUILayout::CollectPaintOrder(document, "ScreenOverlay", 0)) &&
		ready(SceneUILayout::CollectPaintOrder(document, "ScreenOverlay", 0, nullptr, menu.panelId, &menu));
}

void RuntimeScene::FailTitleOpening(std::string diagnostic) {
#if defined(DEVELOPMENT)
	if (sceneManager_) sceneManager_->CancelTitleBackgroundTiming();
#endif
	const auto* document = GetSceneDocument();
	preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference,
		document ? document->GetContentGeneration() : 0, 0, ++preparationDiagnosticSerial_, diagnostic};
	if (sceneInstance_) sceneInstance_->FailOpeningFrame(std::move(diagnostic));
}

void RuntimeScene::InitializeScenePlayer(SceneDocument* initialDocument) {
	Vector3 target = GetSceneTransform(
		initialDocument,
		"Human",
		Transform{
			{ 1.0f, 1.0f, 1.0f },
			{ 0.0f, 0.0f, 0.0f },
			{ -2.0f, 0.0f, -2.0f }
		}
	).translate;
	camera_->SetOrbitTarget(target);

	player_ = new Player();
	player_->Initialize(
		objectSystem_.FindObjectByName(initialDocument, "Player")
	);
	player_->SetTransform(GetSceneTransform(
		initialDocument,
		"Player",
		Transform{
			{ 1.0f, 1.0f, 1.0f },
			{ 0.0f, 0.0f, 0.0f },
			{ 0.0f, 1.0f, -4.0f }
		}
	));
}

void RuntimeScene::InitializeSceneBindings(SceneDocument& document, bool playing) {
	objectSystem_.BuildBindings(
		document,
		runtimeObjectBindings_
	);
	ApplyInitialBindingPhysics(document, playing);
}

void RuntimeScene::ApplyInitialBindingPhysics(SceneDocument& document, bool playing) {
	auto* owner = document.FindEntityByName("Player");
	if (playing && owner && SceneEntityQuery::FindEnabledComponent(*owner, "PlayerMovementBounds")) {
		// 初回描画と開始案内より前に、Runtimeコピーだけを範囲内へ置く。
		physicsSystem_.SyncSceneSettings(document, player_, runtimeObjectBindings_, false);
		physicsSystem_.Step(player_, runtimeObjectBindings_, 0.0f, true, &document);
		player_->PostPhysicsUpdate();
		if (player_->GetObject()) {
			SynchronizeSceneTransform(owner->transform, player_->GetObject()->GetTransform());
			objectSystem_.RefreshTransforms(document, {owner->id});
		}
	}
}

void RuntimeScene::Initialize()
{
	// PlayerはObjectSystemのObjectを借用するため、Objectを最初に構築する。
	cameraSystem_.Reset();

	camera_ = CreateOrbitCamera();
	debugCamera_ = CreateOrbitCamera();

	Object3dCommon::GetInstance()->SetDefaultCamera(camera_);
	particleSystem_.Initialize(camera_);
	SceneDocument* initialDocument = GetSceneDocument();
	postProcessProfileSystem_.Reset(initialDocument);
	debugSystem_.LoadSettings(initialDocument);
	SceneExecutionContext* initialExecutionContext = sceneManager_
		? sceneManager_->GetExecutionContext()
		: nullptr;
	const bool initialEditing =
		initialExecutionContext && initialExecutionContext->IsEditing();
	const bool initialPlaying =
		!initialExecutionContext || initialExecutionContext->IsPlaying();
	const bool hasVisualBackground = initialDocument && initialDocument->GetVisualReference();
	std::string openingDiagnostic;
#if defined(DEVELOPMENT)
	if (initialDocument && sceneManager_) {
		if (const auto& background = initialDocument->GetResolvedVisualBackground())
			sceneManager_->ObserveTitleBackground(*background, false);
	}
#endif
	objectSystem_.SyncModels(
		initialDocument,
		physicsSystem_,
		0.0f,
		initialPlaying,
		initialEditing
	);
	if (hasVisualBackground) {
		if (!objectSystem_.IsVisualBackgroundReady(*initialDocument, openingDiagnostic)) {
			if (openingDiagnostic.empty()) openingDiagnostic = "Title opening: referenced scenery objects are not ready.";
#if defined(DEVELOPMENT)
			if (sceneManager_) sceneManager_->CancelTitleBackgroundTiming();
#endif
		} else {
#if defined(DEVELOPMENT)
			if (const auto& background = initialDocument->GetResolvedVisualBackground(); background && sceneManager_)
				sceneManager_->ObserveTitleBackground(*background, true);
#endif
			if (initialPlaying && !initialEditing) SampleTitleOpeningPose(*initialDocument, openingDiagnostic);
		}
	}

	InitializeScenePlayer(initialDocument);

	environmentSystem_.Initialize(
		Object3dCommon::GetInstance()->GetDxCommon()
	);
	if (initialDocument) {
		if (initialPlaying) PrepareWeaponTrailEffects(*initialDocument, true);
		if (initialPlaying && !initialEditing) PrepareSceneFractures(initialDocument);
		if (initialPlaying && std::any_of(initialDocument->GetEntities().begin(), initialDocument->GetEntities().end(),
			[](const SceneEntity& entity) {
				const auto* director = SceneEntityQuery::FindEnabledComponent(entity, "GameFlowDirector");
				return director && director->gameFlowMilestoneSpawnPolicy == "DistributedOffscreen";
			})) TextureManager::GetInstance()->LoadTexture(kEnemyDirectionTexture);
		if (initialPlaying) PrepareUpgradeHudAssets(*initialDocument, uiRenderSystem_);
		InitializeSceneBindings(*initialDocument, initialPlaying);
		environmentSystem_.Sync(
			initialDocument,
			runtimeObjectBindings_
		);
	}

	lightingSystem_.Initialize(
		Object3dCommon::GetInstance()->GetDxCommon(),
		SrvManager::GetInstance()
	);
	lightingSystem_.Sync(initialDocument);
	monitorSystem_.Initialize(
		Object3dCommon::GetInstance()->GetDxCommon(),
		SrvManager::GetInstance()
	);

	effectRenderSystem_.Initialize(
		Object3dCommon::GetInstance()->GetDxCommon()
	);
	if (initialDocument) {
		effectRenderSystem_.SetMovementBoundary(physicsSystem_.MovementBoundsFrame(*initialDocument, initialEditing));
	}
	textRenderSystem_.Initialize(
		Object3dCommon::GetInstance()->GetDxCommon(),
		GetSceneAssetId() + "_" + std::to_string(GetSceneInstanceId())
	);
	PrepareGameFlowTextOverrides(false);

	if (hasVisualBackground) {
		if (openingDiagnostic.empty() && initialPlaying && !initialEditing) {
			cameraSystem_.UpdateTransitionHold(*initialDocument, camera_, player_, runtimeObjectBindings_);
			SyncMenuPresentationForOwnDocument();
			objectSystem_.SyncSprites(initialDocument);
			textRenderSystem_.Sync(initialDocument, &statSystem_);
			if (VerifyTitleOpeningResources(*initialDocument, openingDiagnostic) && sceneInstance_)
				sceneInstance_->HoldForOpeningFrame();
		}
		if (!openingDiagnostic.empty()) FailTitleOpening(std::move(openingDiagnostic));
	}
}

void RuntimeScene::ClearUiRuntime() {
	ClearCameraOptions();
	upgradeFaultPanel_ = 0;
	upgradeSparkleOpenSerial_ = upgradeSparkleSelectedItemId_ = 0;
	upgradeSparkleElapsed_ = 0.0f;
	textRenderSystem_.SetUpgradeTextOverrides({});
	gamePauseSystem_.Clear();
	pendingUiAudioRequests_.clear();
	menuSystem_.Clear(); eventSystem_.ClearMenuInput(); pendingMenuRequests_.clear(); deferredMenuPulses_.clear();
	uiTransitionSource_ = {}; uiLoadReservation_ = kInvalidSceneInstanceId; uiControl_ = {};
	uiTerminalAttempted_ = false;
    replayCompletion_ = {}; replayMenuSource_ = {}; replayMenuDrawToken_ = {};
    replayMenuPresented_ = false;
}
void RuntimeScene::ReportMenuFailure(const std::string& detail) {
	const auto* document = GetSceneDocument();
	preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference, document ? document->GetContentGeneration() : 0,
		menuSystem_.GetFrame().panelId, ++preparationDiagnosticSerial_, detail};
	Logger::Log("[MenuRuntime] " + detail + "\n");
}
void RuntimeScene::SyncGamePause(const SceneDocument& document) {
	std::string error;
	const auto invalidRoot = gamePauseSystem_.Sync(document, menuSystem_, sceneManager_ && sceneManager_->CanPauseGame(), error);
	if (invalidRoot) {
		menuSystem_.RemoveBranch(document, invalidRoot);
		// 不正branchの下に残ったrootの停止理由を同Frameで復元する。
		std::string remainingError;
		gamePauseSystem_.Sync(document, menuSystem_, sceneManager_ && sceneManager_->CanPauseGame(), remainingError);
		eventSystem_.RearmMenuKeys();
		ReportMenuFailure(error);
	}
	uiControl_.gamePaused = gamePauseSystem_.IsPaused() ||
		milestoneUpgradePresentation_.phase == SceneMilestoneUpgradePresentation::Phase::Flying;
	uiControl_.pauseBgm = gamePauseSystem_.PausesBgm();
}
void RuntimeScene::ApplyPendingUiAudio() {
	const auto requests = std::exchange(pendingUiAudioRequests_, {});
	if (const auto* document = GetSceneDocument()) audioSystem_.ApplyRequests(*document, requests);
}
void RuntimeScene::ApplyUiRequests(const SceneDocument& document, const std::vector<SceneUiActionRequest>& requests) {
	for (const auto& request : requests) {
		if (uiTransitionSource_.requestSerial || uiTerminalAttempted_) break;
		if (runUpgradeSystem_.Committed()) break;
		if (!menuSystem_.IsSourceValid(document, request.source)) continue;
        if (request.origin == SceneUiActionRequest::Origin::ReplayCompletion) {
            // 通常Eventの出所検証を緩めず、自然完了一回から来たOpenだけ追加で許可する。
            SceneDeathReplayStatus status;
            if (!replayCompletion_.deathSerial || request.replayCompletion != replayCompletion_ ||
                !deathReplaySystem_.TryGetStatus(replayCompletion_.owner,status) || status.phase!=SceneDeathReplayPhase::FinishedHold ||
                replayMenuSource_.panelId || request.action.type!="OpenMenu") continue;
            const auto* target=document.FindEntity(request.action.targetEntityId);
            const auto* panel=target && UiEntityActive(document,target) ? SceneEntityQuery::FindEnabledComponent(*target,"MenuPanel") : nullptr;
            std::string issue;
            const auto* pause=SceneGamePauseSystem::FindSettings(document,request.action.targetEntityId,issue);
            const auto* canvas=target ? SceneEntityQuery::FindEnabledComponent(*target,"UICanvas") : nullptr;
            bool selectable=false;
            if (panel) for (uint64_t id : panel->menuItemEntityIds) {
                const auto* itemOwner=document.FindEntity(id);
                const auto* item=itemOwner && UiEntityActive(document,itemOwner) ? SceneEntityQuery::FindEnabledComponent(*itemOwner,"MenuItem") : nullptr;
                selectable |= item && item->menuInteractable;
            }
            if (!panel || panel->menuInitiallyOpen || pause || !issue.empty() || !canvas || canvas->uiRenderSpace!="ScreenOverlay" || !selectable) {
                ReportMenuFailure("MenuRuntime:ReplayPanel"); continue;
            }
        } else if (deathReplayStarted_.serial && replayHistory_.Status().phase!=SceneReplayHistoryPhase::Idle) {
            SceneDeathReplayStatus status;
            if (deathReplaySystem_.TryGetStatus(deathReplayStarted_.owner,status) &&
                status.phase!=SceneDeathReplayPhase::Waiting && status.phase!=SceneDeathReplayPhase::Failed &&
                (!replayMenuPresented_ || request.source.panelId!=replayMenuSource_.panelId ||
                 request.source.openSerial!=replayMenuSource_.openSerial)) continue;
        }
		const auto* owner = document.FindEntity(request.ownerEntityId);
		if (!owner) continue;
		if (request.origin == SceneUiActionRequest::Origin::PanelStandard) {
			const auto* panel = SceneEntityQuery::FindEnabledComponent(*owner, "MenuPanel");
			const auto& action = request.action;
			if (!panel || panel->menuInputMode != "Standard" || owner->id != menuSystem_.GetFrame().panelId ||
				request.source.panelId != owner->id || request.source.openSerial != menuSystem_.GetFrame().openSerial ||
				action.targetEntityId != owner->id || (action.type != "SelectPreviousMenuItem" && action.type != "SelectNextMenuItem" &&
					action.type != "ConfirmMenuItem" && action.type != "CancelMenu")) continue;
		} else if (!SceneEntityQuery::FindEnabledComponent(*owner, "EventTrigger")) continue;
		if (!UiEntityActive(document, owner)) continue;
		uiControl_.blockGameplayInput = true;
		const auto& action = request.action;
		const auto before = menuSystem_.GetSource();
		uint64_t targetPanelId = action.targetEntityId;
		if (action.type == "PauseGame" || action.type == "ResumeGame") {
			const auto* target = document.FindEntity(action.targetEntityId);
			const auto* pause = target && UiEntityActive(document, target) ? SceneEntityQuery::FindEnabledComponent(*target, "GamePause") : nullptr;
			if (!pause) { ReportMenuFailure("MenuRuntime:PauseInvalidPanel"); continue; }
			targetPanelId = pause->gamePausePanelEntityId;
		}
		const uint64_t upgradePanel = upgradeFaultPanel_ ? upgradeFaultPanel_ : runUpgradeSystem_.SelectionPanel();
		if (upgradePanel && targetPanelId == upgradePanel &&
			(action.type == "CloseMenu" || action.type == "ResumeGame" || action.type == "CancelMenu")) {
			ReportMenuFailure("UpgradeSelection:Close"); continue;
		}
		if (action.type == "SelectRunUpgrade" || action.type == "ConfirmRunUpgrade") {
			// 保留通知が背面Panelへ届いても確定しない。現在の最前面と同じ開き直し世代だけ許可する。
			if (request.source.panelId != menuSystem_.GetFrame().panelId || request.source.openSerial != menuSystem_.GetFrame().openSerial) continue;
			bool accepted = !upgradeFaultPanel_ && request.confirmedItemId && targetPanelId == runUpgradeSystem_.SelectionPanel() &&
				gameFlowSystem_.MatchesUpgrade(document, runUpgradeSystem_.SelectionToken()) && !deathSystem_.IsDefeated();
			if (accepted) {
				const auto& token = gameFlowSystem_.UpgradeToken();
				accepted = action.type == "SelectRunUpgrade"
					? runUpgradeSystem_.Select(document, request.source, token, request.confirmedItemId)
					: runUpgradeSystem_.TryConfirm(document, statSystem_, request.source, token, request.confirmedItemId);
				if (accepted && action.type == "ConfirmRunUpgrade" && runUpgradeSystem_.Committed())
					gameFlowSystem_.CommitMilestonePickup(token);
			}
			if (!accepted) {
				if (gameFlowSystem_.IsAwaitingUpgrade() && !gameFlowSystem_.UsesMilestonePickups()) FailUpgradeSelection("UpgradeSelection:Apply");
				else ReportMenuFailure("UpgradeSelection:Apply");
			}
			continue;
		}
		if (deathSystem_.IsDefeated() && (action.type == "PauseGame" || action.type == "OpenMenu")) {
			const auto* panel = document.FindEntity(targetPanelId);
			if (action.type == "PauseGame" || (panel && SceneEntityQuery::FindEnabledComponent(*panel, "GamePause"))) {
				ReportMenuFailure("DeathResponse:PauseBlocked"); continue;
			}
		}
		SceneMenuCommandType type{};
		bool menuCommand = true;
		if (action.type == "OpenMenu") type = SceneMenuCommandType::Open;
		else if (action.type == "CloseMenu") type = SceneMenuCommandType::Close;
		else if (action.type == "SelectPreviousMenuItem") type = SceneMenuCommandType::Previous;
		else if (action.type == "SelectNextMenuItem") type = SceneMenuCommandType::Next;
		else if (action.type == "ConfirmMenuItem") type = SceneMenuCommandType::Confirm;
		else if (action.type == "CancelMenu") type = SceneMenuCommandType::Cancel;
		else menuCommand = false;
		if (action.type == "PauseGame") { type = SceneMenuCommandType::Open; menuCommand = true; }
		if (action.type == "ResumeGame") {
			// 互換のResumeはその理由を所有するrootだけを対象にし、上の確認も閉じる。
			if (menuSystem_.GetOpenSource(targetPanelId).panelId) menuSystem_.RemoveBranch(document, targetPanelId);
			SyncGamePause(document); eventSystem_.RearmMenuKeys(); continue;
		}
		if (menuCommand) {
			if (type == SceneMenuCommandType::Open) {
				std::string error;
				const auto* setting = SceneGamePauseSystem::FindSettings(document, targetPanelId, error);
				if (setting && !sceneManager_->CanPauseGame()) error = "MenuRuntime:PauseUnsupportedScene";
				if (!error.empty()) { ReportMenuFailure(error); continue; }
			}
			if (!menuSystem_.Apply(document, SceneMenuCommand{request.source, type, targetPanelId})) {
				const auto issue = menuSystem_.ConsumeDiagnostic();
				ReportMenuFailure(issue.empty() ? "MenuRuntime:InvalidPanel" : issue);
			}
            if (request.origin==SceneUiActionRequest::Origin::ReplayCompletion) {
                const auto opened=menuSystem_.GetSource();
                if (opened.panelId==targetPanelId) {
                    replayMenuSource_=opened; replayMenuPresented_=false;
                    eventSystem_.RearmMenuKeys();
                }
            }
			SyncGamePause(document);
		} else if (action.type == "ExitGame") {
			uiTerminalAttempted_ = true;
			eventSystem_.RearmMenuKeys();
			if (!sceneManager_->RequestGameExit(GetSceneInstanceId(), document.GetContentGeneration()))
				ReportMenuFailure("MenuRuntime:ExitRejected");
			break;
		} else if (action.type == "SceneTransition") {
			uiTerminalAttempted_ = true;
			auto source = request.source; source.requestSerial = nextUiTransitionSerial_++;
			bool accepted = false;
			if (!action.sceneId.empty() && action.transitionAssetPath.empty()) {
				uiLoadReservation_ = sceneManager_->RequestUiSceneTransition(source, action.sceneId);
				accepted = uiLoadReservation_ != kInvalidSceneInstanceId;
			} else if (!action.sceneId.empty()) {
				accepted = sceneManager_->RequestPresentedTransition({GetSceneInstanceId(), action.sceneId, action.transitionAssetPath, source});
			}
			if (accepted) { uiTransitionSource_ = source; eventSystem_.RearmMenuKeys(); }
			else { eventSystem_.RearmMenuKeys(); ReportMenuFailure("MenuRuntime:TransitionFailed"); break; }
		} else {
			const auto* target = document.FindEntity(action.targetEntityId);
			if (action.type == "PlayAudio" || action.type == "StopAudio" || action.type == "PauseAudio" || action.type == "ResumeAudio") {
				if (!UiEntityActive(document, target) || !SceneEntityQuery::FindEnabledComponent(*target, "AudioSource")) { ReportMenuFailure("MenuRuntime:InvalidTarget"); continue; }
				const auto kind = action.type == "PlayAudio" ? SceneAudioRequestType::Play : action.type == "StopAudio" ? SceneAudioRequestType::Stop :
					action.type == "PauseAudio" ? SceneAudioRequestType::Pause : SceneAudioRequestType::Resume;
				pendingUiAudioRequests_.push_back({kind, target->id});
			} else if (action.type == "PlayTextMotion" || action.type == "StopTextMotion" || action.type == "ResetTextMotion") {
				if (!UiEntityActive(document, target) || !SceneEntityQuery::FindEnabledComponent(*target, "TextMotion")) { ReportMenuFailure("MenuRuntime:InvalidTarget"); continue; }
				if (action.type == "PlayTextMotion") {
					if (!textMotionSystem_.Play(document, target->id, action.textMotionClipId)) ReportMenuFailure("MenuRuntime:InvalidTarget");
				} else if (action.type == "StopTextMotion") textMotionSystem_.Stop(target->id);
				else textMotionSystem_.Reset(target->id);
			} else ReportMenuFailure("MenuRuntime:UnsupportedAction " + action.type);
		}
		const auto after = menuSystem_.GetSource();
		if (before.panelId != after.panelId || before.openSerial != after.openSerial) eventSystem_.RearmMenuKeys();
	}
}
void RuntimeScene::ClearCameraOptions() {
	cameraOptions_.reset();
	textRenderSystem_.SetCameraOptionsTextOverrides({});
}

void RuntimeScene::SyncCameraOptions(const SceneDocument& document) {
	const auto source = menuSystem_.GetSource();
	const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	const auto* owner = document.FindEntity(source.panelId);
	const auto* options = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "GameCameraOptions") : nullptr;
	if (!options || !source.openSerial || !sceneManager_ || sceneManager_->IsTransitionHeld() ||
		(execution && execution->IsEditing()) || GetSceneInstanceId() != sceneManager_->GetActiveSceneInstanceId() ||
		!menuSystem_.IsSourceValid(document, source)) {
		ClearCameraOptions();
		return;
	}
	const bool samePanel = cameraOptions_ && SameOpenMenu(cameraOptions_->source, source);
	if (!samePanel || cameraOptions_->source.revision != source.revision) {
		if (*SceneValidator::GameCameraOptionsIssue(document, *owner, *options)) {
			ClearCameraOptions();
			return;
		}
		if (!samePanel) cameraOptions_ = CameraOptionsDraft{source, cameraPreferences_.Values(), {}};
		auto& bound = *cameraOptions_;
		bound.source = source;
		bound.adjustment = {};
		bound.items = {options->cameraOptionsSensitivityItemId, options->cameraOptionsInvertPitchItemId,
			options->cameraOptionsInvertYawItemId, options->cameraOptionsDefaultsItemId,
			options->cameraOptionsApplyItemId, options->cameraOptionsBackItemId};
		for (size_t i = 0; i < bound.labels.size(); ++i) {
			const auto id = bound.items[i];
			const auto* item = SceneEntityQuery::FindEnabledComponent(*document.FindEntity(id), "MenuItem");
			bound.labels[i] = item->menuLabelEntityId ? item->menuLabelEntityId : id;
		}
		bound.statusText = options->cameraOptionsStatusTextId;
		bound.hpDisplayItem = options->cameraOptionsHpDisplayItemId;
		bound.hpDisplayLabel = 0;
		if (const auto* hpOwner = document.FindEntity(bound.hpDisplayItem)) {
			if (const auto* item = SceneEntityQuery::FindEnabledComponent(*hpOwner, "MenuItem"))
				bound.hpDisplayLabel = item->menuLabelEntityId ? item->menuLabelEntityId : hpOwner->id;
		}
	}
	const auto& draft = *cameraOptions_;
	const auto inversionText = [](const std::optional<bool>& value) {
		return value ? (*value ? "オン" : "オフ") : "デフォルト";
	};
	const auto sensitivity = std::to_string(CameraSensitivityPercent(draft.values.sensitivityScale)) + "%";
	std::unordered_map<uint64_t, std::string> overrides{
		{draft.labels[0], "操作感度  " + sensitivity},
		{draft.labels[1], std::string("上下反転  ") + inversionText(draft.values.invertPitch)},
		{draft.labels[2], std::string("左右反転  ") + inversionText(draft.values.invertYaw)},
		{draft.statusText, draft.status.empty() ? "↑↓ 項目　A/← 下げる　D/→ 上げる" : draft.status}
	};
	if (draft.hpDisplayLabel) overrides.emplace(draft.hpDisplayLabel,
		draft.values.hpDisplayMode == HpDisplayMode::Battery ? "HP表示  電池" : "HP表示  数値");
	textRenderSystem_.SetCameraOptionsTextOverrides(std::move(overrides));
}

void RuntimeScene::UpdateCameraOptionsAdjustment(const SceneDocument& document, float deltaTime, bool allowed, bool otherMenuOperation) {
	if (!cameraOptions_) return;
	auto& draft = *cameraOptions_;
	auto& adjustment = draft.adjustment;
	const auto source = menuSystem_.GetSource();
	const auto& frame = menuSystem_.GetFrame();
	auto* input = Input::GetInstance();
	if (!allowed || !input || !SameOpenMenu(source, draft.source) || source.revision != draft.source.revision ||
		!menuSystem_.IsSourceValid(document, source)) {
		adjustment = {};
		return;
	}
	const auto item = frame.selectedItemId;
	if (otherMenuOperation || adjustment.item != item) adjustment = {item};
	constexpr uint8_t adjustmentKeys[] = {DIK_A, DIK_LEFT, DIK_D, DIK_RIGHT};
	uint8_t key = 0;
	for (uint8_t candidate : adjustmentKeys) {
		if (!input->PushKey(candidate)) continue;
		if (key) {
			// 同時押しから片方だけ離しても、残ったキーを新しい押下扱いにしない。
			adjustment = {item};
			return;
		}
		key = candidate;
	}
	if (!key) {
		adjustment = {item, 0, true};
		return;
	}
	if (!adjustment.armed) return;
	const int direction = key == DIK_A || key == DIK_LEFT ? -1 : 1;
	const bool fresh = key != adjustment.key;
	int points = fresh ? 1 : 0;
	if (fresh) {
		adjustment.key = key;
		adjustment.heldSeconds = 0.0;
	} else if (item == draft.items[0] && std::isfinite(deltaTime) && deltaTime > 0.0f) {
		const double previous = adjustment.heldSeconds;
		adjustment.heldSeconds = (std::min)(previous + deltaTime, 8.0);
		points = CameraSensitivityRepeats(adjustment.heldSeconds) - CameraSensitivityRepeats(previous);
	}
	if (!points) return;
	if (item == draft.items[0]) {
		if (!AdjustCameraSensitivity(draft.values.sensitivityScale, direction * points)) return;
	} else if (item == draft.items[1] || item == draft.items[2]) {
		auto& value = item == draft.items[1] ? draft.values.invertPitch : draft.values.invertYaw;
		// 左からオフ・デフォルト・オン。反転は押した瞬間の一段だけを処理する。
		const int current = value ? (*value ? 1 : -1) : 0;
		const int next = std::clamp(current + direction, -1, 1);
		if (next == current) return;
		if (next == 0) value.reset();
		else value = next > 0;
	} else if (item && item == draft.hpDisplayItem) {
		draft.values.hpDisplayMode = direction < 0 ? HpDisplayMode::Numeric : HpDisplayMode::Battery;
	} else return;
	draft.status.clear();
	SyncCameraOptions(document);
}

bool RuntimeScene::ProcessCameraOptionsPulse(const SceneDocument& document, const SceneMenuPulse& pulse, bool allowed) {
	const auto* owner = document.FindEntity(pulse.source.panelId);
	const auto* options = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "GameCameraOptions") : nullptr;
	if (!options) return false;
	const auto source = menuSystem_.GetSource();
	// 通常のMenu通知へ二重に流さず、最前面の同じopenSerialに限って操作する。
	if (!allowed || !SameOpenMenu(pulse.source, source)) return true;
	const auto close = [&] {
		if (!menuSystem_.Apply(document, {source, SceneMenuCommandType::Close, source.panelId})) return;
		ClearCameraOptions();
		eventSystem_.RearmMenuKeys();
		menuSystem_.ResetPointer();
		uiControl_.blockGameplayInput = uiTerminalAttempted_ = true;
		SyncGamePause(document);
	};
	if (pulse.type == SceneMenuPulseType::Cancelled) {
		close();
		return true;
	}
	SyncCameraOptions(document);
	if (!cameraOptions_) {
		ReportMenuFailure("GameCameraOptions:InvalidReferences");
		return true;
	}
	auto& draft = *cameraOptions_;
	draft.adjustment = {};
	const auto cycleInvert = [](std::optional<bool>& value) {
		if (!value) value = false;
		else if (!*value) value = true;
		else value.reset();
	};
	if (pulse.itemId == draft.items[0]) {
		AdjustCameraSensitivity(draft.values.sensitivityScale, 1);
	} else if (pulse.itemId == draft.items[1]) cycleInvert(draft.values.invertPitch);
	else if (pulse.itemId == draft.items[2]) cycleInvert(draft.values.invertYaw);
	else if (pulse.itemId == draft.items[3]) draft.values = {};
	else if (pulse.itemId == draft.items[4]) {
		const auto result = cameraPreferences_.Save(draft.values);
		if (result == GameCameraPreferences::SaveResult::Saved) {
			close();
			return true;
		}
		draft.status = result == GameCameraPreferences::SaveResult::UnsupportedSchema
			? "このバージョンでは、保存されている設定を更新できません。"
			: "保存できませんでした。もう一度お試しください。";
		SyncCameraOptions(document);
		return true;
	} else if (pulse.itemId == draft.items[5]) {
		close();
		return true;
	} else if (draft.hpDisplayItem && pulse.itemId == draft.hpDisplayItem) {
		draft.values.hpDisplayMode = draft.values.hpDisplayMode == HpDisplayMode::Numeric ? HpDisplayMode::Battery : HpDisplayMode::Numeric;
	} else return true;
	draft.status.clear();
	SyncCameraOptions(document);
	return true;
}

void RuntimeScene::ProcessMenuPulses(const SceneDocument& document, const std::vector<SceneMenuPulse>& pulses, bool allowed) {
	// pulse順を固定し、Cancel通知が閉じたPanelの後続Confirmedを失効させる。
	for (const auto& pulse : pulses) {
		if (uiTransitionSource_.requestSerial || uiTerminalAttempted_ || !menuSystem_.IsSourceValid(document, pulse.source)) continue;
		if (ProcessCameraOptionsPulse(document, pulse, allowed)) continue;
		if (pulse.type == SceneMenuPulseType::ItemConfirmed && runUpgradeSystem_.DetailsItemId() &&
			pulse.itemId == runUpgradeSystem_.DetailsItemId() && pulse.source.panelId == runUpgradeSystem_.SelectionPanel()) {
			const bool canToggle = allowed && SameOpenMenu(pulse.source, menuSystem_.GetSource()) &&
				!runUpgradeSystem_.Committed() && !deathSystem_.IsDefeated() &&
				gameFlowSystem_.MatchesUpgrade(document, runUpgradeSystem_.SelectionToken());
			if (canToggle && cameraPreferences_.SaveUpgradeDetails(!cameraPreferences_.Values().upgradeDetails) !=
				GameCameraPreferences::SaveResult::Saved)
				ReportMenuFailure("UpgradeSelection:SaveDetails");
			continue;
		}
		ApplyUiRequests(document, eventSystem_.EvaluateUiNotifications(document, {pulse}, 0.0f));
		const auto before = menuSystem_.GetSource();
		if (!uiTransitionSource_.requestSerial && !uiTerminalAttempted_) menuSystem_.CompleteCancel(document, pulse);
		SyncGamePause(document);
		const auto after = menuSystem_.GetSource();
		if (before.panelId != after.panelId || before.openSerial != after.openSerial) eventSystem_.RearmMenuKeys();
	}
	// 通知Actionが作った通知は次Frame。一つの出所/種類/Itemは一回に畳み、再帰を作らない。
	for (const auto& pulse : menuSystem_.ConsumePulses()) {
		const bool duplicate = std::any_of(deferredMenuPulses_.begin(), deferredMenuPulses_.end(), [&](const auto& old) {
			return old.type == pulse.type && old.itemId == pulse.itemId && old.source.panelId == pulse.source.panelId &&
				old.source.openSerial == pulse.source.openSerial && old.source.generation == pulse.source.generation;
		});
		if (!duplicate) deferredMenuPulses_.push_back(pulse);
	}
}
void RuntimeScene::PrepareMenuInput(float deltaTime, bool allowed) {
	uiTerminalAttempted_ = false;
	const auto* context = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	auto* document = GetSceneDocument();
	const bool active = sceneManager_ && GetSceneInstanceId() == sceneManager_->GetActiveSceneInstanceId();
	if (!document || !active || (context && context->IsEditing())) {
		runUpgradeSystem_.Clear();
		ClearUiRuntime(); textRenderSystem_.SetMenuColorOverrides({}); return;
	}
	runUpgradeSystem_.Sync(*document, GetSceneInstanceId());
	if (deathSystem_.IsBlocked(runUpgradeSystem_.GetModifiers().playerEntityId) || gameFlowSystem_.IsFinished()) runUpgradeSystem_.Clear();
	if (menuSystem_.GetFrame().instanceId != GetSceneInstanceId() || menuSystem_.GetFrame().generation != document->GetContentGeneration()) ClearUiRuntime();
	const auto oldTop = menuSystem_.GetSource();
	menuSystem_.Sync(*document, GetSceneInstanceId());
	uiControl_ = {GetSceneInstanceId(), document->GetContentGeneration(), oldTop.panelId != 0 || menuSystem_.GetFrame().panelId != 0 || uiTransitionSource_.requestSerial != 0};
	SyncGamePause(*document);
	const auto top = menuSystem_.GetSource();
	if (oldTop.panelId != top.panelId || oldTop.openSerial != top.openSerial) eventSystem_.RearmMenuKeys();
	if (sceneManager_->IsTransitionHeld()) ClearCameraOptions();
	if ((context && context->IsPaused()) || sceneManager_->IsTransitionHeld()) {
		if (cameraOptions_) cameraOptions_->adjustment = {};
		eventSystem_.RearmMenuKeys(); menuSystem_.ResetPointer(); return;
	}
	if (milestoneUpgradePresentation_.phase == SceneMilestoneUpgradePresentation::Phase::Flying && !gamePauseSystem_.IsPaused()) {
		uiControl_.blockGameplayInput = true;
		menuPointer_ = {};
		menuSystem_.ResetPointer();
		// 飛来中に予約できる操作は既存のPauseだけ。閉じた三択にキーやポインター操作を渡さない。
		auto input = eventSystem_.EvaluateUiInput(*document, menuSystem_.GetFrame(), 0.0f, allowed && !uiTransitionSource_.requestSerial);
		std::erase_if(input, [&](const auto& request) {
			const auto& action = request.action;
			if (action.type == "PauseGame") return false;
			std::string issue;
			return action.type != "OpenMenu" || !SceneGamePauseSystem::FindSettings(*document, action.targetEntityId, issue);
		});
		ApplyUiRequests(*document, input);
		SyncGamePause(*document);
		return;
	}
	SyncUpgradeSelection(*document, false, allowed && !uiTransitionSource_.requestSerial);
	const auto upgradePresentation = BuildUpgradePresentation(*document);
	menuSystem_.SetPresentation(*document, upgradePresentation.hiddenRoots, upgradePresentation.disabledItems);
	if (uiTransitionSource_.requestSerial) {
		bool failed = false; std::string diagnostic;
		if (uiLoadReservation_ != kInvalidSceneInstanceId) {
			SceneLoadOutcome outcome;
			if (sceneManager_->ConsumeLoadOutcome(uiLoadReservation_, outcome)) { failed = outcome.status == SceneLoadStatus::Failed; diagnostic = outcome.diagnostic; }
		} else {
			SceneUiTransitionOutcome outcome;
			if (sceneManager_->ConsumeUiTransitionOutcome(uiTransitionSource_, outcome)) { failed = outcome.status == SceneUiTransitionStatus::Failed; diagnostic = outcome.diagnostic; }
		}
		if (failed) {
			uiTerminalAttempted_ = true;
			uiTransitionSource_ = {}; uiLoadReservation_ = kInvalidSceneInstanceId; eventSystem_.RearmMenuKeys();
			ReportMenuFailure("MenuRuntime:TransitionFailed " + diagnostic);
		}
	}
    // 完了は世界停止中もUI側で消費する。非表示/Pause中はSequenceに保留したままにする。
    if (allowed && replayPresentationAllowed_ && !uiTransitionSource_.requestSerial && deathReplaySystem_.ConsumeReplayCompleted()) {
        replayCompletion_={deathReplayStarted_.instance,deathReplayStarted_.generation,deathReplayStarted_.owner,deathReplayStarted_.serial};
        const auto* replayOwner=document->FindEntity(replayCompletion_.owner);
        if (replayCompletion_.instance==GetSceneInstanceId() && replayCompletion_.generation==document->GetContentGeneration() &&
            replayOwner && UiEntityActive(*document,replayOwner) && SceneEntityQuery::FindEnabledComponent(*replayOwner,"DeathReplay")) {
            std::string diagnostic;
            const auto requests=eventSystem_.EvaluateReplayCompletion(*document,menuSystem_.GetSource(),replayCompletion_,diagnostic);
            if (!diagnostic.empty()) ReportMenuFailure(diagnostic);
            else ApplyUiRequests(*document,requests);
        }
    }
    if (deathReplayStarted_.serial && replayHistory_.Status().phase!=SceneReplayHistoryPhase::Idle) {
        SceneDeathReplayStatus replayStatus;
        if (deathReplaySystem_.TryGetStatus(deathReplayStarted_.owner,replayStatus) &&
            replayStatus.phase!=SceneDeathReplayPhase::Waiting && replayStatus.phase!=SceneDeathReplayPhase::Failed) {
            const auto current=menuSystem_.GetSource();
            allowed = allowed && replayPresentationAllowed_ && replayMenuPresented_ && current.panelId==replayMenuSource_.panelId &&
                current.openSerial==replayMenuSource_.openSerial && current.generation==replayMenuSource_.generation;
        }
    }
	// 通知clockは一Frame一回。入力非許可中はUIのonce/cooldownを進めない。
	eventSystem_.EvaluateUiNotifications(*document, {}, allowed ? deltaTime : 0.0f);
	auto pending = std::exchange(pendingMenuRequests_, {});
	ApplyUiRequests(*document, pending);
	auto deferred = std::exchange(deferredMenuPulses_, {});
	// Gameplay要求が生成した通知も、このprepassの一回評価へ含める。
	auto pendingPulses = menuSystem_.ConsumePulses();
	deferred.insert(deferred.end(), pendingPulses.begin(), pendingPulses.end());
	ProcessMenuPulses(*document, deferred, allowed);
	const auto input = eventSystem_.EvaluateUiInput(*document, menuSystem_.GetFrame(), deltaTime, allowed && !uiTransitionSource_.requestSerial && !uiTerminalAttempted_);
	ApplyUiRequests(*document, input);
	ProcessMenuPulses(*document, menuSystem_.ConsumePulses(), allowed);
	auto pointer = std::exchange(menuPointer_, {});
	// 既存UI要求を先に処理。同Frameのキー/通知から二重に決定しない。
	pointer.allowed = pointer.allowed && allowed && input.empty() && pending.empty() && deferred.empty() &&
		!uiTransitionSource_.requestSerial && !uiTerminalAttempted_ && !runUpgradeSystem_.Committed() && !upgradeFaultPanel_;
	menuSystem_.ApplyPointer(*document, pointer);
	ProcessMenuPulses(*document, menuSystem_.ConsumePulses(), allowed);
	// 既存の選択・確定・取消・マウスを先に処理し、保持入力は残った同一パネルと行だけに適用する。
	UpdateCameraOptionsAdjustment(*document, deltaTime, allowed && !uiTransitionSource_.requestSerial && !uiTerminalAttempted_,
		!input.empty() || !pending.empty() || !deferred.empty());
	const auto* pointerOwner = document->FindEntity(menuSystem_.GetFrame().panelId);
	const auto* pointerPanel = pointerOwner ? SceneEntityQuery::FindEnabledComponent(*pointerOwner, "MenuPanel") : nullptr;
	uiControl_.pointerMenuOpen = pointerPanel && pointerPanel->menuInputMode == "Pointer";
	uiControl_.blockGameplayInput |= menuSystem_.GetFrame().panelId != 0 || uiTransitionSource_.requestSerial != 0;
	// 候補を選び直した時だけ粒の時計を始め直す。ホバーや決定ボタンへの移動は選択に影響しない。
	const auto selection = menuSystem_.GetOpenSource(runUpgradeSystem_.SelectionPanel());
	const auto selected = selection.openSerial && !runUpgradeSystem_.Committed() ? runUpgradeSystem_.SelectedItemId() : 0;
	if (selection.openSerial != upgradeSparkleOpenSerial_ || selected != upgradeSparkleSelectedItemId_)
		upgradeSparkleElapsed_ = 0.0f;
	else if (selected && selection.panelId == menuSystem_.GetFrame().panelId && allowed && std::isfinite(deltaTime))
		upgradeSparkleElapsed_ += (std::max)(0.0f, deltaTime);
	upgradeSparkleOpenSerial_ = selection.openSerial;
	upgradeSparkleSelectedItemId_ = selected;
	SyncGamePause(*document);
	if (const auto issue = menuSystem_.ConsumeDiagnostic(); !issue.empty()) ReportMenuFailure(issue);
}
void RuntimeScene::SyncMenuPresentation() {
	const auto* context = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	auto* document = GetSceneDocument();
	if (!document || !sceneManager_ || GetSceneInstanceId() != sceneManager_->GetActiveSceneInstanceId() || (context && context->IsEditing())) {
		ClearUiRuntime(); textRenderSystem_.SetMenuColorOverrides({}); return;
	}
	SyncMenuPresentationForOwnDocument();
}

void RuntimeScene::SyncMenuPresentationForOwnDocument() {
	const auto* document = GetSceneDocument();
	// 通常Eventがactive/参照を変更した後、文字cache同期前に再検証する。キーは再評価しない。
	menuSystem_.Sync(*document, GetSceneInstanceId());
	SyncCameraOptions(*document);
	auto upgrade = BuildUpgradePresentation(*document);
	if (upgradeFaultPanel_) {
		const auto* owner = document->FindEntity(upgradeFaultPanel_);
		if (const auto* panel = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "MenuPanel") : nullptr)
			upgrade.disabledItems = panel->menuItemEntityIds;
	}
	menuSystem_.SetPresentation(*document, upgrade.hiddenRoots, upgrade.disabledItems);
	textRenderSystem_.SetUpgradeTextOverrides(upgrade.texts);
	textRenderSystem_.SetMenuColorOverrides(menuSystem_.GetFrame().textColors);
	if (const auto issue = menuSystem_.ConsumeDiagnostic(); !issue.empty()) ReportMenuFailure(issue);
}

SceneUpgradePresentation RuntimeScene::BuildUpgradePresentation(const SceneDocument& document) const {
	const auto details = runUpgradeSystem_.DetailsItemId();
	const bool visible = cameraPreferences_.Values().upgradeDetails;
	// 詳細スイッチがない旧Panelでは、従来のホバーによる詳細表示を維持する。
	auto presentation = runUpgradeSystem_.GetPresentation(menuSystem_.GetFrame().hoveredItemId,
		details ? std::optional<bool>(visible) : std::nullopt);
	const auto* owner = document.FindEntity(details);
	const auto* item = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "MenuItem") : nullptr;
	if (item) presentation.texts[item->menuLabelEntityId ? item->menuLabelEntityId : details] = visible ? "詳細表示  オン" : "詳細表示  オフ";
	return presentation;
}

void RuntimeScene::FailUpgradeSelection(const std::string& issue) {
	const uint64_t panel = gameFlowSystem_.UpgradePanel();
	if (gameFlowSystem_.UsesKillMilestones()) {
		if (auto* document = GetSceneDocument(); document && panel) {
			menuSystem_.RemoveBranch(*document, panel);
			runUpgradeSystem_.EndSelection();
			menuSystem_.SetPresentation(*document, {}, {});
			textRenderSystem_.SetUpgradeTextOverrides({});
			SyncGamePause(*document);
		}
		uiControl_.blockGameplayInput = true;
	} else upgradeFaultPanel_ = panel;
	if (gameFlowSystem_.UsesMilestonePickups()) {
		if (auto* document = GetSceneDocument(); document) {
			const auto found = milestonePickupObjects_.find(gameFlowSystem_.UpgradeToken().killMilestone);
			if (found != milestonePickupObjects_.end())
				if (auto* visuals = document->FindEntity(found->second.visuals)) visuals->active = true;
		}
		ReturnMilestoneUpgradeHud();
	}
	gameFlowSystem_.FailUpgrade(issue);
	ReportMenuFailure(issue);
	menuSystem_.ResetPointer(); eventSystem_.RearmMenuKeys();
}
void RuntimeScene::SyncUpgradeSelection(const SceneDocument& document, bool allowBegin, bool allowResume) {
	if (!gameFlowSystem_.IsAwaitingUpgrade() || upgradeFaultPanel_ ||
		milestoneUpgradePresentation_.phase == SceneMilestoneUpgradePresentation::Phase::Flying) return;
	const auto token = gameFlowSystem_.UpgradeToken();
	if (!gameFlowSystem_.MatchesUpgrade(document, token) || deathSystem_.IsBlocked(runUpgradeSystem_.GetModifiers().playerEntityId)) {
		FailUpgradeSelection("UpgradeSelection:Changed"); return;
	}
	if (!runUpgradeSystem_.SelectionPanel()) {
		if (!allowBegin) { FailUpgradeSelection("UpgradeSelection:Changed"); return; }
		const auto issue = runUpgradeSystem_.BeginSelection(document, token, gameFlowSystem_.UpgradePanel(), gameFlowSystem_.UpgradePool());
		if (!issue.empty()) { FailUpgradeSelection(issue); return; }
		menuSystem_.Sync(document, GetSceneInstanceId());
		if (!menuSystem_.Apply(document, {menuSystem_.GetSource(), SceneMenuCommandType::Open, gameFlowSystem_.UpgradePanel()}) ||
			!runUpgradeSystem_.BindMenuSource(menuSystem_.GetOpenSource(gameFlowSystem_.UpgradePanel()))) {
			FailUpgradeSelection("UpgradeSelection:Open"); return;
		}
		eventSystem_.RearmMenuKeys(); menuSystem_.ResetPointer(); SyncGamePause(document);
	}
	if (!runUpgradeSystem_.ValidateSelection(document, token) ||
		!runUpgradeSystem_.BindMenuSource(menuSystem_.GetOpenSource(gameFlowSystem_.UpgradePanel()))) {
		FailUpgradeSelection("UpgradeSelection:Changed"); return;
	}
	if (allowResume && runUpgradeSystem_.Committed()) {
		const uint64_t panel = runUpgradeSystem_.SelectionPanel();
		if (!gameFlowSystem_.ResumeAfterUpgrade(token)) { FailUpgradeSelection("UpgradeSelection:Changed"); return; }
		if (gameFlowSystem_.UsesMilestonePickups()) ReturnMilestoneUpgradeHud();
		menuSystem_.RemoveBranch(document, panel);
		runUpgradeSystem_.EndSelection(); menuSystem_.SetPresentation(document, {}, {});
		textRenderSystem_.SetUpgradeTextOverrides({});
		eventSystem_.RearmMenuKeys(); menuSystem_.ResetPointer(); uiControl_.blockGameplayInput = true;
		SyncGamePause(document);
		// 複数しきい値を越えた場合は、同じprepassで次のPanelを開いて戦闘へ戻さない。
		if (!gameFlowSystem_.UsesMilestonePickups() && gameFlowSystem_.IsAwaitingUpgrade()) SyncUpgradeSelection(document, true, false);
	}
}

SceneMilestoneUpgradePresentation RuntimeScene::GetMilestoneUpgradePresentation() const {
	auto view = milestoneUpgradePresentation_;
	const auto* document = GetSceneDocument();
	if (!document || view.token.instance != GetSceneInstanceId() || view.token.generation != document->GetContentGeneration() ||
		deathSystem_.IsDefeated() || gameFlowSystem_.IsFinished()) return {};
	using Phase = SceneMilestoneUpgradePresentation::Phase;
	if ((view.phase == Phase::Flying || view.phase == Phase::Selection) && view.token != gameFlowSystem_.UpgradeToken()) return {};
	return view;
}

bool RuntimeScene::TryGetMilestoneUpgradeFlightToken(SceneUpgradeToken& out, float& progress, bool& selection) const {
	const auto view = GetMilestoneUpgradePresentation();
	const auto source = menuSystem_.GetOpenSource(view.panelId);
	const bool drawsSelection = view.phase == SceneMilestoneUpgradePresentation::Phase::Selection &&
		runUpgradeSystem_.SelectionToken() == view.token && source.panelId == view.panelId && source.openSerial != 0;
	if (view.phase != SceneMilestoneUpgradePresentation::Phase::Flying && !drawsSelection) return false;
	out = view.token;
	progress = view.progress;
	selection = drawsSelection;
	return true;
}

void RuntimeScene::AcceptMilestoneUpgradeFlightReceipt(const SceneUpgradeToken& token) {
	const auto view = GetMilestoneUpgradePresentation();
	if (!gamePauseSystem_.IsPaused() && view.phase == SceneMilestoneUpgradePresentation::Phase::Flying &&
		token == view.token) {
		milestoneUpgradeFlightRejection_.reset();
		milestoneUpgradeFlightPresented_ = true;
		milestoneUpgradeTerminalPresented_ = view.progress >= 1.0f;
	}
}

void RuntimeScene::RejectMilestoneUpgradeFlight(const SceneUpgradeToken& token) {
	const auto view = GetMilestoneUpgradePresentation();
	const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	if (view.phase != SceneMilestoneUpgradePresentation::Phase::Flying || token != view.token ||
		!sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId() ||
		sceneManager_->IsTransitionHeld() || sceneManager_->IsDrawingEditorUIView() || IsPreparedDestinationDraw() ||
		(execution && !execution->IsPlaying()) || gamePauseSystem_.IsPaused() || replayGameFrameReady_) return;
	milestoneUpgradeFlightRejection_ = token;
}

bool RuntimeScene::DrawMilestoneUpgradeFlight(const SceneUpgradeToken& token, const Camera& camera,
	float worldScale, const Vector2& worldClipOffset) {
	const auto view = GetMilestoneUpgradePresentation();
	const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	const auto* document = GetSceneDocument();
	auto* renderCamera = GetRenderCamera();
	SceneUpgradeToken drawableToken;
	float progress = 0.0f;
	bool selection = false;
	if (!document || !TryGetMilestoneUpgradeFlightToken(drawableToken, progress, selection) || token != drawableToken || renderCamera != &camera ||
		!sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId() ||
		sceneManager_->IsTransitionHeld() || sceneManager_->IsDrawingEditorUIView() || IsPreparedDestinationDraw() ||
		(execution && !execution->IsPlaying()) || replayGameFrameReady_) return false;
	std::array<SceneUpgradeFlightFrame, 3> frames{};
	std::array<Matrix4x4, 3> world{};
	if (!uiRenderSystem_.TryResolveUpgradeFlightFrames(*document, view.panelId, frames)) return false;
	for (size_t i = 0; i < world.size(); ++i) {
		// カード表示中も飛来終端と同じモデルと着地点を使う。リサイズ後の枠へ再投影する。
		const auto& model = milestoneUpgradeFlightModels_[i];
		if (!model.object || !SceneUIRenderSystem::TryBuildUpgradeFlightPieceWorld(camera, view.pieces[i].sourceWorld,
			model.boundsMinimum, model.boundsMaximum,
				frames[i], progress, worldScale, worldClipOffset, world[i])) return false;
	}
	// すべての姿勢を確定してから提出する。途中失敗で一部の粒だけを公開しない。
	for (size_t i = 0; i < world.size(); ++i) {
		auto& model = milestoneUpgradeFlightModels_[i];
		model.pose.renderWorld = world[i];
		model.object->SetCamera(renderCamera);
		if (!model.object->ApplyReplayPose(model.pose)) return false;
	}
	objectSystem_.PrepareModelDraw();
	BindLighting();
	for (const auto& model : milestoneUpgradeFlightModels_) model.object->Draw();
	return true;
}

void RuntimeScene::ReturnMilestoneUpgradeHud() {
	using Phase = SceneMilestoneUpgradePresentation::Phase;
	if (milestoneUpgradePresentation_.phase != Phase::Flying && milestoneUpgradePresentation_.phase != Phase::Selection) return;
	milestoneUpgradePresentation_.phase = Phase::Returning;
	milestoneUpgradePresentation_.progress = 0.0f;
	milestoneUpgradeEnemyGuide_ = {};
	milestoneUpgradeFlightElapsed_ = 0.0f;
	milestoneUpgradeHudStartOpacity_ = milestoneUpgradePresentation_.hudOpacity;
	milestoneUpgradeFlightPresented_ = false;
	milestoneUpgradeTerminalPresented_ = false;
	milestoneUpgradeFlightRejection_.reset();
	milestoneUpgradeFlightModels_ = {};
}

bool RuntimeScene::ValidateMilestoneUpgradeSlots(const SceneDocument& document, uint64_t panelId,
	std::array<SceneMilestoneUpgradePresentation::Piece, 3>& pieces, bool requireSameSlots) const {
	const auto* panel = document.FindEntity(panelId);
	const auto* selection = panel ? SceneEntityQuery::FindEnabledComponent(*panel, "UpgradeSelection") : nullptr;
	const auto* menu = panel ? SceneEntityQuery::FindEnabledComponent(*panel, "MenuPanel") : nullptr;
	if (!selection || !menu) return false;
	std::array<Vector2, 3> clipCenters{};
	if (!uiRenderSystem_.TryResolveUpgradeFlightTargets(document, panelId, clipCenters)) return false;
	for (size_t i = 0; i < pieces.size(); ++i) {
		const uint64_t itemId = selection->upgradeSlots[i].itemEntityId;
		if ((requireSameSlots && pieces[i].itemEntityId != itemId) || !itemId || itemId == panelId ||
			!document.IsDescendantOf(itemId, panelId) ||
			std::find(menu->menuItemEntityIds.begin(), menu->menuItemEntityIds.end(), itemId) == menu->menuItemEntityIds.end() ||
			std::any_of(pieces.begin(), pieces.begin() + i, [itemId](const auto& piece) { return piece.itemEntityId == itemId; })) return false;
		pieces[i].itemEntityId = itemId;
	}
	return true;
}

void RuntimeScene::UpdateMilestoneUpgradeFlight(const SceneDocument& document, float presentationDelta) {
	using Phase = SceneMilestoneUpgradePresentation::Phase;
	auto& view = milestoneUpgradePresentation_;
	const bool presented = std::exchange(milestoneUpgradeFlightPresented_, false);
	const bool terminalPresented = std::exchange(milestoneUpgradeTerminalPresented_, false);
	const float elapsed = std::isfinite(presentationDelta) ? (std::max)(0.0f, presentationDelta) : 0.0f;
	if (view.phase == Phase::Returning) {
		constexpr float returnSeconds = 0.15f;
		milestoneUpgradeFlightElapsed_ = (std::min)(milestoneUpgradeFlightElapsed_ + elapsed, returnSeconds);
		const float p = view.progress = milestoneUpgradeFlightElapsed_ / returnSeconds;
		view.hudOpacity = std::lerp(milestoneUpgradeHudStartOpacity_, 1.0f, p * p * (3.0f - 2.0f * p));
		if (p >= 1.0f) view = {};
		return;
	}
	if (view.phase != Phase::Flying) return;
	const auto pickup = milestonePickupObjects_.find(view.token.killMilestone);
	const bool valid = view.token == gameFlowSystem_.UpgradeToken() && gameFlowSystem_.MatchesUpgrade(document, view.token) &&
		pickup != milestonePickupObjects_.end() && document.FindEntity(pickup->second.visuals) &&
		std::all_of(view.pieces.begin(), view.pieces.end(), [&](const auto& piece) {
			const auto* entity = document.FindEntity(piece.entityId);
			const auto* object = objectSystem_.FindObject(piece.entityId);
			return entity && entity->parentId == pickup->second.visuals && object && object->HasDrawableModel();
		});
	if (!valid || !ValidateMilestoneUpgradeSlots(document, view.panelId, view.pieces, true)) {
		FailUpgradeSelection("UpgradeSelection:FlightChanged");
		return;
	}
	if (milestoneUpgradeFlightRejection_ && *milestoneUpgradeFlightRejection_ == view.token) {
		FailUpgradeSelection("UpgradeSelection:FlightRenderFailed");
		return;
	}
	if (view.progress >= 1.0f) {
		// 終点の三粒を合成した次の更新にだけMenuを公開し、最後の姿勢を確実に見せる。
		if (terminalPresented) view.phase = Phase::Selection;
		return;
	}
	if (!presented) return;
	constexpr float flightSeconds = 0.55f;
	milestoneUpgradeFlightElapsed_ = (std::min)(milestoneUpgradeFlightElapsed_ + elapsed, flightSeconds);
	const float p = view.progress = milestoneUpgradeFlightElapsed_ / flightSeconds;
	view.hudOpacity = milestoneUpgradeHudStartOpacity_ * (1.0f - p * p * (3.0f - 2.0f * p));
}

void RuntimeScene::ClearMilestonePickups(SceneDocument* document) {
	if (document && document->GetContentGeneration() == milestonePickupGeneration_) {
		for (const auto& [milestone, pickup] : milestonePickupObjects_)
			if (pickup.root) RetireMilestonePickup(*document, pickup.root);
	}
	milestonePickupObjects_.clear();
	milestonePickupGeneration_ = 0;
	milestonePickupView_ = {};
	milestoneUpgradePresentation_ = {};
	milestoneUpgradeEnemyGuide_ = {};
	milestoneUpgradeFlightPresented_ = false;
	milestoneUpgradeTerminalPresented_ = false;
	milestoneUpgradeFlightRejection_.reset();
	milestoneUpgradeFlightModels_ = {};
}

void RuntimeScene::RetireMilestonePickup(SceneDocument& document, uint64_t root) {
	if (auto* entity = document.FindEntity(root); entity && entity->runtimeOnly) {
		entity->active = false;
		const auto generation = document.GetContentGeneration();
		if (retiredMilestonePickupGeneration_ != generation) retiredMilestonePickups_.clear();
		retiredMilestonePickupGeneration_ = generation;
		retiredMilestonePickups_.push_back(root);
	}
}

void RuntimeScene::SyncMilestonePickupObjects(SceneDocument& document, bool spawnPending) {
	const auto generation = document.GetContentGeneration();
	// Entity配列を変更するのは、物理・描画の当該更新用bindingを組む前だけ。
	if (retiredMilestonePickupGeneration_ == generation && !retiredMilestonePickups_.empty()) {
		const bool wasDirty = document.IsDirty();
		for (uint64_t id : retiredMilestonePickups_) document.RemoveEntity(id);
		if (!wasDirty) document.MarkClean();
	}
	retiredMilestonePickups_.clear();
	if (!spawnPending || milestonePickupGeneration_ != generation ||
		(!gameFlowSystem_.IsPhaseActive() && !gameFlowSystem_.ShowsTerminalMilestoneDrop())) return;
	for (const auto& right : gameFlowSystem_.MilestonePickupRights()) {
		if (right.state != SceneMilestonePickupState::Pending) continue;
		auto found = milestonePickupObjects_.find(right.milestone);
		if (found == milestonePickupObjects_.end() || !found->second.spawnQueued) continue;
		auto& pickup = found->second;
		pickup.spawnQueued = false;
		pickup.root = document.InstantiatePrefab(gameFlowSystem_.MilestonePickupPrefab(), 0, true);
		if (auto* root = document.FindEntity(pickup.root)) {
			root->transform.translate = pickup.floor;
			for (const auto& child : document.GetEntities()) {
				if (child.parentId == pickup.root && child.prefabInstanceRootId == pickup.root && child.prefabLocalId == 5) {
					pickup.visuals = child.id;
					break;
				}
			}
			if (auto* animator = SceneEntityQuery::FindComponent(*root, "PrefabAnimator")) {
				for (auto& clip : animator->prefabAnimationClips) clip.playOnStart = false;
				for (const auto& clip : animator->prefabAnimationClips) if (clip.name == "Spawn") {
					ScenePrefabAnimationEvaluator::ApplyClip(document, pickup.root, clip, 0.0f);
					break;
				}
			}
		} else pickup.retryRemaining = 1.0f;
	}
}

bool RuntimeScene::UpdateMilestonePickups(SceneDocument& document, bool allowInput, bool pressed, float presentationDelta) {
	const auto generation = document.GetContentGeneration();
	const bool terminalDrop = gameFlowSystem_.ShowsTerminalMilestoneDrop();
	if (milestonePickupGeneration_ != generation || !gameFlowSystem_.UsesMilestonePickups() ||
		(!gameFlowSystem_.HoldsCombatEffects() && !terminalDrop)) ClearMilestonePickups(&document);
	if (!gameFlowSystem_.UsesMilestonePickups() || (!gameFlowSystem_.HoldsCombatEffects() && !terminalDrop) || !player_) return false;
	milestonePickupGeneration_ = generation;
	const auto playerId = gameFlowSystem_.MilestonePlayerId();
	const auto* actor = document.FindEntity(playerId);
	if (!actor) { milestonePickupView_ = {}; return false; }
	const auto& body = player_->GetPhysicsBody();
	Vector3 foot;
	const bool hasFoot = physicsSystem_.TryGetBodyFootPosition(body, foot);
	const float elapsed = std::isfinite(presentationDelta) ? (std::max)(0.0f, presentationDelta) : 0.0f;
	const auto& rights = gameFlowSystem_.MilestonePickupRights();
	if (terminalDrop) std::erase_if(milestonePickupObjects_, [&](const auto& entry) {
		if (std::any_of(rights.begin(), rights.end(), [&](const auto& right) { return right.milestone == entry.first; }))
			return false;
		if (entry.second.root) RetireMilestonePickup(document, entry.second.root);
		return true;
	});
	std::vector<uint64_t> refreshed;
	uint64_t eligible = 0, nearest = 0;
	float bestEligible = (std::numeric_limits<float>::infinity)(), bestNearest = bestEligible;
	bool ignored = false;
	auto& view = milestonePickupView_;
	view = {};
	view.sceneInstanceId = GetSceneInstanceId();
	view.documentGeneration = generation;
	view.enabled = true;
	view.remainingToNext = gameFlowSystem_.RemainingToNextMilestonePickup();
	view.inputLabel = eventSystem_.ReadMilestonePickupInput(*actor, false, ignored);
	allowInput = allowInput && hasFoot && !view.inputLabel.empty() && gameFlowSystem_.IsPhaseActive();
	for (const auto& right : rights) {
		auto found = milestonePickupObjects_.find(right.milestone);
		if (found == milestonePickupObjects_.end() || !found->second.published) {
			gameFlowSystem_.SetMilestonePickupPlaced(right.milestone, false);
			continue;
		}
		auto& pickup = found->second;
		auto* root = document.FindEntity(pickup.root);
		auto* visuals = document.FindEntity(pickup.visuals);
		if (!root || !root->active || !visuals) {
			if (root) RetireMilestonePickup(document, pickup.root);
			milestonePickupObjects_.erase(found);
			gameFlowSystem_.SetMilestonePickupPlaced(right.milestone, false);
			continue;
		}
		const auto* animator = SceneEntityQuery::FindEnabledComponent(*root, "PrefabAnimator");
		const auto clip = [&](const char* name) -> const ScenePrefabAnimationClip* {
			if (animator) for (const auto& candidate : animator->prefabAnimationClips)
				if (candidate.name == name && std::isfinite(candidate.duration) && candidate.duration > 0.0f) return &candidate;
			return nullptr;
		};
		if (right.state == SceneMilestonePickupState::OnGround) {
			if (pickup.collecting) {
				// Menuの開始失敗では取得を取り消し、元の支持点へ表示だけ戻す。
				pickup.collecting = false;
				pickup.visualTime = clip("Spawn") ? clip("Spawn")->duration : 0.0f;
				visuals->active = true;
				visuals->transform.translate = {};
			}
			pickup.visualTime += elapsed;
			const auto* spawn = clip("Spawn");
			const float spawnDuration = spawn ? spawn->duration : 0.0f;
			if (spawn && pickup.visualTime < spawnDuration)
				ScenePrefabAnimationEvaluator::ApplyClip(document, pickup.root, *spawn, pickup.visualTime);
			else if (const auto* idle = clip("Idle"))
				ScenePrefabAnimationEvaluator::ApplyClip(document, pickup.root, *idle, std::fmod(pickup.visualTime - spawnDuration, idle->duration));
			refreshed.push_back(pickup.root);
			if (!hasFoot) continue;
			const auto offset = Math::Subtract(foot, pickup.floor);
			const float distance = Math::Dot(offset, offset);
			if (distance < bestNearest) { bestNearest = distance; nearest = right.milestone; }
			if (!allowInput || distance >= bestEligible || distance > pickup.radius * pickup.radius) continue;
			constexpr float clearance = 0.12f;
			Vector3 from{foot.x, foot.y + clearance, foot.z};
			Vector3 to{pickup.floor.x, pickup.floor.y + clearance, pickup.floor.z};
			if (!physicsSystem_.IsStaticSpherePathClear(document, from, to, 0.01f)) continue;
			bestEligible = distance;
			eligible = right.milestone;
		} else if (right.state == SceneMilestonePickupState::Consumed) {
			RetireMilestonePickup(document, pickup.root);
			milestonePickupObjects_.erase(found);
		}
	}
	if (!refreshed.empty()) objectSystem_.RefreshTransforms(document, refreshed);
	bool selecting = false;
	if (pressed && eligible) {
		auto& pickup = milestonePickupObjects_.at(eligible);
		SceneMilestoneUpgradePresentation next;
		std::array<MilestoneUpgradeFlightModel, 3> flightModels;
		const auto* directorEntity = document.FindEntity(gameFlowSystem_.DirectorEntityId());
		const auto* director = directorEntity ? SceneEntityQuery::FindEnabledComponent(*directorEntity, "GameFlowDirector") : nullptr;
		next.panelId = director ? director->gameFlowUpgradeSelectionPanelEntityId : 0;
		bool valid = ValidateMilestoneUpgradeSlots(document, next.panelId, next.pieces, false);
		// Prefab内の桃2・黄3・水色4を生成個体のIDへ解決し、実際の描画Worldを借用せず採取する。
		for (const auto& child : document.GetEntities()) {
			if (child.parentId != pickup.visuals || child.prefabInstanceRootId != pickup.root ||
				child.prefabLocalId < 2 || child.prefabLocalId > 4) continue;
			const auto index = child.prefabLocalId - 2;
			auto& flight = flightModels[index];
			const auto* model = objectSystem_.FindModelRuntime(child.id);
			const auto* asset = model ? ModelManager::GetInstance()->FindModel(model->modelPath) : nullptr;
			if (!valid || !model || !model->object || !asset || !asset->GetLocalBounds(flight.boundsMinimum, flight.boundsMaximum) ||
				!model->object->CaptureReplayPose(model->modelPath, flight.pose)) continue;
			flight.object = std::make_unique<Object3d>();
			if (!flight.object->TryInitializeReplay(Object3dCommon::GetInstance(), flight.pose, false)) continue;
			next.pieces[index].entityId = child.id;
			next.pieces[index].sourceWorld = flight.pose.renderWorld;
		}
		valid = valid && std::all_of(next.pieces.begin(), next.pieces.end(), [](const auto& piece) { return piece.entityId != 0; });
		if (valid && gameFlowSystem_.BeginMilestonePickup(document, GetSceneInstanceId(), eligible)) {
			next.token = gameFlowSystem_.UpgradeToken();
			next.phase = SceneMilestoneUpgradePresentation::Phase::Flying;
			next.hudOpacity = milestoneUpgradePresentation_.hudOpacity;
			milestoneUpgradePresentation_ = next;
			milestoneUpgradeFlightModels_ = std::move(flightModels);
			milestoneUpgradeEnemyGuide_ = enemyDirectionGuide_;
			milestoneUpgradeHudStartOpacity_ = next.hudOpacity;
			milestoneUpgradeFlightElapsed_ = 0.0f;
			milestoneUpgradeFlightPresented_ = false;
			milestoneUpgradeTerminalPresented_ = false;
			uiControl_.blockGameplayInput = true;
			SyncGamePause(document);
			pickup.collecting = true;
			if (auto* visuals = document.FindEntity(pickup.visuals)) visuals->active = false;
			if (!pickup.collectSound.empty()) audioSystem_.PlayAttackSfx(pickup.collectSound);
			selecting = true;
		}
	}
	// この更新で生成・公開された組には、生成前の押下端を使用しない。
	if (gameFlowSystem_.IsPhaseActive() || terminalDrop) for (const auto& right : rights) {
		if (right.state != SceneMilestonePickupState::Pending) continue;
		auto& pickup = milestonePickupObjects_[right.milestone];
		if (pickup.root) {
			const auto* root = document.FindEntity(pickup.root);
			const auto* settings = root ? SceneEntityQuery::FindEnabledComponent(*root, "MilestoneUpgradePickup") : nullptr;
			const auto* visuals = document.FindEntity(pickup.visuals);
			bool ready = settings && visuals && visuals->parentId == pickup.root &&
				std::isfinite(settings->milestonePickupRadius) && settings->milestonePickupRadius > 0.0f;
			bool hasModel = false;
			// このRuntimeの通常SyncModelsはLoadModel/SetModelまで同期で完了済み。
			if (ready) for (const auto& child : document.GetEntities()) {
				if (!document.IsDescendantOf(child.id, pickup.visuals) || !SceneEntityQuery::HasComponent(child, "MeshRenderer")) continue;
				hasModel = true;
				const auto* model = objectSystem_.FindModelRuntime(child.id);
				ready &= model && model->object && model->hasRenderer && model->object->HasDrawableModel();
			}
			if (ready && hasModel) {
				pickup.radius = settings->milestonePickupRadius;
				pickup.collectSound = settings->milestonePickupCollectSoundPath;
				pickup.published = true;
				gameFlowSystem_.SetMilestonePickupPlaced(right.milestone, true);
				if (!settings->milestonePickupSpawnSoundPath.empty()) audioSystem_.PlayAttackSfx(settings->milestonePickupSpawnSoundPath);
				continue;
			}
			RetireMilestonePickup(document, pickup.root);
			pickup = {};
			pickup.retryRemaining = 1.0f;
			continue;
		}
		pickup.retryRemaining = (std::max)(0.0f, pickup.retryRemaining - elapsed);
		if (pickup.spawnQueued || pickup.retryRemaining > 0.0f) continue;
		Vector3 placement{};
		std::vector<Vector3> occupied;
		for (const auto& [otherMilestone, other] : milestonePickupObjects_)
			if (otherMilestone != right.milestone && !other.collecting && (other.root || other.spawnQueued)) occupied.push_back(other.floor);
		if (!physicsSystem_.TryResolveMilestonePickupFloor(document, *actor, body, right.deathPosition, occupied, placement)) {
			if (terminalDrop && right.guaranteedDrop && std::isfinite(right.deathPosition.x) &&
				std::isfinite(right.deathPosition.y) && std::isfinite(right.deathPosition.z)) {
				pickup.floor = right.deathPosition;
				pickup.spawnQueued = true;
				continue;
			}
			// 床の変化で解決できる場合に備えて、撃破位置と回収権を維持する。
			pickup.retryRemaining = 1.0f;
			continue;
		}
		pickup.floor = placement;
		pickup.spawnQueued = true;
	}
	for (const auto& right : rights)
		if (right.state == SceneMilestonePickupState::Pending || right.state == SceneMilestonePickupState::OnGround) ++view.uncollectedCount;
	if (gameFlowSystem_.IsPhaseActive()) {
		view.canPickup = eligible != 0;
		if (eligible || nearest) view.nearestWorldPosition = milestonePickupObjects_.at(eligible ? eligible : nearest).floor;
	}
	if (terminalDrop) view = {};
	return selecting;
}

void RuntimeScene::PrepareGameFlowTextOverrides(bool reset) {
	const SceneDocument* document = GetSceneDocument();
	const auto* context = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	if (!document || (context && context->IsEditing())) {
		if (gameFlowTextDocumentGeneration_ != 0) textRenderSystem_.ClearTextOverrides();
		gameFlowTextDocumentGeneration_ = 0;
		return;
	}
	const uint64_t generation = document->GetContentGeneration();
	if (!reset && gameFlowTextDocumentGeneration_ == generation) return;
	// 保存文字や有効状態を書き換えず、旧Documentの同IDにも表示を持ち越さない。
	if (gameFlowTextDocumentGeneration_ != generation) textRenderSystem_.ClearTextOverrides();
	for (const SceneEntity& entity : document->GetEntities()) {
		for (const SceneComponent& component : entity.components) {
			if (!component.enabled || component.type != "GameFlowDirector") continue;
			for (uint64_t id : {component.gameFlowIntroTextEntityId, component.gameFlowCountdownTextEntityId,
				component.gameFlowPhaseTextEntityId, component.gameFlowTimerTextEntityId,
				component.gameFlowRemainingTextEntityId, component.gameFlowResultTimeTextEntityId}) {
				textRenderSystem_.SetTextOverride(id, {});
			}
		}
	}
	gameFlowTextDocumentGeneration_ = generation;
}

void RuntimeScene::ReportPreparationDiagnostic(const ScenePreparationDiagnostic& diagnostic, uint64_t& sourceSerial) {
	if (diagnostic.code == ScenePreparationDiagnosticCode::None || !diagnostic.serial || diagnostic.serial == sourceSerial) return;
	sourceSerial = diagnostic.serial;
	preparationDiagnostic_ = diagnostic;
	preparationDiagnostic_.serial = ++preparationDiagnosticSerial_;
	Logger::Log("[ScenePreparation] " + diagnostic.detail + "\n");
}

void RuntimeScene::ReportSceneRestartFailure(const std::string& detail) {
	const auto* document = GetSceneDocument();
	preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference,
		document ? document->GetContentGeneration() : 0, 0, ++preparationDiagnosticSerial_, detail};
	Logger::Log("[SceneRestart] " + detail + "\n");
}

bool RuntimeScene::CanPresentWeaponSelection(const SceneDocument& document) const {
	const auto& view = weaponPickupView_;
	const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	return sceneManager_ && GetSceneInstanceId() && GetSceneInstanceId() == sceneManager_->GetActiveSceneInstanceId() &&
		!progressiveEdit_ && !IsPreparedDestinationDraw() && !sceneManager_->IsTransitionHeld() &&
		!sceneManager_->IsGameExitPending() && !sceneManager_->IsGamePaused() && !gamePauseSystem_.IsPaused() &&
		(!execution || (execution->IsPlaying() && !execution->IsPaused())) &&
		!uiControl_.blockGameplayInput && !uiGameplayInputBlocked_ && !deathSystem_.IsDefeated() &&
		!deathSystem_.IsBlocked(view.playerId) && !spawnFrame_.blockedEntityIds.contains(view.candidateId) &&
		!deathWorldInstance_ && !replayGameFrameReady_ && camera_ && camera_ == GetSceneViewCamera() &&
		view.enabled && view.canPickup && view.candidateId && !view.equippedId && !view.reservedId &&
		view.sceneInstanceId == GetSceneInstanceId() && view.documentGeneration == document.GetContentGeneration();
}

void RuntimeScene::SyncWeaponSelectionAura(const SceneDocument* document, float deltaTime) {
	std::optional<SceneWeaponSelectionAuraKey> key;
	if (document && CanPresentWeaponSelection(*document)) {
		const auto* candidate = document->FindEntity(weaponPickupView_.candidateId);
		if (candidate && UsablePickupWeapon(*document, *candidate)) {
			weaponSelectionReady_ = true;
			const auto path = uiRenderSystem_.FindWeaponSelectionAuraPath(*document);
			if (!path.empty()) key = SceneWeaponSelectionAuraKey{
				GetSceneInstanceId(), document->GetContentGeneration(), candidate->id, std::string(path)};
		}
	}
	runtimeEffectSystem_.SyncWeaponSelectionAura(key, deltaTime);
}

void RuntimeScene::PrepareWeaponTrailEffects(const SceneDocument& document, bool loadTextures) {
	// 配置・初期装備の素材をPlay準備中に解決し、攻撃開始や装備交換では読み込まない。
	for (const auto& entity : document.GetEntities()) {
		const auto* component = SceneEntityQuery::FindEnabledComponent(entity, "Particle");
		if (!component) continue;
		for (const auto& rule : component->particleRules) {
			if (rule.particleTrigger != "OnEquippedAttackInterval" || rule.particleEffectPath.empty() ||
				weaponTrailEffects_.contains(rule.particleEffectPath)) continue;
			WeaponTrailEffectDesc effect;
			auto& cached = weaponTrailEffects_[rule.particleEffectPath];
			if (!ParticleEffectResource::LoadWeaponTrailEffect(rule.particleEffectPath, effect)) continue;
			auto* textures = TextureManager::GetInstance();
			if (loadTextures && !textures->HasTexture(effect.textureFilePath)) textures->LoadTexture(effect.textureFilePath);
			if (textures->HasTexture(effect.textureFilePath)) cached = std::move(effect);
		}
	}
}

void RuntimeScene::ClearLiveWeaponFx() {
	weaponTrail_ = {};
	runtimeEffectSystem_.ClearRaymarchVolumes();
}

namespace {
	constexpr float kTrailMaxStepSeconds = 0.10f;
	constexpr float kTrailSegmentAngle = std::numbers::pi_v<float> / 6.0f;
	constexpr float kTrailStationaryDistance = 0.0001f;

	// 表示Worldはアフィン行列。武器ローカル点を行ベクトルで掛け、最後の行の平行移動を加える。
	Vector3 TransformLocalPoint(const Vector3& point, const Matrix4x4& world) {
		return {
			point.x * world.m[0][0] + point.y * world.m[1][0] + point.z * world.m[2][0] + world.m[3][0],
			point.x * world.m[0][1] + point.y * world.m[1][1] + point.z * world.m[2][1] + world.m[3][1],
			point.x * world.m[0][2] + point.y * world.m[1][2] + point.z * world.m[2][2] + world.m[3][2],
		};
	}

	bool WeaponTrailPathIsContinuous(const SceneDocument& document, const SceneEntity& weapon,
		const SceneAttackTimeInterval& interval) {
		const auto* animationOwner = document.FindEntity(interval.animationTargetId);
		const auto* animator = animationOwner ? SceneEntityQuery::FindEnabledComponent(*animationOwner, "PrefabAnimator") : nullptr;
		if (!animator || interval.animationName.empty()) return true;
		const auto clip = std::find_if(animator->prefabAnimationClips.begin(), animator->prefabAnimationClips.end(),
			[&](const ScenePrefabAnimationClip& value) { return value.name == interval.animationName; });
		// 再生時計が折り返すClipや、Poseの由来を確定できない区間は別の帯に分ける。
		if (clip == animator->prefabAnimationClips.end() ||
			(clip->loop && interval.currentTime >= clip->duration)) return false;
		for (const auto& track : clip->tracks) {
			if (track.property != "LocalRotation") continue;
			const auto* target = track.targetEntityId ? document.FindEntity(track.targetEntityId) : nullptr;
			if (!target && !track.targetEntityName.empty()) target = document.FindEntityByName(track.targetEntityName);
			if (!target && track.targetEntityName.empty() && !track.targetEntityId) target = animationOwner;
			if (!target || (target->id != weapon.id && !document.IsDescendantOf(weapon.id, target->id))) continue;
			if (std::any_of(track.keyframes.begin(), track.keyframes.end(), [&](const SceneAnimationKeyframe& key) {
				return key.time > interval.previousTime && key.time < interval.currentTime;
			})) return false;
			if (track.rotationInterpolation == "QuaternionSlerp") continue;
			Vector3 before{}, after{};
			if (!ScenePrefabAnimationEvaluator::TrySampleContinuousEuler(track, interval.previousTime, before) ||
				!ScenePrefabAnimationEvaluator::TrySampleContinuousEuler(track, interval.currentTime, after)) return false;
			const auto change = Math::Subtract(after, before);
			// Eulerの一周を短いQuaternion差として結ばない。
			if (std::abs(change.x) + std::abs(change.y) + std::abs(change.z) >= std::numbers::pi_v<float> / 2.0f) return false;
		}
		return true;
	}
}

void RuntimeScene::UpdateWeaponTrails(
	const SceneDocument& document, const std::vector<SceneAttackTimeInterval>& intervals, float delta
) {
	auto& state = weaponTrail_;
	const auto& pickup = weaponPickupView_;
	const auto* weapon = pickup.equippedId ? document.FindEntity(pickup.equippedId) : nullptr;
	const auto* model = weapon ? objectSystem_.FindModelRuntime(weapon->id) : nullptr;
	const auto* particle = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "Particle") : nullptr;
	const auto* mesh = model ? ModelManager::GetInstance()->FindModel(model->modelPath) : nullptr;
	if (!weapon || !model || !model->object || !model->hasRenderer || !mesh || mesh->HasSkinning() || !particle ||
		!SceneEntityQuery::IsEntityActiveInHierarchy(document, *weapon)) {
		state = {};
		return;
	}
	const auto instance = GetSceneInstanceId();
	const auto generation = document.GetContentGeneration();
	const auto execution = attackRunnerSystem_.GetExecutionId(pickup.playerId);
	const auto interval = std::find_if(intervals.begin(), intervals.end(), [&](const SceneAttackTimeInterval& value) {
		return value.ownerId == pickup.playerId && value.attackSetEntityId == weapon->id && value.documentGeneration == generation;
	});
	const bool ended = interval != intervals.end() && interval->currentTime >= interval->recoveryTiming.Duration();
	const bool completedThisFrame = ended && interval->executionId == state.execution;
	if (state.instance != instance || state.generation != generation || state.owner != pickup.playerId ||
		state.weapon != weapon->id || state.incarnation != model->replayIncarnation ||
		(state.execution && execution != state.execution && !state.finished && !completedThisFrame)) {
		state = {};
		state.instance = instance; state.generation = generation; state.owner = pickup.playerId;
		state.weapon = weapon->id; state.incarnation = model->replayIncarnation;
	}
	if (!std::isfinite(delta) || delta <= 0.0f) return;
	state.time += delta;
	for (auto& band : state.bands) {
		size_t expired = 0;
		while (expired < band.sampleCount &&
			state.time - band.samples[expired].timeSeconds >= band.rule.effect.lifetimeSeconds) ++expired;
		if (expired) {
			std::move(band.samples.begin() + expired, band.samples.begin() + band.sampleCount, band.samples.begin());
			band.sampleCount -= expired;
		}
		if (band.execution != execution) band.closed = true;
	}
	std::erase_if(state.bands, [](const WeaponTrailBand& band) { return band.closed && band.sampleCount < 2; });

	if (interval == intervals.end()) return;
	if (state.execution != interval->executionId) {
		state.rules.clear();
		auto* textures = TextureManager::GetInstance();
		for (size_t row = 0; row < particle->particleRules.size(); ++row) {
			const auto& rule = particle->particleRules[row];
			if (rule.particleTrigger != "OnEquippedAttackInterval" || rule.particleAttackName != interval->attackName ||
				!rule.HasValidTrailInterval(interval->recoveryTiming.authoredDuration) || !rule.HasValidTrailPoints())
				continue;
			const float first = interval->recoveryTiming.MapTime(rule.particleAttackTime);
			const float last = interval->recoveryTiming.MapTime(rule.particleAttackEndTime);
			const auto effect = weaponTrailEffects_.find(rule.particleEffectPath);
			if (!(first < last) || effect == weaponTrailEffects_.end() || !effect->second ||
				!textures->HasTexture(effect->second->textureFilePath)) continue;
			state.rules.push_back({row, first, last, rule.particleTrailBaseLocal, rule.particleTrailTipLocal,
				*effect->second, textures->GetSrvIndex(effect->second->textureFilePath)});
		}
	}
	if (state.rules.empty()) {
		state.execution = interval->executionId;
		state.finished = ended;
		state.pose.reset();
		return;
	}
	const bool sameWorldPose = attackRunnerSystem_.MatchesAttackPose(*interval);
	Matrix4x4 world{};
	if (!sameWorldPose || !model->object->TryGetRenderWorldMatrix(world)) {
		for (auto& band : state.bands) if (band.execution == interval->executionId && band.loop == interval->loopCount) band.closed = true;
		state.pose.reset();
		state.execution = interval->executionId;
		state.finished = ended && execution != interval->executionId;
		return;
	}

	const float span = interval->currentTime - interval->previousTime;
	Vector3 previousScale{}, currentScale{}, previousPosition{}, currentPosition{};
	Quaternion previousRotation{}, currentRotation{};
	const bool canInterpolate = state.pose && state.execution == interval->executionId &&
		state.loop == interval->loopCount && state.poseTime == interval->previousTime &&
		span > 0.0f && span <= kTrailMaxStepSeconds &&
		WeaponTrailPathIsContinuous(document, *weapon, *interval) &&
		DecomposeAffineMatrix(*state.pose, previousScale, previousRotation, previousPosition) &&
		DecomposeAffineMatrix(world, currentScale, currentRotation, currentPosition);
	const float rotationDot = previousRotation.x * currentRotation.x + previousRotation.y * currentRotation.y +
		previousRotation.z * currentRotation.z + previousRotation.w * currentRotation.w;
	const float angle = canInterpolate ? 2.0f * std::acos(std::clamp(std::abs(rotationDot), 0.0f, 1.0f)) : 0.0f;
	for (auto& band : state.bands) {
		if (band.execution == interval->executionId && band.loop != interval->loopCount) band.closed = true;
	}
	for (const auto& rule : state.rules) {
		if (interval->currentTime < rule.start || interval->previousTime >= rule.end) continue;
		auto open = std::find_if(state.bands.begin(), state.bands.end(), [&](const WeaponTrailBand& band) {
			return !band.closed && band.execution == interval->executionId && band.loop == interval->loopCount && band.rule.row == rule.row;
		});
		const auto& base = rule.base;
		const auto& tip = rule.tip;
		const Vector3 currentBase = TransformLocalPoint(base, world);
		const Vector3 currentTip = TransformLocalPoint(tip, world);
		const float bladeLength = Math::Length(Math::Subtract(currentTip, currentBase));
		if (!(std::isfinite(bladeLength) && bladeLength > kTrailStationaryDistance)) continue;
		const float travel = canInterpolate ? (std::max)(
			Math::Length(Math::Subtract(currentBase, TransformLocalPoint(base, *state.pose))),
			Math::Length(Math::Subtract(currentTip, TransformLocalPoint(tip, *state.pose)))) : 0.0f;
		const float divisions = (std::max)(std::ceil(angle / kTrailSegmentAngle), std::ceil(travel / (bladeLength * 0.5f)));
		const bool join = canInterpolate && std::isfinite(divisions) && divisions <= 8.0f &&
			!(span > 1.0f / 30.0f && angle > kTrailSegmentAngle);
		if (!join && open != state.bands.end()) {
			open->closed = true;
			open = state.bands.end();
		}
		if (!join && !(interval->currentTime >= rule.start && interval->currentTime < rule.end)) continue;
		if (open == state.bands.end()) {
			if (state.bands.size() == 8) {
				auto oldest = state.bands.end();
				for (auto it = state.bands.begin(); it != state.bands.end(); ++it) {
					if (!it->closed) continue;
					const auto expiry = [](const WeaponTrailBand& band) {
						return band.sampleCount ? band.samples[band.sampleCount - 1].timeSeconds + band.rule.effect.lifetimeSeconds : 0.0f;
					};
					if (oldest == state.bands.end() || expiry(*it) < expiry(*oldest)) oldest = it;
				}
				if (oldest == state.bands.end()) continue;
				state.bands.erase(oldest);
			}
			auto& band = state.bands.emplace_back();
			band.execution = interval->executionId;
			band.loop = interval->loopCount;
			band.rule = rule;
			open = std::prev(state.bands.end());
		}
		auto& band = *open;
		const auto append = [&](const Matrix4x4& pose, float time) {
			const Vector3 a = TransformLocalPoint(rule.base, pose);
			const Vector3 b = TransformLocalPoint(rule.tip, pose);
			const float width = Math::Length(Math::Subtract(a, b));
			if (!(std::isfinite(width) && width > kTrailStationaryDistance)) return;
			float distance = 0.0f;
			if (band.sampleCount) {
				const auto& previous = band.samples[band.sampleCount - 1];
				const float motion = (Math::Length(Math::Subtract(a, previous.baseWorld)) +
					Math::Length(Math::Subtract(b, previous.tipWorld))) * 0.5f;
				if (!std::isfinite(motion) || motion < kTrailStationaryDistance) return;
				distance = previous.distance + motion;
			}
			if (band.sampleCount == band.samples.size()) {
				std::move(band.samples.begin() + 1, band.samples.end(), band.samples.begin());
				--band.sampleCount;
			}
			band.samples[band.sampleCount++] = {a, b, time, distance};
		};
		if (join) {
			const float begin = (std::max)(interval->previousTime, rule.start);
			const float end = (std::min)(interval->currentTime, rule.end);
			const int steps = (std::max)(1, static_cast<int>(divisions));
			for (int step = band.sampleCount ? 1 : 0; step <= steps; ++step) {
				const float time = Math::Lerp(begin, end, static_cast<float>(step) / steps);
				const float weight = (time - interval->previousTime) / span;
				const Matrix4x4 pose = weight >= 1.0f ? world : weight <= 0.0f ? *state.pose :
					MakeAffineMatrix(Math::Lerp(previousScale, currentScale, weight),
						Slerp(previousRotation, currentRotation, weight), Math::Lerp(previousPosition, currentPosition, weight));
				append(pose, state.time - (interval->currentTime - time));
			}
		} else {
			append(world, state.time);
		}
		band.closed = ended || interval->currentTime >= rule.end;
	}
	state.execution = interval->executionId;
	state.loop = interval->loopCount;
	state.poseTime = interval->currentTime;
	state.finished = ended;
	state.pose = world;
}

const RuntimeScene::WeaponTrailPlayback* RuntimeScene::GetLiveWeaponTrailPlayback() const {
	if (!sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId() ||
		sceneManager_->IsTransitionHeld() || sceneManager_->IsDrawingEditorUIView() || sceneManager_->IsGamePaused() ||
		progressiveEdit_ || IsPreparedDestinationDraw() || replayGameFrameReady_ || deathSystem_.IsDefeated() ||
		gameFlowSystem_.IsAwaitingUpgrade()) return nullptr;
	const auto* context = sceneManager_->GetExecutionContext();
	const auto* document = GetSceneDocument();
	const auto& state = weaponTrail_;
	if ((context && !context->IsPlaying()) || !document || state.bands.empty() ||
		state.instance != GetSceneInstanceId() || state.generation != document->GetContentGeneration() ||
		state.owner != weaponPickupView_.playerId || !state.weapon || state.weapon != weaponPickupView_.equippedId) return nullptr;
	const auto* model = objectSystem_.FindModelRuntime(state.weapon);
	return model && model->replayIncarnation == state.incarnation ? &state : nullptr;
}

bool RuntimeScene::DrawWeaponTrails(const SceneLiveWeaponTrailDraw& draw, const Camera& camera) {
	const auto* state = GetLiveWeaponTrailPlayback();
	if (!draw.renderer || !state) return false;
	std::array<WeaponTrailStrip, 8> strips{};
	size_t count = 0;
	for (const auto& band : state->bands) {
		if (band.sampleCount < 2) continue;
		const auto& effect = band.rule.effect;
		const auto& color = effect.color;
		strips[count++] = {std::span(band.samples.data(), band.sampleCount), {color.x, color.y, color.z, effect.opacity},
			effect.lifetimeSeconds, effect.blendMode, band.rule.textureSrvIndex};
	}
	if (count) draw.renderer->Draw(camera.GetViewProjectionMatrix(), std::span(strips.data(), count),
		state->time, draw.recordingSerial, draw.completedSerial);
	return count != 0;
}

bool RuntimeScene::TryGetLiveWeaponTrailVolumes(RaymarchTrailVolumeView& out) const {
	const auto* state = GetLiveWeaponTrailPlayback();
	if (!state) return false;
	RaymarchTrailVolumeView view{};
	view.nowSeconds = state->time;
	// 帯ごとにspanを作り、別の実行／周回や途中の分断を一つの面へつながない。
	for (const auto& band : state->bands) {
		if (view.count == view.items.size()) break;
		const auto& effect = band.rule.effect;
		if (band.sampleCount < 2 || !effect.volumeOverlay || effect.volumeOverlayInvalid) continue;
		const auto& color = effect.color;
		view.items[view.count++] = {std::span(band.samples.data(), band.sampleCount),
			{color.x, color.y, color.z, effect.opacity}, effect.lifetimeSeconds, *effect.volumeOverlay};
	}
	if (!view.count) return false;
	out = view;
	return true;
}

void RuntimeScene::CancelWeaponPickup() {
	weaponSelectionReady_ = false;
	runtimeEffectSystem_.ClearWeaponSelectionAura();
	drawnWeaponPickupPose_.reset();
	if (weaponPickupFlight_) {
		const auto flight = std::move(*weaponPickupFlight_);
		weaponPickupFlight_.reset();
		auto* document = GetSceneDocument();
		if (document && document == flight.document && document->GetContentGeneration() == flight.generation) {
			if (auto* weapon = document->FindEntity(flight.weapon); weapon &&
				(weapon->parentId == flight.parent || document->SetParent(flight.weapon, flight.parent))) {
				weapon->transform = flight.groundPose;
				for (const auto& part : flight.parts) {
					auto* entity = document->FindEntity(part.id);
					if (!entity || !InWeaponBranch(*document, part.id, flight.weapon)) continue;
					// 同型Componentが複数あっても、飛来開始時に停止したものだけを復元する。
					for (auto& component : entity->components) {
						if (part.suspendedBodyLocalId && component.localId == part.suspendedBodyLocalId &&
							component.type == "PhysicsBody") {
							component.enabled = true;
						}
						if (part.suspendedSolidLocalId && component.localId == part.suspendedSolidLocalId &&
							component.type == "OBBCollider") {
							component.colliderActive = true;
						}
					}
					if (part.restoreActive) entity->active = true;
				}
				if (auto* object = objectSystem_.FindObject(flight.weapon)) {
					object->SetParent(flight.parent ? objectSystem_.FindObject(flight.parent) : nullptr);
				}
				objectSystem_.RefreshTransforms(*document, {flight.weapon});
				ParticleManager::ReplayParticleScope particleScope(*ParticleManager::GetInstance(),
					{GetSceneInstanceId(), flight.generation});
				runtimeEffectSystem_.UpdateGroundWeaponMarkers(*document, weaponPickupView_.equippedId);
			}
		}
	}
	if (weaponPickupView_.reservedId) weaponPickupView_.reason = SceneWeaponPickupView::Reason::InputBlocked;
	weaponPickupView_.candidateId = 0;
	weaponPickupView_.reservedId = 0;
	weaponPickupView_.canPickup = false;
	weaponPickupView_.directionGuide = {};
}

void RuntimeScene::SyncWeaponPickup(SceneDocument& document) {
	const auto* player = document.FindEntityByName("Player");
	const auto* settings = player ? SceneEntityQuery::FindEnabledComponent(*player, "WeaponPickup") : nullptr;
	auto& view = weaponPickupView_;
	if (view.documentGeneration == document.GetContentGeneration() && view.sceneInstanceId == GetSceneInstanceId() &&
		view.playerId == (settings ? player->id : 0)) return;
	view = {};
	pendingWeaponBreak_.reset();
	ClearWeaponBreakEffects();
	runtimeEffectSystem_.ClearGroundWeaponMarkers();
	equippedGroundWeapon_ = false;
	view.sceneInstanceId = GetSceneInstanceId();
	view.documentGeneration = document.GetContentGeneration();
	weaponPickupConsumedExecutions_.clear();
	pausedGroundWeaponAnimators_.clear();
	pausedGroundWeaponSkeletalAutoplay_.clear();
	pausedGroundWeaponParticles_.clear();
	groundWeaponSpawns_.clear();
	CancelWeaponPickup();
	if (!settings) return;
	view.playerId = player->id;
	view.enabled = true;
	const uint64_t initialWeapon = settings->weaponPickupInitialWeaponEntityId;
	if (initialWeapon && initialWeapon != player->id && InWeaponBranch(document, initialWeapon, player->id))
		EquipPickupWeapon(document, initialWeapon);
	std::vector<uint64_t> ground;
	for (const auto& entity : document.GetEntities()) {
		const auto* item = SceneEntityQuery::FindEnabledComponent(entity, "PickupWeapon");
		if (!item) continue;
		const auto& effect = item->pickupWeaponBreakHit;
		if (effect.enabled && effect.IsValid()) runtimeEffectSystem_.PrepareWeaponBreakParticle(effect.particleEffectPath);
		if (entity.id != view.equippedId) ground.push_back(entity.id);
		if (entity.id == initialWeapon || entity.runtimeOnly || InWeaponBranch(document, entity.id, player->id) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
		GroundWeaponSpawn spawn{entity.parentId, {}, std::nullopt};
		for (const auto& part : document.GetEntities()) {
			if (!InWeaponBranch(document, part.id, entity.id)) continue;
			const auto* collider = SceneEntityQuery::FindEnabledComponent(part, "OBBCollider");
			spawn.parts.push_back({part.id, part.parentId, part.transform, part.active,
				collider && !collider->colliderIsTrigger && collider->colliderActive,
				SceneEntityQuery::FindEnabledComponent(part, "PhysicsBody") != nullptr});
		}
		groundWeaponSpawns_.emplace(entity.id, std::move(spawn));
	}
	for (auto& entity : document.GetEntities()) {
		if (std::none_of(ground.begin(), ground.end(), [&](uint64_t root) { return InWeaponBranch(document, entity.id, root); })) continue;
		PauseGroundWeaponPart(document, entity);
	}
}

void RuntimeScene::PauseGroundWeaponPart(SceneDocument& document, SceneEntity& entity) {
	if (SceneEntityQuery::HasComponent(entity, "HitBox")) entity.active = false;
	if (auto* animator = SceneEntityQuery::FindComponent(entity, "PrefabAnimator"); animator && animator->enabled) {
		pausedGroundWeaponAnimators_.insert(entity.id);
		animator->enabled = false;
	}
	if (auto* animator = SceneEntityQuery::FindComponent(entity, "Animator"); animator && animator->animatorPlayOnStart) {
		pausedGroundWeaponSkeletalAutoplay_.insert(entity.id);
		animator->animatorPlayOnStart = false;
	}
	const auto* parent = document.FindEntity(entity.parentId);
	const bool groundMarker = entity.name == "GroundWeaponMarker" && parent &&
		SceneEntityQuery::HasComponent(*parent, "PickupWeapon");
	if (auto* particle = SceneEntityQuery::FindComponent(entity, "Particle"); particle && particle->enabled && !groundMarker) {
		pausedGroundWeaponParticles_.insert(entity.id);
		particle->enabled = false;
	}
}

bool RuntimeScene::IsGroundWeaponPlacementClear(const SceneDocument& document, uint64_t weaponId,
	const GroundWeaponSpawn& spawn) const {
	const auto* placementParent = document.FindEntity(spawn.parent);
	if (placementParent && !SceneEntityQuery::IsEntityActiveInHierarchy(document, *placementParent)) return false;
	for (const auto& part : spawn.parts) {
		if (!part.active || !part.solidActive) continue;
		const auto* entity = document.FindEntity(part.id);
		const auto* collider = SceneEntityQuery::FindEnabledComponent(*entity, "OBBCollider");
		if (!collider || collider->colliderIsTrigger || SceneEntityQuery::HasComponent(*entity, "HitBox")) continue;
		auto world = MakeAffineMatrix(part.transform.scale, part.transform.rotate, part.transform.translate);
		uint64_t parentId = part.id == weaponId ? spawn.parent : part.parent;
		bool active = true;
		for (size_t depth = 0; parentId != spawn.parent; ++depth) {
			if (depth >= spawn.parts.size()) return false;
			const auto ancestor = std::find_if(spawn.parts.begin(), spawn.parts.end(),
				[parentId](const auto& entry) { return entry.id == parentId; });
			if (ancestor == spawn.parts.end()) return false;
			if (!ancestor->active) { active = false; break; }
			const auto& local = ancestor->transform;
			world = Multiply(world, MakeAffineMatrix(local.scale, local.rotate, local.translate));
			parentId = ancestor->parent;
		}
		if (!active) continue;
		if (placementParent) world = Multiply(world, SceneTransformResolver::ResolveSceneWorldMatrix(document, *placementParent));
		ColliderSweepShape placed;
		if (!CaptureSceneColliderShape(*collider, world, placed)) return false;
		// 地面に接するだけで待ち続けないよう、現在のSolidとの微小な接触を除く。
		const auto interior = [](float extent) { return extent - (std::min)(extent * 0.01f, 0.0001f); };
		if (placed.type == Collider::Type::Sphere) placed.radius = interior(placed.radius);
		else placed.halfSize = {interior(placed.halfSize.x), interior(placed.halfSize.y), interior(placed.halfSize.z)};
		for (const auto& other : document.GetEntities()) {
			const auto* solid = SceneEntityQuery::FindEnabledComponent(other, "OBBCollider");
			if (!solid || !solid->colliderActive || solid->colliderIsTrigger || InWeaponBranch(document, other.id, weaponId) ||
				!(placed.mask & solid->colliderLayer) || !(solid->colliderMask & placed.attribute) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, other)) continue;
			ColliderSweepShape occupied;
			const auto otherWorld = SceneTransformResolver::ResolveSceneWorldMatrix(document, other);
			ColliderSweepHit hit;
			if (!CaptureSceneColliderShape(*solid, otherWorld, occupied) ||
				SweepColliderTranslation(placed, {}, occupied, {}, hit) != ColliderSweepResult::Miss) return false;
		}
	}
	return true;
}

std::vector<uint64_t> RuntimeScene::AdvanceGroundWeaponRespawns(SceneDocument& document, float deltaTime) {
	std::vector<uint64_t> restored;
	if (!std::isfinite(deltaTime) || deltaTime <= 0.0f) return restored;
	for (auto it = groundWeaponSpawns_.begin(); it != groundWeaponSpawns_.end();) {
		const auto weaponId = it->first;
		auto& spawn = it->second;
		if (!spawn.respawnRemaining || weaponId == weaponPickupView_.equippedId || weaponId == weaponPickupView_.reservedId) {
			++it;
			continue;
		}
		*spawn.respawnRemaining = (std::max)(0.0f, *spawn.respawnRemaining - deltaTime);
		if (*spawn.respawnRemaining > 0.0f) { ++it; continue; }
		const bool branchIntact = std::all_of(spawn.parts.begin(), spawn.parts.end(), [&](const auto& part) {
			const auto* entity = document.FindEntity(part.id);
			return entity && (part.id == weaponId || entity->parentId == part.parent);
		});
		const auto* root = document.FindEntity(weaponId);
		const bool valid = branchIntact && root && !root->active && SceneEntityQuery::FindEnabledComponent(*root, "PickupWeapon") &&
			(!spawn.parent || document.FindEntity(spawn.parent));
		if (valid && !IsGroundWeaponPlacementClear(document, weaponId, spawn)) { ++it; continue; }
		if (!valid || !document.SetParent(weaponId, spawn.parent)) {
			Logger::Log("[WeaponPickup] Ground respawn disabled for entity " + std::to_string(weaponId) + "\n");
			it = groundWeaponSpawns_.erase(it);
			continue;
		}
		// 旧実行と発生元を失効させてから地上姿勢を公開し、通常の同期で親・Colliderをつなぐ。
		for (const auto& part : spawn.parts) {
			restored.push_back(part.id);
			prefabAnimationSystem_.ResetEntity(part.id);
			combatSystem_.ResetEntity(part.id);
			runtimeEffectSystem_.ResetParticleEntity(part.id);
			runtimeEffectSystem_.RemoveGroundWeaponMarker(part.id);
			objectSystem_.ResetReplayEntity(part.id);
			auto* entity = document.FindEntity(part.id);
			entity->transform = part.transform;
			entity->active = part.active;
			if (auto* collider = SceneEntityQuery::FindComponent(*entity, "OBBCollider"); collider && !collider->colliderIsTrigger)
				collider->colliderActive = part.solidActive;
			if (auto* body = SceneEntityQuery::FindComponent(*entity, "PhysicsBody")) body->enabled = part.bodyEnabled;
			if (const auto* animator = SceneEntityQuery::FindEnabledComponent(*entity, "Animator")) {
				if (auto* object = objectSystem_.FindObject(part.id)) {
					object->SampleAttackBody(nullptr, 0.0f);
					if (!object->PlayAnimation(static_cast<size_t>((std::max)(0, animator->animatorDefaultClip)), 0.0f, true))
						object->ClearAnimationSelection();
					object->SetAnimationPlaying(false);
				}
			}
			PauseGroundWeaponPart(document, *entity);
		}
		spawn.respawnRemaining.reset();
		++it;
	}
	if (!restored.empty())
		prefabAnimationSystem_.DiscardPresentationsForEntities(std::unordered_set<uint64_t>(restored.begin(), restored.end()));
	return restored;
}

bool RuntimeScene::EquipPickupWeapon(SceneDocument& document, uint64_t weaponId) {
	auto& view = weaponPickupView_;
	auto* weapon = document.FindEntity(weaponId);
	const auto* player = document.FindEntity(view.playerId);
	const auto* settings = player ? SceneEntityQuery::FindEnabledComponent(*player, "WeaponPickup") : nullptr;
	if (!settings || !weapon || !UsablePickupWeapon(document, *weapon)) return false;
	if (!SceneAttackRunnerSystem::CanStartEquippedAttack(document, weaponId, PickupEntryAttackName(*player),
			&pausedGroundWeaponAnimators_)) return false;
	const auto* mount = document.FindEntity(settings->weaponPickupMountEntityId);
	if (!mount || !InWeaponBranch(document, mount->id, player->id) ||
		InWeaponBranch(document, mount->id, weaponId) || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *mount)) return false;
	auto* object = objectSystem_.FindObject(weaponId);
	auto* parent = objectSystem_.FindObject(mount->id);
	if (view.reservedId && (!object || !parent)) return false;
	const auto* item = SceneEntityQuery::FindEnabledComponent(*weapon, "PickupWeapon");
	if (!document.SetParent(weaponId, mount->id)) return false;
	weaponPickupFlight_.reset();
	pendingWeaponBreak_.reset();
	ClearWeaponBreakEffects();

	weapon->transform.translate = item->pickupWeaponMountTranslation;
	weapon->transform.rotate = MakeQuaternionFromEuler(item->pickupWeaponMountRotation);
	weapon->transform.scale = item->pickupWeaponMountScale;
	for (auto& entity : document.GetEntities()) if (InWeaponBranch(document, entity.id, weaponId)) {
		// 地上目印は親変更が成功して装備が確定するまで表示を保つ。
		if (entity.parentId == weaponId && entity.name == "GroundWeaponMarker") {
			entity.active = false;
			runtimeEffectSystem_.RemoveGroundWeaponMarker(entity.id);
		}
		if (SceneEntityQuery::HasComponent(entity, "HitBox")) entity.active = false;
		if (pausedGroundWeaponAnimators_.erase(entity.id)) {
			if (auto* animator = SceneEntityQuery::FindComponent(entity, "PrefabAnimator")) animator->enabled = true;
		}
		if (pausedGroundWeaponSkeletalAutoplay_.erase(entity.id)) {
			if (auto* animator = SceneEntityQuery::FindComponent(entity, "Animator")) animator->animatorPlayOnStart = true;
		}
		if (pausedGroundWeaponParticles_.erase(entity.id)) {
			if (auto* particle = SceneEntityQuery::FindComponent(entity, "Particle")) particle->enabled = true;
		}
		if (auto* body = SceneEntityQuery::FindComponent(entity, "PhysicsBody")) body->enabled = false;
		if (auto* collider = SceneEntityQuery::FindComponent(entity, "OBBCollider"); collider && !collider->colliderIsTrigger) {
			collider->colliderActive = false;
			if (const auto binding = std::find_if(gameplayObjectBindings_.begin(), gameplayObjectBindings_.end(),
					[&](const auto& value) { return value.entityId == entity.id; });
				binding != gameplayObjectBindings_.end() && binding->collider) binding->collider->SetActive(false);
		}
	}
	if (object && parent) {
		object->SetParent(parent);
		objectSystem_.RefreshTransforms(document, {weaponId});
	}
	view.equippedId = weaponId;
	equippedGroundWeapon_ = view.reservedId != 0;
	view.candidateId = view.candidateCount = 0;
	view.candidateName.clear();
	view.remainingDurability = view.maxDurability = item->pickupWeaponMaxDurability;
	view.weaponName = item->pickupWeaponDisplayName.empty() ? weapon->name : item->pickupWeaponDisplayName;
	view.iconPath = item->pickupWeaponIconTexturePath;
	weaponPickupConsumedExecutions_.clear();
	CancelWeaponPickup();
	view.reason = SceneWeaponPickupView::Reason::None;
	return true;
}

void RuntimeScene::UpdateWeaponPickup(SceneDocument& document, bool inputAllowed, float inputDelta) {
	auto& view = weaponPickupView_;
	auto& guide = view.directionGuide;
	guide = {};
	if (!view.enabled) return;
	const auto* owner = document.FindEntity(view.playerId);
	const auto* settings = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "WeaponPickup") : nullptr;
	const bool allowed = inputAllowed && owner && !guard_.held && player_ && player_->GetObject() &&
		player_->GetPhysicsBody().isGrounded &&
		SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner) &&
		!spawnFrame_.blockedEntityIds.contains(view.playerId) && !deathSystem_.IsBlocked(view.playerId) &&
		!stateMachineSystem_.HasPendingTransition(view.playerId) && !hitReactionSystem_.IsKnockbackActive(view.playerId) &&
		PickupLocomotionAllowed(*owner, stateMachineSystem_.GetCurrentState(view.playerId));
	if (!allowed) CancelWeaponPickup();
	if (view.equippedId) return;
	if (view.reservedId) return; // 飛来中は描画済みの一件を保持し、候補の再選択をしない。
	// 破壊後の拾得入力は、戦闘のHitStopと独立して受け付ける。
	const bool canAcceptPickup = allowed && (weaponPickupAfterBreak_ || !hitStopSystem_.IsActive());
	bool pressed = false;
	view.inputLabel = owner ? eventSystem_.ReadWeaponPickupInput(*owner, canAcceptPickup && inputDelta > 0.0f, pressed) : std::string{};
	uint64_t visibleCandidate = 0;
	if (pressed && view.canPickup && drawnWeaponPickupPose_ && camera_ && camera_ == GetSceneViewCamera()) {
		const auto& drawn = *drawnWeaponPickupPose_;
		const auto* source = cameraSystem_.ActiveCameraEntity(document);
		if (drawn.document == &document && drawn.generation == document.GetContentGeneration() &&
			drawn.weapon == view.candidateId && drawn.cameraEntity == (source ? source->id : 0) &&
			drawn.cameraPath == cameraSystem_.ActiveCameraPathEntityId() && drawn.firstPerson == cameraSystem_.IsFirstPersonMode()) {
			visibleCandidate = drawn.weapon;
		}
	}
	view.candidateId = view.candidateCount = 0;
	view.candidateName.clear();
	view.canPickup = false;
	view.reason = canAcceptPickup ? SceneWeaponPickupView::Reason::NoCandidate : SceneWeaponPickupView::Reason::InputBlocked;
	if (!settings || !camera_ || !player_ || !player_->GetObject()) return;
	const auto& config = *settings;
	const auto* mount = document.FindEntity(config.weaponPickupMountEntityId);
	if (!mount || !InWeaponBranch(document, mount->id, owner->id) ||
		!SceneEntityQuery::IsEntityActiveInHierarchy(document, *mount)) return;
	const auto* mountObject = objectSystem_.FindObject(mount->id);
	const bool validPickupSettings = std::isfinite(config.weaponPickupDistance) && config.weaponPickupDistance > 0 &&
		std::isfinite(config.weaponPickupViewHalfAngleDegrees) && config.weaponPickupViewHalfAngleDegrees > 0 &&
		config.weaponPickupViewHalfAngleDegrees < 90 && std::isfinite(config.weaponPickupMaxHeightDifference) &&
		config.weaponPickupMaxHeightDifference >= 0 && std::isfinite(config.weaponPickupPullSeconds) &&
		config.weaponPickupPullSeconds > 0;
	const auto snapshot = canAcceptPickup && validPickupSettings ?
		physicsSystem_.CaptureMovementProbeSnapshot(document, gameplayObjectBindings_, player_, 0) : SceneMovementProbeSnapshot{};
	const auto playerShape = std::find_if(snapshot.shapes.begin(), snapshot.shapes.end(),
		[&](const auto& shape) { return shape.entityId == view.playerId; });
	const bool testPickup = playerShape != snapshot.shapes.end() && playerShape->valid && mountObject;
	const auto& world = player_->GetObject()->GetWorldMatrix();
	const Vector3 origin{world.m[3][0], world.m[3][1], world.m[3][2]};
	float footY = 0.0f;
	if (testPickup) {
		const auto& shape = playerShape->shape;
		const float extentY = shape.type == Collider::Type::Sphere ? shape.radius :
			std::abs(shape.axis[0].y) * shape.halfSize.x + std::abs(shape.axis[1].y) * shape.halfSize.y +
			std::abs(shape.axis[2].y) * shape.halfSize.z;
		footY = shape.center.y - extentY;
	}
	const auto* pickupCamera = GetRenderCamera();
	if (!pickupCamera) return;
	const auto& cameraWorld = pickupCamera->GetWorldMatrix();
	const Vector3 eye{cameraWorld.m[3][0], cameraWorld.m[3][1], cameraWorld.m[3][2]};
	const Vector3 forward{cameraWorld.m[2][0], cameraWorld.m[2][1], cameraWorld.m[2][2]};
	const auto viewDirection = Math::Normalize(forward);
	const bool canGuide = inputAllowed && SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner) &&
		!spawnFrame_.blockedEntityIds.contains(view.playerId) && !deathSystem_.IsBlocked(view.playerId);
	if (!canGuide && !testPickup) return;
	guide.playerWorldPosition = origin;
	std::array<double, 3> guideDistances{};
	const float minimumDot = std::cos(config.weaponPickupViewHalfAngleDegrees * std::numbers::pi_v<float> / 180.0f);
	const auto& vp = pickupCamera->GetViewProjectionMatrix();
	const auto fadedBuildings = testPickup ? FindMainViewBuildingVisibility(document, pickupCamera) :
		std::unordered_map<uint64_t, float>{};
	const std::function<bool(uint64_t)> ignoreFadedBuilding = [&](uint64_t colliderId) {
		return BelongsToFadedBuilding(document, fadedBuildings, colliderId);
	};
	const auto entryAttack = PickupEntryAttackName(*owner);
	const auto* dx = Object3dCommon::GetInstance()->GetDxCommon();
	const double viewportAspect = weaponPickupViewportAspect_ > 0.0 ? weaponPickupViewportAspect_ :
		(dx && dx->GetClientWidth() && dx->GetClientHeight()
			? double(dx->GetClientWidth()) / dx->GetClientHeight() : double(camera_->GetAspectRatio()));
	const float swapMultiplier = config.weaponPickupBreakSwapSlow.pickupDistanceMultiplier;
	const bool useSwapDistance = weaponSwapSlowRemaining_ > 0.0f &&
		std::isfinite(swapMultiplier) && swapMultiplier > 0.0f;
	const double pickupDistance = double(config.weaponPickupDistance) * (useSwapDistance ? swapMultiplier : 1.0);
	const double maxDistanceSq = pickupDistance * pickupDistance;
	double bestScreenDistanceSq = (std::numeric_limits<double>::infinity)();
	double bestHorizontalDistanceSq = maxDistanceSq;
	bool displayedCandidateValid = false;
	for (const auto& weapon : document.GetEntities()) {
		if (weapon.id == view.reservedId ||
			InWeaponBranch(document, weapon.id, owner->id) || spawnFrame_.blockedEntityIds.contains(weapon.id) ||
			!UsablePickupWeapon(document, weapon) || !objectSystem_.FindObject(weapon.id) ||
			!SceneAttackRunnerSystem::CanStartEquippedAttack(document, weapon.id, entryAttack,
				&pausedGroundWeaponAnimators_)) continue;
		const auto point = SceneTransformResolver::ResolveScene3DTransform(document, weapon).translate;
		const double distance = WeaponPickupHorizontalDistanceSq(point, origin);
		if (!std::isfinite(distance) || !std::isfinite(point.y)) continue;
		if (canGuide) {
			// 方向表示は地上武器の有効性だけを共有し、以下のE用条件より前に順位を確定する。
			uint32_t index = 0;
			while (index < guide.count && (guideDistances[index] < distance ||
				(guideDistances[index] == distance && guide.candidates[index].entityId < weapon.id))) ++index;
			if (index < guide.candidates.size()) {
				guide.count = (std::min)(guide.count + 1, static_cast<uint32_t>(guide.candidates.size()));
				for (uint32_t i = guide.count - 1; i > index; --i) {
					guideDistances[i] = guideDistances[i - 1];
					guide.candidates[i] = guide.candidates[i - 1];
				}
				guideDistances[index] = distance;
				guide.candidates[index] = {weapon.id, point};
			}
		}
		if (!testPickup || distance > maxDistanceSq ||
			std::abs(point.y - footY) > config.weaponPickupMaxHeightDifference) continue;
		const auto look = Math::Subtract(point, eye);
		const float length = Math::Length(look);
		if (!std::isfinite(length) || length <= 0.0001f ||
			Math::Dot(Math::Multiply(look, 1.0f / length), viewDirection) < minimumDot) continue;
		const auto clip = [&](int i) { return point.x * vp.m[0][i] + point.y * vp.m[1][i] + point.z * vp.m[2][i] + vp.m[3][i]; };
		const float x = clip(0), y = clip(1), z = clip(2), w = clip(3);
		if (!std::isfinite(w) || w <= 0.0f || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
			std::abs(x) > w || std::abs(y) > w || z < 0 || z > w) continue;
		const auto* item = SceneEntityQuery::FindEnabledComponent(weapon, "PickupWeapon");
		SceneStaticRaycastHit obstruction;
		if (!IsFiniteWeaponPoint(WeaponFlightMountPoint(*mountObject, *item)) ||
			physicsSystem_.RaycastStatic(eye, look, length - 0.001f, obstruction, ignoreFadedBuilding)) continue;
		++view.candidateCount;
		if (weapon.id == visibleCandidate) displayedCandidateValid = true;
		// NDCのX/Yを表示先の同じピクセル尺度へ換算。共通の高さ/2は順位に影響しない。
		const double screenX = double(x) / w * viewportAspect;
		const double screenY = double(y) / w;
		const double screenDistanceSq = screenX * screenX + screenY * screenY;
		if (screenDistanceSq > bestScreenDistanceSq ||
			(screenDistanceSq == bestScreenDistanceSq && (distance > bestHorizontalDistanceSq ||
				(distance == bestHorizontalDistanceSq && weapon.id >= view.candidateId)))) continue;
		bestScreenDistanceSq = screenDistanceSq;
		bestHorizontalDistanceSq = distance;
		view.candidateId = weapon.id;
		view.candidateWorldPosition = point;
		view.candidateName = item->pickupWeaponDisplayName.empty() ? weapon.name : item->pickupWeaponDisplayName;
	}
	guide.visible = guide.count > 0;
	view.canPickup = canAcceptPickup && view.candidateId && !view.inputLabel.empty();
	if (view.canPickup) view.reason = SceneWeaponPickupView::Reason::None;
	if (view.canPickup && pressed && displayedCandidateValid) {
		BeginWeaponPickupFlight(document, visibleCandidate, mount->id,
			config.weaponPickupPullSeconds, footY - origin.y, pickupDistance);
	}
}

void RuntimeScene::PrepareWeaponFlightAttack(const SceneDocument& document, const SceneEntity& weapon, WeaponPickupFlight& flight) const {
	const float maximumScale = runUpgradeSystem_.WeaponFlightAttackScale(flight.player);
	if (!(maximumScale > 1.0f)) return;
	const auto* owner = document.FindEntity(flight.player);
	const auto* renderer = SceneEntityQuery::FindEnabledComponent(weapon, "MeshRenderer");
	const auto* model = renderer ? ModelManager::GetInstance()->FindModel(renderer->modelPath) : nullptr;
	const auto* attacks = SceneEntityQuery::FindEnabledComponent(weapon, "AttackSet");
	Vector3 min{}, max{};
	if (!owner || !model || !attacks || !model->GetLocalBounds(min, max)) return;
	const auto entryName = PickupEntryAttackName(*owner);
	const auto entry = std::find_if(attacks->attackDefinitions.begin(), attacks->attackDefinitions.end(),
		[&](const auto& definition) { return definition.name == entryName; });
	if (entry == attacks->attackDefinitions.end()) return;

	const SceneComponent* sourceCollider = nullptr;
	float firstStart = (std::numeric_limits<float>::infinity)();
	for (const auto& window : entry->hitWindows) {
		if (!std::isfinite(window.startTime) || window.startTime < 0.0f ||
			!(window.endTime > window.startTime) || window.startTime >= firstStart) continue;
		const SceneEntity* target = document.FindEntity(window.hitBoxEntityId);
		if (!window.hitBoxEntityId && !window.hitBoxEntityName.empty()) {
			for (const auto& candidate : document.GetEntities()) {
				if (candidate.name != window.hitBoxEntityName || !InWeaponBranch(document, candidate.id, weapon.id)) continue;
				if (target) return; // 既存の装備開始と同様、不明瞭な子参照を使わない。
				target = &candidate;
			}
		}
		if (!target || !InWeaponBranch(document, target->id, weapon.id)) continue;
		const auto* hit = SceneEntityQuery::FindEnabledComponent(*target, "HitBox");
		const auto* collider = SceneEntityQuery::FindEnabledComponent(*target, "OBBCollider");
		const float damage = window.payloadSource == "WindowLegacy" ? window.damage : hit ? hit->hitBoxDamage : 0.0f;
		if (!hit || !collider || !std::isfinite(damage) || !(damage > 0.0f)) continue;
		sourceCollider = collider;
		firstStart = window.startTime;
	}
	if (!sourceCollider) return;
	WeaponPickupFlight::Attack attack{Math::Multiply(Math::Add(min, max), 0.5f),
		Math::Multiply(Math::Subtract(max, min), 0.5f), sourceCollider->colliderLayer, sourceCollider->colliderMask,
		maximumScale, flight.startWorld, {}};
	ColliderSweepShape initialShape;
	if (EvaluateWeaponFlightBox(attack, flight.startWorld, initialShape)) flight.attack = std::move(attack);
}

bool RuntimeScene::EvaluateWeaponFlightBox(const WeaponPickupFlight::Attack& attack,
	const Matrix4x4& world, ColliderSweepShape& shape) {
	if (!IsFiniteWeaponPoint(attack.localCenter) || !IsFiniteWeaponPoint(attack.localHalfSize) ||
		attack.localHalfSize.x <= 0.0f || attack.localHalfSize.y <= 0.0f || attack.localHalfSize.z <= 0.0f) return false;
	Matrix4x4 basis;
	if (!OBBCollider::TryGetRotationBasis(world, basis)) return false; // OBBではせん断を表現できない。
	OBBCollider box;
	box.SetWorldMatrix(&world);
	box.SetOffset(attack.localCenter);
	box.SetHalfSize(attack.localHalfSize);
	box.SetCollisionAttribute(attack.layer);
	box.SetCollisionMask(attack.mask);
	return CaptureColliderSweepShape(box, shape);
}

void RuntimeScene::BeginWeaponPickupFlight(SceneDocument& document, uint64_t weaponId, uint64_t mountId,
	float duration, float footOffset, double pickupDistance) {
	auto& view = weaponPickupView_;
	const auto* weapon = document.FindEntity(weaponId);
	const auto* object = objectSystem_.FindObject(weaponId);
	if (!weapon || !object) return;
	const auto startWorld = drawnWeaponPickupPose_ && drawnWeaponPickupPose_->document == &document &&
		drawnWeaponPickupPose_->generation == document.GetContentGeneration() && drawnWeaponPickupPose_->weapon == weaponId
		? drawnWeaponPickupPose_->world : object->GetWorldMatrix();
	const Vector3 point{startWorld.m[3][0], startWorld.m[3][1], startWorld.m[3][2]};
	if (!IsFiniteWeaponPoint(point)) return;
	WeaponPickupFlight flight{&document, document.GetContentGeneration(), weapon->id, view.playerId,
		mountId, weapon->parentId, weapon->transform, startWorld, point, point, 0.0f, duration, footOffset,
		pickupDistance, true, weaponPickupAfterBreak_, {}, std::nullopt};
	PrepareWeaponFlightAttack(document, *weapon, flight);
	for (auto& entity : document.GetEntities()) {
		if (!InWeaponBranch(document, entity.id, weapon->id)) continue;
		SceneComponent* body = nullptr;
		SceneComponent* solid = nullptr;
		for (auto& component : entity.components) {
			if (!component.enabled) continue;
			if (!body && component.type == "PhysicsBody") body = &component;
			if (!solid && component.type == "OBBCollider") solid = &component;
			if (body && solid) break;
		}
		const bool solidActive = solid && !solid->colliderIsTrigger && solid->colliderActive;
		const bool markerActive = entity.parentId == weapon->id && entity.name == "GroundWeaponMarker" && entity.active;
		const bool hitBoxActive = entity.active && entity.id != weapon->id && SceneEntityQuery::HasComponent(entity, "HitBox");
		if (!body && !solidActive && !markerActive && !hitBoxActive) continue;
		flight.parts.push_back({entity.id, body ? body->localId : 0, solidActive ? solid->localId : 0,
			markerActive || hitBoxActive});
		if (body) body->enabled = false;
		if (solidActive) solid->colliderActive = false;
		if (markerActive || hitBoxActive) entity.active = false;
		if (markerActive) runtimeEffectSystem_.RemoveGroundWeaponMarker(entity.id);
		// Object同期後の予約なので、今回のPhysicsに渡す借用値も同時に止める。
		for (auto& binding : gameplayObjectBindings_) {
			if (binding.entityId != entity.id) continue;
			if (body) binding.body = nullptr;
			if (solidActive && binding.collider) binding.collider->SetActive(false);
		}
	}
	weaponPickupFlight_ = std::move(flight);
	view.reservedId = weapon->id;
	view.candidateId = 0;
	view.candidateCount = 0;
	view.candidateName.clear();
	view.canPickup = false;
	view.directionGuide = {};
	view.reason = SceneWeaponPickupView::Reason::Pulling;
}

void RuntimeScene::AdvanceWeaponPickupFlight(SceneDocument& document, float unscaledDelta,
	const std::unordered_set<uint64_t>& strongReactions) {
	if (!weaponPickupFlight_ || !std::isfinite(unscaledDelta) || unscaledDelta <= 0.0f) return;
	auto& flight = *weaponPickupFlight_;
	const auto* owner = document.FindEntity(flight.player);
	const auto* config = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "WeaponPickup") : nullptr;
	auto* weapon = document.FindEntity(flight.weapon);
	const auto* mount = document.FindEntity(flight.mount);
	const auto* mountObject = objectSystem_.FindObject(flight.mount);
	const auto* item = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "PickupWeapon") : nullptr;
	const auto* parent = document.FindEntity(flight.parent);
	if (&document != flight.document || document.GetContentGeneration() != flight.generation ||
		weaponPickupView_.equippedId || weaponPickupView_.reservedId != flight.weapon ||
		!config || !mount || !mountObject || config->weaponPickupMountEntityId != flight.mount ||
		!SceneEntityQuery::IsEntityActiveInHierarchy(document, *mount) ||
		!InWeaponBranch(document, mount->id, flight.player) ||
		!weapon || !item || weapon->parentId != flight.parent || (flight.parent && !parent) ||
		!UsablePickupWeapon(document, *weapon) || spawnFrame_.blockedEntityIds.contains(flight.weapon) ||
		!player_ || !player_->GetObject() || !player_->GetPhysicsBody().isGrounded || guard_.held ||
		deathSystem_.IsBlocked(flight.player) || hitReactionSystem_.IsKnockbackActive(flight.player) ||
		stateMachineSystem_.HasPendingTransition(flight.player) ||
		!PickupLocomotionAllowed(*owner, stateMachineSystem_.GetCurrentState(flight.player))) {
		CancelWeaponPickup();
		return;
	}
	const auto& world = player_->GetObject()->GetWorldMatrix();
	const Vector3 playerPosition{world.m[3][0], world.m[3][1], world.m[3][2]};
	if (!(WeaponPickupHorizontalDistanceSq(flight.origin, playerPosition) <= flight.pickupDistance * flight.pickupDistance) ||
		!(std::abs(flight.origin.y - playerPosition.y - flight.footOffset) <= config->weaponPickupMaxHeightDifference)) {
		CancelWeaponPickup();
		return;
	}
	auto groundParentWorld = MakeIdentity4x4();
	auto worldToGroundParent = MakeIdentity4x4();
	if (parent) {
		const auto* parentObject = objectSystem_.FindObject(parent->id);
		groundParentWorld = parentObject ? parentObject->GetWorldMatrix() : SceneTransformResolver::ResolveSceneWorldMatrix(document, *parent);
		const auto determinant = Determinant(groundParentWorld);
		if (!std::isfinite(determinant) || std::abs(determinant) < 1.0e-6f) {
			CancelWeaponPickup();
			return;
		}
		worldToGroundParent = Inverse(groundParentWorld);
	}
	QuaternionTransform initial;
	if (!DecomposeAffineMatrix(Multiply(flight.startWorld, worldToGroundParent), initial.scale, initial.rotate, initial.translate)) {
		CancelWeaponPickup();
		return;
	}
	// 押下フレームのdeltaは予約より前に経過しているため、初回は地上の描画姿勢を使う。
	constexpr float liftEnd = 0.25f, growthEnd = 0.35f, shrinkStart = 0.70f;
	const float end = flight.firstSample ? 0.0f : (std::min)(flight.elapsed + unscaledDelta, flight.duration);
	const float beginProgress = flight.elapsed / flight.duration, endProgress = end / flight.duration;
	const bool arriving = end == flight.duration;
	if (arriving && flight.attack && (!objectSystem_.FindObject(flight.weapon) ||
		InWeaponBranch(document, flight.mount, flight.weapon) ||
		!SceneAttackRunnerSystem::CanStartEquippedAttack(document, flight.weapon, PickupEntryAttackName(*owner),
			&pausedGroundWeaponAnimators_))) {
		CancelWeaponPickup();
		return;
	}
	const auto raised = WeaponFlightRaisedPoint(flight.origin);
	const float travelStart = (std::max)(beginProgress, liftEnd);
	const auto travelOrigin = beginProgress <= liftEnd ? raised : flight.position;
	QuaternionTransform target;
	Matrix4x4 mountedWorld{};
	Vector3 hand{};
	if (endProgress > liftEnd) {
		mountedWorld = Multiply(MakeAffineMatrix(item->pickupWeaponMountScale,
			MakeQuaternionFromEuler(item->pickupWeaponMountRotation), item->pickupWeaponMountTranslation),
			mountObject->GetWorldMatrix());
		hand = {mountedWorld.m[3][0], mountedWorld.m[3][1], mountedWorld.m[3][2]};
		if (!IsFiniteWeaponPoint(hand)) {
			CancelWeaponPickup();
			return;
		}
		if ((!arriving || flight.attack) && !DecomposeAffineMatrix(Multiply(mountedWorld, worldToGroundParent),
			target.scale, target.rotate, target.translate)) {
			if (arriving) {
				if (!EquipPickupWeapon(document, flight.weapon)) CancelWeaponPickup();
			} else CancelWeaponPickup();
			return;
		}
	}
	QuaternionTransform previousBase = initial;
	if (flight.attack && beginProgress > liftEnd && !DecomposeAffineMatrix(
		Multiply(flight.attack->previousBaseWorld, worldToGroundParent),
		previousBase.scale, previousBase.rotate, previousBase.translate)) flight.attack.reset();
	const auto positionAt = [&](float progress) {
		if (progress <= liftEnd) return Math::Lerp(flight.origin, raised, progress / liftEnd);
		if (progress == 1.0f) return hand;
		return Math::Lerp(travelOrigin, hand, (progress - travelStart) / (1.0f - travelStart));
	};
	const auto basePoseAt = [&](float progress) {
		auto pose = initial;
		if (progress > liftEnd) {
			// 動く手元へ向かうときも、攻撃区間の始点は直前に描画した回転・拡縮を保持する。
			const float blend = flight.attack ? (progress - travelStart) / (1.0f - travelStart) :
				(progress - liftEnd) / (1.0f - liftEnd);
			const auto& start = flight.attack ? previousBase : initial;
			pose.rotate = Slerp(start.rotate, target.rotate, blend);
			pose.scale = Math::Lerp(start.scale, target.scale, blend);
		}
		const auto local = Multiply(MakeTranslateMatrix(positionAt(progress)), worldToGroundParent);
		pose.translate = {local.m[3][0], local.m[3][1], local.m[3][2]};
		return pose;
	};
	const auto displayedPose = [&](QuaternionTransform base, float progress) {
		if (flight.attack) {
			const float weight = progress < growthEnd ? progress / growthEnd :
				progress <= shrinkStart ? 1.0f : (1.0f - progress) / (1.0f - shrinkStart);
			base.scale = Math::Multiply(base.scale, 1.0f + (flight.attack->maximumScale - 1.0f) * weight);
		}
		return base;
	};
	const auto worldOf = [&](const QuaternionTransform& pose) {
		return Multiply(MakeAffineMatrix(pose.scale, pose.rotate, pose.translate), groundParentWorld);
	};

	if (flight.attack && endProgress > beginProgress) {
		// 位置、回転、倍率を同じ時刻関数から採る。区間を全部評価してから反応を確定する。
		bool invalidShape = false;
		const auto sample = [&](float progress, ColliderSweepShape& shape) {
			const auto worldPose = progress == 1.0f ? mountedWorld : worldOf(displayedPose(basePoseAt(progress), progress));
			const bool valid = EvaluateWeaponFlightBox(*flight.attack, worldPose, shape);
			invalidShape |= !valid;
			return valid;
		};
		const auto activation = [&](uint64_t id) { return enemySpawnerSystem_.GetActivationSerial(document, id); };
		// Event後のEntity配列を再取得。形状は現在のPhysics確定姿勢を使用する。
		std::vector<SceneRuntimeObjectBinding> bindings;
		objectSystem_.BuildBindings(document, bindings);
		auto blocked = spawnFrame_.blockedEntityIds;
		blocked.insert(deathSystem_.Blocked().begin(), deathSystem_.Blocked().end());
		std::vector<SceneWeaponFlightContact> contacts;
		std::vector<SceneFractureContact> fractureContacts;
		float segmentBegin = beginProgress;
		for (float boundary : {liftEnd, growthEnd, shrinkStart, endProgress}) {
			if (boundary <= segmentBegin || boundary > endProgress) continue;
			auto found = SceneCombatSystem::CollectWeaponFlightContacts(document, flight.player, flight.weapon,
				bindings, statSystem_, physicsSystem_, blocked, segmentBegin, boundary, sample, activation, fractureContacts);
			if (invalidShape) break;
			contacts.insert(contacts.end(), found.begin(), found.end());
			segmentBegin = boundary;
		}
		ColliderSweepShape finalShape;
		if (invalidShape || !sample(endProgress, finalShape)) flight.attack.reset();
		else {
			AcceptFractureContacts(document, fractureContacts);
			std::sort(contacts.begin(), contacts.end(), [](const auto& a, const auto& b) {
				if (a.progress != b.progress) return a.progress < b.progress;
				return a.enemyId != b.enemyId ? a.enemyId < b.enemyId : a.hurtBoxId < b.hurtBoxId;
			});
			for (const auto& contact : contacts) {
				if (contact.generation != document.GetContentGeneration() || contact.weaponId != flight.weapon ||
					weaponPickupView_.reservedId != flight.weapon || blocked.contains(contact.enemyId) ||
					blocked.contains(contact.hurtBoxId) || strongReactions.contains(contact.enemyId) ||
					flight.attack->staggeredEnemies.contains(contact.enemyId) ||
					activation(contact.enemyId) != contact.activationSerial) continue;
				const auto* enemy = document.FindEntity(contact.enemyId);
				const auto* hurtBox = document.FindEntity(contact.hurtBoxId);
				const auto* behavior = enemy ? SceneEntityQuery::FindEnabledComponent(*enemy, "EnemyBehavior") : nullptr;
				if (!behavior || !hurtBox || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *hurtBox) ||
					statSystem_.IsAtMin(contact.enemyId, behavior->enemyHealthStatId)) continue;
				if (hitReactionSystem_.TryApplyWeaponFlightStagger(document, contact.enemyId, enemySystem_, stateMachineSystem_)) {
					flight.attack->staggeredEnemies.insert(contact.enemyId);
					runtimeEffectSystem_.SpawnWeaponFlightHit(contact.position);
				}
			}
		}
	}
	// 装備は最終区間の接触受理より後。通常飛来と同じmount TRSへ交換する。
	if (arriving) {
		if (!EquipPickupWeapon(document, flight.weapon)) CancelWeaponPickup();
		return;
	}
	const auto base = basePoseAt(endProgress);
	const auto pose = displayedPose(base, endProgress);
	weapon->transform = pose;
	if (flight.attack) flight.attack->previousBaseWorld = worldOf(base);
	flight.position = positionAt(endProgress);
	flight.elapsed = end;
	flight.firstSample = false;
	objectSystem_.RefreshTransforms(document, {weapon->id});
}

#if defined(DEVELOPMENT)
void RuntimeScene::TraceWeaponHitWindow(const SceneDocument& document) {
	const auto& view = weaponPickupView_;
	if (!view.equippedId) return;
	const auto execution = attackRunnerSystem_.GetExecutionId(view.playerId);
	if (!execution) return;
	if (execution != weaponHitTraceExecution_ || view.documentGeneration != weaponHitTraceGeneration_) {
		weaponHitTraceExecution_ = execution;
		weaponHitTraceGeneration_ = view.documentGeneration;
		weaponHitTraceWindow_ = weaponHitTraceOverlap_ = weaponHitTraceDamage_ = false;
		const auto* state = stateMachineSystem_.GetCurrentState(view.playerId);
		const auto* weapon = document.FindEntity(view.equippedId);
		Logger::Log(std::format("[WeaponPickupHit] execution={} player={} weapon={} parent={} state={}\n",
			execution, view.playerId, view.equippedId, weapon ? weapon->parentId : 0, state ? *state : "-"));
	}
	if (weaponHitTraceOverlap_) return;
	// TEMP: 最初のWindowと最初の幾何交差だけ記録する。両武器の実HP確認後に撤去する。
	for (const auto& hit : gameplayObjectBindings_) {
		if (!hit.entity || !InWeaponBranch(document, hit.entityId, view.equippedId) ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, *hit.entity)) continue;
		const auto* payload = SceneEntityQuery::FindEnabledComponent(*hit.entity, "HitBox");
		if (!payload || payload->hitBoxAttackExecutionId != execution) continue;
		const auto* authoredOwner = document.FindEntity(payload->hitBoxOwnerEntityId);
		if (!authoredOwner && !payload->hitBoxOwnerEntityName.empty())
			authoredOwner = document.FindEntityByName(payload->hitBoxOwnerEntityName);
		const auto* owner = authoredOwner ? authoredOwner : document.FindEntity(view.playerId);
		const auto* faction = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "Faction") : nullptr;
		const auto center = hit.collider ? hit.collider->GetWorldCenter() : Vector3{};
		const SceneRuntimeObjectBinding* nearest = nullptr;
		float nearestDistance = (std::numeric_limits<float>::max)();
		bool overlap = false;
		for (const auto& hurt : gameplayObjectBindings_) {
			if (!hurt.entity || !hurt.collider || !hurt.collider->IsTrigger() || !hurt.collider->IsActive() ||
				InWeaponBranch(document, hurt.entityId, view.playerId) || deathSystem_.IsBlocked(hurt.entityId) ||
				!SceneEntityQuery::FindEnabledComponent(*hurt.entity, "HurtBox") ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, *hurt.entity)) continue;
			const bool intersects = hit.collider && hit.collider->Intersects(*hurt.collider);
			const float distance = Math::Length(Math::Subtract(hurt.collider->GetWorldCenter(), center));
			if ((intersects && !overlap) || (intersects == overlap && distance < nearestDistance)) {
				nearest = &hurt;
				nearestDistance = distance;
				overlap = intersects;
			}
		}
		if (weaponHitTraceWindow_ && !overlap) continue;
		weaponHitTraceWindow_ = true;
		weaponHitTraceOverlap_ = overlap;
		const auto target = nearest ? nearest->collider->GetWorldCenter() : Vector3{};
		const auto offset = hit.collider ? hit.collider->GetOffset() : Vector3{};
		const auto halfSize = hit.collider && hit.collider->GetType() == Collider::Type::OBB ?
			static_cast<const OBBCollider&>(*hit.collider).GetOBB().halfSize : Vector3{};
		Logger::Log(std::format("[WeaponPickupHit] execution={} time={:.3f} box={} owner={} faction={} "
			"active={} trigger={} center=({:.2f},{:.2f},{:.2f}) offset=({:.2f},{:.2f},{:.2f}) half=({:.2f},{:.2f},{:.2f}) "
			"hurt={} center=({:.2f},{:.2f},{:.2f}) baseOverlap={}\n",
			execution, attackRunnerSystem_.GetTime(view.playerId), hit.entityId, owner ? owner->id : 0,
			faction ? faction->factionName : "-", hit.collider && hit.collider->IsActive(),
			hit.collider && hit.collider->IsTrigger(), center.x, center.y, center.z, offset.x, offset.y, offset.z,
			halfSize.x, halfSize.y, halfSize.z,
			nearest ? nearest->entityId : 0, target.x, target.y, target.z, overlap));
		if (overlap) break;
	}
}
#endif

float RuntimeScene::GetWeaponSwapFadeProgress() const {
	if (weaponSwapSlowFadeSeconds_ <= 0.0) return 1.0f;
	const double x = std::clamp(weaponSwapSlowFadeElapsed_ / weaponSwapSlowFadeSeconds_, 0.0, 1.0);
	return static_cast<float>(x * x * (3.0 - 2.0 * x));
}

RuntimeScene::WeaponSwapSlowStep RuntimeScene::UpdateWeaponSwapSlowClock(bool running, float resumedFrameDelta) {
	if (weaponSwapSlowRemaining_ <= 0.0f) return {};
	const auto now = std::chrono::steady_clock::now();
	const double wallElapsed = weaponSwapSlowTick_ ?
		std::chrono::duration<double>(now - *weaponSwapSlowTick_).count() : 0.0;
	// 再開時は停止区間を捨て、旋回の配分に限って現在のフレーム長を使う。
	const double turnElapsed = weaponSwapSlowTick_ ? wallElapsed : resumedFrameDelta;
	const float slowFraction = std::isfinite(turnElapsed) && turnElapsed > 0.0 ?
		static_cast<float>(std::clamp(weaponSwapSlowRemaining_ / turnElapsed, 0.0, 1.0)) : 1.0f;
	double averageProgress = GetWeaponSwapFadeProgress();
	const double activeElapsed = (std::min)(double(weaponSwapSlowRemaining_), wallElapsed);
	if (activeElapsed > 0.0 && weaponSwapSlowFadeElapsed_ < weaponSwapSlowFadeSeconds_) {
		const double rampElapsed = (std::min)(activeElapsed, weaponSwapSlowFadeSeconds_ - weaponSwapSlowFadeElapsed_);
		const double u = weaponSwapSlowFadeElapsed_ / weaponSwapSlowFadeSeconds_;
		weaponSwapSlowFadeElapsed_ += rampElapsed;
		const double v = weaponSwapSlowFadeElapsed_ / weaponSwapSlowFadeSeconds_;
		// SmoothStepの積分差を因数分解し、短い更新で近い値を引く丸め誤差を避ける。
		const double meanRamp = u * u + u * v + v * v -
			0.5 * (u * u * u + u * u * v + u * v * v + v * v * v);
		averageProgress = (rampElapsed * meanRamp + (activeElapsed - rampElapsed)) / activeElapsed;
	}
	// 最初のPause更新を境に実時間の計測を閉じる。再開時にPause分を消費しない。
	if (weaponSwapSlowTick_)
		weaponSwapSlowRemaining_ = static_cast<float>((std::max)(0.0, weaponSwapSlowRemaining_ - wallElapsed));
	if (running && weaponSwapSlowRemaining_ > 0.0f) weaponSwapSlowTick_ = now;
	else weaponSwapSlowTick_.reset();
	return {running ? slowFraction : 0.0f, static_cast<float>(std::clamp(averageProgress, 0.0, 1.0))};
}

void RuntimeScene::ClearWeaponBreakEffects() {
	ClearWeaponSwapAfterimages();
	weaponPickupAfterBreak_ = false;
	weaponBreakDamage_ = {};
	weaponBreakSettings_ = {};
	weaponBreakSlowRemaining_ = 0.0f;
	weaponBreakSlowScale_ = 1.0f;
	weaponSwapSlowRemaining_ = 0.0f;
	weaponSwapSlowScale_ = 1.0f;
	weaponSwapSlowFadeElapsed_ = weaponSwapSlowFadeSeconds_ = 0.0;
	weaponSwapSlowTick_.reset();
}

void RuntimeScene::PrepareSceneFractures(const SceneDocument* document) {
	const uint64_t generation = document ? document->GetContentGeneration() : 0;
	if (fractureDocument_ == document && fractureGeneration_ == generation) return;
	objectSystem_.ClearModelFractures(true);
	fractureDocument_ = document;
	fractureGeneration_ = generation;
	fractureSerial_ = 0;
	fractureEffectsActive_ = false;
	hiddenFractureModels_.clear();
	preparedFracturePaths_.clear();
	if (!document || !camera_) return;
	std::unordered_map<std::string, std::unordered_set<std::string>> attempted;
	for (const auto& entity : document->GetEntities()) {
		const auto* mesh = SceneEntityQuery::FindEnabledComponent(entity, "MeshRenderer");
		if (!mesh || mesh->fractureAssetPath.empty() || mesh->modelPath.empty() ||
			preparedFracturePaths_.contains(mesh->fractureAssetPath) ||
			!attempted[mesh->fractureAssetPath].insert(mesh->modelPath).second) continue;
		std::string diagnostic;
		if (objectSystem_.PrepareModelFractureFile(mesh->fractureAssetPath, mesh->modelPath, *camera_, diagnostic)) {
			preparedFracturePaths_.insert(mesh->fractureAssetPath);
		} else {
			Logger::Log("[ModelFracture] " + mesh->fractureAssetPath + ": " + diagnostic + "\n");
		}
	}
}

bool RuntimeScene::SpawnSceneFracture(const SceneEntity& entity, const Vector3& position, const Vector3& direction,
	const Matrix4x4* objectWorldAtContact) {
	const auto* mesh = SceneEntityQuery::FindEnabledComponent(entity, "MeshRenderer");
	if (!mesh || !preparedFracturePaths_.contains(mesh->fractureAssetPath)) return false;
	const auto* source = objectSystem_.FindObject(entity.id);
	if (!source) return false;
	if (!objectSystem_.SpawnModelFracture(mesh->fractureAssetPath, *source, ++fractureSerial_, position, direction,
		objectWorldAtContact)) return false;
	fractureEffectsActive_ = true;
	return true;
}

void RuntimeScene::AcceptFractureContacts(SceneDocument& document, const std::vector<SceneFractureContact>& contacts) {
	if (fractureDocument_ != &document || fractureGeneration_ != document.GetContentGeneration()) return;
	for (const auto& contact : contacts) {
		auto* prop = document.FindEntity(contact.entityId);
		if (!prop || !SceneCombatSystem::IsFractureTarget(*prop)) continue;
		const auto collider = std::find_if(prop->components.begin(), prop->components.end(),
			[](const SceneComponent& component) { return component.enabled && component.type == "OBBCollider"; });
		if (collider == prop->components.end()) continue;
		const auto [hidden, inserted] = hiddenFractureModels_.insert(contact.entityId);
		if (!inserted) continue;
		if (!SpawnSceneFracture(*prop, contact.position, contact.direction)) {
			hiddenFractureModels_.erase(hidden);
			continue;
		}
		// 同じ更新の照会と次の同期・補足命中の両方に、実行中だけ箱の衝突終了を反映する。
		collider->colliderActive = false;
		if (auto* runtime = objectSystem_.FindModelRuntime(prop->id); runtime && runtime->collider)
			runtime->collider->SetActive(false);
	}
}

void RuntimeScene::ObserveWeaponPickupHits(SceneDocument& document, const std::vector<SceneCombatHitEvent>& hits, bool breakPhase,
	const std::unordered_map<uint64_t, Matrix4x4>& sampledWeaponWorlds,
	const std::vector<SceneAttackTimeInterval>& attackIntervals, uint64_t advancedExecution, float advancedDeadline) {
	auto& view = weaponPickupView_;
	if (!view.equippedId) return;
	for (const auto& hit : hits) {
		if (pendingWeaponBreak_) break;
		if (hit.contentGeneration != view.documentGeneration || hit.attackerEntityId != view.playerId ||
			!hit.attackExecutionId || !std::isfinite(hit.actualHpDamage) || hit.actualHpDamage <= 0 ||
			!InWeaponBranch(document, hit.hitBoxId, view.equippedId) ||
			!weaponPickupConsumedExecutions_.insert(hit.attackExecutionId).second) continue;
#if defined(DEVELOPMENT)
		if (hit.attackExecutionId == weaponHitTraceExecution_ && !weaponHitTraceDamage_) {
			weaponHitTraceDamage_ = true;
			Logger::Log(std::format("[WeaponPickupHit] accepted execution={} box={} target={} hpDamage={:.3f}\n",
				hit.attackExecutionId, hit.hitBoxId, hit.targetEntityId, hit.actualHpDamage));
		}
#endif
		if (--view.remainingDurability > 0) continue;
		const bool enhanced = weaponBreakDamage_.execution == hit.attackExecutionId &&
			weaponBreakDamage_.generation == hit.contentGeneration &&
			weaponBreakDamage_.weapon == view.equippedId && weaponBreakDamage_.player == hit.attackerEntityId;
		const bool current = attackRunnerSystem_.GetExecutionId(view.playerId) == hit.attackExecutionId;
		const float deadline = current
			? attackRunnerSystem_.GetWeaponBreakDeadline(document, view.playerId, view.equippedId, hit.attackExecutionId)
			: hit.attackExecutionId == advancedExecution ? advancedDeadline : 0.0f;
		pendingWeaponBreak_ = PendingWeaponBreak{hit.contentGeneration, view.playerId, view.equippedId,
			hit.attackExecutionId, deadline, hit.hitPosition, hit.knockbackDirection};
		if (enhanced) {
			const float stop = hit.hitStopDuration + weaponBreakSettings_.hitStopAddSeconds;
			if (std::isfinite(stop)) hitStopSystem_.Request(stop);
			pendingWeaponBreak_->particlePath = weaponBreakSettings_.particleEffectPath;
			pendingWeaponBreak_->slowScale = weaponBreakSettings_.slowScale;
			pendingWeaponBreak_->slowSeconds = weaponBreakSettings_.slowSeconds;
		}
		if (deadline <= 0.0f) {
			const auto sampled = sampledWeaponWorlds.find(hit.windowSerial);
			// 即時方式の補足窓は当該窓の姿勢を用い、採取不能なら旧破壊へフォールバック。
			CommitPendingWeaponBreak(document, breakPhase, true,
				sampled == sampledWeaponWorlds.end() ? nullptr : &sampled->second,
				sampled != sampledWeaponWorlds.end() || (hit.windowSerial & (uint64_t{1} << 63)) == 0);
			return;
		}
		// 次段と追加周回を止める。現在周回の判定や攻撃時計はCombatの後まで維持する。
		view.breaking = true;
		stateMachineSystem_.SuspendComboInput(true);
		if (current) attackRunnerSystem_.FinishWithoutLoop(view.playerId);
		break;
	}
	if (!pendingWeaponBreak_) return;
	if (deathSystem_.IsDefeated() || deathSystem_.IsBlocked(view.playerId)) {
		CommitPendingWeaponBreak(document, false, false);
		return;
	}
	const auto& pending = *pendingWeaponBreak_;
	const bool sameExecution = attackRunnerSystem_.GetExecutionId(view.playerId) == pending.execution;
	// 末尾で周回が巻き戻っていても、Combatが照合した同じ実行の区間終端を使う。
	const bool passedDeadline = std::any_of(attackIntervals.begin(), attackIntervals.end(), [&](const auto& interval) {
		return interval.documentGeneration == pending.generation && interval.ownerId == pending.player &&
			interval.attackSetEntityId == pending.weapon && interval.executionId == pending.execution &&
			interval.currentTime >= pending.deadline;
	});
	if (!sameExecution || passedDeadline || attackRunnerSystem_.GetTime(view.playerId) >= pending.deadline ||
		attackRunnerSystem_.IsFinished(view.playerId))
		CommitPendingWeaponBreak(document, breakPhase, true);
}

void RuntimeScene::CommitPendingWeaponBreak(SceneDocument& document, bool breakPhase, bool showEffects,
	const Matrix4x4* sampledWorld, bool allowFracture) {
	auto request = std::exchange(pendingWeaponBreak_, std::nullopt);
	if (!request) return;
	auto& view = weaponPickupView_;
	view.breaking = false;
	if (request->generation != document.GetContentGeneration() || request->player != view.playerId ||
		request->weapon != view.equippedId || view.remainingDurability != 0) return;
	if (showEffects && allowFracture) {
		const auto* weapon = document.FindEntity(request->weapon);
		const auto* mesh = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "MeshRenderer") : nullptr;
		if (mesh && preparedFracturePaths_.contains(mesh->fractureAssetPath)) {
			if (!sampledWorld) objectSystem_.RefreshTransforms(document, {weapon->id});
			SpawnSceneFracture(*weapon, request->hitPosition, request->impactDirection, sampledWorld);
		}
	}
	if (showEffects) {
		weaponBreakSlowScale_ = request->slowScale;
		weaponBreakSlowRemaining_ = request->slowSeconds;
	}
	BreakPickupWeapon(document, breakPhase);
	if (!showEffects) weaponPickupAfterBreak_ = false;
	if (showEffects && !request->particlePath.empty())
		runtimeEffectSystem_.SpawnWeaponBreakParticle(request->particlePath, request->hitPosition,
			{GetSceneInstanceId(), document.GetContentGeneration()},
			weaponSwapSlowRemaining_ > 0.0f ? weaponSwapSlowSerial_ : 0);
}

void RuntimeScene::BreakPickupWeapon(SceneDocument& document, bool breakPhase) {
	auto& view = weaponPickupView_;
	attackRunnerSystem_.Stop(document, view.playerId);
	stateMachineSystem_.SuspendComboInput(true);
	if (!deathSystem_.IsBlocked(view.playerId) && !stateMachineSystem_.HasPendingTransition(view.playerId)) {
		stateMachineSystem_.ResetEntity(view.playerId);
		const auto* player = document.FindEntity(view.playerId);
		const auto* animator = player ? SceneEntityQuery::FindEnabledComponent(*player, "Animator") : nullptr;
		if (auto* object = objectSystem_.FindObject(view.playerId)) {
			if (animator && animator->animatorLocomotion.enabled &&
				std::isfinite(animator->animatorTransitionDuration) && animator->animatorTransitionDuration > 0.0f)
				object->BeginWeaponBreakLocomotionReturn();
			else object->SampleAttackBody(nullptr, 0.0f);
		}
	}
	stateMachineSystem_.SetPickupWeapon(view.playerId, 0, false);
	if (auto* weapon = document.FindEntity(view.equippedId)) {
		weapon->active = false;
		const auto spawn = groundWeaponSpawns_.find(weapon->id);
		if (spawn != groundWeaponSpawns_.end()) spawn->second.respawnRemaining = 1.0f;
	}
	view.equippedId = 0;
	view.maxDurability = 0;
	view.weaponName.clear();
	view.iconPath.clear();
	weaponBreakDamage_ = {};
	equippedGroundWeapon_ = false;
	weaponPickupConsumedExecutions_.clear();
	weaponPickupAfterBreak_ = true;

	const auto* player = breakPhase && !deathSystem_.IsDefeated() && !deathSystem_.IsBlocked(view.playerId)
		? document.FindEntity(view.playerId) : nullptr;
	const auto* pickup = player ? SceneEntityQuery::FindEnabledComponent(*player, "WeaponPickup") : nullptr;
	if (pickup && pickup->weaponPickupBreakSwapSlow.seconds > 0.0f && pickup->weaponPickupBreakSwapSlow.IsValid()) {
		weaponBreakSlowRemaining_ = 0.0f;
		weaponSwapSlowRemaining_ = pickup->weaponPickupBreakSwapSlow.seconds;
		weaponSwapSlowScale_ = pickup->weaponPickupBreakSwapSlow.scale;
		weaponSwapSlowFadeSeconds_ = pickup->weaponPickupBreakSwapSlow.fadeInSeconds;
		weaponSwapSlowFadeElapsed_ = 0.0;
		weaponSwapSlowTick_ = std::chrono::steady_clock::now();
		++weaponSwapSlowSerial_;
	}
}

bool RuntimeScene::OwnsUpperLocomotionPose(const SceneDocument& document, uint64_t owner, uint64_t visual) const {
	float attackTime = 0.0f;
	return attackRunnerSystem_.IsRunning(owner) ||
		attackRunnerSystem_.GetBodyAnimation(owner, document.GetContentGeneration(), attackTime) ||
		stateMachineSystem_.OwnsLocomotionPose(document, owner) ||
		stateMachineSystem_.OwnsLocomotionPose(document, visual) ||
		stateMachineSystem_.HasPendingTransition(owner) || stateMachineSystem_.HasPendingTransition(visual) ||
		enemySystem_.OwnsLocomotionPose(owner) ||
		hitReactionSystem_.IsKnockbackActive(owner) || hitReactionSystem_.IsKnockbackActive(visual) ||
		prefabAnimationSystem_.HasPresentationTargetsIn({owner, visual});
}

void RuntimeScene::ResetLocomotionEntity(uint64_t entityId) {
	if (auto* object = objectSystem_.FindObject(entityId)) object->ClearLocomotionPose();
	std::erase_if(locomotionRuntimes_, [&](const auto& item) {
		if (item.first != entityId && item.second.ownerId != entityId) return false;
		if (item.first != entityId) {
			if (auto* object = objectSystem_.FindObject(item.first)) object->ClearLocomotionPose();
		}
		return true;
	});
}

void RuntimeScene::ClearLocomotion() {
	for (const auto& entry : locomotionRuntimes_)
		if (auto* object = objectSystem_.FindObject(entry.first)) object->ClearLocomotionPose();
	locomotionRuntimes_.clear();
}

void RuntimeScene::ApplyLocomotionFrame(const SceneDocument& document, const std::vector<LocomotionFrame>& frame,
	const SceneParticleMovementObservation& movement, float deltaTime, bool suppressOnly) {
	for (const auto& entry : frame) {
		auto* object = objectSystem_.FindObject(entry.visualId);
		const auto* visual = document.FindEntity(entry.visualId);
		const auto* owner = document.FindEntity(entry.ownerId);
		const auto* animator = visual ? SceneEntityQuery::FindEnabledComponent(*visual, "Animator") : nullptr;
		const bool active = owner && visual && object && animator && animator->animatorLocomotion.enabled &&
			!spawnFrame_.blockedEntityIds.contains(entry.ownerId) && !spawnFrame_.blockedEntityIds.contains(entry.visualId) &&
			!deathSystem_.IsBlocked(entry.ownerId) && !deathSystem_.IsBlocked(entry.visualId) &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner) &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, *visual);
		if (!active) { ResetLocomotionEntity(entry.visualId); continue; }
		const bool ownsUpperPose = OwnsUpperLocomotionPose(document, entry.ownerId, entry.visualId);
		if (entry.upperPoseAtStart || ownsUpperPose) {
			if (ownsUpperPose) object->CancelWeaponBreakLocomotionReturn();
			auto& state = locomotionRuntimes_[entry.visualId];
			state = {entry.ownerId};
			if (object->ClearLocomotionPose(true)) object->Update();
			continue;
		}
		if (suppressOnly) continue;
		const auto binding = std::find_if(gameplayObjectBindings_.begin(), gameplayObjectBindings_.end(),
			[&](const auto& bind) { return bind.entityId == entry.ownerId; });
		if (binding == gameplayObjectBindings_.end() || !binding->object) { ResetLocomotionEntity(entry.visualId); continue; }
		const bool isPlayer = player_ && binding->object == player_->GetObject();
		const auto* body = isPlayer ? &player_->GetPhysicsBody() : binding->body;
		auto& state = locomotionRuntimes_[entry.visualId];
		if (state.ownerId != entry.ownerId) {
			object->ClearLocomotionPose();
			state = {entry.ownerId};
		}
		const auto& settings = animator->animatorLocomotion;
		const auto resolve = [&](const std::string& name) -> std::optional<size_t> {
			std::optional<size_t> result;
			if (!name.empty()) for (size_t i = 0; i < object->GetAnimationClipCount(); ++i) {
				if (object->GetAnimationClipName(i) != name) continue;
				if (result) return std::nullopt;
				result = i;
			}
			return result;
		};
		const auto idle = resolve(settings.idleClip);
		const auto walk = resolve(settings.walk.clip);
		const auto validSpeed = [](float speed) { return std::isfinite(speed) && speed > 0.0f; };
		if (!idle || !walk || !validSpeed(settings.walk.referenceSpeed)) {
			ResetLocomotionEntity(entry.visualId);
			object->Update();
			continue;
		}
		bool continuous = true;
		const auto* ancestor = owner;
		for (size_t depth = 0; ancestor && depth < document.GetEntities().size(); ++depth) {
			if (movement.discontinuous.contains(ancestor->id)) { continuous = false; break; }
			ancestor = document.FindEntity(ancestor->parentId);
		}
		if (!continuous) {
			ResetLocomotionEntity(entry.visualId);
			object->Update();
			continue;
		}
		Vector3 accepted{};
		const auto intent = movement.voluntaryLocalDelta.find(entry.ownerId);
		if (body && body->isGrounded && intent != movement.voluntaryLocalDelta.end() &&
			(!isPlayer || (!player_->IsInWater() && !guard_.held))) {
			auto voluntary = intent->second;
			if (const auto* parent = document.FindEntity(owner->parentId)) {
				const auto world = ParticleMovementWorld(document, objectSystem_, *parent);
				voluntary = {voluntary.x * world.m[0][0] + voluntary.y * world.m[1][0] + voluntary.z * world.m[2][0], 0.0f,
					voluntary.x * world.m[0][2] + voluntary.y * world.m[1][2] + voluntary.z * world.m[2][2]};
			}
			const auto delta = Math::Subtract(ParticleMovementOrigin(document, objectSystem_, *owner), entry.start);
			if (std::isfinite(delta.x) && std::isfinite(delta.z)) accepted = ProjectVoluntaryMovement(voluntary, delta);
		}
		const float speed = std::hypot(accepted.x, accepted.z) / deltaTime;
		const bool wasMoving = state.moving;
		state.moving = std::isfinite(speed) && (wasMoving ? speed > 0.06f : speed >= 0.12f);
		std::optional<size_t> clip = idle;
		float rate = 1.0f;
		if (state.moving) {
			const auto& world = binding->object->GetWorldMatrix();
			const auto direction = Math::Normalize(accepted);
			const float forward = Math::Dot(direction, Math::Normalize({world.m[2][0], 0.0f, world.m[2][2]}));
			const float right = Math::Dot(direction, Math::Normalize({world.m[0][0], 0.0f, world.m[0][2]}));
			const float axisDifference = std::abs(forward) - std::abs(right);
			const bool wasLongitudinal = state.direction == LocomotionDirection::Forward || state.direction == LocomotionDirection::Back;
			const bool longitudinal = wasMoving && std::abs(axisDifference) < 0.15f ? wasLongitudinal : axisDifference >= 0.0f;
			state.direction = longitudinal ? (forward >= 0.0f ? LocomotionDirection::Forward : LocomotionDirection::Back) :
				(right >= 0.0f ? LocomotionDirection::Right : LocomotionDirection::Left);
			const auto* gait = &settings.walk;
			switch (state.direction) {
			case LocomotionDirection::Back: gait = &settings.back; break;
			case LocomotionDirection::Left: gait = &settings.strafeLeft; break;
			case LocomotionDirection::Right: gait = &settings.strafeRight; break;
			case LocomotionDirection::Forward: break;
			}
			const auto* playerBehavior = isPlayer ? SceneEntityQuery::FindEnabledComponent(*owner, "PlayerBehavior") : nullptr;
			if (gait->clip.empty() && playerBehavior && playerBehavior->playerBodyFacingMode == "MoveInputDirection")
				gait = &settings.walk;
			const auto run = isPlayer ? resolve(settings.run.clip) : std::nullopt;
			state.running = isPlayer && gait == &settings.walk && run && player_->IsRunRequested() &&
				validSpeed(settings.run.referenceSpeed) && speed >= player_->GetWalkSpeed() * (state.running ? 1.10f : 1.20f);
			if (state.running) gait = &settings.run;
			const auto selected = gait == &settings.walk ? walk : gait == &settings.run ? run : resolve(gait->clip);
			if (selected && validSpeed(gait->referenceSpeed)) {
				clip = selected;
				rate = std::clamp(speed / gait->referenceSpeed, 0.60f, 1.60f);
			}
		} else {
			state.running = false;
		}
		if (!object->AdvanceLocomotionPose(*clip, rate, deltaTime, animator->animatorTransitionDuration))
			object->ClearLocomotionPose();
		object->Update();
	}
}

std::optional<SceneDistributedSpawnWorld> RuntimeScene::CaptureDistributedSpawnWorld(SceneDocument& document) {
	const auto* owner = document.FindEntityByName("Player");
	if (!owner || !player_ || !player_->GetObject() ||
		!SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner)) return std::nullopt;
	// Eventや出現でDocument配列が変わり得るため、占有判定には採取時点の値だけを渡す。
	std::vector<SceneRuntimeObjectBinding> bindings;
	for (auto& entity : document.GetEntities()) {
		auto* runtime = objectSystem_.FindModelRuntime(entity.id);
		if (!runtime || !runtime->hasCollider || !runtime->collider ||
			!runtime->collider->IsActive() || runtime->collider->IsTrigger()) continue;
		bool moves = entity.id == owner->id;
		const SceneEntity* node = &entity;
		for (size_t depth = 0; !moves && node && depth <= document.GetEntities().size();
			++depth, node = document.FindEntity(node->parentId)) {
			const auto* body = objectSystem_.FindModelRuntime(node->id);
			moves = node->id == owner->id || (body && body->hasPhysicsBody && body->physicsBody.type != PhysicsBodyType::Static) ||
				SceneEntityQuery::FindEnabledComponent(*node, "PrefabAnimator");
		}
		if (moves && !enemySpawnerSystem_.IsDistributedPreparationEntity(entity.id))
			bindings.push_back({entity.id, &entity, runtime->object.get(), runtime->collider});
	}
	const auto snapshot = physicsSystem_.CaptureMovementProbeSnapshot(document, bindings, player_, 0);
	const auto& world = player_->GetObject()->GetWorldMatrix();
	SceneDistributedSpawnWorld result{{world.m[3][0], world.m[3][1], world.m[3][2]}, {}};
	result.ambushStaticShapeClear = [this](const ColliderSweepShape& shape) {
		float fraction = 1.0f;
		// 接地面は支持として許し、出現時に壁や天井へ重なる位置は除外する。
		return !physicsSystem_.SweepStaticShape(shape, {}, fraction);
	};
	result.ambushHasSupport = [this](uint64_t floor, const Vector3& foot) {
		SceneStaticRaycastHit support;
		return physicsSystem_.RaycastStatic({foot.x, foot.y + 0.05f, foot.z}, {0.0f, -1.0f, 0.0f}, 0.10f, support) &&
			support.entityId == floor && support.normal.y >= 0.65f;
	};
	bool hasPlayerShape = false;
	for (const auto& entry : snapshot.shapes) {
		if (!entry.valid) return std::nullopt;
		hasPlayerShape |= entry.rootId == owner->id;
		auto& blocker = result.occupied.emplace_back(entry.shape);
		// 占有は戦闘・物理のTeamやLayer設定に依存しない。
		blocker.attribute = blocker.mask = 0xffffffffu;
	}
	return hasPlayerShape ? std::optional{std::move(result)} : std::nullopt;
}

std::optional<RuntimeScene::AmbushEntranceSample> RuntimeScene::SampleAmbushEntrance() const {
	if (!player_) return std::nullopt;
	SceneStaticRaycastHit support;
	if (!physicsSystem_.TryGetPlayerStaticSupport(player_->GetPhysicsBody(), support)) return std::nullopt;
	return AmbushEntranceSample{support.entityId, support.position};
}

void RuntimeScene::ObserveAmbushEntrance(const SceneDocument& document, const std::vector<SceneAmbushSite>& sites,
	const std::optional<AmbushEntranceSample>& before, const Vector3& voluntaryDelta) {
	if (ambushSiteGeneration_ != document.GetContentGeneration()) {
		ambushSiteGeneration_ = document.GetContentGeneration();
		ambushVisit_.reset();
	}
	if (enemySpawnerSystem_.HasPublishedSpecialAmbush()) return;
	if (sites.empty()) {
		ambushVisit_.reset();
		enemySpawnerSystem_.SetSpecialAmbush(std::nullopt);
		return;
	}
	const auto after = SampleAmbushEntrance();
	std::optional<SceneEnemySpawnerSystem::SpecialAmbush> request;
	float firstCrossing = (std::numeric_limits<float>::infinity)();
	constexpr float degreesToRadians = std::numbers::pi_v<float> / 180.0f;
	for (const auto& site : sites) {
		const auto floor = site.supportFloorEntityId;
		const auto depthLimit = site.entryDepth;
		if (!after || after->floor != floor || !std::isfinite(depthLimit) || depthLimit <= 0.0f ||
			site.enemyPrefabPath.empty()) continue;
		const auto* coordinates = site.coordinates ? &*site.coordinates : nullptr;
		SceneAmbushSiteKey key{SceneAmbushSiteKind::LegacyEntrance, site.entranceEntityId, 0};
		const SceneEntity* marker = nullptr;
		Vector3 scale, origin;
		Vector3 inward;
		if (coordinates) {
			if (!coordinates->pointId || !std::isfinite(coordinates->entranceYawDegrees) ||
				!std::isfinite(coordinates->spawnYawDegrees) ||
				!(coordinates->entranceWidth > 0.0f) || !(coordinates->entranceHeight > 0.0f)) continue;
			key = {SceneAmbushSiteKind::Coordinates, gameFlowSystem_.DirectorEntityId(), coordinates->pointId};
			origin = coordinates->entrancePosition;
			scale = {coordinates->entranceWidth, coordinates->entranceHeight, 1.0f};
			const auto yaw = coordinates->entranceYawDegrees * degreesToRadians;
			inward = {std::sin(yaw), 0.0f, std::cos(yaw)};
		} else {
			const auto* entrance = document.FindEntity(site.entranceEntityId);
			marker = document.FindEntity(site.spawnMarkerEntityId);
			if (!entrance || !marker ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, *entrance) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, *marker)) continue;
			Quaternion rotation;
			const auto door = SceneTransformResolver::ResolveSceneWorldMatrix(document, *entrance);
			if (!DecomposeAffineMatrix(door, scale, rotation, origin)) continue;
			const auto basis = MakeRotateMatrix(rotation);
			inward = {basis.m[2][0], 0.0f, basis.m[2][2]};
		}
		const float horizontal = Math::Length(inward);
		if (!(horizontal > 1e-5f) || !std::isfinite(horizontal)) continue;
		inward = Math::Multiply(inward, 1.0f / horizontal);
		const Vector3 right{inward.z, 0.0f, -inward.x};
		const float halfWidth = std::abs(scale.x) * 0.5f;
		const float halfHeight = std::abs(scale.y) * 0.5f;
		if (!std::isfinite(halfWidth) || !std::isfinite(halfHeight)) continue;
		const auto current = Math::Subtract(after->foot, origin);
		const auto depth = Math::Dot(current, inward);
		if (!(halfWidth > 0.0f && halfHeight > 0.0f && depth >= 0.0f && depth <= depthLimit &&
			std::abs(Math::Dot(current, right)) <= halfWidth && std::abs(current.y) <= halfHeight)) continue;
		float crossing = -1.0f;
		if (!ambushVisit_ || key != *ambushVisit_) {
			if (!before || before->floor != floor) continue;
			const auto previous = Math::Subtract(before->foot, origin);
			const float previousDepth = Math::Dot(previous, inward);
			if (!(previousDepth < 0.0f) || !(Math::Dot(voluntaryDelta, inward) >= -previousDepth)) continue;
			crossing = -previousDepth / (depth - previousDepth);
			const auto point = Math::Add(previous, Math::Multiply(Math::Subtract(current, previous), crossing));
			if (std::abs(Math::Dot(point, right)) > halfWidth || std::abs(point.y) > halfHeight) continue;
		}
		if (request && std::tie(firstCrossing, request->site) <= std::tie(crossing, key)) continue;
		Vector3 point;
		float yaw = 0.0f;
		if (coordinates) {
			point = coordinates->spawnPosition;
			yaw = coordinates->spawnYawDegrees * degreesToRadians;
		} else {
			const auto start = SceneTransformResolver::ResolveSceneWorldMatrix(document, *marker);
			Vector3 spawnScale;
			Quaternion spawnRotation;
			if (!DecomposeAffineMatrix(start, spawnScale, spawnRotation, point)) continue;
			const auto spawnBasis = MakeRotateMatrix(spawnRotation);
			const Vector3 forward{spawnBasis.m[2][0], 0.0f, spawnBasis.m[2][2]};
			if (!(Math::Length(forward) > 1e-5f)) continue;
			yaw = std::atan2(forward.x, forward.z);
		}
		if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z)) continue;
		// 入口と出現点の両方を制作側の下層床に拘束する。
		SceneStaticRaycastHit spawnFloor;
		const Vector3 probe{point.x, point.y + 0.05f, point.z};
		if (!physicsSystem_.RaycastStatic(probe, {0.0f, -1.0f, 0.0f}, 0.10f, spawnFloor) ||
			spawnFloor.entityId != floor || spawnFloor.normal.y < 0.65f) continue;
		firstCrossing = crossing;
		request = SceneEnemySpawnerSystem::SpecialAmbush{key, floor, site.enemyPrefabPath, spawnFloor.position,
			MakeQuaternionFromEuler({0.0f, yaw, 0.0f})};
	}
	ambushVisit_ = request ? std::optional{request->site} : std::nullopt;
	enemySpawnerSystem_.SetSpecialAmbush(std::move(request));
}

bool RuntimeScene::IsLiveCombatEnemy(const SceneDocument& document, const SceneEntity& entity, const SceneSpawnFrame& frame) const {
	const auto* behavior = SceneEntityQuery::FindEnabledComponent(entity, "EnemyBehavior");
	float hp = 0.0f, minimum = 0.0f;
	return behavior && !frame.blockedEntityIds.contains(entity.id) && !deathSystem_.IsBlocked(entity.id) &&
		SceneEntityQuery::IsEntityActiveInHierarchy(document, entity) &&
		statSystem_.TryGet(entity.id, behavior->enemyHealthStatId, hp, &minimum) && std::isfinite(hp) && hp > minimum;
}

void RuntimeScene::ClearCombatFocus() {
	combatPresentationCamera_ = nullptr;
	cameraSystem_.ClearCombatFocusPresentation();
}

void RuntimeScene::UpdateCombatFocus(const SceneDocument& document, float deltaTime) {
	if (!camera_ || GetSceneViewCamera() != camera_ || cameraSystem_.IsFirstPersonMode() ||
		cameraSystem_.ActiveCameraPathEntityId() || replayGameFrameReady_ || deathSystem_.IsDefeated()) {
		ClearCombatFocus();
		return;
	}
	const auto* player = player_ ? document.FindEntityByName("Player") : nullptr;
	const uint64_t owner = player ? player->id : 0;
	uint64_t id = attackRunnerSystem_.GetCombatFocusTarget(owner, document.GetContentGeneration());
	const auto* target = id ? document.FindEntity(id) : nullptr;
	Vector3 focus{};
	if (target && IsLiveCombatEnemy(document, *target, spawnFrame_)) {
		uint64_t selectedHurtBox = 0;
		for (const auto& entity : document.GetEntities()) {
			if ((selectedHurtBox && entity.id >= selectedHurtBox) || spawnFrame_.blockedEntityIds.contains(entity.id) ||
				!SceneEntityQuery::FindEnabledComponent(entity, "HurtBox") ||
				!InWeaponBranch(document, entity.id, id) || !SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
			const auto* runtime = objectSystem_.FindModelRuntime(entity.id);
			ColliderSweepShape shape{};
			if (runtime && runtime->collider && runtime->collider->IsActive() &&
				CaptureColliderSweepShape(*runtime->collider, shape)) {
				selectedHurtBox = entity.id;
				focus = shape.center;
			}
		}
		if (!selectedHurtBox) {
			focus = SceneTransformResolver::ResolveScene3DTransform(document, *target).translate;
			Vector3 playerFocus{};
			float minimumCoverage = 1.0f;
			if (player && cameraSystem_.TryGetPlayerFollowFocus(document, playerFocus, minimumCoverage))
				focus.y += playerFocus.y - SceneTransformResolver::ResolveScene3DTransform(document, *player).translate.y;
		}
	} else {
		if (id) attackRunnerSystem_.InvalidateCombatFocusTarget(owner);
		id = 0;
	}
	cameraSystem_.UpdateCombatFocusPresentation(document, *camera_, runtimeObjectBindings_, id, focus, deltaTime);
	combatPresentationCamera_ = cameraSystem_.GetCombatFocusPresentationCamera();
}

void RuntimeScene::CollectEnemyDirectionCandidates(
	const SceneDocument& document, const SceneSpawnFrame& frame, const Vector3& playerPosition, bool collectGuide) {
	const auto* player = document.FindEntity(gameFlowSystem_.MilestonePlayerId());
	for (const auto& enemy : document.GetEntities()) {
		if (!IsLiveCombatEnemy(document, enemy, frame) ||
			(player && !SceneCombatSystem::IsGuardOpponent(document, *player, enemy))) continue;
		const auto* model = objectSystem_.FindModelRuntime(enemy.id);
		if (!model || !model->replayIncarnation) continue;
		const auto pos = SceneTransformResolver::ResolveScene3DTransform(document, enemy).translate;
		if (!IsFiniteWeaponPoint(pos) || std::abs(pos.y - playerPosition.y) > 3.0f) continue;
		const float distance = std::hypot(pos.x - playerPosition.x, pos.z - playerPosition.z);
		if (!std::isfinite(distance)) continue;
		if (distance <= kNearbyCombatEnemyDistance) ++nearbyCombatEnemyCount_;
		if (collectGuide) enemyDirectionCandidates_.push_back({enemy.id, model->replayIncarnation, pos, distance});
	}
}

bool RuntimeScene::CanShowEnemyDirectionGuide(const SceneDocument& document) const {
	const auto& view = weaponPickupView_;
	const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	return sceneManager_ && !sceneManager_->IsGamePaused() && !gamePauseSystem_.IsPaused() &&
		(!execution || execution->IsPlaying()) &&
		!sceneManager_->IsTransitionHeld() && !sceneManager_->IsDrawingEditorUIView() &&
		!uiControl_.blockGameplayInput && !uiGameplayInputBlocked_ &&
		gameFlowSystem_.UsesKillMilestones() && gameFlowSystem_.IsPhaseActive() &&
		view.equippedId && !view.reservedId && !weaponPickupFlight_ && weaponSwapSlowRemaining_ <= 0.0f &&
		view.sceneInstanceId == GetSceneInstanceId() && view.documentGeneration == document.GetContentGeneration() &&
		!deathSystem_.IsDefeated() && !deathSystem_.IsBlocked(view.playerId) && !replayGameFrameReady_;
}

void RuntimeScene::UpdateEnemyDirectionGuide(const SceneDocument& document, const Camera& camera,
	const std::unordered_map<uint64_t, float>& outlinedBuildings) {
	const auto previous = enemyDirectionGuide_;
	enemyDirectionGuide_ = {};
	if (!CanShowEnemyDirectionGuide(document) || !player_ || !player_->GetObject()) return;
#if defined(DEVELOPMENT)
	size_t unavailableBounds = 0;
	size_t outsideView = 0;
	size_t occluded = 0;
	// DEBUG: 案内の試遊確認後に回収。描画提出と可視抑止を同じScene世代で比較する。
	const auto trace = [&](std::string_view reason, uint64_t target) {
		const auto now = std::chrono::steady_clock::now();
		if (now < nextEnemyDirectionTrace_) return;
		nextEnemyDirectionTrace_ = now + std::chrono::seconds(1);
		Logger::Log(std::format("[EnemyDirection] scene={} generation={} nearby={} candidates={} result={} entity={} noBounds={} outsideProbes={} blockedProbes={}\n",
			GetSceneInstanceId(), document.GetContentGeneration(), nearbyCombatEnemyCount_, enemyDirectionCandidates_.size(), reason, target,
			unavailableBounds, outsideView, occluded));
	};
#endif
	if (enemyDirectionCandidates_.empty()) {
#if defined(DEVELOPMENT)
		trace("no-eligible-enemy", 0);
#endif
		return;
	}
	const auto& playerWorld = player_->GetObject()->GetWorldMatrix();
	const Vector3 origin{playerWorld.m[3][0], playerWorld.m[3][1], playerWorld.m[3][2]};
	const auto eye = camera.GetTranslate();
	const auto ignoreFades = [&](uint64_t id) { return BelongsToFadedBuilding(document, outlinedBuildings, id); };
	const bool hasNearbyEnemies = nearbyCombatEnemyCount_ > 0;
	const EnemyDirectionCandidate* nearest = nullptr;
	const EnemyDirectionCandidate* retained = nullptr;
	for (const auto& enemy : enemyDirectionCandidates_) {
		if (hasNearbyEnemies && enemy.distance > kNearbyCombatEnemyDistance) continue;
		if (!nearest || std::tie(enemy.distance, enemy.id) < std::tie(nearest->distance, nearest->id)) nearest = &enemy;
		if (previous.documentGeneration == document.GetContentGeneration() && previous.sceneInstanceId == GetSceneInstanceId() &&
			previous.targetId == enemy.id && previous.targetIncarnation == enemy.incarnation) retained = &enemy;
	}
	if (!nearest) return;
	if (retained && retained->distance <= nearest->distance + 0.75f) nearest = retained;

	// 近傍の可視抑止は従来どおり。遠方だけのときは案内候補一体の表示だけを照会する。
	for (const auto& enemy : enemyDirectionCandidates_) {
		if (hasNearbyEnemies ? enemy.distance > kNearbyCombatEnemyDistance : &enemy != nearest) continue;
#if defined(DEVELOPMENT)
		bool hasBounds = false;
#endif
		for (const auto& visual : document.GetEntities()) {
			const auto* mesh = SceneEntityQuery::FindEnabledComponent(visual, "MeshRenderer");
			if (!mesh || mesh->modelPath.empty() ||
				!InWeaponBranch(document, visual.id, enemy.id) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, visual)) continue;
			const auto* object = objectSystem_.FindObject(visual.id);
			Matrix4x4 world{};
			Vector3 low{}, high{};
			if (!object || !object->HasDrawableModel()) continue;
			const auto* model = ModelManager::GetInstance()->FindModel(mesh->modelPath);
			// 主画面に確定した描画行列を使う。残像採取専用のディゾルブ閾値で可視確認を落とさない。
			if (!model || !object->TryGetRenderWorldMatrix(world) || !model->GetLocalBounds(low, high)) continue;
#if defined(DEVELOPMENT)
			hasBounds = true;
#endif
			const auto clip = Multiply(world, camera.GetViewProjectionMatrix());
			const bool canOutline = !outlinedBuildings.empty() &&
				!outlinedBuildings.contains(visual.id) && !outlinedBuildings.contains(visual.parentId) &&
				IsOcclusionOutlineTarget(document, visual);
			for (const float height : {0.6f, 0.90f}) {
				const Vector3 local{(low.x + high.x) * 0.5f, Math::Lerp(low.y, high.y, height), (low.z + high.z) * 0.5f};
				const auto coordinate = [&](int axis) {
					return local.x * clip.m[0][axis] + local.y * clip.m[1][axis] + local.z * clip.m[2][axis] + clip.m[3][axis];
				};
				const float x = coordinate(0), y = coordinate(1), z = coordinate(2), w = coordinate(3);
				// 外接箱の端と視野が触れただけでは、敵を認識できるとは限らない。
				if (!std::isfinite(w) || w <= 0.0f || !(std::abs(x) < w && std::abs(y) < w && z >= 0.0f && z <= w)) {
#if defined(DEVELOPMENT)
					++outsideView;
#endif
					continue;
				}
				const auto look = Math::Subtract(TransformLocalPoint(local, world), eye);
				const float length = Math::Length(look);
				if (!std::isfinite(length) || length <= 0.001f) continue;
				SceneStaticRaycastHit blocker;
				const bool visible = !physicsSystem_.RaycastStatic(eye, look, length - 0.001f, blocker);
				if (visible || (canOutline && !physicsSystem_.RaycastStatic(eye, look, length - 0.001f, blocker, ignoreFades))) {
#if defined(DEVELOPMENT)
					trace(visible ? "visible" : "outlined", enemy.id);
#endif
					return;
				}
#if defined(DEVELOPMENT)
				++occluded;
#endif
			}
		}
#if defined(DEVELOPMENT)
		if (!hasBounds) ++unavailableBounds;
#endif
	}
	enemyDirectionGuide_ = {GetSceneInstanceId(), document.GetContentGeneration(), nearest->id, nearest->incarnation,
		origin, nearest->position, true};
#if defined(DEVELOPMENT)
	trace("hud-candidate", nearest->id);
#endif
}

std::optional<SceneDistributedSpawnView> RuntimeScene::CaptureDistributedSpawnView(const SceneDocument& document) const {
	if (!camera_ || GetSceneViewCamera() != camera_ || !sceneManager_ ||
		sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId()) return std::nullopt;
	const auto* cameraEntity = cameraSystem_.ActiveCameraEntity(document);
	const auto* dx = Object3dCommon::GetInstance()->GetDxCommon();
	if (!cameraEntity || !dx || !dx->GetClientWidth() || !dx->GetClientHeight()) return std::nullopt;
	const float aspect = static_cast<float>(dx->GetClientWidth()) / static_cast<float>(dx->GetClientHeight());
	// ここでは描画のTAAオフセットを足す前の実Camera行列を読む。
	const auto* presentation = GetRenderCamera();
	if (!presentation) return std::nullopt;
	const auto& vp = presentation->GetViewProjectionMatrix();
	for (const auto& row : vp.m) for (float value : row) if (!std::isfinite(value)) return std::nullopt;
	return SceneDistributedSpawnView{GetSceneInstanceId(), document.GetContentGeneration(),
		cameraEntity->id, cameraSystem_.ActiveCameraPathEntityId(), cameraSystem_.IsFirstPersonMode(), aspect, vp};
}

bool RuntimeScene::IsDistributedSpawnEntitySynchronized(const SceneEntity& entity) const {
	const auto* runtime = objectSystem_.FindModelRuntime(entity.id);
	if (!runtime || !runtime->object) return false;
	for (const auto& row : runtime->object->GetWorldMatrix().m)
		for (float value : row) if (!std::isfinite(value)) return false;
	if (const auto* mesh = SceneEntityQuery::FindEnabledComponent(entity, "MeshRenderer");
		mesh && !mesh->modelPath.empty() && !runtime->object->HasDrawableModel()) return false;
	if (SceneEntityQuery::FindEnabledComponent(entity, "Animator") && runtime->object->HasAnimation() &&
		!runtime->animatorInitialized) return false;
	if (const auto* collider = SceneEntityQuery::FindEnabledComponent(entity, "OBBCollider"); collider && collider->colliderActive) {
		ColliderSweepShape shape;
		if (!runtime->collider || !CaptureColliderSweepShape(*runtime->collider, shape)) return false;
	}
	if (SceneEntityQuery::FindEnabledComponent(entity, "PhysicsBody") && !runtime->hasPhysicsBody) return false;
	if (const auto* behavior = SceneEntityQuery::FindEnabledComponent(entity, "EnemyBehavior");
		behavior && !behavior->enemyHealthStatId.empty()) {
		float hp = 0.0f;
		if (!statSystem_.TryGet(entity.id, behavior->enemyHealthStatId, hp)) return false;
	}
	return true;
}

void RuntimeScene::ReleaseGuard() {
	if (guard_.window) guard_.cooldown = guard_.rearmSeconds;
	guard_.held = guard_.window = false;
	guard_.requireRelease = guard_.owner != 0;
	runtimeEffectSystem_.ClearGuardParticles();
}

void RuntimeScene::Update(float deltaTime)
{
	weaponSelectionReady_ = false;
	if ((sceneManager_ && sceneManager_->IsGameExitPending()) ||
		(sceneInstance_ && !sceneInstance_->GetOpeningError().empty())) {
		ClearMilestonePickups(GetSceneDocument());
		ClearLiveWeaponFx();
		ClearWeaponSwapAfterimages();
		runtimeEffectSystem_.ClearWeaponSelectionAura();
		audioSystem_.SuspendPoseAudio();
		lastSpatialAudioSample_.reset();
		return;
	}
	if (progressiveEdit_) {
		ClearLiveWeaponFx();
		ClearWeaponSwapAfterimages();
		runtimeEffectSystem_.ClearWeaponSelectionAura();
		if (auto* document = GetSceneDocument()) {
#if defined(DEVELOPMENT)
			debugSystem_.DrawEditor(document, objectSystem_, false);
			if (progressiveEditMonitorStarted_) monitorSystem_.DrawEditor(document, GetSceneViewCamera());
#endif
			postProcessProfileSystem_.Sync(*document);
			objectSystem_.SyncProgressiveEditValues(*document);
			environmentSystem_.SyncProgressiveEditSkybox(*document);
			std::vector<SceneRuntimeObjectBinding> bindings;
			objectSystem_.BuildBindings(*document, bindings);
			environmentSystem_.ApplyProgressiveEditReflections(bindings);
			if (progressiveEditTextStarted_ && (progressiveEditTextGeneration_ != document->GetContentGeneration() ||
				progressiveEditTextRevision_ != document->GetRevision())) {
				textRenderSystem_.SyncProgressiveEdit(*document, false);
				progressiveEditTextGeneration_ = document->GetContentGeneration();
				progressiveEditTextRevision_ = document->GetRevision();
			}
			if (progressiveEditLighting_) lightingSystem_.Sync(document);
			environmentSystem_.Update(deltaTime);
			cameraSystem_.UpdateBeforeSimulation(*document, camera_, nullptr, runtimeObjectBindings_,
				deltaTime, false, false, false);
			cameraSystem_.UpdateAfterSimulation(*document, camera_, nullptr, runtimeObjectBindings_,
				deltaTime, false, false, false);
#if defined(DEVELOPMENT)
			debugSystem_.AddDebugDraw(document, objectSystem_, cameraSystem_, camera_, false, false, false,
				runUpgradeSystem_.GetModifiers());
#endif
		}
		Object3dCommon::GetInstance()->SetDefaultCamera(camera_);
		return;
	}
	if (initialPreparationStage_ == InitialPreparationStage::Ready) {
		// 設定変更時にログを確保するsetterは無割当のCommitから外す。
		ParticleManager::GetInstance()->SetGpuParticleEnabled(true);
		if (const auto* document = GetSceneDocument()) PrepareUpgradeHudAssets(*document, uiRenderSystem_);
		initialPreparationStage_ = InitialPreparationStage::Idle;
	}
	++replayUpdateSerial_;
	ApplyPendingUiAudio();
	// 成功時はこのRuntime自体が置換される。失敗時だけ生存側が結果を一回消費する。
	if (sceneManager_ && pendingRestartSceneInstanceId_ != kInvalidSceneInstanceId) {
		SceneLoadOutcome outcome;
		if (sceneManager_->ConsumeLoadOutcome(pendingRestartSceneInstanceId_, outcome)) {
			pendingRestartSceneInstanceId_ = kInvalidSceneInstanceId;
			if (outcome.status == SceneLoadStatus::Failed)
				ReportSceneRestartFailure("SceneRestart:LoadFailed " + outcome.diagnostic);
		}
	}
	SceneExecutionContext* executionContext = sceneManager_
		? sceneManager_->GetExecutionContext()
		: nullptr;
	const bool editing = executionContext && executionContext->IsEditing();
	const bool playing = !executionContext || executionContext->IsPlaying();
	SceneDocument* activeDocument = GetSceneDocument();
	if ((!playing && !(executionContext && executionContext->IsPaused())) || !activeDocument) {
		ClearMilestonePickups(activeDocument);
		weaponPickupView_ = {};
		pendingWeaponBreak_.reset();
		groundWeaponSpawns_.clear();
		ClearLocomotion();
		CancelWeaponPickup();
	}
	if (activeDocument && playing)
		SyncMilestonePickupObjects(*activeDocument, !replayGameFrameReady_);
	// 既存発生経路をそのまま通し、CPU粒子に発生したSceneの所属を付ける。
	const SceneReplayParticleOwner particleOwner = playing && activeDocument && GetSceneInstanceId() != kInvalidSceneInstanceId
		? SceneReplayParticleOwner{GetSceneInstanceId(), activeDocument->GetContentGeneration()}
		: SceneReplayParticleOwner{};
	ParticleManager::ReplayParticleScope particleScope(*ParticleManager::GetInstance(), particleOwner);
	if (activeDocument && deathDocumentGeneration_ != activeDocument->GetContentGeneration()) {
		ParticleManager::GetInstance()->ClearWeaponBreakBursts({GetSceneInstanceId(), 0});
		ClearLocomotion();
		runUpgradeSystem_.Clear();
		runtimeEffectSystem_.ResetParticleComponents();
		particleMovementOwners_.clear();
		// 内容差替え後の同じIDへ旧死亡flag/要求を持ち越さない。
		statSystem_.Clear(); healthSystem_.Clear(); deathSystem_.Clear(); ClearDeathWorldContinuation();
		pendingDeathActions_.clear(); pendingDeathGeneration_ = 0;
		deathTextEntities_.clear(); deathTransformEntities_.clear(); heldDeathFlow_ = {};
		deathDocumentGeneration_ = activeDocument->GetContentGeneration();
	}
	if (!activeDocument || (spawnFrame_.documentGeneration != 0 &&
		spawnFrame_.documentGeneration != activeDocument->GetContentGeneration())) {
		enemySpawnerSystem_.Clear();
		spawnFrame_ = {};
		preparationDiagnostic_ = {};
		flowDiagnosticSerial_ = spawnerDiagnosticSerial_ = 0;
		objectSystem_.SetSpawnPresentationFrame({});
	}
	if (activeDocument) {
		postProcessProfileSystem_.Sync(*activeDocument);
		// 2Dの先読みはTransform確定を待たないため、Eventより前に完了させる。
		audioSystem_.Sync(
			*activeDocument,
			playing,
			GetSceneInstanceId(),
			sceneManager_ && sceneManager_->GetActiveSceneInstanceId() == GetSceneInstanceId()
		);
	} else {
		postProcessProfileSystem_.Reset();
		audioSystem_.Clear();
		lastSpatialAudioSample_.reset();
	}
	if (activeDocument && playing) deathSystem_.Observe(*activeDocument, statSystem_);
	const bool defeatedAtFrameStart = deathSystem_.IsDefeated();
	if (deathWorldInstance_ != 0 && (!activeDocument || deathWorldInstance_ != GetSceneInstanceId() ||
		deathWorldGeneration_ != activeDocument->GetContentGeneration())) ClearDeathWorldContinuation();
	if (deathReplayStarted_.serial) {
		const auto* owner = activeDocument ? activeDocument->FindEntity(deathReplayStarted_.owner) : nullptr;
		const auto* response = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "DeathResponse") : nullptr;
		SceneDeathReplayStatus status;
		if (deathReplaySystem_.TryGetStatus(deathReplayStarted_.owner, status) && status.phase != SceneDeathReplayPhase::Failed &&
			(!owner || !SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *owner) ||
			!SceneEntityQuery::FindEnabledComponent(*owner, "DeathReplay") || !response || response->deathResponseScope != "Scene" ||
			!SceneEntityQuery::FindEnabledComponent(*owner, "Health")))
			FailDeathReplay(deathReplayStarted_, "DeathResponse:ReplayOwnerLost");
	}
	// t=0未採取のままWorldを進めると開始姿勢を復元できないため、その前に停止する。
	if (replayBeginPending_ && playing && std::isfinite(deltaTime) && deltaTime > 0)
		FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryMissingStart");
	if (replayHistory_.Status().phase == SceneReplayHistoryPhase::Recording &&
		(!sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId()))
		FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryIdentity");
	// Phaseは最終stepを返す時点でFrozenになる。正のstepを先に全consumerへ渡す。
	const SceneDeathWorldStep deathWorldStep = playing && deathWorldInstance_ != 0
		? deathWorldClock_.Advance(deltaTime) : SceneDeathWorldStep{};
	deathReplaySystem_.AdvancePresentation(deathWorldStep);
	if (replayHistory_.Status().phase == SceneReplayHistoryPhase::Recording) {
		replayRealSeconds_ += deathWorldStep.elapsedRealDelta;
		replayFinalPending_ = replayFinalPending_ || deathWorldStep.freezeAfterStep;
	}
	const bool deathWorldMoving = deathWorldStep.worldDelta > 0.0f;
	// 最終stepは既にFrozenでも正の秒を持つ。query/Drawでは加算しない。
	if (deathWorldMoving) deathWorldElapsedSeconds_ += static_cast<double>(deathWorldStep.worldDelta);
	std::vector<SceneRuntimeObjectBinding> deathWorldBindings;
	std::vector<uint64_t> deathAttackEnded, deathReactionEnded;
	std::unordered_set<uint64_t> deathReactionOwned;

	std::vector<uint64_t> spawnerResetEntityIds, restoredGroundWeaponPartIds;
	const float unstretchedGameplayDelta = playing && deathSystem_.IsDefeated() ? 0.0f : playing
		? hitStopSystem_.Advance(deltaTime)
		: deltaTime;
	if (playing && unstretchedGameplayDelta <= 0.0f)
		stateMachineSystem_.SuspendComboInput(deathSystem_.IsDefeated() || uiGameplayInputBlocked_);
	const bool mainParticleScene = sceneManager_ && sceneManager_->GetActiveSceneInstanceId() == GetSceneInstanceId();
	const bool liveParticles = playing && mainParticleScene && !sceneManager_->IsTransitionHeld() &&
		!(executionContext && executionContext->IsPaused()) && !gamePauseSystem_.IsPaused();
	const SceneRuntimeEffectSystem::DeathParticleSourceResolver resolveDeathParticleSource =
		[this, activeDocument](uint64_t id) -> std::optional<SceneRuntimeEffectSystem::DeathParticleSourceSample> {
			const auto* root = activeDocument ? activeDocument->FindEntity(id) : nullptr;
			const auto* runtime = root ? objectSystem_.FindModelRuntime(id) : nullptr;
			if (!root || !runtime || !runtime->replayIncarnation ||
				!SceneEntityQuery::FindEnabledComponent(*root, "EnemyBehavior") ||
				SceneEntityQuery::FindEnabledComponent(*root, "PlayerBehavior") ||
				!SceneEntityQuery::FindEnabledComponent(*root, "DeathPresentation") ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *root)) return std::nullopt;
			const auto activation = enemySpawnerSystem_.GetActivationSerial(*activeDocument, id);
			const bool hasVisual = std::any_of(activeDocument->GetEntities().begin(), activeDocument->GetEntities().end(),
				[&](const SceneEntity& visual) {
					if (!InWeaponBranch(*activeDocument, visual.id, id) ||
						!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, visual) ||
						SceneEntityQuery::HasComponent(visual, "WaterVolume")) return false;
					const auto* object = objectSystem_.FindObject(visual.id);
					return object && object->HasDrawableModel();
				});
			if (!hasVisual) return std::nullopt;
			// 死亡表示は同じ敵ルートの実移動を継続する。配下クリップの回転・縮尺は追従に混ぜない。
			const auto world = SceneTransformResolver::ResolveSceneWorldMatrix(*activeDocument, *root);
			const Vector3 origin{world.m[3][0], world.m[3][1], world.m[3][2]};
			if (!IsFiniteWeaponPoint(origin)) return std::nullopt;
			// Poolは出現世代を優先する。初回表示でReplay側の番号だけが更新されても同じ敵を追う。
			const uint64_t incarnation = activation && *activation ? 0 : runtime->replayIncarnation;
			return SceneRuntimeEffectSystem::DeathParticleSourceSample{origin, incarnation, activation};
		};
	SceneParticleMovementFrame movementFrame;
	SceneParticleMovementObservation movementObservation;
	std::vector<LocomotionFrame> locomotionFrame;
	std::vector<SceneSkippedAttackWindow> skippedAttackWindows;
	std::vector<SceneAttackTimeInterval> attackIntervals;
	uint64_t advancedBreakExecution = 0;
	float advancedBreakDeadline = 0.0f;
	std::vector<SceneAttackEffectRequest> swordLandingEffects;
	bool swordLaunchAtFrameEnd = false;
	std::unique_ptr<SceneDocument> attackSampleDocument;
	std::optional<ScenePrefabAnimationSystem> attackSampleAnimations;
	std::vector<AttackSampleAttachments> attackSampleBones;
	std::vector<SceneSampledAttackContact> sampledAttackContacts;
	std::unordered_map<uint64_t, Matrix4x4> sampledFractureWeaponWorlds;
	struct MilestoneKill {
		uint64_t enemy, activation;
		float time;
		Vector3 foot;
		bool guaranteedDrop = false;
	};
	std::vector<MilestoneKill> milestoneKills;
	std::unordered_map<uint64_t, Vector3> spearPulls;
	std::vector<std::pair<PhysicsBody*, Vector3>> spearPullRestore;
	std::unordered_map<uint64_t, Vector3> movementStarts;
	SceneParticleMovementObservation* movement = nullptr;
	if (!activeDocument || (!playing && !(executionContext && executionContext->IsPaused()))) {
		particleMovementOwners_.clear();
	}

	// 遷移が成立したフレームは旧Sceneの状態をこれ以上変更しない。
	if (playing && unstretchedGameplayDelta > 0.0f && activeDocument) {
		const std::string targetSceneId =
			transitionSystem_.Update(*activeDocument, !uiGameplayInputBlocked_);
		if (!targetSceneId.empty()) {
			CancelWeaponPickup();
			pendingWeaponBreak_.reset();
			weaponPickupView_.breaking = false;
			ClearWeaponBreakEffects();
			runtimeEffectSystem_.ClearGroundWeaponMarkers();
			runtimeEffectSystem_.BeginComponentGpuStep(activeDocument, GetSceneInstanceId(), 0.0f);
			pendingPresentationRequests_.clear();
			pendingPresentationDocumentGeneration_ = 0;
			SyncMenuPresentation();
			objectSystem_.SyncSprites(activeDocument);
			PrepareGameFlowTextOverrides(false);
			textRenderSystem_.Sync(activeDocument, editing ? nullptr : &statSystem_);
			ClearWeaponSwapAfterimages();
			ClearLiveWeaponFx();
			sceneManager_->ChangeScene(targetSceneId);
			return;
		}
	}
	SceneGameFlowResult gameFlowResult{};
	if (activeDocument && playing && !deathSystem_.IsDefeated()) {
		gameFlowResult = gameFlowSystem_.Update(
			*activeDocument,
			enemySpawnerSystem_,
			deltaTime, false, GetSceneInstanceId()
		);
		ReportPreparationDiagnostic(gameFlowResult.diagnostic, flowDiagnosticSerial_);
		for (const SceneGameFlowEntityRequest& request : gameFlowResult.entityRequests) {
			if (SceneEntity* entity = activeDocument->FindEntity(request.entityId)) {
				entity->active = request.active;
			}
		}
		for (const SceneGameFlowWaveRequest& request : gameFlowResult.waveRequests) {
			enemySpawnerSystem_.BeginFiniteWave(
				request.point,
				request.generation,
				request.count,
				request.holdUntilGameplay, request.openingCount, request.run
			);
		}
		for (const SceneGameFlowMotionRequest& request : gameFlowResult.motionRequests) {
			if (request.type == SceneGameFlowMotionRequestType::Reset) textMotionSystem_.Reset(request.entityId);
			else textMotionSystem_.Play(*activeDocument, request.entityId, request.clipId);
		}
	} else if (!playing) {
		gameFlowSystem_.Clear();
		runUpgradeSystem_.Clear();
	} else { gameFlowResult = heldDeathFlow_; gameFlowResult.gameplayAllowed = false; }
	std::vector<SceneAmbushSite> ambushSites;
	if (activeDocument && gameFlowResult.distributedSpawn && gameFlowSystem_.UsesMilestonePickups() &&
		!enemySpawnerSystem_.HasPublishedSpecialAmbush()) {
		const auto* owner = activeDocument->FindEntity(gameFlowSystem_.DirectorEntityId());
		const auto* director = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "GameFlowDirector") : nullptr;
		if (director) ambushSites = director->gameFlowAmbushSites;
	}
	std::optional<AmbushEntranceSample> ambushSupportBeforeStep;
	if (!liveParticles || gameFlowSystem_.IsAwaitingUpgrade() || deathSystem_.IsDefeated() ||
		!activeDocument || attackShake_.generation != activeDocument->GetContentGeneration()) attackShake_ = {};
	else attackShake_.elapsed += std::isfinite(deltaTime) ? (std::max)(0.0f, deltaTime) : 0.0f;
	const bool breakPhase = playing && activeDocument && !deathSystem_.IsDefeated() &&
		(!gameFlowResult.hasDirector || gameFlowSystem_.HoldsCombatEffects());
	if (!breakPhase || weaponPickupView_.documentGeneration != activeDocument->GetContentGeneration()) {
		if (playing && activeDocument) CommitPendingWeaponBreak(*activeDocument, false, false);
		ClearWeaponBreakEffects();
	}
	// 持替の入りと期限は、HitStop中もclamp済みの戦闘deltaと別に進む。
	const bool tickWeaponEffects = liveParticles &&
		(!gameFlowSystem_.UsesKillMilestones() || gameFlowResult.gameplayAllowed);
	const bool swapSlowAtFrameStart = weaponSwapSlowRemaining_ > 0.0f;
	const bool blockMilestonePickupAtStart = weaponPickupFlight_ || weaponPickupView_.reservedId;
	const auto swapStep = UpdateWeaponSwapSlowClock(tickWeaponEffects, deltaTime);
	float bodyTurnStep = 1.0f;
	if (swapSlowAtFrameStart) {
		if (!tickWeaponEffects || !std::isfinite(unstretchedGameplayDelta) || unstretchedGameplayDelta <= 0.0f) {
			bodyTurnStep = 0.0f;
		} else if (weaponSwapSlowScale_ != 1.0f) {
			// 持替区間は従来の通常1更新と60 Hz換算の目標刻みを、同じ区間平均pで補間する。
			const float targetStep = 60.0f * swapStep.activeFraction * unstretchedGameplayDelta * weaponSwapSlowScale_;
			bodyTurnStep = std::lerp(swapStep.activeFraction, targetStep, swapStep.averageProgress) +
				(1.0f - swapStep.activeFraction);
		}
	}
	// 破壊打専用の短いスローは、従来どおりHitStop後の戦闘刻みを消費する。
	const float slowedPart = tickWeaponEffects ?
		(std::min)(unstretchedGameplayDelta, weaponBreakSlowRemaining_) : 0.0f;
	weaponBreakSlowRemaining_ -= slowedPart;
	const bool swapSlowThisUpdate = weaponSwapSlowRemaining_ > 0.0f;
	const float swapScaleThisUpdate = swapSlowThisUpdate ?
		std::lerp(1.0f, weaponSwapSlowScale_, swapStep.averageProgress) : 1.0f;
	const float gameplayDeltaTime = swapSlowThisUpdate ?
		unstretchedGameplayDelta * swapScaleThisUpdate :
		unstretchedGameplayDelta - slowedPart + slowedPart * weaponBreakSlowScale_;
	// 表示用の通常秒に掛ける倍率も、戦闘と同じ区間平均・失効境界から採る。
	const float swapParticleScale = swapSlowThisUpdate && (!tickWeaponEffects || !(unstretchedGameplayDelta > 0.0f))
		? 0.0f : swapScaleThisUpdate;
	if (mainParticleScene && activeDocument && playing) {
		// 装備や死亡がこの更新の末尾で確定しても、既に計算した時間を一回だけ渡す。
		ParticleManager::GetInstance()->PublishGameplayParticleClock(particleOwner, replayUpdateSerial_,
			swapSlowThisUpdate, swapParticleScale, gameplayDeltaTime, !liveParticles || gameFlowSystem_.IsAwaitingUpgrade());
	}
	runtimeEffectSystem_.BeginComponentGpuStep(activeDocument, mainParticleScene ? GetSceneInstanceId() : 0,
		liveParticles ? (deathWorldMoving ? deathWorldStep.worldDelta : gameplayDeltaTime) : 0.0f);
	if (!gameFlowResult.gameplayAllowed) stateMachineSystem_.SuspendComboInput(true);
	// pulseをheldDeathFlow/finalizeへ持ち越さない。Scene交換時もローカル値と共に破棄する。
	const uint64_t startedDirectorId = std::exchange(gameFlowResult.startedDirectorEntityId, uint64_t{0});
	const uint64_t startedGeneration = std::exchange(gameFlowResult.startedDocumentGeneration, uint64_t{0});
	if (activeDocument && playing) {
		if (startedDirectorId && startedGeneration == activeDocument->GetContentGeneration()) {
			const auto* owner = player_ ? activeDocument->FindEntityByName("Player") : nullptr;
			runUpgradeSystem_.BeginRun(GetSceneInstanceId(), startedGeneration, startedDirectorId, owner ? owner->id : 0);
		}
		runUpgradeSystem_.Sync(*activeDocument, GetSceneInstanceId());
	} else runUpgradeSystem_.Clear();
	const std::string runtimeSceneId = GetSceneAssetId().empty()
		? "runtime"
		: GetSceneAssetId();
	if (editing && player_) {
		const SceneEntity* playerEntity = activeDocument
			? activeDocument->FindEntityByName("Player")
			: nullptr;
		if (playerEntity) {
			player_->SetTransform(MakeRuntimeTransform(playerEntity->transform));
		}
	}

	if (!playing || !deathSystem_.IsDefeated()) particleSystem_.Update(
		runtimeSceneId,
		editing
	);
	effectRenderSystem_.Update(deathSystem_.IsDefeated() ? 0.0f : deltaTime);
	// 最後の正stepも水面へ渡す。Frozenの描画同期は後段のSyncで継続する。
	environmentSystem_.Update(playing && deathSystem_.IsDefeated() ? deathWorldStep.worldDelta : deltaTime);

#if defined(_DEBUG) || defined(DEVELOPMENT)
	if (editing) {
		// Editor操作を先に受け取り、変更されたDocumentを直後の同期へ反映する。
		debugSystem_.DrawEditor(
			activeDocument,
			objectSystem_,
			false
		);

		monitorSystem_.DrawEditor(
			activeDocument,
			GetSceneViewCamera()
		);

		if (activeDocument) {
			environmentSystem_.DrawEditor(*activeDocument);
		}

		particleSystem_.DrawEditor(runtimeSceneId);
	}
#endif
	lightingSystem_.Sync(activeDocument);
	if (activeDocument && playing) {
		SyncWeaponPickup(*activeDocument);
		// 前フレームで寿命切れ/HitしたRuntime Entityをbinding再構築前に破棄する。
		combatSystem_.FlushRemovals(*activeDocument);
		projectileSystem_.FlushRemovals(*activeDocument);
		if (gameFlowResult.gameplayAllowed && !deathSystem_.IsDefeated() && !gamePauseSystem_.IsPaused() &&
			!(sceneManager_ && sceneManager_->IsTransitionHeld()))
			restoredGroundWeaponPartIds = AdvanceGroundWeaponRespawns(*activeDocument, gameplayDeltaTime);
		// 保存値を実行時状態へ展開し、Transform AnimationをObject同期前に反映する。
		statSystem_.Update(*activeDocument);
		// Statのinactive除去後にPoolを復元し、同じFrameの全consumerへ参加制限を渡す。
		if (!deathSystem_.IsDefeated()) {
			SceneSpawnUpdateContext spawnUpdate{
				gameplayDeltaTime, deltaTime, gameFlowResult.gameplayAllowed, gameFlowResult.preparationSpawnPoints, deathSystem_.Blocked()
			};
			if (gameFlowResult.distributedSpawn) {
				spawnUpdate.distributedSettings = gameFlowResult.distributedSpawn;
				spawnUpdate.distributedSuspended = !liveParticles || gameFlowSystem_.IsAwaitingUpgrade() ||
					uiControl_.blockGameplayInput || (gameFlowResult.gameplayAllowed && !(gameplayDeltaTime > 0.0f));
				if (spawnUpdate.distributedSuspended) enemySpawnerSystem_.SetDistributedView(std::nullopt);
				else if (gameFlowResult.gameplayAllowed) {
					enemySpawnerSystem_.DiscardDistributedViewIfSourceChanged(CaptureDistributedSpawnView(*activeDocument));
					spawnUpdate.distributedWorld = CaptureDistributedSpawnWorld(*activeDocument);
				}
			}
			enemySpawnerSystem_.Update(*activeDocument, spawnUpdate);
		}
		spawnerResetEntityIds = enemySpawnerSystem_.ConsumeResetEntityIds();
		const std::unordered_set<uint64_t> resetIds(spawnerResetEntityIds.begin(), spawnerResetEntityIds.end());
		prefabAnimationSystem_.DiscardPresentationsForEntities(resetIds);
		for (uint64_t entityId : spawnerResetEntityIds) {
			ResetLocomotionEntity(entityId);
			if (entityId == guard_.owner) { ReleaseGuard(); guard_ = {}; }
			runUpgradeSystem_.ResetEntity(entityId);
			const auto* resetPlayer = player_ ? activeDocument->FindEntityByName("Player") : nullptr;
			if (resetPlayer && resetPlayer->id == entityId) player_->ClearAttackBodyFacingLock();
			attackRunnerSystem_.ResetEntity(*activeDocument, entityId);
			stateMachineSystem_.ResetEntity(entityId);
			prefabAnimationSystem_.ResetEntity(entityId);
			enemySystem_.ResetEntity(entityId);
			combatSystem_.ResetEntity(entityId);
			runtimeEffectSystem_.ResetParticleEntity(entityId);
			hitReactionSystem_.ResetEntity(entityId);
			eventSystem_.ResetEntity(entityId);
			healthSystem_.ResetEntity(entityId);
			statSystem_.ResetEntity(entityId); deathSystem_.ResetEntity(entityId);
			deathWorldParticipants_.erase(entityId); deathWorldBaseVelocities_.erase(entityId);
			objectSystem_.ResetDeathContinuationEntity(entityId);
			objectSystem_.ResetReplayEntity(entityId);
			deathTextEntities_.erase(entityId); deathTransformEntities_.erase(entityId);
			// Poolの新しい実体へ旧要求を持ち越さない。発生元が残る場合は失敗を保持する。
			std::erase_if(pendingDeathActions_, [&](const auto& a) {
				if (a.owner == entityId) return true;
				if (a.action.targetEntityId != entityId) return false;
				if (!resetIds.contains(a.owner)) {
					deathSystem_.SetStatus(a.owner, 4);
					preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference,
						activeDocument->GetContentGeneration(), a.owner, ++preparationDiagnosticSerial_,
						"DeathResponse:StartFailed " + a.action.type + " " + std::to_string(entityId)};
				}
				return true;
			});
		}
		if (!spawnerResetEntityIds.empty()) statSystem_.Update(*activeDocument);
		deathSystem_.Sync(*activeDocument, statSystem_, GetSceneInstanceId());
		if (deathSystem_.IsBlocked(runUpgradeSystem_.GetModifiers().playerEntityId)) runUpgradeSystem_.Clear();
		// Event等で確定した死亡も、演出が姿勢を取得する前に攻撃所有分を返却する。
		objectSystem_.RefreshTransforms(*activeDocument,enemySystem_.FinishChargeCombat(*activeDocument,statSystem_,{}));
		// 新規発火前に一度だけ進める。死亡固定の発生はLiveSlowの最終stepまで生ワールド時間を使う。
		runtimeEffectSystem_.AdvanceComponentEmitters(*activeDocument, gameplayDeltaTime,
			deathWorldMoving ? deathWorldStep.worldDelta : gameplayDeltaTime);
		ApplyDeathActions(*activeDocument, true);
		spawnFrame_ = enemySpawnerSystem_.BuildPresentationFrame(*activeDocument, gameFlowResult.gameplayAllowed);
		spawnFrame_.blockedEntityIds.insert(deathSystem_.Blocked().begin(), deathSystem_.Blocked().end());
		const float movementDelta = deathWorldMoving ? deathWorldStep.worldDelta :
			(gameFlowResult.gameplayAllowed ? gameplayDeltaTime : 0.0f);
		if (std::isfinite(movementDelta) && movementDelta > 0.0f && GetSceneInstanceId() != kInvalidSceneInstanceId &&
			!(executionContext && executionContext->IsPaused()) && !gamePauseSystem_.IsPaused()) {
			movementFrame.sceneInstanceId = GetSceneInstanceId();
			movementFrame.documentGeneration = activeDocument->GetContentGeneration();
			movementFrame.worldDelta = movementDelta;
			movementObservation.discontinuous.insert(resetIds.begin(), resetIds.end());
			for (const auto& entity : activeDocument->GetEntities()) {
				const bool blocked = deathWorldMoving
					? !deathWorldParticipants_.contains(entity.id) || deathSystem_.TargetBlocked().contains(entity.id)
					: spawnFrame_.blockedEntityIds.contains(entity.id);
				if (!blocked && HasParticleMovementRule(entity) &&
					SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, entity)) {
					movementStarts.emplace(entity.id, ParticleMovementOrigin(*activeDocument, objectSystem_, entity));
				}
				const auto* animator = !blocked && !deathSystem_.IsDefeated() ?
					SceneEntityQuery::FindEnabledComponent(entity, "Animator") : nullptr;
				if (!animator || !animator->animatorLocomotion.enabled ||
					!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, entity)) continue;
				const uint64_t ownerId = animator->animatorLocomotion.motionOwnerEntityId;
				const auto* owner = ownerId ? activeDocument->FindEntity(ownerId) : &entity;
				if (!owner || (owner->id != entity.id && !activeDocument->IsDescendantOf(entity.id, owner->id)) ||
					spawnFrame_.blockedEntityIds.contains(owner->id)) continue;
				locomotionFrame.push_back({entity.id, owner->id,
					ParticleMovementOrigin(*activeDocument, objectSystem_, *owner),
					OwnsUpperLocomotionPose(*activeDocument, owner->id, entity.id)});
			}
			if (!movementStarts.empty() || !locomotionFrame.empty() || !ambushSites.empty()) movement = &movementObservation;
			std::erase_if(locomotionRuntimes_, [&](const auto& row) {
				const auto used = std::any_of(locomotionFrame.begin(), locomotionFrame.end(),
					[&](const auto& entry) { return entry.visualId == row.first && entry.ownerId == row.second.ownerId; });
				if (!used) if (auto* object = objectSystem_.FindObject(row.first)) object->ClearLocomotionPose();
				return !used;
			});
		}
		hitReactionSystem_.DiscardBlocked(deathSystem_.IsDefeated()
			? deathSystem_.TargetBlocked() : deathSystem_.Blocked());
		healthSystem_.Advance(*activeDocument, gameFlowResult.gameplayAllowed ? gameplayDeltaTime : 0.0f, spawnFrame_.blockedEntityIds);
		ReportPreparationDiagnostic(enemySpawnerSystem_.GetPreparationDiagnostic(), spawnerDiagnosticSerial_);
		// 前Frame Eventの順を保ち、active化と時刻0 PoseをObject同期より前にまとめる。
		// 内容差替え後の同IDへ古い要求を適用しない。Persistent detachは同世代を維持する。
		if (pendingPresentationDocumentGeneration_ != 0 &&
			pendingPresentationDocumentGeneration_ == activeDocument->GetContentGeneration() && !deathSystem_.IsDefeated()) {
			for (const ScenePresentationRequest& request : pendingPresentationRequests_) {
				if (request.type == ScenePresentationRequestType::Play) {
					prefabAnimationSystem_.PlayPresentation(*activeDocument, request.entityId, request.clipName, spawnFrame_.blockedEntityIds);
				} else if (request.type == ScenePresentationRequestType::Stop) {
					prefabAnimationSystem_.StopPresentation(request.entityId);
				} else {
					prefabAnimationSystem_.ResetPresentation(*activeDocument, request.entityId, spawnFrame_.blockedEntityIds);
				}
			}
		}
		pendingPresentationRequests_.clear();
		pendingPresentationDocumentGeneration_ = 0;
		// 演出だけ通常deltaTimeで更新し、GameFlow permission/HitStopから独立させる。
		prefabAnimationSystem_.UpdatePresentations(*activeDocument, deltaTime,
			enemySpawnerSystem_.BuildPresentationFrame(*activeDocument, gameFlowResult.gameplayAllowed).blockedEntityIds,
			deathSystem_.Blocked(), deathTransformEntities_);
		if (gameFlowResult.gameplayAllowed) {
			// 終端でStateが実行を片づけた後に補足命中が届く場合も、進めた実行自身の設定を使う。
			if (weaponPickupView_.remainingDurability == 1 && !pendingWeaponBreak_) {
				advancedBreakExecution = attackRunnerSystem_.GetExecutionId(weaponPickupView_.playerId);
				if (advancedBreakExecution)
					advancedBreakDeadline = attackRunnerSystem_.GetWeaponBreakDeadline(*activeDocument,
						weaponPickupView_.playerId, weaponPickupView_.equippedId, advancedBreakExecution);
			}
			hitReactionSystem_.AdvanceRecoveries(statSystem_, gameplayDeltaTime);
			attackIntervals = attackRunnerSystem_.Advance(
				*activeDocument,
				prefabAnimationSystem_,
				gameplayDeltaTime,
				spawnFrame_.blockedEntityIds, &skippedAttackWindows
			);
			for (const auto& sound : attackRunnerSystem_.ConsumeSwingAudioRequests()) {
				if (liveParticles && sound.documentGeneration == activeDocument->GetContentGeneration())
					audioSystem_.PlayAttackSfx(sound.clipPath);
			}
			if (gameplayDeltaTime > 0.0f)
				stateMachineSystem_.CollectLegacySkippedHitWindows(*activeDocument, attackRunnerSystem_,
					prefabAnimationSystem_, spawnFrame_.blockedEntityIds, skippedAttackWindows);
			std::erase_if(skippedAttackWindows, [&](const auto& window) {
				return stateMachineSystem_.HasPendingTransition(window.ownerId) || deathSystem_.IsBlocked(window.ownerId);
			});
			if (!skippedAttackWindows.empty()) {
				std::stable_sort(skippedAttackWindows.begin(), skippedAttackWindows.end(), [](const auto& a, const auto& b) {
					if (a.frameSeconds != b.frameSeconds) return a.frameSeconds < b.frameSeconds;
					if (a.ownerId != b.ownerId) return a.ownerId < b.ownerId;
					if (a.executionId != b.executionId) return a.executionId < b.executionId;
					return a.windowIndex < b.windowIndex;
				});
				// 読み取り用の再生状態。実シーンではアニメーションも演出も従来どおり一回だけ進める。
				attackSampleDocument = activeDocument->CloneForRuntimeDetach();
				attackSampleAnimations.emplace(prefabAnimationSystem_);
				attackSampleBones.reserve(skippedAttackWindows.size());
				for (const auto& window : skippedAttackWindows)
					attackSampleBones.push_back(CaptureAttackSampleAttachments(*activeDocument, objectSystem_, window));
			}
			runtimeEffectSystem_.Spawn(
				*activeDocument,
				physicsSystem_,
				attackRunnerSystem_.ConsumeEffectRequests()
			);
			runtimeEffectSystem_.SpawnAttackTimeParticles(*activeDocument, attackIntervals);
			effectRenderSystem_.SpawnGroundCracks(
				runtimeEffectSystem_.ConsumeGroundCrackRequests()
			);
			runtimeEffectSystem_.Advance(*activeDocument, deltaTime);
			const auto diveWeapon = attackRunnerSystem_.SampleSwordDiveWeapon(*activeDocument, weaponPickupView_.playerId);
			if (diveWeapon) {
				auto animationBlocked = spawnFrame_.blockedEntityIds;
				animationBlocked.insert(diveWeapon);
				prefabAnimationSystem_.Update(*activeDocument, gameplayDeltaTime, animationBlocked);
			} else prefabAnimationSystem_.Update(*activeDocument, gameplayDeltaTime, spawnFrame_.blockedEntityIds);
			if (gameplayDeltaTime > 0.0f &&
				!guard_.held && !stateMachineSystem_.HasPendingTransition(weaponPickupView_.playerId) &&
				attackRunnerSystem_.IsSpearAction(weaponPickupView_.playerId, activeDocument->GetContentGeneration())) {
				// 現行Documentから借用値を作り直す。Spawnによる配列再配置を前のbindingsに持ち越さない。
				std::vector<SceneRuntimeObjectBinding> spearBindings;
				objectSystem_.BuildBindings(*activeDocument, spearBindings);
				attackRunnerSystem_.UpdateSpearWorld(*activeDocument, physicsSystem_, spearBindings,
					spawnFrame_.blockedEntityIds, gameplayDeltaTime, sampledAttackContacts, spearPulls);
				runtimeEffectSystem_.Spawn(*activeDocument, physicsSystem_, attackRunnerSystem_.ConsumeEffectRequests());
				effectRenderSystem_.SpawnGroundCracks(runtimeEffectSystem_.ConsumeGroundCrackRequests());
			}
		}
	} else {
		audioSystem_.Clear();
		statSystem_.Clear();
		deathSystem_.Clear(); ClearDeathWorldContinuation(); pendingDeathActions_.clear(); pendingDeathGeneration_ = 0; deathTextEntities_.clear(); deathTransformEntities_.clear(); heldDeathFlow_ = {};
		healthSystem_.Clear();
		attackRunnerSystem_.Clear(activeDocument);
		runtimeEffectSystem_.Clear(activeDocument);
		prefabAnimationSystem_.Clear(activeDocument);
		pendingPresentationRequests_.clear();
		pendingPresentationDocumentGeneration_ = 0;
		eventSystem_.Clear();
		textMotionSystem_.Clear();
		gameFlowSystem_.Clear();
		postProcessProfileSystem_.Reset(activeDocument);
		stateMachineSystem_.Clear();
		combatSystem_.Clear();
		hitReactionSystem_.Clear();
		hitStopSystem_.Clear();
		enemySystem_.Clear();
		enemySpawnerSystem_.Clear();
		projectileSystem_.Clear();
		spawnFrame_ = {};
		preparationDiagnostic_ = {};
		flowDiagnosticSerial_ = spawnerDiagnosticSerial_ = 0;
		attachmentSystem_.Clear(&objectSystem_);
	}

	SceneSpawnFrame worldFrame;
	if (activeDocument && deathWorldMoving) {
		worldFrame = spawnFrame_;
		worldFrame.blockedEntityIds.clear();
		for (const auto& entity : activeDocument->GetEntities()) {
			if (!deathWorldParticipants_.contains(entity.id) || deathSystem_.TargetBlocked().contains(entity.id) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, entity)) worldFrame.blockedEntityIds.insert(entity.id);
		}
		const auto attackIntervals = attackRunnerSystem_.AdvanceDeathContinuation(*activeDocument, deathWorldStep.worldDelta);
		runtimeEffectSystem_.SpawnAttackTimeParticles(*activeDocument, attackIntervals);
		// 旧死後継続のEffect要求は従来どおり表示せず、このUpdateで破棄する。
		attackRunnerSystem_.ConsumeDeathEffectRequests();
		prefabAnimationSystem_.UpdateDeathContinuation(*activeDocument, deathWorldStep.worldDelta, worldFrame.blockedEntityIds);
	}
	// Objectが実体を所有し、以降のSystemは再構築したbindingsだけを借用する。
	objectSystem_.SetSpawnPresentationFrame(deathWorldMoving ? worldFrame : spawnFrame_);
	objectSystem_.SyncModels(
		activeDocument,
		physicsSystem_,
		deathWorldMoving ? deathWorldStep.worldDelta : gameplayDeltaTime,
		playing,
		editing,
		playing ? &attackRunnerSystem_ : nullptr
	);
	const bool preserveFractures = playing || (executionContext && executionContext->IsPaused());
	PrepareSceneFractures(preserveFractures && !editing ? activeDocument : nullptr);
	if (fractureEffectsActive_ && playing && gameFlowResult.gameplayAllowed)
		objectSystem_.AdvanceModelFractures(gameplayDeltaTime);
	// Playerが回転値を所有し、Sceneは攻撃状態とEntity/子孫への同期だけを担当する。
	auto syncPlayerAttackBodyFacing = [&](bool resolveStartFacing = false) {
		if (!player_) return;
		auto* owner = activeDocument ? activeDocument->FindEntityByName("Player") : nullptr;
		if (!playing || !owner || deathSystem_.IsDefeated() || deathSystem_.IsBlocked(owner->id) ||
			!SceneEntityQuery::FindEnabledComponent(*owner, "PlayerBehavior") ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *owner)) {
			// 死亡/無効化は通常終了と異なり、古い姿勢を復元しない。
			player_->ClearAttackBodyFacingLock();
			return;
		}
		auto* object = objectSystem_.FindObject(owner->id);
		if (!object || object != player_->GetObject()) {
			player_->ClearAttackBodyFacingLock();
			return;
		}
		bool attacking = attackRunnerSystem_.IsRunning(owner->id);
		if (attacking && resolveStartFacing && !spawnFrame_.blockedEntityIds.contains(owner->id)) {
			const auto facing = attackRunnerSystem_.ResolvePlayerStartFacing(*activeDocument, *owner, *object,
				player_->GetMoveInputDirection(), statSystem_, spawnFrame_.blockedEntityIds, deathSystem_.Blocked());
			if (facing) {
				// 次段では先行攻撃の固定姿勢を更新し、既存同期で子孫と判定へ反映する。
				player_->ClearAttackBodyFacingLock();
				object->SetRotate({0.0f, std::atan2(facing->x, facing->z), 0.0f});
			}
		}
		const auto* machine = SceneEntityQuery::FindEnabledComponent(*owner, "StateMachine");
		const auto* stateName = machine ? stateMachineSystem_.GetCurrentState(owner->id) : nullptr;
		if (stateName) {
			for (const auto& state : machine->stateMachineStates) {
				if (state.name == *stateName && state.actionId == "Builtin.MeleeComboAttack") {
					// 既存legacy fallbackも実行中のactionで判定。Attack1等の名前には依存しない。
					attacking = true;
					break;
				}
			}
		}
		if (player_->SetAttackBodyFacingLock(attacking, activeDocument->GetContentGeneration(), owner->id)) {
			// 位置/scale/速度は戻さない。root回転を確定してから既存同期で子孫を更新する。
			owner->transform.rotate = object->UsesQuaternionRotation()
				? object->GetRotateQuaternion() : MakeQuaternionFromEuler(object->GetRotate());
			objectSystem_.RefreshTransforms(*activeDocument, {owner->id});
		}
	};
	// A: Pose/Model同期で書かれたroot回転より固定を優先し、最初のprobeより前に確定。
	syncPlayerAttackBodyFacing();
	// 値形状の寿命は呼出元の同期点まで。Agent用と攻撃直前用を別採取し、古い通路を許可に使わない。
	auto captureAttackProbe = [&]() {
		if (!activeDocument) return SceneMovementProbeSnapshot{};
		std::vector<uint64_t> roots;
		for (const auto& request : enemySystem_.PositioningRequests()) if (request.canMove && request.targetId) {
			roots.push_back(request.entityId); roots.push_back(request.targetId);
		}
		if (roots.empty()) return SceneMovementProbeSnapshot{};
		std::sort(roots.begin(), roots.end()); roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
		// Playerは入力更新で実Objectの姿勢を先に変える。採取用の再反映で古いEntity姿勢へ戻さない。
		SceneEntity* playerEntity = player_ ? activeDocument->FindEntityByName("Player") : nullptr;
		Object3d* playerObject = player_ ? player_->GetObject() : nullptr;
		if (playerEntity && playerObject && objectSystem_.FindObject(playerEntity->id) == playerObject) {
			SynchronizeSceneTransform(playerEntity->transform, playerObject->GetTransform());
		}
		objectSystem_.RefreshTransforms(*activeDocument, roots);
		return physicsSystem_.CaptureMovementProbeSnapshot(*activeDocument, gameplayObjectBindings_, player_, enemySystem_.PositioningFrameToken());
	};
	if (activeDocument) {
		objectSystem_.BuildBindings(
			*activeDocument,
			runtimeObjectBindings_
		);
		gameplayObjectBindings_.clear();
		for (const auto& binding : runtimeObjectBindings_) {
			if (!spawnFrame_.blockedEntityIds.contains(binding.entityId)) gameplayObjectBindings_.push_back(binding);
		}
		if (deathWorldMoving) {
			for (auto binding : runtimeObjectBindings_) {
				if (worldFrame.blockedEntityIds.contains(binding.entityId)) continue;
				if (binding.entity && SceneEntityQuery::HasComponent(*binding.entity, "PlayerBehavior") && player_ && binding.entity == activeDocument->FindEntityByName("Player"))
					binding.body = &player_->GetPhysicsBody();
				deathWorldBindings.push_back(binding);
			}
		}
		physicsSystem_.SyncSceneSettings(
			*activeDocument,
			player_,
			deathWorldMoving ? deathWorldBindings : gameplayObjectBindings_,
			editing, runUpgradeSystem_.GetModifiers()
		);
		physicsSystem_.ResetBodies(
			runtimeObjectBindings_,
			spawnerResetEntityIds
		);
		if (!restoredGroundWeaponPartIds.empty())
			physicsSystem_.ResetBodies(runtimeObjectBindings_, restoredGroundWeaponPartIds);
		if (playing && gameFlowResult.gameplayAllowed && gameplayDeltaTime > 0.0f) {
			// Physicsが使用する実Playerと同じScene対応を渡す。別のPlayerBehaviorを敵だけで選ばない。
			const auto* enemyPlayer = player_ ? activeDocument->FindEntityByName("Player") : nullptr;
			const uint64_t enemyPlayerId = enemyPlayer && SceneEntityQuery::FindEnabledComponent(*enemyPlayer, "PlayerBehavior") ? enemyPlayer->id : 0;
			enemySystem_.Update(
				*activeDocument,
				gameplayObjectBindings_,
				statSystem_,
				prefabAnimationSystem_,
				hitReactionSystem_,
				stateMachineSystem_,
				gameplayDeltaTime,
				enemyPlayerId, movement
			);
			const auto attackProbe = captureAttackProbe();
			enemySystem_.PrepareAttackApproaches(*activeDocument, attackProbe, gameplayDeltaTime);
			// 新方式は値要求から位置取り速度を決める。従来GroundXZは既存の離隔加算を維持する。
			agentSystem_.Update(
				*activeDocument,
				gameplayObjectBindings_,
				gameplayDeltaTime,
				enemySystem_.PositioningRequests(), &attackProbe, movement
			);
			enemySystem_.AcceptPositioningResults(agentSystem_.PositioningResults());
			enemySystem_.ApplyMovementStops(gameplayObjectBindings_, movement);
			projectileSystem_.Update(
				*activeDocument,
				gameplayObjectBindings_,
				gameplayDeltaTime
			);
		}
	} else {
		audioSystem_.Clear();
		runtimeObjectBindings_.clear();
		gameplayObjectBindings_.clear();
		agentSystem_.Clear();
		attachmentSystem_.Clear(&objectSystem_);
		combatSystem_.Clear();
		hitReactionSystem_.Clear();
		hitStopSystem_.Clear();
		enemySystem_.Clear();
		eventSystem_.Clear();
		gameFlowSystem_.Clear();
		postProcessProfileSystem_.Reset();
		stateMachineSystem_.Clear();
		attackRunnerSystem_.Clear();
		prefabAnimationSystem_.Clear();
		pendingPresentationRequests_.clear();
		pendingPresentationDocumentGeneration_ = 0;
		projectileSystem_.Clear();
		statSystem_.Clear();
		deathSystem_.Clear(); ClearDeathWorldContinuation(); pendingDeathActions_.clear(); pendingDeathGeneration_ = 0; deathTextEntities_.clear(); deathTransformEntities_.clear(); heldDeathFlow_ = {};
		healthSystem_.Clear();
		physicsSystem_.Clear();
		cameraSystem_.Reset();
	}

	const auto* playerEntityForDeath = activeDocument ? activeDocument->FindEntityByName("Player") : nullptr;
	const bool playerDead = deathSystem_.IsDefeated() || (playerEntityForDeath && deathSystem_.IsBlocked(playerEntityForDeath->id));
	if (!playing || playerDead || !playerEntityForDeath ||
		(gameFlowResult.hasDirector && !gameFlowSystem_.HoldsCombatEffects()) ||
		playerHitStun_.owner != playerEntityForDeath->id ||
		playerHitStun_.generation != activeDocument->GetContentGeneration()) playerHitStun_ = {};
	const bool playerHitStunned = playerHitStun_.remaining > 0.0f;
	if (playerHitStunned && gameFlowResult.gameplayAllowed && gameplayDeltaTime > 0.0f)
		playerHitStun_.remaining = (std::max)(0.0f, playerHitStun_.remaining - gameplayDeltaTime);
	const auto* guardBehavior = playerEntityForDeath && playing && player_ && player_->GetObject() &&
		objectSystem_.FindObject(playerEntityForDeath->id) == player_->GetObject() &&
		SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *playerEntityForDeath)
		? SceneEntityQuery::FindEnabledComponent(*playerEntityForDeath, "PlayerBehavior") : nullptr;
	const auto* guardSettings = guardBehavior && guardBehavior->playerGuard.enabled && guardBehavior->playerGuard.IsValid()
		? &guardBehavior->playerGuard : nullptr;
	const uint64_t guardOwner = guardSettings ? playerEntityForDeath->id : 0;
	const auto guardGeneration = activeDocument ? activeDocument->GetContentGeneration() : 0;
	if (guardOwner != guard_.owner || guard_.generation != guardGeneration) {
		ReleaseGuard();
		guard_ = {};
		guard_.owner = guardOwner;
		guard_.generation = guardGeneration;
	}
	cameraSystem_.SetGuardInputOwner(guardOwner);
	if (activeDocument && playing) UpdateWeaponPickup(*activeDocument,
		!playerHitStunned && !playerDead && gameFlowResult.gameplayAllowed && !uiGameplayInputBlocked_,
		weaponPickupAfterBreak_ ? deltaTime : unstretchedGameplayDelta);
	// Eの予約が同時ならFは読まず、後段で飛来が取り消されても押下を復活させない。
	const bool sampleMilestonePickup = !playerHitStunned && liveParticles && !blockMilestonePickupAtStart && !weaponPickupFlight_ &&
		!weaponPickupView_.reservedId && !playerDead && gameFlowResult.gameplayAllowed && !uiGameplayInputBlocked_ &&
		gameFlowSystem_.UsesMilestonePickups();
	bool milestonePickupPressed = false;
	if (sampleMilestonePickup && playerEntityForDeath)
		eventSystem_.ReadMilestonePickupInput(*playerEntityForDeath, true, milestonePickupPressed);
	if (guardSettings) {
		const auto& settings = *guardSettings;
		const auto* machine = SceneEntityQuery::FindEnabledComponent(*playerEntityForDeath, "StateMachine");
		const bool inputAllowed = !playerHitStunned && !playerDead && gameFlowResult.gameplayAllowed && !uiGameplayInputBlocked_ &&
			!spawnFrame_.blockedEntityIds.contains(guardOwner);
		auto* input = Input::GetInstance();
		const bool down = input && input->PushMouse(Input::MouseButton::Right);
		if (inputAllowed && gameplayDeltaTime > 0.0f) {
			guard_.cooldown = (std::max)(0.0f, guard_.cooldown - gameplayDeltaTime);
			if (guard_.window) {
				guard_.elapsed += gameplayDeltaTime;
				if (guard_.elapsed >= settings.parryWindowSeconds) {
					guard_.window = false;
					guard_.cooldown = (std::max)(0.0f, settings.parryRearmSeconds - (guard_.elapsed - settings.parryWindowSeconds));
				}
			}
		}
		// 飛来の進行・装備確定はこの入力処理より後なので、到着する更新も押下を持ち越さない。
		if (!down || !inputAllowed || weaponPickupFlight_) {
			ReleaseGuard();
			guard_.requireRelease = down;
		}
		else if (gameplayDeltaTime <= 0 && !guard_.held) guard_.requireRelease = true;
		else if (gameplayDeltaTime > 0 && !guard_.held && !guard_.requireRelease && input->TriggerMouse(Input::MouseButton::Right) && machine) {
			const auto* current = stateMachineSystem_.GetCurrentState(guardOwner);
			const auto& stateName = current ? *current : machine->stateMachineInitialState;
			const auto state = std::find_if(machine->stateMachineStates.begin(), machine->stateMachineStates.end(),
				[&](const auto& s) { return s.name == stateName; });
			const bool attack = state != machine->stateMachineStates.end() &&
				(state->actionId == "Builtin.MeleeComboAttack" || state->actionId == "Builtin.SpinStartAttack" ||
				 state->actionId == "Builtin.SpinLoopAttack");
			if (state != machine->stateMachineStates.end() && (state->actionId == "Builtin.Idle" ||
				state->actionId == "Builtin.Move" || (attack && attackRunnerSystem_.IsInGuardRecovery(guardOwner)))) {
				guard_.held = true;
				guard_.window = guard_.cooldown <= 0 && settings.parryWindowSeconds > 0;
				guard_.rearmSeconds = settings.parryRearmSeconds;
				guard_.elapsed = 0;
				++guard_.pressSerial;
			}
		}
	}
	stateMachineSystem_.SetGuardInput(guardOwner, guard_.held);
	stateMachineSystem_.SetPickupWeapon(playing && activeDocument ? weaponPickupView_.playerId : 0,
		weaponPickupView_.equippedId, weaponPickupView_.breaking, weaponPickupView_.remainingDurability == 1);
	// Camera入力、Player移動、Physics、追従Cameraの順序は相互依存を持つ。
	if (activeDocument) {
		if (deathWorldMoving) cameraSystem_.UpdateDeathBeforeSimulation(
			*activeDocument, camera_, player_, runtimeObjectBindings_, deathWorldStep.worldDelta);
		else if (!deathSystem_.IsDefeated()) cameraSystem_.UpdateBeforeSimulation(
			*activeDocument,
			camera_,
			player_,
			runtimeObjectBindings_,
			deltaTime,
			playing,
			playing,
			!uiGameplayInputBlocked_
		);
	}
    // 見た目ObjectのBodyではなく、Physicsが進める実Player BodyをReactionだけへ渡す。
	std::vector<SceneRuntimeObjectBinding> reactionBindings = gameplayObjectBindings_;
	for (auto& binding : reactionBindings) if (player_ && playerEntityForDeath && binding.entityId == playerEntityForDeath->id &&
		SceneEntityQuery::FindEnabledComponent(*playerEntityForDeath, "PlayerBehavior")) binding.body = &player_->GetPhysicsBody();
	std::vector<SceneControlledMotionResult> chargeResults;
	std::vector<SceneEnemyContactRequest> chargeContacts;
	std::vector<SceneHitReactionDecision> reactionDecisions;
	std::unordered_set<uint64_t> flightStrongReactions;
	const uint64_t particlePlayerEntityId = player_ && playerEntityForDeath &&
		SceneEntityQuery::FindEnabledComponent(*playerEntityForDeath, "PlayerBehavior") ? playerEntityForDeath->id : 0;
	std::unordered_set<uint64_t> playerDamageReceivers;
	std::vector<SceneAppliedKnockback> appliedKnockbacks;
	Vector3 playerAttackInputDirection{};
	std::optional<Vector3> playerWalkVelocity;
	if (player_ && playing && !playerDead) {
		const bool spearAction = activeDocument && attackRunnerSystem_.IsSpearAction(
			weaponPickupView_.playerId, activeDocument->GetContentGeneration());
		const bool swordAirAction = activeDocument && attackRunnerSystem_.IsSwordAirAction(
			weaponPickupView_.playerId, activeDocument->GetContentGeneration());
		const bool inputAllowed = !playerHitStunned && gameFlowResult.gameplayAllowed && !uiGameplayInputBlocked_ && !guard_.held &&
			!spearAction && !swordAirAction;
#if defined(DEVELOPMENT)
		if (inputAllowed && sceneManager_) sceneManager_->NotifyGameplayControlsAvailable(GetSceneInstanceId());
#endif
		player_->Update(camera_, inputAllowed, bodyTurnStep);
		const Vector3& playerVelocity = player_->GetPhysicsBody().velocity;
		if (inputAllowed && !player_->IsInWater() && (playerVelocity.x != 0.0f || playerVelocity.z != 0.0f))
			playerWalkVelocity = playerVelocity;
		if (movement) movement->voluntaryVelocity[&player_->GetPhysicsBody()] = playerVelocity;
		playerAttackInputDirection = { playerVelocity.x, 0.0f, playerVelocity.z };
		if (Math::Length(playerAttackInputDirection) > 0.0001f) {
			playerAttackInputDirection = Math::Normalize(playerAttackInputDirection);
		}
	}
	if (activeDocument && playing && gameFlowResult.gameplayAllowed && gameplayDeltaTime > 0.0f) {
		// State行動は入力取得後、Physics確定前に速度・攻撃判定を更新する。
		const auto previousExecution = attackRunnerSystem_.GetExecutionId(weaponPickupView_.playerId);
		stateMachineSystem_.Update(
			*activeDocument,
			gameplayObjectBindings_,
			player_,
			attackRunnerSystem_,
			prefabAnimationSystem_,
			gameplayDeltaTime,
			spawnFrame_.blockedEntityIds,
			!uiGameplayInputBlocked_, runUpgradeSystem_.GetModifiers(), movement,
			playerHitStunned ? playerHitStun_.owner : 0
		);
		const auto execution = attackRunnerSystem_.GetExecutionId(weaponPickupView_.playerId);
		if (execution && execution != previousExecution) {
			weaponBreakDamage_ = {};
			const auto* weapon = activeDocument->FindEntity(weaponPickupView_.equippedId);
			const auto* item = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "PickupWeapon") : nullptr;
			if (breakPhase && weaponPickupView_.remainingDurability == 1 && item &&
				item->pickupWeaponBreakHit.enabled && item->pickupWeaponBreakHit.IsValid()) {
				// Startに成功した瞬間の耐久と設定。接触後に耐久が1になっても現在の実行は変えない。
				weaponBreakSettings_ = item->pickupWeaponBreakHit;
				weaponBreakDamage_ = {activeDocument->GetContentGeneration(), weaponPickupView_.playerId,
					weapon->id, execution, weaponBreakSettings_.damageMultiplier};
			}
		}
		// B: このframeにEnter/Exitした攻撃を、方向計算とPhysicsの前に反映する。
		syncPlayerAttackBodyFacing(true);
		// 入力速度はこのframeだけ借用。開始/締めや失敗したSpinには許可を持ち越さない。
		const float spinMoveSpeed = [&]() -> float {
			if (!player_ || uiGameplayInputBlocked_ || deathSystem_.IsDefeated()) return 0;
			const auto* owner = activeDocument->FindEntityByName("Player");
			if (!owner || deathSystem_.IsBlocked(owner->id) || spawnFrame_.blockedEntityIds.contains(owner->id) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *owner) ||
				!SceneEntityQuery::FindEnabledComponent(*owner, "PlayerBehavior") ||
				objectSystem_.FindObject(owner->id) != player_->GetObject() || !player_->GetObject()) return 0;
			const auto* machine = SceneEntityQuery::FindEnabledComponent(*owner, "StateMachine");
			const auto* name = machine ? stateMachineSystem_.GetCurrentState(owner->id) : nullptr;
			if (!name) return 0;
			const SceneStateDefinition* state = nullptr;
			for (const auto& candidate : machine->stateMachineStates) if (candidate.name == *name) {
				if (state) return 0;
				state = &candidate;
			}
			if (!state || state->actionId != "Builtin.SpinLoopAttack") return 0;
			bool ambiguous = false;
			auto parameter = [&](const char* key) -> const SceneStateParameter* {
				const SceneStateParameter* found = nullptr;
				for (const auto& p : state->parameters) if (p.name == key) {
					if (found) { ambiguous = true; return nullptr; }
					found = &p;
				}
				return found;
			};
			const auto* multiplier = parameter("MoveSpeedMultiplier");
			const auto* target = parameter("AnimationTarget");
			const auto* attack = parameter("AttackName");
			if (ambiguous || !multiplier || multiplier->type != "Float" || !target ||
				!std::isfinite(multiplier->floatValue) || multiplier->floatValue <= 0 || multiplier->floatValue > 1) return 0;
			const bool usesEquippedWeapon = weaponPickupView_.playerId == owner->id;
			const auto* set = activeDocument->FindEntity(usesEquippedWeapon ? weaponPickupView_.equippedId : target->entityId);
			if (!usesEquippedWeapon && !set && !target->entityName.empty()) {
				for (const auto& entity : activeDocument->GetEntities()) if (entity.name == target->entityName) {
					if (set) return 0;
					set = &entity;
				}
			}
			if (!set || !attackRunnerSystem_.IsRunning(owner->id, set->id, attack ? attack->stringValue : "SpinLoop",
				activeDocument->GetContentGeneration())) return 0;
			const float speed = player_->GetWalkSpeed() * multiplier->floatValue;
			return std::isfinite(speed) && speed > 0 && std::isfinite(playerAttackInputDirection.x) &&
				std::isfinite(playerAttackInputDirection.z) ? speed : 0;
		}();
		if (spinMoveSpeed > 0) {
			// Enter直後に通常歩行速度が残らないよう、攻撃Motionの評価前にXZだけ初期化する。
			player_->GetPhysicsBody().velocity.x = 0;
			player_->GetPhysicsBody().velocity.z = 0;
			if (movement) movement->voluntaryVelocity.erase(&player_->GetPhysicsBody());
		}
		attackRunnerSystem_.ApplyMotion(
			*activeDocument,
			gameplayObjectBindings_,
			player_,
			playerAttackInputDirection,
			gameplayDeltaTime, movement
		);
		if (player_ && attackRunnerSystem_.IsSpearAction(weaponPickupView_.playerId, activeDocument->GetContentGeneration())) {
			auto& body = player_->GetPhysicsBody();
			body.velocity.x = body.velocity.z = 0.0f;
			if (movement) movement->voluntaryVelocity.erase(&body);
		}
		if (spinMoveSpeed > 0) {
			auto& velocity = player_->GetPhysicsBody().velocity;
			const double x = double(velocity.x) + double(playerAttackInputDirection.x) * spinMoveSpeed;
			const double z = double(velocity.z) + double(playerAttackInputDirection.z) * spinMoveSpeed;
			if (std::isfinite(x) && std::isfinite(z) && std::abs(x) <= (std::numeric_limits<float>::max)() &&
				std::abs(z) <= (std::numeric_limits<float>::max)()) {
				velocity.x = static_cast<float>(x);
				velocity.z = static_cast<float>(z);
				if (movement) {
					auto& voluntary = movement->voluntaryVelocity[&player_->GetPhysicsBody()];
					voluntary.x += playerAttackInputDirection.x * spinMoveSpeed;
					voluntary.z += playerAttackInputDirection.z * spinMoveSpeed;
				}
			}
		}
		// Combat後に予約した被弾速度を、AI/Agent/Stateと入力加算の後に上書きする。
		hitReactionSystem_.ApplyMotionOverrides(
			*activeDocument,
			reactionBindings,
			gameplayDeltaTime,
			appliedKnockbacks, movement
		);
	}
	if (activeDocument && playing && gameFlowResult.gameplayAllowed && gameplayDeltaTime > 0.0f) {
		const auto attackProbe = captureAttackProbe();
		enemySystem_.PrepareChargeFrame(*activeDocument, gameplayObjectBindings_, statSystem_, prefabAnimationSystem_,
			hitReactionSystem_, stateMachineSystem_, gameplayDeltaTime, false, &attackProbe);
		// 突進準備による停止処理の後に、パリィの押し戻しをPhysicsへ渡す。
		hitReactionSystem_.ApplyMotionOverrides(*activeDocument, reactionBindings, gameplayDeltaTime, appliedKnockbacks, movement, true);
		// 吸引はこのPhysics更新だけのXZ入力。突進と被弾が使う実体速度を上書きしない。
		if (!spearPulls.empty()) {
			const auto& chargeMotions = enemySystem_.ChargeMotions();
			for (const auto& binding : gameplayObjectBindings_) {
				const auto request = spearPulls.find(binding.entityId);
				if (request == spearPulls.end() || !binding.body || binding.body->type != PhysicsBodyType::Dynamic ||
					!std::isfinite(request->second.x) || !std::isfinite(request->second.z) ||
					deathSystem_.IsBlocked(binding.entityId) || hitReactionSystem_.IsKnockbackActive(binding.entityId) ||
					stateMachineSystem_.HasPendingTransition(binding.entityId) ||
					std::any_of(chargeMotions.begin(), chargeMotions.end(), [&](const auto& motion) {
						return motion.ownerId == binding.entityId;
					})) continue;
				auto* body = binding.body;
				spearPullRestore.emplace_back(body, body->velocity);
				body->velocity.x = request->second.x;
				body->velocity.z = request->second.z;
				if (movement) movement->voluntaryVelocity.erase(body);
			}
		}
	}
	if (activeDocument && deathWorldMoving) {
		for (const auto& binding : deathWorldBindings) {
			const auto base = deathWorldBaseVelocities_.find(binding.entityId);
			if (binding.body && base != deathWorldBaseVelocities_.end()) {
				binding.body->velocity.x = base->second.x; binding.body->velocity.z = base->second.z;
			}
			if (hitReactionSystem_.IsKnockbackActive(binding.entityId)) deathReactionOwned.insert(binding.entityId);
		}
		deathAttackEnded = attackRunnerSystem_.ApplyDeathContinuationMotion(*activeDocument, deathWorldBindings, deathWorldStep.worldDelta);
		deathReactionEnded = hitReactionSystem_.ApplyDeathContinuationMotion(*activeDocument, deathWorldBindings,
			deathWorldStep.worldDelta, appliedKnockbacks);
		projectileSystem_.UpdateDeathContinuation(*activeDocument, deathWorldBindings, deathWorldStep.worldDelta);
		// 全Projectileを除外し、未初期化弾もPhysics経由で飛び始めさせない。
		std::vector<SceneRuntimeObjectBinding> physical;
		for (const auto& binding : deathWorldBindings) {
			if (binding.entity && SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *binding.entity) &&
				!SceneEntityQuery::FindEnabledComponent(*binding.entity, "Projectile")) physical.push_back(binding);
		}
		const bool movePlayer = player_ && std::any_of(physical.begin(), physical.end(), [&](const auto& b) { return b.entity == playerEntityForDeath; });
		enemySystem_.PrepareChargeFrame(*activeDocument, physical, statSystem_, prefabAnimationSystem_,
			hitReactionSystem_, stateMachineSystem_, deathWorldStep.worldDelta, true);
		std::vector<uint64_t> chargeRoots;
		for(const auto& motion:enemySystem_.ChargeMotions())chargeRoots.push_back(motion.ownerId);
		objectSystem_.RefreshTransforms(*activeDocument,chargeRoots);
		physicsSystem_.Step(movePlayer ? player_ : nullptr, physical, deathWorldStep.worldDelta, true,
			activeDocument, enemySystem_.ChargeMotions(), &chargeResults, movement);
		enemySystem_.AcceptChargePhysics(*activeDocument, chargeResults);
	}
	if (activeDocument && (!playing || gameplayDeltaTime > 0.0f)) {
		if(activeDocument && gameFlowResult.gameplayAllowed) {
			std::vector<uint64_t> chargeRoots;
			for(const auto& motion:enemySystem_.ChargeMotions())chargeRoots.push_back(motion.ownerId);
			objectSystem_.RefreshTransforms(*activeDocument,chargeRoots);
		}
		const auto controlled = gameFlowResult.gameplayAllowed ? enemySystem_.ChargeMotions() : std::vector<SceneControlledMotion>{};
		auto* swordBody = playing && gameFlowResult.gameplayAllowed && !playerDead && !guard_.held &&
			!stateMachineSystem_.HasPendingTransition(weaponPickupView_.playerId) && player_ ? &player_->GetPhysicsBody() : nullptr;
		const auto swordLaunch = swordBody ? attackRunnerSystem_.SwordLaunchFraction(weaponPickupView_.playerId,
			activeDocument->GetContentGeneration(), gameplayDeltaTime) : std::nullopt;
		swordLaunchAtFrameEnd = swordLaunch && *swordLaunch >= 1.0f;
		if (swordBody) attackRunnerSystem_.PrepareSwordDive(*activeDocument, physicsSystem_, *swordBody,
			weaponPickupView_.playerId, gameplayDeltaTime);
		// 物理へ渡すのは通常入力のまま残った速度だけ。攻撃と吹き飛びは従来の積分を使う。
		const bool walkingPlayer = playerWalkVelocity && particlePlayerEntityId && !swordLaunch &&
			!attackRunnerSystem_.IsRunning(particlePlayerEntityId) &&
			!stateMachineSystem_.HasPendingTransition(particlePlayerEntityId) &&
			!hitReactionSystem_.IsKnockbackActive(particlePlayerEntityId) &&
			player_->GetPhysicsBody().velocity.x == playerWalkVelocity->x &&
			player_->GetPhysicsBody().velocity.z == playerWalkVelocity->z;
		if (walkingPlayer && !ambushSites.empty()) ambushSupportBeforeStep = SampleAmbushEntrance();
		const auto stepPhysics = [&](float seconds, const std::vector<SceneControlledMotion>& motion,
			std::vector<SceneControlledMotionResult>& results) {
			physicsSystem_.Step(playerDead ? nullptr : player_, gameplayObjectBindings_, seconds,
				playing, activeDocument, motion, &results, attackSampleDocument ? &movementObservation : movement, walkingPlayer);
		};
		if (((attackSampleDocument && attackSampleAnimations) || swordLaunch) && !deathWorldMoving &&
			playing && gameFlowResult.gameplayAllowed && std::isfinite(gameplayDeltaTime) && gameplayDeltaTime > 0.0f) {
			const float physicsDuration = PhysicsWorld::EffectiveStepDelta(gameplayDeltaTime);
			std::unordered_set<uint64_t> blocked = spawnFrame_.blockedEntityIds;
			blocked.insert(spawnerResetEntityIds.begin(), spawnerResetEntityIds.end());
			float previous = 0.0f;
			// AIには全Frameのfractionで一回だけ返す。分割点までに停止した要求は以後消費しない。
			chargeResults.clear();
			const auto stepSegment = [&](float begin, float end) {
				if (end <= begin) return;
				auto motion = ScenePhysicsSystem::SliceControlledMotions(controlled, begin, end);
				std::erase_if(motion, [&](const auto& request) {
					return std::any_of(chargeResults.begin(), chargeResults.end(), [&](const auto& result) {
						return result.ownerId == request.ownerId && result.serial == request.serial && result.stopped;
					});
				});
				std::vector<SceneControlledMotionResult> segmentResults;
				std::vector<std::pair<PhysicsBody*, Vector3>> exitVelocities;
				for (const auto& request : controlled) if (request.activeEnd <= begin) {
					for (const auto& binding : gameplayObjectBindings_) if (binding.entityId == request.ownerId && binding.body) {
						auto& velocity = binding.body->velocity;
						exitVelocities.emplace_back(binding.body, velocity);
						velocity.x = velocity.z = 0.0f;
						break;
					}
				}
				stepPhysics((end - begin) * physicsDuration, motion, segmentResults);
				for (const auto& [body, exitVelocity] : exitVelocities) {
					body->velocity.x = exitVelocity.x;
					body->velocity.z = exitVelocity.z;
				}
				if (end < 1.0f) {
					std::vector<uint64_t> moved;
					for (const auto& binding : gameplayObjectBindings_) {
						if (!binding.entity || !binding.object) continue;
						if (player_ && binding.object == player_->GetObject())
							SynchronizeSceneTransform(binding.entity->transform, binding.object->GetTransform());
						else if (!binding.body) continue;
						moved.push_back(binding.entityId);
					}
					objectSystem_.RefreshTransforms(*activeDocument, moved);
				}
				for (auto& result : segmentResults) {
					result.fraction = begin + (end - begin) * result.fraction;
					for (auto& contact : result.contacts) contact.fraction = begin + (end - begin) * contact.fraction;
					const auto previousResult = std::find_if(chargeResults.begin(), chargeResults.end(), [&](const auto& entry) {
						return entry.ownerId == result.ownerId && entry.serial == result.serial;
					});
					if (previousResult == chargeResults.end()) chargeResults.push_back(std::move(result));
					else {
						result.distance += previousResult->distance;
						result.contacts.insert(result.contacts.begin(), previousResult->contacts.begin(), previousResult->contacts.end());
						*previousResult = std::move(result);
					}
				}
			};
			bool swordLaunched = false;
			const auto launchVelocity = swordLaunch ? swordBody->velocity : Vector3{};
			if (swordLaunch) swordBody->velocity.x = swordBody->velocity.z = 0.0f;
			const auto advanceTo = [&](float fraction) {
				if (swordLaunch && !swordLaunched && *swordLaunch <= fraction) {
					stepSegment(previous, *swordLaunch);
					previous = *swordLaunch;
					const bool applied = attackRunnerSystem_.LaunchSwordBackflip(*activeDocument, physicsSystem_,
						*swordBody, weaponPickupView_.playerId);
					if (applied && *swordLaunch < 1.0f) {
						swordBody->velocity.x = launchVelocity.x / (1.0f - *swordLaunch);
						swordBody->velocity.z = launchVelocity.z / (1.0f - *swordLaunch);
					}
					swordLaunched = true;
				}
				stepSegment(previous, fraction);
				previous = fraction;
			};
			for (size_t i = 0; attackSampleDocument && attackSampleAnimations && i < skippedAttackWindows.size();) {
				const float seconds = skippedAttackWindows[i].frameSeconds;
				const float fraction = std::clamp(seconds / gameplayDeltaTime, 0.0f, 1.0f);
				advanceTo(fraction);
				auto pose = attackSampleDocument->CloneForRuntimeDetach();
				auto animations = *attackSampleAnimations;
				animations.Update(*pose, seconds, spawnFrame_.blockedEntityIds);
				for (const auto& binding : gameplayObjectBindings_) {
					const bool playerBody = player_ && binding.object == player_->GetObject();
					if (!binding.object || (!binding.body && !playerBody)) continue;
					if (auto* entity = pose->FindEntity(binding.entityId))
						SynchronizeSceneTransform(entity->transform, binding.object->GetTransform());
				}
				do {
					// 通常の永続Window serialから分離した、この更新限りのID。
					const uint64_t serial = (uint64_t{1} << 63) | (i + 1);
					const auto& skipped = skippedAttackWindows[i];
					if (skipped.ownerId == weaponPickupView_.playerId) {
						const auto* weapon = pose->FindEntity(weaponPickupView_.equippedId);
						const auto* mesh = weapon ? SceneEntityQuery::FindEnabledComponent(*weapon, "MeshRenderer") : nullptr;
						Matrix4x4 world{};
						if (mesh && preparedFracturePaths_.contains(mesh->fractureAssetPath) &&
							ResolveAttackSampleWorld(*pose, *weapon, attackSampleBones[i], 0, world))
							sampledFractureWeaponWorlds.emplace(serial, world);
					}
					SampleSkippedAttack(*pose, skippedAttackWindows[i], attackSampleBones[i], blocked, movementObservation,
						runUpgradeSystem_.GetModifiers(), fraction, serial, sampledAttackContacts);
					++i;
				} while (i < skippedAttackWindows.size() && skippedAttackWindows[i].frameSeconds == seconds);
			}
			advanceTo(1.0f);
			// Safe pose復元が後の分割で分かった場合も、同じ更新の補足には残さない。
			std::erase_if(sampledAttackContacts, [&](const auto& contact) {
				const auto* hit = activeDocument->FindEntity(contact.hitBoxId);
				const auto* hurt = activeDocument->FindEntity(contact.hurtBoxId);
				return !hit || !hurt ||
					!HasAttackSampleHierarchy(*activeDocument, *hit, true, blocked, movementObservation) ||
					!HasAttackSampleHierarchy(*activeDocument, *hurt, false, blocked, movementObservation);
			});
		} else {
			stepPhysics(gameplayDeltaTime, controlled, chargeResults);
		}
		if (playing && gameFlowResult.gameplayAllowed) {
			enemySystem_.AcceptChargePhysics(*activeDocument, chargeResults);
			for (const auto& result : chargeResults) for (const auto& contact : result.contacts)
				chargeContacts.push_back({activeDocument->GetContentGeneration(), contact.ownerId, contact.serial,
					contact.hitBoxId, contact.hurtBoxId, contact.fraction, contact.position, contact.normal});
		}
	}
	for (const auto& [body, previous] : spearPullRestore) {
		body->velocity.x = previous.x;
		body->velocity.z = previous.z;
	}
	if (player_ && playing && ((!playerDead && gameplayDeltaTime > 0.0f) ||
		(deathWorldMoving && std::any_of(deathWorldBindings.begin(), deathWorldBindings.end(), [&](const auto& b) { return b.entity == playerEntityForDeath; })))) {
		player_->PostPhysicsUpdate();
		SceneEntity* playerEntity = activeDocument
			? activeDocument->FindEntityByName("Player")
			: nullptr;
		if (playerEntity && player_->GetObject()) {
			SynchronizeSceneTransform(
				playerEntity->transform,
				player_->GetObject()->GetTransform()
			);
		}
	}
	if (activeDocument && playing) {
		if (player_ && !playerDead && gameFlowResult.gameplayAllowed && gameplayDeltaTime > 0.0f) {
			const auto owner = weaponPickupView_.playerId;
			const bool continuous = !movementObservation.discontinuous.contains(owner);
			// 初段が通った最後のPhysics区間を採用。移動範囲からの座標復元は連続到達として扱わない。
			attackRunnerSystem_.ObserveSwordBackflipAnchor(*activeDocument, physicsSystem_, player_->GetPhysicsBody(),
				owner, weaponPickupView_.equippedId, continuous);
			if (!swordLaunchAtFrameEnd && !guard_.held && !stateMachineSystem_.HasPendingTransition(owner) &&
				attackRunnerSystem_.FinishSwordAirPhysics(*activeDocument, physicsSystem_, player_->GetPhysicsBody(), owner, continuous)) {
				const auto weapon = attackRunnerSystem_.SampleSwordDiveWeapon(*activeDocument, owner);
				objectSystem_.RefreshSwordLandingPose(*activeDocument, owner, weapon, attackRunnerSystem_);
				swordLandingEffects = attackRunnerSystem_.ConsumeEffectRequests();
			}
		}
		// 受理されたPhysics後の骨姿勢を、同じ更新のAttachmentが読む。
		if (!locomotionFrame.empty()) ApplyLocomotionFrame(*activeDocument, locomotionFrame,
			movementObservation, gameplayDeltaTime, false);
		// 初期準備でも時刻0の骨へ追従する。参加制限はCombat側に残す。
		attachmentSystem_.Update(
			*activeDocument,
			objectSystem_,
			runtimeObjectBindings_
		);
	}
	if (movementFrame.worldDelta > 0.0f) {
		std::unordered_set<uint64_t> observed;
		for (const auto& entity : activeDocument->GetEntities()) {
			const auto start = movementStarts.find(entity.id);
			if (start == movementStarts.end() || !HasParticleMovementRule(entity) ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, entity)) continue;
			SceneParticleMovementSample sample;
			sample.entityId = entity.id;
			sample.continuous = particleMovementOwners_.contains(entity.id);
			const SceneEntity* parent = &entity;
			for (size_t depth = 0; sample.continuous && parent && depth < activeDocument->GetEntities().size(); ++depth) {
				if (movementObservation.discontinuous.contains(parent->id)) sample.continuous = false;
				if (!parent->parentId) break;
				parent = activeDocument->FindEntity(parent->parentId);
			}
			const auto delta = Math::Subtract(ParticleMovementOrigin(*activeDocument, objectSystem_, entity), start->second);
			if (std::isfinite(delta.x) && std::isfinite(delta.z)) observed.insert(entity.id);
			else sample.continuous = false;
			if (sample.continuous) {
				sample.worldDeltaXZ = delta;
				const auto intent = movementObservation.voluntaryLocalDelta.find(entity.id);
				if (intent != movementObservation.voluntaryLocalDelta.end() &&
					!SceneEntityQuery::FindEnabledComponent(entity, "BoneAttachment")) {
					Vector3 voluntary = intent->second;
					if (const auto* parent = activeDocument->FindEntity(entity.parentId)) {
						const auto parentWorld = ParticleMovementWorld(*activeDocument, objectSystem_, *parent);
						voluntary = {voluntary.x * parentWorld.m[0][0] + voluntary.y * parentWorld.m[1][0] + voluntary.z * parentWorld.m[2][0], 0.0f,
							voluntary.x * parentWorld.m[0][2] + voluntary.y * parentWorld.m[1][2] + voluntary.z * parentWorld.m[2][2]};
					}
					sample.voluntaryDeltaXZ = ProjectVoluntaryMovement(voluntary, delta);
				}
			}
			movementFrame.samples.push_back(sample);
		}
		particleMovementOwners_.swap(observed);
	}
	if (deathWorldMoving) {
		std::unordered_set<uint64_t> ended(deathReactionEnded.begin(), deathReactionEnded.end());
		for (uint64_t id : deathAttackEnded) {
			deathWorldBaseVelocities_[id].x = deathWorldBaseVelocities_[id].z = 0.0f;
			if (!deathReactionOwned.contains(id)) ended.insert(id);
		}
		for (uint64_t id : ended) {
			deathWorldBaseVelocities_[id].x = deathWorldBaseVelocities_[id].z = 0.0f;
			for (const auto& binding : deathWorldBindings) if (binding.entityId == id && binding.body)
				binding.body->velocity.x = binding.body->velocity.z = 0.0f;
		}
	}
	const auto raymarchRenderWorld = [this](uint64_t sourceId) -> std::optional<Matrix4x4> {
		const auto* object = objectSystem_.FindObject(sourceId);
		Matrix4x4 world{};
		if (object && object->TryGetRenderWorldMatrix(world)) return world;
		return std::nullopt;
	};
	if (activeDocument && playing) {
		if (gameFlowResult.gameplayAllowed && gameplayDeltaTime > 0.0f &&
			equippedGroundWeapon_ && attackRunnerSystem_.IsRunning(weaponPickupView_.playerId)) {
			// 地上から付け替えた枝の通常Windowは、踏み込み後の親位置でCombatに渡す。
			objectSystem_.RefreshTransforms(*activeDocument, {weaponPickupView_.equippedId});
		}
		// 攻撃の発火時計と、この更新で確定した武器の表示姿勢をそろえる。破壊や派生はこの後。
		runtimeEffectSystem_.FlushAttackRaymarchVolumes(*activeDocument, raymarchRenderWorld);
		// Combatと通常Eventが同じHealthを更新するため、両方の処理より前のRevisionを採る。
		runtimeEffectSystem_.CaptureParticleDamageBaseline(*activeDocument, healthSystem_);
	}
	for (const auto& shake : attackRunnerSystem_.ConsumeAttackShakes()) {
		if (liveParticles && activeDocument && gameFlowResult.gameplayAllowed && shake.generation == activeDocument->GetContentGeneration() &&
			shake.owner == weaponPickupView_.playerId && shake.weapon == weaponPickupView_.equippedId &&
			shake.execution == attackRunnerSystem_.GetExecutionId(shake.owner)) {
			attackShake_ = {shake.generation, 0.0f, shake.duration, shake.strength};
		}
	}
	if (activeDocument && playing && gameFlowResult.gameplayAllowed && gameplayDeltaTime > 0.0f) {
		SceneGuardContactFrame defense{guardOwner, guardSettings ? guardSettings->damageReduction : 0.0f, guard_.window};
		struct ParryPush { uint64_t owner; Vector3 velocity; float duration; };
		std::vector<ParryPush> parryPushes;
#if defined(DEVELOPMENT)
		TraceWeaponHitWindow(*activeDocument);
#endif
		combatSystem_.Update(
			*activeDocument,
			gameplayObjectBindings_,
			statSystem_,
			healthSystem_,
			deathSystem_,
			gameplayDeltaTime,
			spawnFrame_.blockedEntityIds, chargeContacts, enemySystem_.ChargeHitBoxes(),
			[&](const SceneCombatHitEvent& hit) {
				const auto reaction = enemySystem_.EvaluateAcceptedHit(*activeDocument, hit);
				reactionDecisions.push_back(reaction);
				if (weaponPickupFlight_ && weaponPickupFlight_->attack &&
					(reaction.policy == SceneHitReactionPolicy::Interrupt ||
						(reaction.policy != SceneHitReactionPolicy::Suppress && (hit.knockback > 0.0f || hit.verticalKnockback > 0.0f)))) {
					for (uint64_t receiver : {hit.targetEntityId, hit.healthReceiverEntityId}) {
						if (const auto* root = FindMilestoneEnemyRoot(*activeDocument, receiver))
							flightStrongReactions.insert(root->id);
					}
				}
			}, runUpgradeSystem_.GetModifiers(), guard_.held ? &defense : nullptr, sampledAttackContacts,
			weaponBreakDamage_.execution ? &weaponBreakDamage_ : nullptr,
			[&](uint64_t healthOwner) -> std::optional<uint64_t> {
				if (!gameFlowSystem_.UsesKillMilestones()) return std::nullopt;
				const auto* enemy = FindMilestoneEnemyRoot(*activeDocument, healthOwner);
				return enemy ? enemySpawnerSystem_.GetActivationSerial(*activeDocument, enemy->id) : std::nullopt;
			}
		);
		if (defense.succeeded && !deathSystem_.IsDefeated() && !deathSystem_.IsBlocked(guardOwner)) {
			guard_.window = false;
			guard_.cooldown = 0;
			hitStopSystem_.Request(guardSettings->parryHitStopSeconds);
			runtimeEffectSystem_.UpdateGuardParticles(*activeDocument, *playerEntityForDeath, -1, true);
			const auto origin = SceneTransformResolver::ResolveScene3DTransform(*activeDocument, *playerEntityForDeath).translate;
			const auto& facing = player_->GetObject()->GetWorldMatrix();
			std::unordered_set<uint64_t> pushed;
			for (const auto& binding : reactionBindings) {
				const auto* enemy = binding.entity;
				if (!enemy || !binding.body || binding.body->type != PhysicsBodyType::Dynamic ||
					!SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *enemy) || deathSystem_.IsBlocked(enemy->id) ||
					spawnFrame_.blockedEntityIds.contains(enemy->id) || !pushed.insert(enemy->id).second) continue;
				const auto* behavior = SceneEntityQuery::FindEnabledComponent(*enemy, "EnemyBehavior");
				if (!behavior || statSystem_.IsAtMin(enemy->id, behavior->enemyHealthStatId) ||
					!SceneCombatSystem::IsGuardOpponent(*activeDocument, *playerEntityForDeath, *enemy)) continue;
				auto delta = Math::Subtract(SceneTransformResolver::ResolveScene3DTransform(*activeDocument, *enemy).translate, origin);
				if (!(Math::Length(delta) <= guardSettings->parryRadius)) continue;
				delta.y = 0;
				if (Math::Length(delta) <= 0.0001f) delta = {facing.m[2][0], 0, facing.m[2][2]};
				const auto* response = SceneEntityQuery::FindEnabledComponent(*enemy, "HitReaction");
				const float duration = response && response->hitReactionStateDuration > 0 ? response->hitReactionStateDuration : 0.20f;
				enemySystem_.InterruptForParry(*activeDocument, enemy->id, duration);
				auto velocity = Math::Multiply(Math::Normalize(delta), guardSettings->parryHorizontalSpeed);
				velocity.y = guardSettings->parryUpwardSpeed;
				parryPushes.push_back({enemy->id, velocity, duration});
			}
		}
		objectSystem_.RefreshTransforms(*activeDocument,enemySystem_.FinishChargeCombat(*activeDocument,statSystem_,reactionBindings));
		std::vector<SceneCombatHitEvent> hitEvents = combatSystem_.ConsumeHitEvents();
		AcceptFractureContacts(*activeDocument, combatSystem_.ConsumeFractureContacts());
		for (const auto& hit : hitEvents) {
			const auto sound = attackRunnerSystem_.ConsumeHitAudioRequest(hit);
			if (liveParticles && sound && sound->documentGeneration == activeDocument->GetContentGeneration())
				audioSystem_.PlayAttackSfx(sound->clipPath);
		}
		ObserveWeaponPickupHits(*activeDocument, hitEvents, breakPhase, sampledFractureWeaponWorlds,
			attackIntervals, advancedBreakExecution, advancedBreakDeadline);
		const auto* milestonePlayer = activeDocument->FindEntity(gameFlowSystem_.MilestonePlayerId());
		for (const SceneCombatHitEvent& hitEvent : hitEvents) {
			if (milestonePlayer && hitEvent.attackerEntityId == milestonePlayer->id && hitEvent.lethalHealthTransition &&
				hitEvent.targetActivationSerial && hitEvent.contentGeneration == activeDocument->GetContentGeneration()) {
				const auto* enemy = FindMilestoneEnemyRoot(*activeDocument, hitEvent.healthReceiverEntityId);
				const auto* behavior = enemy ? SceneEntityQuery::FindEnabledComponent(*enemy, "EnemyBehavior") : nullptr;
				if (behavior && SceneCombatSystem::IsGuardOpponent(*activeDocument, *milestonePlayer, *enemy)) {
					// 死亡反応やプール返却で姿勢が変わる前に、この確定撃破の足元を値で持つ。
					Vector3 foot{};
					if (gameFlowSystem_.UsesMilestonePickups()) {
						const auto* model = objectSystem_.FindModelRuntime(enemy->id);
						if (!model || !model->hasPhysicsBody || !physicsSystem_.TryGetBodyFootPosition(model->physicsBody, foot))
							foot = SceneTransformResolver::ResolveScene3DTransform(*activeDocument, *enemy).translate;
					}
					milestoneKills.push_back({enemy->id, *hitEvent.targetActivationSerial,
						std::isfinite(hitEvent.candidateTime) ? hitEvent.candidateTime : 1.0f, foot,
						behavior->enemyKillRewardMode == "GuaranteedUpgradeDrop"});
				}
			}
			if (!deathSystem_.IsDefeated() && !hitEvent.lethalHealthTransition &&
				particlePlayerEntityId && hitEvent.healthReceiverEntityId == particlePlayerEntityId &&
				hitEvent.attackerEntityId != particlePlayerEntityId &&
				hitEvent.contentGeneration == activeDocument->GetContentGeneration() &&
				std::isfinite(hitEvent.actualHpDamage) && hitEvent.actualHpDamage > 0.0f &&
				std::isfinite(hitEvent.playerHitStunSeconds) && hitEvent.playerHitStunSeconds > 0.0f) {
				playerHitStun_ = {hitEvent.contentGeneration, particlePlayerEntityId,
					(std::max)(playerHitStun_.remaining, hitEvent.playerHitStunSeconds)};
				stateMachineSystem_.DiscardComboReservation(particlePlayerEntityId);
			}
			if (weaponPickupFlight_ && hitEvent.actualHpDamage > 0.0f &&
				(hitEvent.targetEntityId == weaponPickupView_.playerId || hitEvent.healthReceiverEntityId == weaponPickupView_.playerId))
				CancelWeaponPickup();
			hitStopSystem_.Request(hitEvent.hitStopDuration);
			// 死亡反応で除外される前に、受理済みの実HP減少だけをHealth所有者へ対応付ける。
			if (particlePlayerEntityId && hitEvent.attackerEntityId == particlePlayerEntityId && hitEvent.healthReceiverEntityId &&
				std::isfinite(hitEvent.actualHpDamage) && hitEvent.actualHpDamage > 0.0f) {
				playerDamageReceivers.insert(hitEvent.healthReceiverEntityId);
			}
		}
		if (!deathSystem_.IsDefeated()) runtimeEffectSystem_.SpawnHitEffects(hitEvents);
		std::erase_if(hitEvents, [&](const auto& hit) { return deathSystem_.IsDefeated() || statSystem_.IsManagedDead(hit.targetEntityId, hit.healthStatId); });
		hitReactionSystem_.DiscardBlocked(deathSystem_.IsDefeated()
			? deathSystem_.TargetBlocked() : deathSystem_.Blocked());
		if (!deathSystem_.IsDefeated()) hitReactionSystem_.Update(
			*activeDocument,
			reactionBindings,
			statSystem_,
			stateMachineSystem_,
			hitEvents,
			gameplayDeltaTime, reactionDecisions
		);
		// 強制反応が次の攻撃更新を中断する場合は、消費済みの武器だけを先に退場させる。
		if (pendingWeaponBreak_ && (deathSystem_.IsDefeated() || deathSystem_.IsBlocked(weaponPickupView_.playerId))) {
			CommitPendingWeaponBreak(*activeDocument, false, false);
		} else if (pendingWeaponBreak_ && stateMachineSystem_.HasPendingTransition(weaponPickupView_.playerId)) {
			CommitPendingWeaponBreak(*activeDocument, breakPhase, true);
		}
		// 同時に他の攻撃が通常反応を予約しても、成功時の押し戻しは対象ごとに一回残す。
		if (!deathSystem_.IsDefeated()) for (const auto& push : parryPushes) {
			if (!deathSystem_.IsBlocked(push.owner)) hitReactionSystem_.QueueParryPush(push.owner, push.velocity, push.duration);
		}
		runtimeEffectSystem_.SpawnDeathEffects(
			*activeDocument,
			hitReactionSystem_.ConsumeDeathEffectRequests(),
			resolveDeathParticleSource
		);
		// 同じ更新で受理した強制反応／死亡は優先するが、通常の時計は二度進めない。
		if (!locomotionFrame.empty()) ApplyLocomotionFrame(*activeDocument, locomotionFrame,
			movementObservation, gameplayDeltaTime, true);
		// 終端をまたいだ候補も上のCombatで評価済み。この後は強化実行だけを解放する。
		if (weaponBreakDamage_.execution != attackRunnerSystem_.GetExecutionId(weaponPickupView_.playerId) ||
			attackRunnerSystem_.IsFinished(weaponPickupView_.playerId))
			weaponBreakDamage_ = {};
	}
	if (activeDocument && playing) {
		// Physicsと被弾で確定した位相を使い、影や本描画の前に表示子の骨を更新する。
		objectSystem_.RefreshTransforms(*activeDocument, enemySystem_.ApplyChargePoses(*activeDocument,
			[&](uint64_t poseId, const std::string* clip, float progress) {
				auto* object = objectSystem_.FindObject(poseId);
				const auto* pose = activeDocument->FindEntity(poseId);
				const bool hasAnimator = pose && SceneEntityQuery::FindEnabledComponent(*pose, "Animator");
				return object && object->SampleAttackBody(hasAnimator ? clip : nullptr, progress, true);
			}));
	}
	// C: Combat/被弾後の死亡・離脱を反映。Physics確定済みの位置は巻き戻さない。
	syncPlayerAttackBodyFacing();
	// 有効化は資源同期用の複製だけに行う。保存DocumentやRuntime overrideは変更しない。
	SceneDocument editorResourceDocument;
	SceneDocument* resourceDocument = activeDocument;
	if (const auto* view = GetEditorUIView(); view && activeDocument) {
		editorResourceDocument = *activeDocument;
		view->PrepareDisplay(editorResourceDocument);
		resourceDocument = &editorResourceDocument;
	}
	if (activeDocument) {
		if (deathWorldMoving) cameraSystem_.UpdateDeathAfterSimulation(
			*activeDocument, camera_, player_, runtimeObjectBindings_, deathWorldStep.worldDelta);
		else if (deathSystem_.IsDefeated()) cameraSystem_.HoldDeathCamera(camera_);
		else cameraSystem_.UpdateAfterSimulation(
			*activeDocument,
			camera_,
			player_,
			runtimeObjectBindings_,
			deltaTime,
			playing,
			playing,
			!uiGameplayInputBlocked_
		);
	} else if (camera_) {
		camera_->Update();
	}
	if (activeDocument && liveParticles && gameFlowResult.gameplayAllowed && !uiGameplayInputBlocked_ &&
		!gameFlowSystem_.IsAwaitingUpgrade()) {
		UpdateCombatFocus(*activeDocument, deltaTime);
	} else {
		ClearCombatFocus();
	}
	if (activeDocument && playing && !weaponPickupView_.equippedId)
		UpdateWeaponPickup(*activeDocument, gameFlowResult.gameplayAllowed &&
			!playerHitStunned && playerHitStun_.remaining <= 0.0f &&
			!uiGameplayInputBlocked_ && !deathSystem_.IsDefeated(), 0.0f);
	RefreshMovementBoundary(editing);
	// Transform確定後に環境設定とDebug形状を登録し、描画時の状態を揃える。
	environmentSystem_.Sync(activeDocument, runtimeObjectBindings_);
	if (activeDocument && playing) {
		// TextMotionの自然終了もTransform演出の完了も、この後のEvent段階で受け取る。
		std::vector<uint64_t> allowedText;
		for (const auto& e : activeDocument->GetEntities())
			if (!deathSystem_.IsBlocked(e.id) || deathTextEntities_.contains(e.id)) allowedText.push_back(e.id);
		textMotionSystem_.Update(*activeDocument, deltaTime, &allowedText, false);
	} else {
		textMotionSystem_.Clear();
	}

#if defined(_DEBUG) || defined(DEVELOPMENT)
	debugSystem_.AddDebugDraw(
		activeDocument,
		objectSystem_,
		cameraSystem_,
		camera_,
		playing,
		playing,
		false,
		runUpgradeSystem_.GetModifiers()
	);
#endif
	const auto* startedDirector = activeDocument && startedDirectorId &&
		startedGeneration == activeDocument->GetContentGeneration() ? activeDocument->FindEntity(startedDirectorId) : nullptr;
	const bool hasGameFlowStart = startedDirector && SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *startedDirector) &&
		SceneEntityQuery::FindEnabledComponent(*startedDirector, "GameFlowDirector");
	const auto finishParticleUpdate = [&] {
		// EventによるEntity再配置後は前半で借りたComponentを参照しない。
		const auto* owner = guard_.window && activeDocument ? activeDocument->FindEntity(guardOwner) : nullptr;
		const auto* behavior = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "PlayerBehavior") : nullptr;
		if (behavior && behavior->playerGuard.parryWindowSeconds > 0 && !deathSystem_.IsDefeated() &&
			!deathSystem_.IsBlocked(guardOwner) && SceneEntityQuery::IsEntityActiveInHierarchy(*activeDocument, *owner))
			runtimeEffectSystem_.UpdateGuardParticles(*activeDocument, *owner, guard_.elapsed / behavior->playerGuard.parryWindowSeconds, false);
		else runtimeEffectSystem_.ClearGuardParticles();
		if (activeDocument && playing && gameFlowResult.gameplayAllowed && !deathSystem_.IsDefeated()) {
			runtimeEffectSystem_.UpdateChargeParticles(*activeDocument, gameplayDeltaTime, [&](uint64_t id) {
				const auto* owner = activeDocument->FindEntity(id);
				const auto* behavior = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "EnemyBehavior") : nullptr;
				if (!behavior || behavior->enemyMovementMode != "PositioningCharge" ||
					statSystem_.IsAtMin(id, behavior->enemyHealthStatId)) return false;
				SceneEnemyPositioningStatus status{};
				return !deathSystem_.TargetBlocked().contains(id) && enemySystem_.TryGetPositioningStatus(id, status) &&
					(status.chargePhase == SceneEnemyChargePhase::Aim || status.chargePhase == SceneEnemyChargePhase::Locked);
			});
		}
		if (movementFrame.worldDelta > 0.0f) {
			// Combat/Eventで停止した所有者を除外してから、遷移で抜ける更新も一度だけ渡す。
			std::erase_if(movementFrame.samples, [&](const SceneParticleMovementSample& sample) {
				if (!deathSystem_.TargetBlocked().contains(sample.entityId)) return false;
				particleMovementOwners_.erase(sample.entityId);
				return true;
			});
			runtimeEffectSystem_.UpdateMovementParticles(*activeDocument, movementFrame);
			movementFrame.worldDelta = 0.0f;
		}
		// Frozenに到達したLiveSlowの最終stepも、正の進行分の確定座標は公開する。
		if (activeDocument && playing && ((std::isfinite(gameplayDeltaTime) && gameplayDeltaTime > 0.0f) || deathWorldMoving)) {
			runtimeEffectSystem_.PublishParticleSourceTranslations(*activeDocument);
		}
		if (activeDocument && playing) {
			const float deathParticleDelta = liveParticles && !gameFlowSystem_.IsAwaitingUpgrade()
				? (deathWorldMoving ? deathWorldStep.worldDelta : gameplayDeltaTime) : 0.0f;
			runtimeEffectSystem_.UpdateDeathParticleSources(*activeDocument, deathParticleDelta, resolveDeathParticleSource);
		}
	};
	if (activeDocument && playing && !deathSystem_.IsDefeated() && (gameplayDeltaTime > 0.0f || hasGameFlowStart)) {
		// Prefab生成はEntity配列を再配置し得るため、bindingを使い終えた最後に行う。
		// HitStop中は開始通知だけ評価し、通常の演出完了pulseとbinding時計は保持する。
		const bool evaluateGameplay = gameplayDeltaTime > 0.0f;
		SceneEventRuntimeSignals eventSignals{};
		if (evaluateGameplay) {
			eventSignals.completedCameraPathEntityId = cameraSystem_.ConsumeCompletedCameraPathEntityId();
			eventSignals.finishedAudioEntityIds = audioSystem_.ConsumeFinishedEntityIds(*activeDocument);
			eventSignals.textMotionCompletions = textMotionSystem_.ConsumeCompletions();
			eventSignals.presentationCompletions = prefabAnimationSystem_.ConsumePresentationCompletions();
		}
		if (hasGameFlowStart) {
			eventSignals.startedDirectorEntityId = startedDirectorId;
			eventSignals.startedDocumentGeneration = startedGeneration;
		}
		const SceneEventResult eventResult = eventSystem_.Update(
			*activeDocument,
			statSystem_,
			healthSystem_,
			deathSystem_,
			stateMachineSystem_,
			gameplayDeltaTime,
			eventSignals,
			spawnFrame_.blockedEntityIds,
			!uiGameplayInputBlocked_,
			evaluateGameplay,
			playerHitStunned || playerHitStun_.remaining > 0.0f ? playerHitStun_.owner : 0
		);
		// 遷移などで早期returnする前に、このUpdateの実被弾と初回有効化を処理する。
		runtimeEffectSystem_.SpawnComponentParticles(*activeDocument, healthSystem_, playerDamageReceivers, particlePlayerEntityId, appliedKnockbacks);
		if (!eventResult.deathDiagnostic.empty()) preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference, activeDocument->GetContentGeneration(), eventResult.deathDiagnosticEntityId, ++preparationDiagnosticSerial_, eventResult.deathDiagnostic};
		if (eventResult.exitGameRequested) {
			if (sceneManager_->RequestGameExit(GetSceneInstanceId(), activeDocument->GetContentGeneration())) {
				ClearLiveWeaponFx();
				ClearWeaponSwapAfterimages();
				runtimeEffectSystem_.ClearWeaponSelectionAura();
				finishParticleUpdate();
				return;
			}
			ReportMenuFailure("MenuRuntime:ExitRejected");
		}
		if (eventResult.restartSceneRequested) {
			pendingRestartSceneInstanceId_ = sceneManager_->RequestSceneRestart(GetSceneInstanceId());
			if (pendingRestartSceneInstanceId_ != kInvalidSceneInstanceId) {
				ClearLiveWeaponFx();
				ClearWeaponSwapAfterimages();
				runtimeEffectSystem_.ClearWeaponSelectionAura();
				finishParticleUpdate();
				return;
			}
			ReportSceneRestartFailure("SceneRestart:Rejected");
		}
		if (!eventResult.sceneTransitionId.empty()) {
			ClearLiveWeaponFx();
			ClearWeaponSwapAfterimages();
			runtimeEffectSystem_.ClearWeaponSelectionAura();
			finishParticleUpdate();
			// Capture前は現在のPose/Profileを保持する。拒否でも即時遷移へ落とさない。
			if (!eventResult.transitionAssetPath.empty()) {
				sceneManager_->RequestPresentedTransition({GetSceneInstanceId(),
					eventResult.sceneTransitionId, eventResult.transitionAssetPath});
				return;
			}
			pendingPresentationRequests_.clear();
			pendingPresentationDocumentGeneration_ = 0;
			postProcessProfileSystem_.Reset(activeDocument);
			SyncMenuPresentation();
			objectSystem_.SyncSprites(activeDocument);
			PrepareGameFlowTextOverrides(false);
			textRenderSystem_.Sync(activeDocument, editing ? nullptr : &statSystem_);
			sceneManager_->ChangeScene(eventResult.sceneTransitionId);
			return;
		}
		pendingPresentationRequests_ = eventResult.presentationRequests;
		if (sceneManager_ && GetSceneInstanceId() == sceneManager_->GetActiveSceneInstanceId()) {
			for (auto request : eventResult.menuRequests) {
				request.source = {GetSceneInstanceId(), activeDocument->GetContentGeneration(), activeDocument->GetRevision()};
				pendingMenuRequests_.push_back(std::move(request));
			}
		}
		pendingPresentationDocumentGeneration_ = activeDocument->GetContentGeneration();
		for (const SceneTextMotionRequest& request : eventResult.textMotionRequests) {
			if (request.type == SceneTextMotionRequestType::Play) {
				textMotionSystem_.Play(*activeDocument, request.entityId, request.clipId);
			} else if (request.type == SceneTextMotionRequestType::Stop) {
				textMotionSystem_.Stop(request.entityId);
			} else {
				textMotionSystem_.Reset(request.entityId);
			}
		}
		if (!eventResult.cameraRequests.empty()) {
			ClearCombatFocus();
			if (gameFlowResult.distributedSpawn) enemySpawnerSystem_.SetDistributedView(std::nullopt);
			// 候補表示の採取後に視点が変わり得る。表示候補だけを失効し、成立済みの予約は保持する。
			drawnWeaponPickupPose_.reset();
			auto& view = weaponPickupView_;
			if (view.canPickup) view.reason = SceneWeaponPickupView::Reason::NoCandidate;
			view.candidateId = view.candidateCount = 0;
			view.candidateName.clear();
			view.canPickup = false;
		}
		cameraSystem_.ApplyEventRequests(
			*activeDocument,
			camera_,
			player_,
			eventResult.cameraRequests
		);
		audioSystem_.ApplyRequests(*activeDocument, eventResult.audioRequests);
		postProcessProfileSystem_.ApplyEventResult(*activeDocument, eventResult);
	} else if (activeDocument && playing) {
		// Eventが休止する更新でも、同じ更新の致死打や時刻0の初回発火を拾う。
		runtimeEffectSystem_.SpawnComponentParticles(*activeDocument, healthSystem_, playerDamageReceivers, particlePlayerEntityId, appliedKnockbacks);
	}
	if (activeDocument && playing) {
		deathSystem_.Observe(*activeDocument, statSystem_);
		gameFlowSystem_.BeginMilestoneKillBatch();
		if (gameFlowSystem_.UsesMilestonePickups()) std::stable_sort(milestoneKills.begin(), milestoneKills.end(),
			[](const MilestoneKill& a, const MilestoneKill& b) {
				return std::tie(a.time, a.enemy, a.activation) < std::tie(b.time, b.enemy, b.activation);
			});
		for (const auto& kill : milestoneKills) {
			const bool ownsSlot = enemySpawnerSystem_.OwnsMilestoneSlot(kill.enemy, kill.activation);
			if (enemySpawnerSystem_.GetActivationSerial(*activeDocument, kill.enemy) == kill.activation &&
				gameFlowSystem_.RecordKill(kill.enemy, kill.activation, kill.foot,
					kill.guaranteedDrop, ownsSlot) && ownsSlot)
				enemySpawnerSystem_.ConfirmMilestoneKill(kill.enemy, kill.activation);
		}
		if (deathSystem_.IsDefeated() && gameFlowSystem_.UsesKillMilestones()) {
			enemySpawnerSystem_.CancelDistributedPreparation(*activeDocument);
			enemySpawnerSystem_.SetDistributedView(std::nullopt);
			gameFlowSystem_.EndCombatOnDefeat();
			gameFlowResult.gameplayAllowed = false;
			gameFlowResult.textRequests.clear();
		} else if (!deathSystem_.IsDefeated() && gameFlowSystem_.NeedsFinalize()) {
			if (gameFlowSystem_.UsesKillMilestones() && gameFlowResult.gameplayAllowed) {
				const bool clearing = gameFlowSystem_.GetRemainingMilestoneKills() == 0;
				enemySpawnerSystem_.RetireMilestoneDeathsWithoutPresentation(*activeDocument, [&](const SceneEntity& enemy) {
					const auto* behavior = SceneEntityQuery::FindEnabledComponent(enemy, "EnemyBehavior");
					float hp = 0.0f, minimum = 0.0f;
					// 最終撃破のParticleは消費済み。波を止めると死亡の非表示タイマーも止まるため先に退場させる。
					return behavior && (clearing || !hitReactionSystem_.HasPendingDeactivation(enemy.id)) &&
						statSystem_.TryGet(enemy.id, behavior->enemyHealthStatId, hp, &minimum) && hp <= minimum;
				});
			}
			gameFlowResult = gameFlowSystem_.Update(*activeDocument, enemySpawnerSystem_, 0.0f, true, GetSceneInstanceId());
			ReportPreparationDiagnostic(gameFlowResult.diagnostic, flowDiagnosticSerial_);
			for (const auto& r : gameFlowResult.entityRequests) if (auto* e = activeDocument->FindEntity(r.entityId)) e->active = r.active;
			for (const auto& r : gameFlowResult.waveRequests)
				enemySpawnerSystem_.BeginFiniteWave(r.point, r.generation, r.count, r.holdUntilGameplay, r.openingCount, r.run);
			for (const auto& r : gameFlowResult.motionRequests) {
				if (r.type == SceneGameFlowMotionRequestType::Reset) textMotionSystem_.Reset(r.entityId);
				else textMotionSystem_.Play(*activeDocument, r.entityId, r.clipId);
			}
		}
		if (deathSystem_.IsDefeated()) {
			if (gameFlowSystem_.ShowsTerminalMilestoneDrop() && !replayGameFrameReady_)
				UpdateMilestonePickups(*activeDocument, false, false, liveParticles ? deltaTime : 0.0f);
			else ClearMilestonePickups(activeDocument);
		}
		else {
			const bool canCollectMilestone = sampleMilestonePickup && gameFlowResult.gameplayAllowed &&
				playerHitStun_.remaining <= 0.0f && !uiGameplayInputBlocked_ && !weaponPickupFlight_ && !weaponPickupView_.reservedId;
			if (UpdateMilestonePickups(*activeDocument, canCollectMilestone, milestonePickupPressed,
				liveParticles ? deltaTime : 0.0f)) gameFlowResult.gameplayAllowed = false;
			UpdateMilestoneUpgradeFlight(*activeDocument, liveParticles ? deltaTime : 0.0f);
			SyncUpgradeSelection(*activeDocument, true, false);
		}
		if (gameFlowSystem_.UsesKillMilestones() && gameFlowSystem_.IsAwaitingUpgrade()) {
			UpdateWeaponSwapSlowClock(false);
			CancelWeaponPickup();
			stateMachineSystem_.SuspendComboInput(true);
		}
		if (deathSystem_.IsDefeated() || (gameFlowResult.hasDirector && !gameFlowSystem_.HoldsCombatEffects())) {
			CommitPendingWeaponBreak(*activeDocument, false, false);
			if (fractureEffectsActive_) {
				objectSystem_.ClearModelFractures();
				fractureEffectsActive_ = false;
			}
			ClearWeaponBreakEffects();
			if (gameFlowSystem_.UsesKillMilestones() && weaponPickupFlight_) CancelWeaponPickup();
		}
		if (deathSystem_.IsDefeated() || deathSystem_.IsBlocked(weaponPickupView_.playerId)) {
			if (auto* object = objectSystem_.FindObject(weaponPickupView_.playerId)) object->CancelWeaponBreakLocomotionReturn();
		}
		if (deathSystem_.IsBlocked(runUpgradeSystem_.GetModifiers().playerEntityId) || gameFlowSystem_.IsFinished()) runUpgradeSystem_.Clear();
		if (!defeatedAtFrameStart) heldDeathFlow_ = gameFlowResult;
		DispatchDeaths(*activeDocument);
		// スローを受理した対象は既存Reactionを継続する。即時停止の敗北だけ従来通り破棄。
		if (deathSystem_.IsDefeated() && deathWorldInstance_ == 0) hitReactionSystem_.DiscardBlocked(deathSystem_.Blocked());
	}
	if (activeDocument && playing && weaponPickupFlight_) {
		// 両経路で同じ確定点を使い、同じ更新の三択・敗北を最終区間の接触と装備より優先する。
		const bool realTime = weaponPickupFlight_->realTimeAfterBreak;
		if ((realTime && !weaponPickupAfterBreak_) || !gameFlowResult.gameplayAllowed || deathSystem_.IsDefeated() ||
			uiGameplayInputBlocked_ || uiControl_.blockGameplayInput || gamePauseSystem_.IsPaused() ||
			(sceneManager_ && sceneManager_->IsTransitionHeld())) {
			CancelWeaponPickup();
		} else if (realTime || gameplayDeltaTime > 0.0f) {
			AdvanceWeaponPickupFlight(*activeDocument, realTime ? deltaTime : unstretchedGameplayDelta, flightStrongReactions);
		}
#if defined(_DEBUG) || defined(DEVELOPMENT)
		if (weaponPickupFlight_ && weaponPickupFlight_->attack && activeDocument->GetDebugSettings().showColliders) {
			const auto* object = objectSystem_.FindObject(weaponPickupFlight_->weapon);
			ColliderSweepShape shape;
			if (object && EvaluateWeaponFlightBox(*weaponPickupFlight_->attack, object->GetWorldMatrix(), shape)) {
				if (auto* debug = DebugRenderer::GetInstance())
					debug->AddOBB(shape.center, shape.axis, shape.halfSize, {1.0f, 0.65f, 0.2f, 1.0f});
			}
		}
#endif
	}
	finishParticleUpdate();
	if (activeDocument && liveParticles && weaponPickupView_.enabled && !deathSystem_.IsDefeated())
		runtimeEffectSystem_.UpdateGroundWeaponMarkers(*activeDocument, weaponPickupView_.equippedId);
	else if (!playing || deathSystem_.IsDefeated())
		runtimeEffectSystem_.ClearGroundWeaponMarkers();
	if (activeDocument) {
		// 音速の単位に合わせ、シミュレーション用に制限されたdeltaTimeではなく姿勢標本間の実秒を渡す。
		const auto audioSample = std::chrono::steady_clock::now();
		audioSystem_.Sync(
			*activeDocument,
			playing,
			GetSceneInstanceId(),
			sceneManager_ && sceneManager_->GetActiveSceneInstanceId() == GetSceneInstanceId(),
			true
		);
		auto audioDiscontinuities = prefabAnimationSystem_.ConsumePoseDiscontinuities();
		if (playing) {
			audioDiscontinuities.insert(movementObservation.discontinuous.begin(), movementObservation.discontinuous.end());
			const float elapsed = lastSpatialAudioSample_
				? std::chrono::duration<float>(audioSample - *lastSpatialAudioSample_).count() : 0.0f;
			lastSpatialAudioSample_ = audioSample;
			const auto* selectedCamera = cameraSystem_.ActiveCameraEntity(*activeDocument);
			Vector3 focus{};
			float minimumCoverage = 0.0f;
			const auto* cameraPlayer = player_ ? activeDocument->FindEntityByName("Player") : nullptr;
			const uint64_t followOwner = cameraPlayer &&
				cameraSystem_.TryGetPlayerFollowFocus(*activeDocument, focus, minimumCoverage)
				? cameraPlayer->id : 0;
			// Event Play直後のVoiceにも、三人称Cameraを含む最終姿勢を同Frameで適用する。
			audioSystem_.UpdateSpatial(*activeDocument, camera_, elapsed, selectedCamera ? selectedCamera->id : 0,
				cameraSystem_.ActiveCameraPathEntityId(), followOwner, cameraSystem_.IsFirstPersonMode(), audioDiscontinuities);
		} else lastSpatialAudioSample_.reset();
	}
	postProcessProfileSystem_.Update(playing
		? (deathSystem_.IsDefeated() ? deathWorldStep.worldDelta : gameplayDeltaTime) : 0.0f);
	textRenderSystem_.ClearTextOverrides();
	textRenderSystem_.ClearPresentationOverrides();
	// Flowがまだ内容を要求しない文字も空表示にし、この後の要求だけを表示する。
	PrepareGameFlowTextOverrides(true);
	if (activeDocument) {
		for (const SceneGameFlowTextRequest& request : gameFlowResult.textRequests) {
			textRenderSystem_.SetTextOverride(request.entityId, request.text);
		}
		const auto* flowRoot = activeDocument->FindEntity(gameFlowSystem_.DirectorEntityId());
		const auto* flow = flowRoot ? SceneEntityQuery::FindEnabledComponent(*flowRoot, "GameFlowDirector") : nullptr;
		if (flow && gameFlowSystem_.UsesMilestonePickups())
			uiRenderSystem_.UpdateMilestonePickupHudText(*activeDocument, textRenderSystem_,
				flow->gameFlowRemainingTextEntityId, milestonePickupView_);
		SceneEntity* statusText = postProcessProfileSystem_.GetStatusTextEntityId() != 0
			? activeDocument->FindEntity(
				postProcessProfileSystem_.GetStatusTextEntityId()
			)
			: nullptr;
		if (!statusText &&
			!postProcessProfileSystem_.GetStatusTextEntityName().empty()) {
			statusText = activeDocument->FindEntityByName(
				postProcessProfileSystem_.GetStatusTextEntityName()
			);
		}
		if (statusText) {
			textRenderSystem_.SetTextOverride(
				statusText->id,
				postProcessProfileSystem_.GetStatusTextPrefix() +
					postProcessProfileSystem_.GetActiveProfileLabel()
			);
		}
	}
	for (const auto& [entityId, presentation] :
		textMotionSystem_.GetPresentationOverrides()) {
		textRenderSystem_.SetPresentationOverride(
			entityId,
			presentation.positionOffset,
			presentation.rotationOffset,
			presentation.scaleMultiplier,
			presentation.opacityMultiplier
		);
	}
	SyncMenuPresentation();
	objectSystem_.SyncSprites(resourceDocument);
	if (resourceDocument) uiRenderSystem_.UpdateWeaponHudText(*resourceDocument, textRenderSystem_,
		playing && weaponPickupView_.enabled && !deathSystem_.IsDefeated() ? &weaponPickupView_ : nullptr);
	textRenderSystem_.Sync(resourceDocument, editing ? nullptr : &statSystem_);
	if (activeDocument && playing && activeDocument->GetVisualReference() && sceneInstance_ &&
		sceneInstance_->IsOpeningFramePending() && !titleOpeningFrameVerified_) {
		// 最初の0秒UpdateでEventやUI上書きを反映したGameViewも、提示可能か一度だけ確かめる。
		std::string diagnostic;
		if (!VerifyTitleOpeningResources(*activeDocument, diagnostic)) {
			runtimeEffectSystem_.ClearWeaponSelectionAura();
			FailTitleOpening(std::move(diagnostic));
			return;
		}
		titleOpeningFrameVerified_ = true;
	}
	// Eventによる消失/階層変更をIDで再確認。Simulation中のsnapshotは変えない。
	if (activeDocument && playing) {
		if (gameFlowResult.distributedSpawn) {
			const bool preparingOpening = !gameFlowResult.preparationSpawnPoints.empty();
			const bool suspended = !liveParticles || gamePauseSystem_.IsPaused() ||
				deathSystem_.IsDefeated() || gameFlowSystem_.IsAwaitingUpgrade() ||
				(sceneManager_ && sceneManager_->IsTransitionHeld()) || uiControl_.blockGameplayInput ||
				(gameFlowResult.gameplayAllowed && !(gameplayDeltaTime > 0.0f));
			if (!suspended && gameFlowResult.gameplayAllowed) {
				const auto delta = movementObservation.voluntaryLocalDelta.find(particlePlayerEntityId);
				const bool continuous = !movementObservation.discontinuous.contains(particlePlayerEntityId);
				if (!continuous) ambushVisit_.reset();
				ObserveAmbushEntrance(*activeDocument, ambushSites, continuous ? ambushSupportBeforeStep : std::nullopt,
					delta != movementObservation.voluntaryLocalDelta.end() && continuous ? delta->second : Vector3{});
			}
			enemySpawnerSystem_.SetDistributedView(!suspended && gameFlowResult.gameplayAllowed
				? CaptureDistributedSpawnView(*activeDocument) : std::nullopt);
			if (!suspended && (preparingOpening || gameFlowResult.gameplayAllowed) &&
				enemySpawnerSystem_.HasDistributedGroupReadyToPublish()) {
				enemySpawnerSystem_.PublishDistributed(*activeDocument, *gameFlowResult.distributedSpawn,
					gameFlowResult.gameplayAllowed ? CaptureDistributedSpawnWorld(*activeDocument) : std::nullopt,
					[this](const SceneEntity& entity) { return IsDistributedSpawnEntitySynchronized(entity); });
				ReportPreparationDiagnostic(enemySpawnerSystem_.GetPreparationDiagnostic(), spawnerDiagnosticSerial_);
			}
		}
	}
	const bool updateAfterimages = activeDocument && liveParticles && gameFlowResult.gameplayAllowed &&
		!gameFlowSystem_.IsAwaitingUpgrade() && weaponSwapSlowRemaining_ > 0.0f;
	SceneSpawnFrame finalPresentation;
	enemyDirectionCandidates_.clear();
	nearbyCombatEnemyCount_ = 0;
#if defined(DEVELOPMENT)
	const auto battleSeconds = gameFlowSystem_.GetBattleElapsedSeconds();
	const bool traceSpawn = activeDocument && liveParticles && gameFlowResult.distributedSpawn &&
		enemySpawnerSystem_.ShouldTraceDistributedSpawn(deltaTime, battleSeconds);
#else
	constexpr bool traceSpawn = false;
#endif
	// HUDが検証する個体世代を、公開済みの敵の採取より先に確定する。
	if (activeDocument) objectSystem_.ObserveReplaySubjects(*activeDocument);
	if (activeDocument && playing) {
		finalPresentation = enemySpawnerSystem_.BuildPresentationFrame(*activeDocument, gameFlowResult.gameplayAllowed);
		const bool collectGuide = gameFlowResult.distributedSpawn && CanShowEnemyDirectionGuide(*activeDocument);
		if ((traceSpawn || collectGuide) &&
			player_ && player_->GetObject()) {
			const auto& world = player_->GetObject()->GetWorldMatrix();
			CollectEnemyDirectionCandidates(*activeDocument, finalPresentation,
				{world.m[3][0], world.m[3][1], world.m[3][2]}, collectGuide);
		}
		if (updateAfterimages) objectSystem_.SetSpawnPresentationFrame(finalPresentation);
		else objectSystem_.SetSpawnPresentationFrame(std::move(finalPresentation));
	}
#if defined(DEVELOPMENT)
	if (traceSpawn) {
		enemySpawnerSystem_.TraceDistributedSpawn(*activeDocument, *gameFlowResult.distributedSpawn,
			CaptureDistributedSpawnWorld(*activeDocument), GetSceneInstanceId(), battleSeconds,
			gameFlowSystem_.GetRemainingMilestoneKills(), static_cast<int>(nearbyCombatEnemyCount_),
			!gameFlowResult.gameplayAllowed || !(gameplayDeltaTime > 0.0f));
	}
#endif
	// 採取は最終の装備・アニメ・Physics・個体世代を確定したこの位置だけ。
	if (activeDocument && liveParticles && gameFlowResult.gameplayAllowed &&
		!gameFlowSystem_.IsAwaitingUpgrade() && !deathSystem_.IsDefeated()) {
		UpdateWeaponTrails(*activeDocument, attackIntervals, gameplayDeltaTime);
	} else {
		weaponTrail_ = {};
	}
	if (activeDocument && liveParticles) runtimeEffectSystem_.PublishRaymarchVolumes(*activeDocument, raymarchRenderWorld);
	if (activeDocument && playing && (!gameFlowSystem_.IsAwaitingUpgrade() || !weaponPickupView_.equippedId) &&
		(gameplayDeltaTime > 0.0f || !gameFlowResult.gameplayAllowed ||
		!weaponPickupView_.equippedId || deathSystem_.IsDefeated())) {
		const SceneAttackTimeInterval* equippedInterval = nullptr;
		const auto owner = weaponPickupView_.playerId;
		const auto weapon = weaponPickupView_.equippedId;
		if (liveParticles && gameFlowResult.gameplayAllowed && !deathSystem_.IsDefeated() && !deathSystem_.IsBlocked(owner) &&
			!stateMachineSystem_.HasPendingTransition(owner) && attackRunnerSystem_.IsRunning(owner)) {
			for (const auto& interval : attackIntervals) {
				if (interval.ownerId == owner && interval.attackSetEntityId == weapon && attackRunnerSystem_.MatchesAttackPose(interval))
					equippedInterval = &interval;
			}
		}
		const auto* model = equippedInterval ? objectSystem_.FindModelRuntime(weapon) : nullptr;
		runtimeEffectSystem_.UpdateEquippedAttackParticles(*activeDocument, equippedInterval, model ? model->replayIncarnation : 0,
			[&](const SceneParticleRule& rule) -> std::optional<Vector3> {
				if (rule.particleAttackAnchor == "WeaponModel") {
					const auto world = raymarchRenderWorld(weapon);
					if (world) return TransformLocalPoint(rule.particleSpawnOffset, *world);
					return std::nullopt;
				}
				if (rule.particleAttackAnchor != "SpearVortexFloor" || !equippedInterval) return std::nullopt;
				const auto center = attackRunnerSystem_.GetSpearVortexCenter(*equippedInterval);
				const auto* entity = activeDocument->FindEntity(weapon);
				const auto* set = entity ? SceneEntityQuery::FindEnabledComponent(*entity, "AttackSet") : nullptr;
				SceneStaticRaycastHit floor;
				if (!center || !set || !physicsSystem_.RaycastStatic(*center, {0, -1, 0},
					set->attackSetSpearCombo.floorProbeDistance, floor) || floor.normal.y < 0.5f) return std::nullopt;
				return Math::Add(floor.position, rule.particleSpawnOffset);
			});
	}
	if (gameFlowSystem_.IsAwaitingUpgrade() || deathSystem_.IsDefeated()) attackShake_ = {};
	if (activeDocument && !swordLandingEffects.empty()) {
		// Prefab生成でEntity配列が動くため、確定済みの着地演出はbinding消費後に発行する。
		runtimeEffectSystem_.Spawn(*activeDocument, physicsSystem_, swordLandingEffects);
		effectRenderSystem_.SpawnGroundCracks(runtimeEffectSystem_.ConsumeGroundCrackRequests());
	}
	if (updateAfterimages) {
		UpdateWeaponSwapAfterimages(*activeDocument, finalPresentation, deltaTime, !(unstretchedGameplayDelta > 0.0f));
	} else {
		ClearWeaponSwapAfterimages();
	}
	// 候補はE・Camera Eventの後に即時同期し、既存オーラの時間変化だけを遅くする。
	SyncWeaponSelectionAura(activeDocument && playing && gameFlowResult.gameplayAllowed ? activeDocument : nullptr,
		deltaTime * swapParticleScale);
	// 最終Pose/Camera/環境の更新を終えてから中間停止状態を公開する。
	if (deathWorldStep.freezeAfterStep) deathReplaySystem_.FinishLiveSlow();
}

void RuntimeScene::UpdateGamePaused(float uiDeltaTime)
{
	audioSystem_.SuspendPoseAudio();
	lastSpatialAudioSample_.reset();
	milestonePickupView_.canPickup = false;
	milestonePickupView_.nearestWorldPosition.reset();
	attackShake_ = {};
	ClearCombatFocus();
	enemyDirectionGuide_ = {};
	ClearWeaponSwapAfterimages();
	enemySpawnerSystem_.SetDistributedView(std::nullopt);
	UpdateWeaponSwapSlowClock(false);
	CancelWeaponPickup();
	stateMachineSystem_.SuspendComboInput(true);
	ReleaseGuard();
	RefreshMovementBoundary(false);
	ApplyPendingUiAudio();
	auto* document = GetSceneDocument();
	if (!document) return;
	if (milestoneUpgradePresentation_.phase == SceneMilestoneUpgradePresentation::Phase::Flying &&
		!gamePauseSystem_.IsPaused()) {
		UpdateMilestoneUpgradeFlight(*document, uiDeltaTime);
		SyncUpgradeSelection(*document, true, false);
		SyncGamePause(*document);
	} else {
		milestoneUpgradeFlightPresented_ = false;
		milestoneUpgradeTerminalPresented_ = false;
	}
	std::vector<uint64_t> movingText;
	const auto top = menuSystem_.GetFrame().panelId;
	if (top) {
		for (const auto& entity : document->GetEntities()) {
			const SceneEntity* node = &entity;
			for (size_t depth = 0; node && depth <= document->GetEntities().size(); ++depth) {
				if (SceneEntityQuery::FindComponent(*node, "MenuPanel")) {
					if (node->id == top) movingText.push_back(entity.id);
					break;
				}
				node = document->FindEntity(node->parentId);
			}
		}
	}
	textMotionSystem_.Update(*document, uiDeltaTime, &movingText);
	// Flow文字とworld Poseは保持し、UIで変更された文字演出/色/cacheだけ同期する。
	textRenderSystem_.ClearPresentationOverrides();
	for (const auto& [id, p] : textMotionSystem_.GetPresentationOverrides())
		textRenderSystem_.SetPresentationOverride(id, p.positionOffset, p.rotationOffset, p.scaleMultiplier, p.opacityMultiplier);
	SyncMenuPresentation();
	objectSystem_.SyncSprites(document);
	uiRenderSystem_.UpdateWeaponHudText(*document, textRenderSystem_, weaponPickupView_.enabled ? &weaponPickupView_ : nullptr);
	const auto* root = document->FindEntity(gameFlowSystem_.DirectorEntityId());
	const auto* director = root ? SceneEntityQuery::FindEnabledComponent(*root, "GameFlowDirector") : nullptr;
	if (director && gameFlowSystem_.UsesMilestonePickups())
		uiRenderSystem_.UpdateMilestonePickupHudText(*document, textRenderSystem_, director->gameFlowRemainingTextEntityId, milestonePickupView_);
	textRenderSystem_.Sync(document, &statSystem_);
}

void RuntimeScene::UpdateTransitionHold()
{
	audioSystem_.SuspendPoseAudio();
	lastSpatialAudioSample_.reset();
	attackShake_ = {};
	ClearCombatFocus();
	enemyDirectionGuide_ = {};
	ClearLiveWeaponFx();
	enemySpawnerSystem_.SetDistributedView(std::nullopt);
	CancelWeaponPickup();
	ClearWeaponBreakEffects();
	runtimeEffectSystem_.ClearGroundWeaponMarkers();
	stateMachineSystem_.SuspendComboInput(true);
	ReleaseGuard();
	RefreshMovementBoundary(false);
	SceneDocument* document = GetSceneDocument();
	if (!document) {
		return;
	}
	// 次Sceneは開始Eventより前に描く。旧Sceneでは同じ同期で再生時計を保つ。
	objectSystem_.SyncModelsForTransition(document, physicsSystem_);
	objectSystem_.BuildBindings(*document, runtimeObjectBindings_);
	attachmentSystem_.Update(*document, objectSystem_, runtimeObjectBindings_);
	objectSystem_.SyncSprites(document);
	if (deathSystem_.IsDefeated()) cameraSystem_.HoldDeathCamera(camera_);
	else cameraSystem_.UpdateTransitionHold(*document, camera_, player_, runtimeObjectBindings_);
	lightingSystem_.Sync(document);
	environmentSystem_.Sync(document, runtimeObjectBindings_);
	// 新Sceneの管理文字は初回から隠し、旧Sceneの進行済み表示/演出時計は保持する。
	PrepareGameFlowTextOverrides(false);
	SyncMenuPresentation();
	textRenderSystem_.Sync(document, &statSystem_);
}

void RuntimeScene::UpdatePaused()
{
	audioSystem_.SuspendPoseAudio();
	lastSpatialAudioSample_.reset();
	milestoneUpgradeFlightPresented_ = false;
	milestoneUpgradeTerminalPresented_ = false;
	milestonePickupView_.canPickup = false;
	milestonePickupView_.nearestWorldPosition.reset();
	attackShake_ = {};
	ClearCombatFocus();
	enemyDirectionGuide_ = {};
	ClearWeaponSwapAfterimages();
	enemySpawnerSystem_.SetDistributedView(std::nullopt);
	UpdateWeaponSwapSlowClock(false);
	CancelWeaponPickup();
	stateMachineSystem_.SuspendComboInput(true);
	ReleaseGuard();
	const auto* source = GetSceneDocument();
	if (!source || (spawnFrame_.documentGeneration != 0 && spawnFrame_.documentGeneration != source->GetContentGeneration())) {
		enemySpawnerSystem_.Clear();
		spawnFrame_ = {};
		preparationDiagnostic_ = {};
		flowDiagnosticSerial_ = spawnerDiagnosticSerial_ = 0;
		objectSystem_.SetSpawnPresentationFrame({});
	}
	cameraSystem_.UpdatePaused(camera_, debugCamera_);
	// UI時計はprepassで凍結済み。参照と文字cacheだけ同期し、内容置換後の旧色を残さない。
	SyncMenuPresentation();
	PrepareGameFlowTextOverrides(false);
	const auto* context = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	if (source && gameFlowSystem_.UsesMilestonePickups()) {
		const auto* root = source->FindEntity(gameFlowSystem_.DirectorEntityId());
		const auto* director = root ? SceneEntityQuery::FindEnabledComponent(*root, "GameFlowDirector") : nullptr;
		if (director) uiRenderSystem_.UpdateMilestonePickupHudText(*source, textRenderSystem_,
			director->gameFlowRemainingTextEntityId, milestonePickupView_);
	}
	textRenderSystem_.Sync(GetSceneDocument(), context && context->IsEditing() ? nullptr : &statSystem_);
	RefreshMovementBoundary(context && context->IsEditing());
	SceneDocument* document = GetSceneDocument();
	lightingSystem_.Sync(document);
#if defined(_DEBUG) || defined(DEVELOPMENT)
	debugSystem_.DrawEditor(document, objectSystem_, true);
	monitorSystem_.DrawEditor(
		document,
		GetSceneViewCamera()
	);
	debugSystem_.AddDebugDraw(
		document,
		objectSystem_,
		cameraSystem_,
		camera_,
		true,
		false,
		true,
		runUpgradeSystem_.GetModifiers()
	);
#endif
}

void RuntimeScene::RefreshMovementBoundary(bool editing) {
	const auto* document = GetSceneDocument();
	effectRenderSystem_.SetMovementBoundary(document ? physicsSystem_.MovementBoundsFrame(*document, editing) : SceneMovementBoundsFrame{});
	const char* issue = document && !editing ? physicsSystem_.MovementBoundsIssue(*document) : nullptr;
	if (!issue) {
		movementBoundsReportedGeneration_ = 0;
		return;
	}
	const auto generation = document->GetContentGeneration();
	if (movementBoundsReportedGeneration_ == generation) return;
	movementBoundsReportedGeneration_ = generation;
	const auto* owner = document->FindEntityByName("Player");
	preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference, generation,
		owner ? owner->id : 0, ++preparationDiagnosticSerial_, issue};
}

void RuntimeScene::BeginRenderFrame(uint64_t serial) {
	// 入力更新は前回描画姿勢を参照済み。ここからは当該フレームの主ワールドだけが書き込む。
	weaponSelectionRenderCamera_ = nullptr;
	enemyDirectionGuide_.visible = false;
	drawnWeaponPickupPose_.reset();
	weaponSelectionRenderSerial_ = serial;
	effectRenderSystem_.BeginRenderFrame(serial);
}

void RuntimeScene::Draw()
{
	DrawWithCamera(GetSceneViewCamera());
}

Camera* RuntimeScene::GetRenderCamera() const
{
	auto* input = GetSceneViewCamera();
	return combatPresentationCamera_ && input == camera_ && sceneManager_ && !IsPreparedDestinationDraw() &&
		!sceneManager_->IsDrawingEditorUIView() && !sceneManager_->IsTransitionHeld() && !sceneManager_->IsGamePaused() &&
		!deathSystem_.IsDefeated() && !replayGameFrameReady_ ? combatPresentationCamera_ : input;
}

void RuntimeScene::DrawWithCamera(Camera* viewCamera)
{
	DrawSceneView(viewCamera ? viewCamera : GetSceneViewCamera(), 0, true);
}

void RuntimeScene::DrawEnvironment(Camera* viewCamera)
{
	ApplyRenderCamera(viewCamera ? viewCamera : GetSceneViewCamera());
	environmentSystem_.DrawSkybox();
}

void RuntimeScene::BindLighting()
{
	if (progressiveEdit_ && !progressiveEditLighting_) return;
	lightingSystem_.Bind();
}

void RuntimeScene::DrawSceneContent(Camera* viewCamera)
{
	viewCamera = viewCamera ? viewCamera : GetSceneViewCamera();
	PrepareSceneContent(viewCamera);
	BindLighting();
	DrawPreparedSceneContentForView(viewCamera, 0, true);
}

void RuntimeScene::PrepareSceneContent(Camera* viewCamera)
{
	ApplyRenderCamera(viewCamera ? viewCamera : GetSceneViewCamera());
	objectSystem_.PrepareModelDraw();
}

void RuntimeScene::DrawPreparedSceneContent(
	Camera* viewCamera, SceneRenderTarget* mainTarget, uint64_t afterimageRenderSerial, bool captureWeaponSelection,
	const SceneLiveWeaponTrailDraw* weaponTrails)
{
	DrawPreparedSceneContentForView(
		viewCamera ? viewCamera : GetSceneViewCamera(),
		0,
		true,
		mainTarget,
		afterimageRenderSerial,
		captureWeaponSelection,
		weaponTrails
	);
}

const std::vector<RaymarchVolumeDrawItem>* RuntimeScene::GetLiveRaymarchVolumes() const {
	const auto* context = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	if (progressiveEdit_ || IsPreparedDestinationDraw() || (context && context->IsEditing()) || replayGameFrameReady_) return nullptr;
	return &runtimeEffectSystem_.RaymarchVolumes();
}

void RuntimeScene::DrawForegroundEffects()
{
	DrawForegroundEffectsWithCamera(GetSceneViewCamera());
}

void RuntimeScene::DrawForegroundEffectsWithCamera(Camera* viewCamera)
{
	if (progressiveEdit_) return;
	viewCamera = viewCamera ? viewCamera : GetSceneViewCamera();
	ApplyRenderCamera(viewCamera);
	effectRenderSystem_.DrawForegroundPass(
		GetSceneDocument(),
		viewCamera,
		0,
		environmentSystem_,
		objectSystem_,
		!(sceneManager_ && sceneManager_->IsTransitionHeld()), !IsPreparedDestinationDraw(), GetSceneInstanceId()
	);
}

const SceneUIEditorView* RuntimeScene::GetEditorUIView() const {
	// 同じSceneアセットの別Instanceへ編集表示を渡さない。未所属の無効IDも拒否する。
	const SceneInstanceId instanceId = GetSceneInstanceId();
	return sceneManager_ && instanceId != kInvalidSceneInstanceId &&
		instanceId == sceneManager_->GetActiveSceneInstanceId() ? sceneManager_->GetEditorUIView() : nullptr;
}

void RuntimeScene::DrawEditorUI(const SceneUIEditorView& view, const char* renderSpace) {
	const auto* source = GetSceneDocument();
	if (!source || !GetEditorUIView() || !view.Matches(*source)) return;
	SceneDocument display = *source;
	view.PrepareDisplay(display);
	uiRenderSystem_.Draw(display, objectSystem_, textRenderSystem_, renderSpace, 0, &view);
}

bool RuntimeScene::HasMenuOverlay() const {
	// 公開済みInstance IDでActiveを照合する。Editorの一時表示経路とは混在させない。
	if (!sceneManager_ || GetSceneInstanceId() == kInvalidSceneInstanceId ||
		GetSceneInstanceId() != sceneManager_->GetActiveSceneInstanceId()) return false;
	const auto* context = sceneManager_->GetExecutionContext();
	if (context && context->IsEditing()) return false;
	const auto* document = GetSceneDocument();
	return document && menuSystem_.Matches(*document, GetSceneInstanceId()) && uiRenderSystem_.HasMenu(*document, menuSystem_.GetFrame());
}

void RuntimeScene::DrawMenuOverlay(const SceneUpgradeToken* presentedUpgrade, const std::function<void()>& compositeUpgrade) {
	if (!HasMenuOverlay()) return;
	const auto& document = *GetSceneDocument();
	const auto& frame = menuSystem_.GetFrame();
	const auto view = GetMilestoneUpgradePresentation();
	SceneUpgradeToken drawableToken;
	float progress = 0.0f;
	bool isUpgradeSelection = false;
	TryGetMilestoneUpgradeFlightToken(drawableToken, progress, isUpgradeSelection);
	const uint64_t selectedUpgradeItemId = frame.panelId == runUpgradeSystem_.SelectionPanel() && frame.openSerial &&
		!runUpgradeSystem_.Committed() ? runUpgradeSystem_.SelectedItemId() : 0;
	const float selectionSeconds = selectedUpgradeItemId && selectedUpgradeItemId == upgradeSparkleSelectedItemId_ &&
		frame.openSerial == upgradeSparkleOpenSerial_ ? upgradeSparkleElapsed_ : 0.0f;
	if (isUpgradeSelection && presentedUpgrade && *presentedUpgrade == drawableToken && compositeUpgrade) {
		uiRenderSystem_.DrawMenu(document, objectSystem_, textRenderSystem_, frame, view.panelId, compositeUpgrade,
			selectionSeconds, selectedUpgradeItemId);
		return;
	}
	uiRenderSystem_.DrawMenu(document, objectSystem_, textRenderSystem_, frame);
	if (selectedUpgradeItemId)
		uiRenderSystem_.DrawUpgradeSelectionSparkles(document, frame, selectionSeconds, false, selectedUpgradeItemId);
}

bool RuntimeScene::HasScreenOverlay() const
{
	const SceneDocument* document = GetSceneDocument();
	return document && (textRenderSystem_.HasScreenOverlay(*document) || uiRenderSystem_.HasScreenOverlay(*document));
}

bool RuntimeScene::HasWeaponSelectionAura() const {
	const auto* document = GetSceneDocument();
	return weaponSelectionRenderCamera_ && weaponSelectionRenderSerial_ && weaponSelectionReady_ &&
		document && CanPresentWeaponSelection(*document) && drawnWeaponPickupPose_ &&
		drawnWeaponPickupPose_->document == document &&
		drawnWeaponPickupPose_->generation == document->GetContentGeneration() &&
		drawnWeaponPickupPose_->weapon == weaponPickupView_.candidateId;
}

void RuntimeScene::DrawWeaponSelectionAura() {
	if (!HasWeaponSelectionAura()) return;
	const auto* candidate = GetSceneDocument()->FindEntity(drawnWeaponPickupPose_->weapon);
	const auto* mesh = candidate ? SceneEntityQuery::FindEnabledComponent(*candidate, "MeshRenderer") : nullptr;
	const auto* model = mesh ? ModelManager::GetInstance()->FindModel(mesh->modelPath) : nullptr;
	Vector3 low{}, high{};
	if (model && model->GetLocalBounds(low, high)) {
		runtimeEffectSystem_.DrawWeaponSelectionAuraToDisplay(drawnWeaponPickupPose_->world,
			Math::Multiply(Math::Add(low, high), 0.5f), weaponSelectionRenderCamera_, weaponSelectionRenderSerial_);
	}
}

bool RuntimeScene::TryGetAttackShakeOffset(Vector2& offset) const {
	const auto* document = GetSceneDocument();
	const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
	if (!document || !sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId() ||
		(execution && !execution->IsPlaying()) || gamePauseSystem_.IsPaused() || gameFlowSystem_.IsAwaitingUpgrade() ||
		deathSystem_.IsDefeated() || replayGameFrameReady_ || attackShake_.generation != document->GetContentGeneration() ||
		attackShake_.elapsed >= attackShake_.duration) return false;
	const float progress = attackShake_.elapsed / attackShake_.duration;
	const float strength = attackShake_.strength * (1.0f - progress) * (1.0f - progress);
	const float angle = 12.5663706f * progress; // 尺全体で二周期。初回の接地フレームから変位を出す。
	offset = {std::cos(angle) * strength, std::sin(angle) * strength};
	return true;
}

std::optional<SceneHealthHudView> RuntimeScene::BuildHealthHudView(const SceneDocument& document) const {
	if (cameraPreferences_.Values().hpDisplayMode != HpDisplayMode::Battery) return std::nullopt;
	const auto* player = document.FindEntityByName("Player");
	float current = 0.0f, maximum = 0.0f;
	if (!player || !SceneEntityQuery::FindEnabledComponent(*player, "PlayerBehavior") ||
		!statSystem_.TryGet(player->id, "hp", current, nullptr, &maximum) ||
		!std::isfinite(current) || !std::isfinite(maximum) || maximum <= 0.0f) return std::nullopt;
	std::optional<SceneHealthHudView> result;
	for (const auto& entity : document.GetEntities()) {
		const auto* binding = SceneEntityQuery::FindEnabledComponent(entity, "StatTextDisplay");
		if (!binding || binding->statTextStatId != "hp" ||
			!SceneEntityQuery::FindEnabledComponent(entity, "TextRenderer")) continue;
		if (binding->statTextStatsEntityId) {
			if (binding->statTextStatsEntityId != player->id) continue;
		} else if (binding->statTextStatsEntityName.empty()) {
			if (entity.id != player->id) continue;
		} else if (binding->statTextStatsEntityName != player->name ||
			std::count_if(document.GetEntities().begin(), document.GetEntities().end(), [&](const auto& candidate) {
				return candidate.name == player->name;
			}) != 1) continue;
		SceneUILayout::Layout layout;
		if (!SceneUILayout::Resolve(document, entity.id, layout) || !layout.visible || layout.renderSpace != "ScreenOverlay") continue;
		// 同じHPへの表示先が複数あるSceneでは、置換する枠を推測せず従来の数値を描く。
		if (result) return std::nullopt;
		result = SceneHealthHudView{entity.id, current, maximum};
	}
	return result;
}

void RuntimeScene::DrawScreenOverlay(uint32_t width, uint32_t height, float worldScale, const Vector2& worldClipOffset)
{
	SceneDocument* document = GetSceneDocument();
	if (document) {
		const bool editorView = sceneManager_ && sceneManager_->IsDrawingEditorUIView();
		const auto* execution = sceneManager_ ? sceneManager_->GetExecutionContext() : nullptr;
		const bool liveHud = !editorView && (!execution || execution->IsPlaying()) &&
			!IsPreparedDestinationDraw() && !replayGameFrameReady_;
		const auto upgradeView = liveHud ? GetMilestoneUpgradePresentation() : SceneMilestoneUpgradePresentation{};
		const float hudOpacity = upgradeView.hudOpacity;
		const bool showMilestoneHud = liveHud && !gamePauseSystem_.IsPaused() &&
			!deathSystem_.IsDefeated() && milestonePickupView_.enabled &&
			milestonePickupView_.sceneInstanceId == GetSceneInstanceId() &&
			milestonePickupView_.documentGeneration == document->GetContentGeneration();
		const bool hideCombatHud = upgradeView.phase == SceneMilestoneUpgradePresentation::Phase::Flying;
		const auto& enemyGuide = hideCombatHud ? milestoneUpgradeEnemyGuide_ : enemyDirectionGuide_;
		const auto* target = !editorView && enemyGuide.visible && weaponSelectionRenderCamera_ &&
			(hideCombatHud || CanShowEnemyDirectionGuide(*document)) ? objectSystem_.FindModelRuntime(enemyGuide.targetId) : nullptr;
		const bool showEnemyGuide = target && target->replayIncarnation == enemyGuide.targetIncarnation;
		std::vector<Matrix4x4> hudQuads;
		auto* collectHud = (showEnemyGuide || (showMilestoneHud && milestonePickupView_.nearestWorldPosition)) ? &hudQuads : nullptr;
		textRenderSystem_.DrawScreenOverlay(*document, width, height, editorView, collectHud, hudOpacity);
		if (const auto* view = editorView ? GetEditorUIView() : nullptr) DrawEditorUI(*view, "ScreenOverlay");
		else {
			const auto* weaponHud = (!execution || execution->IsPlaying()) && weaponPickupView_.enabled && !deathSystem_.IsDefeated() &&
				weaponPickupView_.sceneInstanceId == GetSceneInstanceId() &&
				weaponPickupView_.documentGeneration == document->GetContentGeneration() ? &weaponPickupView_ : nullptr;
			if (weaponHud && width && height) weaponPickupViewportAspect_ = double(width) / height;
			const bool showSelection = weaponHud && weaponSelectionRenderCamera_ && weaponSelectionReady_ &&
				CanPresentWeaponSelection(*document);
			const auto* hudCamera = weaponSelectionRenderCamera_ ? weaponSelectionRenderCamera_ : camera_;
			const auto healthHud = liveHud ? BuildHealthHudView(*document) : std::nullopt;
			std::optional<SceneMilestoneKillMeterView> killMeter;
			if (const auto progress = gameFlowSystem_.GetMilestoneHudProgress(); liveHud && progress && !deathSystem_.IsDefeated()) {
				const auto* owner = document->FindEntity(gameFlowSystem_.DirectorEntityId());
				const auto* director = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "GameFlowDirector") : nullptr;
				if (director && director->gameFlowPhaseTextEntityId) killMeter = SceneMilestoneKillMeterView{
					director->gameFlowPhaseTextEntityId, progress->total, progress->remaining, progress->majorStep};
			}
			uiRenderSystem_.Draw(*document, objectSystem_, textRenderSystem_, "ScreenOverlay", 0, nullptr,
				weaponHud, showSelection ? &weaponSelectionRenderCamera_->GetViewProjectionMatrix() : nullptr,
				weaponHud ? &weaponHud->directionGuide : nullptr,
				weaponHud && hudCamera ? &hudCamera->GetWorldMatrix() : nullptr, width, height,
				showSelection ? &runtimeEffectSystem_.GetWeaponSelectionAuraDraw() : nullptr, weaponSelectionRenderSerial_,
				collectHud, worldScale, worldClipOffset, hudOpacity, healthHud ? &*healthHud : nullptr,
				killMeter ? &*killMeter : nullptr);
			if (hudCamera && showMilestoneHud)
				uiRenderSystem_.DrawMilestonePickupHud(*document, milestonePickupView_, hudCamera->GetViewProjectionMatrix(),
					width, height, hudQuads, worldScale, worldClipOffset, hudOpacity);
			if (showEnemyGuide) {
				uiRenderSystem_.DrawEnemyDirectionGuide(*document, enemyGuide,
					weaponSelectionRenderCamera_->GetWorldMatrix(), width, height, hudQuads, hudOpacity);
			}
		}
	}
}

void RuntimeScene::DrawOffscreenViews()
{
	SceneDocument* document = GetSceneDocument();
	if (progressiveEdit_) {
		if (!progressiveEditMonitorStarted_ || !document) return;
		std::vector<SceneRuntimeObjectBinding> bindings;
		objectSystem_.BuildBindings(*document, bindings);
		monitorSystem_.DrawOffscreen(document, bindings, cameraSystem_,
			[this](Camera* monitorCamera, uint64_t skipEntityId) {
				DrawSceneView(monitorCamera, skipEntityId, false);
			}, true);
		ApplyRenderCamera(GetSceneViewCamera());
		return;
	}
	monitorSystem_.DrawOffscreen(
		document,
		runtimeObjectBindings_,
		cameraSystem_,
		[this](Camera* monitorCamera, uint64_t skipEntityId) {
			DrawSceneView(monitorCamera, skipEntityId, false);
		}
	);
	if (document) {
		// Monitor描画が差し替えたCameraを、通常Scene View用へ戻す。
		ApplyRenderCamera(GetSceneViewCamera());
	}
}

void RuntimeScene::DrawShadow()
{
	std::vector<Object3d*> shadowCasters;
	CollectShadowCasters(shadowCasters);
	RenderShadowCasters(shadowCasters);
}

void RuntimeScene::CollectShadowCasters(
	std::vector<Object3d*>& shadowCasters
) {
	if (progressiveEdit_ && !progressiveEditLighting_) return;
	// 最初の描画がShadowでも、Attachment後の出現倍率を定数へ反映する。
	ApplyRenderCamera(GetSceneViewCamera());
	const bool hidePlayerModel = ShouldHidePlayerModelForCamera(camera_);
	SceneDocument* document = GetSceneDocument();
	if (document) {
		const auto first = shadowCasters.size();
		objectSystem_.CollectShadowCasters(
			*document,
			hidePlayerModel,
			shadowCasters
		);
		if (fractureDocument_ == document && fractureGeneration_ == document->GetContentGeneration()) {
			for (const auto id : hiddenFractureModels_) {
				const auto* source = objectSystem_.FindObject(id);
				shadowCasters.erase(std::remove(shadowCasters.begin() + first, shadowCasters.end(), source),
					shadowCasters.end());
			}
		}
	}
}

void RuntimeScene::RenderShadowCasters(
	const std::vector<Object3d*>& shadowCasters
) {
	if (progressiveEdit_ && !progressiveEditLighting_) return;
	lightingSystem_.RenderShadows(shadowCasters);
}

void RuntimeScene::Finalize()
{
	ClearMilestonePickups(GetSceneDocument());
	if (auto* document = GetSceneDocument()) SyncMilestonePickupObjects(*document, false);
	ParticleManager::GetInstance()->ClearWeaponBreakBursts({GetSceneInstanceId(), 0});
	ClearCombatFocus();
	enemyDirectionCandidates_.clear();
	nearbyCombatEnemyCount_ = 0;
	enemyDirectionGuide_ = {};
	ClearLiveWeaponFx();
	weaponTrailEffects_.clear();
	ClearLocomotion();
	ClearWeaponBreakEffects();
	groundWeaponSpawns_.clear();
	weaponPickupView_ = {};
	pendingWeaponBreak_.reset();
	CancelWeaponPickup();
	ReleaseGuard();
	guard_ = {};
	runtimeEffectSystem_.ResetParticleComponents();
	particleMovementOwners_.clear();
	runUpgradeSystem_.Clear();
	PrepareReplayForFinalize();
	pendingRestartSceneInstanceId_ = kInvalidSceneInstanceId;
	gameFlowTextDocumentGeneration_ = 0;
	spawnFrame_ = {};
	preparationDiagnostic_ = {};
	flowDiagnosticSerial_ = spawnerDiagnosticSerial_ = 0;
	gameplayObjectBindings_.clear();
	objectSystem_.SetSpawnPresentationFrame({});
	enemySpawnerSystem_.Clear();
	// 非所有参照を持つSystemから解除し、最後にObjectとCameraを破棄する。
	monitorSystem_.Finalize(&runtimeObjectBindings_);
	agentSystem_.Clear();
	attachmentSystem_.Clear(&objectSystem_);
	combatSystem_.Clear();
	hitReactionSystem_.Clear();
	hitStopSystem_.Clear();
	enemySystem_.Clear();
	eventSystem_.Clear();
	textMotionSystem_.Clear();
	gameFlowSystem_.Clear();
	audioSystem_.Clear();
	postProcessProfileSystem_.Reset();
	stateMachineSystem_.Clear();
	attackRunnerSystem_.Clear(GetSceneDocument());
	physicsSystem_.Clear();
	prefabAnimationSystem_.Clear(GetSceneDocument());
	pendingPresentationRequests_.clear();
	pendingPresentationDocumentGeneration_ = 0;
	projectileSystem_.Clear();
	statSystem_.Clear();
	deathSystem_.Clear(); ClearDeathWorldContinuation(); pendingDeathActions_.clear(); pendingDeathGeneration_ = 0; deathTextEntities_.clear(); deathTransformEntities_.clear(); heldDeathFlow_ = {};
	healthSystem_.Clear();

	if (player_) {
		player_->Finalize();
		delete player_;
		player_ = nullptr;
	}

	runtimeObjectBindings_.clear();
	ClearUiRuntime();
	uiGameplayInputBlocked_ = false;
	textRenderSystem_.Finalize();
	objectSystem_.Finalize();

	particleSystem_.Finalize();
	lightingSystem_.Finalize();
	effectRenderSystem_.Finalize();
	environmentSystem_.Finalize();
	cameraSystem_.Reset();

	delete camera_;
	camera_ = nullptr;

	delete debugCamera_;
	debugCamera_ = nullptr;
}

void RuntimeScene::PrepareForSceneTransition()
{
	ClearMilestonePickups(GetSceneDocument());
	attackShake_ = {};
	ClearCombatFocus();
	enemyDirectionGuide_ = {};
	weaponSelectionReady_ = false;
	runtimeEffectSystem_.ClearWeaponSelectionAura();
	runUpgradeSystem_.Clear();
	prefabAnimationSystem_.Clear(GetSceneDocument());
	pendingPresentationRequests_.clear();
	pendingPresentationDocumentGeneration_ = 0;
	textMotionSystem_.Clear();
	gameFlowSystem_.Clear();
	SceneExecutionContext* executionContext = sceneManager_
		? sceneManager_->GetExecutionContext()
		: nullptr;
	if (!executionContext || executionContext->IsPlaying()) {
		audioSystem_.PrepareForSceneTransition();
	}
}

void RuntimeScene::FailDeathReplay(const SceneDeathStarted& pulse, const std::string& issue) {
    replayGameFrameReady_ = false;
    replayRender_.Cancel(); // Draw中でも即解放しない。次の安全境界で返却。
	SceneDeathReplayStatus status;
	if (deathReplaySystem_.TryGetStatus(pulse.owner, status) && status.phase == SceneDeathReplayPhase::Failed) return;
	if (replayHistory_.Status().phase == SceneReplayHistoryPhase::Recording ||
		replayHistory_.Status().phase == SceneReplayHistoryPhase::Sealed) replayHistory_.Fail(issue.c_str());
	replayBeginPending_ = replayFinalPending_ = false;
	deathReplayStarted_ = pulse;
	deathReplaySystem_.FailStart(pulse, issue);
	deathWorldClock_.Freeze();
	preparationDiagnostic_ = { ScenePreparationDiagnosticCode::InvalidReference, pulse.generation,
		pulse.owner, ++preparationDiagnosticSerial_, issue };
	Logger::Log(issue + "\n");
}

void RuntimeScene::DispatchDeaths(SceneDocument& document) {
	const auto pulses = deathSystem_.ConsumeStarted();
	for (const auto& pulse : pulses) {
		if (pulse.instance == GetSceneInstanceId() && pulse.generation == document.GetContentGeneration()) {
			runtimeEffectSystem_.SpawnDeathParticles(document, pulse.owner);
		}
	}
	// 同時死亡は最初の全体敗北だけを採用。別ownerの設定を流用しない。
	const SceneDeathStarted* first = nullptr;
	for (const auto& pulse : pulses) if (pulse.wholeScene && (!first || pulse.serial < first->serial)) first = &pulse;
	if (first && deathWorldClock_.Phase() == SceneDeathWorldPhase::Normal) {
		const auto* owner = document.FindEntity(first->owner);
		const auto* replay = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "DeathReplay") : nullptr;
		if (replay) {
			const auto* response = SceneEntityQuery::FindEnabledComponent(*owner, "DeathResponse");
			const auto* health = SceneEntityQuery::FindEnabledComponent(*owner, "Health");
			const SceneEntity* statsOwner = nullptr;
			if (health) {
				if (health->healthStatsEntityId) statsOwner = document.FindEntity(health->healthStatsEntityId);
				else if (health->healthStatsEntityName.empty()) statsOwner = owner;
				else for (const auto& e : document.GetEntities()) if (e.name == health->healthStatsEntityName) {
					if (statsOwner) { statsOwner = nullptr; break; }
					statsOwner = &e;
				}
			}
			const auto* stats = statsOwner ? SceneEntityQuery::FindEnabledComponent(*statsOwner, "StatSet") : nullptr;
			const bool sourceValid = response && health && stats && statsOwner->id == first->stats &&
				std::any_of(stats->stats.begin(), stats->stats.end(), [&](const auto& s) {
					return s.id == health->healthStatId && s.minValue == 0 &&
						std::isfinite(s.maxValue) && s.maxValue > 0 && std::isfinite(s.initialValue) && s.initialValue > 0;
				}) &&
				std::any_of(stats->flags.begin(), stats->flags.end(), [&](const auto& f) { return f.id == response->deathResponseFlagId && !f.initialValue; });
			size_t activeCount = 0, ownCount = 0;
			for (const auto& e : document.GetEntities()) for (const auto& c : e.components) if (c.type == "DeathReplay") {
				if (e.id == owner->id) ++ownCount;
				if (c.enabled && SceneEntityQuery::IsEntityActiveInHierarchy(document, e)) ++activeCount;
			}
			if (!sceneManager_ || sceneManager_->GetActiveSceneInstanceId() != GetSceneInstanceId()) {
				FailDeathReplay(*first, "DeathResponse:ReplayInactiveScene");
			} else if (ownCount != 1 || activeCount != 1 || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *owner) ||
				!sourceValid || response->deathResponseScope != "Scene" ||
				!std::isfinite(replay->deathReplaySlowScale) || replay->deathReplaySlowScale <= 0 || replay->deathReplaySlowScale > 1 ||
				!std::isfinite(replay->deathReplaySlowDuration) || replay->deathReplaySlowDuration <= 0) {
				FailDeathReplay(*first, "DeathResponse:ReplayInvalidSettings");
			} else if (BeginDeathWorldContinuation(*first, replay->deathReplaySlowScale, replay->deathReplaySlowDuration)) {
				deathReplayStarted_ = *first;
				deathReplaySystem_.AcceptStart(*first, replay->deathReplaySlowDuration);
				if (replay->deathReplayEnabled) {
					if (replayHistory_.Start({first->instance, first->generation, first->owner, first->serial},
						replay->deathReplayCaptureHz, replay->deathReplayHistoryBudgetMiB)) {
						replayBeginPending_ = true;
						replayInterval_ = 1.0 / replay->deathReplayCaptureHz;
					} else FailDeathReplay(*first, replayHistory_.Status().diagnostic);
				}
			} else {
				SceneDeathReplayStatus status;
				if (!deathReplaySystem_.TryGetStatus(first->owner, status)) FailDeathReplay(*first, "DeathResponse:ReplayStartFailed");
			}
		}
		if (deathWorldClock_.Phase() == SceneDeathWorldPhase::Normal) deathWorldClock_.Freeze();
	}
	for (const auto& p : pulses) deathSystem_.SetStatus(p.owner, 1);
	const auto actions = eventSystem_.EvaluateDeaths(document, pulses);
	for (const auto& a : actions) { deathSystem_.SetStatus(a.owner, 2); pendingDeathActions_.push_back(a); }
	if (!actions.empty()) pendingDeathGeneration_ = document.GetContentGeneration();
	ApplyDeathActions(document, false);
}
void RuntimeScene::ApplyDeathActions(SceneDocument& document, bool transformOnly) {
	if (pendingDeathGeneration_ != document.GetContentGeneration()) {
		pendingDeathActions_.clear(); pendingDeathGeneration_ = 0; return;
	}
	for (auto it = pendingDeathActions_.begin(); it != pendingDeathActions_.end();) {
		const auto& action = it->action;
		if ((action.type == "PlayPresentationClip") != transformOnly) { ++it; continue; }
		const auto* source = document.FindEntity(it->owner);
		const SceneEntity* target = action.targetEntityId ? document.FindEntity(action.targetEntityId) : nullptr;
		if (!action.targetEntityId && !action.targetEntityName.empty()) {
			for (const auto& e : document.GetEntities()) if (e.name == action.targetEntityName) {
				if (target) { target = nullptr; break; } target = &e;
			}
		}
		bool accepted = false;
		if (source && SceneEntityQuery::FindEnabledComponent(*source, "DeathResponse") && target) {
			if (action.type == "PlayAudio") accepted = audioSystem_.ApplyRequests(document, {{SceneAudioRequestType::Play, target->id}});
			else if (action.type == "PlayTextMotion") { accepted = textMotionSystem_.Play(document, target->id, action.textMotionClipId); if (accepted) deathTextEntities_.insert(target->id); }
			else if (action.type == "PlayPresentationClip") {
				auto blocked = enemySpawnerSystem_.BuildPresentationFrame(document, !deathSystem_.IsDefeated()).blockedEntityIds;
				// Frozen後もWorld姿勢の所有を維持し、別の演出による書込みを拒否する。
				if (deathWorldInstance_) blocked.insert(deathWorldParticipants_.begin(), deathWorldParticipants_.end());
				accepted = prefabAnimationSystem_.PlayPresentation(document, target->id, action.presentationClipName, blocked);
			}
			if (accepted && action.type == "PlayPresentationClip") deathTransformEntities_.insert(target->id);
		}
		if (!accepted) {
			deathSystem_.SetStatus(it->owner, 4);
			preparationDiagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference, document.GetContentGeneration(),
				it->owner, ++preparationDiagnosticSerial_, "DeathResponse:StartFailed " + action.type + " " + std::to_string(action.targetEntityId)};
		} else if (deathSystem_.Status(it->owner) != 4) deathSystem_.SetStatus(it->owner, 3);
		it = pendingDeathActions_.erase(it);
	}
	for (const auto& a : pendingDeathActions_) if (deathSystem_.Status(a.owner) != 4) deathSystem_.SetStatus(a.owner, 2);
}

void RuntimeScene::ClearDeathWorldContinuation() {
    playerHitStun_ = {};
    ambushSiteGeneration_ = 0;
    ambushVisit_.reset();
    replayCompletion_={}; replayMenuSource_={}; replayMenuDrawToken_={};
    replayMenuPresented_=false; replayPresentationAllowed_=false;
    replayGameFrameReady_ = false; replayGameFrame_ = {}; replayViews_.clear();
    replayRender_.Cancel();
    replayRender_.ReleaseAtSafeBoundary(); // 使用中なら完了通知まで資源だけ保持。
	deathReplaySystem_.Clear(); deathReplayStarted_ = {};
	replayHistory_.Clear(); replayOwnerBasis_ = {};
	replayRealSeconds_ = replayNextDue_ = replayInterval_ = 0;
	replayCapturedUpdate_ = replayCapturedDraw_ = 0;
	replayBeginPending_ = replayFinalPending_ = false;
	cameraSystem_.ClearDeathContinuation();
	deathWorldClock_.Clear();
	deathWorldElapsedSeconds_ = 0.0;
	deathWorldInstance_ = deathWorldGeneration_ = 0;
	deathWorldParticipants_.clear(); deathWorldBaseVelocities_.clear();
	attackRunnerSystem_.ClearDeathContinuation();
	hitReactionSystem_.ClearDeathContinuation();
	prefabAnimationSystem_.ClearDeathContinuation();
	objectSystem_.ClearDeathContinuation();
}

bool RuntimeScene::BeginDeathWorldContinuation(const SceneDeathStarted& started, float scale, float duration) {
	auto* document = GetSceneDocument();
	if (!document || !started.wholeScene || !deathSystem_.IsDefeated() ||
		started.instance != GetSceneInstanceId() || started.generation != document->GetContentGeneration() ||
		!document->FindEntity(started.owner) || deathWorldClock_.Phase() != SceneDeathWorldPhase::Normal ||
		!std::isfinite(scale) || scale <= 0.0f || scale > 1.0f || !std::isfinite(duration) || duration <= 0.0f) return false;
	const auto preparation = enemySpawnerSystem_.BuildPresentationFrame(*document, heldDeathFlow_.gameplayAllowed);
	std::unordered_set<uint64_t> participants;
	std::unordered_map<uint64_t, Vector3> velocities;
	for (const auto& entity : document->GetEntities()) {
		if (!SceneEntityQuery::IsEntityActiveInHierarchy(*document, entity) || preparation.blockedEntityIds.contains(entity.id) ||
			deathSystem_.TargetBlocked().contains(entity.id)) continue;
		if (SceneEntityQuery::HasComponent(entity, "PlayerBehavior") && SceneEntityQuery::FindEnabledComponent(entity, "Projectile")) return false;
		// 非有限の姿勢/移動設定を、状態を変更する前に拒否する。
		if (attackRunnerSystem_.IsRunning(entity.id) &&
			(!std::isfinite(attackRunnerSystem_.GetDuration(entity.id)) || !std::isfinite(attackRunnerSystem_.GetTime(entity.id)))) return false;
		if (const auto* attacks = SceneEntityQuery::FindEnabledComponent(entity, "AttackSet")) {
			for (const auto& definition : attacks->attackDefinitions) {
				if (!std::isfinite(definition.windup) || !std::isfinite(definition.activeTime) || !std::isfinite(definition.recovery) ||
					!std::isfinite(definition.forwardDistance) || !std::isfinite(definition.sideDistance) || !std::isfinite(definition.facingRotateAngle) ||
					!std::isfinite(definition.windup + definition.activeTime + definition.recovery)) return false;
				// 対応easingの最大傾きは3。XZ速度がfloatで表現可能な範囲を確認する。
				const double maxSpeed = 3.0 * (std::abs(static_cast<double>(definition.forwardDistance)) +
					std::abs(static_cast<double>(definition.sideDistance))) / (std::max)(static_cast<double>(definition.activeTime), 0.0001);
				if (maxSpeed > (std::numeric_limits<float>::max)()) return false;
			}
		}
		participants.insert(entity.id);
	}
	if (prefabAnimationSystem_.HasPresentationTargetsIn(participants)) {
		FailDeathReplay(started, "DeathResponse:ReplayTransformConflict");
		return false;
	}
	std::vector<SceneRuntimeObjectBinding> bindings;
	objectSystem_.BuildBindings(*document, bindings);
	for (auto& binding : bindings) {
		if (!participants.contains(binding.entityId)) continue;
		if (player_ && binding.entity == document->FindEntityByName("Player")) binding.body = &player_->GetPhysicsBody();
		if (binding.body) {
			const auto& v = binding.body->velocity;
			if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
			velocities.emplace(binding.entityId, v);
		}
	}
	if (!deathWorldClock_.Begin(started.instance, started.generation, started.owner, started.serial, scale, duration)) return false;
	deathWorldElapsedSeconds_ = 0.0;
	deathWorldInstance_ = started.instance; deathWorldGeneration_ = started.generation;
	deathWorldParticipants_ = std::move(participants); deathWorldBaseVelocities_ = std::move(velocities);
	attackRunnerSystem_.BeginDeathContinuation(*document, bindings, deathWorldParticipants_);
	hitReactionSystem_.BeginDeathContinuation(deathWorldParticipants_);
	prefabAnimationSystem_.BeginDeathContinuation(*document, deathWorldParticipants_, attackRunnerSystem_.DeathAnimationTargets());
	objectSystem_.BeginDeathContinuation(deathWorldParticipants_, attackRunnerSystem_.DeathAnimationTargets());
	cameraSystem_.BeginDeathContinuation(*document);
	return true;
}

void RuntimeScene::NotifyReplayGpuCompleted() { replayRender_.NotifyGpuCompleted(); }
void RuntimeScene::PrepareReplayForFinalize() {
    replayRender_.Cancel();
    if (replayRender_.HasPendingGpuUse()) {
        // 通常はGame末尾で完了済み。例外的な破棄だけ、元Asset解放より先にdrainする。
        Object3dCommon::GetInstance()->GetDxCommon()->ExecuteCommandListAndWait();
        replayRender_.NotifyGpuCompleted();
    }
    replayRender_.ReleaseAtSafeBoundary();
}

void RuntimeScene::AdvanceReplayPresentation(float delta, bool allowed) {
    replayPresentationAllowed_ = allowed;
    deathReplaySystem_.AdvanceReplay(delta, allowed);
}
bool RuntimeScene::PrepareReplayGameFrame(uint64_t drawSerial, float aspect, SceneReplayGameFrame& out) {
    replayGameFrameReady_ = false;
    if (!replayRender_.IsPrepared() || replayHistory_.Status().phase != SceneReplayHistoryPhase::Sealed) return false;
    const auto* document = GetSceneDocument();
    const auto& identity = replayHistory_.Identity();
    if (!document || identity.instance != GetSceneInstanceId() || identity.generation != document->GetContentGeneration()) {
        FailDeathReplay(deathReplayStarted_, "DeathResponse:HistoryIdentity"); return false;
    }
    try {
        if (!deathReplaySystem_.IsReplaying()) {
            const auto* owner = document->FindEntity(identity.owner);
            const auto* settings = owner ? SceneEntityQuery::FindEnabledComponent(*owner,"DeathReplay") : nullptr;
            if (!settings || settings->deathReplayViews.size()!=3 ||
                !std::all_of(settings->deathReplayViews.begin(),settings->deathReplayViews.end(),IsValidReplayView)) {
                FailDeathReplay(deathReplayStarted_, "DeathResponse:ReplayViewSettings"); return false;
            }
            replayViews_ = settings->deathReplayViews;
            // 全cutの構図を開始前に検証し、B/C到達時の設定エラーを先送りしない。
            for (size_t cut=0;cut<replayViews_.size();++cut) {
                const auto& view=replayViews_[cut];
                Camera camera;
                const auto& basis=replayRender_.OriginBasis();
                const auto& origin=replayRender_.OriginBounds(); const auto& clip=replayRender_.ClipBounds();
                if (!origin.valid || !clip.valid || !ResolveReplayCamera(view,basis.world,basis.cameraWorld,
                    origin.min,origin.max,clip.min,clip.max,aspect,camera)) {
                    FailDeathReplay(deathReplayStarted_, "DeathResponse:ReplayCamera"); return false;
                }
                replayCameras_[cut]=camera;
            }
            const auto& history = replayHistory_.Status();
            if (!deathReplaySystem_.BeginReplay(history.realSeconds,history.sampleCount,settings->deathReplaySpeed)) {
                FailDeathReplay(deathReplayStarted_, "DeathResponse:ReplayViewSettings"); return false;
            }
        }
        SceneReplayGameFrame game;
        game.token = deathReplaySystem_.PresentationToken(drawSerial);
        if (!game.token.drawSerial || game.token.cut>=replayViews_.size()) return false;
        if (!std::isfinite(aspect) || aspect<=0) return false;
        game.camera=replayCameras_[game.token.cut];
        game.camera.SetAspectRatio(aspect); game.camera.UpdatePreviewMatrices();
        SceneDeathReplayStatus status;
        deathReplaySystem_.TryGetStatus(identity.owner,status);
        game.finishedHold=status.phase==SceneDeathReplayPhase::FinishedHold;
        SceneReplayFrame evaluated;
        if (!replayHistory_.Evaluate(deathReplaySystem_.ReplaySampleSeconds(),evaluated) ||
            !replayRender_.ApplyEvaluatedFrame(evaluated,game.camera)) {
            FailDeathReplay(deathReplayStarted_, "DeathResponse:RenderPreparation"); return false;
        }
        game.postProcess=evaluated.effectivePostProcess; game.effectTime=evaluated.gameViewEffectTime;
        replayGameFrame_=game; replayGameFrameReady_=true; out=game;
        return true;
    } catch (const std::bad_alloc&) { FailDeathReplay(deathReplayStarted_, "DeathResponse:RenderPreparation"); }
      catch (const std::length_error&) { FailDeathReplay(deathReplayStarted_, "DeathResponse:RenderPreparation"); }
    return false;
}
bool RuntimeScene::DrawReplayGameShadow(const SceneReplayPresentationToken& token) {
    if (!replayGameFrameReady_ || token!=replayGameFrame_.token) return false;
    if (replayRender_.DrawShadow()) return true;
    RejectReplayGameFrame(token); return false;
}
bool RuntimeScene::DrawReplayGameWorld(const SceneReplayPresentationToken& token, bool deferForeground,
    const std::optional<SceneReplayParticleWaterPass>& water) {
    if (!replayGameFrameReady_ || token!=replayGameFrame_.token) return false;
    if (replayRender_.DrawWorld(deferForeground, water)) return true;
    RejectReplayGameFrame(token); return false;
}
void RuntimeScene::DrawReplayGameForeground(const SceneReplayPresentationToken& token) {
    if (replayGameFrameReady_ && token == replayGameFrame_.token) replayRender_.DrawForeground();
}
bool RuntimeScene::DrawReplayMenu(const SceneReplayPresentationToken& token, SceneMenuSource& out) {
    const auto* document=GetSceneDocument();
    const auto source=menuSystem_.GetSource();
    if (!document || !replayGameFrameReady_ || token!=replayGameFrame_.token || !replayGameFrame_.finishedHold ||
        !replayMenuSource_.panelId || source.panelId!=replayMenuSource_.panelId || source.openSerial!=replayMenuSource_.openSerial ||
        source.instanceId!=token.instance || source.generation!=token.generation || token.deathSerial!=replayCompletion_.deathSerial ||
        !menuSystem_.IsSourceValid(*document,source)) return false;
    // 下層Menuと通常HUDを含めず、この完了通知が開いた一枚だけを描く。
    auto frame=menuSystem_.GetFrame(); frame.visiblePanelIds={source.panelId};
    if (!uiRenderSystem_.HasMenu(*document,frame)) return false;
    uiRenderSystem_.DrawMenu(*document,objectSystem_,textRenderSystem_,frame);
    replayMenuDrawToken_=token; out=source; return true;
}
void RuntimeScene::AcceptReplayMenuReceipt(const SceneReplayPresentationToken& token, const SceneMenuSource& source) {
    const auto* document=GetSceneDocument();
    if (!document || !replayGameFrameReady_ || !replayGameFrame_.finishedHold || token!=replayGameFrame_.token ||
        token!=replayMenuDrawToken_ || replayRender_.HasPendingGpuUse() || !source.panelId ||
        source.panelId!=replayMenuSource_.panelId || source.openSerial!=replayMenuSource_.openSerial ||
        source.instanceId!=token.instance || source.generation!=token.generation || !menuSystem_.IsSourceValid(*document,source)) return;
    if (!replayMenuPresented_) { replayMenuPresented_=true; eventSystem_.RearmMenuKeys(); }
}
void RuntimeScene::AcceptReplayPresentationReceipt(const SceneReplayPresentationToken& token) {
    if (replayGameFrameReady_ && token==replayGameFrame_.token && !replayRender_.HasPendingGpuUse())
        deathReplaySystem_.AcceptPresentationReceipt(token);
}

bool RuntimeScene::TryGetReplayFraming(uint64_t owner, SceneReplayFramingBasis& out) const {
    const auto* document=GetSceneDocument();
    if (!document) return false;
    try { return objectSystem_.TryGetReplayFraming(*document,owner,out); }
    catch (const std::bad_alloc&) { return false; } catch (const std::length_error&) { return false; }
}

void RuntimeScene::RejectReplayGameFrame(const SceneReplayPresentationToken& token) {
    if (replayGameFrameReady_ && token==replayGameFrame_.token)
        FailDeathReplay(deathReplayStarted_,"DeathResponse:RenderPreparation");
}
