// 役割: 攻撃判定キーを値だけで検証・評価する。Document/Runtime/編集状態を所有しない。
#pragma once
#include <array>
#include "SceneDocument.h"

struct ColliderSweepShape;
struct ColliderSweepHit;

namespace SceneAttackHitGeometryEvaluator {
struct Issue { std::string code; size_t key = 0; };
struct Sample { std::string shape; Vector3 offset{}, halfSize{}; float radius = 0; Quaternion rotation{0, 0, 0, 1}; };
// Boxキーを単位Quaternionへ変換する。非有限・ゼロ近傍は失敗し、outを変更しない。
bool TryNormalizeRotation(const Quaternion& rotation, Quaternion& out);
// 空trackは固定値互換。非空trackは秒/ローカル値/形状を検証し、原本を変更しない。
bool Validate(const SceneAttackHitWindow& window, float duration, const std::string& shape, Issue& issue);
// 検証済みの非空trackを絶対秒で評価。非有限入力/結果では失敗し、outを変更しない。
bool SampleTrack(const SceneAttackHitGeometryTrack& track, float time, Sample& out, Issue& issue);

struct SpearSphere {
	Vector3 center;
	std::array<Vector3, 3> axis;
	Vector3 halfAxes;
	float time;
};
// 射出の水平左右・世界上下・水平前後へ、評価済み半径×比率×射程倍率を適用する。
// 入力が無効な場合や半軸が0.001未満の場合、outを変更しない。
bool ResolveSpearSphere(const Vector3& center, const Vector3& launchDirection, float radius,
	const Vector3& axisScale, float range, float time, SpearSphere& out);
// 解決済みの形状とCapture済みの静止Sphere／OBBを比較し、接触時のみ遮蔽用の世界接触点と法線を返す。
bool IntersectSpearSphere(const SpearSphere& shape, const ColliderSweepShape& target, ColliderSweepHit& out);
}
