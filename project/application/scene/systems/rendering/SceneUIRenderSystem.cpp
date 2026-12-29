// 役割: Canvas単位の安定したHierarchy順から、新UIの一要素描画要求を生成する。
#include "SceneUIRenderSystem.h"
#include "../../../../engine/scene/SceneMenuRuntime.h"
#include "../../../../engine/scene/SceneUIEditorView.h"

#include "SceneObjectSystem.h"
#include "../effects/SceneRuntimeEffectSystem.h"
#include "../text/SceneTextRenderSystem.h"
#include "../../RuntimeScene.h"
#include "../../../../engine/2d/Sprite.h"
#include "../../../../engine/3d/Camera.h"
#include "../../../../engine/2d/TextureManager.h"
#include "../../../../engine/base/DirectXCommon.h"
#include "../../../../engine/scene/SceneDocument.h"
#include "../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../engine/scene/SceneUILayout.h"
#include "../../../../engine/particle/ParticleEffectResource.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

namespace {
	using SceneUILayout::PaintGroup;
	using SceneUILayout::PaintItem;

	Vector4 WithHudOpacity(Vector4 color, float hudOpacity) {
		color.w *= hudOpacity;
		return color;
	}

	enum class WeaponHudSlot { Icon, LegacyMeter, Status, Prompt, Marker };
	struct WeaponHudBinding { WeaponHudSlot kind; bool visible; };
	using WeaponHudSlots = std::unordered_map<uint64_t, WeaponHudBinding>;

	WeaponHudSlots CollectWeaponHudSlots(const SceneDocument& document) {
		WeaponHudSlots slots;
		for (const auto& owner : document.GetEntities()) {
			const auto* hud = SceneEntityQuery::FindComponent(owner, "WeaponHud");
			if (!hud) continue;
			SceneUILayout::Layout root;
			if (!SceneUILayout::Resolve(document, owner.id, root) || root.renderSpace != "ScreenOverlay") continue;
			const auto add = [&](uint64_t id, WeaponHudSlot kind, const char* renderer) {
				const auto* entity = document.FindEntity(id);
				SceneUILayout::Layout layout;
				if (entity && SceneEntityQuery::FindEnabledComponent(*entity, renderer) &&
					SceneUILayout::Resolve(document, id, layout) && layout.canvasEntityId == root.canvasEntityId)
					slots.try_emplace(id, WeaponHudBinding{kind, hud->enabled && root.visible});
			};
			add(hud->weaponHudWeaponIconEntityId, WeaponHudSlot::Icon, "SpriteRenderer");
			add(hud->weaponHudLastHitTextEntityId, WeaponHudSlot::Status, "TextRenderer");
			add(hud->weaponHudPickupPromptEntityId, WeaponHudSlot::Prompt, "TextRenderer");
			add(hud->weaponHudCandidateMarkerEntityId, WeaponHudSlot::Marker, "SpriteRenderer");
			// 旧Sceneの独立バーは参照だけ見つけて描画を抑止する。
			add(hud->weaponHudDurabilityMeterEntityId, WeaponHudSlot::LegacyMeter, "SpriteRenderer");
		}
		return slots;
	}

	bool CurrentWeaponHud(const SceneDocument& document, const SceneWeaponPickupView* view) {
		return view && view->enabled && view->sceneInstanceId && view->playerId &&
			view->documentGeneration == document.GetContentGeneration() && document.FindEntity(view->playerId);
	}

	constexpr char kKonpeitoCountText[] = "Konpeito Pending Count";
	constexpr char kKonpeitoPromptText[] = "Konpeito Pickup Prompt";

	bool CurrentMilestonePickupHud(const SceneDocument& document, const SceneMilestonePickupView& view) {
		return view.enabled && view.sceneInstanceId && view.documentGeneration == document.GetContentGeneration();
	}

	// clip座標に主画面の補正を適用し、画面外は同じ方角の内側余白まで寄せる。
	std::optional<Vector2> ProjectMilestoneMarker(const Vector3& floor, const Matrix4x4& vp,
		Vector2 viewportHalf, Vector2 limit, float worldScale, const Vector2& worldClipOffset) {
		const auto clip = [&](int column) {
			return floor.x * vp.m[0][column] + (floor.y + 1.0f) * vp.m[1][column] +
				floor.z * vp.m[2][column] + vp.m[3][column];
		};
		const float x = clip(0), y = clip(1), z = clip(2), w = clip(3);
		if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(w)) return {};
		const float divisor = (std::max)(std::abs(w), 0.0001f);
		Vector2 point{(x / divisor * worldScale + worldClipOffset.x) * viewportHalf.x,
			-(y / divisor * worldScale + worldClipOffset.y) * viewportHalf.y};
		const bool behind = w <= 0.0f;
		if (behind) {
			// 真後ろで左右差がない場合は、下辺を方向案内に使う。
			point.y = std::abs(point.y);
			if (std::abs(point.x) < 0.001f && point.y < 0.001f) point.y = limit.y;
		}
		const float edge = (std::max)(std::abs(point.x) / limit.x, std::abs(point.y) / limit.y);
		if (!std::isfinite(edge)) return {};
		if (edge > 1.0f || (behind && edge > 0.0f)) return Vector2{point.x / edge, point.y / edge};
		return point;
	}

	bool OverlapsHud(Vector2 center, float halfSize, Vector2 viewportHalf, const std::vector<Matrix4x4>& quads) {
		for (const auto& quad : quads) {
			const float x = (quad.m[3][0] + 0.5f * (quad.m[0][0] + quad.m[1][0])) * viewportHalf.x;
			const float y = -(quad.m[3][1] + 0.5f * (quad.m[0][1] + quad.m[1][1])) * viewportHalf.y;
			const float halfX = 0.5f * (std::abs(quad.m[0][0]) + std::abs(quad.m[1][0])) * viewportHalf.x;
			const float halfY = 0.5f * (std::abs(quad.m[0][1]) + std::abs(quad.m[1][1])) * viewportHalf.y;
			if (std::abs(center.x - x) < halfX + halfSize && std::abs(center.y - y) < halfY + halfSize) return true;
		}
		return false;
	}

	std::optional<Vector2> ProjectWeaponCandidate(const Vector3& point, const Matrix4x4& vp) {
		const auto clip = [&](int column) {
			return point.x * vp.m[0][column] + point.y * vp.m[1][column] + point.z * vp.m[2][column] + vp.m[3][column];
		};
		const float w = clip(3);
		const float x = clip(0), y = clip(1), z = clip(2);
		if (!std::isfinite(w) || w <= 0.0f || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
			std::abs(x) > w || std::abs(y) > w || z < 0.0f || z > w) return {};
		return Vector2{x / w, y / w};
	}

	void DrawTextItem(const SceneTextRenderSystem& texts, const PaintItem& item,
		TextSprite::OutputTarget target, bool editorView = false, std::vector<Matrix4x4>* hudQuads = nullptr, float hudOpacity = 1.0f) {
		const auto& layout = item.layout;
		const auto layoutToClip = Multiply(layout.localToCanvas,
			MakeOrthographicMatrix(0.0f, 0.0f, layout.referenceSize.x, layout.referenceSize.y, 0.0f, 100.0f));
		texts.DrawUIText(item.entityId, layoutToClip, layout.size, layout.pivot, target, editorView, hudQuads, hudOpacity);
	}
	// PauseもvisiblePanelIdsを参照するため一覧は変えず、描画側だけ開始位置を絞る。
	size_t MenuPaintStart(const SceneDocument& document, const SceneMenuFrame& frame) {
		size_t start = 0;
		for (size_t i = 0; i < frame.visiblePanelIds.size(); ++i) {
			const auto* entity = document.FindEntity(frame.visiblePanelIds[i]);
			if (!entity) continue;
			const auto* panel = SceneEntityQuery::FindEnabledComponent(*entity, "MenuPanel");
			if (panel && panel->menuHideLowerPanels) start = i;
		}
		return start;
	}
	// 資源所有/行列/Panel内の描画順を通常UIと共有し、別の文字cacheを作らない。
	enum class UpgradeMenuPaint { Complete, Backdrop, Foreground };

	void DrawGroups(const SceneDocument& document, const SceneObjectSystem& objects,
		const SceneTextRenderSystem& texts, const std::vector<PaintGroup>& groups, bool editorView = false,
		const WeaponHudSlots* weaponSlots = nullptr, std::vector<Matrix4x4>* hudQuads = nullptr, float hudOpacity = 1.0f,
		const SceneComponent* presentedUpgrade = nullptr, UpgradeMenuPaint paint = UpgradeMenuPaint::Complete) {
		for (const PaintGroup& group : groups) {
			for (const PaintItem& item : group.items) {
				const bool backdrop = item.layout.sortingOrder < 0;
				if ((paint == UpgradeMenuPaint::Backdrop && !backdrop) ||
					(paint == UpgradeMenuPaint::Foreground && backdrop)) continue;
				if (weaponSlots) {
					const auto slot = weaponSlots->find(item.entityId);
					if (slot != weaponSlots->end() && slot->second.kind == WeaponHudSlot::LegacyMeter) continue;
				}
				const SceneEntity* entity = document.FindEntity(item.entityId);
				if (!entity) continue;
				const bool overlay = item.layout.renderSpace == "ScreenOverlay";
				// 候補本体の矩形地だけを省き、同じEntityや子の文字・選択印は通常順で描く。
				const bool hideCard = presentedUpgrade && std::any_of(presentedUpgrade->upgradeSlots.begin(),
					presentedUpgrade->upgradeSlots.end(), [&](const auto& slot) { return slot.itemEntityId == item.entityId; });
				if (const auto* sprite = SceneEntityQuery::FindEnabledComponent(*entity, "SpriteRenderer"); sprite && !hideCard) {
					objects.DrawUISprite(entity->id, SceneUILayout::UnitQuadToClip(item.layout), WithHudOpacity(sprite->spriteColor, hudOpacity),
						overlay ? SpriteCommon::OutputTarget::Display : SpriteCommon::OutputTarget::SceneHdr, editorView, hudQuads);
				}
				if (SceneEntityQuery::FindEnabledComponent(*entity, "TextRenderer")) {
					DrawTextItem(texts, item, overlay ? TextSprite::OutputTarget::Display : TextSprite::OutputTarget::SceneHdr,
						editorView, hudQuads, hudOpacity);
				}
			}
		}
	}

}

