// 役割: SceneDocumentの構造とCatalogをまたぐ参照を一括検証する。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

class SceneCatalog;
class SceneDocument;
struct SceneEntity;
struct SceneComponent;
struct SceneSpearComboSettings;
struct SceneSwordBackflipSettings;
struct SceneUpgradePoolEntry;
struct SceneAttackDefinition;
struct SceneParticleRule;
struct ParticleEffectDesc;
struct Vector3;

enum class SceneValidationSeverity {
	Warning,
	Error
};

struct SceneValidationIssue {
	SceneValidationSeverity severity = SceneValidationSeverity::Error;
	std::string sceneId;
	std::string filePath;
	uint64_t entityId = 0;
	std::string message;
};

class SceneValidator final {
public:
	// 地点のPrefab選択と開始前検証でルート・体当たり参照を照合する。報酬方式は成功時に返す。
	static bool IsAmbushEnemyPrefab(const std::string& reference, bool& guaranteed);
	// Editorと選択Runtimeが同じ参照/Writer/候補pool制約を使用。空文字は正常。
	static std::string UpgradeSelectionIssue(const SceneDocument& document, uint64_t panelId,
		const std::vector<SceneUpgradePoolEntry>* pool = nullptr);
	// 槍三段を適用する前の設定・武器内参照の検査。正常なら空文字列。
	static const char* SpearComboIssue(const SceneDocument&, const SceneEntity&, const SceneComponent&,
		const SceneSpearComboSettings&);
	// 武器に実在する攻撃へ解決できるPlayer Stateだけを返す。戻り値は武器の攻撃定義を借用。
	static const SceneAttackDefinition* SwordBackflipStateAttack(const SceneEntity& player,
		const SceneComponent& weaponAttackSet, std::string_view stateName);
	// 独立した武器Prefabは内部参照を検証し、Playerが指定されたときにStateの対応も検証する。
	static const char* SwordBackflipIssue(const SceneComponent&, const SceneSwordBackflipSettings&,
		const SceneEntity* player = nullptr);
	// 同じ武器の放出区間と発生点を検証。素材ロードは呼出側で共有する。
	static const char* WeaponAttackEmissionIssue(const SceneEntity&, const SceneComponent* attackSet, const SceneParticleRule&);
	static bool SupportsWeaponAttackEmission(const ParticleEffectDesc&);
	// 比率は既存のSphere形状評価と同じ制約を使う。空文字列は正常。
	static const char* SpearSphereAxisIssue(const SceneDocument&, const SceneEntity&, const SceneComponent&,
		const SceneAttackDefinition&, const Vector3&);
	// 候補の全地点が開幕スポナーとして使えるかを返す。分散の群予算・上限はDirector側で検証する。
	static bool IsKillMilestoneOpeningSpawner(const SceneDocument&, const SceneEntity&, bool distributed = false);
	// editedId指定時は選択した参照の妥当性だけを確認し、残りの未設定項目は許容する。
	static const char* GameCameraOptionsIssue(const SceneDocument&, const SceneEntity&, const SceneComponent&, uint64_t editedId = 0);
	static bool ValidateDocument(
		const SceneDocument& document,
		const SceneCatalog* catalog,
		const std::string& sceneId,
		const std::string& filePath,
		std::vector<SceneValidationIssue>& issues
	);
	static bool ValidateCatalog(
		const SceneCatalog& catalog,
		std::vector<SceneValidationIssue>& issues
	);
	static std::string FormatIssues(
		const std::vector<SceneValidationIssue>& issues,
		size_t maxIssueCount = 12
	);
};
