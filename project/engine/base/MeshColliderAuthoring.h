// 役割: Editorで静的メッシュの支持面・壁と、明示選択した既存Solidの置換候補を管理する。
#pragma once
#include "../scene/SceneDocument.h"
#include <filesystem>
#include <optional>
#include <vector>

class SceneCatalog;
namespace MeshColliderAuthoring {
enum class Issue {
	None,
	NoModel,
	Locked,
	Prefab,
	Special,
	InvalidTransform,
	ModelUnavailable,
	UnsupportedGeometry,
	ObliqueSurface,
	UncoveredSurface,
	ThinSurface,
	WorkLimit,
	LostSurface,
	TooManyBoxes,
	ProtectedChild,
	UnknownReferences,
	Overlap,
	AmbiguousFilter,
	Stale,
	ApplyFailed
};
struct Box {
	Vector3 center{}, half{};
	int axis = 1;
	int outward = 1;
};
enum class Change { Keep, Disable, Update, Remove };
struct Solid {
	uint64_t entity = 0, component = 0;
	std::string name;
	Box bounds;
	uint32_t layer = 0, mask = 0;
	bool generated = false, active = false, excluded = true, protectedSolid = false;
	bool aligned = false, canonical = false;
	Change change = Change::Keep;
};
struct PlannedBox {
	Box bounds;
	uint32_t layer = 0xffffffffu, mask = 0xffffffffu;
	uint64_t reuse = 0;
};
struct SurfaceIssue {
	Issue reason;
	Box face;
};
struct Row {
	uint64_t id = 0;
	std::string name, model;
	std::filesystem::path file;
	std::filesystem::file_time_type modified{};
	uintmax_t bytes = 0;
	std::vector<Box> boxes;
	// メッシュ候補は除外の切替後にも再利用する。確定した配置だけがplannedを持つ。
	std::vector<Box> openings, missing;
	std::vector<SurfaceIssue> surfaceIssues;
	std::vector<PlannedBox> planned;
	Vector3 worldScale{1, 1, 1};
	std::vector<Solid> solids;
	Issue geometryIssue = Issue::None;
	uint64_t problemSolid = 0;
	std::optional<Box> problemFace;
	Issue issue = Issue::None;
	bool selected = false;
};
struct Plan {
	std::vector<Row> rows;
	uint64_t root = 0, generation = 0, revision = 0;
	bool folder = false;
};
// 文書を変更せず、指定Entityまたはフォルダー直下の候補を生成する。
Plan Inspect(const SceneDocument& document, uint64_t root, bool folder, const SceneCatalog* catalog,
             const std::string& sceneId);
// 除外変更時と適用直前に同じ対応付け・保全検査を行う。保留時は診断と途中形状だけを残す。
void Resolve(Row& row);
// 選択全件の検証後に一度だけ文書へ反映する。失敗時は元文書を維持する。
Issue Apply(SceneDocument& document, const Plan& plan, uint64_t& failedRow, const SceneCatalog* catalog,
            const std::string& sceneId);
const char* Explain(Issue issue, bool japanese);
} // namespace MeshColliderAuthoring
