// 役割: Windowに保存した判定のLinear/Hold補間をRuntimeとPreviewへ共通提供する。
#include "SceneAttackHitGeometryEvaluator.h"
#include "../collision/Collider.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace SceneAttackHitGeometryEvaluator {
namespace {
bool Finite(const Vector3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool Positive(const Vector3& v) { return Finite(v) && v.x >= .001f && v.y >= .001f && v.z >= .001f; }
constexpr double kContactTolerance = 1e-6;

using DVec = std::array<double, 3>;
DVec ToDouble(const Vector3& v) { return {v.x, v.y, v.z}; }
DVec Subtract(const DVec& a, const DVec& b) { return {a[0]-b[0], a[1]-b[1], a[2]-b[2]}; }
void AddScaled(DVec& a, const DVec& b, double scale) {
	for (size_t i = 0; i < a.size(); ++i) a[i] += b[i] * scale;
}
double Dot(const DVec& a, const DVec& b) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }
DVec Cross(const DVec& a, const DVec& b) {
	return {a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]};
}
DVec InAxes(const DVec& v, const std::array<Vector3, 3>& axis) {
	return {Dot(v, ToDouble(axis[0])), Dot(v, ToDouble(axis[1])), Dot(v, ToDouble(axis[2]))};
}
DVec Divide(const DVec& v, const DVec& divisor) {
	return {v[0]/divisor[0], v[1]/divisor[1], v[2]/divisor[2]};
}
DVec FromAxes(const DVec& local, const std::array<Vector3, 3>& axis, DVec origin = {}) {
	for (size_t i = 0; i < local.size(); ++i) AddScaled(origin, ToDouble(axis[i]), local[i]);
	return origin;
}

// 球中心が外なら、楕円体の最近点を与える非負のラグランジュ乗数を探す。
bool SphereContact(const DVec& center, double radius, const DVec& axes, DVec& point) {
	for (size_t i = 0; i < axes.size(); ++i)
		if (std::abs(center[i]) > (axes[i] + radius) * (1.0 + kContactTolerance)) return false;
	const auto normalized = Divide(center, axes);
	if (Dot(normalized, normalized) <= 1.0) {
		point = center;
		return true;
	}
	DVec axisSq{}, weighted{};
	for (size_t i = 0; i < axes.size(); ++i) {
		axisSq[i] = axes[i] * axes[i];
		weighted[i] = axes[i] * center[i];
	}
	double lower = 0.0, upper = std::sqrt(Dot(weighted, weighted));
	// 軸長の差が大きくても、初期区間の桁差だけで反復を使い切らない。
	const double floor = *std::min_element(axisSq.begin(), axisSq.end()) * std::numeric_limits<double>::epsilon();
	for (int iteration = 0; iteration < 64; ++iteration) {
		const double positiveLower = (std::max)(lower, floor);
		const double middle = upper > positiveLower * 4.0 ? std::sqrt(positiveLower * upper) : (lower + upper) * 0.5;
		if (middle <= lower || middle >= upper) break;
		double lengthSq = 0.0;
		for (size_t i = 0; i < axes.size(); ++i) {
			const double coordinate = weighted[i] / (axisSq[i] + middle);
			lengthSq += coordinate * coordinate;
		}
		if (lengthSq > 1.0) lower = middle;
		else upper = middle;
	}
	const double lambda = (lower + upper) * 0.5;
	for (size_t i = 0; i < axes.size(); ++i) point[i] = center[i] * (axisSq[i] / (axisSq[i] + lambda));
	const auto difference = Subtract(center, point);
	return Dot(difference, difference) <= radius * radius * (1.0 + kContactTolerance);
}

