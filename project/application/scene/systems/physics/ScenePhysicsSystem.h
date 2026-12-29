// 役割: Sceneの物理Componentを実行状態へ反映し、物理ワールドを更新する。
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "../../SceneRuntimeObjectBinding.h"
#include "../../../../engine/physics/PhysicsWorld.h"
#include "../../../../engine/collision/Collider.h"
#include "../../../../engine/scene/SceneRunUpgradeRuntime.h"
#include "../../../../engine/scene/SceneMovementBounds.h"
#include <optional>

class Collider;
class Object3d;
class Player;
class SceneDocument;
struct SceneComponent;

struct SceneStaticRaycastHit {
	Vector3 position{};
	Vector3 normal{ 0.0f, 1.0f, 0.0f };
	float distance = 0.0f;
	// 成功時だけ有効。支持床を追跡する呼出側は同一Scene世代内で照合する。
	uint64_t entityId = 0;
};

// Frame内時刻（0..1）と要求開始からの累積world XZ変位。距離割合ではない。
struct SceneControlledMotionSample {
	float frameFraction = 0.0f;
	Vector3 offset{};
};

// 一Frameのworld XZ移動区間。要求/結果は値だけで、BodyはStep中にbindingsから解決する。
struct SceneControlledMotion {
	uint64_t ownerId = 0, serial = 0, targetId = 0, hitBoxId = 0;
	Vector3 displacement{};
	float activeBegin = 0.0f, activeEnd = 1.0f;
	// 空列は従来の一定速度。非空は2..65点、時刻昇順、両端はbegin/0とend/displacement。
	// 不正な列はStepがInvalidで停止する。経路に曲線名/敵の状態を持ち込まない。
	std::vector<SceneControlledMotionSample> samples;
};
struct SceneControlledContact {
	uint64_t ownerId = 0, serial = 0, hitBoxId = 0, hurtBoxId = 0;
	float fraction = 0.0f;
	Vector3 position{}, normal{};
};
struct SceneControlledMotionResult {
	uint64_t ownerId = 0, serial = 0, obstacleId = 0;
	float fraction = 1.0f, distance = 0.0f;
	bool stopped = false, invalid = false, wall = false;
	std::vector<SceneControlledContact> contacts;
};

// 同期点で採取した移動実体の値コピー。借用ポインタを含まず、そのFrame/内容世代だけで使う。
struct SceneMovementProbeShape {
	uint64_t entityId = 0, rootId = 0;
	ColliderSweepShape shape;
	bool valid = false, wall = true;
};
struct SceneMovementProbeSnapshot {
	uint64_t contentGeneration = 0, frameToken = 0;
	std::vector<SceneMovementProbeShape> shapes;
};
enum class SceneMovementProbeIssue { None, OwnerShape, TargetShape, InvalidShape, CollisionMask, NoHorizontalContact };
struct SceneMovementProbeResult {
	SceneMovementProbeIssue issue = SceneMovementProbeIssue::OwnerShape;
	float contactDistance = 0.0f, blockerDistance = 0.0f;
	uint64_t blockerId = 0;
	bool blocked = false, wall = false;
};

