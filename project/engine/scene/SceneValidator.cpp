// 役割: Entity ID、Hierarchy、Entity参照、Scene遷移先の整合性を検証する。
#include "SceneAttackHitGeometryEvaluator.h"
#include "SceneValidator.h"

#include "SceneCatalog.h"
#include "SceneDocument.h"
#include "SceneEntityQuery.h"
#include "SceneTransformResolver.h"
#include "SceneUILayout.h"
#include "SceneMenuLayout.h"
#include "SceneInputKey.h"
#include "ScenePrefabAnimationEvaluator.h"
#include "../Audio/Audio.h"
#include "../3d/ModelManager.h"
#include "../3d/Model.h"
#include "../particle/ParticleEffectResource.h"
#include "../utility/EditableResourcePath.h"
#include "../utility/StringUtility.h"

#include <algorithm>
#include <array>
#include <limits>
#include <exception>
#include <cmath>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

const char* SceneValidator::GameCameraOptionsIssue(const SceneDocument& document, const SceneEntity& owner,
	const SceneComponent& settings, uint64_t editedId) {
	using namespace SceneEntityQuery;
	const auto* panel = FindEnabledComponent(owner, "MenuPanel");
	if (std::count_if(owner.components.begin(), owner.components.end(), [](const auto& c) {
		return c.type == "GameCameraOptions";
	}) > 1) return "MenuRuntime:CameraOptionsDuplicate";
	const auto visibleOverlay = [&](uint64_t id) {
		SceneUILayout::Layout layout;
		return SceneUILayout::Resolve(document, id, layout) && layout.visible && layout.renderSpace == "ScreenOverlay";
	};
	if (!panel || panel->menuInitiallyOpen || panel->menuInputMode != "Standard" ||
		panel->menuCancelMode != "Close" || !visibleOverlay(owner.id)) return "MenuRuntime:CameraOptionsPanel";
	// メニュースタックに積むパネルは、別パネルの子として配置しない。
	const auto* parent = document.FindEntity(owner.parentId);
	for (size_t depth = 0; parent && depth <= document.GetEntities().size(); ++depth) {
		if (FindComponent(*parent, "MenuPanel")) return "MenuRuntime:CameraOptionsPanel";
		parent = document.FindEntity(parent->parentId);
	}

	const auto items = [](const SceneComponent& options) {
		return std::array<uint64_t, 7>{options.cameraOptionsSensitivityItemId, options.cameraOptionsInvertPitchItemId,
			options.cameraOptionsInvertYawItemId, options.cameraOptionsDefaultsItemId,
			options.cameraOptionsApplyItemId, options.cameraOptionsBackItemId, options.cameraOptionsHpDisplayItemId};
	};
	const auto ids = items(settings);
	const auto check = [editedId](uint64_t id) { return !editedId || id == editedId; };
	// 子の項目・文字は別のMenuPanelをまたげない。閉じたパネルの保存時にも所属は変わらない。
	const auto belongsToPanel = [&](uint64_t id) {
		for (size_t depth = 0; id && depth <= document.GetEntities().size(); ++depth) {
			const auto* entity = document.FindEntity(id);
			if (!entity) return false;
			if (id == owner.id) return true;
			if (!entity->active || FindComponent(*entity, "MenuPanel")) return false;
			id = entity->parentId;
		}
		return false;
	};
	const auto labelId = [&](uint64_t id) -> uint64_t {
		const auto* entity = document.FindEntity(id);
		const auto* item = entity ? FindEnabledComponent(*entity, "MenuItem") : nullptr;
		return item ? (item->menuLabelEntityId ? item->menuLabelEntityId : id) : 0;
	};
	const auto validText = [&](uint64_t id) {
		const auto* entity = document.FindEntity(id);
		const auto* text = entity ? FindEnabledComponent(*entity, "TextRenderer") : nullptr;
		if (!text || !belongsToPanel(id)) return false;
		if (!SceneUILayout::IsUIEntity(document, *entity)) return text->textRenderSpace == "ScreenOverlay";
		return visibleOverlay(id);
	};

	std::unordered_map<uint64_t, size_t> registrations;
	for (const auto& entity : document.GetEntities()) {
		const auto* menu = FindComponent(entity, "MenuPanel");
		if (menu) for (auto id : menu->menuItemEntityIds) ++registrations[id];
	}
	std::unordered_set<uint64_t> checkedTexts;
	std::vector<uint64_t> allTexts;
	for (size_t itemIndex = 0; itemIndex < ids.size(); ++itemIndex) {
		const auto id = ids[itemIndex];
		if (!id) {
			if (!editedId && itemIndex != ids.size() - 1) return "MenuRuntime:CameraOptionsMissing";
			continue;
		}
		const auto* entity = document.FindEntity(id);
		const auto* item = entity ? FindEnabledComponent(*entity, "MenuItem") : nullptr;
		const auto label = labelId(id);
		if (check(id)) {
			if (std::count(ids.begin(), ids.end(), id) != 1 || settings.cameraOptionsStatusTextId == id)
				return "MenuRuntime:CameraOptionsDuplicate";
			if (!item || !item->menuInteractable || id == owner.id || !belongsToPanel(id) ||
				!visibleOverlay(id) || registrations[id] != 1 ||
				std::count(panel->menuItemEntityIds.begin(), panel->menuItemEntityIds.end(), id) != 1)
				return "MenuRuntime:CameraOptionsItem";
			if (!validText(label) || (label != id && !document.IsDescendantOf(label, id)))
				return "MenuRuntime:CameraOptionsLabel";
			checkedTexts.insert(label);
		}
		if (label) allTexts.push_back(label);
	}
	const auto status = settings.cameraOptionsStatusTextId;
	if (check(status)) {
		if (!status) return "MenuRuntime:CameraOptionsMissing";
		if (!validText(status)) return "MenuRuntime:CameraOptionsStatus";
		if (std::find(ids.begin(), ids.end(), status) != ids.end()) return "MenuRuntime:CameraOptionsDuplicate";
		checkedTexts.insert(status);
	}
	if (status) allTexts.push_back(status);
	for (auto id : checkedTexts)
		if (std::count(allTexts.begin(), allTexts.end(), id) != 1) return "MenuRuntime:CameraOptionsLabel";

	// Runtimeが受理する決定通知と、動的に書き換える文字を他の機能に兼用しない。
	for (const auto& source : document.GetEntities()) for (const auto& component : source.components) {
		if (!component.enabled) continue;
		if (component.type == "GamePause" && (source.id == owner.id || component.gamePausePanelEntityId == owner.id))
			return "MenuRuntime:CameraOptionsPause";
		if (component.type == "EventTrigger") for (const auto& binding : component.eventBindings) {
			if (binding.executionDomain != "UI" || binding.actions.empty()) continue;
			if ((binding.triggerType == "OnMenuItemConfirmed" && binding.targetEntityId && check(binding.targetEntityId) &&
				std::find(ids.begin(), ids.end(), binding.targetEntityId) != ids.end()) ||
				(binding.triggerType == "OnMenuCancelled" && binding.targetEntityId == owner.id))
				return "MenuRuntime:CameraOptionsEvent";
		}
		if (component.type == "StatTextDisplay" && checkedTexts.contains(source.id)) return "MenuRuntime:CameraOptionsWriter";
		if (component.type == "GameFlowDirector") for (auto id : {component.gameFlowIntroTextEntityId,
			component.gameFlowCountdownTextEntityId, component.gameFlowPhaseTextEntityId, component.gameFlowTimerTextEntityId,
			component.gameFlowRemainingTextEntityId, component.gameFlowResultTimeTextEntityId})
			if (checkedTexts.contains(id)) return "MenuRuntime:CameraOptionsWriter";
		if (component.type == "WeaponHud" && (checkedTexts.contains(component.weaponHudPickupPromptEntityId) ||
			checkedTexts.contains(component.weaponHudLastHitTextEntityId))) return "MenuRuntime:CameraOptionsWriter";
		if (component.type == "UpgradeSelection") for (const auto& slot : component.upgradeSlots) {
			if (checkedTexts.contains(slot.summaryTextEntityId) || checkedTexts.contains(slot.titleTextEntityId) ||
				checkedTexts.contains(slot.descriptionTextEntityId)) return "MenuRuntime:CameraOptionsWriter";
		}
		if (component.type == "PostProcessProfileManager") {
			if (checkedTexts.contains(component.postProcessStatusTextEntityId)) return "MenuRuntime:CameraOptionsWriter";
			if (!component.postProcessStatusTextEntityId && !component.postProcessStatusTextEntityName.empty())
				for (auto id : checkedTexts)
					if (document.FindEntity(id)->name == component.postProcessStatusTextEntityName) return "MenuRuntime:CameraOptionsWriter";
		}
		if (component.type == "GameCameraOptions" && source.id != owner.id) {
			if (checkedTexts.contains(component.cameraOptionsStatusTextId)) return "MenuRuntime:CameraOptionsWriter";
			for (auto id : items(component))
				if (checkedTexts.contains(labelId(id))) return "MenuRuntime:CameraOptionsWriter";
		}
	}
	return "";
}

std::string SceneValidator::UpgradeSelectionIssue(const SceneDocument& document, uint64_t panelId,
	const std::vector<SceneUpgradePoolEntry>* pool) {
	using namespace SceneEntityQuery;
	auto component = [&](uint64_t id, const char* type) -> const SceneComponent* {
		const auto* e = document.FindEntity(id);
		if (!e || !IsEntityActiveInHierarchy(document, *e)) return nullptr;
		if (std::count_if(e->components.begin(), e->components.end(), [type](const auto& c) { return c.type == type; }) != 1) return nullptr;
		return FindEnabledComponent(*e, type);
	};
	const auto* selection = component(panelId, "UpgradeSelection");
	const auto* menu = component(panelId, "MenuPanel");
	const auto* pause = component(panelId, "GamePause");
	if (!selection || !menu || !pause || menu->menuLayoutMode != "CanvasItems" || menu->menuInputMode != "Pointer" ||
		menu->menuInitiallyOpen || menu->menuCancelMode != "None" || pause->gamePausePanelEntityId != panelId || pause->gamePauseBgm)
		return "UpgradeSelection:Panel";
	const auto* player = document.FindEntityByName("Player");
	const auto* definitions = component(selection->upgradePlayerEntityId, "RunUpgrade");
	if (!player || player->id != selection->upgradePlayerEntityId || !definitions ||
		!component(player->id, "PlayerBehavior") || !component(player->id, "Health")) return "UpgradeSelection:Player";
	std::unordered_map<std::string, bool> flightAttackById;
	for (const auto& entry : definitions->runUpgradeEntries) {
		const bool flightAttack = entry.effect == SceneRunUpgradeDefinition::kWeaponFlightAttackEffect;
		if (*entry.ValidationIssue() || entry.name.empty() || !flightAttackById.emplace(entry.id, flightAttack).second)
			return "UpgradeSelection:Definitions";
	}
	auto below = [&](uint64_t id, uint64_t root) { return id != root && document.IsDescendantOf(id, root); };
	auto item = [&](uint64_t id) {
		const auto* c = component(id, "MenuItem");
		if (!c || !c->menuInteractable || !below(id, panelId) ||
			std::count(menu->menuItemEntityIds.begin(), menu->menuItemEntityIds.end(), id) != 1) return false;
		const auto* e = document.FindEntity(id);
		for (size_t depth = 0; e && e->id != panelId && depth <= document.GetEntities().size(); ++depth) {
			if (e->id != id && FindComponent(*e, "MenuPanel")) return false;
			e = document.FindEntity(e->parentId);
		}
		return true;
	};
	const auto details = selection->upgradeDetailsItemEntityId;
	if (!item(selection->upgradeConfirmItemEntityId)) return "UpgradeSelection:Slots";
	if (menu->menuItemEntityIds.size() != (details ? 5u : 4u))
		return details ? "UpgradeSelection:Details" : "UpgradeSelection:Slots";
	SceneUILayout::Layout confirmLayout;
	if (!component(selection->upgradeConfirmItemEntityId, "UITransform") ||
		!SceneUILayout::Resolve(document, selection->upgradeConfirmItemEntityId, confirmLayout) ||
		!confirmLayout.visible || confirmLayout.renderSpace != "ScreenOverlay") return "UpgradeSelection:Slots";
	std::unordered_set<uint64_t> refs{selection->upgradeConfirmItemEntityId}, textIds;
	for (const auto& slot : selection->upgradeSlots) {
		if (!item(slot.itemEntityId)) return "UpgradeSelection:Slots";
		for (uint64_t id : {slot.itemEntityId, slot.summaryTextEntityId, slot.detailRootEntityId,
			slot.titleTextEntityId, slot.descriptionTextEntityId, slot.selectedMarkerEntityId}) {
			SceneUILayout::Layout layout;
			if (!id || !refs.insert(id).second || !component(id, "UITransform") ||
				!SceneUILayout::Resolve(document, id, layout) || !layout.visible || layout.renderSpace != "ScreenOverlay") return "UpgradeSelection:Slots";
		}
		if (!below(slot.summaryTextEntityId, slot.itemEntityId) || !below(slot.detailRootEntityId, slot.itemEntityId) ||
			!below(slot.selectedMarkerEntityId, slot.itemEntityId) || !below(slot.titleTextEntityId, slot.detailRootEntityId) ||
			!below(slot.descriptionTextEntityId, slot.detailRootEntityId) ||
			below(slot.summaryTextEntityId, slot.detailRootEntityId) || below(slot.detailRootEntityId, slot.selectedMarkerEntityId) ||
			below(slot.summaryTextEntityId, slot.selectedMarkerEntityId) || below(slot.selectedMarkerEntityId, slot.detailRootEntityId)) return "UpgradeSelection:Slots";
		if (!component(slot.selectedMarkerEntityId, "SpriteRenderer")) return "UpgradeSelection:Slots";
		for (uint64_t id : {slot.summaryTextEntityId, slot.titleTextEntityId, slot.descriptionTextEntityId}) {
			if (!component(id, "TextRenderer")) return "UpgradeSelection:Slots";
			textIds.insert(id);
		}
	}
	// 文字の競合を事後の上書き順で隠さない。TextMotionは現在Poseのみでcontentを書かない。
	for (const auto& slot : selection->upgradeSlots) {
		for (uint64_t id : refs) {
			if (below(id, slot.summaryTextEntityId) || below(id, slot.selectedMarkerEntityId)) return "UpgradeSelection:Slots";
			if (below(id, slot.detailRootEntityId) && id != slot.titleTextEntityId && id != slot.descriptionTextEntityId) return "UpgradeSelection:Slots";
		}
	}
	for (uint64_t a : menu->menuItemEntityIds) for (uint64_t b : menu->menuItemEntityIds)
		if (a != b && below(a,b)) return "UpgradeSelection:Slots";
	if (details) {
		SceneUILayout::Layout layout;
		const auto* toggle = component(details, "MenuItem");
		const auto label = toggle && toggle->menuLabelEntityId ? toggle->menuLabelEntityId : details;
		if (!item(details) || refs.contains(details) || refs.contains(label) || !component(details, "UITransform") ||
			!SceneUILayout::Resolve(document, details, layout) || !layout.visible || layout.renderSpace != "ScreenOverlay" ||
			!component(label, "TextRenderer") || (label != details && !below(label, details)))
			return "UpgradeSelection:Details";
		textIds.insert(label);
		// 詳細ボタンの通知は専用処理が消費する。既存の選択・確定Actionと重ねない。
		for (const auto& e : document.GetEntities()) {
			const auto* events = FindEnabledComponent(e, "EventTrigger");
			if (!events) continue;
			for (const auto& binding : events->eventBindings) {
				if (binding.executionDomain == "UI" && binding.triggerType == "OnMenuItemConfirmed" &&
					binding.targetEntityId == details && !binding.actions.empty()) return "UpgradeSelection:Details";
			}
		}
	}
	// 毎フェーズ再利用できるUI通知だけを受理。未配線を操作不能な停止画面として開かない。
	for (uint64_t itemId : menu->menuItemEntityIds) {
		if (itemId == details) continue;
		bool wired = false;
		const char* actionType = itemId == selection->upgradeConfirmItemEntityId ? "ConfirmRunUpgrade" : "SelectRunUpgrade";
		for (const auto& e : document.GetEntities()) {
			if (!IsEntityActiveInHierarchy(document,e)) continue;
			const auto* events = FindEnabledComponent(e,"EventTrigger");
			if (!events) continue;
			for (const auto& binding : events->eventBindings) {
				if (binding.executionDomain != "UI" || binding.triggerType != "OnMenuItemConfirmed" ||
					binding.targetEntityId != itemId || binding.triggerOnce || binding.cooldown != 0) continue;
				for (const auto& action : binding.actions) if (action.type == actionType && action.targetEntityId == panelId) wired = true;
			}
		}
		if (!wired) return "UpgradeSelection:Event";
	}
	for (const auto& e : document.GetEntities()) for (const auto& c : e.components) {
		if (!c.enabled) continue;
		if (c.type == "StatTextDisplay" && textIds.contains(e.id)) return "UpgradeSelection:Writer";
		if (c.type == "GameFlowDirector") for (uint64_t id : {c.gameFlowIntroTextEntityId, c.gameFlowCountdownTextEntityId,
			c.gameFlowPhaseTextEntityId, c.gameFlowTimerTextEntityId, c.gameFlowRemainingTextEntityId, c.gameFlowResultTimeTextEntityId})
			if (textIds.contains(id)) return "UpgradeSelection:Writer";
		if (c.type == "PostProcessProfileManager") for (uint64_t id : textIds) {
			if (c.postProcessStatusTextEntityId == id || (!c.postProcessStatusTextEntityId &&
				!c.postProcessStatusTextEntityName.empty() && document.FindEntity(id)->name == c.postProcessStatusTextEntityName)) return "UpgradeSelection:Writer";
		}
	}
	if (pool) {
		std::unordered_set<std::string> ids;
		size_t repeatableCount = 0;
		bool hasFlightAttack = false;
		for (const auto& entry : *pool) {
			const auto definition = flightAttackById.find(entry.id);
			if (definition == flightAttackById.end() || !ids.insert(entry.id).second || !std::isfinite(entry.weight) || entry.weight < 0)
				return "UpgradeSelection:Pool";
			if (entry.weight == 0) continue;
			if (definition->second) hasFlightAttack = true;
			else ++repeatableCount;
		}
		// 飛来攻撃の取得後も三択を出せるよう、再抽選に残る候補数を検証する。
		if (repeatableCount < 3) return hasFlightAttack ? "UpgradeSelection:FlightAttackPool" : "UpgradeSelection:Pool";
	}
	return {};
}

namespace {
bool AttackGeometryTarget(const SceneDocument& document, const SceneEntity* entity, const SceneAttackHitWindow& window) {
	if (!entity) return false;
	if (!document.FindEntity(window.hitBoxEntityId)) {
		int matches = 0;
		for (const auto& candidate : document.GetEntities()) if (candidate.name == window.hitBoxEntityName) ++matches;
		if (matches != 1) return false;
	}
	int hitBoxes = 0, colliders = 0;
	for (const auto& c : entity->components) {
		if (c.type == "HitBox") { if (!c.enabled) return false; ++hitBoxes; }
		if (c.type == "OBBCollider") { if (!c.enabled || !c.colliderIsTrigger) return false; ++colliders; }
		if (c.enabled && (c.type == "HurtBox" || c.type == "PhysicsBody")) return false;
	}
	if (hitBoxes != 1 || colliders != 1) return false;
	for (const auto& owner : document.GetEntities()) for (const auto& c : owner.components) {
		if (!c.enabled || c.type != "EnemyBehavior") continue;
		const auto* target = document.FindEntity(c.enemyAttackHitBoxEntityId);
		if (!target && !c.enemyAttackHitBoxEntityName.empty()) target = document.FindEntityByName(c.enemyAttackHitBoxEntityName);
		if (target && target->id == entity->id) return false;
	}
	return true;
}
	// Authoringでは参照の構文/存在だけを確認する。完全なAsset評価はRuntime開始前に行う。
	bool IsTransitionReferenceAvailable(const std::string& value) {
		if (value.size() > 4096 || value.empty() || !value.ends_with(".transition.json") ||
			std::any_of(value.begin(),value.end(),[](unsigned char c) { return c < 32 || c == 127 || c == ':'; })) return false;
		try {
			const auto path = StringUtility::ToPath(value);
			if (path.has_root_path() || path.begin()==path.end() || *path.begin()!=L"resources") return false;
			for (const auto& part : path) if (part==L"..") return false;
			std::error_code error;
			return std::filesystem::is_regular_file(EditableResourcePath::ResolveResource(path),error) && !error;
		} catch (const std::exception&) { return false; }
	}
	bool HasErrors(const std::vector<SceneValidationIssue>& issues) {
		for (const SceneValidationIssue& issue : issues) {
			if (issue.severity == SceneValidationSeverity::Error) {
				return true;
			}
		}
		return false;
	}

	bool IsValidAudioSpatialMode(const std::string& mode) {
		return mode == "TwoD" || mode == "ThreeD" ||
			mode == "ThreeDPointDownmix" || mode == "ThreeDStereoArea";
	}

