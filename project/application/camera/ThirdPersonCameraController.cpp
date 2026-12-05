// 役割: 三人称カメラの追従、遮蔽回避、マウス入力反映を実装する。
#define NOMINMAX
#include "ThirdPersonCameraController.h"

#include "../../engine/3d/Camera.h"
#include "../../engine/collision/OBBCollider.h"
#include "../../engine/io/Input.h"
#include "../../engine/math/Math.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

namespace {
	constexpr float kTwoPi = 6.28318530718f;

	float NormalizeAngle(float radians) {
		return std::remainder(radians, kTwoPi);
	}

	// 1フレームで残りの差をどれだけ詰めるかを経過時間から求める。平滑化時間がほぼ0なら即時反映する。
	float SmoothAlpha(float smoothTime, float deltaTime) {
		if (smoothTime <= 0.000001f) {
			return 1.0f;
		}
		return 1.0f - std::exp(-(std::max)(deltaTime, 0.0f) / smoothTime);
	}
}

void ThirdPersonCameraController::Initialize(Camera* camera) {
	camera_ = camera;
	focusInitialized_ = false;
	isAimMode_ = false;
	targetYawInitialized_ = false;
	occlusionDistanceInitialized_ = false;
	occlusionActive_ = false;
	distance_ = normalDistance_;
	targetDistance_ = normalDistance_;
	if (camera_) {
		camera_->SetOrbitMode(false);
	}
}

void ThirdPersonCameraController::SetYawPitch(float yaw, float pitch) {
	yaw_ = yaw;
	pitch_ = std::clamp(pitch, minPitch_, maxPitch_);
	desiredYaw_ = yaw_;
	desiredPitch_ = pitch_;
}

void ThirdPersonCameraController::SyncFromCameraPose(
	const Vector3& cameraPosition,
	const Vector3& focusPosition
) {
	currentFocus_ = focusPosition;
	focusInitialized_ = true;

	const Vector3 toFocus = Math::Subtract(focusPosition, cameraPosition);
	const float distance = Math::Length(toFocus);
	if (distance <= 0.0001f) {
		// 視線方向を求められないため、角度は維持して距離だけを同期する。
		distance_ = zoomMinDistance_;
		targetDistance_ = distance_;
		normalDistance_ = distance_;
		return;
	}

	const Vector3 forward = Math::Multiply(toFocus, 1.0f / distance);
	yaw_ = std::atan2(forward.x, forward.z);
	pitch_ = std::clamp(
		std::asin(std::clamp(-forward.y, -1.0f, 1.0f)),
		minPitch_,
		maxPitch_
	);
	desiredYaw_ = yaw_;
	desiredPitch_ = pitch_;

	distance_ = std::clamp(distance, zoomMinDistance_, zoomMaxDistance_);
	targetDistance_ = distance_;
	normalDistance_ = distance_;
	occlusionDistance_ = distance_;
	occlusionDistanceInitialized_ = true;
	occlusionActive_ = false;
}

Vector3 ThirdPersonCameraController::GetForwardDirection() const {
	Vector3 forward = {
		std::sin(yaw_) * std::cos(pitch_),
		-std::sin(pitch_),
		std::cos(yaw_) * std::cos(pitch_)
	};
	if (Math::Length(forward) < 0.000001f) {
		return { 0.0f, 0.0f, 1.0f };
	}
	return Math::Normalize(forward);
}

void ThirdPersonCameraController::SetZoomRange(float minimum, float maximum) {
	const bool valid = std::isfinite(minimum) && std::isfinite(maximum) && minimum > 0.0f && minimum <= maximum;
	zoomMinDistance_ = valid ? minimum : minDistance_;
	zoomMaxDistance_ = valid ? maximum : maxDistance_;
}

void ThirdPersonCameraController::SetDistance(float distance) {
	normalDistance_ = std::clamp(distance, zoomMinDistance_, zoomMaxDistance_);
	targetDistance_ = normalDistance_;
	distance_ = normalDistance_;
	occlusionDistance_ = distance_;
	occlusionDistanceInitialized_ = false;
	occlusionActive_ = false;
}

void ThirdPersonCameraController::SetAimDistance(float distance) {
	aimDistance_ = std::clamp(distance, minDistance_, maxDistance_);
}