// OBBの各係数を下限・自由・上限から選ぶ。各面・辺の中の最小点が範囲外なら棄却する。
bool BoxContact(const SpearSphere& shape, const ColliderSweepShape& target, const DVec& axes, DVec& point) {
	const auto offset = Subtract(ToDouble(target.center), ToDouble(shape.center));
	const auto half = ToDouble(target.halfSize);
	const auto x = ToDouble(target.axis[0]), y = ToDouble(target.axis[1]), z = ToDouble(target.axis[2]);
	const auto yz = Cross(y, z), zx = Cross(z, x), xy = Cross(x, y);
	const double determinant = Dot(x, yz);
	if (determinant == 0.0) return false;
	const DVec originInBox{Dot(offset, yz)/determinant, Dot(offset, zx)/determinant, Dot(offset, xy)/determinant};
	if (std::abs(originInBox[0]) <= half[0] && std::abs(originInBox[1]) <= half[1] &&
		std::abs(originInBox[2]) <= half[2]) {
		point = ToDouble(shape.center);
		return true;
	}
	const auto center = Divide(InAxes(offset, shape.axis), axes);
	std::array<DVec, 3> directions;
	for (size_t i = 0; i < directions.size(); ++i)
		directions[i] = Divide(InAxes(ToDouble(target.axis[i]), shape.axis), axes);
	for (size_t i = 0; i < center.size(); ++i) {
		const double extent = std::abs(directions[0][i]) * half[0] + std::abs(directions[1][i]) * half[1] +
			std::abs(directions[2][i]) * half[2];
		if (std::abs(center[i]) - extent > 1.0 + kContactTolerance) return false;
	}
	double bestDistance = (std::numeric_limits<double>::infinity)();
	DVec bestCoordinates{};
	for (int activeSet = 0; activeSet < 27; ++activeSet) {
		int state = activeSet;
		DVec coordinates{}, residual = center;
		std::array<size_t, 3> freeIndices{};
		size_t freeCount = 0;
		for (size_t axis = 0; axis < directions.size(); ++axis, state /= 3) {
			const int bound = state % 3;
			if (!bound) freeIndices[freeCount++] = axis;
			else {
				coordinates[axis] = bound == 1 ? -half[axis] : half[axis];
				AddScaled(residual, directions[axis], coordinates[axis]);
			}
		}
		if (freeCount == 3) continue; // OBB内部にある原点は先に評価済み。
		if (freeCount == 1) {
			const size_t i = freeIndices[0];
			coordinates[i] = -Dot(residual, directions[i]) / Dot(directions[i], directions[i]);
		} else if (freeCount == 2) {
			const size_t i = freeIndices[0], j = freeIndices[1];
			const auto cross = Cross(directions[i], directions[j]);
			const double det = Dot(cross, cross);
			if (!(det > 0.0)) continue;
			coordinates[i] = -Dot(Cross(residual, directions[j]), cross) / det;
			coordinates[j] = -Dot(Cross(directions[i], residual), cross) / det;
		}
		bool inBounds = true;
		for (size_t free = 0; free < freeCount; ++free) {
			const size_t i = freeIndices[free];
			inBounds &= std::abs(coordinates[i]) <= half[i];
			AddScaled(residual, directions[i], coordinates[i]);
		}
		const double distance = Dot(residual, residual);
		if (inBounds && distance < bestDistance) {
			bestDistance = distance;
			bestCoordinates = coordinates;
		}
	}
	if (bestDistance > 1.0 + kContactTolerance) return false;
	point = FromAxes(bestCoordinates, target.axis, ToDouble(target.center));
	return true;
}
}

bool ResolveSpearSphere(const Vector3& center, const Vector3& launchDirection, float radius,
	const Vector3& axisScale, float range, float time, SpearSphere& out) {
	if (!Finite(center) || !Finite(launchDirection) || !Finite(axisScale) ||
		!std::isfinite(radius) || !(radius > 0.0f) || !std::isfinite(range) || !(range > 0.0f) ||
		!std::isfinite(time) || time < 0.0f) return false;
	const double horizontal = std::hypot(double(launchDirection.x), double(launchDirection.z));
	if (!(horizontal > 0.0)) return false;
	const auto scale = ToDouble(axisScale);
	DVec halfAxes;
	for (size_t i = 0; i < halfAxes.size(); ++i) {
		halfAxes[i] = double(radius) * scale[i] * range;
		if (!(halfAxes[i] >= .001f) || halfAxes[i] > (std::numeric_limits<float>::max)()) return false;
	}
	const Vector3 forward{float(launchDirection.x / horizontal), 0.0f, float(launchDirection.z / horizontal)};
	const DVec extent{std::hypot(halfAxes[0] * forward.z, halfAxes[2] * forward.x),
		halfAxes[1], std::hypot(halfAxes[0] * forward.x, halfAxes[2] * forward.z)};
	const auto position = ToDouble(center);
	for (size_t i = 0; i < extent.size(); ++i)
		if (std::abs(position[i]) + extent[i] > (std::numeric_limits<float>::max)()) return false;
	out = {center, {{{forward.z, 0.0f, -forward.x}, {0.0f, 1.0f, 0.0f}, forward}},
		{float(halfAxes[0]), float(halfAxes[1]), float(halfAxes[2])}, time};
	return true;
}