	bool IsAudioResourceReferenceAvailable(const std::string& value) {
		if (value.find('\0') != std::string::npos) return false;
		try {
			const auto path = StringUtility::ToPath(value);
			if (path.has_root_path() || path.empty() || *path.begin() != L"resources") return false;
			for (const auto& part : path) if (part == L"..") return false;
			std::wstring extension = path.extension().native();
			std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t c) {
				return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
			});
			if (extension != L".wav" && extension != L".mp3" && extension != L".aac" && extension != L".m4a") return false;
			std::error_code error;
			return std::filesystem::is_regular_file(EditableResourcePath::ResolveResource(path), error) && !error;
		} catch (const std::exception&) {
			return false;
		}
	}

	const char* MilestonePickupPrefabIssue(const SceneDocument& document, const SceneEntity& root,
		const SceneComponent& pickup) {
		if (root.parentId || !root.active || !pickup.enabled ||
			std::count_if(document.GetEntities().begin(), document.GetEntities().end(),
				[](const SceneEntity& entity) { return entity.parentId == 0; }) != 1)
			return "FlowPreparation:MilestonePickupRoot";
		for (const auto& entity : document.GetEntities()) {
			for (const auto& component : entity.components) {
				if (&component != &pickup && component.type == "MilestoneUpgradePickup")
					return "FlowPreparation:MilestonePickupRoot";
			}
		}
		if (!std::isfinite(pickup.milestonePickupRadius) || pickup.milestonePickupRadius <= 0.0f)
			return "FlowPreparation:MilestonePickupRadius";
		// 実行側はこのPrefabローカルIDの枝だけを手元へ動かし、床のルートを保持する。
		constexpr uint64_t visualsLocalId = 5;
		const auto* visuals = document.FindEntity(visualsLocalId);
		if (!visuals || visuals->parentId != root.id || !visuals->active ||
			!std::any_of(document.GetEntities().begin(), document.GetEntities().end(), [&](const SceneEntity& child) {
				const auto* mesh = SceneEntityQuery::FindEnabledComponent(child, "MeshRenderer");
				return child.id != visualsLocalId && mesh && !mesh->modelPath.empty() &&
					document.IsDescendantOf(child.id, visualsLocalId) && SceneEntityQuery::IsEntityActiveInHierarchy(document, child);
			})) return "FlowPreparation:MilestonePickupVisuals";
		const auto* animator = SceneEntityQuery::FindEnabledComponent(root, "PrefabAnimator");
		if (!animator) return "FlowPreparation:MilestonePickupClips";
		for (const std::string_view name : {"Spawn", "Idle", "Collect"}) {
			const auto matches = [&](const ScenePrefabAnimationClip& clip) { return clip.name == name; };
			const auto clip = std::find_if(animator->prefabAnimationClips.begin(), animator->prefabAnimationClips.end(), matches);
			if (clip == animator->prefabAnimationClips.end() || clip->loop != (name == "Idle") ||
				std::find_if(clip + 1, animator->prefabAnimationClips.end(), matches) != animator->prefabAnimationClips.end())
				return "FlowPreparation:MilestonePickupClips";
		}
		return nullptr;
	}

	const char* CheckMilestonePickupPrefabReference(const std::string& reference) {
		if (!reference.ends_with(".prefab.json") || reference.find('\0') != std::string::npos)
			return "FlowPreparation:MilestonePickupPrefab";
		try {
			const auto path = StringUtility::ToPath(reference);
			if (path.has_root_path() || *path.begin() != L"resources") return "FlowPreparation:MilestonePickupPrefab";
			for (const auto& part : path) if (part == L"..") return "FlowPreparation:MilestonePickupPrefab";
			SceneDocument prefab;
			if (!prefab.Load(StringUtility::ToUtf8(EditableResourcePath::ResolveResource(path))))
				return "FlowPreparation:MilestonePickupPrefab";
			for (const auto& root : prefab.GetEntities()) {
				if (root.parentId) continue;
				const auto* pickup = SceneEntityQuery::FindComponent(root, "MilestoneUpgradePickup");
				if (pickup) return MilestonePickupPrefabIssue(prefab, root, *pickup);
				break;
			}
		} catch (const std::exception&) {
			return "FlowPreparation:MilestonePickupPrefab";
		}
		return "FlowPreparation:MilestonePickupRoot";
	}

	// 奇襲枠は実際に使う敵原本を確認する。シーン内の配置IDをPrefabのローカルIDとして使わない。
	bool CheckAmbushEnemyPrefab(const std::string& reference, bool& guaranteed) {
		const auto logical = StringUtility::ToPath(reference);
		if (!reference.ends_with(".prefab.json") || reference.find('\0') != std::string::npos ||
			logical.has_root_path() || *logical.begin() != L"resources") return false;
		for (const auto& part : logical) if (part == L"..") return false;
		auto path = EditableResourcePath::ResolveResource(logical);
		std::error_code ec;
		if (!std::filesystem::is_regular_file(path,ec)) path = EditableResourcePath::ResolveForSave(logical);
		SceneDocument prefab;
		if (path.empty() || !prefab.Load(StringUtility::ToUtf8(path))) return false;
		const auto& entities = prefab.GetEntities();
		if (std::count_if(entities.begin(), entities.end(), [](const auto& e) { return !e.parentId; }) != 1) return false;
		for (const auto& root : entities) {
			if (root.parentId || !root.active) continue;
			const auto* behavior = SceneEntityQuery::FindEnabledComponent(root, "EnemyBehavior");
			if (!behavior) return false;
			guaranteed = behavior->enemyKillRewardMode == "GuaranteedUpgradeDrop";
			if (!guaranteed && behavior->enemyKillRewardMode != "MilestoneProgress") return false;
			if (behavior->enemyMovementMode != "PositioningCharge") return true;
			if (*ValidateEnemyChargeConfiguration(prefab, root, *behavior)) return false;
			const auto* attack=behavior->enemyAttackHitBoxEntityId ? prefab.FindEntity(behavior->enemyAttackHitBoxEntityId) :
				prefab.FindEntityByName(behavior->enemyAttackHitBoxEntityName);
			const auto* hit=attack ? SceneEntityQuery::FindEnabledComponent(*attack,"HitBox") : nullptr;
			return hit && std::isfinite(hit->hitBoxPlayerHitStunSeconds) && hit->hitBoxPlayerHitStunSeconds>=0;
		}
		return false;
	}

	// パネルが参照する実Playerの押下端を一つに絞り、他のGameplay行とのFの共有を拒む。
	bool HasMilestonePickupBinding(const SceneDocument& document, uint64_t playerId) {
		const auto fKey = ResolveSceneInputKey("F");
		int validBindings = 0;
		for (const auto& entity : document.GetEntities()) {
			if (!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) continue;
			for (const auto& component : entity.components) {
				if (!component.enabled || component.type != "EventTrigger") continue;
				for (const auto& binding : component.eventBindings) {
					const bool pickup = std::any_of(binding.actions.begin(), binding.actions.end(), [](const auto& action) {
						return action.type == "RequestMilestoneUpgradePickup";
					});
					const auto keys = ResolveSceneInputKeys(binding.triggerKey, binding.additionalTriggerKeys);
					const bool gameplayPress = binding.executionDomain == "Gameplay" && binding.triggerType == "OnKeyPressed";
					if (pickup) {
						if (entity.id != playerId || !gameplayPress || keys.size() != 1 || keys.front() != fKey ||
							binding.actions.size() != 1) return false;
						++validBindings;
					} else if (gameplayPress && !binding.actions.empty() && std::find(keys.begin(), keys.end(), fKey) != keys.end()) {
						return false;
					}
				}
			}
		}
		return validBindings == 1;
	}

	std::string DescribeAudioChannelMismatch(
		const std::string& spatialMode,
		uint32_t channelCount
	) {
		if (spatialMode == "ThreeD") {
			if (channelCount == 2) {
				return "AudioSource clip has 2 channels, but ThreeD Point requires mono. "
					"Use ThreeD Point Downmix or ThreeD Stereo Area.";
			}
			return "AudioSource clip has " + std::to_string(channelCount) +
				" channels, but ThreeD Point requires mono.";
		}
		if (channelCount == 1) {
			return "AudioSource clip has mono, but " + spatialMode +
				" requires stereo. Use ThreeD Point.";
		}
		return "AudioSource clip has " + std::to_string(channelCount) +
			" channels, but " + spatialMode + " requires stereo.";
	}
}

const char* AnimatorLocomotionClipIssue(const SceneAnimatorLocomotionSettings& settings,
	const std::vector<std::string>* clipNames
) {
	if (settings.idleClip.empty() || settings.walk.clip.empty()) return "Animator:LocomotionRequired";
	for (const auto* clip : {&settings.walk, &settings.run, &settings.back, &settings.strafeLeft, &settings.strafeRight}) {
		if (!clip->HasValidReferenceSpeed()) return "Animator:LocomotionSpeed";
		if (clipNames && !clip->clip.empty() && std::find(clipNames->begin(), clipNames->end(), clip->clip) == clipNames->end())
			return "Animator:LocomotionClip";
	}
	if (clipNames && std::find(clipNames->begin(), clipNames->end(), settings.idleClip) == clipNames->end())
		return "Animator:LocomotionClip";
	return "";
}

const char* SceneValidator::SpearComboIssue(const SceneDocument& document, const SceneEntity& owner,
	const SceneComponent& component, const SceneSpearComboSettings& spear
) {
	if (!spear.IsValid()) return "AttackSet:SpearComboValues";
	if (!spear.enabled) {
		for (const auto& attack : component.attackDefinitions) {
			const auto& axes = attack.sphereAxisScale;
			if (axes.x != 1.0f || axes.y != 1.0f || axes.z != 1.0f) return "AttackSet:SpearComboAxisDisable";
		}
		return "";
	}
	if (!SceneEntityQuery::FindEnabledComponent(owner, "PickupWeapon"))
		return "AttackSet:SpearComboWeapon";

	const auto withinWeapon = [&](const SceneEntity& entity) {
		return entity.id == owner.id || document.IsDescendantOf(entity.id, owner.id);
	};
	const auto resolveHitBox = [&](const SceneAttackHitWindow& window) -> const SceneEntity* {
		if (window.hitBoxEntityId) {
			const auto* target = document.FindEntity(window.hitBoxEntityId);
			return target && withinWeapon(*target) ? target : nullptr;
		}
		if (window.hitBoxEntityName.empty()) return nullptr;
		const SceneEntity* target = nullptr;
		for (const auto& entity : document.GetEntities()) {
			if (entity.name != window.hitBoxEntityName || !withinWeapon(entity)) continue;
			if (target) return nullptr;
			target = &entity;
		}
		return target;
	};

	for (const char* name : {"Attack1", "Attack2", "Attack3"}) {
		const SceneAttackDefinition* selected = nullptr;
		for (const auto& attack : component.attackDefinitions) {
			if (attack.name != name) continue;
			if (selected) return "AttackSet:SpearComboStages";
			selected = &attack;
		}
		if (!selected) return "AttackSet:SpearComboStages";
		const float duration = selected->windup + selected->activeTime + selected->recovery;
		if (!std::isfinite(duration) || duration <= 0.0f ||
			(selected->name == "Attack1" && spear.throwReleaseSeconds > duration))
			return "AttackSet:SpearComboTiming";
		if (selected->hitWindows.empty()) return "AttackSet:SpearComboHitBox";
		for (const auto& window : selected->hitWindows) {
			const auto* box = resolveHitBox(window);
			const auto* collider = box ? SceneEntityQuery::FindEnabledComponent(*box, "OBBCollider") : nullptr;
			if (window.payloadSource != "HitBox" || !collider || !collider->colliderIsTrigger ||
				!SceneEntityQuery::FindEnabledComponent(*box, "HitBox"))
				return "AttackSet:SpearComboHitBox";
			if (!std::isfinite(window.startTime) || !std::isfinite(window.endTime) ||
				window.startTime < 0.0f || window.endTime < window.startTime || window.endTime > duration)
				return "AttackSet:SpearComboTiming";
		}
	}
	return "";
}

namespace {
	const SceneAttackDefinition* FindUniqueWeaponAttack(const SceneComponent& set, std::string_view name) {
		if (name.empty()) return nullptr;
		const SceneAttackDefinition* attack = nullptr;
		for (const auto& candidate : set.attackDefinitions) {
			if (candidate.name != name) continue;
			if (attack) return nullptr;
			attack = &candidate;
		}
		return attack;
	}
}

const SceneAttackDefinition* SceneValidator::SwordBackflipStateAttack(const SceneEntity& player,
	const SceneComponent& set, std::string_view stateName) {
	if (stateName.empty() || !SceneEntityQuery::FindEnabledComponent(player, "PlayerBehavior")) return nullptr;
	const auto* machine = SceneEntityQuery::FindEnabledComponent(player, "StateMachine");
	if (!machine) return nullptr;
	const SceneStateDefinition* state = nullptr;
	for (const auto& candidate : machine->stateMachineStates) {
		if (candidate.name != stateName) continue;
		if (state) return nullptr;
		state = &candidate;
	}
	if (!state || state->actionId != "Builtin.MeleeComboAttack") return nullptr;
	const auto parameter = [&](std::string_view name) -> const SceneStateParameter* {
		const auto match = std::find_if(state->parameters.begin(), state->parameters.end(),
			[&](const auto& entry) { return entry.name == name; });
		return match == state->parameters.end() ? nullptr : &*match;
	};
	const auto* name = parameter("AttackName");
	if (!name) name = parameter("Animation");
	return name ? FindUniqueWeaponAttack(set, name->stringValue) : nullptr;
}

const char* SceneValidator::SwordBackflipIssue(const SceneComponent& set, const SceneSwordBackflipSettings& sword,
	const SceneEntity* player) {
	for (float value : {sword.launchTime, sword.launchUpwardSpeed, sword.inputStartTime, sword.inputEndTime, sword.diveSpeed})
		if (!std::isfinite(value) || value < 0.0f) return "AttackSet:SwordBackflipTiming";
	if (!sword.enabled) return "";
	if (set.attackSetSpearCombo.enabled) return "AttackSet:SwordBackflipSpear";
	const auto* anchor = FindUniqueWeaponAttack(set, sword.anchorAttackName);
	const auto* launch = FindUniqueWeaponAttack(set, sword.launchAttackName);
	const auto* dive = FindUniqueWeaponAttack(set, sword.diveAttackName);
	if (!anchor || !launch || !dive || anchor == launch || anchor == dive || launch == dive)
		return "AttackSet:SwordBackflipAttacks";
	if (sword.diveStateName.empty() || (player && SwordBackflipStateAttack(*player, set, sword.diveStateName) != dive))
		return "AttackSet:SwordBackflipState";
	const float launchDuration = launch->windup + launch->activeTime + launch->recovery;
	if (!std::isfinite(launchDuration) || sword.launchTime > sword.inputStartTime || sword.inputStartTime >= sword.inputEndTime ||
		sword.inputEndTime > launchDuration || sword.launchUpwardSpeed <= 0.0f || sword.diveSpeed <= 0.0f)
		return "AttackSet:SwordBackflipTiming";
	if (sword.impactWindowIndex >= dive->hitWindows.size()) return "AttackSet:SwordBackflipImpact";
	const auto& impact = dive->hitWindows[sword.impactWindowIndex];
	const float diveDuration = dive->windup + dive->activeTime + dive->recovery;
	if (!std::isfinite(diveDuration) || !std::isfinite(impact.startTime) || !std::isfinite(impact.endTime) ||
		impact.startTime < 0.0f || impact.endTime <= impact.startTime || impact.endTime > diveDuration)
		return "AttackSet:SwordBackflipImpact";
	// 先行窓を指定した場合に、終段の床演出が実接地より先に出ないよう同期点を検査する。
	const bool hasGroundEffect = std::any_of(dive->effectEvents.begin(), dive->effectEvents.end(), [&](const auto& effect) {
		return (effect.groundEffectType == "ProceduralCrack" || effect.groundEffectType == "Prefab") &&
			std::abs(effect.time - impact.startTime) <= 0.0001f;
	});
	return hasGroundEffect ? "" : "AttackSet:SwordBackflipImpact";
}

const char* SceneValidator::WeaponAttackEmissionIssue(const SceneEntity& weapon, const SceneComponent* attackSet,
	const SceneParticleRule& rule) {
	if (!attackSet || !SceneEntityQuery::FindEnabledComponent(weapon, "PickupWeapon"))
		return "Particle:AttackEmissionWeapon";
	const auto* attack = FindUniqueWeaponAttack(*attackSet, rule.particleAttackName);
	if (!attack) return "Particle:InvalidAttack";
	if (!rule.HasValidAttackInterval(attack->windup + attack->activeTime + attack->recovery))
		return "Particle:AttackEmissionInterval";
	if (rule.particleAttackAnchor == "WeaponModel") {
		const auto* mesh = SceneEntityQuery::FindEnabledComponent(weapon, "MeshRenderer");
		if (!mesh || mesh->modelPath.empty()) return "Particle:AttackEmissionModel";
	} else if (rule.particleAttackAnchor != "SpearVortexFloor" ||
		!attackSet->attackSetSpearCombo.enabled || attack->name != "Attack2") {
		return "Particle:AttackEmissionAnchor";
	}
	const auto& offset = rule.particleSpawnOffset;
	if (!std::isfinite(offset.x) || !std::isfinite(offset.y) || !std::isfinite(offset.z))
		return "Particle:InvalidOffset";
	return "";
}

bool SceneValidator::SupportsWeaponAttackEmission(const ParticleEffectDesc& effect) {
	const auto& life = effect.behavior.life;
	return effect.simulationType == ParticleSimulationType::kCPU && !life.isLooping && !effect.lightning.enabled &&
		effect.emitter.count > 0 && std::isfinite(effect.emitter.frequency) && effect.emitter.frequency > 0.0f &&
		std::isfinite(life.lifeTimeMin) && std::isfinite(life.lifeTimeMax) &&
		life.lifeTimeMin > 0.0f && life.lifeTimeMax >= life.lifeTimeMin;
}

const char* SceneValidator::SpearSphereAxisIssue(const SceneDocument& document, const SceneEntity& owner,
	const SceneComponent& set, const SceneAttackDefinition& attack, const Vector3& axes) {
	if (axes.x == 1.0f && axes.y == 1.0f && axes.z == 1.0f) return "";
	if (!set.attackSetSpearCombo.enabled || (attack.name != "Attack2" && attack.name != "Attack3") || attack.hitWindows.empty())
		return "AttackSet:SpearComboAxisTarget";
	const float duration = attack.windup + attack.activeTime + attack.recovery;
	using namespace SceneAttackHitGeometryEvaluator;
	for (const auto& window : attack.hitWindows) {
		const auto* box = document.FindEntity(window.hitBoxEntityId);
		if (!box && !window.hitBoxEntityName.empty()) {
			for (const auto& entity : document.GetEntities()) {
				if (entity.name != window.hitBoxEntityName) continue;
				if (box) return "AttackSet:SpearComboAxisTarget";
				box = &entity;
			}
		}
		const auto* collider = box ? SceneEntityQuery::FindEnabledComponent(*box, "OBBCollider") : nullptr;
		if (!collider || !collider->colliderIsTrigger || collider->colliderShape != "Sphere" ||
			window.payloadSource != "HitBox" || !SceneEntityQuery::FindEnabledComponent(*box, "HitBox") ||
			!document.IsDescendantOf(box->id, owner.id)) return "AttackSet:SpearComboAxisTarget";
		Issue issue;
		if (!Validate(window, duration, "Sphere", issue)) return "AttackSet:SpearComboAxisTarget";
		const auto validRadius = [&](const Vector3& offset, float radius, float time) {
			SpearSphere evaluated;
			return ResolveSpearSphere(offset, {0.0f, 0.0f, 1.0f}, radius, axes, 1.0f, time, evaluated);
		};
		if (window.geometryTrack.keys.empty()) {
			if (!validRadius(collider->colliderOffset, collider->colliderSphereRadius, window.startTime)) return "AttackSet:SpearComboAxisScale";
		}
		// Linear/Holdの半径はキー間で端点を越えないため、全キーの半軸を確認すれば区間を覆う。
		for (const auto& key : window.geometryTrack.keys)
			if (!validRadius(key.offset, key.radius, key.time)) return "AttackSet:SpearComboAxisScale";
	}
	return "";
}

bool SceneValidator::IsKillMilestoneOpeningSpawner(const SceneDocument& document, const SceneEntity& entity, bool distributed) {
	const auto* spawner = SceneEntityQuery::FindEnabledComponent(entity, "EnemySpawner");
	if (!spawner || entity.folder || !SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)) return false;
	const auto eligible = [distributed](bool autoStart, const std::string& prefab, int initial, int maxAlive) {
		return !autoStart && !prefab.empty() && (distributed || (initial > 0 && initial <= maxAlive));
	};
	if (spawner->enemySpawnerSpawnPoints.empty())
		return eligible(spawner->enemySpawnerAutoStart, spawner->enemySpawnerPrefabPath, spawner->enemySpawnerInitialCount, spawner->enemySpawnerMaxAlive);
	std::unordered_set<uint64_t> ids;
	return std::all_of(spawner->enemySpawnerSpawnPoints.begin(), spawner->enemySpawnerSpawnPoints.end(), [&](const auto& point) {
		return point.pointId && ids.insert(point.pointId).second && eligible(point.autoStart, point.prefabPath, point.initialCount, point.maxAlive);
	});
}

bool SceneValidator::IsAmbushEnemyPrefab(const std::string& reference, bool& guaranteed) {
	return CheckAmbushEnemyPrefab(reference, guaranteed);
}