void ThirdPersonCameraController::SetPitchLimit(float minPitch, float maxPitch) {
	minPitch_ = std::min(minPitch, maxPitch);
	maxPitch_ = std::max(minPitch, maxPitch);
	pitch_ = std::clamp(pitch_, minPitch_, maxPitch_);
	desiredPitch_ = std::clamp(
		desiredPitch_,
		minPitch_,
		maxPitch_
	);
}

void ThirdPersonCameraController::Update(
	const Vector3& targetPosition,
	float targetYaw,
	const std::vector<OBBCollider*>& obstacleColliders,
	float deltaTime,
	bool acceptMouseInput
) {
	if (!camera_) {
		return;
	}

	Input* input = Input::GetInstance();
	if (followTargetYaw_) {
		// 追従開始時の向きを基準にし、以後の回転差だけを手動操作の向きに加える。
		if (!targetYawInitialized_) {
			previousTargetYaw_ = targetYaw;
			targetYawInitialized_ = true;
		} else {
			desiredYaw_ += NormalizeAngle(targetYaw - previousTargetYaw_);
			previousTargetYaw_ = targetYaw;
		}
	}

	// 入力を受け付けないフレームは照準状態を維持する。カメラの追従と補間は続ける。
	if (acceptMouseInput) {
		isAimMode_ = aimModeEnabled_ && input &&
			input->PushMouse(Input::MouseButton::Right);
		if (input) {
			const Vector2 mouseMove = input->GetMouseMove();
			desiredYaw_ += mouseMove.x * mouseSensitivity_ *
				(invertYaw_ ? -1.0f : 1.0f);
			desiredPitch_ += mouseMove.y * mouseSensitivity_ *
				(invertPitch_ ? 1.0f : -1.0f);
			desiredPitch_ = std::clamp(
				desiredPitch_,
				minPitch_,
				maxPitch_
			);

			if (!isAimMode_) {
				const float wheel = input->GetMouseWheel();
				if (std::abs(wheel) > 0.000001f) {
					targetDistance_ = std::clamp(
						targetDistance_ - wheel * zoomStep_,
						zoomMinDistance_,
						zoomMaxDistance_
					);
					normalDistance_ = targetDistance_;
				}
			}
		}
	}
	// 対象の旋回とマウス操作を目標角度に合算してから、表示に使う角度を追従させる。
	// Yaw は一周の境界をまたいでも短い側へ回す。
	const float rotationAlpha = SmoothAlpha(rotationSmoothTime_, deltaTime);
	yaw_ += NormalizeAngle(desiredYaw_ - yaw_) * rotationAlpha;
	pitch_ += (desiredPitch_ - pitch_) * rotationAlpha;
	pitch_ = std::clamp(pitch_, minPitch_, maxPitch_);

	const Vector3 desiredFocus = Math::Add(
		targetPosition,
		isAimMode_ ? aimTargetOffset_ : targetOffset_
	);

	// 初回は対象の注視点から開始し、以後は前フレームの注視点を起点に追従する。
	if (!focusInitialized_) {
		currentFocus_ = desiredFocus;
		focusInitialized_ = true;
	} else {
		const float positionAlpha = SmoothAlpha(
			positionSmoothTime_,
			deltaTime
		);
		currentFocus_ = Math::Add(
			currentFocus_,
			Math::Multiply(
				Math::Subtract(desiredFocus, currentFocus_),
				positionAlpha
			)
		);
	}

	const float desiredDistance = isAimMode_ ? aimDistance_ : targetDistance_;
	distance_ += (desiredDistance - distance_) * SmoothAlpha(
		positionSmoothTime_,
		deltaTime
	);
	// 通常距離と照準距離の両方を含め、モード切替時の補間を保つ。
	distance_ = std::clamp(distance_, (std::min)(zoomMinDistance_, aimDistance_),
		(std::max)(zoomMaxDistance_, aimDistance_));

	const float cosPitch = std::cos(pitch_);
	const float sinPitch = std::sin(pitch_);
	const float sinYaw = std::sin(yaw_);
	const float cosYaw = std::cos(yaw_);

	const Vector3 desiredOffset = {
		-distance_ * sinYaw * cosPitch,
		distance_ * sinPitch,
		-distance_ * cosYaw * cosPitch
	};
	const Vector3 desiredCameraPosition = Math::Add(
		currentFocus_,
		desiredOffset
	);

	// ここまでの distance_ はズーム・照準で決まる距離。遮蔽による短縮は別に保持し、
	// 障害物がなくなれば、その時点のズーム・照準に応じた位置まで復帰できるようにする。
	Vector3 ray = Math::Subtract(desiredCameraPosition, currentFocus_);
	const float rayLength = Math::Length(ray);
	Vector3 cameraPosition = desiredCameraPosition;
	if (rayLength > 0.0001f) {
		const Vector3 direction = Math::Multiply(ray, 1.0f / rayLength);
		float cameraDistance = rayLength;
		if (occlusionEnabled_) {
			const float safeDistance = ResolveOcclusionDistance(
				currentFocus_,
				desiredCameraPosition,
				obstacleColliders
			);
			if (!occlusionDistanceInitialized_) {
				occlusionDistance_ = rayLength;
				occlusionDistanceInitialized_ = true;
			}

			const bool obstructed = safeDistance < rayLength - 0.0001f;
			if (obstructed) {
				occlusionActive_ = true;
			}
			if (obstructed || occlusionActive_) {
				// 以前は安全距離を即時適用していたため、ColliderがRayへ入った
				// 1FrameでCameraが跳ねた。寄りと復帰を別速度で補間する。
				const float desiredOcclusionDistance = obstructed
					? safeDistance
					: rayLength;
				const float smoothTime =
					desiredOcclusionDistance < occlusionDistance_
					? occlusionPullInSmoothTime_
					: occlusionRecoverySmoothTime_;
				occlusionDistance_ +=
					(desiredOcclusionDistance - occlusionDistance_) * SmoothAlpha(
						smoothTime, deltaTime
					);
				if (
					!obstructed &&
					std::abs(rayLength - occlusionDistance_) <= 0.001f
				) {
					occlusionDistance_ = rayLength;
					occlusionActive_ = false;
				}
			} else {
				// 通常Zoomの補間へ二重に遅延を加えない。
				occlusionDistance_ = rayLength;
			}
			occlusionDistance_ = std::clamp(
				occlusionDistance_,
				(std::min)(minDistance_, rayLength),
				rayLength
			);
			cameraDistance = occlusionDistance_;
		} else {
			occlusionDistance_ = rayLength;
			occlusionDistanceInitialized_ = true;
			occlusionActive_ = false;
		}
		cameraPosition = Math::Add(
			currentFocus_,
			Math::Multiply(direction, cameraDistance)
		);
	}

	// 遮蔽による距離調整が無効でも、カメラ本体の半径は考慮する。
	// 一つの障害物から押し出すと別の障害物に近づくことがあるため、最大3回調べる。
	for (int iteration = 0; iteration < 3; ++iteration) {
		bool pushed = false;
		for (const OBBCollider* collider : obstacleColliders) {
			if (!collider) {
				continue;
			}
			const Vector3 closest = ClosestPointOnOBB(cameraPosition, *collider);
			Vector3 diff = Math::Subtract(cameraPosition, closest);
			const float distSq = Math::Dot(diff, diff);
			const float radiusSq = cameraBodyRadius_ * cameraBodyRadius_;
			if (distSq >= radiusSq) {
				continue;
			}
			float dist = std::sqrt(std::max(distSq, 0.000001f));
			Vector3 pushDir = dist > 0.0001f
				? Math::Multiply(diff, 1.0f / dist)
				: Vector3{ 0.0f, 1.0f, 0.0f };
			cameraPosition = Math::Add(
				cameraPosition,
				Math::Multiply(
					pushDir,
					cameraBodyRadius_ - dist + 0.02f
				)
			);
			pushed = true;
		}
		if (!pushed) {
			break;
		}
	}

	if (occlusionEnabled_ && ConstrainCameraPosition(desiredFocus, obstacleColliders, cameraPosition)) {
		// 壁や床で寄った視点が注視点に近くても、見上げ角を水平へ戻さない。
		camera_->SetLookAt(cameraPosition, Math::Add(cameraPosition, GetForwardDirection()));
	} else {
		camera_->SetLookAt(cameraPosition, currentFocus_);
	}
}

