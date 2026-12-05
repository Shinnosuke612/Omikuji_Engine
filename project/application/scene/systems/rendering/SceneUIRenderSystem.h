// 役割: 共通UI配置でText/Spriteの描画順をまとめ、既存所有Systemへ描画を委譲する。
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../../../../engine/math/Vector2.h"
#include "../../../../engine/math/Vector3.h"
#include "../../../../engine/math/Vector4.h"

class Camera;
class SceneDocument;
struct SceneUIEditorView;
struct SceneMenuFrame;
class SceneObjectSystem;
class SceneTextRenderSystem;
class Sprite;
struct Matrix4x4;
struct SceneWeaponPickupView;
struct SceneWeaponSelectionAuraDraw;

// Runtimeが拾得可否とは別に確定する近傍候補。近い順のcount件だけ有効。
struct SceneWeaponDirectionGuideView {
	struct Candidate { uint64_t entityId = 0; Vector3 worldPosition{}; };
	Vector3 playerWorldPosition{};
	std::array<Candidate, 3> candidates{};
	uint32_t count = 0;
	bool visible = false;
};

// 実行側で現在の主Viewと生存・参加世代を照合済みの単一候補。
struct SceneEnemyDirectionGuideView {
	uint64_t sceneInstanceId = 0, documentGeneration = 0, targetId = 0, targetIncarnation = 0;
	Vector3 playerWorldPosition{}, targetWorldPosition{};
	bool visible = false;
};

// 更新完了時に実行側が確定した主画面の金平糖状態。表示処理は権利や入力を変更しない。
struct SceneMilestonePickupView {
	uint64_t sceneInstanceId = 0, documentGeneration = 0;
	bool enabled = false;
	std::optional<uint64_t> remainingToNext;
	uint64_t uncollectedCount = 0;
	std::optional<Vector3> nearestWorldPosition;
	bool canPickup = false;
	std::string inputLabel;
};

// 現在の三択slotを基準に、clip座標の中心とモデルが収まる幅・高さを返す。
struct SceneUpgradeFlightFrame {
	Vector2 clipCenter{};
	Vector2 clipSize{};
};

// 電池モードを選んだRuntimeから、数値HUDと同じStatの値を一描画分だけ借用する。
struct SceneHealthHudView {
	uint64_t textEntityId = 0;
	float current = 0.0f;
	float maximum = 0.0f;
};

// 主HUDが描かれる間だけ借りる確定撃破数。配置には対応するFlowのUI文字枠を使う。
struct SceneMilestoneKillMeterView {
	uint64_t textEntityId = 0, total = 0, remaining = 0, majorStep = 0;
};