bool SceneValidator::ValidateDocument(
	const SceneDocument& document,
	const SceneCatalog* catalog,
	const std::string& sceneId,
	const std::string& filePath,
	std::vector<SceneValidationIssue>& issues
) {
	const size_t firstIssueIndex = issues.size();
	auto addIssue = [
		&issues,
		&sceneId,
		&filePath
	](SceneValidationSeverity severity, uint64_t entityId, std::string message) {
		issues.push_back({ severity, sceneId, filePath, entityId, std::move(message) });
	};

	std::unordered_map<uint64_t, const SceneEntity*> entitiesById;
	const bool sceneRewardCheck = !filePath.ends_with(".prefab.json") && document.GetAssetId().empty();
	std::optional<bool> hasRewardPickup;
	const auto pickupConfigured = [&]() {
		if (!hasRewardPickup.has_value()) {
			const auto& all = document.GetEntities();
			hasRewardPickup = std::any_of(all.begin(), all.end(), [&](const auto& e) {
				const auto* flow = SceneEntityQuery::FindEnabledComponent(e, "GameFlowDirector");
				return flow && SceneEntityQuery::IsEntityActiveInHierarchy(document,e) &&
					flow->gameFlowProgressionMode == "KillMilestones" && flow->gameFlowMilestoneUpgradeMode == "Pickup" &&
					!flow->gameFlowMilestoneUpgradePrefabPath.empty();
			});
		}
		return *hasRewardPickup;
	};
	std::unordered_map<std::string,bool> spawnerDrops;
	// 装飾用の素材欠落や参照切れでも、制作データを保存して選び直せる。
	struct ParticleEffectCheck {
		float frequency;
		bool gpu;
		bool supportsBackwardRandomSide;
	};
	std::unordered_map<std::string, std::optional<ParticleEffectCheck>> particleEffects;
	struct ExtendedEffectCheck {
		ParticleEffectKind kind = ParticleEffectKind::Invalid;
		bool valid = false;
	};
	std::unordered_map<std::string, ExtendedEffectCheck> extendedEffects;
	std::unordered_map<std::string, bool> attackEmissionEffects;
	std::unordered_map<std::string, bool> weaponCpuEffects, selectionAuraEffects;
	const auto weaponEffectValid = [&](const std::string& path, bool selectionAura) {
		auto& cache = selectionAura ? selectionAuraEffects : weaponCpuEffects;
		auto [entry, inserted] = cache.try_emplace(path, false);
		if (inserted) {
			ParticleEffectDesc effect;
			entry->second = selectionAura ? ParticleEffectResource::LoadWeaponSelectionAuraEffect(path, effect)
				: ParticleEffectResource::LoadOneShotCpuEffect(path, effect);
		}
		return entry->second;
	};
	for (const auto& owner : document.GetEntities()) {
		for (const auto& component : owner.components) {
			if (component.enabled && component.type == "Animator" && component.animatorLocomotion.enabled) {
				const auto& move = component.animatorLocomotion;
				const auto* motionOwner = document.FindAnimatorMotionOwner(
					owner, move.motionOwnerEntityId, filePath.ends_with(".prefab.json"));
				const auto warn = [&](const char* issue) {
					addIssue(SceneValidationSeverity::Warning, owner.id, issue);
				};
				if (!motionOwner) warn("Animator:LocomotionOwner");
				const auto* mesh = SceneEntityQuery::FindEnabledComponent(owner, "MeshRenderer");
				if (!mesh || mesh->modelPath.empty()) warn("Animator:LocomotionModel");
				// 読込・実行中の検証ではGPUモデルを取得しない。名前の解決はInspectorで同じ検証に一覧を渡す。
				if (const auto* issue = AnimatorLocomotionClipIssue(move); *issue) warn(issue);
				const auto* enemy = motionOwner ? SceneEntityQuery::FindEnabledComponent(*motionOwner, "EnemyBehavior") : nullptr;
				if (enemy && enemy->enemyMovementMode == "PositioningCharge" &&
					(move.back.clip.empty() || move.strafeLeft.clip.empty() || move.strafeRight.clip.empty()))
					warn("Animator:LocomotionDirections");
			}
			if (component.type == "WeaponSwapPostEffect") {
				if (!SceneEntityQuery::FindComponent(owner, "WeaponPickup"))
					addIssue(SceneValidationSeverity::Error, owner.id, "WeaponSwapPostEffect:Pickup");
				if (std::count_if(owner.components.begin(), owner.components.end(),
					[](const auto& c) { return c.type == "WeaponSwapPostEffect"; }) > 1)
					addIssue(SceneValidationSeverity::Error, owner.id, "WeaponSwapPostEffect:Duplicate");
				if (!component.weaponSwapPostEffect.IsValid())
					addIssue(SceneValidationSeverity::Error, owner.id, component.weaponSwapPostEffect.afterimage.IsValid()
						? "WeaponSwapPostEffect:Settings" : "WeaponSwapPostEffect:Afterimage");
			}
			if (component.enabled && component.type == "WeaponPickup") {
				if (!component.weaponPickupBreakSwapSlow.IsValid())
					addIssue(SceneValidationSeverity::Error, owner.id, "WeaponPickup:BreakSwapSlow");
				const auto* mount = document.FindEntity(component.weaponPickupMountEntityId);
				if (!SceneEntityQuery::FindEnabledComponent(owner, "PlayerBehavior") || !mount || mount->folder ||
					(mount->id != owner.id && !document.IsDescendantOf(mount->id, owner.id)))
					addIssue(SceneValidationSeverity::Error, owner.id, "WeaponPickup:Mount");
				if (component.weaponPickupInitialWeaponEntityId) {
					const auto* weapon = document.FindEntity(component.weaponPickupInitialWeaponEntityId);
					if (!weapon || weapon->folder || !SceneEntityQuery::FindEnabledComponent(*weapon, "PickupWeapon") ||
						weapon->id == owner.id || document.IsDescendantOf(owner.id, weapon->id) ||
						(mount && (mount->id == weapon->id || document.IsDescendantOf(mount->id, weapon->id))))
						addIssue(SceneValidationSeverity::Error, owner.id, "WeaponPickup:InitialWeapon");
				}
			}
			if (component.enabled && component.type == "PickupWeapon") {
				const auto* set = SceneEntityQuery::FindEnabledComponent(owner, "AttackSet");
				const auto* animator = SceneEntityQuery::FindEnabledComponent(owner, "PrefabAnimator");
				if (!set || set->attackDefinitions.empty() || !animator)
					addIssue(SceneValidationSeverity::Error, owner.id, "PickupWeapon:AttackSource");
				const auto& breakHit = component.pickupWeaponBreakHit;
				if (!breakHit.IsValid())
					addIssue(SceneValidationSeverity::Error, owner.id, "PickupWeapon:InvalidBreakHit");
				if (breakHit.enabled && !breakHit.particleEffectPath.empty() && !weaponEffectValid(breakHit.particleEffectPath, false))
					addIssue(SceneValidationSeverity::Warning, owner.id, "PickupWeapon:BreakHitEffect");
			}
			if (component.enabled && component.type == "WeaponHud") {
				SceneUILayout::Layout rootLayout;
				bool valid = SceneUILayout::Resolve(document, owner.id, rootLayout) && rootLayout.renderSpace == "ScreenOverlay";
				std::unordered_set<uint64_t> assigned;
				const auto check = [&](uint64_t id, const char* renderer) {
					if (!id) return;
					const auto* target = document.FindEntity(id);
					SceneUILayout::Layout layout;
					valid &= assigned.insert(id).second && target && SceneEntityQuery::FindEnabledComponent(*target, renderer) &&
						SceneUILayout::Resolve(document, id, layout) && layout.canvasEntityId == rootLayout.canvasEntityId;
				};
				check(component.weaponHudWeaponIconEntityId, "SpriteRenderer");
				check(component.weaponHudLastHitTextEntityId, "TextRenderer");
				check(component.weaponHudPickupPromptEntityId, "TextRenderer");
				check(component.weaponHudCandidateMarkerEntityId, "SpriteRenderer");
				if (!valid) addIssue(SceneValidationSeverity::Error, owner.id, "WeaponHud:References");
				if (!component.weaponHudSelectionEffectPath.empty() && !weaponEffectValid(component.weaponHudSelectionEffectPath, true))
					addIssue(SceneValidationSeverity::Warning, owner.id, "WeaponHud:SelectionEffect");
			}
			if (component.type == "PlayerBehavior" && !component.playerGuard.IsValid())
				addIssue(SceneValidationSeverity::Error, owner.id, "PlayerBehavior:InvalidGuardSettings");
			if (component.type == "PlayerBehavior" && component.playerBodyFacingMode != "CameraDirection" &&
				component.playerBodyFacingMode != "MoveInputDirection")
				addIssue(SceneValidationSeverity::Error, owner.id, "PlayerBehavior:InvalidBodyFacingMode");
			if (component.type != "Particle" || !component.enabled) continue;
			const auto* attackSet = SceneEntityQuery::FindEnabledComponent(owner, "AttackSet");
			for (const auto& rule : component.particleRules) {
				const auto& path = rule.particleEffectPath;
				if (rule.particleTrigger == "WhileEquippedAttackEmit") {
					if (const auto* issue = WeaponAttackEmissionIssue(owner, attackSet, rule); *issue)
						addIssue(SceneValidationSeverity::Warning, owner.id, issue);
					auto [entry, inserted] = attackEmissionEffects.try_emplace(path, false);
					if (inserted && !path.empty()) {
						ParticleEffectDesc desc;
						entry->second = ParticleEffectResource::LoadComponentParticleEffect(path, desc) &&
							SupportsWeaponAttackEmission(desc);
					}
					if (!entry->second) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:AttackEmissionEffect");
					continue;
				}
				auto [extended, newPath] = extendedEffects.try_emplace(path);
				auto& effect = extended->second;
				if (newPath && !path.empty()) {
					effect.kind = ParticleEffectResource::ReadEffectKind(path);
					if (effect.kind == ParticleEffectKind::WeaponTrail) {
						WeaponTrailEffectDesc desc;
						effect.valid = ParticleEffectResource::LoadWeaponTrailEffect(path, desc);
					} else if (effect.kind == ParticleEffectKind::RaymarchVolume) {
						RaymarchVolumeEffectDesc desc;
						effect.valid = ParticleEffectResource::LoadRaymarchVolumeEffect(path, desc);
					}
				}
				if (rule.particleTrigger == "OnEquippedAttackInterval") {
					const auto* mesh = SceneEntityQuery::FindEnabledComponent(owner, "MeshRenderer");
					const auto* model = mesh && !mesh->modelPath.empty()
						? ModelManager::GetInstance()->FindModel(mesh->modelPath) : nullptr;
					if (!mesh || mesh->modelPath.empty() || (model && model->HasSkinning()))
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:TrailModel");
					const SceneAttackDefinition* attack = nullptr;
					if (attackSet && !rule.particleAttackName.empty()) {
						for (const auto& candidate : attackSet->attackDefinitions) {
							if (candidate.name != rule.particleAttackName) continue;
							if (attack) {
								attack = nullptr;
								break;
							}
							attack = &candidate;
						}
					}
					if (!attack) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidAttack");
					else if (!rule.HasValidTrailInterval(attack->windup + attack->activeTime + attack->recovery))
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:TrailInterval");
					if (!rule.HasValidTrailPoints())
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:TrailPoints");
					if (!effect.valid || effect.kind != ParticleEffectKind::WeaponTrail)
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:TrailEffect");
					continue;
				}
				const bool raymarch = effect.kind == ParticleEffectKind::RaymarchVolume;
				if (effect.kind == ParticleEffectKind::WeaponTrail || (raymarch && !rule.AcceptsRaymarchVolume())) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:EffectTriggerMismatch");
					continue;
				}
				const bool attackTime = rule.particleTrigger == "OnAttackTime";
				const bool death = rule.particleTrigger == "OnDeath";
				const bool movement = rule.particleTrigger == "OnMove";
				const bool charge = rule.particleTrigger == "WhileEnemyChargeWindup";
				const bool guard = rule.particleTrigger == "WhilePlayerParryWindow" || rule.particleTrigger == "OnPlayerParry";
				const bool timed = !charge && !guard && rule.particleEmissionMode == "Timed";
				const bool backwardRandomSide = rule.particleMoveVelocityMode == "BackwardRandomSide";
				const bool canChooseDirection = movement && rule.particleEmissionMode == "Once";
				if (!backwardRandomSide && rule.particleMoveVelocityMode != "Material") {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidMoveVelocityMode");
				}
				if (!charge && !guard && !timed && rule.particleEmissionMode != "Once") {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidEmissionMode");
				} else if (timed && (!std::isfinite(rule.particleDurationSeconds) || rule.particleDurationSeconds <= 0.0f)) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidDuration");
				}
				const bool hasKnockbackMultiplier = rule.particleTrigger == "OnPlayerKnockback" && rule.particleKnockbackVelocityMultiplier.has_value();
				const bool invalidKnockbackMultiplier = hasKnockbackMultiplier &&
					(!std::isfinite(*rule.particleKnockbackVelocityMultiplier) || *rule.particleKnockbackVelocityMultiplier < 0.0f);
				const bool needsHealth = rule.particleTrigger == "OnDamageReceived" ||
					rule.particleTrigger == "OnPlayerDamageReceived" || rule.particleTrigger == "OnPlayerKnockback";
				if (guard) {
					if (!SceneEntityQuery::FindEnabledComponent(owner, "PlayerBehavior"))
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:MissingGuardSource");
				} else if (charge) {
					const auto* behavior = SceneEntityQuery::FindEnabledComponent(owner, "EnemyBehavior");
					if (!behavior || behavior->enemyMovementMode != "PositioningCharge")
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:MissingChargeSource");
				} else if (rule.particleTrigger != "OnPlayStart" && !needsHealth && !attackTime && !death && !movement) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidTrigger");
				} else if (needsHealth && !SceneEntityQuery::FindEnabledComponent(owner, "Health")) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:MissingHealth");
				}
				if (movement) {
					if (rule.particleMovementSource != "All" && rule.particleMovementSource != "Voluntary") {
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidMovementSource");
					}
					if (rule.particleMovementMode != "OnStart" && rule.particleMovementMode != "Repeat") {
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidMovementMode");
					} else if (rule.particleMovementMode == "Repeat" &&
						(!std::isfinite(rule.particleMovementCooldownSeconds) || rule.particleMovementCooldownSeconds <= 0.0f)) {
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidMovementCooldown");
					}
				}
				if (death && !SceneEntityQuery::FindEnabledComponent(owner, "DeathResponse") &&
					!SceneEntityQuery::FindEnabledComponent(owner, "DeathPresentation")) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:MissingDeathSource");
				}
				if (attackTime) {
					if (!attackSet || rule.particleAttackName.empty() ||
						std::count_if(attackSet->attackDefinitions.begin(), attackSet->attackDefinitions.end(),
							[&](const auto& attack) { return attack.name == rule.particleAttackName; }) != 1) {
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidAttack");
					}
					if (!std::isfinite(rule.particleAttackTime) || rule.particleAttackTime < 0.0f) {
						addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidAttackTime");
					}
				}
				if (attackTime && (rule.particleSpawnEntityId || !rule.particleSpawnEntityName.empty())) {
					const auto* spawn = rule.particleSpawnEntityId ? document.FindEntity(rule.particleSpawnEntityId) : nullptr;
					if (!spawn && !rule.particleSpawnEntityName.empty()) spawn = document.FindEntityByName(rule.particleSpawnEntityName);
					if (!spawn || spawn->folder) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidSpawnEntity");
				}
				const auto& offset = rule.particleSpawnOffset;
				if (!std::isfinite(offset.x) || !std::isfinite(offset.y) || !std::isfinite(offset.z)) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidOffset");
				}
				if (raymarch) {
					if (!effect.valid) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidEffect");
					continue;
				}
				if (path.empty()) {
					if (invalidKnockbackMultiplier) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidKnockbackMultiplier");
					if (backwardRandomSide && !canChooseDirection) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:MoveVelocityRequiresOnce");
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:NoEffect");
					continue;
				}
				auto [entry, inserted] = particleEffects.try_emplace(path);
				if (inserted) {
					ParticleEffectDesc effect;
					if (ParticleEffectResource::LoadComponentParticleEffect(path, effect)) {
						const bool gpu = effect.simulationType == ParticleSimulationType::kGPU;
						const auto& motion = effect.behavior.motion;
						const auto& velocity = motion.linear.baseVelocity;
						entry->second = ParticleEffectCheck{effect.emitter.frequency, gpu,
							!gpu && motion.mode == ParticleManager::MovementMode::kLinear &&
							std::isfinite(velocity.x) && std::isfinite(velocity.y) && std::isfinite(velocity.z) &&
							velocity.x != 0.0f && velocity.z != 0.0f};
					}
				}
				const bool gpu = entry->second && entry->second->gpu;
				if (gpu) {
					if (guard) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:GuardRequiresCpu");
					if (rule.particleFollowSourceTranslation && !death) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:GpuFollowSource");
					if (hasKnockbackMultiplier) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:GpuKnockbackVelocity");
					if (backwardRandomSide) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:GpuMoveVelocity");
				} else {
					if (invalidKnockbackMultiplier) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidKnockbackMultiplier");
					if (backwardRandomSide && !canChooseDirection) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:MoveVelocityRequiresOnce");
				}
				if (!entry->second) addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidEffect");
				else if ((timed || charge) && (!std::isfinite(entry->second->frequency) || entry->second->frequency <= 0.0f)) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidInterval");
				} else if (!gpu && backwardRandomSide && canChooseDirection && !entry->second->supportsBackwardRandomSide) {
					addIssue(SceneValidationSeverity::Warning, owner.id, "Particle:InvalidMoveVelocityEffect");
				}
			}
		}
	}

	// 非表示でも参照構造は検証し、同じHPの二重所有は許さない。
	std::unordered_map<uint64_t, std::unordered_set<std::string>> healthOwners;
	auto healthTarget = [&](const SceneEntity& owner, uint64_t id, const std::string& name) -> const SceneEntity* {
		if (id) return document.FindEntity(id);
		if (name.empty()) return &owner;
		const SceneEntity* result = nullptr;
		for (const auto& candidate : document.GetEntities()) {
			if (candidate.name != name) continue;
			if (result) return nullptr;
			result = &candidate;
		}
		return result;
	};
	// HUD設定漏れは警告に留め、補助表示だけでSceneの開始を拒否しない。
	for (const auto& owner : document.GetEntities()) {
		const auto count = std::count_if(owner.components.begin(), owner.components.end(),
			[](const auto& c) { return c.type == "StatTextDisplay"; });
		for (const auto& c : owner.components) {
			if (c.type != "StatTextDisplay") continue;
			if (count > 1) addIssue(SceneValidationSeverity::Warning, owner.id, "StatText:Duplicate");
			if (!c.enabled) continue;
			const auto* target = healthTarget(owner, c.statTextStatsEntityId, c.statTextStatsEntityName);
			const auto* stats = target ? SceneEntityQuery::FindEnabledComponent(*target, "StatSet") : nullptr;
			const bool valid = stats && std::any_of(stats->stats.begin(), stats->stats.end(), [&](const auto& n) {
				return n.id == c.statTextStatId && std::isfinite(n.initialValue) && std::isfinite(n.minValue) && std::isfinite(n.maxValue);
			});
			if (!valid) addIssue(SceneValidationSeverity::Warning, owner.id, "StatText:Reference");
			if (!SceneEntityQuery::FindEnabledComponent(owner, "TextRenderer")) addIssue(SceneValidationSeverity::Warning, owner.id, "StatText:TextMissing");
			if (c.statTextDecimalPlaces < 0 || c.statTextDecimalPlaces > 3 ||
				(c.statTextDisplayMode != "Current" && c.statTextDisplayMode != "CurrentAndMax"))
				addIssue(SceneValidationSeverity::Warning, owner.id, "StatText:Format");
			for (const auto& source : document.GetEntities()) for (const auto& writer : source.components) {
				if (!writer.enabled) continue;
				const bool flow = writer.type == "GameFlowDirector" && (writer.gameFlowIntroTextEntityId == owner.id ||
					writer.gameFlowCountdownTextEntityId == owner.id || writer.gameFlowPhaseTextEntityId == owner.id ||
					writer.gameFlowTimerTextEntityId == owner.id || writer.gameFlowRemainingTextEntityId == owner.id || writer.gameFlowResultTimeTextEntityId == owner.id);
				const bool status = writer.type == "PostProcessProfileManager" && (writer.postProcessStatusTextEntityId == owner.id ||
					(!writer.postProcessStatusTextEntityId && !writer.postProcessStatusTextEntityName.empty() && writer.postProcessStatusTextEntityName == owner.name));
				if (flow || status) addIssue(SceneValidationSeverity::Warning, owner.id, "StatText:Conflict");
			}
		}
	}
	for (const auto& owner : document.GetEntities()) {
		size_t healthCount = 0;
		for (const auto& health : owner.components) {
			if (health.type != "Health") continue;
			if (++healthCount > 1) addIssue(SceneValidationSeverity::Error, owner.id, "Health:DuplicateComponent");
			const auto* target = healthTarget(owner, health.healthStatsEntityId, health.healthStatsEntityName);
			const auto* stats = target ? SceneEntityQuery::FindEnabledComponent(*target, "StatSet") : nullptr;
			const bool validStat = stats && std::any_of(stats->stats.begin(), stats->stats.end(), [&](const auto& stat) {
				return stat.id == health.healthStatId && stat.minValue == 0.0f && std::isfinite(stat.maxValue) && stat.maxValue > 0.0f;
			});
			if (!validStat) addIssue(SceneValidationSeverity::Error, owner.id, "Health:InvalidHP");
			if (!std::isfinite(health.healthInvulnerabilityDuration) || health.healthInvulnerabilityDuration < 0.0f)
				addIssue(SceneValidationSeverity::Error, owner.id, "Health:InvalidDuration");
			if (health.enabled && target && !healthOwners[target->id].insert(health.healthStatId).second)
				addIssue(SceneValidationSeverity::Error, owner.id, "Health:DuplicateOwner");
		}
	}
	std::unordered_map<uint64_t, std::unordered_set<std::string>> deathOwners;
	for (const auto& owner : document.GetEntities()) {
		size_t count = 0;
		for (const auto& death : owner.components) if (death.type == "DeathResponse") {
			if (++count > 1) addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:Duplicate");
			const auto* health = SceneEntityQuery::FindEnabledComponent(owner, "Health");
			const auto* target = health ? healthTarget(owner, health->healthStatsEntityId, health->healthStatsEntityName) : nullptr;
			const auto* stats = target ? SceneEntityQuery::FindEnabledComponent(*target, "StatSet") : nullptr;
			const bool valid = health && stats &&
				std::any_of(stats->stats.begin(), stats->stats.end(), [&](const auto& s) { return s.id == health->healthStatId && s.minValue == 0 && s.maxValue > 0 && s.initialValue > 0; }) &&
				std::any_of(stats->flags.begin(), stats->flags.end(), [&](const auto& f) { return f.id == death.deathResponseFlagId && !f.initialValue; });
			if (!valid) addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:InvalidSource");
			if (death.deathResponseScope != "Target" && death.deathResponseScope != "Scene") addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:InvalidScope");
			if (death.enabled && target && !deathOwners[target->id].insert(death.deathResponseFlagId).second)
				addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:Duplicate");
			if (death.enabled && SceneEntityQuery::FindEnabledComponent(owner, "DeathPresentation"))
				addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:LegacyConflict");
		}
	}
	// 未使用の制作途中設定は警告に留めるが、重複Componentは構造エラーにする。
	size_t activeDeathReplays = 0;
	for (const auto& owner : document.GetEntities()) {
		size_t count = 0;
		for (const auto& replay : owner.components) if (replay.type == "DeathReplay") {
			if (++count > 1) addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:ReplayDuplicate");
			const bool active = replay.enabled && SceneEntityQuery::IsEntityActiveInHierarchy(document, owner);
			const auto severity = active ? SceneValidationSeverity::Error : SceneValidationSeverity::Warning;
			if (active && ++activeDeathReplays > 1) addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:ReplayDuplicate");
			const auto* death = SceneEntityQuery::FindEnabledComponent(owner, "DeathResponse");
			const auto* health = SceneEntityQuery::FindEnabledComponent(owner, "Health");
			const auto* target = health ? healthTarget(owner, health->healthStatsEntityId, health->healthStatsEntityName) : nullptr;
			const auto* stats = target ? SceneEntityQuery::FindEnabledComponent(*target, "StatSet") : nullptr;
			const bool validSource = death && death->deathResponseScope == "Scene" && health && stats &&
				std::any_of(stats->stats.begin(), stats->stats.end(), [&](const auto& s) {
					return s.id == health->healthStatId && s.minValue == 0 &&
						std::isfinite(s.maxValue) && s.maxValue > 0 && std::isfinite(s.initialValue) && s.initialValue > 0;
				}) &&
				std::any_of(stats->flags.begin(), stats->flags.end(), [&](const auto& f) { return f.id == death->deathResponseFlagId && !f.initialValue; });
			if (!validSource || !std::isfinite(replay.deathReplaySlowScale) || replay.deathReplaySlowScale <= 0 || replay.deathReplaySlowScale > 1 ||
				!std::isfinite(replay.deathReplaySlowDuration) || replay.deathReplaySlowDuration <= 0)
				addIssue(severity, owner.id, "DeathResponse:ReplayInvalidSettings");
            if (!std::isfinite(replay.deathReplaySpeed) || replay.deathReplaySpeed <= 0 || replay.deathReplayViews.size() != 3 ||
                !std::all_of(replay.deathReplayViews.begin(), replay.deathReplayViews.end(), IsValidReplayView))
                addIssue(active && replay.deathReplayEnabled ? SceneValidationSeverity::Error : SceneValidationSeverity::Warning,
                    owner.id, "DeathResponse:ReplayViewSettings");
			if (!std::isfinite(replay.deathReplayCaptureHz) || replay.deathReplayCaptureHz <= 0 || replay.deathReplayCaptureHz > 60 ||
				!replay.deathReplayHistoryBudgetMiB || replay.deathReplayHistoryBudgetMiB > (std::numeric_limits<uint64_t>::max)() / (1024 * 1024))
				addIssue(active && replay.deathReplayEnabled ? SceneValidationSeverity::Error : SceneValidationSeverity::Warning,
					owner.id, "DeathResponse:HistorySettings");
		}
	}
	// Menu参照は同一DocumentのIDだけで検証し、名前fallbackで接続先を補わない。
	auto isWithinMenu = [&document](uint64_t childId, uint64_t rootId) {
		const SceneEntity* current = document.FindEntity(childId);
		for (size_t depth = 0; current && depth <= document.GetEntities().size(); ++depth) {
			if (current->id == rootId) return true;
			current = document.FindEntity(current->parentId);
		}
		return false;
	};
	std::unordered_set<uint64_t> assignedMenuItems;
	// 新UIの可視性はCanvas/配置の無効化も含む。循環するUI祖先を旧active走査へ渡さない。
	auto isMenuEntityActive = [&document](const SceneEntity& entity) {
		if (SceneUILayout::IsUIEntity(document, entity)) {
			SceneUILayout::Layout layout;
			return SceneUILayout::Resolve(document, entity.id, layout) && layout.visible;
		}
		return SceneEntityQuery::IsEntityActiveInHierarchy(document, entity);
	};
	std::unordered_set<uint64_t> assignedMenuMarkers;
	std::unordered_set<std::string> uiKeyBindings;
	std::unordered_set<uint64_t> replayCompletionTargets;
	size_t initiallyOpenMenus = 0;
	std::unordered_set<uint64_t> gamePausePanels;
	for (const SceneEntity& owner : document.GetEntities()) {
		for (const SceneComponent& setting : owner.components) {
			if (setting.type == "PlayerMovementBounds") {
				if (std::count_if(owner.components.begin(), owner.components.end(),
					[](const auto& c) { return c.type == "PlayerMovementBounds"; }) > 1)
					addIssue(SceneValidationSeverity::Error, owner.id, "MovementBounds:Duplicate");
				if (const char* issue = SceneMovementBounds::SettingsIssue(setting.movementBounds)) {
					addIssue(SceneValidationSeverity::Error, owner.id, issue);
				} else if (const char* issue = SceneMovementBounds::AuthoringIssue(document, owner, setting.movementBounds)) {
					addIssue(setting.enabled ? SceneValidationSeverity::Error : SceneValidationSeverity::Warning, owner.id, issue);
				}
			}
			if (setting.type == "GameCameraOptions" && setting.enabled) {
				const auto* issue = GameCameraOptionsIssue(document, owner, setting);
				// 制作途中や旧Sceneへの追加で元のメニューを開けなくしない。
				if (*issue) addIssue(SceneValidationSeverity::Warning, owner.id, issue);
			}
			if (setting.type == "UpgradeSelection") {
				const auto issue = UpgradeSelectionIssue(document, owner.id);
				if (!issue.empty()) addIssue(SceneValidationSeverity::Error, owner.id, issue);
			}
			if (setting.type == "GameFlowDirector" && setting.gameFlowUpgradeSelectionPanelEntityId &&
				setting.gameFlowProgressionMode == "KillMilestones") {
				const auto issue = UpgradeSelectionIssue(document, setting.gameFlowUpgradeSelectionPanelEntityId,
					&setting.gameFlowMilestoneUpgradePool);
				if (!issue.empty()) addIssue(SceneValidationSeverity::Error, owner.id, issue);
			}
			if (setting.type == "GameFlowDirector" && setting.gameFlowUpgradeSelectionPanelEntityId &&
				setting.gameFlowProgressionMode != "KillMilestones") {
				for (size_t i = 0; i < setting.gameFlowPhases.size(); ++i) {
					const auto& pool = setting.gameFlowPhases[i].upgradePool;
					if (pool.empty()) continue;
					const auto issue = i + 1 == setting.gameFlowPhases.size() ? std::string("UpgradeSelection:FinalPhase") :
						UpgradeSelectionIssue(document, setting.gameFlowUpgradeSelectionPanelEntityId, &pool);
					if (!issue.empty()) addIssue(SceneValidationSeverity::Error, owner.id, issue);
				}
			}
			if (setting.type == "RunUpgrade") {
				if (std::count_if(owner.components.begin(), owner.components.end(), [](const auto& c) { return c.type == "RunUpgrade"; }) > 1)
					addIssue(SceneValidationSeverity::Error, owner.id, "RunUpgrade:DuplicateComponent");
				if (!SceneEntityQuery::FindEnabledComponent(owner, "PlayerBehavior"))
					addIssue(SceneValidationSeverity::Warning, owner.id, "RunUpgrade:Player");
				if (setting.runUpgradeEntries.empty()) addIssue(SceneValidationSeverity::Warning, owner.id, "RunUpgrade:Empty");
				std::unordered_set<std::string> ids;
				for (const auto& entry : setting.runUpgradeEntries) {
					if (const char* issue = entry.ValidationIssue(); *issue) addIssue(SceneValidationSeverity::Error, owner.id, issue);
					if (!ids.insert(entry.id).second) addIssue(SceneValidationSeverity::Error, owner.id, "RunUpgrade:DuplicateId");
					if (entry.name.empty()) addIssue(SceneValidationSeverity::Warning, owner.id, "RunUpgrade:Name");
					if (entry.effect == "Heal" && !SceneEntityQuery::FindEnabledComponent(owner, "Health"))
						addIssue(SceneValidationSeverity::Warning, owner.id, "RunUpgrade:Health");
				}
			}
			if (setting.type == "EventTrigger") {
				for (const auto& binding : setting.eventBindings) for (const auto& action : binding.actions) {
					if (action.type == "RestartScene" && binding.executionDomain != "Gameplay")
						addIssue(SceneValidationSeverity::Error, owner.id, "SceneRestart:InvalidDomain");
				}
			}
			if (setting.type == "MilestoneUpgradePickup" && filePath.ends_with(".prefab.json")) {
				if (const char* issue = MilestonePickupPrefabIssue(document, owner, setting))
					addIssue(SceneValidationSeverity::Warning, owner.id, issue);
				// 音は任意なのでPrefab編集時に通知し、Directorの開始条件にはしない。
				for (const auto* sound : {&setting.milestonePickupSpawnSoundPath, &setting.milestonePickupCollectSoundPath}) {
					if (!sound->empty() && !IsAudioResourceReferenceAvailable(*sound)) {
						addIssue(SceneValidationSeverity::Warning, owner.id, "FlowPreparation:MilestonePickupSound");
						break;
					}
				}
			}
			if (setting.type == "GameFlowDirector") {
				auto flowError = [&](const char* code) {
					addIssue(SceneValidationSeverity::Error, owner.id, std::string("FlowPreparation:") + code);
				};
				auto componentAt = [&](uint64_t id, const char* type) -> const SceneComponent* {
					const auto* entity = document.FindEntity(id);
					return entity ? SceneEntityQuery::FindEnabledComponent(*entity, type) : nullptr;
				};
				auto active = [&](uint64_t id) {
					for (size_t depth = 0; id && depth <= document.GetEntities().size(); ++depth) {
						const auto* entity = document.FindEntity(id);
						if (!entity || !entity->active) return false;
						id = entity->parentId;
					}
					return id == 0;
				};
				auto below = [&](uint64_t id, uint64_t rootId) {
					for (size_t depth = 0; id && depth <= document.GetEntities().size(); ++depth) {
						if (id == rootId) return true;
						const auto* entity = document.FindEntity(id);
						id = entity ? entity->parentId : 0;
					}
					return false;
				};
				auto motionAt = [&](uint64_t id, const std::string& clipId) {
					const auto* motion = componentAt(id, "TextMotion");
					return motion && !clipId.empty() && std::any_of(motion->textMotionClips.begin(), motion->textMotionClips.end(),
						[&](const auto& clip) { return clip.id == clipId; });
				};
				const bool milestones = setting.gameFlowProgressionMode == "KillMilestones";
				if (!milestones && setting.gameFlowProgressionMode != "Phases") flowError("ProgressionMode");
				const bool briefing = !milestones && setting.gameFlowStartSequence == "BriefingSpawnCountdown";
				const bool invalidCountdownTiming = setting.gameFlowCountdownStart < 1 || setting.gameFlowCountdownStart > 9 ||
					!std::isfinite(setting.gameFlowCountdownStepSeconds) || setting.gameFlowCountdownStepSeconds <= 0.0f ||
					!std::isfinite(setting.gameFlowStartCueSeconds) || setting.gameFlowStartCueSeconds < 0.0f;
				if (milestones) {
					// 参照とクリップを順に修正できるよう警告に留め、Playでは同じ条件をPreflightで拒否する。
					if (invalidCountdownTiming)
						addIssue(SceneValidationSeverity::Warning, owner.id, "FlowPreparation:InvalidSettings OpeningCountdown");
					const auto countdownId = setting.gameFlowCountdownTextEntityId;
					if (!componentAt(countdownId, "TextRenderer") || !active(countdownId) ||
						!motionAt(countdownId, setting.gameFlowCountdownMotionClipId))
						addIssue(SceneValidationSeverity::Warning, owner.id, "FlowPreparation:InvalidReference OpeningCountdown");
				}
				if ((!milestones && ((setting.gameFlowStartSequence != "CountdownFirst" && !briefing) ||
					invalidCountdownTiming ||
					!std::isfinite(setting.gameFlowIntroSeconds) || (briefing && setting.gameFlowIntroSeconds <= 0.0f) ||
					!std::isfinite(setting.gameFlowInterPhaseDelaySeconds) || setting.gameFlowInterPhaseDelaySeconds < 0.0f)) ||
					!std::isfinite(setting.gameFlowResultRevealDelaySeconds) || setting.gameFlowResultRevealDelaySeconds < 0.0f ||
					!std::isfinite(setting.gameFlowTimerDisplayStepSeconds) || setting.gameFlowTimerDisplayStepSeconds <= 0.0f)
					flowError("InvalidSettings");
				if (setting.enabled) {
					size_t directors = 0;
					for (const auto& entity : document.GetEntities()) if (componentAt(entity.id, "GameFlowDirector")) ++directors;
					if (directors != 1) flowError("MultipleDirectors");
				}
				const uint64_t textIds[] = {milestones ? 0 : setting.gameFlowCountdownTextEntityId,
					milestones ? 0 : setting.gameFlowPhaseTextEntityId,
					setting.gameFlowTimerTextEntityId, setting.gameFlowResultTimeTextEntityId};
				std::unordered_set<uint64_t> textTargets;
				for (uint64_t id : textIds) {
					if (milestones && id == 0) continue;
					if (!componentAt(id, "TextRenderer") || !textTargets.insert(id).second) flowError("InvalidReference");
				}
				if (setting.gameFlowRemainingTextEntityId && (!componentAt(setting.gameFlowRemainingTextEntityId, "TextRenderer") ||
					!textTargets.insert(setting.gameFlowRemainingTextEntityId).second)) flowError("InvalidReference");
				if ((!milestones &&
						(!motionAt(setting.gameFlowCountdownTextEntityId, setting.gameFlowCountdownMotionClipId) ||
						 !motionAt(setting.gameFlowPhaseTextEntityId, setting.gameFlowPhaseMotionClipId))) ||
					((!milestones || !setting.gameFlowResultMotionClipId.empty()) &&
						!motionAt(setting.gameFlowResultTimeTextEntityId, setting.gameFlowResultMotionClipId)) ||
					((!milestones || setting.gameFlowResultRootEntityId) && (!document.FindEntity(setting.gameFlowResultRootEntityId) ||
						below(owner.id, setting.gameFlowResultRootEntityId))) ||
					(setting.gameFlowRemainingTextEntityId && !active(setting.gameFlowRemainingTextEntityId))) flowError("InvalidReference");
				if (milestones) {
					if (setting.gameFlowKillsPerUpgrade <= 0) flowError("MilestoneInterval");
					if (setting.enabled && !filePath.ends_with(".prefab.json")) {
						// 制作中の未接続を保存できるよう、Inspector検証では警告にする。
						const auto pickupWarning = [&](const char* issue) {
							addIssue(SceneValidationSeverity::Warning, owner.id, issue);
						};
						if (setting.gameFlowMilestoneUpgradeMode == "Pickup") {
							if (const char* issue = CheckMilestonePickupPrefabReference(setting.gameFlowMilestoneUpgradePrefabPath))
								pickupWarning(issue);
							const auto* panel = componentAt(setting.gameFlowUpgradeSelectionPanelEntityId, "UpgradeSelection");
							if (!panel || !componentAt(panel->upgradePlayerEntityId, "PlayerBehavior"))
								pickupWarning("FlowPreparation:MilestonePickupPanel");
							else if (!HasMilestonePickupBinding(document, panel->upgradePlayerEntityId))
								pickupWarning("FlowPreparation:MilestonePickupInput");
						} else if (setting.gameFlowMilestoneUpgradeMode != "Immediate") {
							pickupWarning("FlowPreparation:MilestoneUpgradeMode");
						}
					}
					const bool distributed = setting.gameFlowMilestoneSpawnPolicy == "DistributedOffscreen";
					const auto spawnWarning = [&](std::string detail) {
						addIssue(SceneValidationSeverity::Warning, owner.id, "FlowPreparation:" + std::move(detail));
					};
					std::unordered_set<uint64_t> entrances;
					std::unordered_set<uint64_t> coordinateIds;
					for (size_t i = 0; i < setting.gameFlowAmbushSites.size(); ++i) {
						const auto& site = setting.gameFlowAmbushSites[i];
						const auto warnRow = [&](const char* code) { spawnWarning(std::string(code) + " #" + std::to_string(i + 1)); };
						const auto* entrance = document.FindEntity(site.entranceEntityId);
						const auto* marker = document.FindEntity(site.spawnMarkerEntityId);
						const auto* floor = componentAt(site.supportFloorEntityId, "OBBCollider");
						const auto* body = componentAt(site.supportFloorEntityId, "PhysicsBody");
						if (site.coordinates) {
							const auto& c = *site.coordinates;
							const auto finitePosition = [](const Vector3& p) {
								return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
							};
							if (site.entranceEntityId || site.spawnMarkerEntityId || !c.pointId || !coordinateIds.insert(c.pointId).second ||
								!finitePosition(c.entrancePosition) || !finitePosition(c.spawnPosition) ||
								!std::isfinite(c.entranceYawDegrees) || !std::isfinite(c.spawnYawDegrees) ||
								!std::isfinite(c.entranceWidth) || c.entranceWidth <= 0.0f ||
								!std::isfinite(c.entranceHeight) || c.entranceHeight <= 0.0f) warnRow("AmbushCoordinates");
						} else if (!entrance || entrance->folder || !marker || marker->folder ||
							site.entranceEntityId == site.spawnMarkerEntityId || site.supportFloorEntityId == site.entranceEntityId ||
							site.supportFloorEntityId == site.spawnMarkerEntityId || !active(site.entranceEntityId) ||
							!active(site.spawnMarkerEntityId) || !entrances.insert(site.entranceEntityId).second) warnRow("AmbushMarkers");
						else {
							Vector3 scale{}, position{};
							Quaternion rotation{};
							const auto gate = SceneTransformResolver::ResolveSceneWorldMatrix(document,*entrance);
							const auto spawn = SceneTransformResolver::ResolveSceneWorldMatrix(document,*marker);
							if (!DecomposeAffineMatrix(gate,scale,rotation,position) || !(std::abs(scale.x)>0 && std::abs(scale.y)>0) ||
								!(std::hypot(gate.m[2][0],gate.m[2][2])>0.00001f*std::abs(scale.z)) ||
								!DecomposeAffineMatrix(spawn,scale,rotation,position)) warnRow("AmbushTransform");
						}
						if (!floor || !floor->colliderActive || floor->colliderIsTrigger || !active(site.supportFloorEntityId) ||
							(body && body->physicsBodyType != "Static")) warnRow("AmbushFloor");
						if (!std::isfinite(site.entryDepth) || site.entryDepth <= 0) warnRow("AmbushDepth");
						if (!filePath.ends_with(".prefab.json")) {
							bool guaranteed = false;
							if (!CheckAmbushEnemyPrefab(site.enemyPrefabPath, guaranteed)) warnRow("AmbushEnemy");
							else if (guaranteed && setting.gameFlowMilestoneUpgradeMode != "Pickup") warnRow("AmbushReward");
						}
					}
					if (!distributed && setting.gameFlowMilestoneSpawnPolicy != "OpeningPreparation")
						spawnWarning("MilestoneSpawnPolicy");
					if (distributed && (!std::isfinite(setting.gameFlowMilestoneSpawnMinDistance) ||
						!std::isfinite(setting.gameFlowMilestoneSpawnMaxDistance) || setting.gameFlowMilestoneSpawnMinDistance <= 0.0f ||
						setting.gameFlowMilestoneSpawnMaxDistance < setting.gameFlowMilestoneSpawnMinDistance))
						spawnWarning("MilestoneSpawnDistance");
					std::unordered_set<uint64_t> spawnerIds;
					const auto spawnerIssue = [&] {
						if (distributed) spawnWarning("MilestoneSpawnSpawner");
						else flowError("OpeningSpawner");
					};
					if (setting.gameFlowOpeningSpawnerEntityIds.empty()) spawnerIssue();
					int64_t total = 0;
					int64_t openingTotal = 0;
					int largestGroup = 0;
					bool validTotals = !setting.gameFlowOpeningSpawnerEntityIds.empty();
					// 別Entityの変更途中でもファイルを開けるよう警告にする。PlayのPreflightはこの診断を拒否する。
					const auto countIssue = [&](std::string detail) {
						addIssue(SceneValidationSeverity::Warning, owner.id, "FlowPreparation:InvalidSettings " + std::move(detail));
					};
					for (const auto id : setting.gameFlowOpeningSpawnerEntityIds) {
						const auto* entity = document.FindEntity(id);
						if (!entity || !IsKillMilestoneOpeningSpawner(document, *entity, distributed) || !spawnerIds.insert(id).second) {
							spawnerIssue();
							validTotals = false;
							continue;
						}
						const auto* spawner = componentAt(id, "EnemySpawner");
						const auto countPoint = [&](int group, int initial, int maxAlive) {
							if (distributed && (group < 1 || group > 6 || group > maxAlive)) {
								spawnWarning("MilestoneSpawnGroup " + std::to_string(id));
								validTotals = false;
								return;
							}
							if (distributed) {
								if (initial != 0 && initial != group) spawnWarning("MilestoneSpawnOpeningCount " + std::to_string(id));
								else openingTotal += initial;
								largestGroup = (std::max)(largestGroup, group);
							} else if (group < initial) {
								countIssue("MilestoneTotalCount " + std::to_string(id));
								validTotals = false;
								return;
							}
							total += group;
						};
						if (spawner->enemySpawnerSpawnPoints.empty()) {
							countPoint(spawner->enemySpawnerMilestoneTotalCount, spawner->enemySpawnerInitialCount, spawner->enemySpawnerMaxAlive);
						} else {
							for (const auto& point : spawner->enemySpawnerSpawnPoints)
								countPoint(point.milestoneTotalCount, point.initialCount, point.maxAlive);
						}
					}
					// 先置き全員と戦闘中の最大一群が、それぞれ全体上限に収まる必要がある。
					const auto requiredLimit = (std::max)({int64_t{1}, int64_t{largestGroup}, openingTotal});
					if (distributed && setting.gameFlowMilestoneConcurrentEnemyLimit < requiredLimit)
						spawnWarning("MilestoneConcurrentEnemyLimit " + std::to_string(requiredLimit));
					if (setting.gameFlowClearKillCount <= 0 || (validTotals && total != setting.gameFlowClearKillCount))
						countIssue("ClearKillCount");
					const auto remainingId = setting.gameFlowRemainingTextEntityId;
					if (const auto* entity = remainingId ? document.FindEntity(remainingId) : nullptr) {
						const auto* text = componentAt(remainingId, "TextRenderer");
						SceneUILayout::Layout layout;
						const bool screenOverlay = SceneUILayout::IsUIEntity(document, *entity)
							? SceneUILayout::Resolve(document, remainingId, layout) && layout.visible && layout.renderSpace == "ScreenOverlay"
							: text && text->textRenderSpace == "ScreenOverlay";
						if (!screenOverlay) flowError("MilestoneText");
						if (setting.gameFlowUpgradeSelectionPanelEntityId) {
							bool conflict = componentAt(remainingId, "StatTextDisplay") != nullptr;
							for (const auto& source : document.GetEntities()) for (const auto& writer : source.components) {
								if (!writer.enabled) continue;
								if (writer.type == "PostProcessProfileManager") {
									conflict |= writer.postProcessStatusTextEntityId == remainingId ||
										(!writer.postProcessStatusTextEntityId && !writer.postProcessStatusTextEntityName.empty() &&
										 document.FindEntityByName(writer.postProcessStatusTextEntityName) == entity);
								}
								if (writer.type == "WeaponHud")
									conflict |= writer.weaponHudPickupPromptEntityId == remainingId || writer.weaponHudLastHitTextEntityId == remainingId;
							}
							if (conflict) flowError("MilestoneTextConflict");
						}
					}
				}
				if (briefing) {
					const uint64_t introId = setting.gameFlowIntroTextEntityId ? setting.gameFlowIntroTextEntityId : setting.gameFlowCountdownTextEntityId;
					const auto* introEntity = document.FindEntity(introId);
					const auto* text = componentAt(introId, "TextRenderer");
					bool visible = introEntity && text && active(introId);
					if (visible && SceneUILayout::IsUIEntity(document, *introEntity)) {
						SceneUILayout::Layout layout;
						visible = SceneUILayout::Resolve(document, introId, layout) && layout.visible && layout.renderSpace == "ScreenOverlay";
					} else visible = visible && text->textRenderSpace == "ScreenOverlay";
					if (!visible || (!setting.gameFlowIntroMotionClipId.empty() && !motionAt(introId, setting.gameFlowIntroMotionClipId))) flowError("IntroReference");
					for (uint64_t id : {setting.gameFlowPhaseTextEntityId, setting.gameFlowTimerTextEntityId,
						setting.gameFlowRemainingTextEntityId, setting.gameFlowResultTimeTextEntityId})
						if (introId && introId == id) flowError("IntroConflict");
					for (const auto& entity : document.GetEntities()) {
						const auto* events = componentAt(entity.id, "EventTrigger");
						if (!events || !active(entity.id)) continue;
						for (const auto& binding : events->eventBindings) for (const auto& action : binding.actions) {
							const auto* target = action.targetEntityId ? document.FindEntity(action.targetEntityId) :
								action.targetEntityName.empty() ? &entity : document.FindEntityByName(action.targetEntityName);
							if (target && target->id == introId && (action.type == "PlayTextMotion" || action.type == "StopTextMotion" ||
								action.type == "ResetTextMotion" || action.type == "SetEntityActive")) flowError("EventConflict");
						}
					}
				}
				std::unordered_set<std::string> phaseIds;
				if (!milestones && setting.gameFlowPhases.empty()) flowError("InvalidPhase");
				for (size_t phaseIndex = 0; !milestones && phaseIndex < setting.gameFlowPhases.size(); ++phaseIndex) {
					const auto& phase = setting.gameFlowPhases[phaseIndex];
					if (phase.id.empty() || !phaseIds.insert(phase.id).second || phase.waves.empty()) flowError("InvalidPhase");
					std::unordered_set<SceneSpawnPointKey, SceneSpawnPointKeyHash> wavePoints;
					for (const auto& wave : phase.waves) {
						const SceneSpawnPointKey key{wave.spawnerEntityId, wave.spawnPointId};
						const auto resolved = ResolveEnemySpawnPoint(document, key);
						if (!resolved || resolved->settings.autoStart || resolved->settings.prefabPath.empty() || wave.count <= 0 ||
							!wavePoints.insert(key).second || (briefing && !active(wave.spawnerEntityId))) flowError("WaveReference");
						if (briefing && phaseIndex == 0 && resolved && wave.count > resolved->settings.maxAlive) flowError("CapacityExceeded");
					}
				}
			}
			if (setting.type == "EnemySpawner") {
				auto spawnError = [&](const char* code) {
					addIssue(SceneValidationSeverity::Error, owner.id, std::string("SpawnPreparation:") + code);
				};
				std::unordered_set<std::string> inspectedScaleUpPrefabs;
				const auto validatePresentation = [&](const std::string& prefabPath, const std::string& appearance, const std::string& curve,
					float startScale, float duration) {
					if (sceneRewardCheck && setting.enabled && !prefabPath.empty() && !pickupConfigured()) {
						auto [result, inserted] = spawnerDrops.try_emplace(prefabPath,false);
						if (inserted) {
							bool guaranteed = false;
							result->second = IsAmbushEnemyPrefab(prefabPath,guaranteed) && guaranteed;
						}
						if (result->second) addIssue(SceneValidationSeverity::Warning, owner.id, "FlowPreparation:AmbushReward");
					}
					const bool validSettings = (appearance == "Instant" || appearance == "ScaleUp") &&
						(curve == "Linear" || curve == "EaseOutCubic") &&
						std::isfinite(startScale) && startScale >= 0.0f && startScale <= 1.0f &&
						std::isfinite(duration) && (appearance != "ScaleUp" || duration > 0.0f);
					if (!validSettings) spawnError("InvalidSettings");
					if (validSettings && setting.enabled && appearance == "ScaleUp" && inspectedScaleUpPrefabs.insert(prefabPath).second) {
						// ID再割当て前に参照を確認する。Assetを保存/移行しない。
						SceneDocument prefab;
						const auto path = EditableResourcePath::ResolveResource(StringUtility::ToPath(prefabPath));
						const bool loaded = !prefabPath.empty() && prefab.Load(StringUtility::ToUtf8(path));
						uint64_t root = 0;
						for (const auto& entity : prefab.GetEntities()) if (entity.parentId == 0) {
							if (root) { root = 0; break; }
							root = entity.id;
						}
						if (!loaded || !root) spawnError("InvalidReference");
						else {
							auto internal = [&](uint64_t id, const std::string& name) {
								if (!id && name.empty()) return true;
								const auto* target = id ? prefab.FindEntity(id) : prefab.FindEntityByName(name);
								if (!target) return false;
								uint64_t current = target->id;
								for (size_t depth = 0; current && depth <= prefab.GetEntities().size(); ++depth) {
									if (current == root) return true;
									const auto* parent = prefab.FindEntity(current);
									current = parent ? parent->parentId : 0;
								}
								return false;
							};
							bool supported = true, hasMesh = false;
							for (const auto& entity : prefab.GetEntities()) {
								if (!internal(entity.id, {})) { supported = false; continue; }
								for (const auto& c : entity.components) {
									if (!c.enabled) continue;
									if (c.type == "MeshRenderer" && !c.modelPath.empty()) hasMesh = true;
									if (c.type == "PlayerBehavior" || c.type == "Camera" || c.type == "CameraPath" || c.type == "EnemySpawner" ||
										c.type == "GameFlowDirector" || c.type == "MenuPanel" || c.type == "Projectile") supported = false;
									if (c.type == "PrefabAnimator") for (const auto& clip : c.prefabAnimationClips) for (const auto& track : clip.tracks)
										supported &= internal(track.targetEntityId, track.targetEntityName);
									if (c.type == "HitBox") supported &= internal(c.hitBoxOwnerEntityId, c.hitBoxOwnerEntityName);
									if (c.type == "Particle") for (const auto& rule : c.particleRules)
										supported &= internal(rule.particleSpawnEntityId, rule.particleSpawnEntityName);
									if (c.type == "HurtBox") supported &= internal(c.hurtBoxStatsEntityId, c.hurtBoxStatsEntityName);
									if (c.type == "BoneAttachment") supported &= internal(c.boneAttachmentTargetEntityId, c.boneAttachmentTargetEntityName);
									if (c.type == "EnemyBehavior") { supported &= internal(c.enemyAttackHitBoxEntityId, c.enemyAttackHitBoxEntityName); if (c.enemyCharge.poseEnabled) supported &= internal(c.enemyCharge.poseEntityId, ""); }
									if (c.type == "StateMachine") for (const auto& state : c.stateMachineStates) for (const auto& parameter : state.parameters)
										if (parameter.type == "Entity") supported &= internal(parameter.entityId, parameter.entityName);
									if (c.type == "AttackSet") for (const auto& attack : c.attackDefinitions) {
										supported &= internal(attack.animationTargetEntityId, attack.animationTargetEntityName) && internal(attack.hitBoxEntityId, attack.hitBoxEntityName);
										for (const auto& window : attack.hitWindows) supported &= internal(window.hitBoxEntityId, window.hitBoxEntityName);
										for (const auto& effect : attack.effectEvents) supported &= internal(effect.spawnEntityId, effect.spawnEntityName);
									}
								}
							}
							if (!supported || !hasMesh) spawnError("UnsupportedPrefab");
						}
					}
				};
				if (setting.enemySpawnerSpawnPoints.empty() || !setting.enemySpawnerPrefabPath.empty())
					validatePresentation(setting.enemySpawnerPrefabPath, setting.enemySpawnerSpawnAppearance, setting.enemySpawnerSpawnCurve,
						setting.enemySpawnerSpawnStartScale, setting.enemySpawnerSpawnDuration);
				std::unordered_set<uint64_t> pointIds;
				for (const auto& point : setting.enemySpawnerSpawnPoints) {
					if (!point.pointId || !pointIds.insert(point.pointId).second || point.milestoneTotalCount < 0 || !std::isfinite(point.position.x) ||
						!std::isfinite(point.position.y) || !std::isfinite(point.position.z) ||
						!std::isfinite(point.interval) || !std::isfinite(point.radius)) spawnError("PointSettings");
					validatePresentation(point.prefabPath, point.spawnAppearance, point.spawnCurve, point.spawnStartScale, point.spawnDuration);
				}
			}
			auto menuError = [&](const std::string& message) {
				addIssue(SceneValidationSeverity::Error, owner.id, message);
			};
			auto requireMenuTarget = [&](uint64_t id, const char* type, const std::string& label) {
				const SceneEntity* target = document.FindEntity(id);
				const SceneComponent* targetComponent = target
					? SceneEntityQuery::FindEnabledComponent(*target, type) : nullptr;
				if (!id || !targetComponent) menuError(label + " requires an explicit enabled " + type + " Entity ID");
				return targetComponent;
			};
			if (setting.type == "MenuPanel") {
				// 非表示で保管するメニューも構造は検証するが、子の表示状態は要求しない。
				const bool panelVisible = setting.enabled && isMenuEntityActive(owner);
				if ((setting.menuLayoutMode != "Hierarchical" && setting.menuLayoutMode != "CanvasItems") ||
					(setting.menuInputMode != "Events" && setting.menuInputMode != "Standard" && setting.menuInputMode != "Pointer")) menuError("MenuRuntime:StandardMode");
				std::vector<SceneMenuLayout::ItemPosition> positions;
				std::string layoutError;
				if (!SceneMenuLayout::EvaluatePositions(document, owner, setting, positions, layoutError)) {
					menuError(layoutError);
				} else {
					for (size_t i = 1; i < positions.size(); ++i) {
						if (SceneMenuLayout::Coordinate(positions[i - 1], setting) > SceneMenuLayout::Coordinate(positions[i], setting)) {
							menuError("Menu selection order is out of date. Save the document in the Editor.");
							break;
						}
					}
				}
				if (panelVisible && setting.menuInitiallyOpen) {
					if (++initiallyOpenMenus > 1) menuError("Only one active MenuPanel may be initially open");
				}
				if (setting.menuNavigationAxis != "Vertical" && setting.menuNavigationAxis != "Horizontal") menuError("MenuPanel navigationAxis must be Vertical or Horizontal");
				const auto standardGroups = setting.MenuStandardKeyGroups();
				if (const char* error = ValidateMenuStandardKeys(standardGroups, setting.menuNavigationAxis); *error) menuError(error);
				for (const auto* group : standardGroups) {
					const auto validCount = std::count_if(group->begin(), group->end(), [](const auto& key) { return ResolveSceneInputKey(key) != 0; });
					if (ResolveSceneInputKeys("", *group).size() < static_cast<size_t>(validCount))
						addIssue(SceneValidationSeverity::Warning, owner.id, "MenuRuntime:StandardKeysDuplicate");
				}
				if (setting.menuCancelMode != "Close" && setting.menuCancelMode != "InvokeItem" && setting.menuCancelMode != "None") menuError("MenuPanel has an invalid cancelMode");
				std::unordered_set<uint64_t> localItems;
				bool hasSelectableItem = false;
				for (uint64_t id : setting.menuItemEntityIds) {
					const SceneComponent* item = requireMenuTarget(id, "MenuItem", "MenuPanel item");
					const auto* pointerItem = document.FindEntity(id);
					if (setting.menuInputMode == "Pointer" && pointerItem && !SceneEntityQuery::FindEnabledComponent(*pointerItem, "UITransform"))
						menuError("MenuRuntime:PointerBounds");
					if (!localItems.insert(id).second) menuError("MenuPanel contains a duplicate item Entity ID");
					if (!assignedMenuItems.insert(id).second) menuError("MenuItem is listed more than once or shared between panels");
					if (id == owner.id || !isWithinMenu(id, owner.id)) menuError("MenuPanel items must be descendants of their panel");
					const SceneEntity* itemEntity = document.FindEntity(id);
					hasSelectableItem |= item && item->menuInteractable && itemEntity && isMenuEntityActive(*itemEntity);
				}
				auto validateChoice = [&](uint64_t id, const char* label) {
					const SceneComponent* item = requireMenuTarget(id, "MenuItem", label);
					const SceneEntity* itemEntity = document.FindEntity(id);
					if (!localItems.contains(id) || !item || !item->menuInteractable || !itemEntity ||
						(panelVisible && !isMenuEntityActive(*itemEntity))) {
						menuError(std::string(label) + " must be a selectable item in this panel");
					}
				};
				if (setting.menuInitialItemEntityId) validateChoice(setting.menuInitialItemEntityId, "MenuPanel initial selection");
				if (setting.menuCancelMode == "InvokeItem") validateChoice(setting.menuCancelItemEntityId, "MenuPanel cancel item");
				if (!hasSelectableItem) addIssue(SceneValidationSeverity::Warning, owner.id, "Menu runtime: no selectable item");
				if (panelVisible && !hasSelectableItem && setting.menuCancelMode != "Close") menuError("MenuPanel has no selectable item or usable cancel operation");
				const SceneEntity* parent = document.FindEntity(owner.parentId);
				for (size_t depth = 0; parent && depth <= document.GetEntities().size(); ++depth) {
					if (SceneEntityQuery::HasComponent(*parent, "MenuPanel")) { menuError("MenuPanel roots must not be nested in the hierarchy"); break; }
					parent = document.FindEntity(parent->parentId);
				}
			} else if (setting.type == "MenuItem") {
				if (!std::isfinite(setting.menuTextPadding.x) || !std::isfinite(setting.menuTextPadding.y) ||
					!std::isfinite(setting.menuTextOffset.x) || !std::isfinite(setting.menuTextOffset.y) ||
					setting.menuTextPadding.x < 0 || setting.menuTextPadding.y < 0) menuError("MenuRuntime:TextPlacement");
				const uint64_t labelId = setting.menuLabelEntityId ? setting.menuLabelEntityId : owner.id;
				const SceneEntity* label = document.FindEntity(labelId);
				const SceneComponent* text = label ? SceneEntityQuery::FindEnabledComponent(*label, "TextRenderer") : nullptr;
				if (!isWithinMenu(labelId, owner.id)) menuError("MenuItem label must be the item itself or a descendant");
				if (text && label) {
					if (SceneUILayout::IsUIEntity(document, *label)) {
						SceneUILayout::Layout layout;
						if (!SceneUILayout::Resolve(document, label->id, layout) || layout.renderSpace != "ScreenOverlay") {
							menuError("MenuItem label requires a valid ScreenOverlay UICanvas");
						}
					} else if (text->textRenderSpace != "ScreenOverlay") {
						menuError("MenuItem label TextRenderer must use ScreenOverlay");
					}
				}
				if (!text) addIssue(SceneValidationSeverity::Warning, owner.id, "MenuItem label has no enabled TextRenderer; configure a visual label or marker");
				if (setting.menuSelectionMarkerEntityId) {
					const SceneEntity* marker = document.FindEntity(setting.menuSelectionMarkerEntityId);
					if (!marker || marker->id == owner.id || !isWithinMenu(marker->id, owner.id) ||
						(!SceneEntityQuery::FindEnabledComponent(*marker, "SpriteRenderer") && !SceneEntityQuery::FindEnabledComponent(*marker, "TextRenderer"))) addIssue(SceneValidationSeverity::Warning, owner.id, "MenuItem marker must be a descendant SpriteRenderer or TextRenderer");
					bool invalidBranch = isWithinMenu(labelId, setting.menuSelectionMarkerEntityId);
					for (const auto& descendant : document.GetEntities()) {
						if (!isWithinMenu(descendant.id, setting.menuSelectionMarkerEntityId)) continue;
						invalidBranch |= SceneEntityQuery::FindComponent(descendant, "MenuItem") || SceneEntityQuery::FindComponent(descendant, "MenuPanel");
					}
					for (const auto& other : document.GetEntities()) {
						const auto* otherItem = SceneEntityQuery::FindComponent(other, "MenuItem");
						if (otherItem && (isWithinMenu(otherItem->menuLabelEntityId ? otherItem->menuLabelEntityId : other.id, setting.menuSelectionMarkerEntityId) ||
							(other.id != owner.id && otherItem->menuSelectionMarkerEntityId == setting.menuSelectionMarkerEntityId))) invalidBranch = true;
					}
					if (invalidBranch) addIssue(SceneValidationSeverity::Warning, owner.id, "Menu runtime: marker branch");
					// 不正な装飾だけを無視するため、Marker診断でScene全体の読込を拒否しない。
					if (!assignedMenuMarkers.insert(setting.menuSelectionMarkerEntityId).second) addIssue(SceneValidationSeverity::Warning, owner.id, "MenuItem selection marker must not be shared");
				}
				const Vector4& color = setting.menuSelectedTextColor;
				if (!std::isfinite(color.x) || !std::isfinite(color.y) || !std::isfinite(color.z) || !std::isfinite(color.w) ||
					color.x < 0 || color.x > 1 || color.y < 0 || color.y > 1 || color.z < 0 || color.z > 1 || color.w < 0 || color.w > 1) menuError("MenuItem selectedTextColor must contain finite values in [0, 1]");
			} else if (setting.type == "GamePause") {
				if (setting.enabled && isMenuEntityActive(owner) && !gamePausePanels.insert(setting.gamePausePanelEntityId).second) menuError("MenuRuntime:PauseAmbiguous");
				const SceneComponent* panel = requireMenuTarget(setting.gamePausePanelEntityId, "MenuPanel", "GamePause panel");
				if (setting.enabled && panel && panel->menuInitiallyOpen) menuError("GamePause panel must start closed");
			} else if (setting.type == "EventTrigger") {
				for (const SceneEventBinding& binding : setting.eventBindings) {
                    if (binding.triggerType == "OnGameFlowStarted") {
                        if (binding.executionDomain != "Gameplay") {
                            addIssue(SceneValidationSeverity::Warning,owner.id,"GameFlowEvent:Domain");
                            continue;
                        }
                        const auto* source = healthTarget(owner,binding.targetEntityId,binding.targetEntityName);
                        if (!source || !SceneEntityQuery::FindEnabledComponent(*source,"GameFlowDirector") || !SceneEntityQuery::IsEntityActiveInHierarchy(document,*source))
                            addIssue(SceneValidationSeverity::Warning,owner.id,"GameFlowEvent:Source");
                        if (!setting.enabled || !SceneEntityQuery::IsEntityActiveInHierarchy(document,owner))
                            addIssue(SceneValidationSeverity::Warning,owner.id,"GameFlowEvent:Owner");
                    }
					const auto keys = ResolveSceneInputKeys(binding.triggerKey, binding.additionalTriggerKeys);
					if (binding.executionDomain != "Gameplay" && binding.executionDomain != "UI" && binding.executionDomain != "Death") addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:InvalidEvent");
					if (binding.executionDomain == "Death") {
						const auto* target = document.FindEntity(binding.targetEntityId ? binding.targetEntityId : owner.id);
						if (binding.triggerType != "OnDeathStarted" || !binding.targetEntityName.empty() || !target || !SceneEntityQuery::FindEnabledComponent(*target, "DeathResponse"))
							addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:InvalidEvent");
						for (const auto& a : binding.actions) if (a.type != "PlayAudio" && a.type != "PlayTextMotion" && a.type != "PlayPresentationClip")
							addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:InvalidAction");
					} else if (binding.triggerType == "OnDeathStarted") addIssue(SceneValidationSeverity::Error, owner.id, "DeathResponse:InvalidEvent");
                    if (binding.triggerType=="OnDeathReplayCompleted") {
                        const uint64_t replayId=binding.targetEntityId ? binding.targetEntityId : owner.id;
                        const auto* target=document.FindEntity(replayId);
                        const auto* replay=target ? SceneEntityQuery::FindComponent(*target,"DeathReplay") : nullptr;
                        const bool active=setting.enabled && SceneEntityQuery::IsEntityActiveInHierarchy(document,owner);
                        if (binding.executionDomain!="UI" || !binding.targetEntityName.empty() || !replay ||
                            binding.actions.size()!=1 || binding.actions.front().type!="OpenMenu" ||
                            !binding.actions.front().targetEntityName.empty()) {
                            menuError("MenuRuntime:ReplayBinding");
                        } else {
                            const auto* panelOwner=document.FindEntity(binding.actions.front().targetEntityId);
                            const auto* panel=panelOwner ? SceneEntityQuery::FindComponent(*panelOwner,"MenuPanel") : nullptr;
                            const auto* canvas=panelOwner ? SceneEntityQuery::FindComponent(*panelOwner,"UICanvas") : nullptr;
                            bool pause=false;
                            for (const auto& e : document.GetEntities()) for (const auto& c : e.components)
                                if (c.type=="GamePause" && c.enabled && panelOwner && c.gamePausePanelEntityId==panelOwner->id) pause=true;
                            if (!panel || !canvas) menuError("MenuRuntime:ReplayPanel");
                            else {
                                bool selectable=false;
                                for (uint64_t id : panel->menuItemEntityIds) {
                                    const auto* itemOwner=document.FindEntity(id);
                                    const auto* item=itemOwner ? SceneEntityQuery::FindEnabledComponent(*itemOwner,"MenuItem") : nullptr;
                                    selectable |= item && item->menuInteractable && SceneEntityQuery::IsEntityActiveInHierarchy(document,*itemOwner);
                                }
                                if (!panel->enabled || !canvas->enabled || canvas->uiRenderSpace!="ScreenOverlay" ||
                                    panel->menuInitiallyOpen || pause || !selectable || !replay->enabled || !replay->deathReplayEnabled ||
                                    !SceneEntityQuery::IsEntityActiveInHierarchy(document,*target) ||
                                    !SceneEntityQuery::IsEntityActiveInHierarchy(document,*panelOwner))
                                    addIssue(SceneValidationSeverity::Warning,owner.id,"MenuRuntime:ReplayPanel");
                            }
                            if (active && !replayCompletionTargets.insert(replayId).second)
                                addIssue(SceneValidationSeverity::Error,owner.id,"MenuRuntime:ReplayAmbiguous");
                        }
                    }
					const bool ui = binding.executionDomain == "UI";
					if (ui) {
						const bool keyBinding = binding.triggerType == "OnKeyPressed";
						if (keyBinding) for (const auto& other : document.GetEntities()) {
							const auto* events = SceneEntityQuery::FindEnabledComponent(other, "EventTrigger");
							if (!events) continue;
							for (const auto& gameplay : events->eventBindings) if (gameplay.executionDomain == "Gameplay" && gameplay.triggerType == "OnKeyPressed") {
								const auto gameplayKeys = ResolveSceneInputKeys(gameplay.triggerKey, gameplay.additionalTriggerKeys);
								if (std::any_of(keys.begin(), keys.end(), [&](BYTE key) { return std::find(gameplayKeys.begin(), gameplayKeys.end(), key) != gameplayKeys.end(); }))
									addIssue(SceneValidationSeverity::Warning, owner.id, "Menu runtime: key conflict");
							}
						}
						if (!std::isfinite(binding.cooldown) || binding.cooldown < 0) menuError("UI event cooldown must be finite and non-negative");
						if (binding.triggerType != "OnKeyPressed" && binding.triggerType != "OnMenuItemConfirmed" && binding.triggerType != "OnMenuCancelled" && binding.triggerType != "OnDeathReplayCompleted") menuError("Unsupported UI event condition: " + binding.triggerType);
						if (binding.uiInputScope != "WhenNoMenu" && binding.uiInputScope != "FocusedMenu") menuError("Invalid UI input scope");
						if (binding.triggerType == "OnMenuItemConfirmed") requireMenuTarget(binding.targetEntityId, "MenuItem", "UI confirmation");
						if (binding.triggerType == "OnMenuCancelled" || (binding.triggerType == "OnKeyPressed" && binding.uiInputScope == "FocusedMenu")) requireMenuTarget(binding.targetEntityId, "MenuPanel", "UI event target");
						if (binding.triggerType == "OnKeyPressed" && setting.enabled && SceneEntityQuery::IsEntityActiveInHierarchy(document, owner)) {
							const auto* target = document.FindEntity(binding.targetEntityId);
							const auto* panel = target ? SceneEntityQuery::FindEnabledComponent(*target, "MenuPanel") : nullptr;
							for (BYTE key : keys) {
								if (binding.uiInputScope == "FocusedMenu" && panel && panel->menuInputMode == "Standard") {
									const auto reserved = ResolveMenuStandardKeys(panel->MenuStandardKeyGroups(), panel->menuNavigationAxis);
									if (std::find(reserved.begin(), reserved.end(), key) != reserved.end())
										addIssue(SceneValidationSeverity::Warning, owner.id, "MenuRuntime:ReservedKey");
								}
								const std::string identity = binding.uiInputScope + ":" + std::to_string(binding.uiInputScope == "FocusedMenu" ? binding.targetEntityId : 0) + ":" + std::to_string(key);
								if (!uiKeyBindings.insert(identity).second) addIssue(SceneValidationSeverity::Warning, owner.id, "Duplicate UI key binding in the same input scope");
							}
						}
					} else if (binding.triggerType == "OnMenuItemConfirmed" || binding.triggerType == "OnMenuCancelled") menuError("Menu notifications require the UI execution domain");
					for (const SceneEventAction& action : binding.actions) {
						if (action.type == "PauseGame" || action.type == "ResumeGame" || action.type == "RequestApplicationExit")
							addIssue(SceneValidationSeverity::Warning, owner.id, "MenuRuntime:UnsupportedAction " + action.type);
						const bool panelAction = action.type == "OpenMenu" || action.type == "CloseMenu" || action.type == "SelectPreviousMenuItem" || action.type == "SelectNextMenuItem" || action.type == "ConfirmMenuItem" || action.type == "CancelMenu";
						const bool pauseAction = action.type == "PauseGame" || action.type == "ResumeGame";
						const bool upgradeAction = action.type == "SelectRunUpgrade" || action.type == "ConfirmRunUpgrade";
						const bool newAction = panelAction || pauseAction || upgradeAction || action.type == "RequestApplicationExit";
						if (upgradeAction) {
							requireMenuTarget(action.targetEntityId, "UpgradeSelection", action.type);
							if (!ui || binding.triggerType != "OnMenuItemConfirmed") addIssue(SceneValidationSeverity::Error, owner.id, "UpgradeSelection:Event");
						}
						if (panelAction) requireMenuTarget(action.targetEntityId, "MenuPanel", action.type);
						if (pauseAction) requireMenuTarget(action.targetEntityId, "GamePause", action.type);
						if (!ui && newAction && action.type != "OpenMenu" && action.type != "PauseGame") menuError("This menu action requires the UI domain: " + action.type);
						if (ui) {
							const bool audioAction = action.type == "PlayAudio" || action.type == "StopAudio" || action.type == "PauseAudio" || action.type == "ResumeAudio";
							const bool textAction = action.type == "PlayTextMotion" || action.type == "StopTextMotion" || action.type == "ResetTextMotion";
							if (!newAction && !audioAction && !textAction && action.type != "SceneTransition" && action.type != "ExitGame") menuError("Unsupported UI action: " + action.type);
							if (audioAction) requireMenuTarget(action.targetEntityId, "AudioSource", action.type);
							if (textAction) requireMenuTarget(action.targetEntityId, "TextMotion", action.type);
							if (binding.triggerType == "OnMenuCancelled" && (action.type == "CloseMenu" || action.type == "ResumeGame" || action.type == "SceneTransition" || action.type == "RequestApplicationExit" || action.type == "ExitGame")) {
								const SceneEntity* panelEntity = document.FindEntity(binding.targetEntityId);
								const SceneComponent* panel = panelEntity ? SceneEntityQuery::FindEnabledComponent(*panelEntity, "MenuPanel") : nullptr;
								if (panel && panel->menuCancelMode != "None") addIssue(SceneValidationSeverity::Warning, owner.id, "OnMenuCancelled duplicates the panel's configured cancel behavior");
							}
						}
					}
				}
			}
		}
	}
	// UI構造はdisabledでも検証する。描画時と同じResolverで旧方式への漏れも防ぐ。
	for (const SceneEntity& entity : document.GetEntities()) {
		for (const char* type : { "UICanvas", "UITransform" }) {
			const size_t count = std::count_if(entity.components.begin(), entity.components.end(),
				[type](const SceneComponent& component) { return component.type == type; });
			if (count > 1) addIssue(SceneValidationSeverity::Error, entity.id, std::string(type) + " must be unique on an Entity");
		}
		for (const SceneComponent& component : entity.components) {
			std::string reason;
			if ((component.type == "UICanvas" && !SceneUILayout::ValidateCanvas(component, reason)) ||
				(component.type == "UITransform" && !SceneUILayout::ValidateTransform(component, reason))) {
				addIssue(SceneValidationSeverity::Error, entity.id, reason);
			}
		}
		if (SceneUILayout::IsUIEntity(document, entity) &&
			(SceneEntityQuery::FindComponent(entity, "UICanvas") || SceneEntityQuery::FindComponent(entity, "UITransform") ||
				SceneEntityQuery::FindComponent(entity, "TextRenderer") || SceneEntityQuery::FindComponent(entity, "SpriteRenderer"))) {
			SceneUILayout::Layout layout;
			std::string reason;
			if (!SceneUILayout::Resolve(document, entity.id, layout, &reason)) {
				const bool detachedPrefab = filePath.ends_with(".prefab.json") &&
					reason == "UITransform requires a UICanvas ancestor";
				addIssue(detachedPrefab ? SceneValidationSeverity::Warning : SceneValidationSeverity::Error, entity.id, reason);
			}
			if (reason.empty() && layout.renderSpace != "ScreenOverlay" &&
				(SceneEntityQuery::FindComponent(entity, "MenuPanel") || SceneEntityQuery::FindComponent(entity, "MenuItem"))) {
				addIssue(SceneValidationSeverity::Error, entity.id, "Menu UI requires ScreenOverlay UICanvas");
			}
			if (SceneEntityQuery::FindComponent(entity, "UICanvas") &&
				(SceneEntityQuery::FindComponent(entity, "SpriteRenderer") || SceneEntityQuery::FindComponent(entity, "TextRenderer"))) {
				addIssue(SceneValidationSeverity::Error, entity.id, "Canvas visuals require a child Entity with UITransform");
			}
			if (const auto* placement = SceneEntityQuery::FindComponent(entity, "UITransform");
				placement && SceneEntityQuery::FindComponent(entity, "TextRenderer") &&
				(placement->uiSize.x > 4096.0f || placement->uiSize.y > 4096.0f)) {
				addIssue(SceneValidationSeverity::Error, entity.id, "UI text layout exceeds the existing rasterizer limit of 4096");
			}
		}
	}
	for (const SceneEntity& entity : document.GetEntities()) {
		if (entity.id == 0) {
			addIssue(
				SceneValidationSeverity::Error,
				0,
				"Entity ID must be greater than zero"
			);
			continue;
		}
		if (!entitiesById.emplace(entity.id, &entity).second) {
			addIssue(
				SceneValidationSeverity::Error,
				entity.id,
				"Duplicate Entity ID"
			);
		}
	}

	std::unordered_set<uint64_t> reportedCycles;
	uint32_t directionalLightCount = 0;
	uint32_t pointLightCount = 0;
	uint32_t spotLightCount = 0;
	uint32_t spotShadowCount = 0;
	uint32_t cameraSwitcherCount = 0;
	uint32_t activeAudioListenerCount = 0;
	uint64_t firstAudioListenerEntityId = 0;
	uint32_t persistentBgmPlayOnStartCount = 0;
	uint64_t firstPersistentBgmEntityId = 0;
	std::unordered_map<uint64_t, std::unordered_set<uint64_t>> prefabLocalIds;
	for (const SceneEntity& entity : document.GetEntities()) {
		if (!entity.teamName.empty() && !document.FindTeam(entity.teamName)) {
			addIssue(
				SceneValidationSeverity::Error,
				entity.id,
				"Entity references an unknown Team: " + entity.teamName
			);
		}
		if (entity.parentId == entity.id && entity.id != 0) {
			addIssue(
				SceneValidationSeverity::Error,
				entity.id,
				"Entity cannot be its own parent"
			);
		} else if (entity.parentId != 0 && !entitiesById.contains(entity.parentId)) {
			addIssue(
				SceneValidationSeverity::Error,
				entity.id,
				"Parent Entity does not exist: " + std::to_string(entity.parentId)
			);
		}
		std::unordered_set<uint64_t> componentLocalIds;
		for (const SceneComponent& component : entity.components) {
			if (component.localId == 0) {
				addIssue(
					SceneValidationSeverity::Error,
					entity.id,
					"Component local ID must be greater than zero: " +
						component.type
				);
			} else if (!componentLocalIds.insert(component.localId).second) {
				addIssue(
					SceneValidationSeverity::Error,
					entity.id,
					"Entity contains a duplicate Component local ID: " +
						std::to_string(component.localId)
				);
			}
		}
		const bool hasPrefabMetadata =
			!entity.prefabLinks.empty() ||
			!entity.prefabAssetId.empty() ||
			!entity.prefabSourcePath.empty() ||
			entity.prefabInstanceRootId != 0 ||
			entity.prefabLocalId != 0;
		if (hasPrefabMetadata) {
			if (
				(
					entity.prefabAssetId.empty() &&
					entity.prefabSourcePath.empty()
				) ||
				entity.prefabInstanceRootId == 0 ||
				entity.prefabLocalId == 0
			) {
				addIssue(
					SceneValidationSeverity::Error,
					entity.id,
					"Prefab instance metadata is incomplete"
				);
			} else {
				const auto root = entitiesById.find(entity.prefabInstanceRootId);
				if (root == entitiesById.end()) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Prefab instance root does not exist: " +
						std::to_string(entity.prefabInstanceRootId)
					);
				} else {
					const bool assetLinkMatches = !entity.prefabAssetId.empty()
						? root->second->prefabAssetId == entity.prefabAssetId
						: root->second->prefabAssetId.empty() &&
							root->second->prefabSourcePath ==
								entity.prefabSourcePath;
					if (
						root->second->prefabInstanceRootId !=
							entity.prefabInstanceRootId ||
						!assetLinkMatches
					) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Prefab instance root metadata does not match"
					);
					}
				}
				if (!prefabLocalIds[entity.prefabInstanceRootId].insert(
					entity.prefabLocalId
				).second) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Prefab instance contains a duplicate local Entity ID"
					);
				}
			}
		}
		if (!entity.prefabLinks.empty()) {
			const ScenePrefabLink& active = entity.prefabLinks.front();
			if (
				active.assetId != entity.prefabAssetId ||
				active.sourcePath != entity.prefabSourcePath ||
				active.instanceRootId != entity.prefabInstanceRootId ||
				active.localId != entity.prefabLocalId
			) {
				addIssue(
					SceneValidationSeverity::Error,
					entity.id,
					"Active Prefab link does not match compatibility metadata"
				);
			}
			for (size_t linkIndex = 1;
				linkIndex < entity.prefabLinks.size();
				++linkIndex) {
				const ScenePrefabLink& link = entity.prefabLinks[linkIndex];
				if (
					(link.assetId.empty() && link.sourcePath.empty()) ||
					link.instanceRootId == 0 ||
					link.localId == 0
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Nested Prefab link metadata is incomplete"
					);
					continue;
				}
				const auto root = entitiesById.find(link.instanceRootId);
				if (root == entitiesById.end()) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Nested Prefab instance root does not exist: " +
						std::to_string(link.instanceRootId)
					);
				} else {
					const auto rootLink = std::find_if(
						root->second->prefabLinks.begin(),
						root->second->prefabLinks.end(),
						[&link](const ScenePrefabLink& candidate) {
							return candidate.instanceRootId ==
								link.instanceRootId;
						}
					);
					const bool assetMatches =
						rootLink != root->second->prefabLinks.end() &&
						(!link.assetId.empty()
							? rootLink->assetId == link.assetId
							: rootLink->assetId.empty() &&
								rootLink->sourcePath == link.sourcePath);
					if (!assetMatches) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"Nested Prefab root metadata does not match"
						);
					}
				}
				if (!prefabLocalIds[link.instanceRootId].insert(
					link.localId
				).second) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Nested Prefab contains a duplicate local Entity ID"
					);
				}
			}
		}

		std::unordered_set<uint64_t> visited;
		const SceneEntity* current = &entity;
		while (current && current->parentId != 0) {
			if (!visited.insert(current->id).second) {
				if (reportedCycles.insert(entity.id).second) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Hierarchy contains a parent cycle"
					);
				}
				break;
			}
			const auto parent = entitiesById.find(current->parentId);
			current = parent == entitiesById.end() ? nullptr : parent->second;
		}

		bool activeInHierarchy = entity.active;
		std::unordered_set<uint64_t> activeVisited;
		const SceneEntity* activeParent = &entity;
		while (activeInHierarchy && activeParent && activeParent->parentId != 0) {
			if (!activeVisited.insert(activeParent->id).second) {
				activeInHierarchy = false;
				break;
			}
			const auto parent = entitiesById.find(activeParent->parentId);
			activeParent = parent == entitiesById.end() ? nullptr : parent->second;
			if (activeParent && !activeParent->active) {
				activeInHierarchy = false;
			}
		}
		for (const SceneComponent& component : entity.components) {
			auto validateEntityReference = [
				&entitiesById,
				&addIssue,
				&entity
			](uint64_t targetId, const char* label) {
				if (targetId != 0 && !entitiesById.contains(targetId)) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						std::string(label) + " Entity does not exist: " +
						std::to_string(targetId)
					);
				}
			};
			if (component.type == "PrefabAnimator") {
				for (const auto& clip : component.prefabAnimationClips) {
					for (size_t index = 0; index < clip.tracks.size(); ++index) {
						const auto& track = clip.tracks[index];
						if (track.property != "LocalRotation") continue;
						const std::string label = clip.name + " / Track " + std::to_string(index + 1);
						if (track.rotationInterpolation != "QuaternionSlerp" &&
							track.rotationInterpolation != "EulerContinuous") {
							// 将来/未知方式は保存値を残し、Runtimeの互換fallbackを通知する。
							addIssue(SceneValidationSeverity::Warning, entity.id,
								"Unknown rotation interpolation; using QuaternionSlerp: " +
								label + " / " + track.rotationInterpolation);
						} else if (track.rotationInterpolation == "EulerContinuous" && !track.keyframes.empty()) {
							Vector3 sampled{};
							// 実再生と同じ全キー検証を使い、警告だけで不正Eulerを正当化しない。
							if (!ScenePrefabAnimationEvaluator::TrySampleContinuousEuler(
								track, track.keyframes.front().time, sampled)) {
								addIssue(SceneValidationSeverity::Error, entity.id,
									"EulerContinuous requires finite values and nonnegative, strictly ordered key times: " + label);
							}
						}
					}
				}
			} else if (component.type == "AudioSource") {
				if (!std::isfinite(component.audioDopplerScale) || component.audioDopplerScale < 0.0f ||
					component.audioDopplerScale > 1.0f)
					addIssue(SceneValidationSeverity::Error, entity.id, "AudioSource:DopplerScale");
				const bool validSpatialMode = IsValidAudioSpatialMode(
					component.audioSpatialMode
				);
				if (!validSpatialMode) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"AudioSource has an invalid spatialMode: " +
							component.audioSpatialMode
					);
				}
				if (
					component.audioSpatialMode != "TwoD" &&
					(
						component.audioMinimumDistance < 0.0f ||
						component.audioMinimumDistance >= component.audioMaximumDistance
					)
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"3D AudioSource minimumDistance must be >= 0 and below maximumDistance"
					);
				}
				if (
					component.audioSpatialMode == "ThreeDStereoArea" &&
					(!std::isfinite(component.audioStereoAreaWidth) ||
						component.audioStereoAreaWidth <= 0.0f)
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"ThreeD Stereo Area width must be finite and greater than zero"
					);
				}
				const bool streamCompatibilityInvalid =
					component.audioStreamFromDisk &&
					(component.audioSpatialMode != "TwoD" || component.audioBus != "BGM");
				if (streamCompatibilityInvalid) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Stream From Disk requires TwoD spatial mode and BGM Bus"
					);
				}
				if (
					validSpatialMode && component.audioSpatialMode != "TwoD" &&
					!component.audioClipPath.empty() && !streamCompatibilityInvalid
				) {
					if (Audio* audio = Audio::GetInstance();
						audio && audio->CanProbeAudioFileMetadata()) {
						AudioFileMetadata metadata{};
						std::string metadataError;
						if (!audio->TryGetAudioFileMetadata(
							component.audioClipPath.c_str(), metadata, &metadataError
						)) {
							addIssue(
								SceneValidationSeverity::Warning,
								entity.id,
								"AudioSource clip metadata could not be read: " + metadataError
							);
						} else {
							const uint32_t requiredChannels =
								component.audioSpatialMode == "ThreeD" ? 1 : 2;
							if (metadata.channelCount != requiredChannels) {
								addIssue(
									SceneValidationSeverity::Warning,
									entity.id,
									DescribeAudioChannelMismatch(
										component.audioSpatialMode,
										metadata.channelCount
									)
								);
							}
						}
					}
				}
				if (component.audioPersistAcrossScenes && !component.audioStreamFromDisk) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Persist Across Scenes requires Stream From Disk"
					);
				}
				if (!std::isfinite(component.audioBgmFadeSeconds) || component.audioBgmFadeSeconds < 0.0f) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"BGM Fade Seconds must be finite and greater than or equal to zero"
					);
				}
				if (
					component.enabled && activeInHierarchy &&
					component.audioPlayOnStart && component.audioPersistAcrossScenes &&
					component.audioStreamFromDisk &&
					component.audioSpatialMode == "TwoD" && component.audioBus == "BGM"
				) {
					++persistentBgmPlayOnStartCount;
					if (firstPersistentBgmEntityId == 0) {
						firstPersistentBgmEntityId = entity.id;
					}
				}
			} else if (component.type == "AudioListener") {
				if (
					component.audioListenerMode != "ActiveCamera" &&
					component.audioListenerMode != "Entity" &&
					component.audioListenerMode != "Hybrid"
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"AudioListener has an invalid mode: " +
							component.audioListenerMode
					);
				}
				if (component.enabled && activeInHierarchy) {
					++activeAudioListenerCount;
					if (firstAudioListenerEntityId == 0) {
						firstAudioListenerEntityId = entity.id;
					}
				}
			} else if (component.type == "TextRenderer") {
				if (
					!SceneUILayout::IsUIEntity(document, entity) && component.textRenderSpace != "ScreenOverlay" &&
					component.textRenderSpace != "Scene2D"
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"TextRenderer has an unknown renderSpace: " +
							component.textRenderSpace
					);
				}
				if (component.textFontFamily.empty()) {
					addIssue(
						SceneValidationSeverity::Warning,
						entity.id,
						"TextRenderer fontFamily is empty; runtime fallback will be used"
					);
				}
				if (component.textFontSize < 1.0f || component.textFontSize > 512.0f) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"TextRenderer fontSize must be between 1 and 512"
					);
				}
				if (
					component.textFontWeight != "Regular" &&
					component.textFontWeight != "Bold"
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"TextRenderer has an unknown fontWeight: " +
							component.textFontWeight
					);
				}
				if (
					component.textFontStyle != "Normal" &&
					component.textFontStyle != "Italic"
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"TextRenderer has an unknown fontStyle: " +
							component.textFontStyle
					);
				}
				if (
					component.textHorizontalAlignment != "Left" &&
					component.textHorizontalAlignment != "Center" &&
					component.textHorizontalAlignment != "Right"
				) {
					addIssue(SceneValidationSeverity::Error, entity.id,
						"TextRenderer has an unknown horizontalAlignment");
				}
				if (
					component.textVerticalAlignment != "Top" &&
					component.textVerticalAlignment != "Center" &&
					component.textVerticalAlignment != "Bottom"
				) {
					addIssue(SceneValidationSeverity::Error, entity.id,
						"TextRenderer has an unknown verticalAlignment");
				}
				if (
					component.textWrapMode != "NoWrap" &&
					component.textWrapMode != "Word"
				) {
					addIssue(SceneValidationSeverity::Error, entity.id,
						"TextRenderer has an unknown wrapMode");
				}
				if (
					component.textOverflowMode != "Overflow" &&
					component.textOverflowMode != "Clip" &&
					component.textOverflowMode != "Ellipsis"
				) {
					addIssue(SceneValidationSeverity::Error, entity.id,
						"TextRenderer has an unknown overflowMode");
				}
				if (
					component.textLayoutSize.x < 0.0f ||
					component.textLayoutSize.y < 0.0f ||
					component.textLineSpacing < 0.1f ||
					component.textOpacity < 0.0f || component.textOpacity > 1.0f
				) {
					addIssue(SceneValidationSeverity::Error, entity.id,
					"TextRenderer contains an invalid layout or opacity value");
				}
				if (component.textHasPlacementProfiles && !SceneUILayout::IsUIEntity(document, entity)) {
					const auto validPlacement = [](const Text2DPlacement& placement, bool overlay) {
						return placement.scale.x > 0.0f && placement.scale.y > 0.0f &&
							(!overlay || (placement.viewportAnchor.x >= 0.0f && placement.viewportAnchor.x <= 1.0f &&
								placement.viewportAnchor.y >= 0.0f && placement.viewportAnchor.y <= 1.0f));
					};
					if (!validPlacement(component.textOverlayPlacement, true) ||
						!validPlacement(component.textScene2DPlacement, false)) {
						addIssue(SceneValidationSeverity::Error, entity.id,
							"TextRenderer contains an invalid 2D placement profile");
					}
				}
			} else if (component.type == "TextMotion") {
				const SceneComponent* textRenderer =
					SceneEntityQuery::FindEnabledComponent(entity, "TextRenderer");
				if (!textRenderer) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"TextMotion requires an enabled TextRenderer on the same Entity"
					);
				}
				std::unordered_set<std::string> clipIds;
				for (const SceneTextMotionClip& clip : component.textMotionClips) {
					if (clip.id.empty() || !clipIds.insert(clip.id).second) {
						addIssue(SceneValidationSeverity::Error, entity.id,
							"TextMotion contains an empty or duplicate clip Id");
					}
					if (clip.keyframes.size() < 2) {
						addIssue(SceneValidationSeverity::Error, entity.id,
							"TextMotion clip requires at least two keyframes: " + clip.id);
					}
					float previousTime = -1.0f;
					for (const SceneTextMotionKeyframe& keyframe : clip.keyframes) {
						const bool validEasing =
							keyframe.easingToNext == "Linear" ||
							keyframe.easingToNext == "EaseIn" ||
							keyframe.easingToNext == "EaseOut" ||
							keyframe.easingToNext == "EaseInOut" ||
							keyframe.easingToNext == "SmoothStep";
						if (!std::isfinite(keyframe.timeSeconds) ||
							!std::isfinite(keyframe.positionOffset.x) ||
							!std::isfinite(keyframe.positionOffset.y) ||
							!std::isfinite(keyframe.rotationOffset) ||
							!std::isfinite(keyframe.scaleMultiplier.x) ||
							!std::isfinite(keyframe.scaleMultiplier.y) ||
							!std::isfinite(keyframe.opacityMultiplier) ||
							keyframe.timeSeconds < 0.0f ||
							keyframe.timeSeconds <= previousTime ||
							keyframe.scaleMultiplier.x <= 0.0f ||
							keyframe.scaleMultiplier.y <= 0.0f ||
							keyframe.opacityMultiplier < 0.0f ||
							keyframe.opacityMultiplier > 1.0f || !validEasing) {
							addIssue(SceneValidationSeverity::Error, entity.id,
								"TextMotion clip contains an invalid keyframe: " + clip.id);
							break;
						}
						previousTime = keyframe.timeSeconds;
					}
					if (!clip.keyframes.empty() &&
						(clip.keyframes.front().timeSeconds != 0.0f ||
							clip.keyframes.back().timeSeconds <= 0.0f)) {
						addIssue(SceneValidationSeverity::Error, entity.id,
							"TextMotion clip must start at zero and end after zero: " +
								clip.id);
					}
				}
			} else if (component.type == "Light") {
				if (
					component.lightType != "Directional" &&
					component.lightType != "Point" &&
					component.lightType != "Spot"
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"Light has an unknown lightType: " + component.lightType
					);
					continue;
				}
				if (!component.enabled || !activeInHierarchy) {
					continue;
				}
				if (component.lightType == "Directional") {
					++directionalLightCount;
					if (directionalLightCount > 1) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"Only the first active Directional Light is rendered"
						);
					}
				} else if (component.lightType == "Point") {
					++pointLightCount;
					if (pointLightCount > 16) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"Only the first 16 active Point Lights are rendered"
						);
					}
				} else {
					++spotLightCount;
					if (spotLightCount > 8) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"Only the first 8 active Spot Lights are rendered"
						);
					}
					if (component.lightCastsShadow) {
						++spotShadowCount;
						if (spotShadowCount > 4) {
							addIssue(
								SceneValidationSeverity::Warning,
								entity.id,
								"Only the first 4 active Spot Light shadows are rendered"
							);
						}
					}
				}
			} else if (component.type == "MonitorRenderer") {
				validateEntityReference(
					component.monitorCameraEntityId,
					"Monitor camera"
				);
			} else if (component.type == "CameraSwitcher") {
				if (component.enabled && activeInHierarchy) {
					++cameraSwitcherCount;
					if (cameraSwitcherCount > 1) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"Only the first active CameraSwitcher is used"
						);
					}
				}
				std::unordered_set<uint64_t> registeredCameraIds;
				for (const SceneCameraSwitchEntry& entry :
					component.cameraSwitchEntries) {
					validateEntityReference(
						entry.cameraEntityId,
						"CameraSwitcher camera"
					);
					const SceneEntity* cameraEntity = entry.cameraEntityId != 0
						? document.FindEntity(entry.cameraEntityId)
						: nullptr;
					if (
						!entry.cameraEntityName.empty() &&
						(!cameraEntity ||
							cameraEntity->name != entry.cameraEntityName)
					) {
						cameraEntity = document.FindEntityByName(
							entry.cameraEntityName
						);
					}
					if (!cameraEntity) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"CameraSwitcher contains an unresolved camera"
						);
						continue;
					}
					const bool hasCamera = std::any_of(
						cameraEntity->components.begin(),
						cameraEntity->components.end(),
						[](const SceneComponent& candidate) {
							return candidate.enabled && candidate.type == "Camera";
						}
					);
					if (!hasCamera) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"CameraSwitcher target has no enabled Camera: " +
								cameraEntity->name
						);
					} else if (!registeredCameraIds.insert(cameraEntity->id).second) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"CameraSwitcher contains a duplicate camera: " +
								cameraEntity->name
						);
					}
				}
				if (component.cameraSwitchEntries.empty()) {
					addIssue(
						SceneValidationSeverity::Warning,
						entity.id,
						"CameraSwitcher has no registered cameras"
					);
				}
			} else if (component.type == "ThirdPersonCamera") {
				if (!SceneComponent::IsValidThirdPersonZoomRange(component.thirdPersonZoomMinDistance, component.thirdPersonZoomMaxDistance)) {
					addIssue(SceneValidationSeverity::Warning, entity.id, "ThirdPersonCamera:ZoomRange");
				}
				const bool hasCamera = std::any_of(
					entity.components.begin(),
					entity.components.end(),
					[](const SceneComponent& candidate) {
						return candidate.enabled && candidate.type == "Camera";
					}
				);
				if (!hasCamera) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"ThirdPersonCamera requires Camera on the same Entity"
					);
				}
				validateEntityReference(
					component.thirdPersonTargetEntityId,
					"ThirdPerson target"
				);
				if (
					component.thirdPersonTargetEntityId == 0 &&
					!component.thirdPersonTargetEntityName.empty() &&
					!document.FindEntityByName(
						component.thirdPersonTargetEntityName
					)
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"ThirdPerson target name cannot be resolved: " +
							component.thirdPersonTargetEntityName
					);
				}
				if (
					component.thirdPersonYawReference != "World" &&
					component.thirdPersonYawReference != "Target"
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"ThirdPersonCamera has an unknown yawReference: " +
							component.thirdPersonYawReference
					);
				}
			} else if (component.type == "AgentBehavior") {
				validateEntityReference(
					component.agentBoundsEntityId,
					"Agent bounds"
				);
				validateEntityReference(
					component.agentAttractorEntityId,
					"Agent attractor"
				);
			} else if (component.type == "EntityReference") {
				if (component.entityReferenceName.empty()) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"EntityReference referenceName is empty"
					);
				}
				const SceneEntityReference& reference =
					component.entityReferenceTarget;
				if (reference.entityId == 0) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"EntityReference target Entity ID is empty"
					);
				} else if (
					reference.sceneId.empty() ||
					reference.sceneId == sceneId
				) {
					validateEntityReference(
						reference.entityId,
						"EntityReference target"
					);
				}
				if (
					reference.sceneId.empty() &&
					!reference.instanceKey.empty()
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"EntityReference instanceKey requires a target sceneId"
					);
				} else if (
					!reference.sceneId.empty() &&
					catalog &&
					!catalog->Find(reference.sceneId)
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"EntityReference target Scene is not registered: " +
						reference.sceneId
					);
				}
			} else if (component.type == "SceneTransition") {
				if (component.sceneTransitionTargetSceneId.empty()) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"SceneTransition targetSceneId is empty"
					);
				} else if (catalog &&
					!catalog->Find(component.sceneTransitionTargetSceneId)) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"SceneTransition target is not registered: " +
						component.sceneTransitionTargetSceneId
					);
				}
			} else if (component.type == "StatSet") {
				std::unordered_set<std::string> statIds;
				for (const SceneStatDefinition& stat : component.stats) {
					if (stat.id.empty()) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"StatSet contains an empty Stat Id"
						);
					} else if (!statIds.insert(stat.id).second) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"StatSet contains a duplicate Stat Id: " + stat.id
						);
					}
					if (!std::isfinite(stat.minValue) || !std::isfinite(stat.maxValue) || !std::isfinite(stat.initialValue))
						addIssue(SceneValidationSeverity::Error, entity.id, "StatFlags:InvalidNumber " + stat.id);
					if (stat.maxValue < stat.minValue) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"Stat max is below min: " + stat.id
						);
					}
				}
				for (const auto& flag : component.flags) {
					if (flag.id.empty() || !statIds.insert(flag.id).second)
						addIssue(SceneValidationSeverity::Error, entity.id, "StatFlags:InvalidId " + flag.id);
				}
			} else if (component.type == "EventTrigger") {
				auto validateCameraEventTarget = [
					&addIssue,
					&document,
					&entity
				](
					uint64_t targetId,
					const std::string& targetName,
					const char* componentName,
					const char* label,
					bool checkPathPoints,
					bool allowInactiveTarget = false
				) {
					if (targetId == 0 && targetName.empty()) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							std::string(label) + " target is not set"
						);
						return;
					}
					const SceneEntity* target = targetId != 0
						? document.FindEntity(targetId)
						: nullptr;
					if (!target && !targetName.empty()) {
						target = document.FindEntityByName(targetName);
					}
					const SceneComponent* targetComponent = target
						? SceneEntityQuery::FindEnabledComponent(
							*target, componentName
						)
						: nullptr;
					if (
						!target || !targetComponent ||
						(!allowInactiveTarget &&
							!SceneEntityQuery::IsEntityActiveInHierarchy(document, *target))
					) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							std::string(label) +
								" target is unresolved, inactive, or disabled"
						);
						return;
					}
					if (!checkPathPoints) {
						return;
					}
					const bool hasPoint = std::any_of(
						document.GetEntities().begin(),
						document.GetEntities().end(),
						[&document, target](const SceneEntity& candidate) {
							return candidate.parentId == target->id &&
								SceneEntityQuery::IsEntityActiveInHierarchy(
									document, candidate
								) &&
								SceneEntityQuery::FindEnabledComponent(
									candidate, "CameraPathPoint"
								);
						}
					);
					if (!hasPoint) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"CameraPath Event target has no active CameraPathPoint"
						);
					}
					if (!targetComponent->cameraPathTargetCameraName.empty()) {
						const SceneEntity* targetCamera = document.FindEntityByName(
							targetComponent->cameraPathTargetCameraName
						);
						if (
							!targetCamera ||
							!SceneEntityQuery::IsEntityActiveInHierarchy(
								document, *targetCamera
							) ||
							!SceneEntityQuery::FindEnabledComponent(
								*targetCamera, "Camera"
							)
						) {
							addIssue(
								SceneValidationSeverity::Warning,
								entity.id,
								"CameraPath Event target has an unresolved target Camera"
							);
						}
					}
				};
				auto resolveEventTarget = [&document](
					uint64_t targetId,
					const std::string& targetName
				) -> const SceneEntity* {
					const SceneEntity* target = targetId != 0
						? document.FindEntity(targetId)
						: nullptr;
					if (!target && !targetName.empty()) {
						target = document.FindEntityByName(targetName);
					}
					return target;
				};
				auto hasActiveParentHierarchy = [&document](const SceneEntity& target) {
					std::unordered_set<uint64_t> visited;
					const SceneEntity* current = &target;
					while (current->parentId != 0) {
						if (!visited.insert(current->id).second) {
							return false;
						}
						current = document.FindEntity(current->parentId);
						if (!current || !current->active) {
							return false;
						}
					}
					return true;
				};
				// 演出入口だけを診断する。従来のGameplay Clipには新制約を適用しない。
				auto validatePresentationTarget = [&](uint64_t targetId, const std::string& targetName,
					const std::string& clipName, bool needsClip) {
					const SceneEntity* owner = targetId != 0 ? document.FindEntity(targetId) : nullptr;
					if (targetId == 0 && !targetName.empty()) {
						size_t count = 0;
						for (const SceneEntity& candidate : document.GetEntities()) {
							if (candidate.name == targetName) { owner = &candidate; ++count; }
						}
						if (count != 1) owner = nullptr;
					}
					const SceneComponent* animator = owner
						? SceneEntityQuery::FindEnabledComponent(*owner, "PrefabAnimator") : nullptr;
					if ((targetId == 0 && targetName.empty()) || !animator) {
						addIssue(SceneValidationSeverity::Error, entity.id,
							"Presentation target is unset, unresolved, or has no enabled PrefabAnimator");
						return;
					}
					if (!needsClip) return;
					if (!hasActiveParentHierarchy(*owner)) {
						addIssue(SceneValidationSeverity::Error, entity.id, "Presentation target has an inactive or invalid parent");
					}
					auto checkOwnership = [&](const SceneEntity& target) {
						for (const char* type : { "PhysicsBody", "PlayerBehavior", "AttackSet", "StateMachine",
							"EnemyBehavior", "AgentBehavior", "Projectile", "BoneAttachment" }) {
							if (SceneEntityQuery::FindEnabledComponent(target, type)) {
								addIssue(SceneValidationSeverity::Error, entity.id,
									"Presentation Transform ownership conflicts with " + std::string(type) +
									" on Entity " + std::to_string(target.id));
							}
						}
					};
					checkOwnership(*owner);
					const ScenePrefabAnimationClip* selectedClip = nullptr;
					size_t clipCount = 0;
					for (const ScenePrefabAnimationClip& clip : animator->prefabAnimationClips) {
						if (clip.playOnStart) addIssue(SceneValidationSeverity::Error, entity.id,
							"Presentation Animator conflicts with Play On Start: " + clip.name);
						if (clip.name == clipName) { selectedClip = &clip; ++clipCount; }
					}
					if (clipName.empty() || clipCount != 1) {
						addIssue(SceneValidationSeverity::Error, entity.id,
							"Presentation requires an explicit, unique Clip name: " + clipName);
						return;
					}
					if (selectedClip->loop || !std::isfinite(selectedClip->duration) || selectedClip->duration <= 0.0f) {
						addIssue(SceneValidationSeverity::Error, entity.id,
							"Presentation Clip must be non-Loop with a positive finite duration: " + clipName);
					}
					std::unordered_map<uint64_t, std::unordered_set<std::string>> properties;
					for (const SceneAnimationTrack& track : selectedClip->tracks) {
						const SceneEntity* target = track.targetEntityId != 0
							? document.FindEntity(track.targetEntityId) : nullptr;
						if (track.targetEntityId == 0) {
							if (track.targetEntityName.empty()) target = owner;
							else {
								size_t count = 0;
								for (const SceneEntity& candidate : document.GetEntities()) {
									if (candidate.name == track.targetEntityName) { target = &candidate; ++count; }
								}
								if (count != 1) target = nullptr;
							}
						}
						if (!target || (target->id != owner->id && !document.IsDescendantOf(target->id, owner->id))) {
							addIssue(SceneValidationSeverity::Error, entity.id,
								"Presentation Track target must resolve uniquely to its owner or descendant");
							continue;
						}
						if (target != owner) checkOwnership(*target);
						const SceneEntity* current = target;
						std::unordered_set<uint64_t> visited;
						while (current && current->id != owner->id) {
							if (!current->active || !visited.insert(current->id).second) {
								addIssue(SceneValidationSeverity::Error, entity.id, "Presentation Track has an inactive descendant target or parent");
								break;
							}
							current = document.FindEntity(current->parentId);
						}
						if (track.property != "LocalPosition" && track.property != "LocalRotation" && track.property != "LocalScale") {
							addIssue(SceneValidationSeverity::Error, entity.id, "Presentation supports Transform Tracks only: " + track.property);
						}
						if (!properties[target->id].insert(track.property).second) {
							addIssue(SceneValidationSeverity::Error, entity.id, "Presentation contains a duplicate target/property Track: " + track.property);
						}
						for (const SceneAnimationKeyframe& key : track.keyframes) {
							if (!std::isfinite(key.time) || !std::isfinite(key.value.x) || !std::isfinite(key.value.y) ||
								!std::isfinite(key.value.z) || !std::isfinite(key.positionBulge.x) ||
								!std::isfinite(key.positionBulge.y) || !std::isfinite(key.positionBulge.z)) {
								addIssue(SceneValidationSeverity::Error, entity.id, "Presentation Track contains non-finite key values");
								break;
							}
						}
					}
				};
				std::unordered_set<uint64_t> onStartActivatedEntityIds;
				if (component.enabled && activeInHierarchy) {
					for (const SceneEventBinding& binding : component.eventBindings) {
						if (binding.triggerType != "OnStart") {
							continue;
						}
						for (const SceneEventAction& action : binding.actions) {
							if (action.type != "SetEntityActive" || !action.active) {
								continue;
							}
							const SceneEntity* target = resolveEventTarget(
								action.targetEntityId,
								action.targetEntityName
							);
							if (target && hasActiveParentHierarchy(*target)) {
								onStartActivatedEntityIds.insert(target->id);
							}
						}
					}
				}
				auto isActivatedOnStart = [
					&onStartActivatedEntityIds,
					&resolveEventTarget
				](uint64_t targetId, const std::string& targetName) {
					const SceneEntity* target = resolveEventTarget(targetId, targetName);
					return target && onStartActivatedEntityIds.contains(target->id);
				};
				// フラグ参照はRuntimeと同じく、明示IDを優先し同名の曖昧さを拒否する。
				const auto resolveFlagTarget = [&](uint64_t id, const std::string& name) -> const SceneEntity* {
					if (id) return document.FindEntity(id);
					if (name.empty()) return &entity;
					const SceneEntity* result = nullptr;
					for (const auto& candidate : document.GetEntities()) {
						if (candidate.name != name) continue;
						if (result) return nullptr;
						result = &candidate;
					}
					return result;
				};
				for (const SceneEventBinding& binding : component.eventBindings) {
					const bool triggerUsesTarget =
						binding.triggerType == "OnStatReachedMin" ||
						binding.triggerType == "OnStatCompare" ||
						binding.triggerType == "OnFlagChanged" || binding.triggerType == "OnFlagCompare" ||
						binding.triggerType == "OnPositionReached";
					if (triggerUsesTarget) {
						validateEntityReference(
							binding.targetEntityId,
							"Event target"
						);
					}
					if (binding.triggerType == "OnHealthDamaged") {
						const auto* target = healthTarget(entity, binding.targetEntityId, binding.targetEntityName);
						if (binding.executionDomain != "Gameplay" || !target || !SceneEntityQuery::FindEnabledComponent(*target, "Health"))
							addIssue(SceneValidationSeverity::Error, entity.id, "Health:InvalidEventTarget");
					}
					if (binding.triggerType == "OnFlagChanged" || binding.triggerType == "OnFlagCompare") {
						const SceneEntity* target = resolveFlagTarget(binding.targetEntityId, binding.targetEntityName);
						const SceneComponent* stats = target ? SceneEntityQuery::FindEnabledComponent(*target, "StatSet") : nullptr;
						if (binding.executionDomain != "Gameplay" || !stats ||
							std::none_of(stats->flags.begin(), stats->flags.end(), [&](const auto& f) { return f.id == binding.flagId; }))
							addIssue(SceneValidationSeverity::Error, entity.id, "StatFlags:InvalidReference " + binding.flagId);
					}
					if (binding.triggerType == "OnKeyPressed") {
						std::unordered_set<BYTE> seen;
						const auto validateKey = [&](const std::string& name) {
							const BYTE key = ResolveSceneInputKey(name);
							if (!key) addIssue(SceneValidationSeverity::Error, entity.id, "EventKeys:Invalid " + name);
							else if (!seen.insert(key).second) addIssue(SceneValidationSeverity::Warning, entity.id, "EventKeys:Duplicate " + name);
						};
						validateKey(binding.triggerKey);
						for (const auto& name : binding.additionalTriggerKeys) validateKey(name);
					}
					if (binding.triggerType == "OnCameraPathCompleted") {
						validateCameraEventTarget(
							binding.targetEntityId,
							binding.targetEntityName,
							"CameraPath",
							"OnCameraPathCompleted",
							true
						);
					}
					if (binding.triggerType == "OnAudioFinished") {
						validateCameraEventTarget(
							binding.targetEntityId,
							binding.targetEntityName,
							"AudioSource",
							"OnAudioFinished",
							false
						);
					}
					if (binding.triggerType == "OnTextMotionCompleted") {
						validateCameraEventTarget(
							binding.targetEntityId,
							binding.targetEntityName,
							"TextMotion",
							"OnTextMotionCompleted",
							false,
							isActivatedOnStart(
								binding.targetEntityId,
								binding.targetEntityName
							)
						);
						const SceneEntity* target = binding.targetEntityId != 0
							? document.FindEntity(binding.targetEntityId) : nullptr;
						if (!target && !binding.targetEntityName.empty()) {
							target = document.FindEntityByName(binding.targetEntityName);
						}
						const SceneComponent* motion = target
							? SceneEntityQuery::FindEnabledComponent(*target, "TextMotion")
							: nullptr;
						if (motion && !binding.textMotionClipId.empty() &&
							!std::any_of(
								motion->textMotionClips.begin(),
								motion->textMotionClips.end(),
								[&binding](const SceneTextMotionClip& clip) {
									return clip.id == binding.textMotionClipId;
								}
							)) {
							addIssue(SceneValidationSeverity::Error, entity.id,
								"OnTextMotionCompleted clip Id is unresolved: " +
									binding.textMotionClipId);
						}
					}
					if (binding.triggerType == "OnPresentationClipCompleted") {
						validatePresentationTarget(binding.targetEntityId, binding.targetEntityName,
							binding.presentationClipName, true);
					}
					for (size_t actionIndex = 0;
						actionIndex < binding.actions.size();
						++actionIndex) {
						const SceneEventAction& action = binding.actions[actionIndex];
						if (action.type == "RequestWeaponPickup") {
							const auto keys = ResolveSceneInputKeys(binding.triggerKey, binding.additionalTriggerKeys);
							const auto keyConflicts = [&](const SceneEventBinding& other) {
								if (&other == &binding || other.triggerType != "OnKeyPressed" ||
									other.executionDomain != "Gameplay" || other.actions.empty()) return false;
								const auto otherKeys = ResolveSceneInputKeys(other.triggerKey, other.additionalTriggerKeys);
								return !keys.empty() && std::find(otherKeys.begin(), otherKeys.end(), keys.front()) != otherKeys.end();
							};
							const auto& entities = document.GetEntities();
							const bool reservedByGameplay = std::any_of(entities.begin(), entities.end(), [&](const SceneEntity& source) {
								const auto* events = SceneEntityQuery::FindEnabledComponent(source, "EventTrigger");
								return events && SceneEntityQuery::IsEntityActiveInHierarchy(document, source) &&
									std::any_of(events->eventBindings.begin(), events->eventBindings.end(), keyConflicts);
							});
							if (binding.triggerType != "OnKeyPressed" || binding.executionDomain != "Gameplay" ||
								keys.size() != 1 || binding.actions.size() != 1 ||
								!SceneEntityQuery::FindEnabledComponent(entity, "WeaponPickup") || reservedByGameplay)
								addIssue(SceneValidationSeverity::Error, entity.id, "WeaponPickup:Input");
						}
						if (action.type == "ApplyDamage") {
							const auto* target = healthTarget(entity, action.targetEntityId, action.targetEntityName);
							if (binding.executionDomain != "Gameplay" || !target || !SceneEntityQuery::FindEnabledComponent(*target, "Health"))
								addIssue(SceneValidationSeverity::Error, entity.id, "Health:InvalidEventTarget");
							if (!std::isfinite(action.value) || action.value <= 0.0f)
								addIssue(SceneValidationSeverity::Error, entity.id, "Health:InvalidDamage");
						}
						if (action.type == "SetFlag") {
							const SceneEntity* target = resolveFlagTarget(action.targetEntityId, action.targetEntityName);
							const SceneComponent* stats = target ? SceneEntityQuery::FindEnabledComponent(*target, "StatSet") : nullptr;
							if (binding.executionDomain != "Gameplay" || !stats ||
								std::none_of(stats->flags.begin(), stats->flags.end(), [&](const auto& f) { return f.id == action.flagId; }))
								addIssue(SceneValidationSeverity::Error, entity.id, "StatFlags:InvalidReference " + action.flagId);
						}
						const bool actionUsesTarget =
							action.type == "ModifyStat" || action.type == "SetFlag" ||
							action.type == "SetEntityActive" ||
							action.type == "InstantiatePrefab" ||
							action.type == "ChangeState" ||
							action.type == "PlayAudio" ||
							action.type == "StopAudio" ||
							action.type == "PauseAudio" ||
							action.type == "ResumeAudio" ||
							action.type == "PlayTextMotion" ||
							action.type == "StopTextMotion" ||
								action.type == "ResetTextMotion" ||
								action.type == "PlayPresentationClip" ||
								action.type == "StopPresentationClip" ||
								action.type == "ResetPresentationClip";
						if (actionUsesTarget) {
							validateEntityReference(
								action.targetEntityId,
								"Event action target"
							);
						}
						if (
							(action.type == "PlayAudio" || action.type == "StopAudio" ||
								action.type == "PauseAudio" || action.type == "ResumeAudio")
						) {
							validateCameraEventTarget(
								action.targetEntityId, action.targetEntityName, "AudioSource",
								action.type.c_str(), false
							);
						}
						if (
							action.type == "PlayCameraPath" ||
							action.type == "StopCameraPath"
						) {
							validateCameraEventTarget(
								action.targetEntityId,
								action.targetEntityName,
								"CameraPath",
								action.type.c_str(),
								action.type == "PlayCameraPath"
							);
						} else if (action.type == "SelectCamera") {
							validateCameraEventTarget(
								action.targetEntityId,
								action.targetEntityName,
								"Camera",
								"SelectCamera",
								false
							);
						}
						if (
							action.type == "PlayTextMotion" ||
							action.type == "StopTextMotion" ||
							action.type == "ResetTextMotion"
						) {
							const bool activatedByEarlierOnStartAction =
								binding.triggerType == "OnStart" &&
								std::any_of(
									binding.actions.begin(),
									binding.actions.begin() + actionIndex,
									[&action](const SceneEventAction& priorAction) {
										if (priorAction.type != "SetEntityActive" ||
											!priorAction.active) {
											return false;
										}
										if (action.targetEntityId != 0) {
											return priorAction.targetEntityId == action.targetEntityId;
										}
										return !action.targetEntityName.empty() &&
											priorAction.targetEntityName == action.targetEntityName;
									}
								);
							validateCameraEventTarget(
								action.targetEntityId,
								action.targetEntityName,
								"TextMotion",
								action.type.c_str(),
								false,
								action.type == "PlayTextMotion" &&
									(binding.triggerType == "OnStart"
										? activatedByEarlierOnStartAction
										: isActivatedOnStart(
											action.targetEntityId,
											action.targetEntityName
										))
							);
							if (action.type == "PlayTextMotion") {
								const SceneEntity* target = action.targetEntityId != 0
									? document.FindEntity(action.targetEntityId) : nullptr;
								if (!target && !action.targetEntityName.empty()) {
									target = document.FindEntityByName(action.targetEntityName);
								}
								const SceneComponent* motion = target
									? SceneEntityQuery::FindEnabledComponent(*target, "TextMotion")
									: nullptr;
								const bool hasClip = motion && std::any_of(
									motion->textMotionClips.begin(),
									motion->textMotionClips.end(),
									[&action](const SceneTextMotionClip& clip) {
										return clip.id == action.textMotionClipId;
									}
								);
								if (!hasClip) {
									addIssue(SceneValidationSeverity::Error, entity.id,
										"PlayTextMotion clip Id is unresolved: " +
											action.textMotionClipId);
								}
							}
						}
						if (action.type == "PlayPresentationClip" || action.type == "StopPresentationClip" ||
							action.type == "ResetPresentationClip") {
							validatePresentationTarget(action.targetEntityId, action.targetEntityName,
								action.presentationClipName, action.type == "PlayPresentationClip");
						}
						if (
							action.type == "SetPostProcessProfile" ||
							action.type == "NextPostProcessProfile"
						) {
							const SceneEntity* manager =
								action.postProcessManagerEntityId != 0
								? document.FindEntity(action.postProcessManagerEntityId)
								: nullptr;
							if (!manager && !action.postProcessManagerEntityName.empty()) {
								manager = document.FindEntityByName(
									action.postProcessManagerEntityName
								);
							}
							const SceneComponent* managerComponent = nullptr;
							if (manager) {
								const auto componentIterator = std::find_if(
									manager->components.begin(),
									manager->components.end(),
									[](const SceneComponent& candidate) {
										return candidate.enabled &&
											candidate.type == "PostProcessProfileManager";
									}
								);
								if (componentIterator != manager->components.end()) {
									managerComponent = &*componentIterator;
								}
							}
							if (!managerComponent) {
								addIssue(
									SceneValidationSeverity::Error,
									entity.id,
									"Event PostProcess action has an unresolved or disabled manager"
								);
							} else if (action.type == "NextPostProcessProfile" &&
								managerComponent->postProcessProfiles.empty()) {
								addIssue(
									SceneValidationSeverity::Warning,
									entity.id,
									"NextPostProcessProfile manager has no profiles"
								);
							} else if (action.type == "SetPostProcessProfile") {
								const bool profileExists = std::any_of(
									managerComponent->postProcessProfiles.begin(),
									managerComponent->postProcessProfiles.end(),
									[&action](const ScenePostProcessProfile& profile) {
										return profile.id == action.postProcessProfileId;
									}
								);
								if (!profileExists) {
									addIssue(
										SceneValidationSeverity::Error,
										entity.id,
										"SetPostProcessProfile profile cannot be resolved: " +
											action.postProcessProfileId
									);
								}
							}
						}
						if (
							action.type == "ChangeState" &&
							action.stateName.empty()
						) {
							addIssue(
								SceneValidationSeverity::Warning,
								entity.id,
								"ChangeState action has an empty state name"
							);
						}
						if (
							action.type == "SceneTransition" &&
							!action.transitionAssetPath.empty() &&
							(action.sceneId.empty() || !IsTransitionReferenceAvailable(action.transitionAssetPath))
						) {
							addIssue(SceneValidationSeverity::Error,entity.id,
								"Event SceneTransition asset is missing or invalid: "+action.transitionAssetPath);
						}
						if (
							action.type == "SceneTransition" &&
							!action.sceneId.empty() &&
							catalog &&
							!catalog->Find(action.sceneId)
						) {
							addIssue(
								SceneValidationSeverity::Error,
								entity.id,
								"Event SceneTransition target is not registered: " +
									action.sceneId
							);
						}
					}
				}
			} else if (component.type == "PostProcessProfileManager") {
				std::unordered_set<std::string> profileIds;
				for (const ScenePostProcessProfile& profile :
					component.postProcessProfiles) {
					if (profile.id.empty()) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"PostProcessProfileManager contains an empty Profile Id"
						);
					} else if (!profileIds.insert(profile.id).second) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"PostProcessProfileManager contains a duplicate Profile Id: " +
								profile.id
						);
					}
					if (profile.label.empty()) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"PostProcessProfileManager Profile has an empty label: " +
								profile.id
						);
					}
					const ScenePostProcessSettings& settings = profile.settings;
					if (
						settings.pixelationBlockSize < 1 ||
						settings.pixelationBlockSize > 64 ||
						settings.motionBlurStrength < 0.0f ||
						settings.motionBlurStrength > 1.0f ||
						settings.motionBlurSamples < 2 ||
						settings.motionBlurSamples > 32 ||
						settings.motionBlurMaxRadius < 0.0f ||
						settings.motionBlurMaxRadius > 64.0f ||
						settings.chromaticAberrationCenter.x < 0.0f ||
						settings.chromaticAberrationCenter.x > 1.0f ||
						settings.chromaticAberrationCenter.y < 0.0f ||
						settings.chromaticAberrationCenter.y > 1.0f ||
						settings.chromaticAberrationIntensity < 0.0f ||
						settings.chromaticAberrationFalloff <= 0.0f
					) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"Post Process settings are outside the supported range: " + profile.id
						);
					}
				}
			} else if (component.type == "AttackSet") {
				if (component.enabled) {
					// 参照の壊れた槍をEditorで開いて修正できるよう、構成の失効は警告へ渡す。
					const auto* issue = SpearComboIssue(document, entity, component, component.attackSetSpearCombo);
					if (*issue) addIssue(SceneValidationSeverity::Warning, entity.id, issue);
					const auto& backflip = component.attackSetSwordBackflip;
					if (backflip.enabled) {
						const SceneEntity* player = nullptr;
						for (const auto& candidate : document.GetEntities()) {
							if (!SceneEntityQuery::FindEnabledComponent(candidate, "PlayerBehavior") ||
								!SceneEntityQuery::FindEnabledComponent(candidate, "StateMachine")) continue;
							// 武器原本やPlayerが複数のSceneでは、ここでは武器内の参照だけを検査する。
							if (player) {
								player = nullptr;
								break;
							}
							player = &candidate;
						}
						const auto* swordIssue = SwordBackflipIssue(component, backflip, player);
						if (*swordIssue) addIssue(SceneValidationSeverity::Warning, entity.id, swordIssue);
					}
				}
				for (const SceneAttackDefinition& attack : component.attackDefinitions) {
					if (attack.cameraShake && !attack.cameraShake->IsValid(attack.windup + attack.activeTime + attack.recovery))
						addIssue(SceneValidationSeverity::Warning, entity.id, "AttackCameraShake:Invalid / " + attack.name);
					if (attack.weaponBreakMode == SceneWeaponBreakMode::Timeline &&
						!SceneAttackDefinition::IsValidWeaponBreakTime(attack.weaponBreakTime, attack.windup + attack.activeTime + attack.recovery))
						addIssue(SceneValidationSeverity::Error, entity.id, "AttackWeaponBreak:InvalidTime / " + attack.name);
					if (!attack.swingAudioClipPath.empty()) {
						const float duration = attack.windup + attack.activeTime + attack.recovery;
						if (!IsAudioResourceReferenceAvailable(attack.swingAudioClipPath))
							addIssue(SceneValidationSeverity::Warning, entity.id, "AttackAudio:SwingClip / " + attack.name);
						if (!std::isfinite(attack.swingAudioTime) || !std::isfinite(duration) ||
							attack.swingAudioTime < 0.0f || attack.swingAudioTime > duration)
							addIssue(SceneValidationSeverity::Warning, entity.id, "AttackAudio:SwingTime / " + attack.name);
					}
					if (!attack.hitAudioClipPath.empty() && !IsAudioResourceReferenceAvailable(attack.hitAudioClipPath))
						addIssue(SceneValidationSeverity::Warning, entity.id, "AttackAudio:HitClip / " + attack.name);
					if (const auto* issue = SpearSphereAxisIssue(document, entity, component, attack, attack.sphereAxisScale); *issue)
						addIssue(SceneValidationSeverity::Error, entity.id, issue);
					if (!SceneAttackDefinition::IsValidSoftLock(attack.softLockDistance, attack.softLockMaxAngleDegrees))
						addIssue(SceneValidationSeverity::Error, entity.id, "AttackSoftLock:InvalidRange / " + attack.name);
					for (size_t windowIndex = 0;
						windowIndex < attack.hitWindows.size(); ++windowIndex) {
						const SceneAttackHitWindow& window =
							attack.hitWindows[windowIndex];
						if (!window.geometryTrack.keys.empty()) {
						const auto* target = document.FindEntity(window.hitBoxEntityId);
						if (!target && !window.hitBoxEntityName.empty()) target = document.FindEntityByName(window.hitBoxEntityName);
						const auto* collider = target ? SceneEntityQuery::FindEnabledComponent(*target,"OBBCollider") : nullptr;
						SceneAttackHitGeometryEvaluator::Issue issue;
						if (!AttackGeometryTarget(document,target,window)) issue.code = "Target";
						else SceneAttackHitGeometryEvaluator::Validate(window,attack.windup+attack.activeTime+attack.recovery,collider->colliderShape,issue);
						if (!issue.code.empty()) addIssue(SceneValidationSeverity::Warning,entity.id,
							"AttackHitGeometry:"+issue.code+" / "+attack.name+" / #"+std::to_string(windowIndex+1)+" / #"+std::to_string(issue.key+1));
					}
					if (window.payloadSource != "HitBox") {
							addIssue(
								SceneValidationSeverity::Warning,
								entity.id,
								"Attack '" + attack.name + "' Hit Window " +
									std::to_string(windowIndex + 1) +
									" uses WindowLegacy payload"
							);
							continue;
						}
						const SceneEntity* hitBox = window.hitBoxEntityId != 0
							? document.FindEntity(window.hitBoxEntityId)
							: nullptr;
						if (!hitBox && !window.hitBoxEntityName.empty()) {
							hitBox = document.FindEntityByName(window.hitBoxEntityName);
						}
						if (!hitBox) {
							addIssue(
								SceneValidationSeverity::Error,
								entity.id,
								"Attack '" + attack.name + "' Hit Window " +
									std::to_string(windowIndex + 1) +
									" has no resolvable Dedicated HitBox"
							);
							continue;
						}
						const bool hasEnabledHitBox = std::any_of(
							hitBox->components.begin(), hitBox->components.end(),
							[](const SceneComponent& candidate) {
								return candidate.enabled && candidate.type == "HitBox";
							}
						);
						const bool hasEnabledTrigger = std::any_of(
							hitBox->components.begin(), hitBox->components.end(),
							[](const SceneComponent& candidate) {
								return candidate.enabled && candidate.type == "OBBCollider" &&
									candidate.colliderIsTrigger;
							}
						);
						if (!hasEnabledHitBox || !hasEnabledTrigger) {
							addIssue(
								SceneValidationSeverity::Error,
								entity.id,
								"Attack '" + attack.name + "' Dedicated HitBox '" +
									hitBox->name +
									" requires enabled HitBox and Trigger Collider"
							);
						}
						if (hitBox->active) {
							addIssue(
								SceneValidationSeverity::Warning,
								entity.id,
								"Attack '" + attack.name + "' Dedicated HitBox '" +
									hitBox->name + "' is saved active"
							);
						}
					}
					for (size_t leftIndex = 0;
						leftIndex < attack.hitWindows.size(); ++leftIndex) {
						const SceneAttackHitWindow& left = attack.hitWindows[leftIndex];
						if (left.payloadSource != "HitBox" || left.hitBoxEntityId == 0) {
							continue;
						}
						for (size_t rightIndex = leftIndex + 1;
							rightIndex < attack.hitWindows.size(); ++rightIndex) {
							const SceneAttackHitWindow& right = attack.hitWindows[rightIndex];
							if (
								right.payloadSource == "HitBox" &&
								left.hitBoxEntityId == right.hitBoxEntityId &&
								left.startTime < right.endTime &&
								right.startTime < left.endTime
							) {
								addIssue(
									SceneValidationSeverity::Warning,
									entity.id,
									"Attack '" + attack.name + "' has overlapping Dedicated HitBox Windows " +
										std::to_string(leftIndex + 1) + " and " +
										std::to_string(rightIndex + 1)
								);
							}
						}
					}
				}
			} else if (component.type == "StateMachine") {
				std::unordered_set<std::string> stateNames;
				for (const SceneStateDefinition& state :
					component.stateMachineStates) {
					for (size_t i = 0; i < state.comboBranches.size(); ++i) {
						const auto issue = SceneComboBranches::RowIssue(document, entity, state, i);
						if (!issue.empty()) addIssue(SceneValidationSeverity::Error, entity.id,
							state.name + ".comboBranches[" + std::to_string(i) + "]: " + issue);
					}
					if (state.name.empty()) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"StateMachine contains an empty state name"
						);
					} else if (!stateNames.insert(state.name).second) {
						addIssue(
							SceneValidationSeverity::Error,
							entity.id,
							"StateMachine contains a duplicate state: " + state.name
						);
					}
					if (state.actionId.empty()) {
						addIssue(
							SceneValidationSeverity::Warning,
							entity.id,
							"State has an empty Action Id: " + state.name
						);
					}
					std::unordered_set<std::string> parameterNames;
					for (const SceneStateParameter& parameter : state.parameters) {
						if (!parameterNames.insert(parameter.name).second) {
							addIssue(
								SceneValidationSeverity::Warning,
								entity.id,
								"State contains a duplicate parameter: " +
									state.name + "." + parameter.name
							);
						}
						validateEntityReference(
							parameter.entityId,
							"State parameter"
						);
					}
				}
				if (
					component.stateMachineStates.empty() ||
					!stateNames.contains(component.stateMachineInitialState)
				) {
					addIssue(
						SceneValidationSeverity::Error,
						entity.id,
						"StateMachine initial state cannot be resolved"
					);
				}
			} else if (
				component.type == "HitBox" ||
				component.type == "HurtBox"
			) {
				const SceneComponent* collider = nullptr;
				for (const SceneComponent& candidate : entity.components) {
					if (candidate.type == "OBBCollider" && candidate.enabled) {
						collider = &candidate;
						break;
					}
				}
				if (!collider || !collider->colliderIsTrigger) {
					addIssue(
						SceneValidationSeverity::Warning,
						entity.id,
						component.type +
							" requires an enabled Trigger Collider on the same Entity"
					);
				}
				if (component.type == "HitBox") {
					if (!std::isfinite(component.hitBoxPlayerHitStunSeconds) || component.hitBoxPlayerHitStunSeconds < 0)
						addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyCharge:PlayerHitStun");
					validateEntityReference(
						component.hitBoxOwnerEntityId,
						"HitBox owner"
					);
				} else {
					validateEntityReference(
						component.hurtBoxStatsEntityId,
						"HurtBox stats owner"
					);
				}
			} else if (component.type == "BoneAttachment") {
				validateEntityReference(
					component.boneAttachmentTargetEntityId,
					"BoneAttachment target"
				);
				if (component.boneAttachmentJointName.empty()) {
					addIssue(
						SceneValidationSeverity::Warning,
						entity.id,
						"BoneAttachment jointName is empty"
					);
				}
				if (
					component.boneAttachmentAlignmentMode != "ManualOffset" &&
					component.boneAttachmentAlignmentMode != "MatchSourceBone"
				) {
					addIssue(
						SceneValidationSeverity::Warning,
						entity.id,
						"BoneAttachment alignmentMode is invalid"
					);
				} else if (
					component.boneAttachmentAlignmentMode == "MatchSourceBone" &&
					component.boneAttachmentSourceJointName.empty()
				) {
					addIssue(
						SceneValidationSeverity::Warning,
						entity.id,
						"BoneAttachment sourceJointName is empty"
					);
				}
			} else if (component.type == "EnemyBehavior") {
				if (component.enemyKillRewardMode != "MilestoneProgress" && component.enemyKillRewardMode != "GuaranteedUpgradeDrop")
					addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyCharge:KillReward");
				if (sceneRewardCheck && component.enabled && component.enemyKillRewardMode == "GuaranteedUpgradeDrop" && !pickupConfigured())
					addIssue(SceneValidationSeverity::Warning, entity.id, "FlowPreparation:AmbushReward");
				if (component.enemyMovementMode != "Legacy" && component.enemyMovementMode != "PositioningCharge")
					addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyPositioning:Mode");
				if (component.enemyMovementMode == "PositioningCharge") {
					// 未知曲線も当該敵のWarningに留める。Legacyの移動やScene全体の読込を拒否しない。
					const char* chargeIssue = ValidateEnemyChargeConfiguration(document, entity, component);
					if (*chargeIssue) addIssue(SceneValidationSeverity::Warning, entity.id, chargeIssue);
					if (!component.enemyPositioning.IsValid(component.enemyMoveSpeed) ||
						!std::isfinite(component.enemyDetectionRange) || component.enemyDetectionRange < 0.0f ||
						!std::isfinite(component.enemyLoseRange) || component.enemyLoseRange < component.enemyDetectionRange ||
						!std::isfinite(component.enemyTurnSpeed) || component.enemyTurnSpeed < 0.0f)
						addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyPositioning:Settings");
					const auto* body = SceneEntityQuery::FindEnabledComponent(entity, "PhysicsBody");
					const auto* collider = SceneEntityQuery::FindEnabledComponent(entity, "OBBCollider");
					if (!body || body->physicsBodyType != "Dynamic" || !collider || !collider->colliderActive || collider->colliderIsTrigger)
						addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyPositioning:Body");
					if (component.enemyPositioning.distance + component.enemyPositioning.tolerance +
						(component.enemyPositioning.variation ? component.enemyPositioning.distanceVariation : 0.0f) >= component.enemyLoseRange)
						addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyPositioning:Range");
				}
				if (component.enemyTargetMode == SceneEnemyTargetMode::LegacyReference || component.enemyTargetMode == SceneEnemyTargetMode::Entity)
					validateEntityReference(component.enemyTargetEntityId, "Enemy target");
				// Prefab外のPlayer不在は許容し、実Playerとの一致はRuntimeで検査する。
				const auto* explicitTarget = component.enemyTargetMode == SceneEnemyTargetMode::Name
					? document.FindEntityByName(component.enemyTargetEntityName) : document.FindEntity(component.enemyTargetEntityId);
				const auto target = ResolveEnemyTarget(document, entity, component, explicitTarget ? explicitTarget->id : 0);
				if (component.enemyTargetMode == SceneEnemyTargetMode::Unknown)
					addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyCharge:TargetMode");
				else if (target.issue == SceneEnemyTargetIssue::Ambiguous)
					addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyCharge:TargetAmbiguous");
				else if (target.issue == SceneEnemyTargetIssue::Self || target.issue == SceneEnemyTargetIssue::UnsupportedPlayer ||
					(component.enemyMovementMode == "PositioningCharge" && explicitTarget && !SceneEntityQuery::FindEnabledComponent(*explicitTarget, "PlayerBehavior")))
					addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyCharge:Target");
				if (component.enemyTargetMode == SceneEnemyTargetMode::LegacyReference && explicitTarget &&
					!component.enemyTargetEntityName.empty() && explicitTarget->name != component.enemyTargetEntityName)
					addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyCharge:LegacyTarget");
				if (!component.enemyCharge.poseEnabled && component.enemyCharge.poseEntityId && !document.FindEntity(component.enemyCharge.poseEntityId))
					addIssue(SceneValidationSeverity::Warning, entity.id, "EnemyCharge:UnusedPose");
				validateEntityReference(
					component.enemyAttackHitBoxEntityId,
					"Enemy attack HitBox"
				);
			} else if (component.type == "Projectile") {
				validateEntityReference(
					component.projectileHomingTargetEntityId,
					"Projectile homing target"
				);
			}
		}
	}
	if (activeAudioListenerCount > 1) {
		addIssue(
			SceneValidationSeverity::Error,
			firstAudioListenerEntityId,
			"Scene contains multiple active AudioListener components"
		);
	}
	if (persistentBgmPlayOnStartCount > 1) {
		addIssue(
			SceneValidationSeverity::Error,
			firstPersistentBgmEntityId,
			"Scene contains multiple Play On Start Persistent BGM AudioSources"
		);
	}

	for (size_t index = firstIssueIndex; index < issues.size(); ++index) {
		if (issues[index].severity == SceneValidationSeverity::Error) {
			return false;
		}
	}
	return true;
}

