// 役割: 物理ボディの積分、地面判定、静的Colliderとの押し戻しを実装する。
#include "PhysicsWorld.h"

#include "../collision/Collider.h"
#include "../collision/OBBCollider.h"
#include "../collision/SphereCollider.h"
#include "../math/Math.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <optional>

namespace {
	constexpr float kBounceVelocityThreshold = 0.01f;
	constexpr float kGroundProbeDistance = 0.05f;
	constexpr float kWalkableSlope = 0.26f; // 1:4の車路と姿勢計算の丸めを許容。
	constexpr uint32_t kAxisSweepIterations = 10;
	constexpr uint32_t kPenetrationResolveIterations = 4;
	constexpr float kPenetrationEpsilon = 0.00001f;
	constexpr float kPenetrationSlop = 0.001f;
	constexpr float kPenetrationSkin = 0.002f;

	float AbsDot(const Vector3& a, const Vector3& b) {
		return std::fabs(Math::Dot(a, b));
	}

	float ProjectOBB(const OBBCollider::OBB& obb, const Vector3& axis) {
		return
			obb.halfSize.x * AbsDot(obb.axis[0], axis) +
			obb.halfSize.y * AbsDot(obb.axis[1], axis) +
			obb.halfSize.z * AbsDot(obb.axis[2], axis);
	}

	bool TestPenetrationAxis(
		const OBBCollider::OBB& moving,
		const OBBCollider::OBB& obstacle,
		Vector3 axis,
		float& bestOverlap,
		Vector3& bestPushAxis
	) {
		if (Math::Length(axis) < kPenetrationEpsilon) {
			return true;
		}

		axis = Math::Normalize(axis);
		const Vector3 centerDelta =
			Math::Subtract(obstacle.center, moving.center);
		const float signedDistance = Math::Dot(centerDelta, axis);
		const float distance = std::fabs(signedDistance);
		const float overlap =
			ProjectOBB(moving, axis) + ProjectOBB(obstacle, axis) - distance;
		if (overlap <= 0.0f) {
			return false;
		}

		if (overlap < bestOverlap) {
			bestOverlap = overlap;
			bestPushAxis = signedDistance < 0.0f
				? axis
				: Vector3{ -axis.x, -axis.y, -axis.z };
		}
		return true;
	}

	bool TryComputePushOut(
		const OBBCollider::OBB& moving,
		const OBBCollider::OBB& obstacle,
		Vector3& pushOut
	) {
		float bestOverlap = FLT_MAX;
		Vector3 bestPushAxis{};

		for (uint32_t i = 0; i < 3; ++i) {
			if (!TestPenetrationAxis(
				moving,
				obstacle,
				moving.axis[i],
				bestOverlap,
				bestPushAxis
			)) {
				return false;
			}
			if (!TestPenetrationAxis(
				moving,
				obstacle,
				obstacle.axis[i],
				bestOverlap,
				bestPushAxis
			)) {
				return false;
			}
		}

		for (uint32_t movingAxis = 0; movingAxis < 3; ++movingAxis) {
			for (uint32_t obstacleAxis = 0; obstacleAxis < 3; ++obstacleAxis) {
				if (!TestPenetrationAxis(
					moving,
					obstacle,
					Math::Cross(
						moving.axis[movingAxis],
						obstacle.axis[obstacleAxis]
					),
					bestOverlap,
					bestPushAxis
				)) {
					return false;
				}
			}
		}

		if (
			bestOverlap <= kPenetrationSlop ||
			Math::Length(bestPushAxis) < kPenetrationEpsilon
		) {
			return false;
		}

		pushOut = Math::Multiply(
			bestPushAxis,
			bestOverlap + kPenetrationSkin
		);
		return true;
	}

	void ApplyFreezeAxes(const PhysicsBody& body, Vector3& pushOut) {
		if (body.freezePositionX) {
			pushOut.x = 0.0f;
		}
		if (body.freezePositionY) {
			pushOut.y = 0.0f;
		}
		if (body.freezePositionZ) {
			pushOut.z = 0.0f;
		}
	}

