// 役割: Sceneのファイル読取と、参照元から独立した描画専用候補の作成を行う。
#include "SceneDocumentRead.h"
#include "SceneDocument.h"
#include "SceneDocumentMigrator.h"
#include "SceneEntityQuery.h"
#include "SceneTransformResolver.h"
#include "../math/Math.h"
#include "../utility/StringUtility.h"
#include <algorithm>
#include <stdexcept>
#include <cmath>
#include <fstream>
#include <exception>
#include <unordered_map>
#include <unordered_set>

struct SceneDocumentRead::Data {
	std::string path;
	nlohmann::json root;
};
SceneDocumentRead::SceneDocumentRead() : data_(std::make_unique<Data>()) {}
SceneDocumentRead::~SceneDocumentRead() = default;
const std::string& SceneDocumentRead::SourcePath() const noexcept { return data_->path; }
nlohmann::json SceneDocumentRead::CopyRoot() const { return data_->root; }

bool TryReadSceneDocument(const std::string& path,
	std::unique_ptr<SceneDocumentRead>& out, std::string& diagnostic) {
	bool invalidJson = false;
	return SceneDocumentRead::Read(path, out, diagnostic, invalidJson);
}

bool SceneDocumentRead::Read(const std::string& path,
	std::unique_ptr<SceneDocumentRead>& out, std::string& diagnostic, bool& invalidJson) {
	invalidJson = false;
	try {
		std::ifstream input(StringUtility::ToPath(path), std::ios::binary);
		if (path.empty() || !input.is_open()) {
			diagnostic = "Scene file could not be opened: " + path;
			return false;
		}
		auto candidate = std::unique_ptr<SceneDocumentRead>(new SceneDocumentRead());
		candidate->data_->path = path;
		candidate->data_->root = nlohmann::json::parse(input);
		diagnostic.clear();
		out.swap(candidate);
		return true;
	} catch (const nlohmann::json::exception& exception) {
		invalidJson = true;
		diagnostic = "Scene JSON is invalid: ";
		diagnostic += exception.what();
		return false;
	} catch (const std::exception& exception) {
		diagnostic = "Scene JSON is invalid: ";
		diagnostic += exception.what();
		return false;
	}
}

namespace {
	using Json = nlohmann::json;

	// 符号付きの負数を巨大な安定IDとして受け取らない。0は親なしの場合だけ許可する。
	bool ReadEntityId(const Json& value, uint64_t& id) {
		if (!value.is_number_integer() ||
			(!value.is_number_unsigned() && value.get<int64_t>() < 0)) return false;
		id = value.get<uint64_t>();
		return true;
	}

	uint64_t ReadVisualEntityId(const Json& value) {
		uint64_t id = 0;
		if (!ReadEntityId(value, id) || id == 0) throw std::invalid_argument("visualReference requires positive entity IDs");
		return id;
	}

