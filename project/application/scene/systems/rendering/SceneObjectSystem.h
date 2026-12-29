// 役割: SceneEntityに対応するModel/Spriteの実行時オブジェクトを所有・同期する。
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>

#include "../../SceneRuntimeObjectBinding.h"
#include "../../SceneSpawnPresentation.h"
#include "../../../../engine/collision/OBBCollider.h"
#include "../../../../engine/collision/SphereCollider.h"
#include "../../../../engine/math/Vector4.h"
#include "../../../../engine/math/Matrix4x4.h"
#include "../../../../engine/2d/SpriteCommon.h"
#include "../../../../engine/physics/PhysicsBody.h"
#include "../../../../engine/scene/SceneRuntimePreparation.h"

class SceneReplayHistorySystem;
struct SceneReplayFrame;
struct SceneReplayFramingBasis;
struct SceneWeaponSwapAfterimageSettings;
class Camera;
class Object3d;
class Model;
class SceneDocument;
class SceneRenderTarget;
struct SceneEntity;
struct SceneComponent;
class ScenePhysicsSystem;
class SceneAttackRunnerSystem;
class Sprite;
namespace ModelFracture { struct Asset; }

// Scene由来のObject3dとSpriteを一意に所有する。
// BuildBindingsが返すポインタは次のSyncModelsまたはFinalizeまでだけ有効。
class SceneObjectSystem {
public:
	struct ModelRuntime {
		std::unique_ptr<Object3d> object;
		std::string modelPath;
		std::string materialOverrideSignature;
		bool hasRenderer = false;
		bool animatorInitialized = false;
		bool hasAnimator = false;
		bool animatorAutoPlayAllowed = false;
		bool animatorPlayOnStart = true;
		bool animatorLoop = true;
		float animatorSpeed = 1.0f;
		int animatorDefaultClip = 0;
		std::vector<std::string> animatorBoneClipPaths;
		float animatorTransitionDuration = 0.2f;
		std::string animatorBlendCurve = "SmoothStep";
		OBBCollider boxCollider;
		SphereCollider sphereCollider;
		Collider* collider = nullptr;
		bool hasCollider = false;
		Vector4 colliderDebugColor = { 0.2f, 0.95f, 0.7f, 1.0f };
		bool colliderDebugVisible = true;
		std::string colliderDebugDrawMode = "Wireframe";
		uint32_t colliderDebugSegments = 16;
		PhysicsBody physicsBody;
		bool hasPhysicsBody = false;
		uint64_t spawnActivationSerial = 0;
		uint64_t replayIncarnation = 0;
		bool replayActive = false;
	};

	SceneObjectSystem();
	~SceneObjectSystem();
	void BeginPreparedModels(Camera& camera) noexcept;
	// 全素材/全局所Object後だけ。元順の設定→全親設定→親優先worldを一単位ずつ確定する。
	RuntimePrepareStep StepPreparedModelBindings(SceneDocument&, ScenePhysicsSystem&,
		const SceneRuntimePrepareBudget&, std::string& diagnostic);
	// 一単位だけ進め、公開済み依存の個体を選ぶ。素材完了前だけWaitingForAssetsを許す。
	RuntimePrepareStep StepPreparedModels(const SceneDocument&, ScenePhysicsSystem&,
		const SceneRuntimePrepareBudget&, std::string& diagnostic);
	RuntimePrepareStep StepPreparedSprites(const SceneDocument&, const SceneRuntimePrepareBudget&,
		std::string& diagnostic);
	// Editでは保持する候補をIDと資源署名で照合し、完成個体だけ既存描画mapへ入れる。
	void SyncProgressiveEditValues(const SceneDocument&);
	bool HasProgressiveEditObject(const SceneDocument&, uint64_t, bool sprite) const;
	// 静的Meshの公開ごとに件数を消費し、同一Updateの残り資源枠と期限内だけ同じ建物を継続する。
	RuntimePrepareStep StepProgressiveEditObjects(const SceneDocument&, Camera&, SceneRuntimePrepareBudget&, bool firstFramePresented,
		std::string& diagnostic);