	Vector3 ClosestPointOnOBB(
		const OBBCollider::OBB& obb,
		const Vector3& point,
		std::array<float, 3>& localCoordinates
	) {
		const Vector3 delta = Math::Subtract(point, obb.center);
		Vector3 closestPoint = obb.center;
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const float distance = Math::Dot(delta, obb.axis[axis]);
			localCoordinates[axis] = distance;
			const float halfSize = axis == 0
				? obb.halfSize.x
				: (axis == 1 ? obb.halfSize.y : obb.halfSize.z);
			closestPoint = Math::Add(
				closestPoint,
				Math::Multiply(
					obb.axis[axis],
					std::clamp(distance, -halfSize, halfSize)
				)
			);
		}
		return closestPoint;
	}

	bool TryComputeSphereSpherePushOut(
		const SphereCollider& moving,
		const SphereCollider& obstacle,
		Vector3& pushOut
	) {
		const Vector3 delta = Math::Subtract(
			moving.GetWorldCenter(),
			obstacle.GetWorldCenter()
		);
		const float distance = Math::Length(delta);
		const float overlap = moving.GetRadius() + obstacle.GetRadius() - distance;
		if (overlap <= kPenetrationSlop) {
			return false;
		}
		const Vector3 direction = distance > kPenetrationEpsilon
			? Math::Multiply(delta, 1.0f / distance)
			: Vector3{ 0.0f, 1.0f, 0.0f };
		pushOut = Math::Multiply(direction, overlap + kPenetrationSkin);
		return true;
	}

	bool TryComputeSphereObbPushOut(
		const SphereCollider& moving,
		const OBBCollider::OBB& obstacle,
		Vector3& pushOut
	) {
		std::array<float, 3> localCoordinates{};
		const Vector3 center = moving.GetWorldCenter();
		const Vector3 closestPoint =
			ClosestPointOnOBB(obstacle, center, localCoordinates);
		const Vector3 delta = Math::Subtract(center, closestPoint);
		const float distance = Math::Length(delta);
		if (distance > kPenetrationEpsilon) {
			const float overlap = moving.GetRadius() - distance;
			if (overlap <= kPenetrationSlop) {
				return false;
			}
			pushOut = Math::Multiply(
				delta,
				(overlap + kPenetrationSkin) / distance
			);
			return true;
		}

		float nearestFaceDistance = FLT_MAX;
		Vector3 outwardAxis{};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const float halfSize = axis == 0
				? obstacle.halfSize.x
				: (axis == 1 ? obstacle.halfSize.y : obstacle.halfSize.z);
			const float faceDistance =
				halfSize - std::fabs(localCoordinates[axis]);
			if (faceDistance < nearestFaceDistance) {
				nearestFaceDistance = faceDistance;
				outwardAxis = localCoordinates[axis] < 0.0f
					? Math::Multiply(obstacle.axis[axis], -1.0f)
					: obstacle.axis[axis];
			}
		}
		if (nearestFaceDistance == FLT_MAX) {
			return false;
		}
		pushOut = Math::Multiply(
			outwardAxis,
			moving.GetRadius() + nearestFaceDistance + kPenetrationSkin
		);
		return true;
	}

	bool TryComputeObbSpherePushOut(
		const OBBCollider::OBB& moving,
		const SphereCollider& obstacle,
		Vector3& pushOut
	) {
		std::array<float, 3> localCoordinates{};
		const Vector3 closestPoint = ClosestPointOnOBB(
			moving,
			obstacle.GetWorldCenter(),
			localCoordinates
		);
		const Vector3 delta = Math::Subtract(
			closestPoint,
			obstacle.GetWorldCenter()
		);
		const float distance = Math::Length(delta);
		if (distance > kPenetrationEpsilon) {
			const float overlap = obstacle.GetRadius() - distance;
			if (overlap <= kPenetrationSlop) {
				return false;
			}
			pushOut = Math::Multiply(
				delta,
				(overlap + kPenetrationSkin) / distance
			);
			return true;
		}

		float nearestFaceDistance = FLT_MAX;
		Vector3 outwardAxis{};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const float halfSize = axis == 0
				? moving.halfSize.x
				: (axis == 1 ? moving.halfSize.y : moving.halfSize.z);
			const float faceDistance =
				halfSize - std::fabs(localCoordinates[axis]);
			if (faceDistance < nearestFaceDistance) {
				nearestFaceDistance = faceDistance;
				outwardAxis = localCoordinates[axis] < 0.0f
					? Math::Multiply(moving.axis[axis], -1.0f)
					: moving.axis[axis];
			}
		}
		if (nearestFaceDistance == FLT_MAX) {
			return false;
		}
		pushOut = Math::Multiply(
			outwardAxis,
			-(obstacle.GetRadius() + nearestFaceDistance + kPenetrationSkin)
		);
		return true;
	}

	// 接触面を床として維持しつつ横移動できるよう、PhysicsのSweepでは
	// 「接触」ではなく押し戻しを要する量の貫通だけを停止条件にする。
	// Trigger CombatはCollider::Intersectsを使うため、この判定変更の対象外。
	bool HasBlockingOverlap(const Collider& moving, const Collider& obstacle) {
		if (!moving.CanCollideWith(obstacle)) {
			return false;
		}
		Vector3 pushOut{};
		if (moving.GetType() == Collider::Type::Sphere) {
			const auto& sphere = static_cast<const SphereCollider&>(moving);
			return obstacle.GetType() == Collider::Type::Sphere
				? TryComputeSphereSpherePushOut(
					sphere, static_cast<const SphereCollider&>(obstacle), pushOut
				)
				: TryComputeSphereObbPushOut(
					sphere, static_cast<const OBBCollider&>(obstacle).GetOBB(), pushOut
				);
		}
		const auto& box = static_cast<const OBBCollider&>(moving);
		return obstacle.GetType() == Collider::Type::Sphere
			? TryComputeObbSpherePushOut(
				box.GetOBB(), static_cast<const SphereCollider&>(obstacle), pushOut
			)
			: TryComputePushOut(
				box.GetOBB(), static_cast<const OBBCollider&>(obstacle).GetOBB(), pushOut
			);
	}
}