void SceneUIRenderSystem::UpdateWeaponHudText(const SceneDocument& document, SceneTextRenderSystem& texts,
	const SceneWeaponPickupView* view) const {
	std::unordered_map<uint64_t, std::string> values;
	if (CurrentWeaponHud(document, view)) {
		for (const auto& [id, binding] : CollectWeaponHudSlots(document)) {
			if (!binding.visible) continue;
			if (binding.kind == WeaponHudSlot::Status && view->equippedId) {
				auto& text = values[id];
				text = view->weaponName + "\n" + std::to_string(view->remainingDurability) + " / " + std::to_string(view->maxDurability);
				if (view->breaking) text += "\n破壊待ち";
				else if (view->remainingDurability == 1) text += "\n次の耐久消費で破壊";
			} else if (binding.kind == WeaponHudSlot::Prompt && !view->equippedId) {
				auto& text = values[id];
				if (view->reservedId) {
					text = "武器が飛来中";
				} else if (view->canPickup && view->candidateId && !view->inputLabel.empty()) {
					text = "[" + view->inputLabel + "] 呼び寄せる";
				} else if (view->reason == SceneWeaponPickupView::Reason::InputBlocked) {
					text = "拾得できません";
				} else {
					text = "拾える武器に近づく";
				}
			}
		}
	}
	texts.SetWeaponHudTextOverrides(std::move(values));
}

void SceneUIRenderSystem::UpdateMilestonePickupHudText(const SceneDocument& document, SceneTextRenderSystem& texts,
	uint64_t remainingTextId, const SceneMilestonePickupView& view) const {
	if (!remainingTextId || !document.FindEntity(remainingTextId)) return;
	const auto* count = document.FindEntityByName(kKonpeitoCountText);
	const auto* prompt = document.FindEntityByName(kKonpeitoPromptText);
	if (!count || count->parentId != remainingTextId || !prompt || prompt->parentId != remainingTextId) return;
	const bool live = CurrentMilestonePickupHud(document, view);
	texts.SetTextOverride(remainingTextId, live && view.remainingToNext && *view.remainingToNext > 0
		? "次の強化まで あと" + std::to_string(*view.remainingToNext) + "体" : "");
	texts.SetTextOverride(count->id, live ? "× " + std::to_string(view.uncollectedCount) : "");
	texts.SetTextOverride(prompt->id, live && view.canPickup && view.nearestWorldPosition && !view.inputLabel.empty()
		? view.inputLabel + " 金平糖を拾う" : "");
}

void SceneUIRenderSystem::DrawMilestonePickupHud(const SceneDocument& document, const SceneMilestonePickupView& view,
	const Matrix4x4& viewProjection, uint32_t viewportWidth, uint32_t viewportHeight, std::vector<Matrix4x4>& hudQuads,
	float worldScale, const Vector2& worldClipOffset, float hudOpacity) const {
	if (hudOpacity <= 0.0f) return;
	static const std::string texture = kMilestonePickupHudTexture;
	if (!CurrentMilestonePickupHud(document, view) || viewportWidth < 160 || viewportHeight < 120 ||
		!TextureManager::GetInstance()->HasTexture(texture)) return;
	constexpr uint64_t kMilestoneHudSpriteSlot = (std::numeric_limits<uint64_t>::max)() - 1;
	const Vector2 halfView{viewportWidth * 0.5f, viewportHeight * 0.5f};
	const auto drawIcon = [&](size_t part, Vector2 center, float size) {
		auto* sprite = GetWeaponHudSprite(kMilestoneHudSpriteSlot, texture, part);
		if (!sprite) return false;
		auto quad = MakeIdentity4x4();
		quad.m[0][0] = size / halfView.x;
		quad.m[1][1] = -size / halfView.y;
		quad.m[3][0] = (center.x - size * 0.5f) / halfView.x;
		quad.m[3][1] = -(center.y - size * 0.5f) / halfView.y;
		SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
		sprite->UpdateUI(quad, {1.0f, 1.0f, 1.0f, hudOpacity});
		if (!sprite->Draw()) return false;
		hudQuads.push_back(quad);
		return true;
	};
	if (!drawIcon(0, {halfView.x - 88.0f, 85.0f - halfView.y}, 32.0f)) return;

	// TEMP: 地上の3Dモデルの視認性を確認する間は位置案内を休止。確認後に true で復帰する。
	constexpr bool kShowMilestoneLocationMarker = false;
	if (!kShowMilestoneLocationMarker || !view.nearestWorldPosition) return;

	const float scale = std::clamp((std::min)(halfView.x, halfView.y) / 360.0f, 0.5f, 1.75f);
	const float size = 36.0f * scale;
	const float inset = size * 0.5f + 10.0f * scale;
	const Vector2 limit{halfView.x - inset, halfView.y - inset};
	const auto projected = ProjectMilestoneMarker(*view.nearestWorldPosition, viewProjection, halfView, limit,
		worldScale, worldClipOffset);
	if (!projected) return;

	// 画面端では同じ辺に沿わせ、画面内では実際の金平糖に近い候補だけを試す。
	const bool sideEdge = std::abs(projected->x) >= limit.x - 0.01f;
	const bool topOrBottomEdge = std::abs(projected->y) >= limit.y - 0.01f;
	const Vector2 attempts[] = {{0.0f, 0.0f}, {0.0f, -size}, {0.0f, size}, {-size, 0.0f}, {size, 0.0f},
		{0.0f, -2.0f * size}, {0.0f, 2.0f * size}, {-2.0f * size, 0.0f}, {2.0f * size, 0.0f}};
	for (const auto& offset : attempts) {
		if (sideEdge && !topOrBottomEdge && offset.x != 0.0f) continue;
		if (topOrBottomEdge && !sideEdge && offset.y != 0.0f) continue;
		const Vector2 position{projected->x + offset.x, projected->y + offset.y};
		if (std::abs(position.x) > limit.x + 0.01f || std::abs(position.y) > limit.y + 0.01f ||
			OverlapsHud(position, size * 0.5f + 3.0f * scale, halfView, hudQuads)) continue;
		drawIcon(1, position, size);
		break;
	}
}

Sprite* SceneUIRenderSystem::GetWeaponHudSprite(uint64_t slot, const std::string& texture, size_t part) const {
	auto& sprites = weaponHudSprites_[slot][texture];
	if (part < sprites.size()) return sprites[part].get();
	auto sprite = std::make_shared<Sprite>();
	std::string issue;
	if (!sprite->BeginPreparedInitialize(*SpriteCommon::GetInstance(), texture, issue)) return nullptr;
	SceneRuntimePrepareBudget budget;
	budget.maxResourceCreates = 4;
	budget.maxCopyBytes = (std::numeric_limits<uint64_t>::max)();
	// 準備済みテクスチャのみ参照する。区画ごとにSpriteを分け、同一Viewの描画定数上書きを避ける。
	for (int step = 0; step < 4; ++step) {
		const auto status = sprite->StepPreparedInitialize(budget, issue);
		if (status == RuntimePrepareStep::Ready) {
			sprites.push_back(std::move(sprite));
			return sprites.back().get();
		}
		if (status == RuntimePrepareStep::Failed) return nullptr;
	}
	return nullptr;
}

