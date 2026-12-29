// 役割: Playerの攻撃/被弾の参照解決と共通Inspectorを提供し、変更fieldを検証する。
// ボーン素材の独立した編集画面は下書きとUndoを所有し、ファイル保存はBoneClipAssetに委ねる。
#include "PlayerCombatEditor.h"
#include "../3d/ModelManager.h"
#include "../3d/Skeleton.h"
#include "../utility/EditableResourcePath.h"
#include "../utility/StringUtility.h"
#include "../scene/SceneAttackHitGeometryEvaluator.h"
#include "../scene/SceneValidator.h"
#include "../../externals/imgui/imgui.h"
#include "../../externals/ImGuizmo/ImGuizmo.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <cstring>
#include <unordered_set>
#include <utility>

namespace PlayerCombatEditor {
namespace {
bool SameBoxKeyRotation(const Quaternion& left, const Quaternion& right) {
	Quaternion a{}, b{};
	if (!SceneAttackHitGeometryEvaluator::TryNormalizeRotation(left, a) ||
		!SceneAttackHitGeometryEvaluator::TryNormalizeRotation(right, b)) return false;
	// qと−qの違いだけでDirtyやUndoを生成しない。小さな実回転は編集対象に含める。
	return (a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w) ||
		(a.x == -b.x && a.y == -b.y && a.z == -b.z && a.w == -b.w);
}

const SceneComponent* Component(const SceneEntity* entity, const std::string& type) {
	if (!entity) return nullptr;
	const SceneComponent* result = nullptr;
	for (const auto& c : entity->components) if (c.type == type) {
		if (result) return nullptr;
		result = &c;
	}
	return result;
}
const SceneEntity* ResolveEntity(const SceneDocument& doc, uint64_t id, const std::string& name, bool& ambiguous) {
	if (const auto* entity = doc.FindEntity(id)) return entity;
	const SceneEntity* result = nullptr;
	if (!name.empty()) for (const auto& entity : doc.GetEntities()) if (entity.name == name) {
		if (result) { ambiguous = true; return nullptr; }
		result = &entity;
	}
	return result;
}
const SceneStateParameter* Parameter(const SceneStateDefinition& state, const char* name) {
	for (const auto& p : state.parameters) if (p.name == name) return &p;
	return nullptr;
}
AttackValues Values(const SceneAttackDefinition& a) {
	return { a.windup, a.activeTime, a.recovery, a.forwardDistance, a.sideDistance,
		a.facingRotateAngle, a.motionEasing, a.facingMode, a.facingTargetEntityName, a.facingTargetEntityId, a.bodyAnimation,
		a.softLockEnabled, a.softLockDistance, a.softLockMaxAngleDegrees, a.sphereAxisScale,
		a.swingAudioClipPath, a.swingAudioTime, a.hitAudioClipPath, a.cameraShake, a.weaponBreakMode, a.weaponBreakTime };
}
SpinMovementModel ResolveSpinMovement(const SceneDocument& doc, uint64_t actorId, const std::string& stateName) {
	SpinMovementModel model;
	model.values.stateName = stateName;
	model.subject = {actorId, actorId, 0, "StateMachine", {}};
	auto reject = [&](IssueCode code) { model.issue = {code, stateName}; return model; };
	const auto* actor = doc.FindEntity(actorId);
	const auto* player = Component(actor, "PlayerBehavior");
	const auto* machine = Component(actor, "StateMachine");
	if (!actor || !player || !machine) return reject(IssueCode::Ambiguous);
	model.subject.componentId = machine->localId;
	if (actor->locked || actor->folder) return reject(IssueCode::Locked);
	if (!player->enabled || !machine->enabled) return reject(IssueCode::Disabled);
	const SceneStateDefinition* state = nullptr;
	for (const auto& candidate : machine->stateMachineStates) if (candidate.name == stateName) {
		if (state) return reject(IssueCode::Ambiguous);
		state = &candidate;
	}
	if (!state || stateName.empty() || state->actionId != "Builtin.SpinLoopAttack") return reject(IssueCode::InvalidState);
	const SceneStateParameter* parameter = nullptr;
	for (const auto& p : state->parameters) if (p.name == "MoveSpeedMultiplier") {
		if (parameter) return reject(IssueCode::Ambiguous);
		parameter = &p;
	}
	if (parameter && parameter->type != "Float") return reject(IssueCode::InvalidSpinMovement);
	model.values.multiplier = parameter ? parameter->floatValue : 0;
	// 型/一意性が正しければ、不正な数値も専用欄から修正可能にする。
	model.editable = true;
	if (!std::isfinite(model.values.multiplier) || model.values.multiplier < 0 || model.values.multiplier > 1)
		model.issue = {IssueCode::InvalidSpinMovement, stateName};
	return model;
}
bool Contains(const char* const* values, size_t count, const std::string& value) {
	for (size_t i = 0; i < count; ++i) if (value == values[i]) return true;
	return false;
}
constexpr const char* easingNames[] = { "Linear", "EaseIn", "EaseOut", "EaseInOut", "SmoothStep" };
constexpr const char* facingNames[] = { "FixedAtStart", "InputDirection", "TargetDirection", "RotateByAngle", "InputDirectionAtStart" };
constexpr float degreesPerRadian = 57.29577951308232f;
const char* Text(EditorLanguage l, const char* ja, const char* en) { return SelectEditorText(l, ja, en); }
void Heading(const char* label) {
	ImGui::Spacing();
	const auto position = ImGui::GetCursorScreenPos();
	const float width = (std::max)(1.0f, ImGui::GetContentRegionAvail().x);
	const float height = ImGui::CalcTextSize(label, nullptr, false, width).y;
	ImGui::GetWindowDrawList()->AddRectFilled(position, ImVec2(position.x + width, position.y + height),
		ImGui::GetColorU32(ImVec4(0.25f, 0.43f, 0.53f, 0.3f)));
	// 通常itemで領域を確保し、狭幅でも見出しが折り返すようにする。
	ImGui::TextWrapped("%s", label);
	ImGui::Separator();
}
void Notice(const Issue& issue, EditorLanguage l) {
	if (issue.code == IssueCode::None) return;
	ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.76f, 0.38f, 1.0f));
	ImGui::TextWrapped("%s", DescribeIssue(issue, l).c_str());
	ImGui::PopStyleColor();
}
bool Number(const char* label, const char* id, float& value, float speed = 0.01f) {
	ImGui::TextWrapped("%s", label);
	ImGui::SetNextItemWidth(-1);
	return ImGui::DragFloat(id, &value, speed, 0, 0, "%.3f");
}
bool StringField(const char* label, const char* id, std::string& value) {
	ImGui::TextWrapped("%s", label);
	std::vector<char> buffer((std::max)(value.size() + 256, size_t(256)), 0);
	std::memcpy(buffer.data(), value.data(), value.size());
	ImGui::SetNextItemWidth(-1);
	if (!ImGui::InputText(id, buffer.data(), buffer.size())) return false;
	value = buffer.data(); return true;
}
bool Choice(const char* label, const char* id, std::string& value,
	const char* const* keys, const char* const* labels, size_t count) {
	ImGui::TextWrapped("%s", label);
	const char* preview = value.c_str();
	for (size_t i = 0; i < count; ++i) if (value == keys[i]) preview = labels[i];
	ImGui::SetNextItemWidth(-1);
	bool changed = false;
	if (ImGui::BeginCombo(id, preview)) {
		for (size_t i = 0; i < count; ++i) {
			ImGui::PushID(keys[i]);
			if (ImGui::Selectable(labels[i], value == keys[i])) { value = keys[i]; changed = true; }
			ImGui::PopID();
		}
		ImGui::EndCombo();
	}
	return changed;
}
void Link(std::vector<Request>& requests, const char* label, uint64_t actor, uint64_t entity,
	const char* type, Operation operation = Operation::Inspect) {
	if (ImGui::Button(label, ImVec2(-1, 0))) {
		Request r; r.operation = operation; r.subject = { actor, entity, 0, type, {} };
		requests.push_back(std::move(r));
	}
}
bool Descendant(const SceneDocument& doc, const SceneEntity& entity, uint64_t root) {
	const SceneEntity* current = &entity;
	std::unordered_set<uint64_t> seen;
	while (current && seen.insert(current->id).second) {
		if (current->id == root) return true;
		current = doc.FindEntity(current->parentId);
	}
	return false;
}
}

namespace {
const char* ComboProblem(EditorLanguage l, const std::string& code);
}

std::string DescribeIssue(const Issue& issue, EditorLanguage l) {
	const char* message = "";
	switch (issue.code) {
	case IssueCode::InvalidSpinMovement: message = Text(l,
		"回転中の移動設定が不正です。移動速度を0〜100％にし、StateMachineのMoveSpeedMultiplierを重複のないFloatにしてください。",
		"Invalid spin movement. Use 0 to 100 percent and one Float MoveSpeedMultiplier parameter in the StateMachine."); break;
	case IssueCode::None: break;
	case IssueCode::Stale: message = Text(l, "設定先が変更されたため適用できません。現在の対象を確認してもう一度操作してください。", "The source changed. Check the current target and retry the operation."); break;
	case IssueCode::Locked: message = Text(l, "対象がロック中、またはFolderです。設定先のロックを解除し、Entityを選んでください。", "The target is locked or a folder. Unlock the source and select an entity."); break;
	case IssueCode::Playing: message = Text(l, "Play中は制作設定の確認のみです。編集するにはPlayを停止してください。", "Authoring settings are read-only during Play. Stop Play to edit."); break;
	case IssueCode::Missing: message = Text(l, "設定先が見つかりません。参照元のEntity・Component・攻撃名を確認してください。", "Source not found. Check the entity, component and attack name in the referring state."); break;
	case IssueCode::Ambiguous: message = Text(l, "同じ名前または型が複数あり編集先を特定できません。元のInspectorで重複を解消してください。", "Duplicate names or components make the source ambiguous. Resolve duplicates in the original Inspector."); break;
	case IssueCode::Competing: message = Text(l, "同じ画面更新中に別の変更があり、この操作は適用していません。もう一度操作してください。", "Another edit was requested in this frame. This operation was not applied; retry it."); break;
	case IssueCode::Legacy: message = Text(l, "AttackSetを使用できないため旧設定の経路です。発動・コンボからStateの設定を開いて確認してください。", "The AttackSet is unavailable; this uses the legacy path. Open the state under Activation / Combo."); break;
	case IssueCode::UnknownAction: message = Text(l, "このActionの攻撃元はここでは解決できません。発動・コンボからStateを確認してください。", "This action's attack source cannot be resolved here. Inspect its state under Activation / Combo."); break;
	case IssueCode::Disabled: message = Text(l, "参照元または設定のComponentが無効です。元のInspectorで有効状態を確認してください。", "The source or settings component is disabled. Check its enabled state in the original Inspector."); break;
	case IssueCode::ReceiverElsewhere: message = Text(l, "被弾の受け手が別Entityです。HurtBoxと受け手を確認し、そのHitReactionを編集してください。", "Hits resolve to another entity. Inspect the HurtBox and edit the receiver's HitReaction."); break;
	case IssueCode::ReceiverMissing: message = Text(l, "被弾の受け手が未接続です。吹き飛び設定は先に追加できますが、接触にはHurtBoxのStatSet参照も必要です。", "The hit receiver is not connected. You may add knockback first, then connect the HurtBox to its StatSet."); break;
	case IssueCode::BodyMissing: message = Text(l, "有効なDynamic PhysicsBodyが必要です。PhysicsBodyの種類と有効状態を確認してください。", "An enabled Dynamic PhysicsBody is required. Check its type and enabled state."); break;
	case IssueCode::FrozenAxes: message = Text(l, "位置が固定された軸は吹き飛びません。PhysicsBodyの軸固定を確認してください。", "Frozen position axes cannot move. Check the PhysicsBody axis locks."); break;
	case IssueCode::HealthMissing: message = Text(l, "有効なHealthがありません。共通の無敵時間を使う場合はHealthの設定を確認してください。", "No enabled Health component. Check Health settings to use shared invulnerability."); break;
	case IssueCode::InvalidTime: message = Text(l, "時間を適用できません。構え・動作・後隙は0以上の有限値にし、合計も有限になるようにしてください。", "Timing was not applied. Windup, action and recovery must be finite, nonnegative, with a finite total."); break;
	case IssueCode::AttackWindowOutOfRange: message = Text(l,
		"攻撃時間を短縮できません。新しい終端を超える命中区間または判定キーを先に調整してください。",
		"Cannot shorten the attack. First adjust the hit windows or geometry keys beyond the new end."); break;
	case IssueCode::InvalidPoseValue: message = Text(l, "武器姿勢を適用できません。各軸を有限値にし、移動先を攻撃とクリップの範囲内で同じ行の他のキーから0.005秒より離してください。",
		"Cannot apply the weapon pose. Use finite axis values and a time within both the attack and the clip, more than 0.005 seconds from other keys in this row."); break;
	case IssueCode::InvalidCombo: return ComboProblem(l, issue.detail);
	case IssueCode::InvalidDistance: message = Text(l, "移動を適用できません。距離と回転角度には有限の数値を指定してください。", "Motion was not applied. Enter finite distances and rotation angles."); break;
	case IssueCode::InvalidSwingAudioTime: message = Text(l,
		"振り音の時刻を0秒から攻撃終了までの範囲に設定するか、振り音の割当を解除してください。",
		"Set the swing sound time between 0 and the attack end, or clear the sound assignment."); break;
	case IssueCode::InvalidCameraShake: message = Text(l,
		"画面揺れの時刻は0秒から攻撃終了まで、強さと長さは0より大きい有限値にしてください。",
		"Set the shake time between 0 and the attack end, with finite positive strength and duration."); break;
	case IssueCode::InvalidWeaponBreakTime: message = Text(l,
		"武器の破壊時刻は、タイムラインで0秒から攻撃終了までの有限値に設定してください。",
		"Set the weapon break time to a finite value between 0 and the end of the attack in the timeline."); break;
	case IssueCode::InvalidReaction: message = Text(l, "被弾設定を適用できません。倍率・時間・怯み値は0以上の有限値にし、耐性の識別名を確認してください。", "Reaction was not applied. Multiplier, times and poise damage must be finite and nonnegative; check the poise identifier."); break;
	case IssueCode::InvalidState: message = Text(l, "その状態は存在しないか名前が重複しています。既存の一意なState、または「切り替えない」を選んでください。", "The state is missing or duplicated. Select a unique existing state or No state change."); break;
	case IssueCode::InvalidTarget: message = Text(l, "向く対象が見つかりません。同じDocumentのEntityを選び直してください。", "Facing target not found. Select an entity in the same document."); break;
	case IssueCode::InvalidSoftLockRange: message = Text(l,
		"ソフトロックを適用できません。対象距離は0以上の有限値、片側最大補正角度は0〜180度で指定してください。",
		"Soft lock was not applied. Enter a finite target distance of at least zero and a maximum angle per side from 0 to 180 degrees."); break;
	case IssueCode::InvalidSpearSphereAxis:
		return issue.detail == "AttackSet:SpearComboAxisTarget"
			? Text(l, "軸比率を適用できません。有効な槍コンボの2段目・3段目に球形ダメージ判定を設定してください。",
				"Axis scale was not applied. Use a sphere damage window on stage 2 or 3 of an enabled Spear Combo.")
			: Text(l, "軸比率を適用できません。正の有限値を指定し、半径との積が全軸で0.001以上になるよう調整してください。",
				"Axis scale was not applied. Enter finite positive values with every scaled radius at least 0.001.");
	case IssueCode::InvalidChoice: message = Text(l, "選択値を適用できません。現在のプルダウンから選び直してください。", "The selected option cannot be applied. Choose an option from the dropdown."); break;
	case IssueCode::AddFailed: message = Text(l, "吹き飛び設定を追加できません。対象のComponent構成を確認して再操作してください。", "Knockback could not be added. Check the target's components and retry."); break;
	}
	if (issue.hitWindowNumber) {
		std::string target = issue.detail + Text(l, " / 判定区間 #", " / Hit window #") + std::to_string(issue.hitWindowNumber);
		if (issue.hitKeyNumber) target += Text(l, " / 判定キー #", " / Hit key #") + std::to_string(issue.hitKeyNumber);
		return target + "\n" + Text(l, "判定を移動できません。区間とキーが0秒から攻撃終了までに収まり、順序を保てるよう、構えの変更量または対象の時刻を調整してください。",
			"Cannot shift hit times. Adjust the windup change or the indicated times to keep them ordered and within the attack.");
	}
	return issue.detail.empty() ? message : std::string(message) + "\n" + issue.detail;
}

AttackModel ResolveAttack(const SceneDocument& doc, uint64_t id, const std::string& name) {
	AttackModel m; m.subject = { 0, id, 0, "AttackSet", name };
	const auto* entity = doc.FindEntity(id);
	const auto* set = Component(entity, "AttackSet");
	if (!entity || !set) { m.issue = { IssueCode::Missing, name }; return m; }
	m.ownerName = entity->name; m.sourcePrefab = entity->prefabSourcePath;
	m.subject.componentId = set->localId;
	const SceneAttackDefinition* found = nullptr;
	for (const auto& a : set->attackDefinitions) if (a.name == name) {
		if (found) { m.issue = { IssueCode::Ambiguous, name }; return m; }
		found = &a;
	}
	if (!found) { m.issue = { IssueCode::Missing, name }; return m; }
	m.values = Values(*found); m.animation = found->animation;
	m.editable = !entity->locked && !entity->folder;
	if (!set->enabled) m.issue = { IssueCode::Disabled, entity->name };
	if (!m.editable) m.issue = { IssueCode::Locked, entity->name };
	for (const auto& candidate : doc.GetEntities()) if (!candidate.folder)
		m.targets.push_back({ candidate.id, candidate.name });
	return m;
}

ReactionModel ResolveReaction(const SceneDocument& doc, uint64_t id) {
	ReactionModel m; m.subject = { 0, id, 0, "HitReaction", {} };
	const auto* entity = doc.FindEntity(id);
	if (!entity) { m.issues.push_back({ IssueCode::Missing, {} }); return m; }
	const auto* c = Component(entity, "HitReaction");
	m.editable = !entity->locked && !entity->folder;
	m.canAdd = m.editable && std::none_of(entity->components.begin(), entity->components.end(),
		[](const auto& value) { return value.type == "HitReaction"; });
	m.exists = c != nullptr;
	if (!m.editable) m.issues.push_back({ IssueCode::Locked, entity->name });
	if (!c && !m.canAdd && m.editable) m.issues.push_back({ IssueCode::Ambiguous, "HitReaction" });
	if (c) {
		m.subject.componentId = c->localId;
		m.values = { c->enabled, c->hitReactionKnockbackMultiplier, c->hitReactionStateDuration,
			c->hitReactionMinimumPoiseDamage, c->hitReactionPoiseRecoveryDelay,
			c->hitReactionTriggerMode, c->hitReactionPoiseStatId, c->hitReactionStateName };
	}
	if (const auto* states = Component(entity, "StateMachine")) {
		for (const auto& state : states->stateMachineStates) m.states.push_back(state.name);
		if (!states->enabled) m.issues.push_back({ IssueCode::Disabled, "StateMachine" });
	}
	const auto* body = Component(entity, "PhysicsBody");
	if (!body || !body->enabled || body->physicsBodyType != "Dynamic") m.issues.push_back({ IssueCode::BodyMissing, {} });
	else if (body->physicsFreezePositionX || body->physicsFreezePositionY || body->physicsFreezePositionZ)
		m.issues.push_back({ IssueCode::FrozenAxes, std::string(body->physicsFreezePositionX ? "X " : "") +
			(body->physicsFreezePositionY ? "Y " : "") + (body->physicsFreezePositionZ ? "Z" : "") });
	const auto* health = Component(entity, "Health");
	if (!health || !health->enabled) m.issues.push_back({ IssueCode::HealthMissing, {} });
	return m;
}