void PhysicsWorld::Clear() {
	bodies_.clear();
	staticColliders_.clear();
}

void PhysicsWorld::AddBody(PhysicsBody* body) {
	if (!body) {
		return;
	}
	bodies_.push_back(body);
}

void PhysicsWorld::AddStaticCollider(Collider* collider) {
	if (!collider) {
		return;
	}
	staticColliders_.push_back(collider);
}

float PhysicsWorld::EffectiveStepDelta(float deltaTime) {
	return std::isfinite(deltaTime) ? std::clamp(deltaTime, 0.0f, 1.0f / 15.0f) : 0.0f;
}

void PhysicsWorld::Step(float deltaTime, std::unordered_map<const PhysicsBody*, Vector3>* acceptedPlanarDeltas,
	const PhysicsBody* slopeWalker) {
	if (acceptedPlanarDeltas) {
		for (auto& entry : *acceptedPlanarDeltas) entry.second = {};
	}
	deltaTime = EffectiveStepDelta(deltaTime);
	if (deltaTime <= 0.0f) {
		return;
	}

	for (PhysicsBody* body : bodies_) {
		if (
			!body ||
			body->type != PhysicsBodyType::Dynamic ||
			!body->transform
		) {
			continue;
		}
		// Colliderは常にObject3d更新後のワールド行列を使って判定する。
		body->SynchronizeTransform();
		const bool allowSlopeWalk = body == slopeWalker && body->isGrounded &&
			body->velocity.y <= 0.0f && body->useGravity && !body->freezePositionY;

		if (body->useGravity) {
			body->velocity = Math::Add(
				body->velocity,
				Math::Multiply(gravity_, body->gravityScale * deltaTime)
			);
		}
		body->isGrounded = false;
		ResolveStaticPenetration(*body);

		const float dragFactor = std::clamp(
			1.0f - body->drag * deltaTime,
			0.0f,
			1.0f
		);
		body->velocity = Math::Multiply(body->velocity, dragFactor);
		if (body->maxFallSpeed > 0.0f) {
			body->velocity.y = (std::max)(
				body->velocity.y,
				-body->maxFallSpeed
			);
		}

		Vector3 delta = Math::Multiply(body->velocity, deltaTime);
		if (body->freezePositionX) {
			delta.x = 0.0f;
			body->velocity.x = 0.0f;
		}
		if (body->freezePositionY) {
			delta.y = 0.0f;
			body->velocity.y = 0.0f;
		}
		if (body->freezePositionZ) {
			delta.z = 0.0f;
			body->velocity.z = 0.0f;
		}

		Vector3* accepted = nullptr;
		if (acceptedPlanarDeltas) {
			const auto found = acceptedPlanarDeltas->find(body);
			if (found != acceptedPlanarDeltas->end()) accepted = &found->second;
		}
		const auto beforeSlopeMove = body->transform->translate;
		if (allowSlopeWalk && TryMoveAlongWalkableSlope(*body, {delta.x, 0.0f, delta.z})) {
			if (accepted) {
				const auto& end = body->transform->translate;
				*accepted = {end.x - beforeSlopeMove.x, 0.0f, end.z - beforeSlopeMove.z};
			}
			body->isGrounded = true;
			body->velocity.y = 0.0f;
			const float friction = std::clamp(1.0f - body->friction, 0.0f, 1.0f);
			body->velocity.x *= friction;
			body->velocity.z *= friction;
			continue;
		}
		const float beforeX = body->transform->translate.x;
		IntegrateAxis(*body, delta.x, 0);
		if (accepted) accepted->x = body->transform->translate.x - beforeX;
		const bool collidedY = IntegrateAxis(*body, delta.y, 1);
		if (collidedY && delta.y < 0.0f) {
			body->isGrounded = true;
			const float frictionFactor = std::clamp(
				1.0f - body->friction,
				0.0f,
				1.0f
			);
			body->velocity.x *= frictionFactor;
			body->velocity.z *= frictionFactor;
		}
		const float beforeZ = body->transform->translate.z;
		IntegrateAxis(*body, delta.z, 2);
		if (accepted) accepted->z = body->transform->translate.z - beforeZ;
		if (
			!body->isGrounded &&
			body->velocity.y <= 0.0f &&
			SnapToGround(*body, kGroundProbeDistance)
		) {
			body->isGrounded = true;
			body->velocity.y = 0.0f;
		}
		ResolveStaticPenetration(*body);
	}
}