bool SceneValidator::ValidateCatalog(
	const SceneCatalog& catalog,
	std::vector<SceneValidationIssue>& issues
) {
	issues.clear();
	for (const SceneDescriptor& descriptor : catalog.GetScenes()) {
		SceneDocument document;
		if (!document.Load(descriptor.filePath)) {
			issues.push_back({
				SceneValidationSeverity::Error,
				descriptor.id,
				descriptor.filePath,
				0,
				"Scene could not be loaded: " + document.GetLastLoadError()
			});
			continue;
		}
		if (!document.GetLastLoadError().empty()) {
			issues.push_back({
				SceneValidationSeverity::Warning,
				descriptor.id,
				descriptor.filePath,
				0,
				document.GetLastLoadError()
			});
		} else if (document.IsDirty()) {
			issues.push_back({
				SceneValidationSeverity::Warning,
				descriptor.id,
				descriptor.filePath,
				0,
				"Scene JSON was migrated in memory; save it in the Editor"
			});
		}
		ValidateDocument(
			document,
			&catalog,
			descriptor.id,
			descriptor.filePath,
			issues
		);
		for (const SceneEntity& entity : document.GetEntities()) {
			for (const SceneComponent& component : entity.components) {
				if (
					component.type != "EntityReference" ||
					component.entityReferenceTarget.entityId == 0 ||
					component.entityReferenceTarget.sceneId.empty() ||
					component.entityReferenceTarget.sceneId == descriptor.id
				) {
					continue;
				}
				const SceneDescriptor* targetDescriptor = catalog.Find(
					component.entityReferenceTarget.sceneId
				);
				if (!targetDescriptor) {
					continue;
				}
				SceneDocument targetDocument;
				if (
					targetDocument.Load(targetDescriptor->filePath) &&
					!targetDocument.FindEntity(
						component.entityReferenceTarget.entityId
					)
				) {
					issues.push_back({
						SceneValidationSeverity::Error,
						descriptor.id,
						descriptor.filePath,
						entity.id,
						"EntityReference target Entity does not exist in Scene " +
							targetDescriptor->id + ": " +
							std::to_string(
								component.entityReferenceTarget.entityId
							)
					});
				}
			}
		}
	}
	return !HasErrors(issues);
}

std::string SceneValidator::FormatIssues(
	const std::vector<SceneValidationIssue>& issues,
	size_t maxIssueCount
) {
	std::ostringstream output;
	const size_t count = (std::min)(issues.size(), maxIssueCount);
	for (size_t index = 0; index < count; ++index) {
		const SceneValidationIssue& issue = issues[index];
		if (index != 0) {
			output << '\n';
		}
		output << (issue.severity == SceneValidationSeverity::Error
			? "Error"
			: "Warning");
		if (!issue.sceneId.empty()) {
			output << " [" << issue.sceneId << "]";
		}
		if (issue.entityId != 0) {
			output << " Entity " << issue.entityId;
		}
		output << ": " << issue.message;
	}
	if (issues.size() > count) {
		output << '\n' << "... and " << (issues.size() - count) << " more";
	}
	return output.str();
}
