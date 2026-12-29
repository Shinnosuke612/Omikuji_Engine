// 役割: 敵出現の表示倍率と参加制限を、Scene内の各Systemへ値で渡す。
#pragma once
#include "../../engine/collision/Collider.h"
#include "../../engine/math/Matrix4x4.h"
#include "../../engine/scene/SceneDocument.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <compare>
#include <unordered_set>
#include <vector>

struct SceneSpawnVisual {
	uint64_t rootEntityId = 0;
	uint64_t activationSerial = 0;
	float scale = 1.0f;
};

// RuntimeSceneが所有するFrame snapshot。pointerを保持せず、内容世代の一致時だけ使う。
struct SceneSpawnFrame {
	uint64_t documentGeneration = 0;
	std::vector<SceneSpawnVisual> visuals;
	std::unordered_set<uint64_t> blockedEntityIds;
};

enum class SceneFiniteSpawnRun { Phase, OpeningMilestones, DistributedMilestones };

enum class SceneAmbushSiteKind { LegacyEntrance, Coordinates };

// 所有IDが同値でも、旧入口とDirectorの座標点を別の訪問として照合する。
struct SceneAmbushSiteKey {
	SceneAmbushSiteKind kind = SceneAmbushSiteKind::LegacyEntrance;
	uint64_t ownerId = 0, pointId = 0;
	auto operator<=>(const SceneAmbushSiteKey&) const = default;
};

struct SceneDistributedSpawnSettings {
	float minDistance = 0.0f, maxDistance = 0.0f;
	int concurrentLimit = 0;
};

// 描画直前の主カメラから採取する。シーン/表示元/投影の切替で連続サンプルを切る。
struct SceneDistributedSpawnView {
	uint64_t sceneInstance = 0, documentGeneration = 0, cameraEntity = 0, cameraPath = 0;
	bool firstPerson = false;
	float aspect = 0.0f;
	Matrix4x4 viewProjection{};
};

struct SceneDistributedSpawnWorld {
	Vector3 playerPosition{};
	std::vector<ColliderSweepShape> occupied;
	// 現在のRuntimeの静的世界を同期照会する。Update/Publishの呼出をまたいで保持しない。
	std::function<bool(const ColliderSweepShape&)> ambushStaticShapeClear;
	std::function<bool(uint64_t, const Vector3&)> ambushHasSupport;
};

struct SceneSpawnUpdateContext {
	float gameplayDeltaTime = 0.0f;
	float presentationDeltaTime = 0.0f;
	bool gameplayAllowed = true;
	std::vector<SceneSpawnPointKey> preparationSpawnPoints;
	std::unordered_set<uint64_t> blockedEntityIds;
	std::optional<SceneDistributedSpawnSettings> distributedSettings;
	std::optional<SceneDistributedSpawnWorld> distributedWorld;
	bool distributedSuspended = false;
};