bool PhysicsWorld::TryMoveAlongWalkableSlope(PhysicsBody& body, const Vector3& planarDelta) const {
	const float distance = std::hypot(planarDelta.x, planarDelta.z);
	if (!std::isfinite(distance) || distance <= 0.0f || !body.collider ||
		body.collider->IsTrigger() || body.collider->GetType() != Collider::Type::OBB) return false;
	ColliderSweepShape moving;
	if (!CaptureColliderSweepShape(*body.collider, moving)) return false;

	struct Support {
		float height, gradeDelta;
		bool sloped;
	};
	const auto supportAt = [&](const Vector3& offset, float reach) -> std::optional<Support> {
		auto probe = moving;
		probe.center = Math::Add(probe.center, {offset.x, reach, offset.z});
		const Vector3 down{0.0f, -2.0f * reach, 0.0f};
		std::optional<Support> nearest;
		for (const auto* collider : staticColliders_) {
			if (!collider || collider == body.collider || collider->IsTrigger() ||
				collider->GetType() != Collider::Type::OBB || !body.collider->CanCollideWith(*collider)) continue;
			ColliderSweepShape surface;
			if (!CaptureColliderSweepShape(*collider, surface)) continue;
			auto up = surface.axis[1];
			if (up.y < 0.0f) up = Math::Multiply(up, -1.0f);
			if (up.y <= 0.0f || std::hypot(up.x, up.z) > kWalkableSlope * up.y) continue;

			ColliderSweepHit hit;
			if (SweepColliderTranslation(probe, down, surface, {}, hit) != ColliderSweepResult::Hit ||
				hit.initialOverlap || hit.normal.y <= 0.0f ||
				std::hypot(hit.normal.x, hit.normal.z) > kWalkableSlope * hit.normal.y) continue;
			const float height = reach + down.y * hit.fraction;
			if (!nearest || height > nearest->height) {
				const float gradeDelta = -Math::Dot(hit.normal, planarDelta) / hit.normal.y;
				nearest = Support{height, gradeDelta, std::hypot(up.x, up.z) > 0.001f};
			}
		}
		return nearest;
	};

	const auto start = supportAt({}, kGroundProbeDistance);
	if (!start) return false;
	const float reach = kWalkableSlope * distance + kGroundProbeDistance;
	const auto finish = supportAt(planarDelta, reach);
	if (!finish || (!start->sloped && !finish->sloped)) return false;
	// 支持を探す余白は段差の許容に使わず、歩行距離に見合う高さだけを採用する。
	if (std::abs(finish->height - start->height) > kWalkableSlope * distance + kPenetrationSkin) return false;
	const float height = finish->height + kPenetrationSkin;
	const Vector3 origin = body.transform->translate;
	const Vector3 end{origin.x + planarDelta.x, origin.y + height, origin.z + planarDelta.z};
	const auto moveTo = [&](const Vector3& position) {
		const auto movement = Math::Subtract(position, body.transform->translate);
		if (IsPlanarCorrectionBlocked(body, movement)) return false;
		body.transform->translate = position;
		body.SynchronizeTransform();
		return !CollidesWithStatic(body);
	};

	// 丘の上端では始点と終点を結ぶ直線が支持面を切る。坂と水平面の交点で掃引を分ける。
	const float gradeDifference = start->gradeDelta - finish->gradeDelta;
	const float crest = gradeDifference > 0.0f
		? (finish->height - start->height - finish->gradeDelta) / gradeDifference : 0.0f;
	if (crest > 0.0f && crest < 1.0f) {
		const Vector3 middle{origin.x + planarDelta.x * crest,
			origin.y + start->height + start->gradeDelta * crest + kPenetrationSkin,
			origin.z + planarDelta.z * crest};
		if (moveTo(middle) && moveTo(end)) return true;
	} else if (moveTo(end)) {
		return true;
	}
	body.transform->translate = origin;
	body.SynchronizeTransform();
	if (planarDelta.x != 0.0f && planarDelta.z != 0.0f) {
		// 斜めに手すりへ当たっても、通れる軸は坂に沿って進める。
		// 照会と経路検査は各軸でも同じ。単軸の失敗からは再試行しない。
		const bool movedX = TryMoveAlongWalkableSlope(body, {planarDelta.x, 0.0f, 0.0f});
		const bool movedZ = TryMoveAlongWalkableSlope(body, {0.0f, 0.0f, planarDelta.z});
		if (movedX || movedZ) {
			if (!movedX) body.velocity.x = 0.0f;
			if (!movedZ) body.velocity.z = 0.0f;
			return true;
		}
	}
	return false;
}