float ThirdPersonCameraController::CameraClearance(const Camera& camera) const {
	// 近クリップ四隅までを含む球を使うと、後で視線を変えても同じ安全距離を使える。
	const float nearClip = camera.GetNearClip();
	const float halfHeight = nearClip * std::tan(camera.GetFovY() * 0.5f);
	const float halfWidth = halfHeight * camera.GetAspectRatio();
	const float nearCorner = std::hypot(nearClip, halfWidth, halfHeight);
	constexpr float kClearanceSkin = 0.02f;
	return (std::max)(cameraBodyRadius_,
		std::isfinite(nearCorner) ? nearCorner : 0.0f) + kClearanceSkin;
}

Vector3 ThirdPersonCameraController::LimitPresentationOffset(const Camera& camera, const Vector3& offset,
	const std::vector<OBBCollider*>& obstacles) const {
	const float distance = Math::Length(offset);
	if (!std::isfinite(distance) || distance <= 0.0001f) return {};
	const Vector3 direction = Math::Multiply(offset, 1.0f / distance);
	const float clearance = CameraClearance(camera);
	constexpr float kBoundaryGap = 0.002f;
	float safeDistance = distance;
	// 安全な入力視点から、既存の近クリップ余裕を持つ球で寄り方向だけを掃引する。
	for (const auto* collider : obstacles) {
		float entry = 0.0f;
		if (collider && RayIntersectOBB(camera.GetTranslate(), direction, distance, *collider, entry, clearance)) {
			safeDistance = (std::min)(safeDistance, (std::max)(0.0f, entry - kBoundaryGap));
		}
	}
	return Math::Multiply(direction, safeDistance);
}