bool SceneUIRenderSystem::DrawHealthBattery(uint64_t slot, const SceneHealthHudView& hp, const Matrix4x4& quad,
	const Vector2& size, float opacity, std::vector<Matrix4x4>* hudQuads) const {
	if (!std::isfinite(hp.current) || !std::isfinite(hp.maximum) || hp.maximum <= 0.0f ||
		!std::isfinite(size.x) || !std::isfinite(size.y) || size.x <= 0.0f || size.y <= 0.0f) return false;
	static const std::string frameTexture = kHealthBatteryFrameTexture, fillTexture = kHealthBatteryFillTexture;
	auto* textures = TextureManager::GetInstance();
	if (!textures->HasTexture(frameTexture) || !textures->HasTexture(fillTexture)) return false;
	const auto& fillSize = textures->GetMetaData(fillTexture);
	if (fillSize.width != 440 || fillSize.height != 40) return false;
	const float remaining = std::clamp(hp.current, 0.0f, hp.maximum) / hp.maximum;
	auto* frame = GetWeaponHudSprite(slot, frameTexture, 0);
	auto* fill = remaining > 0.0f ? GetWeaponHudSprite(slot, fillTexture, 0) : nullptr;
	if (!frame || (remaining > 0.0f && !fill)) return false;

	const float fit = (std::min)({1.0f, size.x / 256.0f, size.y / 36.0f});
	const float px = fit / size.x, py = fit / size.y;
	const auto rectangle = [&](float x, float y, float width, float height) {
		return Multiply(MakeAffineMatrix({width * px, height * py, 1.0f}, Vector3{}, {x * px, y * py, 0.0f}), quad);
	};
	const Vector4 color{1.0f, 1.0f, 1.0f, opacity};
	const auto frameQuad = rectangle(0.0f, 0.0f, 256.0f, 36.0f);
	SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
	frame->UpdateUI(frameQuad, color);
	if (!frame->Draw()) return false;
	if (hudQuads) hudQuads->push_back(frameQuad);
	if (fill) {
		// UVと表示幅を同じ比率で切り、枠と塗りに焼き込んだ5区画の境界を保つ。
		fill->SetTextureSize({440.0f * remaining, 40.0f});
		fill->UpdateUI(rectangle(10.0f, 8.0f, 220.0f * remaining, 20.0f), {0.90f, 1.0f, 0.35f, opacity});
		fill->Draw();
	}
	return true;
}

bool SceneUIRenderSystem::TryDrawNeonMilestoneKillMeter(const SceneMilestoneKillMeterView& meter,
	const Matrix4x4& quad, float opacity) const {
	if (!meter.total || !meter.majorStep) return false;
	constexpr size_t kMaxTubes = 12;
	const uint64_t tubeCount = 1 + (meter.total - 1) / meter.majorStep;
	if (tubeCount > kMaxTubes) return false;

	static const std::string offTexture = kMilestoneMeterOffTexture, onTexture = kMilestoneMeterOnTexture;
	auto* textures = TextureManager::GetInstance();
	if (!textures->HasTexture(offTexture) || !textures->HasTexture(onTexture)) return false;
	const auto& offSize = textures->GetMetaData(offTexture);
	const auto& onSize = textures->GetMetaData(onTexture);
	constexpr float kTextureWidth = 384.0f, kTextureHeight = 64.0f;
	if (offSize.width != 384 || offSize.height != 64 || onSize.width != 384 || onSize.height != 64) return false;

	const uint64_t remaining = (std::min)(meter.remaining, meter.total);
	const uint64_t litCount = remaining ? 1 + (remaining - 1) / meter.majorStep : 0;
	std::array<Sprite*, kMaxTubes> off{}, on{};
	for (size_t i = 0; i < tubeCount; ++i) {
		off[i] = GetWeaponHudSprite(meter.textEntityId, offTexture, i);
		if (!off[i]) return false;
	}
	for (size_t i = 0; i < litCount; ++i) {
		on[i] = GetWeaponHudSprite(meter.textEntityId, onTexture, i);
		if (!on[i]) return false;
	}

	constexpr float kInset = 8.0f / 520.0f, kGap = 6.0f / 520.0f;
	constexpr float kTop = 18.0f / 34.0f, kHeight = 16.0f / 34.0f;
	const float tubeWidth = (1.0f - 2.0f * kInset - static_cast<float>(tubeCount - 1) * kGap) /
		static_cast<float>(tubeCount);
	const auto rectangle = [&](float x, float width) {
		return Multiply(MakeAffineMatrix({width, kHeight, 1.0f}, Vector3{}, {x, kTop, 0.0f}), quad);
	};
	const Vector4 color{1.0f, 1.0f, 1.0f, opacity};
	SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
	bool drewTube = false;
	for (size_t i = 0; i < tubeCount; ++i) {
		const float x = kInset + static_cast<float>(i) * (tubeWidth + kGap);
		off[i]->UpdateUI(rectangle(x, tubeWidth), color);
		if (!off[i]->Draw()) continue;
		drewTube = true;
		if (i >= litCount) continue;

		const uint64_t start = i * meter.majorStep;
		const uint64_t capacity = (std::min)(meter.majorStep, meter.total - start);
		const float fraction = static_cast<float>((std::min)(remaining - start, capacity)) / static_cast<float>(capacity);
		// 両画像で色が変わる区間だけを切り出す。UVと表示幅を揃え、固定金具の形と位置を保つ。
		constexpr float kLightStart = 24.0f, kLightEnd = 361.0f;
		const float litPixels = (kLightEnd - kLightStart) * fraction;
		on[i]->SetTextureLeftTop({kLightStart, 0.0f});
		on[i]->SetTextureSize({litPixels, kTextureHeight});
		on[i]->UpdateUI(rectangle(x + tubeWidth * kLightStart / kTextureWidth,
			tubeWidth * litPixels / kTextureWidth), color);
		on[i]->Draw();
	}
	return drewTube;
}

void SceneUIRenderSystem::DrawMilestoneKillMeter(const SceneMilestoneKillMeterView& meter,
	const Matrix4x4& quad, float opacity, std::vector<Matrix4x4>* hudQuads) const {
	if (TryDrawNeonMilestoneKillMeter(meter, quad, opacity)) {
		if (hudQuads) hudQuads->push_back(quad);
		return;
	}
	static const std::string texture = "resources/human/white.png";
	if (!meter.total || !TextureManager::GetInstance()->HasTexture(texture)) return;

	// 文字が枠の上部を使うため、下側だけにバーと目盛りを置く。枠の変更は全パーツへ反映される。
	const float ratio = static_cast<float>((std::min)(meter.remaining, meter.total)) / static_cast<float>(meter.total);
	const float width = 0.98f;
	const float left = 0.01f;
	size_t part = 0;
	SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
	const auto draw = [&](float x, float y, float w, float h, const Vector4& color) {
		auto* sprite = GetWeaponHudSprite(meter.textEntityId, texture, part);
		if (!sprite) return false;
		++part;
		const auto rectangle = Multiply(MakeAffineMatrix({w, h, 1.0f}, Vector3{}, {x, y, 0.0f}), quad);
		sprite->UpdateUI(rectangle, WithHudOpacity(color, opacity));
		return sprite->Draw();
	};
	if (!draw(left, 0.73f, width, 0.19f, {0.07f, 0.09f, 0.13f, 0.88f})) return;
	if (hudQuads) hudQuads->push_back(quad);
	if (ratio > 0.0f && !draw(left, 0.73f, width * ratio, 0.19f, {0.94f, 0.70f, 0.29f, 0.98f})) return;

	// 目標が編集されても、他のHUD描画を圧迫する数のSpriteは用意しない。
	if (!meter.majorStep || meter.total / meter.majorStep > 12) return;
	const auto drawTick = [&](uint64_t mark, bool major) {
		const float center = left + width * (static_cast<float>(mark) / static_cast<float>(meter.total));
		const float tickWidth = major ? 0.006f : 0.003f;
		return draw(center - tickWidth * 0.5f, major ? 0.60f : 0.71f, tickWidth, major ? 0.37f : 0.22f,
			{1.0f, 0.96f, 0.86f, major ? 0.93f : 0.65f});
	};
	if (!drawTick(0, true) || !drawTick(meter.total, true)) return;
	for (uint64_t mark = 0; mark < meter.total;) {
		const uint64_t available = meter.total - mark;
		const uint64_t minor = meter.majorStep / 2;
		if (minor && minor < available && !drawTick(mark + minor, false)) return;
		if (meter.majorStep >= available) break;
		mark += meter.majorStep;
		if (!drawTick(mark, true)) return;
	}
}

