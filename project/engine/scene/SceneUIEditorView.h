// 役割: UI編集Scene Viewだけに適用するUI編集表示の値と、非破壊の表示条件を共有する。
#pragma once
#include <cstdint>
#include <unordered_set>
#include "SceneDocument.h"
#include "SceneEntityQuery.h"
#include "SceneUILayout.h"

struct SceneUIEditorView {
	enum class Scope { All, Panel, Text, Canvas };
	uint64_t generation = 0, revision = 0, panelId = 0, textId = 0;
	uint64_t canvasId = 0, imageId = 0;
	Scope scope = Scope::Panel;
	bool showBounds = true;

	// メニューと文字の従来優先順を使い、それらに属さない画像は所属Canvasを表示する。
	static SceneUIEditorView ForEntity(const SceneDocument& document, const SceneEntity& entity) {
		using SceneEntityQuery::FindComponent;
		SceneUIEditorView view;
		if (entity.folder) return view;
		if (FindComponent(entity, "TextRenderer")) view.textId = entity.id;
		else if (const auto* item = FindComponent(entity, "MenuItem")) {
			const auto* label = document.FindEntity(item->menuLabelEntityId ? item->menuLabelEntityId : entity.id);
			if (label && FindComponent(*label, "TextRenderer")) view.textId = label->id;
		}
		uint64_t canvas = 0;
		const auto* node = &entity;
		for (size_t depth = 0; node && depth < document.GetEntities().size(); ++depth) {
			if (FindComponent(*node, "MenuPanel")) { view.panelId = node->id; break; }
			if (!canvas && FindComponent(*node, "UICanvas")) canvas = node->id;
			node = document.FindEntity(node->parentId);
		}
		if (!view.textId && (canvas || view.panelId) && FindComponent(entity, "UITransform") && FindComponent(entity, "SpriteRenderer"))
			view.imageId = entity.id;
		if (!view.panelId && !view.textId && (view.imageId || canvas == entity.id)) view.canvasId = canvas;
		view.scope = view.panelId ? Scope::Panel : view.canvasId ? Scope::Canvas : Scope::Text;
		return view;
	}

	uint64_t TargetId() const {
		if (textId) return textId;
		if (imageId) return imageId;
		return panelId ? panelId : canvasId;
	}
	bool SameTarget(const SceneUIEditorView& other) const {
		return panelId == other.panelId && textId == other.textId && canvasId == other.canvasId && imageId == other.imageId;
	}
	bool Matches(const SceneDocument& document) const {
		return generation != 0 && generation == document.GetContentGeneration() &&
			revision == document.GetRevision();
	}
	bool Isolated() const { return generation != 0 && scope != Scope::All; }
	bool InPanel(const SceneDocument& document, uint64_t id) const {
		return panelId && (id == panelId || document.IsDescendantOf(id, panelId));
	}
	bool InCanvas(const SceneDocument& document, uint64_t id) const {
		const auto* node = document.FindEntity(id);
		for (size_t depth = 0; node && depth < document.GetEntities().size(); ++depth) {
			if (SceneEntityQuery::FindComponent(*node, "MenuPanel")) return false;
			if (SceneEntityQuery::FindComponent(*node, "UICanvas")) return node->id == canvasId;
			node = document.FindEntity(node->parentId);
		}
		return false;
	}
	bool Allows(const SceneDocument& document, uint64_t id) const {
		if (scope == Scope::Text) return id == textId;
		if (scope == Scope::Panel) return InPanel(document, id);
		if (scope == Scope::Canvas) return InCanvas(document, id);
		// 全体表示でも、明示したPanel以外のMenu枝は開かない。
		std::unordered_set<uint64_t> visited;
		for (const auto* node = document.FindEntity(id); node && visited.insert(node->id).second;
			node = document.FindEntity(node->parentId)) {
			if (SceneEntityQuery::FindComponent(*node, "MenuPanel")) return node->id == panelId;
		}
		return true;
	}

	// 複製の表示経路だけを補う。値の妥当性や親子構造はResolverに委ねる。
	// Matchesは複製前のDocumentに対して呼ぶ（Document copyで内容世代が変わる）。
	void PrepareDisplay(SceneDocument& copy) const {
		std::unordered_set<uint64_t> visited;
		for (auto* node = copy.FindEntity(TargetId());
			node && visited.insert(node->id).second; node = copy.FindEntity(node->parentId)) {
			node->active = true;
			for (auto& component : node->components) {
				if (component.type == "UITransform" || (node->id == textId && component.type == "TextRenderer") ||
					(node->id == imageId && component.type == "SpriteRenderer") ||
					(node->id == canvasId && component.type == "UICanvas"))
					component.enabled = true;
			}
		}
	}
};