	void SyncModels(
		SceneDocument* document,
		ScenePhysicsSystem& physicsSystem,
		float deltaTime,
		bool allowAnimatorAutoPlay,
		bool editing,
		const SceneAttackRunnerSystem* attacks = nullptr
	);
	void SyncSprites(const SceneDocument* document);
	// Runtime姿勢/再生状態を保持し、初回モデルだけ時刻0を準備する。Animation時計は進めない。
	void SyncModelsForTransition(SceneDocument* document, ScenePhysicsSystem& physicsSystem);
	// このインスタンスの背景描画群だけを検査する。未着手はfalseと空の診断、失敗は理由付き。
	bool IsVisualBackgroundReady(const SceneDocument& document, std::string& diagnostic) const;
	// 環境反射を適用する間だけ借用する。物理・戦闘・通常のEntity検索には渡さない。
	const std::vector<SceneRuntimeObjectBinding>& VisualBackgroundRenderBindings() const;
	// Agent・Physics・Environmentへ渡す非所有参照を、Object同期直後に再構築する。
	// 変更対象と子のlocal/worldだけ同期。Animation/Asset/Physics/Pool世代は進めない。
	void RefreshTransforms(const SceneDocument& document, const std::vector<uint64_t>& changedTargets);
	// 着地直後の既存Playerと武器枝だけを、時計やBindingを更新せず再評価する。
	void RefreshSwordLandingPose(const SceneDocument& document, uint64_t owner, uint64_t weapon,
		const SceneAttackRunnerSystem& attacks);
	void BuildBindings(
		SceneDocument& document,
		std::vector<SceneRuntimeObjectBinding>& bindings
	);