void SceneUIRenderSystem::DrawWeaponHudIcon(uint64_t slot, const SceneWeaponPickupView& view,
	const Matrix4x4& quad, float width, float height, const Vector4& color, std::vector<Matrix4x4>* hudQuads) const {
	auto& textures = *TextureManager::GetInstance();
	if (view.iconPath.empty() || width <= 0.0f || height <= 0.0f || !textures.HasTexture(view.iconPath)) return;
	const auto& metadata = textures.GetMetaData(view.iconPath);
	if (!metadata.width || !metadata.height) return;
	const float imageWidth = static_cast<float>(metadata.width);
	const float imageHeight = static_cast<float>(metadata.height);
	const float ratio = (imageWidth / imageHeight) / (width / height);
	if (!std::isfinite(ratio) || ratio <= 0.0f) return;
	const float sx = (std::min)(ratio, 1.0f);
	const float sy = (std::min)(1.0f / ratio, 1.0f);
	const auto fit = MakeAffineMatrix({sx, sy, 1.0f}, Vector3{}, {(1.0f - sx) * 0.5f, (1.0f - sy) * 0.5f, 0.0f});
	// 現行の剣アイコンは左右の透明余白が広い。武器名との間隔を保つため下端を基準に拡大する。
	constexpr std::string_view kSwordIconTexture = "resources/textures/ui/avenue_weapon_sword.png";
	constexpr float kSwordIconScale = 1.30f;
	const auto iconQuad = view.iconPath == kSwordIconTexture
		? Multiply(MakeAffineMatrix({kSwordIconScale, kSwordIconScale, 1.0f}, Vector3{},
			{(1.0f - kSwordIconScale) * 0.5f, 1.0f - kSwordIconScale, 0.0f}), quad)
		: quad;
	const auto silhouette = Multiply(fit, iconQuad);
	const auto* dx = SpriteCommon::GetInstance()->GetDxCommon();
	if (!dx) return;
	const float viewWidth = static_cast<float>(dx->GetClientWidth());
	const float viewHeight = static_cast<float>(dx->GetClientHeight());
	const float pixels = (std::min)(std::hypot(viewWidth, viewHeight),
		0.5f * std::hypot(silhouette.m[1][0] * viewWidth, silhouette.m[1][1] * viewHeight));
	const int maximum = (std::max)(view.maxDurability, 0);
	const int remaining = std::clamp(view.remainingDurability, 0, maximum);
	const bool segmented = maximum > 0 && static_cast<float>(maximum) <= pixels;
	const int bands = segmented ? maximum : (remaining > 0 ? 1 : 0);
	for (int i = 0; i <= bands; ++i) if (!GetWeaponHudSprite(slot, view.iconPath, i)) return;

	SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
	const auto drawBand = [&](int index, float top, float bottom, float alpha) {
		const float length = bottom - top;
		auto* sprite = GetWeaponHudSprite(slot, view.iconPath, index);
		// UI位置とUVで同じ高さだけを切り出し、透過輪郭を伸ばさない。区画ごとのSpriteで描画定数も分ける。
		sprite->SetTextureLeftTop({0.0f, top * imageHeight});
		sprite->SetTextureSize({imageWidth, length * imageHeight});
		const auto rect = MakeAffineMatrix({1.0f, length, 1.0f}, Vector3{}, {0.0f, top, 0.0f});
		sprite->UpdateUI(Multiply(rect, silhouette), {color.x, color.y, color.z, alpha * color.w});
		return sprite->Draw();
	};
	if (!drawBand(0, 0.0f, 1.0f, 0.12f)) return;
	if (hudQuads && color.w > 0.0f) hudQuads->push_back(silhouette);
	if (segmented) {
		const float step = 1.0f / static_cast<float>(maximum);
		// 内側の細い境界だけ地の濃さを残し、0でもシルエットと区切りを読めるようにする。
		const float halfGap = (std::min)(0.12f * step, 1.5f / pixels);
		for (int i = 0; i < maximum; ++i) {
			const float top = 1.0f - (static_cast<float>(i) + 1.0f) * step;
			const float bottom = 1.0f - static_cast<float>(i) * step;
			drawBand(i + 1, i + 1 == maximum ? 0.0f : top + halfGap,
				i == 0 ? 1.0f : bottom - halfGap, i < remaining ? 1.0f : 0.26f);
		}
	} else if (remaining > 0) {
		// 解像度上で各段が1ピクセルに満たないときは、輪郭内の充填率を維持する。
		drawBand(1, 1.0f - static_cast<float>(remaining) / static_cast<float>(maximum), 1.0f, 1.0f);
	}
}

void SceneUIRenderSystem::DrawWeaponDirectionGuide(uint64_t slot, const std::string& brush, const Vector4& tint,
	const SceneWeaponPickupView& pickup, const SceneWeaponDirectionGuideView& guide,
	const Matrix4x4& cameraWorld, uint32_t viewportWidth, uint32_t viewportHeight) const {
	if (!guide.visible || !guide.count || !viewportWidth || !viewportHeight || brush.empty()) return;
	auto& textures = *TextureManager::GetInstance();
	if (!textures.HasTexture(brush)) return;
	const auto& metadata = textures.GetMetaData(brush);
	if (!metadata.width || !metadata.height) return;

	float fx = cameraWorld.m[2][0], fz = cameraWorld.m[2][2];
	float rx = cameraWorld.m[0][0], rz = cameraWorld.m[0][2];
	float forwardLength = std::hypot(fx, fz);
	float rightLength = std::hypot(rx, rz);
	if (!std::isfinite(forwardLength) || !std::isfinite(rightLength)) return;
	if (forwardLength < 0.0001f) {
		// 真上・真下では水平成分の残るカメラ右軸から前方を復元する。
		fx = -rz;
		fz = rx;
		forwardLength = rightLength;
	}
	if (forwardLength < 0.0001f) return;
	if (rightLength < 0.0001f) {
		rx = fz;
		rz = -fx;
		rightLength = forwardLength;
	}
	fx /= forwardLength;
	fz /= forwardLength;
	rx /= rightLength;
	rz /= rightLength;

	struct GuideMark { Vector2 direction; uint32_t lane; bool selected; };
	std::array<GuideMark, 3> marks{};
	uint32_t markCount = 0;
	constexpr float arcHalfAngle = 0.16f;
	const float minDot = std::cos(2.0f * arcHalfAngle);
	const auto count = (std::min)(guide.count, static_cast<uint32_t>(guide.candidates.size()));
	for (uint32_t i = 0; i < count; ++i) {
		const auto& target = guide.candidates[i];
		const float dx = target.worldPosition.x - guide.playerWorldPosition.x;
		const float dz = target.worldPosition.z - guide.playerWorldPosition.z;
		const float length = std::hypot(dx, dz);
		if (!target.entityId || !std::isfinite(length) || length < 0.0001f) continue;
		// 画面のYは下向き。clipへ変換する時だけ符号を戻す。
		const float x = dx / length, z = dz / length;
		const Vector2 screen{x * rx + z * rz, -(x * fx + z * fz)};
		const float screenLength = std::hypot(screen.x, screen.y);
		if (screenLength < 0.0001f) continue;
		const Vector2 direction{screen.x / screenLength, screen.y / screenLength};
		std::array<bool, 3> used{};
		for (uint32_t previous = 0; previous < markCount; ++previous) {
			const auto& other = marks[previous];
			if (other.direction.x * direction.x + other.direction.y * direction.y >= minDot) used[other.lane] = true;
		}
		uint32_t lane = 0;
		while (lane < used.size() && used[lane]) ++lane;
		if (lane == used.size()) continue;
		marks[markCount++] = {direction, lane, pickup.canPickup && pickup.candidateId == target.entityId};
	}

	constexpr uint32_t arcPieces = 4;
	constexpr uint32_t strokesPerMark = arcPieces + 2;
	for (uint32_t i = 0; i < markCount * strokesPerMark; ++i)
		if (!GetWeaponHudSprite(slot, brush, i)) return;
	SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
	const float width = static_cast<float>(viewportWidth), height = static_cast<float>(viewportHeight);
	const float shortSide = (std::min)(width, height);
	const float thickness = (std::max)(1.0f, shortSide * 0.0035f);
	const float arrowHeight = shortSide * 0.017f;
	const float arrowHalfWidth = shortSide * 0.008f;
	uint32_t stroke = 0;
	const auto drawStroke = [&](const Vector2& start, const Vector2& end, const Vector4& color) {
		const float dx = end.x - start.x, dy = end.y - start.y;
		const float lineLength = std::hypot(dx, dy);
		if (lineLength <= 0.0f) return;
		const Vector2 normal{-dy * thickness / lineLength, dx * thickness / lineLength};
		auto quad = MakeIdentity4x4();
		quad.m[0][0] = 2.0f * dx / width;
		quad.m[0][1] = -2.0f * dy / height;
		quad.m[1][0] = 2.0f * normal.x / width;
		quad.m[1][1] = -2.0f * normal.y / height;
		quad.m[3][0] = 2.0f * (start.x - normal.x * 0.5f) / width;
		quad.m[3][1] = -2.0f * (start.y - normal.y * 0.5f) / height;
		auto* sprite = GetWeaponHudSprite(slot, brush, stroke++);
		sprite->SetTextureLeftTop({static_cast<float>(metadata.width / 2), static_cast<float>(metadata.height / 2)});
		sprite->SetTextureSize({1.0f, 1.0f});
		sprite->UpdateUI(quad, color);
		sprite->Draw();
	};
	for (uint32_t i = 0; i < markCount; ++i) {
		const auto& mark = marks[i];
		const auto& direction = mark.direction;
		const float angle = std::atan2(direction.y, direction.x);
		const float radius = shortSide * (0.21f + 0.045f * static_cast<float>(mark.lane));
		const Vector4 color = mark.selected ? tint : Vector4{0.64f, 0.73f, 0.82f, tint.w * 0.65f};
		const auto arcPoint = [&](uint32_t index) -> Vector2 {
			const float a = angle + arcHalfAngle * (2.0f * static_cast<float>(index) / arcPieces - 1.0f);
			return {radius * std::cos(a), radius * std::sin(a)};
		};
		for (uint32_t j = 0; j < arcPieces; ++j) drawStroke(arcPoint(j), arcPoint(j + 1), color);
		const Vector2 tip{direction.x * (radius + arrowHeight), direction.y * (radius + arrowHeight)};
		const Vector2 center{direction.x * radius, direction.y * radius};
		const Vector2 side{-direction.y * arrowHalfWidth, direction.x * arrowHalfWidth};
		drawStroke({center.x + side.x, center.y + side.y}, tip, color);
		drawStroke({center.x - side.x, center.y - side.y}, tip, color);
	}
}

