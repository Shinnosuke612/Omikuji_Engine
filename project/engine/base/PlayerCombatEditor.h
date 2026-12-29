// 役割: Playerの攻撃・被弾設定を値コピーで解決・表示・検証するEditor専用の入口。
// DocumentやSessionを所有せず、要求にEntity/Componentへのポインタを保持しない。
#pragma once
#include "EditorLocalization.h"
#include "../scene/SceneDocument.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct Skeleton;

namespace PlayerCombatEditor {
// 編集中の外部ボーン素材とUndoを画面が所有する。Scene/Prefabや共有Modelを書き換えない。
class BodyAnimationEditor {
public:
	BodyAnimationEditor();
	~BodyAnimationEditor();
	// Animatorから対象指定で開く場合だけ、既存の下書きにモデル切替を要求する。
	void Open(const std::string& initialModelPath, bool switchToModel = false);
	// Animator登録行の借用データをコピーし、次の描画で未保存確認と対象の検証を行う。
	void OpenClip(const std::string& modelPath, const std::string& filePath);
	// 同じ下書きをPlayer画面へ渡し、再生時刻は攻撃タイムラインが所有する。
	void EnterIntegrated(const std::string& model, const std::vector<std::string>& registered,
		const std::string& assignedClip, EditorLanguage language);
	void DrawIntegrated(EditorLanguage language, const std::string& model, const std::vector<std::string>& registered,
		float& playhead, float duration, bool& playing);
	bool DrawBoneTimeline(EditorLanguage language, const std::string& model, float& playhead, float duration, bool& playing, bool canSelect);
	std::shared_ptr<const Skeleton> SampleIntegrated(const std::string& model, float time);
	bool HasPendingIntegratedPose() const;
	bool SelectIntegratedJoint(const std::string& model, const std::string& name, float time);
	bool IsIntegratedJointSelected(const std::string& name) const;
	// 描画済み姿勢を使って既存の入力候補だけを更新する。素材への反映はRecordの責務。
	void DrawIntegratedGizmo(const std::string& model, const Skeleton& pose, const Matrix4x4& world, const Matrix4x4& view,
		const Matrix4x4& projection, float x, float y, float width, float height, float time);
	void CancelIntegratedGizmo();
	void StepKey(bool previous, float& playhead, float duration);
	void Draw(EditorLanguage language, const std::vector<std::string>& modelPaths, bool editable,
		const std::function<void()>& drawMesh = {});
	// 直近に表示したプレビューの評価結果を次回Drawまで貸し出す。非表示時はnullptr。
	const Skeleton* PreviewSkeleton() const;
	const std::string& PreviewModelPath() const;
	uint64_t SavedRevision() const { return savedRevision_; }
	// 骨格図とモデル表示で共有する視点。角度はラジアン、倍率は1より大きければ拡大。
	void GetPreviewOrbit(float& yaw, float& pitch, float& zoom) const;
private:
	struct State;
	std::unique_ptr<State> state_;
	uint64_t savedRevision_ = 0;
	bool integrated_ = false;
};
enum class IssueCode {
	None, Stale, Locked, Playing, Missing, Ambiguous, Competing,
	Legacy, UnknownAction, Disabled, ReceiverElsewhere, ReceiverMissing,
	BodyMissing, FrozenAxes, HealthMissing, InvalidTime, InvalidDistance,
	InvalidReaction, InvalidState, InvalidTarget, InvalidChoice, AddFailed, InvalidSpinMovement, AttackWindowOutOfRange, InvalidPoseValue, InvalidCombo, InvalidSoftLockRange, InvalidSpearSphereAxis, InvalidSwingAudioTime, InvalidCameraShake, InvalidWeaponBreakTime
};
struct Issue { IssueCode code = IssueCode::None; std::string detail; size_t hitWindowNumber = 0, hitKeyNumber = 0; };

struct DocumentToken {
	bool prefab = false;
	std::string key;
	uint64_t epoch = 0, generation = 0, revision = 0;
};
struct Subject {
	uint64_t actorId = 0, entityId = 0, componentId = 0;
	std::string componentType, attackName;
};
// 武器用の二要求も値だけを返す。Session切替・保存・反映はUI coordinatorが担当する。
enum class Operation { None, EditAttack, EditReaction, AddReaction, Inspect, OpenPrefab, ReturnToActor, PreviewAttack, EditSpinMovement,
	EditWeaponPrefab, BindWeaponPrefab, EditCombo };
enum Field : uint64_t {
	Windup = 1ull << 0, ActiveTime = 1ull << 1, Recovery = 1ull << 2,
	Forward = 1ull << 3, Side = 1ull << 4, Easing = 1ull << 5,
	Facing = 1ull << 6, FacingTarget = 1ull << 7, Angle = 1ull << 8,
	Enabled = 1ull << 9, Multiplier = 1ull << 10, Duration = 1ull << 11,
	Trigger = 1ull << 12, MinimumPoise = 1ull << 13, PoiseStat = 1ull << 14,
	PoiseDelay = 1ull << 15, State = 1ull << 16, SpinMoveSpeed = 1ull << 17, BodyAnimation = 1ull << 18,
	SoftLockEnabled = 1ull << 19, SoftLockDistance = 1ull << 20, SoftLockMaxAngle = 1ull << 21, SphereAxisScale = 1ull << 22,
	SwingAudio = 1ull << 23, HitAudio = 1ull << 24, CameraShake = 1ull << 25, WeaponBreakTiming = 1ull << 26
};
struct AttackValues {
	float windup = 0, activeTime = 0, recovery = 0, forward = 0, side = 0, angle = 0;
	std::string easing, facing, targetName;
	uint64_t targetId = 0;
	std::string bodyAnimation;
	bool softLockEnabled = false;
	float softLockDistance = 0.0f, softLockMaxAngleDegrees = 0.0f; // ワールド距離、基準方向から片側の角度（度）。
	Vector3 sphereAxisScale{1.0f, 1.0f, 1.0f};
	std::string swingAudioClipPath;
	float swingAudioTime = 0.0f;
	std::string hitAudioClipPath;
	std::optional<SceneAttackCameraShakeSettings> cameraShake;
	SceneWeaponBreakMode weaponBreakMode = SceneWeaponBreakMode::OnHit;
	float weaponBreakTime = 0.0f;
};
struct ReactionValues {
	bool enabled = false;
	float multiplier = 0, duration = 0, minimumPoise = 0, poiseDelay = 0;
	std::string trigger, poiseStat, state;
};
// 倍率は0〜1。State名はAttack名と別に保持し、既存Float parameterだけを更新する。
struct SpinMovementValues { std::string stateName; float multiplier = 0; };
struct SpinMovementModel { Subject subject; SpinMovementValues values; Issue issue; bool editable = false; };
enum class ComboChange { NormalInput, NormalTarget, Append, Replace, Remove };
struct ComboEdit {
	ComboChange change = ComboChange::NormalTarget;
	std::string sourceState;
	size_t row = 0;
	SceneComboBranch values;
};
// 条件行の下書きは画面が所有し、発動元または原本文書の版が変わると破棄する。
struct ComboEditorSelection {
	std::string sourceState, draftState;
	DocumentToken draftToken;
	bool editingRow = false;
	size_t row = 0;
	SceneComboBranch draft;
};
struct Request {
	DocumentToken token;
	Subject subject;
	Operation operation = Operation::None;
	uint64_t fields = 0, serial = 0;
	AttackValues attack;
	ReactionValues reaction;
	SpinMovementValues spinMovement;
	ComboEdit combo;
	bool preserveHitWindowBounds = false; // 統合攻撃編集の時間短縮時だけ適用。
	bool shiftHitTimesWithWindup = false;
};
struct EntityChoice { uint64_t id = 0; std::string name; };
struct AttackModel {
	Subject subject;
	AttackValues values;
	std::string ownerName, animation, sourcePrefab;
	std::vector<std::string> sourceStates;
	std::vector<EntityChoice> targets;
	Issue issue;
	bool editable = false;
};
struct ReactionModel {
	Subject subject;
	ReactionValues values;
	std::vector<std::string> states;
	std::vector<Issue> issues;
	bool exists = false, editable = false, canAdd = false;
};
struct ActorModel {
	uint64_t id = 0;
	std::string name;
	std::vector<AttackModel> attacks;
	std::vector<Issue> issues;
	std::vector<EntityChoice> hurtBoxes, receivers;
	ReactionModel reaction;
	std::vector<SpinMovementModel> spinMovements;
};
// ImGuiManagerがDocument/Entityごとに保持する表示選択。保存データやUndoへは含めない。
struct Selection { bool initialized = false; uint64_t attackOwner = 0; std::string attackName; };

// 参照解決は読取のみ。曖昧な名前を先頭一致で編集先に採用しない。
ActorModel ResolveActor(const SceneDocument& document, uint64_t actorId);
AttackModel ResolveAttack(const SceneDocument& document, uint64_t entityId, const std::string& name);
ReactionModel ResolveReaction(const SceneDocument& document, uint64_t entityId);
std::string DescribeIssue(const Issue& issue, EditorLanguage language);

// 呼出元のID階層の内側で描画し、値型要求だけを返す。原本/選択Entity/Undoは変更しない。
std::vector<Request> DrawActor(const ActorModel& model, Selection& selection,
	EditorLanguage language, bool editable, const std::function<void(const AttackModel*)>& drawCombo);
// attackで対象を絞り、fixedStateがあれば発動元を指定する。どちらも描画中だけ参照する。
// 変更要求は値だけ。描画中は原本を変更せず、呼出側がSession/Undoを管理する。
Request DrawComboFields(const SceneDocument& document, const DocumentToken& token, uint64_t actorId,
	const AttackModel* attack, const std::string* fixedState, ComboEditorSelection& selection, EditorLanguage language, bool editable);
Request DrawAttackFields(const AttackModel& model, EditorLanguage language, bool editable, bool* shiftHitTimes = nullptr);
// 表示開始の値型要求だけを返す。時計/コピー/Sessionの操作はcallerへ渡す。
Request DrawPreviewAction(const AttackModel& model, EditorLanguage language, bool editable);
Request DrawReactionFields(const ReactionModel& model, EditorLanguage language, bool editable, bool showEnabled = true);
void DrawReference(EditorLanguage language);

// 全検証後に指定fieldのみ更新。失敗時は不変。MarkDirty/Undo/Reloadは呼出元の責務。
// 追加/Inspector移動/Asset操作は対象外で、ImGuiManagerが既存Session経由で実行する。
bool ValidateAndApplyValueEdit(SceneDocument& document, const DocumentToken& current,
	const Request& request, bool editingAllowed, bool& changed, Issue& issue);
bool Matches(const DocumentToken& a, const DocumentToken& b);

enum HitBoxField : unsigned { HitOffset = 1, HitSize = 2, HitTime = 4, HitKeys = 8 };
struct HitBoxValues {
	Vector3 offset{}, halfSize{};
	float radius = 0, start = 0, end = 0;
	Quaternion rotation{0,0,0,1}; // Boxキーのローカル軸。基準ColliderのTransformには書き込まない。
};
// Window indexはtokenのrevision内だけ有効。保存用IDやComponent pointerではない。
struct HitBoxSelection {
	DocumentToken token; Subject subject; size_t window = 0;
	uint64_t entity = 0, collider = 0, hitBox = 0; std::string shape;
};
struct HitBoxEditRequest { HitBoxSelection selection; HitBoxValues values; unsigned fields = 0; SceneAttackHitGeometryTrack track; };
struct HitBoxEditModel {
	HitBoxSelection selection; HitBoxValues values; float duration = 0;
	bool valid = false, geometry = false; std::vector<std::string> shared;
	std::string japanese, english;
	SceneAttackHitGeometryTrack track;
};
// 読取解決と全検証。候補も原本も同じ規則を使い、失敗時は変更しない。
HitBoxEditModel ResolveHitBox(const SceneDocument& document, const DocumentToken& token,
	const Subject& subject, size_t window);
bool ValidateHitBoxEdit(const SceneDocument& document, const DocumentToken& current,
	const HitBoxEditRequest& request, bool editable, HitBoxEditModel& model);
// Validate成功後、指定field（選択Windowのキー配列を含む）だけ反映。Dirty/Undo/Saveはcaller所有。
bool WriteHitBoxFields(SceneDocument& document, const HitBoxEditRequest& request);
}