ActorModel ResolveActor(const SceneDocument& doc, uint64_t id) {
	ActorModel m; m.id = id;
	const auto* actor = doc.FindEntity(id);
	if (!actor || !Component(actor, "PlayerBehavior")) return m;
	m.name = actor->name; m.reaction = ResolveReaction(doc, id); m.reaction.subject.actorId = id;
	if (!Component(actor, "PlayerBehavior")->enabled) m.issues.push_back({ IssueCode::Disabled, "PlayerBehavior" });
	const auto* machine = Component(actor, "StateMachine");
	if (machine) {
		for (const auto& state : machine->stateMachineStates) if (state.actionId == "Builtin.SpinLoopAttack")
			m.spinMovements.push_back(ResolveSpinMovement(doc, id, state.name));
		if (!machine->enabled) m.issues.push_back({ IssueCode::Disabled, "StateMachine" });
		for (const auto& state : machine->stateMachineStates) {
			const bool melee = state.actionId == "Builtin.MeleeComboAttack";
			const bool spinStart = state.actionId == "Builtin.SpinStartAttack";
			const bool spinLoop = state.actionId == "Builtin.SpinLoopAttack";
			if (!melee && !spinStart && !spinLoop) {
				if (state.actionId != "Builtin.Idle" && state.actionId != "Builtin.Move")
					m.issues.push_back({ IssueCode::UnknownAction, state.name + " / " + state.actionId });
				continue;
			}
			const auto* target = Parameter(state, "AnimationTarget");
			bool ambiguous = false;
			const auto* owner = target ? ResolveEntity(doc, target->entityId, target->entityName, ambiguous) : nullptr;
			// RuntimeのGetStringParameterと同じく、空文字と未登録を区別する。
			const auto* attackParameter = Parameter(state, "AttackName");
			const auto* animation = Parameter(state, "Animation");
			const std::string name = attackParameter ? attackParameter->stringValue :
				melee ? (animation ? animation->stringValue : "") : spinStart ? "SpinStart" : "SpinLoop";
			if (ambiguous) { m.issues.push_back({ IssueCode::Ambiguous, state.name }); continue; }
			const auto* set = Component(owner, "AttackSet");
			if (!owner || !set || !set->enabled) {
				m.issues.push_back({ melee ? IssueCode::Legacy : IssueCode::Missing, state.name + " / " + name }); continue;
			}
			auto found = std::find_if(m.attacks.begin(), m.attacks.end(), [&](const auto& a) {
				return a.subject.entityId == owner->id && a.subject.attackName == name;
			});
			if (found != m.attacks.end()) { found->sourceStates.push_back(state.name); continue; }
			auto a = ResolveAttack(doc, owner->id, name); a.subject.actorId = id; a.sourceStates.push_back(state.name);
			if (melee && a.issue.code == IssueCode::Missing) a.issue.code = IssueCode::Legacy;
			m.attacks.push_back(std::move(a));
		}
	} else m.issues.push_back({ IssueCode::Missing, "StateMachine" });
	bool unresolved = false;
	for (const auto& entity : doc.GetEntities()) {
		const auto* hurt = Component(&entity, "HurtBox");
		if (!hurt || !Descendant(doc, entity, id)) continue;
		m.hurtBoxes.push_back({ entity.id, entity.name });
		bool ambiguous = false;
		const SceneEntity* receiver = ResolveEntity(doc, hurt->hurtBoxStatsEntityId, hurt->hurtBoxStatsEntityName, ambiguous);
		if (ambiguous) { unresolved = true; m.reaction.issues.push_back({ IssueCode::Ambiguous, entity.name }); continue; }
		if (!receiver) {
			receiver = &entity;
			std::unordered_set<uint64_t> seen;
			while (receiver && seen.insert(receiver->id).second) {
				const auto* stats = Component(receiver, "StatSet");
				if (stats && stats->enabled) break;
				receiver = doc.FindEntity(receiver->parentId);
			}
			const auto* stats = Component(receiver, "StatSet");
			if (!stats || !stats->enabled) receiver = nullptr;
		}
		if (!receiver) { unresolved = true; continue; }
		if (std::none_of(m.receivers.begin(), m.receivers.end(), [&](const auto& r) { return r.id == receiver->id; }))
			m.receivers.push_back({ receiver->id, receiver->name });
		if (!hurt->enabled) m.reaction.issues.push_back({ IssueCode::Disabled, entity.name + " / HurtBox" });
	}
	const bool elsewhere = std::any_of(m.receivers.begin(), m.receivers.end(), [id](const auto& r) { return r.id != id; });
	if (elsewhere) {
		m.reaction.canAdd = false; m.reaction.editable = false;
		m.reaction.issues.push_back({ IssueCode::ReceiverElsewhere, {} });
	} else if (unresolved || m.receivers.empty()) m.reaction.issues.push_back({ IssueCode::ReceiverMissing, {} });
	return m;
}