bool ThirdPersonCameraController::ConstrainCameraPosition(
	const Vector3& desiredFocus,
	const std::vector<OBBCollider*>& obstacleColliders,
	Vector3& position
) const {
	if (obstacleColliders.empty()) return false;

	constexpr float kBoundaryGap = 0.002f;
	const float clearance = CameraClearance(*camera_);
	const Vector3 up{0.0f, 1.0f, 0.0f};
	const auto pointIsObstructed = [&](const Vector3& point) {
		return std::any_of(obstacleColliders.begin(), obstacleColliders.end(),
			[&](const OBBCollider* collider) {
				float entry = 0.0f;
				return collider && RayIntersectOBB(point, up, 0.0f, *collider, entry, clearance);
			});
	};
	Vector3 anchor = currentFocus_;
	bool anchorMoved = false;
	if (pointIsObstructed(anchor)) {
		// 段差への移動直後に平滑化された注視点が埋まる場合は、まず対象の現在位置を使う。
		anchor = desiredFocus;
		anchorMoved = true;
		// 現在の注視点も近すぎる場合は、重なる実OBBの上側の出口まで逃がす。
		// 一回で少なくとも一つの箱の外へ出るので、障害物数を上限とする。
		for (std::size_t i = 0; i < obstacleColliders.size(); ++i) {
			float rise = 0.0f;
			for (const OBBCollider* collider : obstacleColliders) {
				float entry = 0.0f;
				float exit = 0.0f;
				if (collider && RayIntersectOBB(anchor, up, (std::numeric_limits<float>::max)(),
					*collider, entry, clearance, &exit) && entry == 0.0f) {
					rise = (std::max)(rise, exit + kBoundaryGap);
				}
			}
			if (rise <= 0.0f) break;
			anchor.y += rise;
		}
	}

	const Vector3 delta = Math::Subtract(position, anchor);
	const float length = Math::Length(delta);
	if (length <= 0.0001f) {
		position = anchor;
		return true;
	}
	const Vector3 direction = Math::Multiply(delta, 1.0f / length);
	float safeDistance = length;
	for (const OBBCollider* collider : obstacleColliders) {
		float entry = 0.0f;
		if (collider && RayIntersectOBB(anchor, direction, length, *collider, entry, clearance)) {
			safeDistance = (std::min)(safeDistance, (std::max)(0.0f, entry - kBoundaryGap));
		}
	}
	if (safeDistance >= length) return anchorMoved;
	// ズームや遮蔽補間の下限は、安全距離を超える場合には適用しない。
	position = Math::Add(anchor, Math::Multiply(direction, safeDistance));
	return true;
}