void SceneUIRenderSystem::DrawEnemyDirectionGuide(const SceneDocument& document, const SceneEnemyDirectionGuideView& guide,
	const Matrix4x4& cameraWorld, uint32_t viewportWidth, uint32_t viewportHeight,
	const std::vector<Matrix4x4>& hudQuads, float hudOpacity) const {
	if (hudOpacity <= 0.0f) return;
	if (!guide.visible || !guide.sceneInstanceId || guide.documentGeneration != document.GetContentGeneration() ||
		!guide.targetId || !viewportWidth || !viewportHeight) return;
	static const std::string texture = "resources/textures/ui/avenue_enemy_direction.png";
	if (!TextureManager::GetInstance()->HasTexture(texture)) return;

	const float rx = cameraWorld.m[0][0], rz = cameraWorld.m[0][2];
	float fx = cameraWorld.m[2][0], fz = cameraWorld.m[2][2];
	const float rightLength = std::hypot(rx, rz);
	float forwardLength = std::hypot(fx, fz);
	if (!std::isfinite(forwardLength) || !std::isfinite(rightLength) || rightLength < 0.0001f) return;
	if (forwardLength < 0.0001f) { fx = -rz; fz = rx; forwardLength = rightLength; }
	const float dx = guide.targetWorldPosition.x - guide.playerWorldPosition.x;
	const float dz = guide.targetWorldPosition.z - guide.playerWorldPosition.z;
	float x = (dx * rx + dz * rz) / rightLength;
	float y = -(dx * fx + dz * fz) / forwardLength;
	const float length = std::hypot(x, y);
	if (!std::isfinite(length) || length < 0.0001f) return;
	x /= length;
	y /= length;

	const float width = static_cast<float>(viewportWidth), height = static_cast<float>(viewportHeight);
	const float scale = (std::min)(width, height) / 720.0f;
	const float markWidth = 72.0f * scale, markHeight = 36.0f * scale;
	// 256×128素材は中央回転。半対角に端余白を加え、どの回転でも画像全体を表示域に残す。
	const float inset = std::hypot(markWidth, markHeight) * 0.5f + 18.0f * scale;
	const Vector2 limit{width * 0.5f - inset, height * 0.5f - inset};
	const float edge = (std::max)(std::abs(x) / limit.x, std::abs(y) / limit.y);
	if (!std::isfinite(edge) || edge <= 0.0f) return;
	Vector2 center{x / edge, y / edge};
	const Vector2 markHalf{(std::abs(y) * markWidth + std::abs(x) * markHeight) * 0.5f + 4.0f * scale,
		(std::abs(x) * markWidth + std::abs(y) * markHeight) * 0.5f + 4.0f * scale};
	struct HudRect { Vector2 low, high; };
	std::vector<HudRect> blockers;
	blockers.reserve(hudQuads.size());
	for (const auto& m : hudQuads) {
		const Vector2 mid{(m.m[3][0] + (m.m[0][0] + m.m[1][0]) * 0.5f) * width * 0.5f,
			-(m.m[3][1] + (m.m[0][1] + m.m[1][1]) * 0.5f) * height * 0.5f};
		const Vector2 half{(std::abs(m.m[0][0]) + std::abs(m.m[1][0])) * width * 0.25f,
			(std::abs(m.m[0][1]) + std::abs(m.m[1][1])) * height * 0.25f};
		if (!std::isfinite(mid.x) || !std::isfinite(mid.y) || !std::isfinite(half.x) || !std::isfinite(half.y) ||
			half.x <= 0.0f || half.y <= 0.0f) continue;
		blockers.push_back({{mid.x - half.x - markHalf.x, mid.y - half.y - markHalf.y},
			{mid.x + half.x + markHalf.x, mid.y + half.y + markHalf.y}});
	}
	const auto overlaps = [&](Vector2 point) {
		return std::any_of(blockers.begin(), blockers.end(), [point](const HudRect& rect) {
			return point.x > rect.low.x && point.x < rect.high.x && point.y > rect.low.y && point.y < rect.high.y;
		});
	};
	if (overlaps(center)) {
		// 各辺で、本来の交点・端点・HUDの端を候補にする。位置だけ動かし、矢印の回転は敵方位を保つ。
		constexpr float kMinimumDirectionCosine = 0.8660254f; // 元の方向から最大30度。
		float bestCosine = kMinimumDirectionCosine;
		std::optional<Vector2> nearest;
		const auto searchEdge = [&](bool vertical, float fixed, float extent, float outward, float along) {
			const auto consider = [&](float offset) {
				const float side = std::clamp(offset, -extent, extent);
				const Vector2 point = vertical ? Vector2{fixed, side} : Vector2{side, fixed};
				const float cosine = (x * point.x + y * point.y) / std::hypot(point.x, point.y);
				if (cosine <= bestCosine || overlaps(point)) return;
				bestCosine = cosine;
				nearest = point;
			};
			if (fixed * outward > 0.0f) consider(fixed * along / outward);
			consider(-extent);
			consider(extent);
			for (const auto& rect : blockers) {
				if (fixed <= (vertical ? rect.low.x : rect.low.y) || fixed >= (vertical ? rect.high.x : rect.high.y)) continue;
				consider(vertical ? rect.low.y : rect.low.x);
				consider(vertical ? rect.high.y : rect.high.x);
			}
		};
		for (float sign : {-1.0f, 1.0f}) {
			searchEdge(true, sign * limit.x, limit.y, x, y);
			searchEdge(false, sign * limit.y, limit.x, y, x);
		}
		if (!nearest) return;
		center = *nearest;
	}
	const float u = center.x * 2.0f / width, v = -center.y * 2.0f / height;
	constexpr uint64_t kEnemyGuideSpriteSlot = (std::numeric_limits<uint64_t>::max)();
	auto* sprite = GetWeaponHudSprite(kEnemyGuideSpriteSlot, texture, 0);
	if (!sprite) return;
	auto quad = MakeIdentity4x4();
	quad.m[0][0] = -2.0f * y * markWidth / width;
	quad.m[0][1] = -2.0f * x * markWidth / height;
	quad.m[1][0] = -2.0f * x * markHeight / width;
	quad.m[1][1] = 2.0f * y * markHeight / height;
	quad.m[3][0] = u - (quad.m[0][0] + quad.m[1][0]) * 0.5f;
	quad.m[3][1] = v - (quad.m[0][1] + quad.m[1][1]) * 0.5f;
	SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
	sprite->UpdateUI(quad, {1.0f, 1.0f, 1.0f, hudOpacity});
	sprite->Draw();
}

std::string_view SceneUIRenderSystem::FindWeaponSelectionAuraPath(const SceneDocument& document) const {
	for (const auto& owner : document.GetEntities()) {
		const auto* hud = SceneEntityQuery::FindEnabledComponent(owner, "WeaponHud");
		if (!hud || hud->weaponHudSelectionEffectPath.empty()) continue;
		SceneUILayout::Layout root;
		if (SceneUILayout::Resolve(document, owner.id, root) && root.renderSpace == "ScreenOverlay" && root.visible) {
			return hud->weaponHudSelectionEffectPath;
		}
	}
	return {};
}