	// Updateごとに観測し、採取周期の間の再有効化/Pool再利用も別対象として扱う。
	void ObserveReplaySubjects(const SceneDocument& document);
	void ResetReplayEntity(uint64_t id);
	bool EstimateReplayFrameBytes(const SceneDocument& document, uint64_t& out, uint64_t originOwner = 0) const;
	bool CaptureReplaySubjects(const SceneDocument& document, SceneReplayHistorySystem& history, SceneReplayFrame& frame) const;
    // 現在の表示姿勢の対象+モデル子だけ。CPU boundsを返し、Asset読込/Animation更新なし。
    bool TryGetReplayFraming(const SceneDocument&, uint64_t owner, SceneReplayFramingBasis& out) const;
	// 最終姿勢同期後、通常PostDrawの完了を経たUpdateで一度呼ぶ。実秒は持替倍率を掛けない。
	void UpdateWeaponSwapAfterimages(const SceneDocument&, const SceneWeaponSwapAfterimageSettings& settings,
		uint64_t sceneInstance, uint64_t swapSerial, float realDelta, bool hitStopped, const Camera& camera,
		uint64_t playerRoot, const std::unordered_set<uint64_t>& liveEnemyRoots, uint64_t skipEntityId, bool hidePlayerModel);
	// 照明を設定済みの通常主HDRと主深度にだけ提出。renderSerialごとに一回。
	// progressは主画面と共有する確定済みの入り進行度。残像の採取設定は更新しない。
	void DrawWeaponSwapAfterimages(const SceneDocument&, const Camera& camera, uint64_t renderSerial,
		uint64_t skipEntityId, bool hidePlayerModel, float progress);
	void ClearWeaponSwapAfterimages();
	void ResetWeaponSwapAfterimageActor(uint64_t entityId);
	// 公開済み原本の派生形状を、戦闘開始前・前Draw完了後に検証／準備する。
	bool PrepareModelFractureFile(const std::string& fracturePath, const std::string& sourceModelKey,
		Camera&, std::string& diagnostic);
	bool PrepareModelFracture(const std::string& assetKey, const ModelFracture::Asset&, const std::string& sourceModelKey,
		Camera&, std::string& diagnostic);
	// 確定姿勢同期直後と元表示を隠す直前に一回。衝撃はWorld値。速度の上書きは試写専用。
	bool SpawnModelFracture(const std::string& assetKey, const Object3d& source, uint64_t eventSerial,
		const Vector3& impactPosition, const Vector3& impactDirection, const Matrix4x4* objectWorldAtContact = nullptr,
		std::optional<float> previewInitialSpeedScale = std::nullopt);
	// 前フレーム完了後、発火より先に一更新一回。停止中は0秒。
	void AdvanceModelFractures(float combatDeltaSeconds);
	// 主HDRまたは試写の既存照明で一回。ビューの定数を同一提出内で上書きしない。
	void DrawModelFractures(Camera&) const;
	// Update境界専用。既存の破片を消し、releasePreparedなら派生形状も回収する。
	void ClearModelFractures(bool releasePrepared = false);
	void ApplyRenderCamera(Camera* camera);
	// 値を保持し、各viewの描画定数を作る直前にID/世代から再解決する。
	void SetSpawnPresentationFrame(SceneSpawnFrame frame);
	void PrepareModelDraw() const;
	// 主ターゲットとビュー行列は呼出中だけ借用する。trueなら後続描画の照明を再バインドする。
	bool DrawModels(
		const SceneDocument& document,
		uint64_t skipEntityId,
		bool hidePlayerModel,
		const std::unordered_map<uint64_t, float>& modelVisibility,
		SceneRenderTarget* mainTarget = nullptr,
		const std::function<bool(const SceneEntity&)>& isOutlineTarget = {},
		const Matrix4x4* view = nullptr,
		const std::function<void()>& restoreLighting = {}
	) const;
	void DrawSprites(
		const SceneDocument& document,
		uint64_t skipEntityId
	) const;
	void CollectShadowCasters(
		const SceneDocument& document,
		bool hidePlayerModel,
		std::vector<Object3d*>& shadowCasters
	) const;
	// SyncSpritesの資源を借用して新UIを一要素描く。所有/Authoring値は変更しない。
	// editorViewはUI編集RTへの要求だけtrue。textureを複製せず描画定数の寿命を分ける。
	// hudQuadsには表示用Spriteが準備済みで、色が透明でない場合だけ矩形を追記する。
	void DrawUISprite(uint64_t entityId, const Matrix4x4& unitQuadToClip,
		const Vector4& color, SpriteCommon::OutputTarget target, bool editorView = false,
		std::vector<Matrix4x4>* hudQuads = nullptr) const;

	Object3d* FindObject(uint64_t entityId) const;
	Object3d* FindObjectByName(
		const SceneDocument* document,
		const char* name
	) const;
	ModelRuntime* FindModelRuntime(uint64_t entityId);
	const ModelRuntime* FindModelRuntime(uint64_t entityId) const;
	const ModelRuntime* FindDebugColliderRuntime(uint64_t entityId) const;
	// 現在再生中の姿勢を継続。攻撃対象だけLoopをruntime上で解除する。
	void BeginDeathContinuation(const std::unordered_set<uint64_t>& participants,
		const std::unordered_set<uint64_t>& attackTargets);
	void ClearDeathContinuation();
	void ResetDeathContinuationEntity(uint64_t entityId);
	void Finalize();

private:
	struct FractureState;
	std::unique_ptr<FractureState> fractures_;
	struct AfterimageState;
	std::unique_ptr<AfterimageState> afterimages_;
	struct VisualBackground;
	VisualBackground* ResolveVisualBackground(const SceneDocument& document);
	void SyncVisualBackground(const SceneDocument& document, ScenePhysicsSystem& physics);
	void FinishVisualBackground(VisualBackground& background);
	std::unique_ptr<VisualBackground> visualBackground_;
	// 通常同期とPrepared確定で共有する個体設定。作成/モデル読込を担当しない。
	void SyncModelSettings(SceneDocument*, const SceneEntity&, ModelRuntime&, ScenePhysicsSystem&,
		bool allowAnimatorAutoPlay, bool editing, bool advanceAnimation,
		std::unordered_set<uint64_t>& initialAnimationPoseIds);
	void SyncColliderSettings(const SceneEntity&, ModelRuntime&, const Matrix4x4* world = nullptr);
	void SyncModelPhysics(const SceneEntity&, ModelRuntime&, ScenePhysicsSystem&, bool editing);
	void SyncModelsInternal(
		SceneDocument* document,
		ScenePhysicsSystem& physicsSystem,
		float deltaTime,
		bool allowAnimatorAutoPlay,
		bool editing,
		bool advanceAnimation,
		const SceneAttackRunnerSystem* attacks = nullptr,
		VisualBackground* measuredBackground = nullptr
	);
	struct SpriteRuntime {
		std::unique_ptr<Sprite> sprite;
		std::string texturePath;
	};