bool PhysicsWorld::IsPlacementBlocked(const PhysicsBody& body) const {
	return CollidesWithStatic(body);
}

bool PhysicsWorld::IsPlanarCorrectionBlocked(const PhysicsBody& body, const Vector3& delta) const {
	if (!body.collider) return true;
	ColliderSweepShape moving;
	if (!CaptureColliderSweepShape(*body.collider, moving)) return true;
	auto blocks = [&](const Collider* obstacle) {
		if (!obstacle || obstacle == body.collider || obstacle->IsTrigger() ||
			!body.collider->CanCollideWith(*obstacle)) return false;
		ColliderSweepShape shape;
		if (!CaptureColliderSweepShape(*obstacle, shape)) return true;
		ColliderSweepHit hit;
		const auto result = SweepColliderTranslation(moving, delta, shape, {}, hit);
		if (result == ColliderSweepResult::Invalid) return true;
		// 地面や壁に接している状態から離れる/沿う補正は通す。終点は別に検査する。
		return result == ColliderSweepResult::Hit &&
			(!hit.initialOverlap || Math::Dot(delta, hit.normal) < 0.0f);
	};
	for (const auto* other : bodies_) {
		if (other && other != &body && other->type != PhysicsBodyType::Dynamic && blocks(other->collider)) return true;
	}
	return std::any_of(staticColliders_.begin(), staticColliders_.end(), blocks);
}