void SceneUIRenderSystem::Draw(const SceneDocument& document, const SceneObjectSystem& objects,
	const SceneTextRenderSystem& texts, const char* renderSpace, uint64_t skipEntityId,
	const SceneUIEditorView* editorView, const SceneWeaponPickupView* weaponHud, const Matrix4x4* mainViewProjection,
	const SceneWeaponDirectionGuideView* directionGuide, const Matrix4x4* mainCameraWorld,
	uint32_t viewportWidth, uint32_t viewportHeight, const SceneWeaponSelectionAuraDraw* selectionAura,
	uint64_t renderSerial, std::vector<Matrix4x4>* hudQuads, float worldScale, const Vector2& worldClipOffset,
	float hudOpacity, const SceneHealthHudView* healthHud, const SceneMilestoneKillMeterView* milestoneKillMeter) const {
	const auto groups = SceneUILayout::CollectPaintOrder(document, renderSpace, skipEntityId, editorView);
	if (std::string_view(renderSpace) != "ScreenOverlay") {
		DrawGroups(document, objects, texts, groups, editorView != nullptr);
		return;
	}
	if (hudOpacity <= 0.0f) return;
	const auto slots = CollectWeaponHudSlots(document);
	if (editorView || (slots.empty() && !healthHud && !milestoneKillMeter)) {
		DrawGroups(document, objects, texts, groups, editorView != nullptr, &slots, hudQuads, hudOpacity);
		return;
	}
	const bool live = CurrentWeaponHud(document, weaponHud);
	const bool equipped = live && weaponHud->equippedId;
	const bool choosingWeapon = live && !equipped && !weaponHud->reservedId;
	// 古いフレームや別Sceneの提出を理由に、互換の白四角を消さない。
	const bool auraSubmitted = choosingWeapon && selectionAura && selectionAura->submitted && renderSerial &&
		selectionAura->renderSerial == renderSerial && selectionAura->instance == weaponHud->sceneInstanceId &&
		selectionAura->generation == weaponHud->documentGeneration && selectionAura->candidateId == weaponHud->candidateId;
	const auto marker = choosingWeapon && !auraSubmitted && weaponHud->canPickup && weaponHud->candidateId && mainViewProjection
		? ProjectWeaponCandidate(weaponHud->candidateWorldPosition, *mainViewProjection) : std::nullopt;
	for (const auto& group : groups) for (const auto& item : group.items) {
		const auto* entity = document.FindEntity(item.entityId);
		if (!entity) continue;
		const auto* sprite = SceneEntityQuery::FindEnabledComponent(*entity, "SpriteRenderer");
		const auto slot = slots.find(item.entityId);
		if (slot == slots.end()) {
			if (sprite) objects.DrawUISprite(item.entityId, SceneUILayout::UnitQuadToClip(item.layout),
				WithHudOpacity(sprite->spriteColor, hudOpacity), SpriteCommon::OutputTarget::Display, false, hudQuads);
			if (SceneEntityQuery::FindEnabledComponent(*entity, "TextRenderer")) {
				if (milestoneKillMeter && milestoneKillMeter->textEntityId == item.entityId)
					DrawMilestoneKillMeter(*milestoneKillMeter, SceneUILayout::UnitQuadToClip(item.layout), hudOpacity, hudQuads);
				const bool batteryDrawn = healthHud && healthHud->textEntityId == item.entityId &&
					DrawHealthBattery(item.entityId, *healthHud, SceneUILayout::UnitQuadToClip(item.layout),
						item.layout.size, hudOpacity, hudQuads);
				if (!batteryDrawn) DrawTextItem(texts, item, TextSprite::OutputTarget::Display, false, hudQuads, hudOpacity);
			}
			continue;
		}
		if (!live || !slot->second.visible) continue;
		switch (slot->second.kind) {
		case WeaponHudSlot::Icon:
			if (equipped && sprite) DrawWeaponHudIcon(item.entityId, *weaponHud, SceneUILayout::UnitQuadToClip(item.layout),
				item.layout.size.x, item.layout.size.y, WithHudOpacity(sprite->spriteColor, hudOpacity), hudQuads);
			break;
		case WeaponHudSlot::LegacyMeter:
			break;
		case WeaponHudSlot::Status:
			if (equipped) DrawTextItem(texts, item, TextSprite::OutputTarget::Display, false, hudQuads, hudOpacity);
			break;
		case WeaponHudSlot::Prompt:
			if (!equipped) DrawTextItem(texts, item, TextSprite::OutputTarget::Display, false, hudQuads, hudOpacity);
			break;
		case WeaponHudSlot::Marker:
			if (choosingWeapon && sprite && directionGuide && mainCameraWorld)
				DrawWeaponDirectionGuide(item.entityId, sprite->texturePath, WithHudOpacity(sprite->spriteColor, hudOpacity), *weaponHud,
					*directionGuide, *mainCameraWorld, viewportWidth, viewportHeight);
			if (marker && sprite) {
				auto quad = SceneUILayout::UnitQuadToClip(item.layout);
				const auto& pivot = item.layout.pivot;
				// ワールド位置に重なる候補印だけに、表示した主色と同じ変換を使う。
				quad.m[3][0] = marker->x * worldScale + worldClipOffset.x - pivot.x * quad.m[0][0] - pivot.y * quad.m[1][0];
				quad.m[3][1] = marker->y * worldScale + worldClipOffset.y - pivot.x * quad.m[0][1] - pivot.y * quad.m[1][1];
				objects.DrawUISprite(item.entityId, quad, WithHudOpacity(sprite->spriteColor, hudOpacity), SpriteCommon::OutputTarget::Display, false, hudQuads);
			}
			break;
		}
	}
}

bool SceneUIRenderSystem::TryResolveUpgradeFlightTargets(const SceneDocument& document, uint64_t panelId,
	std::array<Vector2, 3>& outClipCenters) const {
	std::array<SceneUpgradeFlightFrame, 3> frames{};
	if (!TryResolveUpgradeFlightFrames(document, panelId, frames)) return false;
	for (size_t i = 0; i < frames.size(); ++i) outClipCenters[i] = frames[i].clipCenter;
	return true;
}

bool SceneUIRenderSystem::TryResolveUpgradeFlightFrames(const SceneDocument& document, uint64_t panelId,
	std::array<SceneUpgradeFlightFrame, 3>& out) const {
	const auto* panel = document.FindEntity(panelId);
	const auto* upgrade = panel ? SceneEntityQuery::FindEnabledComponent(*panel, "UpgradeSelection") : nullptr;
	if (!upgrade || !SceneEntityQuery::FindEnabledComponent(*panel, "MenuPanel")) return false;

	const auto resolveFrame = [&](uint64_t id, SceneUpgradeFlightFrame& frame) {
		const auto* item = document.FindEntity(id);
		if (!item || !document.IsDescendantOf(id, panelId) ||
			!SceneEntityQuery::FindEnabledComponent(*item, "MenuItem")) return false;
		SceneUILayout::Layout layout;
		// 閉じたMenuの表示マスクは無視し、カードの制作枠とCanvasだけを検証する。
		if (!SceneUILayout::Resolve(document, id, layout) || layout.canvasEntityId != panelId ||
			layout.renderSpace != "ScreenOverlay" || layout.size.x <= 0.0f || layout.size.y <= 0.0f) return false;
		const auto quad = SceneUILayout::UnitQuadToClip(layout);
		const auto center = [&](int axis) { return quad.m[3][axis] + 0.5f * (quad.m[0][axis] + quad.m[1][axis]); };
		frame.clipCenter = {center(0), center(1)};
		frame.clipSize = {std::abs(quad.m[0][0]) + std::abs(quad.m[1][0]),
			std::abs(quad.m[0][1]) + std::abs(quad.m[1][1])};
		const float area = quad.m[0][0] * quad.m[1][1] - quad.m[0][1] * quad.m[1][0];
		return std::isfinite(area) && area != 0.0f && std::isfinite(frame.clipCenter.x) && std::isfinite(frame.clipCenter.y) &&
			std::isfinite(frame.clipSize.x) && std::isfinite(frame.clipSize.y);
	};
	std::array<SceneUpgradeFlightFrame, 3> frames{};
	std::array<uint64_t, 3> ids{};
	for (size_t i = 0; i < frames.size(); ++i) {
		const auto id = upgrade->upgradeSlots[i].itemEntityId;
		if (!id || std::find(ids.begin(), ids.begin() + i, id) != ids.begin() + i || !resolveFrame(id, frames[i]))
			return false;
		ids[i] = id;
	}

	std::array<SceneUpgradeFlightFrame, 2> controls{};
	const bool hasConfirm = resolveFrame(upgrade->upgradeConfirmItemEntityId, controls[0]);
	const bool hasDetails = resolveFrame(upgrade->upgradeDetailsItemEntityId, controls[1]);
	auto fitted = frames;
	for (size_t i = 0; i < frames.size(); ++i) {
		auto& [center, size] = fitted[i];
		const auto limitAgainst = [&](const SceneUpgradeFlightFrame& other) {
			const float dx = std::abs(center.x - other.clipCenter.x);
			const float dy = std::abs(center.y - other.clipCenter.y);
			const float gapX = dx - other.clipSize.x * 0.5f;
			const float gapY = dy - other.clipSize.y * 0.5f;
			if (gapX > 0.0f && gapY < size.y * 0.5f) size.x = (std::min)(size.x, gapX * 2.0f);
			else if (gapY > 0.0f && gapX < size.x * 0.5f) size.y = (std::min)(size.y, gapY * 2.0f);
		};
		size.x = (std::min)(size.x, (1.0f - std::abs(center.x)) * 2.0f);
		size.y = (std::min)(size.y, (1.0f - std::abs(center.y)) * 2.0f);
		for (size_t j = 0; j < frames.size(); ++j) if (i != j) limitAgainst(frames[j]);
		if (hasConfirm) limitAgainst(controls[0]);
		if (hasDetails) limitAgainst(controls[1]);
		if (size.x <= 0.0f || size.y <= 0.0f) return false;
	}
	out = fitted;
	return true;
}