bool IntersectSpearSphere(const SpearSphere& shape, const ColliderSweepShape& target, ColliderSweepHit& out) {
	if (!Positive(shape.halfAxes) || !Finite(shape.center) || !Finite(target.center)) return false;
	const auto axes = ToDouble(shape.halfAxes);
	auto point = ToDouble(shape.center);
	const auto offset = Subtract(ToDouble(target.center), point);
	double targetBound;
	if (target.type == Collider::Type::Sphere) {
		if (!(target.radius >= 0.0f) || !std::isfinite(target.radius)) return false;
		targetBound = target.radius;
	} else if (target.type == Collider::Type::OBB) {
		// 各軸の半辺長の和は回転に依存しない上界。Captureの軸長許容差も含める。
		targetBound = (double(target.halfSize.x) + target.halfSize.y + target.halfSize.z) * 1.001;
	} else return false;
	// 遠いHurtBoxにはローカル変換や反復を行わない。境界は精密判定へ渡す。
	const double outer = (*std::max_element(axes.begin(), axes.end()) + targetBound) * (1.0 + kContactTolerance);
	if (Dot(offset, offset) > outer * outer) return false;
	if (target.type == Collider::Type::Sphere) {
		const auto localCenter = InAxes(offset, shape.axis);
		DVec nearest{};
		if (!SphereContact(localCenter, target.radius, axes, nearest)) return false;
		point = FromAxes(nearest, shape.axis, point);
	} else {
		if (!BoxContact(shape, target, axes, point)) return false;
	}
	auto normal = Subtract(ToDouble(shape.center), point);
	double length = std::sqrt(Dot(normal, normal));
	if (!(length > 0.0)) {
		normal = Subtract(ToDouble(shape.center), ToDouble(target.center));
		length = std::sqrt(Dot(normal, normal));
	}
	for (double coordinate : point)
		if (!std::isfinite(coordinate) || std::abs(coordinate) > (std::numeric_limits<float>::max)()) return false;
	out = {0.0f,
		length > 0.0 ? Vector3{float(normal[0]/length), float(normal[1]/length), float(normal[2]/length)} : shape.axis[1],
		{float(point[0]), float(point[1]), float(point[2])}, true};
	return true;
}
bool TryNormalizeRotation(const Quaternion& rotation, Quaternion& out) {
	const double x = rotation.x, y = rotation.y, z = rotation.z, w = rotation.w;
	const double length = std::sqrt(x*x + y*y + z*z + w*w);
	if (!std::isfinite(length) || length <= 0.000001f) return false;
	out = {static_cast<float>(x / length), static_cast<float>(y / length),
		static_cast<float>(z / length), static_cast<float>(w / length)};
	return true;
}
bool Validate(const SceneAttackHitWindow& w, float duration, const std::string& shape, Issue& issue) {
	issue = {};
	if (w.geometryTrack.keys.empty()) return true;
	auto fail = [&](const char* code) { issue.code = code; return false; };
	if (w.payloadSource != "HitBox") return fail("Legacy");
	if (!std::isfinite(duration) || duration < 0) return fail("Time");
	if ((shape != "Box" && shape != "Sphere") || w.geometryTrack.shape != shape) return fail("Shape");
	float previous = -1;
	for (size_t i = 0; i < w.geometryTrack.keys.size(); ++i) {
		issue.key = i;
		const auto& k = w.geometryTrack.keys[i];
		if (!std::isfinite(k.time) || k.time < 0 || k.time > duration || k.time <= previous) return fail("Time");
		if (!Finite(k.offset) || (shape == "Box" ? !Positive(k.halfSize) : !std::isfinite(k.radius) || k.radius < .001f)) return fail("Value");
		Quaternion rotation;
		if (shape == "Box" && !TryNormalizeRotation(k.rotation, rotation)) return fail("Rotation");
		if (k.interpolation != "Linear" && k.interpolation != "Hold") return fail("Interpolation");
		previous = k.time;
	}
	issue = {};
	return true;
}
bool SampleTrack(const SceneAttackHitGeometryTrack& track, float time, Sample& out, Issue& issue) {
	issue = {};
	if (track.keys.empty() || !std::isfinite(time)) { issue.code = "Time"; return false; }
	const auto right = std::upper_bound(track.keys.begin(), track.keys.end(), time,
		[](float t, const SceneAttackHitGeometryKey& k) { return t < k.time; });
	const auto& left = right == track.keys.begin() ? track.keys.front() : *(right - 1);
	Sample result{track.shape, left.offset, left.halfSize, left.radius};
	if (track.shape == "Box" && !TryNormalizeRotation(left.rotation, result.rotation)) {
		issue.code = "Rotation"; return false;
	}
	if (right != track.keys.begin() && right != track.keys.end() && left.interpolation == "Linear") {
		// double中間値により、有限な両端の差がfloatでoverflowすることを避ける。
		const double u = (static_cast<double>(time) - left.time) / (static_cast<double>(right->time) - left.time);
		auto blend = [u](float a, float b) { return static_cast<float>((1.0 - u) * a + u * b); };
		auto vector = [&](Vector3 a, Vector3 b) { return Vector3{blend(a.x,b.x),blend(a.y,b.y),blend(a.z,b.z)}; };
		result.offset = vector(left.offset, right->offset);
		if (track.shape == "Box") {
			result.halfSize = vector(left.halfSize, right->halfSize);
			Quaternion end;
			if (!TryNormalizeRotation(right->rotation, end) ||
				!TryNormalizeRotation(Slerp(result.rotation, end, static_cast<float>(u)), result.rotation)) {
				issue.code = "Rotation"; return false;
			}
		} else result.radius = blend(left.radius, right->radius);
	}
	if (!Finite(result.offset) || (track.shape == "Box" ? !Positive(result.halfSize) : !std::isfinite(result.radius) || result.radius < .001f)) {
		issue.code = "Value"; return false;
	}
	out = result;
	return true;
}
}