Vector3 ThirdPersonCameraController::ClosestPointOnOBB(
	const Vector3& point,
	const OBBCollider& collider
) const {
	const OBBCollider::OBB obb = collider.GetOBB();
	Vector3 delta = Math::Subtract(point, obb.center);
	Vector3 closest = obb.center;
	const float halfSizes[3] = {
		obb.halfSize.x,
		obb.halfSize.y,
		obb.halfSize.z
	};
	for (uint32_t index = 0; index < 3; ++index) {
		const float distance = std::clamp(
			Math::Dot(delta, obb.axis[index]),
			-halfSizes[index],
			halfSizes[index]
		);
		closest = Math::Add(
			closest,
			Math::Multiply(obb.axis[index], distance)
		);
	}
	return closest;
}

float ThirdPersonCameraController::ResolveOcclusionDistance(
	const Vector3& focus,
	const Vector3& desiredCameraPosition,
	const std::vector<OBBCollider*>& obstacleColliders
) const {
	Vector3 ray = Math::Subtract(desiredCameraPosition, focus);
	const float desiredLength = Math::Length(ray);
	if (desiredLength <= 0.0001f) {
		return desiredLength;
	}

	const Vector3 direction = Math::Multiply(ray, 1.0f / desiredLength);
	Vector3 right = {
		std::cos(yaw_),
		0.0f,
		-std::sin(yaw_)
	};
	if (Math::Length(right) < 0.000001f) {
		right = { 1.0f, 0.0f, 0.0f };
	} else {
		right = Math::Normalize(right);
	}
	Vector3 up = Math::Cross(direction, right);
	if (Math::Length(up) < 0.000001f) {
		up = { 0.0f, 1.0f, 0.0f };
	} else {
		up = Math::Normalize(up);
	}

	// 中心線の脇にある障害物も拾うため、注視点とその上下左右から平行にレイを飛ばす。
	constexpr float kHorizontalProbe = 0.08f;
	constexpr float kVerticalProbe = 0.08f;
	const Vector3 origins[] = {
		focus,
		Math::Add(focus, Math::Multiply(up, kVerticalProbe)),
		Math::Add(focus, Math::Multiply(up, -kVerticalProbe)),
		Math::Add(focus, Math::Multiply(right, kHorizontalProbe)),
		Math::Add(focus, Math::Multiply(right, -kHorizontalProbe))
	};

	float nearest = std::numeric_limits<float>::max();
	bool hit = false;
	for (const Vector3& origin : origins) {
		for (const OBBCollider* collider : obstacleColliders) {
			if (!collider) {
				continue;
			}
			float distance = 0.0f;
			if (RayIntersectOBB(
				origin,
				direction,
				desiredLength,
				*collider,
				distance
			)) {
				nearest = std::min(nearest, distance);
				hit = true;
			}
		}
	}

	if (!hit) {
		return desiredLength;
	}

	return std::clamp(
		nearest - occlusionMargin_,
		(std::min)(minDistance_, desiredLength),
		desiredLength
	);
}

bool ThirdPersonCameraController::RayIntersectOBB(
	const Vector3& origin,
	const Vector3& direction,
	float maxDistance,
	const OBBCollider& collider,
	float& outDistance,
	float clearance,
	float* outExitDistance
) const {
	const OBBCollider::OBB obb = collider.GetOBB();
	Vector3 delta = Math::Subtract(obb.center, origin);

	// 各軸で箱の内側を通る距離区間を重ねる。始点が箱の中なら入口の距離は0になる。
	float tMin = 0.0f;
	float tMax = maxDistance;
	const float halfSizes[3] = {
		obb.halfSize.x + clearance,
		obb.halfSize.y + clearance,
		obb.halfSize.z + clearance
	};

	for (uint32_t axisIndex = 0; axisIndex < 3; ++axisIndex) {
		const Vector3& axis = obb.axis[axisIndex];
		const float e = Math::Dot(axis, delta);
		const float f = Math::Dot(axis, direction);

		if (std::abs(f) > 0.000001f) {
			float t1 = (e + halfSizes[axisIndex]) / f;
			float t2 = (e - halfSizes[axisIndex]) / f;
			if (t1 > t2) {
				std::swap(t1, t2);
			}
			tMin = std::max(tMin, t1);
			tMax = std::min(tMax, t2);
			if (tMin > tMax) {
				return false;
			}
		} else if (
			-e - halfSizes[axisIndex] > 0.0f ||
			-e + halfSizes[axisIndex] < 0.0f
		) {
			return false;
		}
	}

	outDistance = tMin;
	if (outExitDistance) *outExitDistance = tMax;
	return outDistance >= 0.0f && outDistance <= maxDistance;
}