bool PhysicsWorld::CollidesWithStatic(const PhysicsBody& body) const {
	if (!body.collider || body.collider->IsTrigger()) {
		return false;
	}

	for (const PhysicsBody* other : bodies_) {
		if (
			!other ||
			other == &body ||
			!other->collider ||
			other->type == PhysicsBodyType::Dynamic ||
			other->collider->IsTrigger()
		) {
			continue;
		}
		if (HasBlockingOverlap(*body.collider, *other->collider)) {
			return true;
		}
	}

	for (const Collider* collider : staticColliders_) {
		if (
			collider &&
			collider != body.collider &&
			!collider->IsTrigger() &&
			HasBlockingOverlap(*body.collider, *collider)
		) {
			return true;
		}
	}

	return false;
}

bool PhysicsWorld::SnapToGround(
	PhysicsBody& body,
	float probeDistance
) const {
	if (
		!body.transform ||
		!body.collider ||
		probeDistance <= 0.0f
	) {
		return false;
	}

	const float startY = body.transform->translate.y;
	const float delta = -probeDistance;
	body.transform->translate.y = startY + delta;
	body.SynchronizeTransform();
	if (!CollidesWithStatic(body)) {
		body.transform->translate.y = startY;
		body.SynchronizeTransform();
		return false;
	}

	float safeRate = 0.0f;
	float hitRate = 1.0f;
	for (uint32_t i = 0; i < kAxisSweepIterations; ++i) {
		const float testRate = (safeRate + hitRate) * 0.5f;
		body.transform->translate.y = startY + delta * testRate;
		body.SynchronizeTransform();
		if (CollidesWithStatic(body)) {
			hitRate = testRate;
		} else {
			safeRate = testRate;
		}
	}
	body.transform->translate.y = startY + delta * safeRate;
	body.SynchronizeTransform();
	return true;
}