	void SyncProgressiveEditMeshValues(const SceneDocument&, const SceneEntity&, const SceneComponent&, ModelRuntime&);
	void ClearModels();
	void ApplySpawnPresentation();
	void ClearSprites();

	uint64_t nextReplayIncarnation_ = 1;
	std::unordered_map<uint64_t, ModelRuntime> models_;
	Camera* preparedCamera_ = nullptr;
	size_t preparedModelCursor_ = 0;
	// 候補だけのスロット。進捗順は最終binding/物理/描画順へ流用しない。
	std::vector<uint8_t> preparedModelStates_;
	uint64_t preparedDocumentGeneration_ = 0, preparedAssetRevision_ = 0;
	size_t preparedEntityCount_ = 0, preparedLocalReady_ = 0, preparedScanRemaining_ = 0;
	bool preparedIndexed_ = false, preparedFinalScan_ = false;
	enum class PreparedBindingStage { Verify, Settings, Parents, World, Ready };
	PreparedBindingStage preparedBindingStage_ = PreparedBindingStage::Verify;
	size_t preparedBindingCursor_ = 0;
	std::vector<std::pair<uint64_t, bool>> preparedWorldStack_;
	std::unordered_set<uint64_t> preparedWorldDone_, preparedWorldVisiting_, preparedInitialPose_;
	std::unique_ptr<Object3d> preparedObject_;
	size_t preparedSpriteCursor_ = 0;
	std::unique_ptr<Sprite> preparedSprite_;
	std::unordered_map<uint64_t, SpriteRuntime> sprites_;
	struct EditObjectCandidate {
		uint64_t id = 0;
		std::string key, material;
		std::unique_ptr<Object3d> mesh;
		std::unique_ptr<Sprite> sprite;
		bool fromSameModelBatch = false;
	};
	EditObjectCandidate editCandidate_;
	size_t editObjectCursor_ = 0;
	uint64_t editObjectGeneration_ = 0;
	// ModelManagerが所有する公開済みModelの同一性だけを記録。編集Document世代ごとに破棄する。
	std::unordered_set<const Model*> editPublishedBuildings_;
	std::unordered_map<uint64_t, std::string> failedEditMeshes_, failedEditSprites_;
	struct EditColliderPreview {
		Matrix4x4 world{};
		ModelRuntime settings;
	};
	// GPU Objectを必要としないColliderもEditorのdebug描画だけに供給する。
	std::unordered_map<uint64_t, EditColliderPreview> editColliderPreviews_;
	SceneSpawnFrame spawnFrame_;
	bool deathContinuation_ = false;
	std::unordered_set<uint64_t> deathParticipants_, deathAttackTargets_;
	// SyncModelsから次の同期/Finalizeまで借用。Frame自体にはpointerを格納しない。
	const SceneDocument* modelDocument_ = nullptr;
};