bool SceneUIRenderSystem::TryBuildUpgradeFlightPieceWorld(const Camera& camera, const Matrix4x4& sourceWorld,
	const Vector3& boundsMin, const Vector3& boundsMax, const SceneUpgradeFlightFrame& frame, float progress,
	float worldScale, const Vector2& worldClipOffset, Matrix4x4& outWorld) {
	for (const auto& row : sourceWorld.m) for (float value : row) if (!std::isfinite(value)) return false;
	const float aspect = camera.GetAspectRatio();
	if (!std::isfinite(progress) || !std::isfinite(worldScale) || worldScale <= 0.0f ||
		!std::isfinite(aspect) || aspect <= 0.0f) return false;
	const float nearClip = camera.GetNearClip(), farClip = camera.GetFarClip();
	if (!std::isfinite(nearClip) || !std::isfinite(farClip) || nearClip <= 0.0f || farClip <= nearClip) return false;
	const auto transform = [](const Vector4& v, const Matrix4x4& m) -> Vector4 {
		const auto col = [&](int i) { return v.x*m.m[0][i] + v.y*m.m[1][i] + v.z*m.m[2][i] + v.w*m.m[3][i]; };
		return {col(0), col(1), col(2), col(3)};
	};
	const auto& projection = camera.GetProjectionMatrix();
	const auto toClip = [&](const Vector4& view) { return transform(view, projection); };
	const Vector4 localCenter{(boundsMin.x + boundsMax.x) * 0.5f, (boundsMin.y + boundsMax.y) * 0.5f,
		(boundsMin.z + boundsMax.z) * 0.5f, 1.0f};
	const auto localToView = Multiply(sourceWorld, camera.GetViewMatrix());
	const auto sourceView = transform(localCenter, localToView);
	const auto sourceClip = toClip(sourceView);
	const float divisor = (std::max)(std::abs(sourceClip.w), 0.0001f);
	Vector2 source{sourceClip.x / divisor * worldScale + worldClipOffset.x, sourceClip.y / divisor * worldScale + worldClipOffset.y};
	if (!std::isfinite(source.x) || !std::isfinite(source.y) || !std::isfinite(sourceClip.w)) return false;
	if (sourceClip.w <= 0.0f) {
		source.y = -std::abs(source.y);
		if (std::abs(source.x) < 0.001f && std::abs(source.y) < 0.001f) source.y = -1.0f;
	}
	const float edge = (std::max)(std::abs(source.x), std::abs(source.y));
	if (edge > 1.0f || sourceClip.w <= 0.0f) source = {source.x / edge, source.y / edge};

	std::array<Vector4, 8> offsets{};
	float extentZ = 0.0f;
	for (size_t i = 0; i < offsets.size(); ++i) {
		const Vector4 local{((i & 1) ? boundsMax.x : boundsMin.x) - localCenter.x,
			((i & 2) ? boundsMax.y : boundsMin.y) - localCenter.y, ((i & 4) ? boundsMax.z : boundsMin.z) - localCenter.z, 0.0f};
		offsets[i] = transform(local, localToView);
		if (!std::isfinite(offsets[i].x) || !std::isfinite(offsets[i].y) || !std::isfinite(offsets[i].z)) return false;
		extentZ = (std::max)(extentZ, std::abs(offsets[i].z));
	}
	const float margin = (std::min)((std::max)(2.0f, extentZ * 2.0f), (farClip - nearClip) * 0.25f);
	const float viewZ = std::clamp(std::abs(sourceView.z), nearClip + margin, farClip - margin);
	const auto depthClip = toClip({0.0f, 0.0f, viewZ, 1.0f});
	if (depthClip.w <= 0.0f) return false;
	const float z = depthClip.z / depthClip.w;
	if (!std::isfinite(z)) return false;
	const auto inverseProjection = Inverse(projection);
	const auto inView = [&](Vector2 point) {
		const auto h = transform({point.x, point.y, z, 1.0f}, inverseProjection);
		return Vector4{h.x / h.w, h.y / h.w, h.z / h.w, 1.0f};
	};
	// 横clipをaspect倍し、短辺の基準を縦と揃える。AABBの全点が円の半径内に入る倍率を選ぶ。
	const auto radiusFor = [&](const Vector4& centerView, Vector2 centerClip, float scale) {
		float radius = 0.0f;
		for (const auto& offset : offsets) {
			const auto q = toClip({centerView.x + offset.x * scale, centerView.y + offset.y * scale,
				centerView.z + offset.z * scale, 1.0f});
			if (q.w <= 0.0f || q.z < 0.0f || q.z > q.w) return (std::numeric_limits<float>::infinity)();
			const float corner = (std::max)(std::abs(q.x / q.w - centerClip.x) * aspect,
				std::abs(q.y / q.w - centerClip.y));
			if (!std::isfinite(corner)) return (std::numeric_limits<float>::infinity)();
			radius = (std::max)(radius, corner);
		}
		return radius;
	};
	const auto destination = frame.clipCenter;
	const float targetRadius = 0.475f * (std::min)(frame.clipSize.x * aspect, frame.clipSize.y);
	const float sourceRadius = radiusFor(inView(source), source, 1.0f) * worldScale;
	if (!std::isfinite(sourceRadius) || !std::isfinite(targetRadius) || targetRadius <= 0.0f) return false;
	const float p = std::clamp(progress, 0.0f, 1.0f);
	const float t = p * p * (3.0f - 2.0f * p);
	const float radius = std::lerp(sourceRadius, targetRadius, t);
	const float innerX = (std::max)(0.0f, 1.0f - radius / aspect);
	const float innerY = (std::max)(0.0f, 1.0f - radius);
	const float controlY = (std::min)(innerY, 0.5f * (source.y + destination.y) + 0.64f * (std::min)(1.0f, aspect));
	const Vector2 centerClip{
		std::clamp(std::lerp(source.x, destination.x, t), -innerX, innerX),
		std::clamp((1.0f-t)*(1.0f-t)*source.y + 2.0f*t*(1.0f-t)*controlY + t*t*destination.y, -innerY, innerY)
	};
	const auto centerView = inView(centerClip);
	float low = 0.0f, high = 1.0f;
	for (int i = 0; i < 16 && radiusFor(centerView, centerClip, high) <= radius; ++i) high *= 2.0f;
	for (int i = 0; i < 16; ++i) {
		const float next = (low + high) * 0.5f;
		if (radiusFor(centerView, centerClip, next) <= radius) low = next;
		else high = next;
	}
	if (!(low > 0.0f)) return false;
	const auto centerWorld = transform(centerView, camera.GetWorldMatrix());
	outWorld = sourceWorld;
	for (int row = 0; row < 3; ++row) for (int axis = 0; axis < 3; ++axis) outWorld.m[row][axis] *= low;
	const auto localOffset = transform({localCenter.x, localCenter.y, localCenter.z, 0.0f}, outWorld);
	outWorld.m[3][0] = centerWorld.x - localOffset.x;
	outWorld.m[3][1] = centerWorld.y - localOffset.y;
	outWorld.m[3][2] = centerWorld.z - localOffset.z;
	return std::isfinite(outWorld.m[3][0]) && std::isfinite(outWorld.m[3][1]) && std::isfinite(outWorld.m[3][2]);
}