// PhysicsWorldを所有するが、Collider・PhysicsBody・Playerは外部から借用する。
// Object同期後にSyncSceneSettingsを呼び、Object破棄前にClearする必要がある。
class ScenePhysicsSystem {
public:
	// 全更新の要求を分割区間へ写像。累積経路を切り出し、区間内の0..1に変換する。
	static std::vector<SceneControlledMotion> SliceControlledMotions(
		const std::vector<SceneControlledMotion>& requests, float begin, float end);
	void ApplyBodyComponent(
		PhysicsBody& body,
		const SceneComponent& component,
		Object3d* object,
		Collider* collider,
		bool resetVelocity
	) const;
	// upgradesは呼出中だけ借用し、Player基礎移動速度に適用。保存設定へ書き戻さない。
	void SyncSceneSettings(
		const SceneDocument& document,
		Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		bool editing,
		const SceneRunUpgradeModifiers& upgrades = {}
	);
	// controlledは同Frameのworld XZ区間。既存の重力/通常移動後に連続接触を解き、結果だけを返す。
	// 不正形状/非可逆parentは当該突進を停止。resultsは初めにclearし、DamageやEntity追加は行わない。
	// movementは任意の同Frame観測。通った自発変位をローカル座標で積算し、境界復元を不連続として記録する。
	// walkingPlayerは戦闘や外力に上書きされていない通常のPlayer移動だけに指定する。
	void Step(
		Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		float deltaTime,
		bool playing,
		const SceneDocument* document = nullptr,
		const std::vector<SceneControlledMotion>& controlled = {},
		std::vector<SceneControlledMotionResult>* results = nullptr,
		SceneParticleMovementObservation* movement = nullptr,
		bool walkingPlayer = false
	);
	// Object同期後に採取する。Playerの行列は実Bodyへ一時同期し、借用行列を復元する。
	// document/設定/速度は変更しない。戻り値はSceneやColliderを所有・参照しない。
	SceneMovementProbeSnapshot CaptureMovementProbeSnapshot(const SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings, Player* player, uint64_t frameToken) const;
	// XZ上で対象の移動実体へ触れるまでの移動量と、その手前の遮蔽物を返す。
	// offsetは候補位置のworld並進。命中/Damageや将来の旋回・相手の移動は判定しない。
	static SceneMovementProbeResult ProbeTargetApproach(const SceneMovementProbeSnapshot& snapshot,
		uint64_t ownerId, uint64_t targetId, const Vector3& ownerOffset = {});
	// ワールド空間で球が静的Solidに触れず終点へ届くか。無効な照会はfalse。
	// 持ち上げ時だけ開始地点の床支持を許し、指定枝自身は照会から外せる。
	bool IsStaticSpherePathClear(const SceneDocument& document, const Vector3& from, const Vector3& to,
		float radius, uint64_t ignoreRoot = 0, bool allowInitialSupport = false) const;
	// ワールド形状を静的Solidへ照会し、最初の接触のfractionを返す。非接触はfalse。
	bool SweepStaticShape(const ColliderSweepShape& shape, const Vector3& displacement, float& fraction) const;
	// 正のPhysics step直後、接地したPlayerの足元にある静的な支持床を照会する。
	// PlayerのCollider／Body／位置は変更しない。動的な足場は対象外。
	bool TryGetPlayerStaticSupport(const PhysicsBody& body, SceneStaticRaycastHit& support) const;
	// Collider底面の中心をワールド座標で返す。空中でも拾得距離の計算に使える。
	bool TryGetBodyFootPosition(const PhysicsBody& body, Vector3& foot) const;
	// 撃破足元の直下から近い順に、支持とPlayer形状の余裕がある床をワールド座標で返す。
	// 呼出側は既に配置・予約された組の床だけを渡す。Playerの現在位置は配置の起点にしない。
	bool TryResolveMilestonePickupFloor(const SceneDocument& document, const SceneEntity& player,
		const PhysicsBody& body, const Vector3& deathFoot, std::span<const Vector3> occupied, Vector3& floor) const;
	// Bodyの倍率を掛ける前のワールド重力。
	const Vector3& GetGravity() const { return physicsWorld_.GetGravity(); }
	void ResetBodies(
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		const std::vector<uint64_t>& entityIds
	) const;
	// Static Colliderだけを対象にし、短命の地面Effectを動的Bodyへ重ねない。
	// 除外されたEntityの命中を飛ばし、残る最寄りのStatic Colliderを返す。
	bool RaycastStatic(
		const Vector3& origin,
		const Vector3& direction,
		float maxDistance,
		SceneStaticRaycastHit& outHit,
		const std::function<bool(uint64_t)>& ignoreEntity = {}
	) const;
	// 内容世代とPlayer IDが一致する確定済みの範囲だけを描画へ渡す。
	SceneMovementBoundsFrame MovementBoundsFrame(const SceneDocument& document, bool editing) const;
	const char* MovementBoundsIssue(const SceneDocument& document) const;
	void Clear();

private:
	bool ConstrainPlayer(Player& player, const SceneDocument& document, const SceneEntity& owner,
		const SceneComponent& component, bool* restoredPose = nullptr);
	// 姿勢と診断はRuntime専用。DocumentやColliderの借用ポインタを残さない。
	uint64_t boundsGeneration_ = 0, boundsOwner_ = 0;
	std::optional<Transform> boundsSafePose_;
	SceneMovementBoundsFrame boundsFrame_;
	const char* boundsIssue_ = nullptr;
	void ApplyPlayerBehavior(
		const SceneDocument& document,
		Player* player,
		const SceneRunUpgradeModifiers& upgrades
	) const;
	void ApplyPlayerPhysics(
		const SceneDocument& document,
		Player* player,
		const std::vector<SceneRuntimeObjectBinding>& bindings,
		bool editing
	) const;
	void ApplyWaterVolumes(
		const SceneDocument& document,
		Player* player
	) const;
	void RebuildStaticColliders(
		const SceneDocument& document,
		const std::vector<SceneRuntimeObjectBinding>& bindings
	);

	PhysicsWorld physicsWorld_;
	struct StaticCollider { uint64_t entityId; Collider* collider; };
	std::vector<StaticCollider> staticColliders_;
};