Request DrawAttackFields(const AttackModel& m, EditorLanguage l, bool editable, bool* shiftHitTimes) {
	Request r; r.operation = Operation::EditAttack; r.subject = m.subject; r.attack = m.values;
	ImGui::PushID(m.subject.attackName.c_str());
	Notice(m.issue, l);
	ImGui::BeginDisabled(!editable || !m.editable);
	Heading(Text(l, "時間", "Timing"));
	if (Number(Text(l, "構え（秒）", "Windup (s)"), "##windup", r.attack.windup)) r.fields |= Windup;
	if (shiftHitTimes) ImGui::Checkbox(Text(l, "判定も一緒にずらす", "Shift hit times with windup"), shiftHitTimes);
	if (Number(Text(l, "動作（秒）", "Action (s)"), "##active", r.attack.activeTime)) r.fields |= ActiveTime;
	if (Number(Text(l, "後隙（秒）", "Recovery (s)"), "##recovery", r.attack.recovery)) r.fields |= Recovery;
	ImGui::TextWrapped(Text(l, "合計 %.3f 秒", "Total %.3f s"), m.values.windup + m.values.activeTime + m.values.recovery);
	Heading(Text(l, "攻撃中の移動", "Attack movement"));
	if (Number(Text(l, "前後距離（＋前／－後ろ）", "Forward distance (+ forward / - backward)"), "##forward", r.attack.forward)) r.fields |= Forward;
	if (Number(Text(l, "左右距離（＋右／－左）", "Side distance (+ right / - left)"), "##side", r.attack.side)) r.fields |= Side;
	const char* easingLabels[] = { Text(l,"一定","Linear"), Text(l,"加速","Ease in"), Text(l,"減速","Ease out"),
		Text(l,"加速して減速","Ease in / out"), Text(l,"なめらかに加減速","Smooth step") };
	if (Choice(Text(l,"加減速","Easing"),"##easing",r.attack.easing,easingNames,easingLabels,5)) r.fields |= Easing;
	const char* facingLabels[] = { Text(l,"開始時の向き","Start facing"), Text(l,"移動入力の向き","Movement input"),
		Text(l,"指定対象の向き","Face target"), Text(l,"指定角度だけ回転","Rotate by angle"),
		Text(l,"攻撃開始時の移動入力方向","Movement input at attack start") };
	if (Choice(Text(l,"向き","Facing"),"##facing",r.attack.facing,facingNames,facingLabels,IM_ARRAYSIZE(facingNames))) r.fields |= Facing;
	if (r.attack.facing == "TargetDirection") {
		ImGui::TextWrapped("%s", Text(l,"向く対象","Facing target"));
		std::string label = Text(l,"なし（開始時の向き）","None (start facing)");
		bool found = false;
		for (const auto& e : m.targets) if (e.id == r.attack.targetId) { label = e.name; found = true; break; }
		if (!found && (r.attack.targetId || !r.attack.targetName.empty())) label = r.attack.targetName + " (#" + std::to_string(r.attack.targetId) + ")";
		ImGui::SetNextItemWidth(-1);
		if (ImGui::BeginCombo("##target", label.c_str())) {
			if (ImGui::Selectable(Text(l,"なし（開始時の向き）","None (start facing)"), !r.attack.targetId && r.attack.targetName.empty())) {
				r.attack.targetId = 0; r.attack.targetName.clear(); r.fields |= FacingTarget;
			}
			for (const auto& e : m.targets) {
				const std::string option = e.name + " (#" + std::to_string(e.id) + ")";
				if (ImGui::Selectable(option.c_str(), e.id == r.attack.targetId)) {
					r.attack.targetId = e.id; r.attack.targetName = e.name; r.fields |= FacingTarget;
				}
			}
			ImGui::EndCombo();
		}
	} else if (r.attack.facing == "RotateByAngle") {
		float degrees = m.values.angle * degreesPerRadian;
		if (Number(Text(l,"回転角度（度）","Rotation (degrees)"),"##angle",degrees,0.1f)) {
			r.attack.angle = degrees / degreesPerRadian; r.fields |= Angle;
		}
	}
	ImGui::TextWrapped(Text(l,"移動区間 %.3f → %.3f 秒（構え終了から動作終了）","Movement %.3f → %.3f s (end of windup to end of action)"),
		m.values.windup, m.values.windup + m.values.activeTime);
	if (m.values.activeTime == 0 && (m.values.forward != 0 || m.values.side != 0))
		ImGui::TextWrapped("%s",Text(l,"動作時間が0なので、移動が急激になる場合があります。","Zero action time can produce abrupt movement."));
	Heading(Text(l, "ソフトロック", "Soft Lock"));
	if (ImGui::Checkbox(Text(l, "ソフトロックを有効にする###SoftLockEnabled", "Enable Soft Lock###SoftLockEnabled"), &r.attack.softLockEnabled))
		r.fields |= SoftLockEnabled;
	if (Number(Text(l, "対象距離（ワールド単位）", "Target distance (world units)"), "##softLockDistance", r.attack.softLockDistance, 0.1f))
		r.fields |= SoftLockDistance;
	if (Number(Text(l, "片側最大補正角度（度）", "Maximum correction angle per side (degrees)"), "##softLockAngle", r.attack.softLockMaxAngleDegrees, 0.1f))
		r.fields |= SoftLockMaxAngle;
	Heading(Text(l, "画面揺れ", "Screen Shake"));
	const float attackDuration = r.attack.windup + r.attack.activeTime + r.attack.recovery;
	if (r.attack.cameraShake) {
		const auto& shake = *r.attack.cameraShake;
		ImGui::TextWrapped(Text(l, "%.3f 戦闘秒 / 短辺の %.3g%% / %.3f 実秒", "%.3f combat s / %.3g%% of the shorter side / %.3f real s"),
			shake.time, static_cast<double>(shake.strength) * 100.0, shake.duration);
		if (!shake.IsValid(attackDuration)) Notice({IssueCode::InvalidCameraShake, m.subject.attackName}, l);
	}
	const char* shakePopup = Text(l, "画面揺れの編集###CameraShakeEdit", "Edit Screen Shake###CameraShakeEdit");
	static SceneAttackCameraShakeSettings shakeDraft;
	if (ImGui::Button(r.attack.cameraShake ? Text(l, "変更###ChangeCameraShake", "Edit###ChangeCameraShake")
		: Text(l, "追加###ChangeCameraShake", "Add###ChangeCameraShake"))) {
		shakeDraft = r.attack.cameraShake.value_or(SceneAttackCameraShakeSettings{0.0f, 0.006f, 0.14f});
		ImGui::OpenPopup(shakePopup);
	}
	if (r.attack.cameraShake) {
		ImGui::SameLine();
		if (ImGui::Button(Text(l, "削除###RemoveCameraShake", "Remove###RemoveCameraShake"))) {
			r.attack.cameraShake.reset();
			r.fields |= CameraShake;
		}
	}
	if (ImGui::BeginPopupModal(shakePopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::InputFloat(Text(l, "発生時刻（戦闘秒）", "Trigger Time (combat s)"), &shakeDraft.time, 0.0f, 0.0f, "%.3f");
		double percent = static_cast<double>(shakeDraft.strength) * 100.0;
		if (ImGui::InputDouble(Text(l, "最大変位（画面短辺の%）", "Maximum Offset (% of Shorter Side)"), &percent, 0.0, 0.0, "%.6g")) {
			const double ratio = percent / 100.0;
			shakeDraft.strength = ratio > 0.0 && ratio <= (std::numeric_limits<float>::max)() ? static_cast<float>(ratio) : 0.0f;
		}
		ImGui::InputFloat(Text(l, "長さ（実秒）", "Duration (real s)"), &shakeDraft.duration, 0.0f, 0.0f, "%.3f");
		const char* rejected = Text(l, "画面揺れを適用できません###CameraShakeRejected", "Cannot Apply Screen Shake###CameraShakeRejected");
		if (ImGui::Button(Text(l, "確定", "Confirm"))) {
			if (shakeDraft.IsValid(attackDuration)) {
				if (!r.attack.cameraShake || *r.attack.cameraShake != shakeDraft) {
					r.attack.cameraShake = shakeDraft;
					r.fields |= CameraShake;
				}
				ImGui::CloseCurrentPopup();
			} else ImGui::OpenPopup(rejected);
		}
		ImGui::SameLine();
		if (ImGui::Button(Text(l, "キャンセル", "Cancel"))) ImGui::CloseCurrentPopup();
		if (ImGui::BeginPopupModal(rejected, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
			ImGui::TextWrapped("%s", DescribeIssue({IssueCode::InvalidCameraShake, m.subject.attackName}, l).c_str());
			if (ImGui::Button(Text(l, "閉じる", "Close"))) ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
		ImGui::EndPopup();
	}
	ImGui::EndDisabled(); ImGui::PopID();
	if (!r.fields) r.operation = Operation::None;
	return r;
}

Request DrawPreviewAction(const AttackModel& m, EditorLanguage l, bool editable) {
	Request r; r.subject = m.subject;
	ImGui::PushID(m.subject.attackName.c_str());
	ImGui::BeginDisabled(!editable || !m.editable || m.issue.code != IssueCode::None);
	if (ImGui::Button(Text(l,"攻撃をプレビュー###previewAttack","Preview attack###previewAttack"),ImVec2(-1,0))) r.operation = Operation::PreviewAttack;
	ImGui::EndDisabled();
	ImGui::PopID();
	return r;
}

Request DrawReactionFields(const ReactionModel& m, EditorLanguage l, bool editable, bool showEnabled) {
	Request r; r.subject = m.subject; r.reaction = m.values; r.operation = Operation::EditReaction;
	for (const auto& issue : m.issues) Notice(issue,l);
	ImGui::BeginDisabled(!editable || !m.editable);
	if (!m.exists) {
		ImGui::TextWrapped("%s",Text(l,"吹き飛びの設定：未追加","Knockback: not configured"));
		ImGui::BeginDisabled(!m.canAdd);
		if (ImGui::Button(Text(l,"吹き飛びを追加###addReaction","Add knockback###addReaction"),ImVec2(-1,0))) r.operation = Operation::AddReaction;
		ImGui::EndDisabled();
		ImGui::TextWrapped("%s",Text(l,"追加内容：倍率1 / 継続0.2秒 / 状態切替なし","Adds: multiplier 1 / duration 0.2 s / no state change"));
	} else {
		if (showEnabled && ImGui::Checkbox(Text(l,"有効###reactionEnabled","Enabled###reactionEnabled"), &r.reaction.enabled)) r.fields |= Enabled;
		if (Number(Text(l,"受ける吹き飛ばし倍率","Received knockback multiplier"),"##multiplier",r.reaction.multiplier)) r.fields |= Multiplier;
		if (Number(Text(l,"水平の吹き飛び時間（秒）","Horizontal knockback duration (s)"),"##duration",r.reaction.duration)) r.fields |= Duration;
		ImGui::TextWrapped(Text(l,"状態切替：%s","State change: %s"),m.values.state.empty() ? Text(l,"なし","None") : m.values.state.c_str());
		const auto stateCount = std::count(m.states.begin(),m.states.end(),m.values.state);
		if (!m.values.state.empty() && stateCount != 1) Notice({IssueCode::InvalidState,m.values.state},l);
		if (ImGui::TreeNode(Text(l,"状態切替の詳細###reactionDetails","State change details###reactionDetails"))) {
			std::string stateLabel = r.reaction.state.empty() ? Text(l,"切り替えない","No state change") : r.reaction.state;
			ImGui::TextWrapped("%s",Text(l,"被弾時の状態","State on hit")); ImGui::SetNextItemWidth(-1);
			if (ImGui::BeginCombo("##state",stateLabel.c_str())) {
				if (ImGui::Selectable(Text(l,"切り替えない","No state change"),r.reaction.state.empty())) { r.reaction.state.clear(); r.fields |= State; }
				std::unordered_set<std::string> shown;
				for (const auto& name : m.states) if (!name.empty() && shown.insert(name).second) {
					if (ImGui::Selectable(name.c_str(), name == r.reaction.state)) { r.reaction.state = name; r.fields |= State; }
				}
				ImGui::EndCombo();
			}
			const char* keys[] = {"MinimumDamage","PoiseBreak"};
			const char* labels[] = {Text(l,"怯み値の閾値","Poise damage threshold"),Text(l,"耐性を使い切る","Poise break")};
			if (Choice(Text(l,"状態切替条件","State change condition"),"##trigger",r.reaction.trigger,keys,labels,2)) r.fields |= Trigger;
			if (r.reaction.trigger == "PoiseBreak") {
				if (StringField(Text(l,"耐性の識別名","Poise stat identifier"),"##poiseStat",r.reaction.poiseStat)) r.fields |= PoiseStat;
				if (Number(Text(l,"耐性の回復待機（秒）","Poise recovery delay (s)"),"##poiseDelay",r.reaction.poiseDelay)) r.fields |= PoiseDelay;
			} else if (r.reaction.trigger == "MinimumDamage") {
				if (Number(Text(l,"必要な怯み値（HPダメージとは別）","Required poise damage (separate from HP)"),"##minPoise",r.reaction.minimumPoise)) r.fields |= MinimumPoise;
			}
			ImGui::TreePop();
		}
	}
	ImGui::EndDisabled();
	if (!r.fields && r.operation != Operation::AddReaction) r.operation = Operation::None;
	return r;
}

namespace {
template<class Machine>
auto* FindComboSource(Machine& machine, const std::string& name) {
	decltype(&machine.stateMachineStates.front()) found = nullptr;
	if (name.empty()) return found;
	for (auto& state : machine.stateMachineStates) if (state.name == name) {
		if (found) return static_cast<decltype(found)>(nullptr);
		found = &state;
	}
	return found && found->actionId == "Builtin.MeleeComboAttack" ? found : nullptr;
}

const char* ComboProblem(EditorLanguage l, const std::string& code) {
	if (code == "DuplicateCondition") return Text(l, "同じ入力・押し方・方向の派生があります。片方の条件を変更または削除してください。",
		"This input, trigger, and direction already have a branch. Change or remove one condition.");
	if (code == "InvalidInput") return Text(l, "有効な攻撃入力を一覧から選んでください。", "Choose a valid attack input from the list.");
	if (code == "InvalidTriggerMode") return Text(l, "押し方を押下または長押しから選んでください。", "Choose Press or Hold as the trigger.");
	if (code == "InvalidHoldSeconds") return Text(l, "長押しの保持時間には0より大きい有限の秒数を入力してください。",
		"Enter a finite hold time greater than zero.");
	if (code == "InvalidDirection") return Text(l, "移動方向を一覧から選び直してください。", "Select a movement direction from the list.");
	if (code == "InvalidTarget") return Text(l, "同じPlayerの有効な攻撃Stateを選び直してください。", "Choose a valid attack state on this Player.");
	return Text(l, "発動元Stateと既存パラメーターを確認し、選び直してください。", "Check the source state and its parameters, then select it again.");
}

const char* ComboInputLabel(EditorLanguage l, const std::string& value, bool guardEnabled) {
	if (guardEnabled && value == "Mouse Right")
		return Text(l, "マウス右（ガード専用）", "Mouse Right (reserved for guard)");
	if (value == "Mouse Left") return Text(l, "マウス左", "Mouse Left");
	if (value == "Mouse Right") return Text(l, "マウス右", "Mouse Right");
	if (value == "Mouse Middle") return Text(l, "マウス中央", "Mouse Middle");
	if (value.empty()) return Text(l, "入力を選択", "Select input");
	return value.c_str();
}

const char* ComboTriggerLabel(EditorLanguage l, const std::string& triggerMode) {
	if (triggerMode == "Press") return Text(l, "押下", "Press");
	if (triggerMode == "Hold") return Text(l, "長押し", "Hold");
	return Text(l, "無効な押し方", "Invalid trigger");
}

const char* ComboDirectionLabel(EditorLanguage l, const std::string& direction) {
	if (direction == "Any") return Text(l, "方向指定なし", "Any direction");
	if (direction == "Forward") return Text(l, "前", "Forward");
	if (direction == "Back") return Text(l, "後ろ", "Back");
	if (direction == "Left") return Text(l, "左", "Left");
	if (direction == "Right") return Text(l, "右", "Right");
	return direction.c_str();
}

bool DrawComboInput(EditorLanguage l, const char* label, std::string& value, bool guardEnabled) {
	const auto canonical = SceneComboBranches::CanonicalInput(value);
	const auto& shown = canonical.empty() ? value : canonical;
	bool changed = false;
	if (!ImGui::BeginCombo(label, ComboInputLabel(l, shown, guardEnabled))) return false;
	const auto show = [&](const std::string& choice) {
		if (!SceneComboBranches::CanonicalInput(choice).empty() &&
			ImGui::Selectable(ComboInputLabel(l, choice, guardEnabled), canonical == choice)) {
			value = choice;
			changed = true;
		}
	};
	for (const char* input : {"Mouse Left","Mouse Right","Mouse Middle","Enter","Space","Escape","Tab"}) show(input);
	for (char key = 'A'; key <= 'Z'; ++key) show(std::string(1, key));
	ImGui::EndCombo();
	return changed;
}
}

Request DrawComboFields(const SceneDocument& document, const DocumentToken& token, uint64_t actorId,
	const AttackModel* attack, const std::string* fixedState, ComboEditorSelection& selection, EditorLanguage l, bool editable) {
	const auto* player = document.FindEntity(actorId);
	const auto* machine = Component(player, "StateMachine");
	const auto* behavior = Component(player, "PlayerBehavior");
	if (!machine || !behavior) {
		ImGui::TextWrapped("%s", Text(l, "コンボはPlayerがいるSceneまたはPrefabのStateMachineで編集します。",
			"Edit combos on the Player's StateMachine in its scene or prefab."));
		return {};
	}
	std::vector<const SceneStateDefinition*> sources;
	for (const auto& state : machine->stateMachineStates) {
		if (FindComboSource(*machine, state.name) != &state || (fixedState && state.name != *fixedState)) continue;
		if (attack && std::find(attack->sourceStates.begin(), attack->sourceStates.end(), state.name) == attack->sourceStates.end()) continue;
		sources.push_back(&state);
	}
	if (sources.empty()) {
		ImGui::TextWrapped("%s", Text(l, "編集できる近接コンボの発動元Stateがありません。攻撃の発動元を確認してください。",
			"No melee combo source state is available. Check the state that activates this attack."));
		return {};
	}
	const SceneStateDefinition* source = sources.size() == 1 ? sources.front() : nullptr;
	if (sources.size() > 1) {
		for (const auto* entry : sources) if (entry->name == selection.sourceState) source = entry;
		if (ImGui::BeginCombo(Text(l,"発動元State###ComboSource","Source state###ComboSource"),
			source ? source->name.c_str() : Text(l,"発動元を選択","Select source state"))) {
			for (const auto* entry : sources) if (ImGui::Selectable(entry->name.c_str(), entry == source)) {
				selection.sourceState = entry->name;
				source = entry;
			}
			ImGui::EndCombo();
		}
	}
	if (!source) return {};
	ImGui::TextWrapped(Text(l, "発動元State  %s", "Source state  %s"), source->name.c_str());
	if (selection.editingRow && (selection.draftState != source->name || !Matches(selection.draftToken, token) ||
		selection.row > source->comboBranches.size()))
		selection.editingRow = false;

	std::vector<std::pair<std::string, std::string>> targets;
	for (const auto& state : machine->stateMachineStates) {
		const auto attackName = SceneComboBranches::ResolveAttackName(document, *player, *source, state.name);
		if (attackName.empty()) continue;
		const std::string label = attackName == state.name ? state.name : state.name +
			Text(l, "（攻撃: ", " (attack: ") + attackName + Text(l,"）",")");
		targets.emplace_back(state.name, label);
	}
	const auto targetLabel = [&](const std::string& name) -> std::string {
		if (name.empty()) return Text(l, "指定なし", "None");
		for (const auto& [key,label] : targets) if (key == name) return label;
		return name + Text(l, "（既存値・候補外）", " (existing, unavailable)");
	};
	const auto drawTarget = [&](const char* label, std::string& value, bool allowNone) {
		const auto shown = targetLabel(value);
		if (!ImGui::BeginCombo(label, shown.c_str())) return false;
		bool changed = allowNone && ImGui::Selectable(Text(l, "指定なし", "None"), value.empty());
		if (changed) value.clear();
		for (const auto& [key,choice] : targets) if (ImGui::Selectable((choice + "###" + key).c_str(), value == key)) {
			value = key;
			changed = true;
		}
		ImGui::EndCombo();
		return changed;
	};
	Request request;
	const auto edit = [&](ComboChange change, size_t row, SceneComboBranch values = {}) {
		request.operation = Operation::EditCombo;
		request.token = token;
		request.subject = {actorId, actorId, machine->localId, "StateMachine", {}};
		request.combo = {change, source->name, row, std::move(values)};
	};
	const bool guardEnabled = behavior->enabled && behavior->playerGuard.enabled;
	ImGui::BeginDisabled(!editable || !machine->enabled || !behavior->enabled || player->locked || player->folder);
	const auto* normalInput = Parameter(*source, "AttackInput");
	const auto* legacyInput = Parameter(*source, "AttackKey");
	const auto* next = Parameter(*source, "NextState");
	SceneComboBranch values;
	values.input = normalInput && !normalInput->stringValue.empty() ? normalInput->stringValue :
		legacyInput ? legacyInput->stringValue : "J";
	values.nextState = next ? next->stringValue : "";
	if (DrawComboInput(l, Text(l, "通常入力###ComboInput", "Normal input###ComboInput"), values.input, guardEnabled))
		edit(ComboChange::NormalInput, 0, values);
	if (drawTarget(Text(l,"通常派生###ComboNext","Normal follow-up###ComboNext"), values.nextState, true))
		edit(ComboChange::NormalTarget, 0, values);

	ImGui::SeparatorText(Text(l, "条件付き派生", "Conditional follow-ups"));
	const auto beginRow = [&](size_t index, SceneComboBranch row) {
		selection.editingRow = true;
		selection.row = index;
		selection.draftState = source->name;
		selection.draftToken = token;
		selection.draft = std::move(row);
	};
	for (size_t index = 0; index < source->comboBranches.size(); ++index) {
		const auto& row = source->comboBranches[index];
		ImGui::PushID(static_cast<int>(index));
		const auto canonical = SceneComboBranches::CanonicalInput(row.input);
		ImGui::TextWrapped("#%zu  %s / %s / %s / %s", index + 1, ComboInputLabel(l, canonical.empty() ? row.input : canonical, guardEnabled),
			ComboTriggerLabel(l, row.triggerMode), ComboDirectionLabel(l, row.direction), targetLabel(row.nextState).c_str());
		if (row.triggerMode == "Hold")
			ImGui::TextWrapped(Text(l, "保持 %.3f 秒", "Hold %.3f s"), row.holdSeconds);
		const auto issue = SceneComboBranches::RowIssue(document,*player,*source,index);
		if (!issue.empty()) ImGui::TextWrapped("%s", ComboProblem(l,issue));
		if (ImGui::Button(Text(l,"変更","Edit"))) beginRow(index,row);
		ImGui::SameLine();
		if (ImGui::Button(Text(l,"削除","Remove"))) edit(ComboChange::Remove,index);
		ImGui::PopID();
	}
	if (ImGui::Button(Text(l,"条件行を追加","Add conditional follow-up"))) beginRow(source->comboBranches.size(), {});
	if (selection.editingRow) {
		ImGui::PushID("ComboRowDraft");
		auto& draft = selection.draft;
		DrawComboInput(l,Text(l,"攻撃入力###RowInput","Attack input###RowInput"), draft.input, guardEnabled);
		if (ImGui::BeginCombo(Text(l, "押し方###RowTrigger", "Trigger###RowTrigger"), ComboTriggerLabel(l, draft.triggerMode))) {
			for (const char* mode : {"Press", "Hold"})
				if (ImGui::Selectable(ComboTriggerLabel(l, mode), draft.triggerMode == mode)) draft.triggerMode = mode;
			ImGui::EndCombo();
		}
		if (draft.triggerMode == "Hold")
			Number(Text(l, "保持時間（秒）", "Hold time (s)"), "##rowHoldSeconds", draft.holdSeconds);
		if (ImGui::BeginCombo(Text(l,"移動方向###RowDirection","Movement direction###RowDirection"), ComboDirectionLabel(l,draft.direction))) {
			for (const char* direction : {"Any","Forward","Back","Left","Right"})
				if (ImGui::Selectable(ComboDirectionLabel(l,direction),draft.direction == direction)) draft.direction = direction;
			ImGui::EndCombo();
		}
		drawTarget(Text(l,"派生先State###RowTarget","Target state###RowTarget"),draft.nextState,false);
		if (ImGui::Button(Text(l,"条件行を適用","Apply row"))) {
			const bool append = selection.row == source->comboBranches.size();
			edit(append ? ComboChange::Append : ComboChange::Replace, selection.row, draft);
		}
		ImGui::SameLine();
		if (ImGui::Button(Text(l,"取消","Cancel"))) selection.editingRow = false;
		ImGui::PopID();
	}
	ImGui::EndDisabled();
	return request;
}

std::vector<Request> DrawActor(const ActorModel& m, Selection& selected, EditorLanguage l, bool editable,
	const std::function<void(const AttackModel*)>& drawCombo) {
	std::vector<Request> requests;
	ImGui::TextWrapped(Text(l,"対象：%s","Actor: %s"),m.name.c_str());
	if (!editable) Notice({IssueCode::Playing,{}},l);
	if (!ImGui::BeginTabBar("PlayerCombatTabs")) return requests;
	if (ImGui::BeginTabItem(Text(l,"攻撃###attackTab","Attack###attackTab"))) {
		if (!selected.initialized) {
			selected.initialized = true;
			if (m.attacks.size() == 1) { selected.attackOwner = m.attacks.front().subject.entityId; selected.attackName = m.attacks.front().subject.attackName; }
		}
		const AttackModel* attack = nullptr;
		for (const auto& a : m.attacks) if (a.subject.entityId == selected.attackOwner && a.subject.attackName == selected.attackName) attack = &a;
		if (!attack) { selected.attackOwner = 0; selected.attackName.clear(); }
		ImGui::TextWrapped("%s",Text(l,"攻撃","Attack")); ImGui::SetNextItemWidth(-1);
		const std::string preview = attack ? attack->subject.attackName + " / " + attack->ownerName : Text(l,"選択してください","Select an attack");
		if (ImGui::BeginCombo("##attackChoice",preview.c_str())) {
			for (const auto& a : m.attacks) {
				const std::string key = a.subject.attackName + " / " + a.ownerName + "##" + std::to_string(a.subject.entityId);
				if (ImGui::Selectable(key.c_str(), &a == attack)) { selected.attackOwner = a.subject.entityId; selected.attackName = a.subject.attackName; }
			}
			ImGui::EndCombo();
		}
		if (attack) {
			auto previewRequest = DrawPreviewAction(*attack,l,editable);
			if (previewRequest.operation != Operation::None) requests.push_back(std::move(previewRequest));
			ImGui::TextWrapped(Text(l,"設定元：%s","Source: %s"),attack->ownerName.c_str());
			for (const auto& name : attack->sourceStates) ImGui::TextWrapped(Text(l,"発動元：%s","Activated by: %s"),name.c_str());
			Link(requests,Text(l,"設定元へ###inspectSource","Inspect source###inspectSource"),m.id,attack->subject.entityId,"AttackSet");
			{
				ImGui::BeginDisabled(!editable);
				if (ImGui::Button(Text(l,"元Prefabを開く（武器を編集）###openSourcePrefab","Edit source weapon Prefab###openSourcePrefab"))) {
					Request r; r.operation=Operation::EditWeaponPrefab; r.subject=attack->subject; r.subject.actorId=m.id;
					requests.push_back(std::move(r));
				}
				if (ImGui::Button(Text(l,"開いている武器の反映先にする###bindWeaponPrefab","Use as target for the open weapon###bindWeaponPrefab"))) {
					Request r; r.operation=Operation::BindWeaponPrefab; r.subject=attack->subject; r.subject.actorId=m.id;
					requests.push_back(std::move(r));
				}
				ImGui::EndDisabled();
			}
			ImGui::PushID(std::to_string(attack->subject.entityId).c_str());
			ImGui::PushID(std::to_string(attack->subject.componentId).c_str());
			auto r = DrawAttackFields(*attack,l,editable); if (r.operation != Operation::None) requests.push_back(std::move(r));
			ImGui::PopID(); ImGui::PopID();
			if (ImGui::TreeNode(Text(l,"姿勢・当たり判定###pose","Pose / hit windows###pose"))) {
				ImGui::TextWrapped(Text(l,"姿勢のClip：%s","Pose clip: %s"),attack->animation.c_str());
				Link(requests,Text(l,"攻撃の詳細を開く###windows","Inspect attack details###windows"),m.id,attack->subject.entityId,"AttackSet");
				Link(requests,Text(l,"姿勢の設定を開く###animator","Inspect pose settings###animator"),m.id,attack->subject.entityId,"PrefabAnimator");
				ImGui::TreePop();
			}
		}
		Heading(Text(l,"回転中の移動","Movement during spin"));
		ImGui::TextWrapped("%s",Text(l,"0〜100％。0％・未設定は入力移動なし。回転継続中だけに適用します。",
			"0 to 100 percent. Zero or missing means no input movement. Applies during the spin loop only."));
		if (m.spinMovements.empty()) ImGui::TextWrapped("%s",Text(l,
			"SpinLoopAttackのStateがありません。既存のStateMachine設定を確認してください。",
			"No SpinLoopAttack state. Check the existing StateMachine configuration."));
		for (size_t i = 0; i < m.spinMovements.size(); ++i) {
			const auto& spin = m.spinMovements[i];
			ImGui::PushID(spin.values.stateName.c_str()); ImGui::PushID(static_cast<int>(i));
			ImGui::TextWrapped(Text(l,"状態：%s","State: %s"),spin.values.stateName.c_str());
			Notice(spin.issue,l);
			float percent = spin.values.multiplier * 100.0f;
			ImGui::BeginDisabled(!editable || !spin.editable);
			if (Number(Text(l,"移動速度（通常歩行比％）","Move speed (% of walk speed)"),"##spinMoveSpeed",percent,1.0f)) {
				Request r; r.operation = Operation::EditSpinMovement; r.subject = spin.subject;
				r.fields = SpinMoveSpeed; r.spinMovement = {spin.values.stateName,percent/100.0f};
				requests.push_back(std::move(r));
			}
			ImGui::EndDisabled(); ImGui::PopID(); ImGui::PopID();
		}
		for (const auto& issue : m.issues) Notice(issue,l);
		if (ImGui::TreeNode(Text(l,"発動・コンボ / 詳細・旧設定###states","Activation / Combo / Legacy###states"))) {
			drawCombo(attack);
			Link(requests,Text(l,"StateMachineを開く###stateMachine","Inspect StateMachine###stateMachine"),m.id,m.id,"StateMachine");
			ImGui::TreePop();
		}
		ImGui::EndTabItem();
	}
	if (ImGui::BeginTabItem(Text(l,"被弾###hitTab","On hit###hitTab"))) {
		for (const auto& receiver : m.receivers) {
			ImGui::PushID(std::to_string(receiver.id).c_str());
			ImGui::TextWrapped(Text(l,"受け手：%s","Receiver: %s"),receiver.name.c_str());
			if (receiver.id != m.id) Link(requests,Text(l,"受け手を開く###receiver","Inspect receiver###receiver"),m.id,receiver.id,"HitReaction");
			ImGui::PopID();
		}
		ImGui::PushID("ReactionProxy");
		ImGui::PushID(std::to_string(m.reaction.subject.componentId).c_str());
		auto r = DrawReactionFields(m.reaction,l,editable); if (r.operation != Operation::None) requests.push_back(std::move(r));
		ImGui::PopID(); ImGui::PopID();
		if (ImGui::TreeNode(Text(l,"受け手の接続を確認###receiverSetup","Receiver connections###receiverSetup"))) {
			for (const auto& hurt : m.hurtBoxes) {
				ImGui::PushID(std::to_string(hurt.id).c_str());
				Link(requests,hurt.name.c_str(),m.id,hurt.id,"HurtBox"); ImGui::PopID();
			}
			Link(requests,Text(l,"PhysicsBodyを開く###body","Inspect PhysicsBody###body"),m.id,m.id,"PhysicsBody");
			Link(requests,Text(l,"Healthを開く###health","Inspect Health###health"),m.id,m.id,"Health");
			ImGui::TreePop();
		}
		ImGui::EndTabItem();
	}
	ImGui::EndTabBar();
	return requests;
}

void DrawReference(EditorLanguage l) {
	ImGui::TextWrapped("%s", Text(l, "統合表示の「体」でボーンと曲線を選び、攻撃の時刻に合わせて姿勢を入力し「現在時刻にキーを登録・更新」を押します。体の行のキーを横にドラッグして時刻を変更できます。素材は体の欄の「保存」で保存します。新しい素材をゲームで使うにはPlayerのAnimatorに登録し、攻撃の「体・武器クリップの設定」で割り当ててください。",
		"In the overview choose Body, select a bone and channel, pose it at the attack playhead, then record the key. Drag keys in the Body row to retime them. Save the clip in Body. To use a new clip in game, register it on the player's Animator and assign it under Body and weapon clips."));
	ImGui::TextWrapped("%s", Text(l, "統合表示の「移動」で「判定も一緒にずらす」をオンにすると、構えの増減分だけ、その攻撃の全判定区間と判定キーが移動します。タイムラインで確認し、「適用」でまとめて反映します。武器姿勢・体・粒子の時刻は個別に編集します。",
		"In the overview, enable Shift hit times with windup under Movement to shift every hit window and hit key in this attack by the windup change. Check the timeline and apply them together. Weapon poses, body animation and particle timing are edited separately."));
	Heading(Text(l, "プレイヤーの攻撃編集", "Player attack authoring"));
	ImGui::TextWrapped("%s", Text(l,
		"攻撃の「画面揺れ」は技ごとに追加できます。発生時刻は攻撃開始からの戦闘秒、最大変位は画面短辺の割合、長さは実秒です。命中した数にかかわらず実行につき一度、主ゲーム画面のワールド表示だけが揺れます。解除は「削除」です。",
		"Add Screen Shake per attack. Trigger time uses combat seconds from attack start, maximum offset is a percentage of the shorter screen side, and duration uses real seconds. The main game world view shakes once per execution regardless of hits. Use Remove to clear it."));
	ImGui::TextWrapped("%s", Text(l,
		"PlayerBehaviorの「体の向き」でカメラ方向か移動入力方向を選びます。移動入力方向を選ぶと、無入力時は最後の姿勢を保ちます。移動のカメラ基準は別設定です。「移動」で攻撃開始時の移動入力方向を選ぶと、攻撃開始時に方向を一度だけ決めます。プレビューは入力なしの開始姿勢で踏み込みを表示します。",
		"Under PlayerBehavior, choose Camera direction or Movement input for Body facing. Movement input keeps the last facing when input stops. Camera-relative movement is a separate setting. Under Movement, Movement input at attack start resolves the attack direction once. Preview shows the lunge using the starting pose without gameplay input."));
	ImGui::TextWrapped("%s", Text(l,
		"長押し条件は、指定時間に達すると同じボタンの通常派生より優先します。受付済みの押し直しが攻撃終了時に未確定なら、その押下の残り保持時間だけ待ちます。先に離すと通常派生し、保持を満たすと長押し派生します。終了後に押した入力は受け付けず、ヒットストップ中は残り時間が進みません。",
		"A Hold branch takes priority over the normal follow-up on the same button once its hold time is met. If a repeat press accepted in the input window is undecided when the attack ends, only the remaining hold time carries over. Release first for the normal follow-up, or hold to the threshold for the Hold branch. New presses after attack end are outside the window, and hit stop pauses the timer."));
	ImGui::TextWrapped("%s", Text(l,
		"「移動」のソフトロックは攻撃ごとに設定します。対象距離はワールド単位、最大補正角度は移動入力の向き（入力がないときは開始時の正面）から片側何度までを対象にするかです。攻撃開始時に選んだ向きで踏み込み、コンボの方向判定は補正前の正面を使います。敵を選ぶ動作はPlayで確認してください。",
		"Configure Soft Lock per attack under Movement. The target distance uses world units. The maximum correction angle is measured on either side of movement input, or the starting facing direction when there is no input. The lunge uses the direction chosen at attack start. Combo directions use the facing before correction. Use Play to verify target selection."));
	ImGui::TextWrapped("%s", Text(l,
		"「発動・コンボ」で発動元Stateを選び、通常入力と通常派生先を設定します。条件行は攻撃入力・本体基準の移動方向・派生先Stateを選んで適用します。同じ入力・押し方・方向は重複できません。方向指定なしは移動入力を問いません。条件のない既存設定は従来どおりです。",
		"Under Activation / Combo, choose the source state and set the normal input and follow-up. To apply a conditional row, choose the attack input, movement direction relative to the Player, and the target state. Each input, trigger, and direction combination must be unique. Any direction does not require movement input. Existing settings without conditional rows work as before."));
	ImGui::TextWrapped("%s", Text(l,
		"「全体」では骨・武器・判定をクリックして詳細を選べます。体・武器・判定に切り替えると、その対象に3D操作が絞られます。重なった奥の対象は下の行から選びます。キーをクリックして選択、横ドラッグで時刻移動、空白ドラッグは時刻表示のみです。狭い画面でも詳細を開閉しながら時間軸を使えます。",
		"In All, click bones, the weapon or hit boxes to choose their details. Body, Weapon and Hit boxes scope the 3D controls to that target. Use timeline rows to select occluded targets. Click a key to select it, drag it sideways to retime it, or drag empty space to scrub. In narrow layouts, toggle details while keeping the timeline available."));
	ImGui::TextWrapped("%s", Text(l,
		"「エディター → プレイヤー」は広い編集画面で開きます。HierarchyやProjectを使うときは「通常ドックへ」を選びます。統合表示では3D上の命中Boxをクリックして行と詳細を選びます。奥のBoxは判定行から選べます。キー間では「現在時刻にキー追加」で調整を始めます。武器は位置・回転キーを、プレイヤーの移動は「移動」を選びます。武器または判定の「詳しく編集」を開くと、その分野のキーだけを操作できます。位置・時刻の下書きは同じ編集元に保持され、「対象のみ」はプレビューの表示だけを切り替えます。「統合に戻る」で編集を続けてください。狭い画面は下段の時間／詳細を切り替えます。",
		"Editors > Player opens the expanded workspace. Use Show normal docks to access Hierarchy or Project. In the overview, click a hit box to select its row and details. Use the timeline to select an overlapping box behind it. Between keys, add a key at the playhead to edit there. Select a weapon position or rotation key, or choose Movement for player motion. Choose Weapon or Hit boxes and enter Focused editing to work with its keys. Both views share the draft. Selected only filters the preview. Use Back to overview to continue, or switch between timeline and details below in a narrow window."));
	ImGui::TextWrapped("%s", Text(l,
		"タイムラインの「武器の位置」「武器の回転」のひし形を選ぶと、その秒で停止します。プレビューの矢印で位置、リングで向きを調整できます。ひし形の横ドラッグは選んだキーの時刻だけを変更します。Escでドラッグ開始時に戻し、「適用」で同じキーの姿勢と時刻をまとめて確定します。",
		"Select a diamond on Weapon position or Weapon rotation to pause at that key. Drag the arrows to move the weapon or the rings to rotate it. Drag the diamond horizontally to retime just that key. Escape restores the start of the drag. Apply commits the pose and time together."));
	ImGui::TextWrapped("%s", Text(l,
		"「エディター → プレイヤー」で対象を選ぶと、中央に対象名付きの「プレイヤーエディター」が開きます。タブ内で「武器」を選んでから、その武器の「攻撃」を選びます。未適用の候補がある場合は右の編集欄で適用または取消してください。中央の攻撃ビューを秒で動かし、右の「移動と時間」「武器姿勢」「命中判定」で編集します。武器姿勢では現在のClipの既存位置・回転キーを選ぶと、その秒へ移動します。回転の単位はradです。Clipの尺は攻撃時間に合わせて伸縮しません。",
		"Editors > Player opens the Player Editor tab for the chosen Player. Choose a weapon in the tab, then choose one of its attacks. Apply or cancel any draft in the attack Inspector before switching. Scrub the center view in seconds and edit Movement & Timing, Weapon Pose or Hit Volumes on the right. Select an existing position or rotation key in the current clip to jump to that second. Rotation is in radians. The clip is sampled without stretching it to the attack duration."));
	ImGui::TextWrapped("%s", Text(l,
		"「適用」で編集元のUndoに一件追加し、「取消」で候補を破棄します。区間や判定キーがはみ出す時間短縮は、先にその区間・キーを調整してください。編集元の保存は別操作です。「元の武器Prefabを開く」で原本を確認でき、元Playerへ戻ると攻撃を再解決して往復前の秒を表示します。",
		"Apply adds one edit to the source's Undo history. Cancel discards the draft. Before shortening an attack, adjust any hit windows or geometry keys beyond the new end. Save the source separately. Edit Source Weapon Prefab opens the source asset; returning to the Player resolves the attack again and restores the previous attack time."));
	ImGui::TextWrapped("%s", Text(l,
		"Sceneの統合画面では「原本と同種の全個体を保存」で武器Prefabと表示されたSceneを保存します。変更した攻撃の値だけが、同じPrefabから配置した武器すべてに反映されます。「編集元を保存」で選んだ配置個体を先に保存しても、原本と全個体への反映に使う差分は保持されます。同じ項目が保存先で変わった場合は、開始時・最新・今回の値を確認して選択してください。地上武器はプレビューだけで装備されます。槍コンボでは投擲と吸引も調整できます。",
		"In the Scene workspace, Save prefab and all matching instances saves the weapon asset and the displayed Scene. Only the edited attack values are reflected to weapons placed from that prefab. Save source writes the selected scene instance first and keeps your edits available for reflection. If the same item changed at its destination, review the starting, latest, and edited values and choose which to keep. Ground weapons are mounted for preview. Spear Combo also lets you edit throw and suction settings."));
	Heading(Text(l,"武器Prefabの保存と反映","Save and reflect a weapon Prefab"));
	ImGui::TextWrapped("%s",Text(l,
		"Playerの攻撃から『元Prefabを開く（武器を編集）』を押すと、元のPlayerと武器を反映先として保持します。Projectから直接開いた場合は、SceneのPlayerの攻撃行で『開いている武器の反映先にする』を押してください。『保存して元の武器へ反映』の確認画面では、今回の変更と競合を確認します。競合は配置先維持かPrefabを必ず選択してください。配置先独自の差分は折りたたみ内にあり、初期は維持です。変更なしは件数のみ表示します。反映件数は設定項目数で、Clip・キー数ではありません。配列は全体が対象です。全文・Clip名・IDは各項目の詳細、完全Pathは保存先・反映先の詳細で確認できます。『保存して確定』で実行します。",
		"Open the source weapon from a Player attack to retain the original Player and weapon. For a weapon opened directly from Project, assign its target from the Scene Player attack row. Save and reflect shows Prefab changes and conflicts. Every conflict requires Keep target or Use Prefab. Instance differences are collapsed and default to Keep. Unchanged values are counted only. Reflection counts settings, not clips or keys; arrays are replaced in full. Expand individual details for full values, clip names and IDs, or destination details for full paths. Use Save and confirm to proceed."));
	ImGui::TextWrapped("%s",Text(l,
		"成功後も武器画面に残ります。『元のPlayerへ戻る』は別操作で、戻るだけでは反映しません。武器Prefabだけがファイル保存され、元のScene/Player Prefabは未保存になります。戻って保存してください。元PlayerがPrefabでも未保存値とUndoを保持し、元側のUndoは戻ってから行います。通常のSaveは武器Prefabだけを保存します。",
		"After success the weapon view stays open. Return to Player is separate and does not apply changes by itself. Only the weapon file is saved; save the original Scene or Player Prefab after returning. An original Player Prefab keeps its unsaved values and Undo history. Use its Undo after returning. Ordinary Save saves only the weapon."));
	ImGui::TextWrapped("%s",Text(l,
		"初版は既存の姿勢・攻撃・見た目・当たり判定の値が対象です。Rootの取り付け位置、BoneAttachment、外部参照や対象外項目は維持します。今回編集しても配置先へ反映しない値は『反映されない編集』に理由付きで表示し、その他の保護項目は理由別の件数で確認できます。保護は解除できません。反映0項目なら元の武器は変更せず、未保存の武器Prefabがあれば保存します。Entity/Componentの追加削除・親変更、Variant、武器内部のNestedは連動反映できません。保存だけ成功した場合は『保存済み・未反映』と表示します。",
		"This version reflects values on existing poses, attacks, meshes and colliders. Root placement, BoneAttachment, external references and unsupported fields are preserved. Protected edits that will not reach the target remain visible with their reasons; other protected values are counted by reason. Protection cannot be disabled. With zero reflected items the target stays unchanged, while unsaved weapon edits are saved. Structural changes, Variants and nested weapon assets are unsupported. Save-only partial success is reported explicitly."));
	Heading(Text(l,"回転中の低速移動","Slow movement during spin"));
	ImGui::TextWrapped("%s",Text(l,
		"Playerの動作→攻撃→回転中の移動で、SpinLoopAttackのStateごとに通常歩行比0〜100％を設定します。保存先はそのScene/PrefabのStateMachine内のFloatパラメータMoveSpeedMultiplierです。0％または未設定なら従来どおり入力移動なし、正の値ならSpinLoop中だけ操作できます。開始・締めや敵には適用せず、体の向きは保持します。Shiftで加速せず、入力移動は攻撃の前後/左右移動へ加算されます。変更は通常のUndoと編集元の保存で管理します。型や重複が不正ならStateMachine Inspectorで直してください。Previewは入力移動を再現しないためPlayで確認してください。",
		"Under Player actions > Attack > Movement during spin, set 0 to 100 percent of walk speed per SpinLoopAttack state. This edits the Float MoveSpeedMultiplier parameter in that Scene/Prefab's StateMachine. Zero or missing preserves no input movement; positive values allow movement during SpinLoop only. Start, finish and enemies are unaffected; body facing stays locked. Shift does not boost this speed. Input movement is added to authored attack motion. Use normal Undo and save the source. Repair duplicate or incorrectly typed parameters in the StateMachine Inspector. Preview does not simulate input movement; verify in Play."));
	Heading(Text(l,"攻撃中の体の向き","Body facing during attacks"));
	ImGui::TextWrapped("%s",Text(l,
		"生存Playerの攻撃中は、構えから後隙まで本体の向きを保持します。連続コンボ・Loop・HitStopでも保持し、終了・中断後はその向きから通常のカメラ追従へ戻ります。カメラ操作と移動入力は継続できます。InputDirection・TargetDirection・RotateByAngleは移動方向の計算に使いますが、固定中のPlayer本体は回しません。子の武器・HitBoxは固定されたrootの向きを継承するため、実際の命中範囲はPlayで確認してください。武器自身のPoseや判定キーは別に評価されます。死亡・再配置・Scene切替では固定状態を破棄します。親自体の回転や別Mesh・骨の回転を逆補正する機能はありません。Previewの移動再現は従来どおり親なしPlayerのFixedAtStartに限定します。",
		"Living Players keep their body facing from windup through recovery, including continuous combos, loops and hit stop. After completion or interruption, normal camera-facing interpolation resumes from that pose. Camera controls and movement input remain available. InputDirection, TargetDirection and RotateByAngle still calculate movement direction, but do not rotate a locked Player body. Child weapons and HitBoxes inherit the fixed root facing; verify actual hit coverage in Play. Weapon poses and hit geometry keys are evaluated separately. Death, repositioning and scene changes discard the lock. Parent rotation and separate mesh or bone rotation are not counteracted. Preview movement remains limited to unparented Players using FixedAtStart."));
	ImGui::TextWrapped("%s",Text(l,"新規の判定区間には開始キーが付きます。既存区間では「開始キーを追加」で開始時の形を記録します。「開始キーを選択」でその時刻に移動できます。ほかの時刻ではWindowを選び、時刻を合わせて「現在時刻にキー追加」を押します。キーは攻撃開始からの秒（0〜攻撃総時間）で、このWindowだけの位置・半サイズ/半径を保存します。Inspectorの数値と画像のハンドルは同じ未適用候補です。Linearは直線補間、Holdは次キーまで値を保持します。区間外キーも編集できますが命中は有効時間内だけです。キーなしは共有Colliderの固定値（箱の全幅は半サイズの2倍）です。前/次キー、秒送り、時刻ルーラーで確認し、適用後に編集元を保存してください。取消は候補全体を破棄します。攻撃ビューでUndo/Redoすると原本の値を同じ秒で評価し直します。カメラは右ドラッグ回転、中ドラッグまたはShift+右ドラッグでパン、ホイールでズーム。選択へ注目/全体表示/視点リセットも使えます。実命中・骨追従・開始blendはPlayで確認してください。","New hit windows include a start key. For an existing window, Add start key captures its shape at the window start. Select start key jumps there. For other times, select a window and time, then Add key at current time. Keys use seconds from attack start (0 to total duration) and store local geometry for this window only. Inspector fields and image handles edit the same unapplied draft. Linear blends; Hold keeps the preceding value until the next key. Keys outside the active interval are editable; hits remain limited to the interval. Without keys, geometry is the shared Collider base (box full size is twice its half extents). Use previous/next key, time stepping and the ruler, Apply, then save the source. Cancel discards the whole draft. Undo/Redo in the attack view resamples the source at the current time. Camera: right drag orbits, middle drag or Shift+right drag pans, wheel zooms. Frame selected/all and Reset view are available. Verify actual hits, attachments and initial blend in Play."));
	ImGui::TextWrapped("%s", Text(l,
		"命中判定のBoxは、キーを選んだ時刻で停止して回転を調整できます。Inspectorはローカル角度（度）、プレビューのリングは箱の中心を軸に使います。「回転をリセット」で選択キーを元の軸に戻せます。直線補間では次の向きまで短い側を回り、Holdは次のキーまで向きを保ちます。",
		"For a hit box, select a geometry key and pause at its time to edit rotation. Enter local angles in degrees in the Inspector or use the rings around the box center. Reset Rotation restores this key's original axes. Linear follows the shortest path to the next orientation; Hold keeps the current orientation until the next key."));
	Heading(Text(l,"攻撃プレビュー","Attack preview"));
	ImGui::TextWrapped("%s", Text(l,
		"「当たり判定の表示」の「現在有効」は、再生位置で命中に使う枠を表示します。「この攻撃のすべて」では区間外の枠や、この攻撃で後から有効になる刀身の枠も薄く表示します。どちらでもタイムラインから全区間を選べます。Attack1の攻撃範囲は専用の命中区間で調整します。",
		"Under Hit box display, Currently active shows volumes used at the playhead. All for this attack also shows faint outlines for inactive windows and blade hit boxes the clip activates at other times. Both modes keep every window selectable in the timeline. Adjust Attack1's reach in its dedicated hit window."));
	ImGui::TextWrapped("%s",Text(l,
		"Hit WindowのHitBoxを、選択Clipのキー付きActiveトラックでも操作する構成はプレビューできません。開始・更新を止め、警告にClip・HitBox・Track・Hit Windowを表示します。元InspectorでそのHitBoxの有効区間をHit Windowへまとめ、競合するActiveトラックを外して再開始してください。原本は自動修正しません。別EntityのActiveトラックや、キーのないActiveトラックはこの競合には該当しません。",
		"Preview is unavailable when a keyed Active track in the selected Clip also controls a Hit Window's HitBox. Start/update stops with a warning identifying the Clip, HitBox, Track and Hit Window. In the source Inspector, use Hit Windows for that HitBox's active intervals, remove the conflicting Active track, then restart. The source is not changed automatically. Active tracks targeting other entities or containing no keys do not cause this conflict."));
	ImGui::TextWrapped("%s",Text(l,"攻撃を選び「攻撃をプレビュー」を押します。表示元は現在のSceneまたは未保存変更を含むPrefabです。Prefab画面で再生・一時停止・先頭・時刻操作を使い、姿勢と命中区間を確認できます。初回の移動表示は親なしPlayerの開始時の向きを保つ攻撃に対応し、その他は未再現と表示します。武器単体のPrefabに別Sceneの身体は合成しません。従来のCombat Rigとは表示元が異なります。","Select an attack and press Preview attack. The source is the current Scene or Prefab, including unsaved edits. Use play, pause, rewind and time controls in the Prefab view to inspect poses and hit windows. Movement initially supports unparented Players with start-facing attacks; other cases are marked unsupported. Weapon Prefabs are not composed with bodies from other Scenes. This source differs from the legacy Combat Rig."));
	ImGui::TextWrapped("%s",Text(l,"再生は表示コピーだけを変更し、保存・Undo・HP・Event・音声へ反映しません。開始時の姿勢blend、骨への新たな追従評価、衝突・入力・実際の命中は再現しません。新しい姿勢キーの追加や時刻変更は元Inspectorで行い、実際の挙動はPlayで確認してください。未適用の姿勢編集は先に適用または取消してください。","Playback changes only a display copy, not saving, Undo, HP, events or audio. Start blending, additional bone attachment evaluation, collision, input and actual hits are not reproduced. Add or move pose keys in the source Inspector and verify behavior in Play. Apply or cancel pending pose edits before starting."));
	Heading(Text(l,"ガード・パリィ","Guard / Parry"));
	ImGui::TextWrapped("%s", Text(l,
		"PlayerBehaviorで右クリックガードを有効にします。失敗後の再受付待ちは、成功せずに受付が閉じてから始まります。早離しも含み、待ち中は通常ガードが可能です。成功後は、右ボタンを離して押し直すとすぐにパリィ受付が開きます。",
		"Enable right-click guard in PlayerBehavior. The retry delay begins when a parry window closes without success, including on early release. Normal guard remains available during the delay. After success, release and press right click again to open a new window."));
	ImGui::TextWrapped("%s", Text(l,
		"「吹き飛ばし上向き初速」はパリィ成功時に一度だけ適用され、その後は重力で落下します。0で水平のみに戻せます。",
		"Upward Launch Speed lifts enemies once on a successful parry, then gravity takes over. Set it to 0 for horizontal push only."));
	Heading(Text(l,"Playerから編集する","Edit from the Player"));
	ImGui::TextWrapped("%s",Text(l,"Playerを選択し「プレイヤーの動作」を開きます。簡易Inspectorでもこの入口は表示されます。攻撃は使用元のStateとAttack名から選びます。","Select the Player and open Player actions, also available in the Simple Inspector. Attacks are resolved from their states and attack names."));
	Heading(Text(l,"保存先と移動","Source and movement"));
	ImGui::TextWrapped("%s",Text(l,"画面上部の保存先を確認してください。Scene内の変更はSceneへ、Prefab内の変更は開いているPrefabへ保存します。元Prefabを開くだけでは同期しません。移動は構え終了から動作終了まで。前後は＋前／－後ろ、左右は＋右／－左です。壁で移動が止まる場合があります。","Check the save destination above. Scene edits save to the scene; Prefab edits save to the open Prefab. Opening a source Prefab does not synchronize it. Movement spans the action phase: + forward / - backward and + right / - left. Walls can limit movement."));
	Heading(Text(l,"吹き飛びを追加する","Add knockback"));
	ImGui::TextWrapped("%s",Text(l,"被弾タブの追加ボタンはHitReactionだけを追加します（倍率1、水平0.2秒、状態切替なし）。攻撃側の水平・上向き量に受け手の倍率が掛かります。時間は水平速度の継続・減衰用で、滞空やStateの硬直時間ではありません。追加と数値変更は既存のUndoで戻せます。","The On hit button adds only HitReaction (multiplier 1, horizontal duration 0.2 s, no state change). It multiplies the attack's horizontal and vertical knockback. Duration controls horizontal decay, not airtime or state stun. Use the existing Undo for additions and field edits."));
	Heading(Text(l,"受け手と確認","Receiver and verification"));
	ImGui::TextWrapped("%s",Text(l,"実際の受け手はHurtBoxのStatSet参照で決まります。Playerと別ならその受け手のHitReactionを編集してください。Dynamic Bodyと軸固定も確認します。状態切替条件の怯み値はHPダメージと別で、条件が未成立でも吹き飛びは予約されます。保存後、Playで攻撃移動・被弾・壁との接触を確認してください。攻撃選択の下にある「体のアニメーション」でPlayerのAnimatorのクリップを選び、タイムラインを動かすと剣・体・判定を同じ時刻で確認できます。「指定なし」は通常のAnimator姿勢を使います。","The HurtBox's StatSet reference determines the receiver. If it is not the Player, edit that receiver's HitReaction. Check Dynamic Body and frozen axes. The poise threshold is separate from HP damage; knockback is scheduled before the state-change condition. Save and verify attacks, hits and walls in Play. Choose a clip from the player Animator under Body animation below the attack selector. Scrub to see the sword, body and hit volumes at the same time. None uses the normal Animator pose."));
}

bool Matches(const DocumentToken& a, const DocumentToken& b) {
	return a.prefab == b.prefab && a.key == b.key && a.epoch == b.epoch &&
		a.generation == b.generation && a.revision == b.revision;
}

bool ValidateAndApplyValueEdit(SceneDocument& doc, const DocumentToken& current, const Request& r,
	bool editingAllowed, bool& changed, Issue& issue) {
	changed = false; issue = {};
	auto fail = [&](IssueCode code) { issue = { code, r.operation == Operation::EditSpinMovement ? r.spinMovement.stateName : r.subject.attackName }; return false; };
	if (!editingAllowed) return fail(IssueCode::Playing);
	if (!Matches(current,r.token) || current.generation != doc.GetContentGeneration() || current.revision != doc.GetRevision()) return fail(IssueCode::Stale);
	auto* entity = doc.FindEntity(r.subject.entityId);
	if (!entity) return fail(IssueCode::Missing);
	if (entity->locked || entity->folder) return fail(IssueCode::Locked);
	const auto* original = Component(entity,r.subject.componentType);
	if (!original || original->localId != r.subject.componentId) return fail(IssueCode::Stale);
	// 一意なComponentを再取得。検証中には配列やDocumentを置き換えない。
	auto* c = &entity->components[static_cast<size_t>(original - entity->components.data())];
	auto nonnegative = [](float value) { return std::isfinite(value) && value >= 0; };
	auto assign = [&changed](auto& destination, const auto& value) { if (destination != value) { destination = value; changed = true; } };
	if (r.operation == Operation::EditCombo) {
		const auto comboFail = [&](const std::string& detail) {
			issue = {IssueCode::InvalidCombo, detail};
			return false;
		};
		const auto* behavior = Component(entity, "PlayerBehavior");
		if (r.subject.actorId != entity->id || c->type != "StateMachine" || !c->enabled || !behavior || !behavior->enabled)
			return comboFail("InvalidSource");
		auto* state = FindComboSource(*c, r.combo.sourceState);
		if (!state) return comboFail("InvalidSource");
		const auto edit = r.combo.change;
		if (edit == ComboChange::NormalInput || edit == ComboChange::NormalTarget) {
			const bool input = edit == ComboChange::NormalInput;
			const char* key = input ? "AttackInput" : "NextState";
			const auto value = input ? SceneComboBranches::CanonicalInput(r.combo.values.input) : r.combo.values.nextState;
			if (input && value.empty()) return comboFail("InvalidInput");
			if (!input && !value.empty() && SceneComboBranches::ResolveAttackName(doc, *entity, *state, value).empty())
				return comboFail("InvalidTarget");
			SceneStateParameter* parameter = nullptr;
			for (auto& existing : state->parameters) if (existing.name == key) {
				if (parameter || (existing.type != "String" && existing.type != "Input")) return comboFail("InvalidParameter");
				parameter = &existing;
			}
			if (parameter) assign(parameter->stringValue, value);
			else if (!value.empty()) {
				SceneStateParameter created;
				created.name = key;
				created.type = input ? "Input" : "String";
				created.stringValue = value;
				state->parameters.push_back(std::move(created));
				changed = true;
			}
			return true;
		}
		const size_t row = r.combo.row;
		const auto& rows = state->comboBranches;
		if ((edit == ComboChange::Append && row != rows.size()) ||
			(edit != ComboChange::Append && row >= rows.size())) return comboFail("MissingRow");
		if (edit == ComboChange::Remove) {
			state->comboBranches.erase(state->comboBranches.begin() + row);
			changed = true;
			return true;
		}
		if (edit != ComboChange::Append && edit != ComboChange::Replace) return comboFail("MissingRow");
		// 検証は共有の行判定を使う。既存不正行の削除・修復は行単位で可能にする。
		auto candidate = *state;
		auto value = r.combo.values;
		value.input = SceneComboBranches::CanonicalInput(value.input);
		// 押下では保持秒を使わない。有効な値は長押しへ切り替え直すときのため残す。
		if (value.triggerMode == "Press" && (!std::isfinite(value.holdSeconds) || value.holdSeconds < 0.0f))
			value.holdSeconds = 0.0f;
		if (edit == ComboChange::Append) candidate.comboBranches.push_back(value);
		else candidate.comboBranches[row] = value;
		const auto problem = SceneComboBranches::RowIssue(doc, *entity, candidate, row);
		if (!problem.empty()) return comboFail(problem);
		changed = edit == ComboChange::Append || rows[row].input != value.input ||
			rows[row].direction != value.direction || rows[row].nextState != value.nextState ||
			rows[row].triggerMode != value.triggerMode || rows[row].holdSeconds != value.holdSeconds;
		if (changed) state->comboBranches = std::move(candidate.comboBranches);
		return true;
	}
	if (r.operation == Operation::EditSpinMovement && c->type == "StateMachine") {
		if (r.fields != SpinMoveSpeed || r.subject.actorId != entity->id ||
			!std::isfinite(r.spinMovement.multiplier) || r.spinMovement.multiplier < 0 || r.spinMovement.multiplier > 1)
			return fail(IssueCode::InvalidSpinMovement);
		const auto model = ResolveSpinMovement(doc,entity->id,r.spinMovement.stateName);
		if (!model.editable) { issue = model.issue; return false; }
		// 検証後に該当StateのFloatだけを更新。Entity/Component/Clip全体を置き換えない。
		for (auto& state : c->stateMachineStates) if (state.name == r.spinMovement.stateName) {
			for (auto& p : state.parameters) if (p.name == "MoveSpeedMultiplier") {
				assign(p.floatValue,r.spinMovement.multiplier);
				return true;
			}
			if (r.spinMovement.multiplier != 0) {
				SceneStateParameter parameter;
				parameter.name = "MoveSpeedMultiplier"; parameter.type = "Float";
				parameter.floatValue = r.spinMovement.multiplier;
				state.parameters.push_back(std::move(parameter)); changed = true;
			}
			return true;
		}
		return fail(IssueCode::InvalidState);
	}
	if (r.operation == Operation::EditAttack && c->type == "AttackSet") {
		SceneAttackDefinition* a = nullptr;
		for (auto& candidate : c->attackDefinitions) if (candidate.name == r.subject.attackName) {
			if (a) return fail(IssueCode::Ambiguous);
			a = &candidate;
		}
		if (!a) return fail(IssueCode::Missing);
		const auto& v = r.attack;
		const float windup = r.fields & Windup ? v.windup : a->windup;
		const float active = r.fields & ActiveTime ? v.activeTime : a->activeTime;
		const float recovery = r.fields & Recovery ? v.recovery : a->recovery;
		if ((r.fields & (Windup | ActiveTime | Recovery)) &&
			(!nonnegative(windup) || !nonnegative(active) || !nonnegative(recovery) || !std::isfinite(windup + active + recovery))) return fail(IssueCode::InvalidTime);
		const float duration = windup + active + recovery;
		if (r.fields & (WeaponBreakTiming | Windup | ActiveTime | Recovery)) {
			const bool editingBreak = (r.fields & WeaponBreakTiming) != 0;
			const auto mode = editingBreak ? v.weaponBreakMode : a->weaponBreakMode;
			const float time = editingBreak ? v.weaponBreakTime : a->weaponBreakTime;
			if (mode == SceneWeaponBreakMode::Timeline && !SceneAttackDefinition::IsValidWeaponBreakTime(time, duration))
				return fail(IssueCode::InvalidWeaponBreakTime);
		}
		if (r.fields & CameraShake) {
			if (v.cameraShake && !v.cameraShake->IsValid(duration)) return fail(IssueCode::InvalidCameraShake);
		} else if ((r.fields & (Windup | ActiveTime | Recovery)) && a->cameraShake &&
			a->cameraShake->IsValid(a->windup + a->activeTime + a->recovery) && !a->cameraShake->IsValid(duration)) {
			return fail(IssueCode::InvalidCameraShake);
		}
		if (r.fields & (SwingAudio | Windup | ActiveTime | Recovery)) {
			const auto& swingClip = r.fields & SwingAudio ? v.swingAudioClipPath : a->swingAudioClipPath;
			const float swingTime = r.fields & SwingAudio ? v.swingAudioTime : a->swingAudioTime;
			if (!swingClip.empty() && (!nonnegative(swingTime) || !std::isfinite(duration) || swingTime > duration))
				return fail(IssueCode::InvalidSwingAudioTime);
		}
		const bool shiftTimes = r.shiftHitTimesWithWindup && windup != a->windup;
		std::vector<SceneAttackHitWindow> shifted;
		if (shiftTimes) {
			// 常に原本から差分を計算し、他の入力も含めて検証が終わるまで原本に書かない。
			shifted = a->hitWindows;
			const double delta = static_cast<double>(windup) - a->windup;
			const auto shift = [&](float time) {
				if (active == a->activeTime && recovery == a->recovery && time == a->windup + active + recovery)
					return duration; // 終端一致をfloatの再丸めで範囲外にしない。
				return static_cast<float>(time + delta);
			};
			const auto validTime = [&](float t) { return nonnegative(t) && t <= duration; };
			for (size_t i = 0; i < shifted.size(); ++i) {
				auto& window = shifted[i];
				window.startTime = shift(window.startTime);
				window.endTime = shift(window.endTime);
				auto& keys = window.geometryTrack.keys;
				for (size_t k = 0; k < keys.size(); ++k) {
					keys[k].time = shift(keys[k].time);
					if (!validTime(keys[k].time) || (k && keys[k].time <= keys[k-1].time)) {
						issue = {IssueCode::AttackWindowOutOfRange, a->name, i+1, k+1};
						return false;
					}
				}
				const auto& originalWindow = a->hitWindows[i];
				if (!validTime(window.startTime) || !validTime(window.endTime) || window.endTime < window.startTime ||
					(originalWindow.startTime < originalWindow.endTime && window.startTime == window.endTime)) {
					issue = {IssueCode::AttackWindowOutOfRange, a->name, i+1};
					return false;
				}
			}
		} else if (r.preserveHitWindowBounds && duration < a->windup + a->activeTime + a->recovery) {
			for (const auto& window : a->hitWindows) {
				const bool keyAfterEnd = std::any_of(window.geometryTrack.keys.begin(), window.geometryTrack.keys.end(),
					[duration](const auto& key) { return key.time > duration; });
				if (window.startTime > duration || window.endTime > duration || keyAfterEnd)
					return fail(IssueCode::AttackWindowOutOfRange);
			}
		}
		if (((r.fields & Forward) && !std::isfinite(v.forward)) || ((r.fields & Side) && !std::isfinite(v.side)) ||
			((r.fields & Angle) && !std::isfinite(v.angle))) return fail(IssueCode::InvalidDistance);
		if ((r.fields & Easing) && !Contains(easingNames,5,v.easing)) return fail(IssueCode::InvalidChoice);
		if ((r.fields & Facing) && !Contains(facingNames,IM_ARRAYSIZE(facingNames),v.facing)) return fail(IssueCode::InvalidChoice);
		if (r.fields & FacingTarget) {
			const auto* target = doc.FindEntity(v.targetId);
			if ((v.targetId || !v.targetName.empty()) && (!target || target->folder || target->name != v.targetName)) return fail(IssueCode::InvalidTarget);
		}
		if (r.fields & (SoftLockEnabled | SoftLockDistance | SoftLockMaxAngle)) {
			const float distance = r.fields & SoftLockDistance ? v.softLockDistance : a->softLockDistance;
			const float angleDegrees = r.fields & SoftLockMaxAngle ? v.softLockMaxAngleDegrees : a->softLockMaxAngleDegrees;
			if (!SceneAttackDefinition::IsValidSoftLock(distance, angleDegrees)) return fail(IssueCode::InvalidSoftLockRange);
		}
		if (r.fields & SphereAxisScale) {
			const auto* invalid = SceneValidator::SpearSphereAxisIssue(doc, *entity, *c, *a, v.sphereAxisScale);
			if (*invalid) { issue = {IssueCode::InvalidSpearSphereAxis, invalid}; return false; }
			assign(a->sphereAxisScale.x, v.sphereAxisScale.x);
			assign(a->sphereAxisScale.y, v.sphereAxisScale.y);
			assign(a->sphereAxisScale.z, v.sphereAxisScale.z);
		}
		if (r.fields & SoftLockEnabled) assign(a->softLockEnabled, v.softLockEnabled);
		if (r.fields & SoftLockDistance) assign(a->softLockDistance, v.softLockDistance);
		if (r.fields & SoftLockMaxAngle) assign(a->softLockMaxAngleDegrees, v.softLockMaxAngleDegrees);
		if (r.fields & SwingAudio) {
			assign(a->swingAudioClipPath, v.swingAudioClipPath);
			assign(a->swingAudioTime, v.swingAudioClipPath.empty() ? 0.0f : v.swingAudioTime);
		}
		if (r.fields & HitAudio) assign(a->hitAudioClipPath, v.hitAudioClipPath);
		if (r.fields & CameraShake) assign(a->cameraShake, v.cameraShake);
		if (r.fields & WeaponBreakTiming) {
			assign(a->weaponBreakMode, v.weaponBreakMode);
			assign(a->weaponBreakModeExplicit, true);
			assign(a->weaponBreakTime, v.weaponBreakMode == SceneWeaponBreakMode::Timeline ? v.weaponBreakTime : 0.0f);
		}
		if (r.fields & Windup) assign(a->windup,v.windup);
		if (shiftTimes) a->hitWindows = std::move(shifted);
		if (r.fields & BodyAnimation) assign(a->bodyAnimation, v.bodyAnimation);
		if (r.fields & ActiveTime) assign(a->activeTime,v.activeTime);
		if (r.fields & Recovery) assign(a->recovery,v.recovery);
		if (r.fields & Forward) assign(a->forwardDistance,v.forward);
		if (r.fields & Side) assign(a->sideDistance,v.side);
		if (r.fields & Easing) assign(a->motionEasing,v.easing);
		if (r.fields & Facing) assign(a->facingMode,v.facing);
		if (r.fields & FacingTarget) { assign(a->facingTargetEntityId,v.targetId); assign(a->facingTargetEntityName,v.targetName); }
		if (r.fields & Angle) assign(a->facingRotateAngle,v.angle);
		return true;
	}
	if (r.operation == Operation::EditReaction && c->type == "HitReaction") {
		const auto& v = r.reaction;
		if (((r.fields & Multiplier) && !nonnegative(v.multiplier)) || ((r.fields & Duration) && !nonnegative(v.duration)) ||
			((r.fields & MinimumPoise) && !nonnegative(v.minimumPoise)) || ((r.fields & PoiseDelay) && !nonnegative(v.poiseDelay)) ||
			((r.fields & PoiseStat) && v.poiseStat.empty())) return fail(IssueCode::InvalidReaction);
		if ((r.fields & Trigger) && v.trigger != "MinimumDamage" && v.trigger != "PoiseBreak") return fail(IssueCode::InvalidChoice);
		if ((r.fields & State) && !v.state.empty()) {
			const auto* machine = Component(entity,"StateMachine");
			if (!machine || std::count_if(machine->stateMachineStates.begin(),machine->stateMachineStates.end(),
				[&](const auto& state) { return state.name == v.state; }) != 1) return fail(IssueCode::InvalidState);
		}
		if (r.fields & Enabled) assign(c->enabled,v.enabled);
		if (r.fields & Multiplier) assign(c->hitReactionKnockbackMultiplier,v.multiplier);
		if (r.fields & Duration) assign(c->hitReactionStateDuration,v.duration);
		if (r.fields & Trigger) assign(c->hitReactionTriggerMode,v.trigger);
		if (r.fields & MinimumPoise) assign(c->hitReactionMinimumPoiseDamage,v.minimumPoise);
		if (r.fields & PoiseStat) assign(c->hitReactionPoiseStatId,v.poiseStat);
		if (r.fields & PoiseDelay) assign(c->hitReactionPoiseRecoveryDelay,v.poiseDelay);
		if (r.fields & State) assign(c->hitReactionStateName,v.state);
		return true;
	}
	return fail(IssueCode::Missing);
}
HitBoxEditModel ResolveHitBox(const SceneDocument& doc,const DocumentToken& token,const Subject& subject,size_t index) {
	// 恒久IDのないWindowは、原本revisionと組にして再取得する。
	HitBoxEditModel m;
	m.selection.token=token;
	m.selection.subject=subject;
	m.selection.window=index;
	auto reject=[&](const char* ja,const char* en){
		m.japanese=ja;
		m.english=en;
		return m;
	};
	const auto* owner=doc.FindEntity(subject.entityId);
	const auto* set=Component(owner,"AttackSet");
	if(!owner||owner->locked||owner->folder||!set||!set->enabled||set->localId!=subject.componentId) return reject("設定元が無効またはロック中です。元Inspectorを確認してください。","Source invalid or locked. Check its Inspector.");
	const SceneAttackDefinition* attack=nullptr;
	for(const auto& a:set->attackDefinitions) if(a.name==subject.attackName){
		if(attack)return reject("攻撃名が重複しています。","Duplicate attack name.");
		attack=&a;
	}
	if(!attack||index>=attack->hitWindows.size())return reject("区間を選び直してください。","Select the window again.");
	const auto& w=attack->hitWindows[index];
	m.track=w.geometryTrack;
	bool ambiguous=false;
	const auto* e=ResolveEntity(doc,w.hitBoxEntityId,w.hitBoxEntityName,ambiguous);
	const auto* c=Component(e,"OBBCollider");
	const auto* h=Component(e,"HitBox");
	if(ambiguous||!e||e->locked||e->folder||!c||!h||!c->enabled||!h->enabled||(c->colliderShape!="Box"&&c->colliderShape!="Sphere"))return reject("HitBox/Colliderの参照・形状・ロックを確認してください。","Check HitBox/Collider references, shape and locks.");
	if(w.payloadSource!="HitBox"&&w.payloadSource!="WindowLegacy")return reject("未対応Payloadです。元Inspectorを確認してください。","Unsupported payload. Check the source Inspector.");
	m.selection.entity=e->id;
	m.selection.collider=c->localId;
	m.selection.hitBox=h->localId;
	m.selection.shape=c->colliderShape;
	m.values={
		c->colliderOffset,c->colliderSizeMultiplier,c->colliderSphereRadius,w.startTime,w.endTime
	};
	m.duration=attack->windup+attack->activeTime+attack->recovery;
	m.valid=std::isfinite(m.duration)&&m.duration>=0;
	m.geometry=w.payloadSource=="HitBox";
	for(const auto& other:attack->hitWindows){
		bool amb=false;
		const auto* t=ResolveEntity(doc,other.hitBoxEntityId,other.hitBoxEntityName,amb);
		if(!amb&&t&&t->id==e->id&&other.payloadSource!="HitBox"&&other.overrideHitBoxHalfSize)m.geometry=false;
	}
	if(!m.geometry){
		m.japanese="Legacy形状は元Inspectorで移行してください。時間は編集できます。";
		m.english="Migrate legacy geometry in the source Inspector. Timing is editable.";
	}
	// 共有範囲は現在のDocumentで確定するものだけ。外部Assetを推測しない。
	for(const auto& entity:doc.GetEntities()) for(const auto& component:entity.components) {
		if(component.type!="AttackSet") continue;
		for(const auto& a:component.attackDefinitions) for(size_t i=0;i<a.hitWindows.size();++i) {
			const auto& other=a.hitWindows[i];
			bool amb=false;
			const auto* t=ResolveEntity(doc,other.hitBoxEntityId,other.hitBoxEntityName,amb);
			if(!amb&&t&&t->id==e->id)m.shared.push_back(entity.name+" / "+a.name+" / #"+std::to_string(i+1));
		}
	}
	if(Component(e,"HurtBox"))m.shared.push_back("HurtBox");
	return m;
}
bool ValidateHitBoxEdit(const SceneDocument& doc,const DocumentToken& current,const HitBoxEditRequest& r,bool editable,HitBoxEditModel& m){
	m=ResolveHitBox(doc,current,r.selection.subject,r.selection.window);
	auto reject=[&](const char* ja,const char* en){
		m.japanese=ja;
		m.english=en;
		return false;
	};
	if(!editable||!Matches(current,r.selection.token)||current.generation!=doc.GetContentGeneration()||current.revision!=doc.GetRevision())return reject("編集元が変わったかPlay中です。停止して区間を選び直してください。","Source changed or Play is active. Stop and select the window again.");
	if(!m.valid)return false;
	if(m.selection.entity!=r.selection.entity||m.selection.collider!=r.selection.collider||m.selection.hitBox!=r.selection.hitBox||m.selection.shape!=r.selection.shape)return reject("対象が変わりました。区間を選び直してください。","Target changed. Select the window again.");
	if(r.fields&~(HitOffset|HitSize|HitTime|HitKeys))return reject("不正な要求です。","Invalid request.");
	if((r.fields&(HitOffset|HitSize))&&!m.geometry)return false;
	auto finite=[](const Vector3& v){
		return std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z);
	};
	const auto& v=r.values;
	if((r.fields&HitOffset)&&!finite(v.offset))return reject("位置には有限値を入力してください。","Enter finite position values.");
	if((r.fields&HitSize)&&(r.selection.shape=="Sphere"?(!std::isfinite(v.radius)||v.radius<0.001f):(!finite(v.halfSize)||v.halfSize.x<0.001f||v.halfSize.y<0.001f||v.halfSize.z<0.001f)))return reject("大きさは0.001以上の有限値にしてください。","Size must be finite and at least 0.001.");
	if ((r.fields & (HitOffset|HitSize)) && !m.track.keys.empty()) return reject("キーがある区間の基準値は通常Inspectorで編集してください。","Edit base geometry in the normal Inspector while this window has keys.");
	if (r.fields & HitKeys) {
		if (r.fields & (HitOffset|HitSize)) return reject("基準値とキーは別々に適用してください。","Apply base geometry and keys separately.");
		const auto* e=doc.FindEntity(m.selection.entity);
		const auto* c=Component(e,"OBBCollider");
		SceneAttackHitWindow window;
		window.payloadSource=m.geometry ? "HitBox" : "WindowLegacy";
		window.geometryTrack=r.track;
		SceneAttackHitGeometryEvaluator::Issue issue;
		if (!r.track.keys.empty()) {
			if (!m.geometry || !c->colliderIsTrigger || (Component(e,"HurtBox") && Component(e,"HurtBox")->enabled) || (Component(e,"PhysicsBody") && Component(e,"PhysicsBody")->enabled)) return reject("専用のTrigger HitBoxを指定し、Legacyは先に移行してください。","Use a dedicated Trigger HitBox; migrate Legacy first.");
			for (const auto& owner:doc.GetEntities()) for(const auto& component:owner.components) if(component.enabled && component.type=="EnemyBehavior") {
				bool ambiguous=false;
				const auto* target=ResolveEntity(doc,component.enemyAttackHitBoxEntityId,component.enemyAttackHitBoxEntityName,ambiguous);
				if(target && target->id==e->id) return reject("敵突進の判定と共有できません。別のHitBoxを指定してください。","Cannot share enemy charge geometry. Use a separate HitBox.");
			}
		}
		if (!SceneAttackHitGeometryEvaluator::Validate(window, m.duration, m.selection.shape, issue)) {
			if (issue.code == "Rotation") return reject("Boxキーの回転を適用できません。回転をリセットして設定し直してください。",
				"Cannot apply the box key rotation. Reset the rotation and enter it again.");
			return reject("キーの時刻・形状・値・補間を確認してください。時刻は重複のない昇順で攻撃時間内、大きさは0.001以上です。","Check key times, shape, values and interpolation. Use unique increasing times within the attack duration and sizes >= 0.001.");
		}
	}
	if((r.fields&HitTime)&&(!std::isfinite(v.start)||!std::isfinite(v.end)||v.start<0||v.end<v.start||v.end>m.duration))return reject("0≦開始≦終了≦攻撃時間にしてください。","Use 0 <= start <= end <= attack duration.");
	return true;
}
bool WriteHitBoxFields(SceneDocument& doc,const HitBoxEditRequest& r){
	// callerで検証を終えてから呼ぶ。Document/Component全体を候補へ差し替えない。
	auto* owner=doc.FindEntity(r.selection.subject.entityId);
	auto* e=doc.FindEntity(r.selection.entity);
	if(!owner||!e)return false;
	SceneComponent* collider=nullptr;
	SceneAttackDefinition* attack=nullptr;
	for(auto& c:e->components)if(c.localId==r.selection.collider&&c.type=="OBBCollider")collider=&c;
	for(auto& c:owner->components)if(c.localId==r.selection.subject.componentId&&c.type=="AttackSet")for(auto& a:c.attackDefinitions)if(a.name==r.selection.subject.attackName)attack=&a;
	if(!collider||!attack||r.selection.window>=attack->hitWindows.size())return false;
	bool changed=false;
	auto scalar=[&](float& a,float b){
		if(a!=b){
			a=b;
			changed=true;
		}
	};
	auto vector=[&](Vector3& a,const Vector3& b){
		scalar(a.x,b.x);
		scalar(a.y,b.y);
		scalar(a.z,b.z);
	};
	if(r.fields&HitOffset)vector(collider->colliderOffset,r.values.offset);
	if(r.fields&HitSize){
		if(r.selection.shape=="Sphere")scalar(collider->colliderSphereRadius,r.values.radius);
		else vector(collider->colliderSizeMultiplier,r.values.halfSize);
	}
	if(r.fields&HitKeys){
		auto& track=attack->hitWindows[r.selection.window].geometryTrack;
		bool equal=track.keys.size()==r.track.keys.size() && (track.keys.empty() || track.shape==r.track.shape);
		for(size_t i=0;equal && i<track.keys.size();++i){
			const auto& a=track.keys[i]; const auto& b=r.track.keys[i];
			equal=a.time==b.time && a.interpolation==b.interpolation && a.offset.x==b.offset.x && a.offset.y==b.offset.y && a.offset.z==b.offset.z;
			if (track.shape == "Sphere") {
				equal &= a.radius == b.radius;
			} else {
				equal &= a.halfSize.x == b.halfSize.x && a.halfSize.y == b.halfSize.y && a.halfSize.z == b.halfSize.z &&
					SameBoxKeyRotation(a.rotation, b.rotation);
			}
		}
		if(!equal){track=r.track;changed=true;}
	}
	if(r.fields&HitTime){
		auto& w=attack->hitWindows[r.selection.window];
		scalar(w.startTime,r.values.start);
		scalar(w.endTime,r.values.end);
	}
	return changed;
}
}

namespace PlayerCombatEditor {
namespace {
enum class BoneEditAction { None, Close, ChangeModel, NewClip, LoadClip, OpenRegisteredClip, ReplaceFile };
enum class BoneChannel { Position, Rotation, Scale };

template<class F>
void WithBoneKeys(NodeAnimation& track, BoneChannel channel, F&& action) {
	switch (channel) {
	case BoneChannel::Position: action(track.translate.keyframes); break;
	case BoneChannel::Rotation: action(track.rotate.keyframes); break;
	case BoneChannel::Scale: action(track.scale.keyframes); break;
	}
}

bool FiniteBoneValue(const Vector3& v) {
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
constexpr float kBoneDegrees = 57.29577951308232f;
Vector3 BoneScaleVector(Vector3 v, float s) { return {v.x*s, v.y*s, v.z*s}; }
struct ClipRevision { BoneClipAsset::Asset asset; uint64_t id = 0; };
}

struct BodyAnimationEditor::State {
	bool open = false, focus = false, visible = false, playing = false;
	bool switchModelOnOpen = false, savedThisFrame = false;
	bool pendingPose = false, nameEditing = false;
	bool gizmoDragging = false, gizmoWaitRelease = false, gizmoStartPending = false;
	Vector3 gizmoStartInput{};
	Matrix4x4 gizmoWorld{}, gizmoParentInverse{};
	float dragSource = -1, dragTarget = 0, integratedDragWidth = 0;
	std::string modelPath, filePath, savedPath, nextModel, status, warning;
	std::string requestedClipModel, requestedClipFile;
	bool registeredClipQueued = false;
	BoneEditAction action = BoneEditAction::None;
	bool requestConfirm = false;
	Skeleton skeleton;
	int joint = 0;
	BoneChannel channel = BoneChannel::Rotation;
	float time = 0, targetTime = 0, yaw = 0.4f, pitch = 0.12f, zoom = 1.0f;
	Vector3 input{};
	ClipRevision current;
	uint64_t counter = 0, saved = 0;
	std::vector<ClipRevision> undo, redo;
	std::unordered_set<std::string> ambiguousBones;

	bool Dirty() const { return pendingPose || current.id != saved; }
	void MarkEdit() {
		// 素材の編集履歴はゲームのScene Undoと独立させる。
		if (undo.size() == 32) undo.erase(undo.begin());
		undo.push_back(current);
		redo.clear();
		current.id = ++counter;
		status.clear();
	}
	void ResetClip(BoneClipAsset::Asset asset, const std::string& loadedPath) {
		current = {std::move(asset), ++counter};
		saved = current.id;
		savedPath = loadedPath;
		filePath = loadedPath.empty() ? "resources/animations/BodyMotion.bone.json" : loadedPath;
		undo.clear(); redo.clear();
		dragSource = -1;
		time = targetTime = 0;
		playing = pendingPose = nameEditing = false;
		status.clear();
	}
	void NewClip() {
		BoneClipAsset::Asset asset;
		asset.modelPath = modelPath;
		asset.clip.name = "BodyMotion";
		asset.clip.duration = 1.0f;
		ResetClip(std::move(asset), {});
	}
	bool SetModel(const std::string& path, EditorLanguage l, bool warn) {
		auto* manager = ModelManager::GetInstance();
		if (manager && !path.empty()) manager->LoadModel(path);
		const auto* model = manager && !path.empty() ? manager->FindModel(path) : nullptr;
		if (!model || !model->HasSkinning()) {
			const char* msg = Text(l, "このモデルは骨付きモデルとして開けません。ボーンとスキンを含むモデルを選んでください。",
				"This model cannot be opened as a skinned model. Choose a model with bones and skinning.");
			if (warn) warning = msg;
			else status = msg;
			return false;
		}
		auto next = CreateSkeleton(model->GetRootNode());
		if (!next.IsValid()) {
			warning = Text(l, "骨格を読み込めません。別の骨付きモデルを選んでください。", "Cannot read the skeleton. Choose another skinned model.");
			return false;
		}
		skeleton = std::move(next);
		ambiguousBones.clear();
		for (const auto& j : skeleton.joints)
			if (skeleton.jointMap.at(j.name) != j.index) ambiguousBones.insert(j.name);
		joint = skeleton.root;
		modelPath = path;
		zoom = 1;
		NewClip();
		return true;
	}
	void Run(BoneEditAction request, EditorLanguage l) {
		const auto* model = modelPath.empty() ? nullptr : ModelManager::GetInstance()->FindModel(modelPath);
		std::string detail;
		switch (request) {
		case BoneEditAction::Close: open = visible = playing = false; pendingPose = false; break;
		case BoneEditAction::ChangeModel: SetModel(nextModel, l, true); break;
		case BoneEditAction::NewClip: NewClip(); break;
		case BoneEditAction::OpenRegisteredClip: {
			// 登録先が壊れていても、破棄確認前から開いていた素材と履歴を復元できる状態に保つ。
			State candidate;
			if (candidate.SetModel(requestedClipModel, l, true)) {
				candidate.filePath = requestedClipFile;
				candidate.Run(BoneEditAction::LoadClip, l);
			}
			if (!candidate.warning.empty()) {
				warning = std::move(candidate.warning);
			} else {
				candidate.open = true;
				*this = std::move(candidate);
			}
			break;
		}
		case BoneEditAction::LoadClip: {
			BoneClipAsset::Asset loaded;
			Animation normalized;
			if (model && BoneClipAsset::Load(filePath, modelPath, *model, loaded, detail) &&
				BoneClipAsset::ToAnimation(loaded, modelPath, *model, normalized, detail)) {
				// 再読込する外部素材もゲームの評価器に渡すときと同じ単位回転で試写する。
				loaded.clip = std::move(normalized);
				const auto loadedPath = filePath;
				ResetClip(std::move(loaded), loadedPath);
				status = Text(l, "ボーン素材を開きました。", "Opened the bone clip.");
			} else warning = std::string(Text(l, "素材を開けません。resources/ 内のボーン素材JSONと対象モデルを確認してください。",
				"Cannot open the clip. Check its JSON path under resources/ and select the matching model.")) + "\n" + detail;
			break;
		}
		case BoneEditAction::ReplaceFile:
			if (model && BoneClipAsset::Save(filePath, current.asset, modelPath, *model, detail)) {
				saved = current.id; savedPath = filePath;
				savedThisFrame = true;
				status = Text(l, "ボーン素材を保存しました。", "Saved the bone clip.");
			} else warning = std::string(Text(l, "保存できません。クリップ名、キー、保存先のJSONとモデルの対応を確認してください。",
				"Cannot save. Check the clip name, keys, writable JSON path and target model.")) + "\n" + detail;
			break;
		case BoneEditAction::None: break;
		}
	}
	void Request(BoneEditAction request, EditorLanguage l) {
		playing = false;
		if (Dirty() || request == BoneEditAction::ReplaceFile) {
			action = request; requestConfirm = true;
		} else Run(request, l);
	}
	void Seek(float t) {
		time = std::clamp(t, 0.f, current.asset.clip.duration);
		targetTime = time;
		playing = false;
	}
	void Evaluate() {
		ApplyAnimation(skeleton, current.asset.clip, time);
		auto& pose = skeleton.joints[joint].transform;
		if (pendingPose) {
			switch (channel) {
			case BoneChannel::Position: pose.translate = input; break;
			case BoneChannel::Rotation: pose.rotate = MakeQuaternionFromEuler(BoneScaleVector(input, 1.0f/kBoneDegrees)); break;
			case BoneChannel::Scale: pose.scale = input; break;
			}
		} else {
			switch (channel) {
			case BoneChannel::Position: input = pose.translate; break;
			case BoneChannel::Rotation: input = BoneScaleVector(MakeEulerFromQuaternion(pose.rotate), kBoneDegrees); break;
			case BoneChannel::Scale: input = pose.scale; break;
			}
		}
		UpdateSkeleton(skeleton);
	}
	template<class T>
	void PutKey(std::vector<Keyframe<T>>& keys, const T& value) {
		const auto at = std::lower_bound(keys.begin(), keys.end(), time, [](const auto& k, float t) { return k.time < t; });
		if (at != keys.end() && at->time == time) at->value = value;
		else keys.insert(at, Keyframe<T>{time, value});
	}
	void Record(EditorLanguage l) {
		auto& selected = skeleton.joints[joint];
		if (selected.name.empty() || ambiguousBones.contains(selected.name) || !FiniteBoneValue(input)) {
			warning = Text(l, "キーを登録できません。一意な名前のボーンを選び、各軸に有限値を入力してください。",
				"Cannot record this key. Choose a uniquely named bone and enter finite values.");
			return;
		}
		MarkEdit();
		auto& track = current.asset.clip.nodeAnimations[selected.name];
		switch (channel) {
		case BoneChannel::Position: PutKey(track.translate.keyframes, input); break;
		case BoneChannel::Rotation: PutKey(track.rotate.keyframes, pendingPose ?
			MakeQuaternionFromEuler(BoneScaleVector(input, 1.0f/kBoneDegrees)) : selected.transform.rotate); break;
		case BoneChannel::Scale: PutKey(track.scale.keyframes, input); break;
		}
		pendingPose = playing = false;
		targetTime = time;
	}
	void DrawSkeleton(EditorLanguage l);
	void DrawClip(EditorLanguage l, float attackDuration = -1.f);
	void DrawDialogs(EditorLanguage l);
};

BodyAnimationEditor::BodyAnimationEditor() = default;
BodyAnimationEditor::~BodyAnimationEditor() = default;
void BodyAnimationEditor::Open(const std::string& initialModelPath, bool switchToModel) {
	integrated_ = false;
	if (!state_ || !state_->open) {
		state_ = std::make_unique<State>();
		state_->nextModel = initialModelPath;
	} else if (switchToModel && !initialModelPath.empty() && initialModelPath != state_->modelPath) {
		state_->nextModel = initialModelPath;
		state_->switchModelOnOpen = true;
	}
	state_->open = state_->focus = true;
}
void BodyAnimationEditor::OpenClip(const std::string& modelPath, const std::string& filePath) {
	Open({});
	auto& s = *state_;
	if (!s.savedPath.empty() && s.modelPath == modelPath && s.savedPath == filePath) return;
	s.requestedClipModel = modelPath;
	s.requestedClipFile = filePath;
	s.registeredClipQueued = true;
}
void BodyAnimationEditor::EnterIntegrated(const std::string& model, const std::vector<std::string>& registered,
	const std::string& assignedClip, EditorLanguage l) {
	if (!state_ || !state_->open) state_ = std::make_unique<State>();
	auto& s = *state_;
	integrated_ = true;
	s.open = true;
	s.visible = s.playing = s.focus = false;
	s.dragSource = -1;
	// 同じ素材は未保存のまま引き継ぎ、別の登録素材へ移るときは既存の破棄確認を使う。
	if (model.empty()) return;
	auto* models = ModelManager::GetInstance();
	models->LoadModel(model);
	const auto* mesh = models->FindModel(model);
	if (mesh && !assignedClip.empty()) {
		for (const auto& path : registered) {
			BoneClipAsset::Asset asset;
			std::string detail;
			if (!BoneClipAsset::Load(path, model, *mesh, asset, detail) || asset.clip.name != assignedClip) continue;
			if (s.modelPath != model || s.savedPath != path) {
				s.requestedClipModel = model;
				s.requestedClipFile = path;
				s.Request(BoneEditAction::OpenRegisteredClip, l);
			}
			return;
		}
	}
	if (s.modelPath != model) {
		s.nextModel = model;
		s.Request(BoneEditAction::ChangeModel, l);
	}
}

bool BodyAnimationEditor::HasPendingIntegratedPose() const {
	return integrated_ && state_ && state_->pendingPose;
}

std::shared_ptr<const Skeleton> BodyAnimationEditor::SampleIntegrated(const std::string& model, float time) {
	if (!integrated_ || !state_ || state_->modelPath != model || !state_->skeleton.IsValid()) return {};
	auto& s = *state_;
	const float sampleTime = std::clamp(time, 0.f, s.current.asset.clip.duration);
	if (!s.pendingPose && sampleTime != s.time) s.Seek(sampleTime);
	s.Evaluate();
	return std::make_shared<Skeleton>(s.skeleton);
}

void BodyAnimationEditor::DrawIntegrated(EditorLanguage l, const std::string& model, const std::vector<std::string>& registered,
	float& playhead, float duration, bool& playing) {
	if (!state_ || !integrated_) return;
	auto& s = *state_;
	ImGui::PushID("IntegratedBoneDetails");
	if (!model.empty() && ImGui::BeginCombo(Text(l, "登録済み素材", "Registered clips"), s.savedPath.c_str())) {
		for (const auto& path : registered) {
			if (ImGui::Selectable(path.c_str(), s.savedPath == path) && (s.savedPath != path || s.modelPath != model)) {
				s.requestedClipModel = model;
				s.requestedClipFile = path;
				s.Request(BoneEditAction::OpenRegisteredClip, l);
			}
		}
		ImGui::EndCombo();
	}
	if (s.modelPath == model && s.skeleton.IsValid()) {
		const float before = std::clamp(playhead, 0.f, s.current.asset.clip.duration);
		if (!s.pendingPose && s.time != before) s.Seek(before);
		ImGui::BeginDisabled(playhead > s.current.asset.clip.duration);
		s.DrawClip(l, duration);
		ImGui::EndDisabled();
		if (playhead > s.current.asset.clip.duration) {
			if (ImGui::Button(Text(l, "素材の終了時刻へ", "Go to clip end"))) playhead = s.current.asset.clip.duration;
		} else if (s.time != before) {
			playhead = std::clamp(s.time, 0.f, duration);
			playing = false;
		}
		if (s.pendingPose || (ImGui::IsWindowFocused() && ImGui::IsAnyItemActive())) playing = false;
		s.Evaluate();
	} else {
		ImGui::TextWrapped("%s", Text(l, "Playerの骨付きモデルを開くと姿勢を編集できます。", "Open the player's skinned model to edit a pose."));
		if (!model.empty() && ImGui::Button(Text(l,"Playerのモデルを開く","Open player model"))) {
			s.nextModel = model;
			s.Request(BoneEditAction::ChangeModel, l);
		}
	}
	if (!s.status.empty()) ImGui::TextWrapped("%s", s.status.c_str());
	s.DrawDialogs(l);
	if (std::exchange(s.savedThisFrame, false)) ++savedRevision_;
	ImGui::PopID();
}

void BodyAnimationEditor::StepKey(bool previous, float& playhead, float duration) {
	if (!integrated_ || !state_ || !state_->skeleton.IsValid() || state_->pendingPose) return;
	auto& s = *state_;
	auto track = s.current.asset.clip.nodeAnimations.find(s.skeleton.joints[s.joint].name);
	if (track == s.current.asset.clip.nodeAnimations.end()) return;
	WithBoneKeys(track->second, s.channel, [&](const auto& keys) {
		float choice = previous ? -1.f : (std::numeric_limits<float>::max)();
		for (const auto& key : keys) {
			if (key.time > duration) continue;
			if (previous ? key.time < playhead && key.time > choice : key.time > playhead && key.time < choice) choice = key.time;
		}
		if (choice >= 0 && choice <= duration) { s.Seek(choice); playhead = choice; }
	});
}

bool BodyAnimationEditor::DrawBoneTimeline(EditorLanguage l, const std::string& model, float& playhead, float duration, bool& playing, bool canSelect) {
	if (!integrated_ || !state_ || state_->modelPath != model || !state_->skeleton.IsValid() || !std::isfinite(duration) || duration <= 0) return false;
	auto& s = *state_;
	const auto& bone = s.skeleton.joints[s.joint].name;
	const char* names[] = {Text(l,"位置","Position"),Text(l,"回転","Rotation"),Text(l,"スケール","Scale")};
	const auto track = s.current.asset.clip.nodeAnimations.find(bone);
	const bool cancel = ImGui::GetIO().AppFocusLost || ImGui::IsKeyPressed(ImGuiKey_Escape);
	if (cancel) s.dragSource = -1;
	bool selected = false;
	ImGui::BeginDisabled(s.pendingPose || s.requestConfirm || !canSelect);
	for (int row = 0; row < 3; ++row) {
		const auto channel = static_cast<BoneChannel>(row);
		ImGui::PushID(row);
		ImGui::Text("%s / %s / %s", Text(l,"体","Body"), bone.c_str(), names[row]);
		const auto origin = ImGui::GetCursorScreenPos();
		const float width = (std::max)(1.f, ImGui::GetContentRegionAvail().x);
		const float height = ImGui::GetFrameHeight();
		ImGui::InvisibleButton("##IntegratedBoneKeys", {width,height});
		auto* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(origin, {origin.x+width, origin.y+height}, ImGui::GetColorU32(ImGuiCol_FrameBg));
		const float pointer = ImGui::GetIO().MousePos.x;
		float picked = -1.f, nearest = 8.f;
		if (track != s.current.asset.clip.nodeAnimations.end()) WithBoneKeys(track->second, channel, [&](auto& keys) {
			for (const auto& key : keys) {
				if (key.time > duration) continue;
				const bool dragging = row == static_cast<int>(s.channel) && key.time == s.dragSource;
				const float x = origin.x + width * (dragging ? s.dragTarget : key.time) / duration;
				const float y = origin.y + height * .5f;
				draw->AddQuadFilled({x,y-5},{x+5,y},{x,y+5},{x-5,y},
					ImGui::GetColorU32(channel == s.channel && key.time == s.time ? ImGuiCol_CheckMark : ImGuiCol_Text));
				if (std::abs(x-pointer) < nearest) { nearest = std::abs(x-pointer); picked = key.time; }
			}
			if (!cancel && ImGui::IsItemActivated() && picked >= 0) {
				s.channel = channel;
				s.dragSource = s.dragTarget = picked;
				s.integratedDragWidth = width;
				s.Seek(picked); playhead = picked; playing = false;
				selected = true;
			}
			if (channel != s.channel || s.dragSource < 0) return;
			if (width != s.integratedDragWidth) { s.dragSource = -1; return; }
			if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
				s.dragTarget = std::clamp(s.dragSource + ImGui::GetMouseDragDelta().x * duration / width, 0.f, (std::min)(duration,s.current.asset.clip.duration));
			if (ImGui::IsItemDeactivated() && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
				auto key = std::find_if(keys.begin(), keys.end(), [&](const auto& k){ return k.time == s.dragSource; });
				if (key != keys.end() && s.dragTarget != s.dragSource) {
					if (std::any_of(keys.begin(), keys.end(), [&](const auto& k){ return k.time == s.dragTarget; }))
						s.warning = Text(l,"キーを移動できません。同じ曲線の空いている時刻へ移動してください。","Cannot move the key. Choose an unused time on this channel.");
					else {
						s.MarkEdit();
						key->time = s.dragTarget;
						std::sort(keys.begin(), keys.end(), [](const auto& a,const auto& b){return a.time < b.time;});
						s.Seek(s.dragTarget);
						playhead = s.time;
					}
				}
				s.dragSource = -1;
			}
			if (!ImGui::IsItemActive()) s.dragSource = -1;
		});
		// キーで始めたジェスチャーだけが素材に触れる。空白は攻撃の時計だけを動かす。
		if (!cancel && s.dragSource < 0 && ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
			playhead = std::clamp((pointer - origin.x) / width, 0.0f, 1.0f) * duration;
			playing = false;
		}
		const float x = origin.x + width * playhead / duration;
		draw->AddLine({x,origin.y},{x,origin.y+height}, ImGui::GetColorU32(ImGuiCol_CheckMark));
		ImGui::PopID();
	}
	ImGui::EndDisabled();
	return selected;
}

bool BodyAnimationEditor::SelectIntegratedJoint(const std::string& model, const std::string& name, float time) {
	if (!integrated_ || !state_ || state_->modelPath != model || state_->pendingPose ||
		state_->requestConfirm || state_->ambiguousBones.contains(name)) return false;
	const auto found = state_->skeleton.jointMap.find(name);
	if (found == state_->skeleton.jointMap.end()) return false;
	state_->joint = found->second;
	state_->Seek(time);
	return true;
}

bool BodyAnimationEditor::IsIntegratedJointSelected(const std::string& name) const {
	return integrated_ && state_ && state_->skeleton.IsValid() && state_->skeleton.joints[state_->joint].name == name;
}

void BodyAnimationEditor::CancelIntegratedGizmo() {
	if (!state_ || !state_->gizmoDragging) return;
	auto& s = *state_;
	s.input = s.gizmoStartInput;
	s.pendingPose = s.gizmoStartPending;
	s.gizmoDragging = false;
	s.gizmoWaitRelease = true;
}

void BodyAnimationEditor::DrawIntegratedGizmo(const std::string& model, const Skeleton& pose, const Matrix4x4& world,
	const Matrix4x4& view, const Matrix4x4& projection, float x, float y, float width, float height, float time) {
	if (!integrated_ || !state_ || state_->modelPath != model || !state_->skeleton.IsValid()) return;
	auto& s = *state_;
	if (s.gizmoWaitRelease && ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
	s.gizmoWaitRelease = false;
	if (s.requestConfirm || time > s.current.asset.clip.duration || s.joint < 0 || static_cast<size_t>(s.joint) >= pose.joints.size()) return;
	const auto& joint = pose.joints[s.joint];
	if (!IsIntegratedJointSelected(joint.name) || s.ambiguousBones.contains(joint.name)) return;
	const auto operation = s.channel == BoneChannel::Position ? ImGuizmo::TRANSLATE :
		s.channel == BoneChannel::Rotation ? ImGuizmo::ROTATE : ImGuizmo::SCALE;
	auto transform = Multiply(joint.skeletonSpaceMatrix, world);
	if (s.gizmoDragging) transform = s.gizmoWorld;
	if (joint.parent && (*joint.parent < 0 || static_cast<size_t>(*joint.parent) >= pose.joints.size())) return;
	const auto parent = joint.parent ? Multiply(pose.joints[*joint.parent].skeletonSpaceMatrix, world) : world;
	if (!s.gizmoDragging) {
		// 親の逆変換と表示時点の姿勢を固定し、ドラッグ中に別の候補や文書へ適用しない。
		s.gizmoParentInverse = Inverse(parent);
		const auto check = Multiply(parent, s.gizmoParentInverse);
		for (int row = 0; row < 4; ++row) for (int col = 0; col < 4; ++col)
			if (!std::isfinite(check.m[row][col]) || std::abs(check.m[row][col] - (row == col ? 1.f : 0.f)) > .001f) return;
	}
	ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
	ImGuizmo::SetRect(x, y, width, height);
	const bool changed = ImGuizmo::Manipulate(&view.m[0][0], &projection.m[0][0], operation, ImGuizmo::LOCAL, &transform.m[0][0]);
	if (!s.gizmoDragging && ImGuizmo::IsUsing()) {
		s.gizmoStartInput = s.input;
		s.gizmoStartPending = s.pendingPose;
		s.gizmoDragging = true;
	}
	if (s.gizmoDragging) s.gizmoWorld = transform;
	if (changed && s.gizmoDragging) {
		const auto local = Multiply(transform, s.gizmoParentInverse);
		Vector3 translation{local.m[3][0], local.m[3][1], local.m[3][2]};
		Vector3 candidate = translation;
		bool valid = true;
		if (s.channel != BoneChannel::Position) {
			Quaternion rotation{};
			Vector3 scale{};
			valid = DecomposeAffineMatrix(local, scale, rotation, translation);
			if (valid) {
				const bool rotating = s.channel == BoneChannel::Rotation;
				const auto rebuilt = MakeAffineMatrix(rotating ? joint.transform.scale : scale,
					rotating ? rotation : joint.transform.rotate, joint.transform.translate);
				for (int row = 0; row < 4; ++row) for (int col = 0; col < 4; ++col) {
					const float value = local.m[row][col];
					valid &= std::isfinite(value) && std::isfinite(rebuilt.m[row][col]) &&
						std::abs(rebuilt.m[row][col] - value) <= .001f * (std::max)(1.0f, std::abs(value));
				}
				candidate = rotating ? BoneScaleVector(MakeEulerFromQuaternion(rotation), kBoneDegrees) : scale;
			}
		}
		if (valid && FiniteBoneValue(candidate)) {
			s.input = candidate;
			s.pendingPose = true;
			s.playing = false;
		}
	}
	if (!ImGuizmo::IsUsing()) s.gizmoDragging = false;
}

const Skeleton* BodyAnimationEditor::PreviewSkeleton() const {
	return state_ && state_->open && state_->visible && state_->skeleton.IsValid() ? &state_->skeleton : nullptr;
}
const std::string& BodyAnimationEditor::PreviewModelPath() const {
	static const std::string empty;
	return state_ && PreviewSkeleton() ? state_->modelPath : empty;
}
void BodyAnimationEditor::GetPreviewOrbit(float& yaw, float& pitch, float& zoom) const {
	yaw = state_ ? state_->yaw : 0.4f;
	pitch = state_ ? state_->pitch : 0.12f;
	zoom = state_ ? state_->zoom : 1.0f;
}

void BodyAnimationEditor::State::DrawClip(EditorLanguage l, float attackDuration) {
	const bool sharedClock = attackDuration >= 0.f;
	auto& clip = current.asset.clip;
	StringField(Text(l, "素材の保存先・読込元", "Clip file path"), "##BoneClipFile", filePath);
	if (ImGui::Button(Text(l, "新規クリップ", "New clip"))) Request(BoneEditAction::NewClip, l);
	ImGui::SameLine();
	if (ImGui::Button(Text(l, "開く", "Open clip"))) Request(BoneEditAction::LoadClip, l);
	ImGui::SameLine();
	ImGui::BeginDisabled(pendingPose);
	if (ImGui::Button(Text(l, "保存", "Save clip"))) {
		std::error_code error;
		const auto path = StringUtility::ToPath(filePath);
		// 形式・参照先の最終検証はcodecが担当する。上書き確認のために外部パスへアクセスしない。
		const bool local = !path.empty() && !path.has_root_path() && *path.begin() == L"resources" &&
			std::find(path.begin(), path.end(), std::filesystem::path(L"..")) == path.end();
		if (filePath != savedPath && local && std::filesystem::exists(EditableResourcePath::Resolve(path), error))
			Request(BoneEditAction::ReplaceFile, l);
		else Run(BoneEditAction::ReplaceFile, l);
	}
	auto history = [&](const char* caption, std::vector<ClipRevision>& from, std::vector<ClipRevision>& to) {
		ImGui::SameLine();
		ImGui::BeginDisabled(from.empty());
		if (ImGui::Button(caption) && !from.empty()) {
			to.push_back(std::move(current));
			current = std::move(from.back());
			from.pop_back();
			Seek(time);
			status.clear();
		}
		ImGui::EndDisabled();
	};
	history(Text(l, "元に戻す", "Undo"), undo, redo);
	history(Text(l, "やり直す", "Redo"), redo, undo);
	ImGui::EndDisabled();

	std::string name = clip.name;
	if (StringField(Text(l, "クリップ名", "Clip name"), "##BoneClipName", name)) {
		if (!nameEditing) MarkEdit();
		nameEditing = true;
		clip.name = std::move(name);
	}
	if (!ImGui::IsItemActive()) nameEditing = false;
	float duration = clip.duration;
	if (ImGui::InputFloat(Text(l, "長さ（秒・Enterで確定）", "Duration (seconds, Enter to apply)"),
		&duration, 0, 0, "%.4f", ImGuiInputTextFlags_EnterReturnsTrue) && duration != clip.duration) {
		float last = 0.f;
		for (const auto& [bone, track] : clip.nodeAnimations) {
			if (!track.translate.keyframes.empty()) last = (std::max)(last, track.translate.keyframes.back().time);
			if (!track.rotate.keyframes.empty()) last = (std::max)(last, track.rotate.keyframes.back().time);
			if (!track.scale.keyframes.empty()) last = (std::max)(last, track.scale.keyframes.back().time);
		}
		if (std::isfinite(duration) && duration > 0 && duration >= last && (!pendingPose || time <= duration)) {
			MarkEdit(); clip.duration = duration; Seek(time);
		} else warning = Text(l, "長さを変更できません。最後のキーと編集中の姿勢を含む、正の秒数を入力してください。",
			"Cannot change duration. Enter a positive time that includes the last key and the pose being edited.");
	}
	ImGui::Separator();
	ImGui::BeginDisabled(pendingPose);
	if (!sharedClock) {
		if (ImGui::Button(playing ? Text(l, "停止", "Stop") : Text(l, "再生", "Play"))) {
			if (!playing && time == clip.duration) time = 0;
			playing = !playing;
		}
		ImGui::SameLine();
		float scrubTime = time;
		if (ImGui::SliderFloat(Text(l, "時刻（秒）", "Time (s)"), &scrubTime, 0.f, clip.duration, "%.4f")) Seek(scrubTime);
	}
	if (ImGui::BeginCombo(Text(l, "ボーン", "Bone"), skeleton.joints[joint].name.c_str())) {
		for (const auto& node : skeleton.joints) {
			// 同じ深さの兄弟を揃えて、モデル内の親子関係を識別できるようにする。
			int depth = 0;
			for (auto parent = node.parent; parent; parent = skeleton.joints[*parent].parent) ++depth;
			const float indent = depth * ImGui::GetFontSize() * 0.6f;
			if (depth) ImGui::Indent(indent);
			ImGui::PushID(node.index);
			if (ImGui::Selectable(node.name.empty() ? Text(l, "名前なし", "Unnamed") : node.name.c_str(), node.index == joint)) {
				joint = node.index;
				Seek(time);
			}
			ImGui::PopID();
			if (depth) ImGui::Unindent(indent);
		}
		ImGui::EndCombo();
	}
	const char* labels[]{Text(l, "ローカル位置", "Local position"), Text(l, "ローカル回転（度）", "Local rotation (degrees)"),
		Text(l, "ローカルスケール", "Local scale")};
	int selectedChannel = static_cast<int>(channel);
	if (ImGui::Combo(Text(l, "曲線", "Channel"), &selectedChannel, labels, 3)) {
		channel = static_cast<BoneChannel>(selectedChannel); Seek(time);
	}
	const auto& boneName = skeleton.joints[joint].name;
	auto track = clip.nodeAnimations.find(boneName);
	// 近くのキーを優先して正確な時刻へ移動し、空き位置では連続スクラブする。
	if (!sharedClock) {
		const ImVec2 rail = ImGui::GetCursorScreenPos();
		const float width = (std::max)(12.f, ImGui::GetContentRegionAvail().x);
		const float height = ImGui::GetFrameHeight();
		ImGui::InvisibleButton("##BoneKeyTimeline", {width, height});
		const bool scrubbing = !pendingPose && ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
		const float span = width - 10.f;
		const float left = rail.x + 5.f;
		const float mid = rail.y + height * 0.5f;
		const float mouseX = ImGui::GetIO().MousePos.x;
		float nearest = 6.f;
		float pickedTime = std::clamp((mouseX - left) / span, 0.f, 1.f) * clip.duration;
		auto* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(rail, {rail.x + width, rail.y + height}, ImGui::GetColorU32(ImGuiCol_FrameBg));
		draw->AddLine({left, mid}, {left + span, mid}, ImGui::GetColorU32(ImGuiCol_TextDisabled));
		if (track != clip.nodeAnimations.end()) WithBoneKeys(track->second, channel, [&](const auto& keys) {
			for (const auto& key : keys) {
				const float x = left + (key.time / clip.duration) * span;
				const float distance = std::abs(x - mouseX);
				if (distance < nearest) { nearest = distance; pickedTime = key.time; }
				draw->AddQuadFilled({x, mid - 4}, {x + 4, mid}, {x, mid + 4}, {x - 4, mid}, ImGui::GetColorU32(ImGuiCol_Text));
			}
		});
		if (scrubbing) Seek(pickedTime);
		const float cursorX = left + (time / clip.duration) * span;
		draw->AddLine({cursorX, rail.y}, {cursorX, rail.y + height}, IM_COL32(255, 180, 55, 255), 2.f);
	}
	char shownTime[64]{};
	snprintf(shownTime, sizeof(shownTime), "%.6g s", time);
	if (ImGui::BeginCombo(Text(l, "登録済みキー", "Recorded keys"), shownTime)) {
		if (track != clip.nodeAnimations.end()) WithBoneKeys(track->second, channel, [&](const auto& keys) {
			for (size_t i = 0; i < keys.size(); ++i) {
				if (sharedClock && keys[i].time > attackDuration) continue;
				char label[64]{};
				snprintf(label, sizeof(label), "#%zu   %.7g s", i + 1, keys[i].time);
				if (ImGui::Selectable(label, time == keys[i].time)) Seek(keys[i].time);
			}
		});
		ImGui::EndCombo();
	}
	ImGui::EndDisabled();
	Evaluate();
	Vector3 candidate = input;
	if (ImGui::DragFloat3(labels[selectedChannel], &candidate.x, channel == BoneChannel::Rotation ? 0.5f : 0.01f)) {
		if (FiniteBoneValue(candidate)) { input = candidate; pendingPose = true; playing = false; }
		else warning = Text(l, "姿勢を変更できません。各軸に有限値を入力してください。", "Cannot change this pose. Enter finite values on all axes.");
	}
	if (ImGui::Button(Text(l, "現在時刻にキーを登録・更新", "Record or update key at current time"))) Record(l);
	ImGui::SameLine();
	ImGui::BeginDisabled(!pendingPose);
	if (ImGui::Button(Text(l, "入力を戻す", "Revert pose input"))) pendingPose = false;
	ImGui::EndDisabled();
	if (pendingPose) ImGui::TextWrapped("%s", Text(l, "姿勢を試しています。キーに登録すると再生・保存できます。",
		"Previewing an edit. Record the key to play or save it."));
	// 初回のキー登録でトラックの格納先が変わり得るため、ここで再取得する。
	track = clip.nodeAnimations.find(boneName);
	if (track == clip.nodeAnimations.end()) return;
	bool eraseTrack = false;
	WithBoneKeys(track->second, channel, [&](auto& keys) {
		const auto key = std::find_if(keys.begin(), keys.end(), [&](const auto& k) { return k.time == time; });
		if (key == keys.end()) return;
		ImGui::BeginDisabled(pendingPose);
		ImGui::InputFloat(Text(l, "移動先の時刻（秒）", "New key time (s)"), &targetTime, 0, 0, "%.6f");
		if (ImGui::Button(Text(l, "キーを移動", "Move key")) && targetTime != time) {
			if (!std::isfinite(targetTime) || targetTime < 0 || targetTime > clip.duration || (sharedClock && targetTime > attackDuration) ||
				std::any_of(keys.begin(), keys.end(), [&](const auto& k) { return k.time == targetTime; })) {
				warning = sharedClock ? Text(l, "キーを移動できません。攻撃とクリップの両方に収まり、この曲線にキーがない時刻を指定してください。",
					"Cannot move the key. Choose an unused time within both the attack and the clip.") : Text(l, "キーを移動できません。クリップ内で、同じ曲線にキーがない時刻を選んでください。",
					"Cannot move this key. Choose a time inside the clip with no other key on this channel.");
			} else {
				MarkEdit();
				key->time = targetTime;
				std::sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.time < b.time; });
				Seek(targetTime);
			}
		}
		ImGui::SameLine();
		if (ImGui::Button(Text(l, "キーを削除", "Delete key"))) {
			MarkEdit();
			keys.erase(key);
			playing = false;
			eraseTrack = track->second.translate.keyframes.empty() && track->second.rotate.keyframes.empty() &&
				track->second.scale.keyframes.empty();
		}
		ImGui::EndDisabled();
	});
	if (eraseTrack) clip.nodeAnimations.erase(track);
}

void BodyAnimationEditor::State::DrawSkeleton(EditorLanguage l) {
	if (!ImGui::CollapsingHeader(Text(l, "骨格図", "Skeleton diagram"), ImGuiTreeNodeFlags_DefaultOpen)) return;
	const ImVec2 origin = ImGui::GetCursorScreenPos();
	const ImVec2 size((std::max)(20.f, ImGui::GetContentRegionAvail().x), 180.f);
	ImGui::InvisibleButton("##BodySkeletonDiagram", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
	const auto& io = ImGui::GetIO();
	if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Right)) {
		yaw += io.MouseDelta.x * 0.015f;
		pitch = std::clamp(pitch + io.MouseDelta.y * 0.015f, -1.5f, 1.5f);
	}
	if (ImGui::IsItemHovered() && io.MouseWheel != 0)
		zoom = std::clamp(zoom * std::pow(1.15f, io.MouseWheel), 0.25f, 8.f);
	const bool select = !pendingPose && ImGui::IsItemClicked(ImGuiMouseButton_Left);
	const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
	auto projected = [&](const Joint& j) {
		const float* p = j.skeletonSpaceMatrix.m[3];
		return ImVec2(p[0]*cy - p[2]*sy, -(p[1]*cp - (p[0]*sy + p[2]*cy)*sp));
	};
	ImVec2 lo = projected(skeleton.joints[skeleton.root]), hi = lo;
	for (const auto& node : skeleton.joints) {
		const auto p = projected(node);
		lo.x = (std::min)(lo.x, p.x); hi.x = (std::max)(hi.x, p.x);
		lo.y = (std::min)(lo.y, p.y); hi.y = (std::max)(hi.y, p.y);
	}
	const float scale = zoom * (std::min)((size.x - 16.f) / (std::max)(0.001f, hi.x - lo.x),
		(size.y - 16.f) / (std::max)(0.001f, hi.y - lo.y));
	auto screen = [&](const Joint& j) {
		const auto p = projected(j);
		return ImVec2(origin.x + size.x * 0.5f + (p.x - (lo.x + hi.x)*0.5f)*scale,
			origin.y + size.y * 0.5f + (p.y - (lo.y + hi.y)*0.5f)*scale);
	};
	auto* draw = ImGui::GetWindowDrawList();
	const ImVec2 end(origin.x + size.x, origin.y + size.y);
	draw->PushClipRect(origin, end, true);
	draw->AddRectFilled(origin, end, ImGui::GetColorU32(ImGuiCol_FrameBg));
	float nearest = 64.f;
	int picked = joint;
	for (const auto& node : skeleton.joints) {
		const auto p = screen(node);
		if (node.parent) draw->AddLine(screen(skeleton.joints[*node.parent]), p, ImGui::GetColorU32(ImGuiCol_TextDisabled));
		draw->AddCircleFilled(p, 2.f, ImGui::GetColorU32(ImGuiCol_Text));
		const float dx = p.x - io.MousePos.x, dy = p.y - io.MousePos.y;
		if (select && dx*dx + dy*dy < nearest) { nearest = dx*dx + dy*dy; picked = node.index; }
	}
	if (picked != joint) { joint = picked; Seek(time); }
	draw->AddCircle(screen(skeleton.joints[joint]), 5.f, IM_COL32(255, 180, 55, 255), 16, 2.f);
	draw->PopClipRect();
	ImGui::TextDisabled("%s", Text(l, "点を選択・右ドラッグで回転・ホイールで拡縮", "Select a joint, right-drag to orbit, scroll to zoom"));
}

void BodyAnimationEditor::State::DrawDialogs(EditorLanguage l) {
	const char* confirm = Text(l, "確認###BoneActionConfirm", "Confirm###BoneActionConfirm");
	if (requestConfirm) { ImGui::OpenPopup(confirm); requestConfirm = false; }
	if (ImGui::BeginPopupModal(confirm, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		if (action == BoneEditAction::ReplaceFile)
			ImGui::TextWrapped("%s\n%s", Text(l, "指定先のボーン素材を上書きしますか？", "Overwrite the bone clip at this path?"), filePath.c_str());
		else ImGui::TextWrapped("%s", Text(l, "未保存の変更を破棄して続けますか？", "Discard unsaved changes and continue?"));
		if (ImGui::Button(Text(l, "続ける", "Continue"))) {
			ImGui::CloseCurrentPopup();
			Run(action, l);
			action = BoneEditAction::None;
		}
		ImGui::SameLine();
		if (ImGui::Button(Text(l, "キャンセル", "Cancel"))) { action = BoneEditAction::None; ImGui::CloseCurrentPopup(); }
		ImGui::EndPopup();
	}
	const char* failure = Text(l, "操作できません###BoneActionWarning", "Action unavailable###BoneActionWarning");
	if (!warning.empty() && !ImGui::IsPopupOpen(failure)) ImGui::OpenPopup(failure);
	if (ImGui::BeginPopupModal(failure, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::TextWrapped("%s", warning.c_str());
		if (ImGui::Button(Text(l, "閉じる", "Close"))) { warning.clear(); ImGui::CloseCurrentPopup(); }
		ImGui::EndPopup();
	}
}

void BodyAnimationEditor::Draw(EditorLanguage l, const std::vector<std::string>& modelPaths, bool editable,
	const std::function<void()>& drawMesh) {
	if (integrated_ || !state_ || !state_->open) return;
	auto& s = *state_;
	s.visible = false;
	if (s.focus) {
		ImGui::SetNextWindowFocus();
		if (editable && !s.switchModelOnOpen && s.modelPath.empty() && !s.nextModel.empty()) {
			s.SetModel(s.nextModel, l, false);
			s.nextModel.clear();
		}
		s.focus = false;
	}
	ImGui::SetNextWindowSize({680, 680}, ImGuiCond_FirstUseEver);
	bool keep = true;
	const bool content = ImGui::Begin(Text(l, "本体ボーンアニメーション###BodyBoneAuthoring", "Body bone animation###BodyBoneAuthoring"),
		&keep, s.Dirty() ? ImGuiWindowFlags_UnsavedDocument : ImGuiWindowFlags_None);
	if (!keep) s.Request(BoneEditAction::Close, l);
	if (!content || !editable) s.playing = false;
	if (content && s.open) {
		if (editable) {
			if (s.switchModelOnOpen) {
				s.switchModelOnOpen = false;
				s.Request(BoneEditAction::ChangeModel, l);
			}
			if (s.registeredClipQueued) {
				s.registeredClipQueued = false;
				s.Request(BoneEditAction::OpenRegisteredClip, l);
			}
			if (ImGui::BeginCombo(Text(l, "骨付きモデル", "Skinned model"),
				s.modelPath.empty() ? Text(l, "モデルを選択", "Choose model") : s.modelPath.c_str())) {
				for (const auto& path : modelPaths)
					if (ImGui::Selectable(path.c_str(), s.modelPath == path) && s.modelPath != path) {
						s.nextModel = path; s.Request(BoneEditAction::ChangeModel, l);
					}
				ImGui::EndCombo();
			}
			if (s.skeleton.IsValid()) {
				if (s.playing) {
					const float delta = ImGui::GetIO().DeltaTime;
					if (std::isfinite(delta) && delta > 0.f)
						s.time = static_cast<float>(std::fmod(static_cast<double>(s.time) + delta, s.current.asset.clip.duration));
					s.targetTime = s.time;
				}
				s.DrawClip(l);
				s.Evaluate();
				s.visible = true;
				if (drawMesh) drawMesh();
				s.DrawSkeleton(l);
			} else ImGui::TextWrapped("%s", Text(l, "ボーンを持つモデルを選ぶと、クリップと姿勢を編集できます。",
				"Choose a skinned model to edit a clip and its poses."));
			if (!s.status.empty()) ImGui::TextWrapped("%s", s.status.c_str());
		} else ImGui::TextWrapped("%s", Text(l, "編集するにはPlayを終了してください。下書きは保持されています。",
			"Stop Play to edit the clip. Your draft is retained."));
	}
	s.DrawDialogs(l);
	if (std::exchange(s.savedThisFrame, false)) ++savedRevision_;
	ImGui::End();
}
} // namespace PlayerCombatEditor
