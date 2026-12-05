// 役割: 選択Attackの姿勢・命中区間・限定移動をEditor専用コピーへ評価する。
// Session/Runtime/GPUを所有せず、原本・Undo・保存へ一時姿勢を書き戻さない。
#pragma once
#include "PlayerCombatEditor.h"
#include "../math/Matrix4x4.h"
#include "../scene/SceneAttackHitGeometryEvaluator.h"
#include <optional>
#include <memory>
#include <array>
#include <utility>

class PlayerCombatPreview final {
public:
	// Editor専用の値型。target/distanceはworld単位、yaw/pitchはrad。Assetへ保存しない。
	// GPU/Document参照や保存対象のCamera Componentを持たない。
	struct ViewState { Vector3 target{}; float distance = 5, yaw = .65f, pitch = .25f; bool initialized = false; };
	enum class Fit { None, All, Selected };
	struct EditVolume {
		bool valid = false, active = false;
		std::string shape;
		Vector3 offset{}, halfSize{};
		float radius = 0;
		Matrix4x4 world{};
		std::optional<SceneAttackHitGeometryEvaluator::SpearSphere> spearSphere;
		Quaternion rotation{0,0,0,1}; // 元のworldで求める中心と独立したBoxのローカル軸。
	};
	// 区間外の見本は描画専用。実際のColliderの有効状態を変えずに表示する。
	struct InactiveOutline { uint64_t entityId; bool selected; EditVolume volume; size_t window = 0; bool impactReference = false; };
	// 描画フレームのOBBと区間を一緒に返す。複数区間が同じEntityを使う場合も識別できる。
	struct PickBox { size_t window; Vector3 center; std::array<Vector3, 3> axes; Vector3 halfSize; bool ellipsoid = false; };
	struct ViewRequest {
		// 描画要求は結果にもコピーされるため、編集セッションへのポインタを保持しない。
		std::shared_ptr<const Skeleton> bodyPose;
		bool enabled = false;
		PlayerCombatEditor::DocumentToken token;
		uint64_t serial = 0, cameraSerial = 0, candidateSerial = 0;
		float time = 0;
		uint64_t bodyActor = 0;
		uint64_t pickWeapon = 0;
		bool pickBody = false;
		uint64_t bodyAssetRevision = 0;
		std::string bodyClip;
		ViewState state;
		Fit fit = Fit::None;
		EditVolume volume;
		bool showAllHitVolumes = false;
		bool spearDamagePreview = false;
		std::vector<InactiveOutline> inactiveOutlines;
		std::vector<std::pair<uint64_t, size_t>> activeWindows;
		// 表示・フィットの絞り込み。武器IDは評価済み文書のもの。両方指定時は選択判定を優先。
		uint64_t soloWeapon = 0;
		bool soloHit = false;
	};
	struct ViewResult {
		ViewRequest request;
		bool valid = false;
		ViewState state;
		Matrix4x4 view{}, projection{};
		uint32_t width = 0, height = 0;
		std::vector<PickBox> boxes;
		std::shared_ptr<const Skeleton> pickSkeleton;
		std::string pickBodyModel;
		Matrix4x4 pickBodyWorld{};
		PickBox pickWeapon{};
		bool hasPickWeapon = false;
	};
	struct Issue { std::string japanese, english, detail; };
	struct Window {
		uint64_t entityId = 0;
		std::string name;
		float start = 0, end = 0;
		bool active = false, visible = false, outside = false;
		Issue geometryIssue; // 新キーだけの不正ではPreview全体を終了しない。
		Vector3 baseOffset{}, baseHalfSize{};
		float baseRadius = 0;
		Quaternion baseRotation{0,0,0,1};
	};
	// 秒単位の絶対時刻。失敗時は表示コピーを無効化し、原本は常に不変。
	// Hit Window対象へキー付きActive Trackも書き込むClipは、実行時と優先順が異なるため拒否する。
	bool RebuildAndSample(const SceneDocument& source, const PlayerCombatEditor::Subject& subject, float time);
	void Clear();
	// 非activeな選択Windowも独立評価。表示Documentの有効Windowを上書きしない。
	bool GetEditVolume(size_t window, float time, EditVolume& volume) const;
	bool HasSpearSphere() const { return spearFrame_.has_value(); }
	// Render呼出し中だけ借用可能。次の評価/Clearを越えて保持しない。
	const SceneDocument* GetDocument() const { return display_.get(); }
	const Issue& GetIssue() const { return issue_; }
	const Issue& GetMotionIssue() const { return motionIssue_; }
	const SceneAttackDefinition& GetAttack() const { return attack_; }
	const std::vector<Window>& GetWindows() const { return windows_; }
	const std::string& GetClipName() const { return clipName_; }
	uint64_t GetRootId() const { return rootId_; }
	float GetDuration() const { return duration_; }
	bool HasActor() const { return hasActor_; }
	bool UsesAnimationFallback() const { return animationFallback_; }
private:
	// プレビューの壁なし到達位置と基準床。攻撃者の回転後ではなく発射Clipから求める。
	struct SpearFrame { Vector3 origin, direction; };
	std::optional<SpearFrame> spearFrame_;
	std::unique_ptr<SceneDocument> display_;
	Issue issue_, motionIssue_;
	SceneAttackDefinition attack_;
	std::vector<Window> windows_;
	std::string clipName_;
	uint64_t rootId_ = 0;
	float duration_ = 0;
	bool hasActor_ = false, animationFallback_ = false;
};