bool PhysicsWorld::ResolveStaticPenetration(PhysicsBody& body) const {
	if (
		!body.transform ||
		!body.collider ||
		body.collider->IsTrigger()
	) {
		return false;
	}

	bool resolvedAny = false;
	std::vector<const Collider*> testedColliders;

	auto resolveAgainst = [&](const Collider* candidate) {
		if (
			!candidate ||
			candidate == body.collider ||
			candidate->IsTrigger() ||
			!body.collider->CanCollideWith(*candidate) ||
			std::find(
				testedColliders.begin(),
				testedColliders.end(),
				candidate
			) != testedColliders.end()
		) {
			return;
		}
		testedColliders.push_back(candidate);

		for (uint32_t iteration = 0;
			iteration < kPenetrationResolveIterations;
			++iteration) {
			Vector3 pushOut{};
			bool intersects = false;
			if (body.collider->GetType() == Collider::Type::Sphere) {
				const auto& moving =
					static_cast<const SphereCollider&>(*body.collider);
				if (candidate->GetType() == Collider::Type::Sphere) {
					intersects = TryComputeSphereSpherePushOut(
						moving,
						static_cast<const SphereCollider&>(*candidate),
						pushOut
					);
				} else {
					intersects = TryComputeSphereObbPushOut(
						moving,
						static_cast<const OBBCollider&>(*candidate).GetOBB(),
						pushOut
					);
				}
			} else {
				const auto& moving =
					static_cast<const OBBCollider&>(*body.collider);
				if (candidate->GetType() == Collider::Type::Sphere) {
					intersects = TryComputeObbSpherePushOut(
						moving.GetOBB(),
						static_cast<const SphereCollider&>(*candidate),
						pushOut
					);
				} else {
					intersects = TryComputePushOut(
						moving.GetOBB(),
						static_cast<const OBBCollider&>(*candidate).GetOBB(),
						pushOut
					);
				}
			}
			if (!intersects) {
				return;
			}

			ApplyFreezeAxes(body, pushOut);
			if (Math::Length(pushOut) < kPenetrationEpsilon) {
				return;
			}

			body.transform->translate = Math::Add(
				body.transform->translate,
				pushOut
			);
			body.SynchronizeTransform();
			if (std::abs(pushOut.x) > kPenetrationEpsilon) {
				body.velocity.x = 0.0f;
			}
			if (std::abs(pushOut.y) > kPenetrationEpsilon) {
				body.velocity.y = 0.0f;
				if (pushOut.y > 0.0f) {
					body.isGrounded = true;
				}
			}
			if (std::abs(pushOut.z) > kPenetrationEpsilon) {
				body.velocity.z = 0.0f;
			}
			resolvedAny = true;
		}
	};

	for (const PhysicsBody* other : bodies_) {
		if (
			!other ||
			other == &body ||
			!other->collider ||
			other->type == PhysicsBodyType::Dynamic
		) {
			continue;
		}
		resolveAgainst(other->collider);
	}

	for (const Collider* collider : staticColliders_) {
		resolveAgainst(collider);
	}

	return resolvedAny;
}

bool PhysicsWorld::IntegrateAxis(
	PhysicsBody& body,
	float delta,
	uint32_t axis
) const {
	if (std::abs(delta) < 0.000001f || !body.transform) {
		return false;
	}

	float* components[] = {
		&body.transform->translate.x,
		&body.transform->translate.y,
		&body.transform->translate.z
	};
	float* velocityComponents[] = {
		&body.velocity.x,
		&body.velocity.y,
		&body.velocity.z
	};

	const float startPosition = *components[axis];
	*components[axis] += delta;
	body.SynchronizeTransform();
	if (CollidesWithStatic(body)) {
		*components[axis] = startPosition;
		body.SynchronizeTransform();
		float safeRate = 0.0f;
		float hitRate = 1.0f;
		for (uint32_t i = 0; i < kAxisSweepIterations; ++i) {
			const float testRate = (safeRate + hitRate) * 0.5f;
			*components[axis] = startPosition + delta * testRate;
			body.SynchronizeTransform();
			if (CollidesWithStatic(body)) {
				hitRate = testRate;
			} else {
				safeRate = testRate;
			}
		}
		*components[axis] = startPosition + delta * safeRate;
		body.SynchronizeTransform();
		const float velocity = *velocityComponents[axis];
		if (
			body.restitution > 0.0f &&
			std::abs(velocity) > kBounceVelocityThreshold
		) {
			*velocityComponents[axis] =
				-velocity * std::clamp(body.restitution, 0.0f, 1.0f);
		} else {
			*velocityComponents[axis] = 0.0f;
		}
		return true;
	}
	return false;
}