	bool MakeVisualBranchRoot(Json& source, const std::vector<uint64_t>& rootIds,
		Json& visual, std::string& diagnostic) {
		bool migrated = false;
		if (!SceneDocumentMigrator::Migrate(source, migrated, diagnostic)) return false;
		const auto entities = source.find("entities");
		if (entities == source.end() || !entities->is_array() || rootIds.empty()) {
			diagnostic = "The referenced scene needs an entity list and at least one selected root";
			return false;
		}
		std::unordered_map<uint64_t, uint64_t> parents;
		std::unordered_map<uint64_t, std::vector<uint64_t>> children;
		for (const auto& entity : *entities) {
			uint64_t id = 0, parent = 0;
			if (!entity.is_object() || !entity.contains("id") || !ReadEntityId(entity.at("id"), id) || !id ||
				(entity.contains("parentId") && !ReadEntityId(entity.at("parentId"), parent)) ||
				!parents.emplace(id, parent).second) {
				diagnostic = "The referenced scene contains a missing, invalid, or duplicate entity ID";
				return false;
			}
			children[parent].push_back(id);
		}
		std::unordered_set<uint64_t> included;
		for (uint64_t root : rootIds) {
			if (!parents.contains(root)) {
				diagnostic = "Referenced scenery root #" + std::to_string(root) + " was not found";
				return false;
			}
			// 選択根より上は変換と有効状態だけにする。祖先のモデルや兄弟は含めない。
			std::unordered_set<uint64_t> lineage;
			for (uint64_t id = root; id;) {
				const auto it = parents.find(id);
				if (it == parents.end() || !lineage.insert(id).second) {
					diagnostic = "Invalid parent chain for scenery root #" + std::to_string(root);
					return false;
				}
				included.insert(id);
				id = it->second;
			}
		}
		std::unordered_set<uint64_t> inBranch;
		std::vector<uint64_t> pending(rootIds);
		while (!pending.empty()) {
			const uint64_t id = pending.back();
			pending.pop_back();
			if (!inBranch.insert(id).second) continue;
			const auto it = children.find(id);
			if (it != children.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
		}
		// Rendererを持たない衝突専用の葉を除く。親を遡るため、原本上の配列順には依存しない。
		for (const auto& entity : *entities) {
			uint64_t id = entity.at("id").get<uint64_t>();
			if (!inBranch.contains(id) || !entity.contains("components")) continue;
			const auto& components = entity.at("components");
			if (!components.is_array()) {
				diagnostic = "Invalid components on scenery entity #" + std::to_string(id);
				return false;
			}
			for (const auto& comp : components) {
				if (!comp.is_object() || comp.value("type", std::string{}) != "MeshRenderer") continue;
				while (id && included.insert(id).second) id = parents.at(id);
				break;
			}
		}
		visual = {{"version", SceneDocumentMigrator::kCurrentVersion}, {"entities", Json::array()}};
		for (const auto& entity : *entities) {
			const uint64_t id = entity.at("id").get<uint64_t>();
			if (!included.contains(id)) continue;
			Json copy = {{"id", id}, {"parentId", parents.at(id)}, {"locked", true}, {"components", Json::array()}};
			for (const char* key : {"name", "active", "folder", "transform"}) {
				if (entity.contains(key)) copy[key] = entity.at(key);
			}
			if (inBranch.contains(id) && entity.contains("components")) {
				for (const auto& comp : entity.at("components")) {
					if (comp.is_object() && comp.value("type", std::string{}) == "MeshRenderer") {
						copy["components"].push_back(comp);
						// 旧MeshRendererのパスはEntityにある。enabledや材質はComponentをそのまま使う。
						if (entity.contains("modelPath")) copy["modelPath"] = entity.at("modelPath");
					}
				}
			}
			visual["entities"].push_back(std::move(copy));
		}
		return true;
	}
}

std::optional<SceneVisualReference> ReadSceneVisualReference(const nlohmann::json& root) {
	const auto found = root.find("visualReference");
	if (found == root.end()) return std::nullopt;
	const auto& settings = *found;
	SceneVisualReference ref;
	ref.sourceSceneId = settings.at("sourceSceneId").get<std::string>();
	const auto& roots = settings.at("rootEntityIds");
	if (ref.sourceSceneId.empty() || !roots.is_array() || roots.empty()) {
		throw std::invalid_argument("visualReference requires a source scene and at least one hierarchy root");
	}
	for (const auto& value : roots) {
		const auto id = ReadVisualEntityId(value);
		if (std::find(ref.rootEntityIds.begin(), ref.rootEntityIds.end(), id) != ref.rootEntityIds.end()) {
			throw std::invalid_argument("visualReference contains duplicate hierarchy roots");
		}
		ref.rootEntityIds.push_back(id);
	}
	ref.surfaceEntityId = ReadVisualEntityId(settings.at("surfaceEntityId"));
	ref.shotRootId = ReadVisualEntityId(settings.at("shotRootId"));
	const auto& point = settings.at("surfacePoint");
	if (!point.is_array() || point.size() != 3) throw std::invalid_argument("visualReference surfacePoint requires XYZ");
	ref.surfacePoint = {point.at(0).get<float>(), point.at(1).get<float>(), point.at(2).get<float>()};
	if (!std::isfinite(ref.surfacePoint.x) || !std::isfinite(ref.surfacePoint.y) ||
		std::abs(ref.surfacePoint.x) > 1.0f || std::abs(ref.surfacePoint.y) > 1.0f || ref.surfacePoint.z != -1.0f) {
		throw std::invalid_argument("visualReference surfacePoint must lie on the local -Z face");
	}
	return ref;
}

void WriteSceneVisualReference(nlohmann::json& root, const std::optional<SceneVisualReference>& reference) {
	if (!reference) return;
	const auto& ref = *reference;
	root["visualReference"] = {{"sourceSceneId", ref.sourceSceneId}, {"rootEntityIds", ref.rootEntityIds},
		{"surfaceEntityId", ref.surfaceEntityId}, {"shotRootId", ref.shotRootId},
		{"surfacePoint", {ref.surfacePoint.x, ref.surfacePoint.y, ref.surfacePoint.z}}};
}

bool TryReadSceneVisualBranches(const std::string& resolvedSourcePath, const std::vector<uint64_t>& sourceRootIds,
	std::unique_ptr<SceneDocumentRead>& out, std::string& diagnostic) {
	std::unique_ptr<SceneDocumentRead> candidate;
	if (!TryReadSceneDocument(resolvedSourcePath, candidate, diagnostic)) return false;
	try {
		Json visual;
		if (!MakeVisualBranchRoot(candidate->data_->root, sourceRootIds, visual, diagnostic)) {
			diagnostic = resolvedSourcePath + ": " + diagnostic;
			return false;
		}
		candidate->data_->root = std::move(visual);
		out.swap(candidate);
		diagnostic.clear();
		return true;
	} catch (const std::exception& exception) {
		diagnostic = resolvedSourcePath + ": " + exception.what();
		return false;
	}
}

bool TryResolveSceneVisualAnchor(const SceneDocument& visual, uint64_t sourceEntityId, const Vector3& localFacePoint,
	QuaternionTransform& out, std::string& diagnostic) {
	auto fail = [&](const char* reason) {
		diagnostic = "Scenery anchor #" + std::to_string(sourceEntityId) + ": " + reason;
		return false;
	};
	auto finite = [](const Vector3& value) {
		return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
	};
	if (!finite(localFacePoint) || std::abs(localFacePoint.x) > 1.0f ||
		std::abs(localFacePoint.y) > 1.0f || localFacePoint.z != -1.0f) {
		return fail("the point is outside the local south face of the cube");
	}
	const SceneEntity* anchor = visual.FindEntity(sourceEntityId);
	const auto* mesh = anchor ? SceneEntityQuery::FindEnabledComponent(*anchor, "MeshRenderer") : nullptr;
	if (!mesh || !SceneEntityQuery::IsEntityActiveInHierarchy(visual, *anchor) ||
		(mesh->modelPath != "Cube.obj" && !mesh->modelPath.ends_with("/Cube.obj") && !mesh->modelPath.ends_with("\\Cube.obj"))) {
		return fail("an active cube mesh inside the selected branches is required");
	}
	const Matrix4x4 world = SceneTransformResolver::ResolveSceneWorldMatrix(visual, *anchor);
	const Vector3 x{world.m[0][0], world.m[0][1], world.m[0][2]};
	const Vector3 y{world.m[1][0], world.m[1][1], world.m[1][2]};
	const Vector3 z{world.m[2][0], world.m[2][1], world.m[2][2]};
	const Vector3 origin{world.m[3][0], world.m[3][1], world.m[3][2]};
	const Vector3 point = Math::Add(Math::Add(origin, Math::Multiply(x, localFacePoint.x)),
		Math::Add(Math::Multiply(y, localFacePoint.y), Math::Multiply(z, localFacePoint.z)));
	// 非一様拡縮でせん断が入る場合、変換後のz軸は面の法線ではない。
	// 2本の面接線から法線を求め、内向きに揃えてから等倍の回転だけを渡す。
	const Vector3 up = Math::Normalize(y);
	Vector3 normal = Math::Cross(Math::Normalize(x), up);
	const float facing = Math::Dot(normal, Math::Normalize(z));
	if (!finite(point) || !std::isfinite(facing) || std::abs(facing) < 1.0e-6f) {
		return fail("the wall face has a non-finite or degenerate world transform");
	}
	if (facing < 0.0f) normal = Math::Multiply(normal, -1.0f);
	out = {{1.0f, 1.0f, 1.0f}, MakeLookRotationQuaternion(normal, up), point};
	diagnostic.clear();
	return true;
}