void SceneUIRenderSystem::PrepareUpgradeSelectionSparkles() {
	ParticleEffectDesc effect;
	if (!ParticleEffectResource::LoadComponentParticleEffect("resources/particles/AvenueUpgradeSelectionSparkle.json", effect) ||
		effect.simulationType != ParticleSimulationType::kCPU || !std::isfinite(effect.emitter.frequency) ||
		effect.emitter.frequency <= 0.0f || !effect.emitter.count ||
		!TextureManager::GetInstance()->LoadTexture(effect.textureFilePath)) return;
	const auto& b = effect.behavior;
	upgradeSparkle_ = {effect.textureFilePath, std::clamp(effect.emitter.frequency, 0.06f, 1.0f),
		std::clamp(b.life.lifeTimeMin, 0.05f, 1.0f), std::clamp(b.life.lifeTimeMax, 0.05f, 1.0f),
		(std::min)(effect.emitter.count, 12u), b.color.startColorMin, b.color.startColorMax,
		b.color.endColorMin, b.color.endColorMax, {b.scale.startScaleMin.x, b.scale.startScaleMax.x},
		{b.scale.endScaleMin.x, b.scale.endScaleMax.x}, {b.motion.linear.baseVelocity.x, b.motion.linear.baseVelocity.y}};
}

void SceneUIRenderSystem::DrawUpgradeSelectionSparkles(const SceneDocument& document, const SceneMenuFrame& frame,
	float selectionSeconds, bool modelPerimeter, uint64_t selectedUpgradeItemId) const {
	const auto& style = upgradeSparkle_;
	if (style.texture.empty() || !std::isfinite(selectionSeconds) || selectionSeconds < 0.0f ||
		!frame.openSerial || frame.generation != document.GetContentGeneration() || frame.revision != document.GetRevision() ||
		!selectedUpgradeItemId || !TextureManager::GetInstance()->HasTexture(style.texture) ||
		std::find(frame.disabledItemIds.begin(), frame.disabledItemIds.end(), selectedUpgradeItemId) != frame.disabledItemIds.end()) return;
	const auto* panel = document.FindEntity(frame.panelId);
	const auto* upgrade = panel ? SceneEntityQuery::FindEnabledComponent(*panel, "UpgradeSelection") : nullptr;
	if (!upgrade || !std::any_of(upgrade->upgradeSlots.begin(), upgrade->upgradeSlots.end(),
		[&](const auto& slot) { return slot.itemEntityId == selectedUpgradeItemId; })) return;
	SceneUILayout::Layout layout;
	if (!SceneUILayout::Resolve(document, selectedUpgradeItemId, layout) || layout.canvasEntityId != frame.panelId ||
		layout.size.x <= 0.0f || layout.size.y <= 0.0f) return;
	const auto card = SceneUILayout::UnitQuadToClip(layout);
	const auto sample = [](uint32_t seed) {
		seed ^= seed >> 16;
		seed *= 0x7feb352du;
		seed ^= seed >> 15;
		return static_cast<float>(seed & 0xffffu) / 65535.0f;
	};
	const auto mix = [](const Vector4& a, const Vector4& b, float t) -> Vector4 {
		return {std::lerp(a.x,b.x,t),std::lerp(a.y,b.y,t),std::lerp(a.z,b.z,t),std::lerp(a.w,b.w,t)};
	};

	// 各外周点を独立した位相で明滅させ、選択直後から輪郭全体に光を残す。
	constexpr float kFullTurn = 6.2831853f;
	constexpr float kPixelsPerUnit = 56.0f;
	constexpr uint64_t kSparkleSpriteSlot = (std::numeric_limits<uint64_t>::max)() - 2;
	size_t spriteIndex = 0;
	SpriteCommon::GetInstance()->SetCommonRenderState(SpriteCommon::OutputTarget::Display, true);
	for (uint32_t i = 0; i < style.count; ++i) {
		const uint32_t seed = i * 19u + static_cast<uint32_t>(selectedUpgradeItemId);
		const float perimeter = (i + std::lerp(0.25f, 0.75f, sample(seed + 1))) / style.count;
		const float period = style.frequency + std::lerp(style.lifeMin, style.lifeMax, sample(seed + 2));
		const float phase = std::fmod(selectionSeconds, period) / period + sample(seed + 3);
		const float bright = 0.5f + 0.5f * std::cos(kFullTurn * phase);
		const float angle = kFullTurn * perimeter;
		const Vector2 direction{std::cos(angle), std::sin(angle)};
		const float drift = bright * style.velocity.y * kPixelsPerUnit;

		Vector2 point;
		if (modelPerimeter) {
			// 3Dの最大径は枠短辺の95%。光の中心をその外に置き、文字の領域を空ける。
			const float radius = 0.515f * (std::min)(layout.size.x, layout.size.y) + drift;
			point = {0.5f + direction.x * radius / layout.size.x, 0.5f + direction.y * radius / layout.size.y};
		} else {
			const float edge = 0.5f / (std::max)(std::abs(direction.x), std::abs(direction.y));
			point = {0.5f + direction.x * (edge + (8.0f + drift) / layout.size.x),
				0.5f + direction.y * (edge + (8.0f + drift) / layout.size.y)};
		}

		const float factor = sample(seed + 4);
		const float size = kPixelsPerUnit * std::lerp(std::lerp(style.endSize.x, style.endSize.y, factor),
			std::lerp(style.startSize.x, style.startSize.y, factor), bright);
		if (!std::isfinite(size) || size <= 0.0f) continue;
		const float width = size / layout.size.x;
		const float height = size / layout.size.y;
		auto* sprite = GetWeaponHudSprite(kSparkleSpriteSlot, style.texture, spriteIndex);
		if (!sprite) return;
		++spriteIndex;
		const auto quad = Multiply(MakeAffineMatrix({width, height, 1.0f}, Vector3{},
			{point.x - width * 0.5f, point.y - height * 0.5f, 0.0f}), card);
		const auto color = mix(mix(style.endColorMin, style.endColorMax, factor),
			mix(style.colorMin, style.colorMax, factor), bright);
		sprite->UpdateUI(quad, color);
		sprite->Draw();
	}
}

bool SceneUIRenderSystem::HasMenu(const SceneDocument& document, const SceneMenuFrame& frame) const {
	if (!frame.panelId || frame.generation != document.GetContentGeneration() || frame.revision != document.GetRevision()) return false;
	if (frame.visiblePanelIds.empty()) return !SceneUILayout::CollectPaintOrder(document, "ScreenOverlay", 0, nullptr, frame.panelId, &frame).empty();
	for (size_t i = MenuPaintStart(document, frame); i < frame.visiblePanelIds.size(); ++i) {
		if (!SceneUILayout::CollectPaintOrder(document, "ScreenOverlay", 0, nullptr, frame.visiblePanelIds[i], &frame).empty()) return true;
	}
	return false;
}
void SceneUIRenderSystem::DrawMenu(const SceneDocument& document, const SceneObjectSystem& objects,
	const SceneTextRenderSystem& texts, const SceneMenuFrame& frame, uint64_t presentedUpgradePanelId,
	const std::function<void()>& compositeUpgrade, float selectionSeconds, uint64_t selectedUpgradeItemId) const {
	if (!HasMenu(document, frame)) return;
	const auto drawPanel = [&](uint64_t id) {
		const auto groups = SceneUILayout::CollectPaintOrder(document, "ScreenOverlay", 0, nullptr, id, &frame);
		const auto* panel = compositeUpgrade && id == presentedUpgradePanelId ? document.FindEntity(id) : nullptr;
		const auto* upgrade = panel ? SceneEntityQuery::FindEnabledComponent(*panel, "UpgradeSelection") : nullptr;
		if (!upgrade) {
			DrawGroups(document, objects, texts, groups);
			return;
		}
		// 対象Panelの暗幕の後、文字の前に同じ主画面の三粒だけを差し込む。
		DrawGroups(document, objects, texts, groups, false, nullptr, nullptr, 1.0f, upgrade, UpgradeMenuPaint::Backdrop);
		compositeUpgrade();
		if (id == frame.panelId) DrawUpgradeSelectionSparkles(document, frame, selectionSeconds, true, selectedUpgradeItemId);
		DrawGroups(document, objects, texts, groups, false, nullptr, nullptr, 1.0f, upgrade, UpgradeMenuPaint::Foreground);
	};
	if (frame.visiblePanelIds.empty()) drawPanel(frame.panelId);
	else for (size_t i = MenuPaintStart(document, frame); i < frame.visiblePanelIds.size(); ++i) drawPanel(frame.visiblePanelIds[i]);
}

bool SceneUIRenderSystem::HasScreenOverlay(const SceneDocument& document) const {
	return !SceneUILayout::CollectPaintOrder(document, "ScreenOverlay", 0).empty();
}