// RuntimeScene所有。HUD専用SpriteはSceneの寿命で保持し、Document/Entity pointerは借用中だけ使う。
class SceneUIRenderSystem {
public:
	// 通常は非MenuのCanvasを描く。検証済みEditor packetがある場合だけ対象Panelを含める。
	// packetは呼出し中だけ借用し、制作座標の投影は表示先viewportで拡縮する。
	// hudQuadsは主画面で描いたHUDのclip矩形の追記先。hudOpacityは通常ScreenOverlayにだけ適用。
	void Draw(const SceneDocument& document, const SceneObjectSystem& objects,
		const SceneTextRenderSystem& texts, const char* renderSpace, uint64_t skipEntityId = 0,
		const SceneUIEditorView* editorView = nullptr, const SceneWeaponPickupView* weaponHud = nullptr,
		const Matrix4x4* mainViewProjection = nullptr, const SceneWeaponDirectionGuideView* directionGuide = nullptr,
		const Matrix4x4* mainCameraWorld = nullptr, uint32_t viewportWidth = 0, uint32_t viewportHeight = 0,
		const SceneWeaponSelectionAuraDraw* selectionAura = nullptr, uint64_t renderSerial = 0,
		std::vector<Matrix4x4>* hudQuads = nullptr, float worldScale = 1.0f,
		const Vector2& worldClipOffset = {}, float hudOpacity = 1.0f,
		const SceneHealthHudView* healthHud = nullptr,
		const SceneMilestoneKillMeterView* milestoneKillMeter = nullptr) const;
	static constexpr char kHealthBatteryFrameTexture[] = "resources/textures/ui/avenue_hp_battery_frame.png";
	static constexpr char kHealthBatteryFillTexture[] = "resources/textures/ui/avenue_hp_battery_fill.png";
	// 有効なScreenOverlay HUDの素材参照。Documentを変更するまで借用できる。
	std::string_view FindWeaponSelectionAuraPath(const SceneDocument& document) const;
	// Runtimeの文字Sync前に、その更新の確定値を反映。nullで武器HUDの文字だけ解除する。
	void UpdateWeaponHudText(const SceneDocument& document, SceneTextRenderSystem& texts,
		const SceneWeaponPickupView* weaponHud) const;
	// 通常プレイの主ScreenOverlayだけで、確定済みの方位を一つ表示する。
	void DrawEnemyDirectionGuide(const SceneDocument&, const SceneEnemyDirectionGuideView&, const Matrix4x4& cameraWorld,
		uint32_t viewportWidth, uint32_t viewportHeight, const std::vector<Matrix4x4>& hudQuads, float hudOpacity = 1.0f) const;
	static constexpr char kMilestoneMeterOffTexture[] = "resources/textures/ui/avenue_neon_meter_off.png";
	static constexpr char kMilestoneMeterOnTexture[] = "resources/textures/ui/avenue_neon_meter_on.png";
	static constexpr char kMilestonePickupHudTexture[] = "resources/textures/ui/avenue_konpeito.png";
	// RuntimeのFlow文字を反映した後、TextのSync前に呼ぶ。空表示もこの更新で確定する。
	void UpdateMilestonePickupHudText(const SceneDocument&, SceneTextRenderSystem&, uint64_t remainingTextId,
		const SceneMilestonePickupView&) const;
	// 主画面の通常HUD後・敵案内前に呼ぶ。提出した矩形をhudQuadsに足し、同フレームの敵案内が避ける。
	void DrawMilestonePickupHud(const SceneDocument&, const SceneMilestonePickupView&, const Matrix4x4& viewProjection,
		uint32_t viewportWidth, uint32_t viewportHeight, std::vector<Matrix4x4>& hudQuads,
		float worldScale = 1.0f, const Vector2& worldClipOffset = {}, float hudOpacity = 1.0f) const;
	// 閉じた強化Panelの制作枠から、三粒の着地点をスロット順のclip座標で返す。
	bool TryResolveUpgradeFlightTargets(const SceneDocument&, uint64_t panelId, std::array<Vector2, 3>& outClipCenters) const;
	bool TryResolveUpgradeFlightFrames(const SceneDocument&, uint64_t panelId, std::array<SceneUpgradeFlightFrame, 3>& out) const;
	// 進行度とclip枠に合わせて位置と等方倍率を計算する。境界はモデルローカル。
	static bool TryBuildUpgradeFlightPieceWorld(const Camera&, const Matrix4x4& sourceWorld, const Vector3& boundsMin,
		const Vector3& boundsMax, const SceneUpgradeFlightFrame&, float progress, float worldScale,
		const Vector2& worldClipOffset, Matrix4x4& outWorld);
	// 通常のScene準備中に明示的に一回。描画中はロードや粒の時計更新をしない。
	void PrepareUpgradeSelectionSparkles();
	// 最前面Panelで実際に選んだ候補とその経過実秒。未選択はID 0、選択直後は0秒で描く。
	void DrawUpgradeSelectionSparkles(const SceneDocument&, const SceneMenuFrame&, float selectionSeconds,
		bool modelPerimeter = false, uint64_t selectedUpgradeItemId = 0) const;
	bool HasScreenOverlay(const SceneDocument& document) const;
	// 呼出し元で出所を検証したRuntime packetだけを借り、stackの下→上を描く。
	// 初期Panelを再選択せず、各Panel内の既存描画順を維持する。
	bool HasMenu(const SceneDocument& document, const SceneMenuFrame& frame) const;
	// 3D合成は同じ画面の対象Panelが描かれる間だけ呼び、関数を保持しない。
	void DrawMenu(const SceneDocument& document, const SceneObjectSystem& objects,
		const SceneTextRenderSystem& texts, const SceneMenuFrame& frame, uint64_t presentedUpgradePanelId = 0,
		const std::function<void()>& compositeUpgrade = {}, float selectionSeconds = 0.0f,
		uint64_t selectedUpgradeItemId = 0) const;
private:
	struct UpgradeSparkleStyle {
		std::string texture;
		float frequency = 0.0f, lifeMin = 0.0f, lifeMax = 0.0f;
		uint32_t count = 0;
		Vector4 colorMin{}, colorMax{}, endColorMin{}, endColorMax{};
		Vector2 startSize{}, endSize{}, velocity{};
	};
	UpgradeSparkleStyle upgradeSparkle_;
	bool TryDrawNeonMilestoneKillMeter(const SceneMilestoneKillMeterView&, const Matrix4x4& quad, float opacity) const;
	void DrawMilestoneKillMeter(const SceneMilestoneKillMeterView&, const Matrix4x4& quad,
		float opacity, std::vector<Matrix4x4>* hudQuads) const;
	bool DrawHealthBattery(uint64_t slot, const SceneHealthHudView&, const Matrix4x4& quad,
		const Vector2& size, float opacity, std::vector<Matrix4x4>* hudQuads) const;
	Sprite* GetWeaponHudSprite(uint64_t slot, const std::string& texture, size_t part) const;
	void DrawWeaponHudIcon(uint64_t slot, const SceneWeaponPickupView& view, const Matrix4x4& quad,
		float width, float height, const Vector4& color, std::vector<Matrix4x4>* hudQuads) const;
	void DrawWeaponDirectionGuide(uint64_t slot, const std::string& brush, const Vector4& tint,
		const SceneWeaponPickupView& pickup, const SceneWeaponDirectionGuideView& guide,
		const Matrix4x4& cameraWorld, uint32_t viewportWidth, uint32_t viewportHeight) const;
	mutable std::unordered_map<uint64_t, std::unordered_map<std::string, std::vector<std::shared_ptr<Sprite>>>> weaponHudSprites_;
};
