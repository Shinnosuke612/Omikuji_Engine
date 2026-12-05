// 役割: パーティクルエフェクトの編集UIと保存操作を実装する。
#include "ParticleEffectEditor.h"

#include <algorithm>
#include <array>
#include <random>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <utility>

#include "../externals/imgui/imgui.h"
#include "../externals/imgui/imgui_internal.h"
#include "../externals/nlohmann/json.hpp"
#include "../utility/EditableResourcePath.h"
#include "../utility/ResourceTextureCatalog.h"
#include "../utility/StringUtility.h"
#include "ParticleManager.h"

namespace {

	void CopyText(char* destination, size_t destinationSize, const std::string& source) {
		if (destination == nullptr || destinationSize == 0) {
			return;
		}

		strncpy_s(destination, destinationSize, source.c_str(), _TRUNCATE);
	}

bool CollapseMaxToMin(float& minValue, float& maxValue) {
	if (maxValue < minValue) {
		maxValue = minValue;
		return true;
	}
	return false;
}

bool DragVector3(const char* label, Vector3& value, float speed = 0.01f) {
	return ImGui::DragFloat3(label, &value.x, speed);
}

bool DragParticleScale(const char* label, Vector3& value, bool lockXZRatio) {
	if (!lockXZRatio) return DragVector3(label, value);
	// Zの手入力値は独立方式に戻すために保存し、固定中はXとYだけを編集する。
	float xy[] = {value.x, value.y};
	if (!ImGui::DragFloat2(label, xy, 0.01f)) return false;
	value.x = xy[0];
	value.y = xy[1];
	return true;
}

bool EditParticleColor(const char* label, Vector4& color) {
	return ImGui::ColorEdit4(label, &color.x,
		ImGuiColorEditFlags_Float | ImGuiColorEditFlags_DisplayRGB |
		ImGuiColorEditFlags_AlphaBar | ImGuiColorEditFlags_AlphaPreviewHalf);
}

bool ComboBlendMode(EditorLanguage language, const char* label, ParticleCommon::BlendMode& mode) {
	const char* items[] = {
		SelectEditorText(language, "なし", "None"),
		SelectEditorText(language, "通常", "Normal"),
		SelectEditorText(language, "加算", "Add"),
		SelectEditorText(language, "減算", "Subtract"),
		SelectEditorText(language, "乗算", "Multiply"),
		SelectEditorText(language, "スクリーン", "Screen")
	};
	int current = static_cast<int>(mode);

	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		mode = static_cast<ParticleCommon::BlendMode>(current);
		return true;
	}
	return false;
}

bool ComboSimulationType(EditorLanguage language, const char* label, ParticleSimulationType& type) {
	const char* items[] = {
		SelectEditorText(language, "CPU粒子", "CPU Particle"),
		SelectEditorText(language, "GPU粒子", "GPU Particle")
	};
	int current = type == ParticleSimulationType::kGPU ? 1 : 0;
	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		type = current == 1
			? ParticleSimulationType::kGPU
			: ParticleSimulationType::kCPU;
		return true;
	}
	return false;
}

void DrawGpuWorkInProgressNotices(EditorLanguage language, const ParticleEffectDesc& effect) {
	bool hasNotice = false;
	auto notice = [&](const char* japanese, const char* english) {
		if (!hasNotice) {
			ImGui::SeparatorText(SelectEditorText(language, "GPUプレビューの制限", "GPU Preview Limitations"));
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.75f, 0.25f, 1.0f));
			ImGui::TextWrapped("%s", SelectEditorText(language,
				"一部の保存設定はGPUプレビューで簡略表示されます。",
				"GPU preview approximates some saved settings."));
			ImGui::PopStyleColor();
			hasNotice = true;
		}
		ImGui::Bullet();
		ImGui::TextWrapped("%s", SelectEditorText(language, japanese, english));
	};

	if (effect.behavior.motion.wind.enabled &&
		(effect.behavior.motion.wind.turbulenceStrength != 0.0f ||
		 effect.behavior.motion.wind.enableBoundaryFalloff ||
		 effect.behavior.motion.wind.recoverOutsideField)) {
		notice("風は簡易計算です。境界減衰、速度復元、乱れはCPUと異なります。",
			"Wind is approximated on GPU; boundary falloff/recovery/turbulence are not exact yet.");
	}
	if (effect.behavior.color.mode == ParticleManager::ColorChangeMode::kRandomLoop) {
		notice("ランダムな色の繰り返しは保存できます。GPUプレビューでは再現しません。",
			"RandomLoop color is saved, but GPU preview does not apply it yet.");
	}
	if (effect.behavior.render.primitiveType != ParticleManager::PrimitiveType::kPlane) {
		notice("この形状はCPU粒子で描画されます。GPU粒子では平面で表示します。",
			"This shape is rendered by CPU particles. GPU particles use a plane.");
	}
	if (effect.behavior.render.cullMode != ParticleCommon::CullMode::kNone) {
		notice("GPUプレビューでは面をカリングしません。",
			"GPU Particle currently uses no culling.");
	}
	if (!effect.behavior.render.depthTest || effect.behavior.render.depthWrite) {
		notice("GPUプレビューでは深度テストが有効で、深度書き込みは無効です。",
			"GPU Particle currently uses depth test on and depth write off.");
	}
	if (effect.lightning.enabled) {
		notice("雷の設定は保存できます。GPUプレビューでは再現しません。",
			"Lightning is saved in the effect file, but it is not part of GPU Particle simulation.");
	}
}

bool ComboColorMode(EditorLanguage language, const char* label, ParticleManager::ColorChangeMode& mode) {
	const char* items[] = {
		SelectEditorText(language, "一定", "Constant"),
		SelectEditorText(language, "寿命に応じて変化", "Over Life"),
		SelectEditorText(language, "ランダムに繰り返す", "Random Loop")
	};
	int current = static_cast<int>(mode);

	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		mode = static_cast<ParticleManager::ColorChangeMode>(current);
		return true;
	}
	return false;
}

bool ComboMovementMode(EditorLanguage language, const char* label, ParticleManager::MovementMode& mode) {
	const char* items[] = {
		SelectEditorText(language, "直線移動", "Linear"),
		SelectEditorText(language, "渦の中心へ移動", "Vortex Inward")
	};
	int current = static_cast<int>(mode);

	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		mode = static_cast<ParticleManager::MovementMode>(current);
		return true;
	}
	return false;
}

bool ComboVortexAxis(const char* label, ParticleManager::VortexAxis& axis) {
	const char* items[] = { "X", "Y", "Z" };
	int current = static_cast<int>(axis);

	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		axis = static_cast<ParticleManager::VortexAxis>(current);
		return true;
	}
	return false;
}

bool ComboAlignmentAxis(const char* label, ParticleManager::ParticleAlignmentAxis& axis) {
	const char* items[] = { "X", "Y", "Z" };
	int current = static_cast<int>(axis);

	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		axis = static_cast<ParticleManager::ParticleAlignmentAxis>(current);
		return true;
	}
	return false;
}

bool DirectionButton(const char* label, Vector3& direction, const Vector3& value) {
	if (ImGui::Button(label)) {
		direction = value;
		return true;
	}
	return false;
}

bool ComboBillboardMode(EditorLanguage language, const char* label, ParticleManager::BillboardMode& mode) {
	const char* items[] = {
		SelectEditorText(language, "なし", "None"),
		SelectEditorText(language, "カメラを向く", "Billboard")
	};
	int current = static_cast<int>(mode);

	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		mode = static_cast<ParticleManager::BillboardMode>(current);
		return true;
	}
	return false;
}

bool ComboPrimitiveType(EditorLanguage language, const char* label, ParticleManager::PrimitiveType& type) {
	const char* items[] = {
		SelectEditorText(language, "平面", "Plane"),
		SelectEditorText(language, "リング", "Ring"),
		SelectEditorText(language, "円柱", "Cylinder"),
		SelectEditorText(language, "ランダム多角形", "Random Polygon")
	};
	int current = static_cast<int>(type);
	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		type = static_cast<ParticleManager::PrimitiveType>(current);
		return true;
	}
	return false;
}

bool ComboCullMode(EditorLanguage language, const char* label, ParticleCommon::CullMode& mode) {
	const char* items[] = {
		SelectEditorText(language, "なし", "None"),
		SelectEditorText(language, "背面", "Back"),
		SelectEditorText(language, "前面", "Front")
	};
	int current = static_cast<int>(mode);
	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		mode = static_cast<ParticleCommon::CullMode>(current);
		return true;
	}
	return false;
}

bool ComboRingUvMode(EditorLanguage language, const char* label, ParticleManager::RingUvMode& mode) {
	const char* items[] = {
		SelectEditorText(language, "横方向", "Horizontal"),
		SelectEditorText(language, "縦方向", "Vertical")
	};
	int current = static_cast<int>(mode);
	if (ImGui::Combo(label, &current, items, IM_ARRAYSIZE(items))) {
		mode = static_cast<ParticleManager::RingUvMode>(current);
		return true;
	}
	return false;
}

const char* FitFieldLabel(const char* label) {
	const auto* id = std::strstr(label, "###");
	const float fieldAndLabel = ImGui::CalcItemWidth() + ImGui::GetStyle().ItemInnerSpacing.x +
		ImGui::CalcTextSize(label, id).x;
	if (!id || fieldAndLabel <= ImGui::GetContentRegionAvail().x) return label;
	// 狭いドックではラベルを上段に移し、言語・改行に関係なく同じIDで編集する。
	ImGui::TextWrapped("%.*s", static_cast<int>(id - label), label);
	ImGui::SetNextItemWidth(-FLT_MIN);
	return id;
}

using PolygonDesc = ParticleManager::RandomPolygonDesc;

// Particle.VSと同じ、上から時計回りの頂点順。画面では下方向が正。
ImVec2 PolygonRay(bool triangle, int vertex) {
	static constexpr ImVec2 tri[] = {{0, -1}, {0.8660254f, 0.5f}, {-0.8660254f, 0.5f}};
	static constexpr ImVec2 quad[] = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}};
	return triangle ? tri[vertex] : quad[vertex];
}

ImVec2 PolygonPoint(ImVec2 center, ImVec2 ray, float distance, float side = 0.0f) {
	return {center.x + ray.x * distance - ray.y * side, center.y + ray.y * distance + ray.x * side};
}

void DrawPolygonSamples(const PolygonDesc& polygon) {
	// 見本ごとに同じ抽選値を保持し、スライダーやハンドルの変更だけを比較できるようにする。
	static const auto samples = [] {
		std::array<std::array<float, 4>, 8> values{};
		std::mt19937 rng(6521);
		std::uniform_real_distribution<float> unit(0.0f, 1.0f);
		for (auto& sample : values) {
			for (float& value : sample) value = unit(rng);
		}
		return values;
	}();
	const float width = (std::max)(1.0f, ImGui::GetContentRegionAvail().x);
	const int columns = std::clamp(static_cast<int>(width / (ImGui::GetFontSize() * 3.0f)), 1, 8);
	const float cell = (std::min)(width / columns, ImGui::GetFontSize() * 4.0f);
	const ImVec2 start = ImGui::GetCursorScreenPos();
	ImGui::Dummy({cell * columns, cell * ((8 + columns - 1) / columns)});
	auto* draw = ImGui::GetWindowDrawList();
	for (int n = 0; n < 8; ++n) {
		const bool triangle = ((n * 5 % 8) + 0.5f) / 8.0f < polygon.triangleRatio;
		const auto radii = polygon.SampleRadii(triangle, samples[n]);
		const int count = triangle ? 3 : 4;
		const ImVec2 center{start.x + (n % columns + 0.5f) * cell, start.y + (n / columns + 0.5f) * cell};
		ImVec2 points[4];
		for (int i = 0; i < count; ++i) points[i] = PolygonPoint(center, PolygonRay(triangle, i), cell * 0.22f * radii[i]);
		draw->AddConvexPolyFilled(points, count, ImGui::GetColorU32(ImGuiCol_Text));
	}
}

bool DrawPolygonHandles(PolygonDesc& polygon, bool triangle, EditorLanguage language) {
	const auto text = [language](const char* ja, const char* en) { return SelectEditorText(language, ja, en); };
	ImGui::PushID(triangle ? "TriangleRadii" : "QuadRadii");
	const int count = triangle ? 3 : 4;
	auto* state = ImGui::GetStateStorage();
	const auto selectionId = ImGui::GetID("SelectedHandle");
	int selected = state->GetInt(selectionId, 0);
	const float font = ImGui::GetFontSize();
	const float size = std::clamp(ImGui::GetContentRegionAvail().x, 1.0f, font * 14.0f);
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const ImVec2 center{start.x + size * 0.5f, start.y + size * 0.5f};
	const float scale = size * 0.21f;
	const float side = font * 0.34f;
	const ImVec2 mouse = ImGui::GetIO().MousePos;
	ImGui::InvisibleButton("##RadiusHandles", {size, size});
	const bool clicked = ImGui::IsItemClicked();
	const bool dragging = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
	const auto grabId = ImGui::GetID("GrabOffset");
	const auto dragId = ImGui::GetID("DraggingHandle");
	auto* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(start, {start.x + size, start.y + size}, ImGui::GetColorU32(ImGuiCol_FrameBg));
	ImVec2 inner[4], outer[4];
	for (int i = 0; i < count; ++i) {
		const Vector2 range = polygon.RadiusRange(triangle, i);
		inner[i] = PolygonPoint(center, PolygonRay(triangle, i), scale * range.x);
		outer[i] = PolygonPoint(center, PolygonRay(triangle, i), scale * range.y);
	}
	draw->AddConvexPolyFilled(outer, count, ImGui::GetColorU32(ImGuiCol_SliderGrabActive, 0.25f));
	for (int i = 0; i < count; ++i) {
		const int next = (i + 1) % count;
		draw->AddLine(outer[i], outer[next], ImGui::GetColorU32(ImGuiCol_SliderGrabActive));
		draw->AddLine(inner[i], inner[next], ImGui::GetColorU32(ImGuiCol_TextDisabled));
	}
	float nearest = font * font;
	int picked = -1;
	for (int i = 0; i < count; ++i) {
		const ImVec2 ray = PolygonRay(triangle, i);
		const auto range = polygon.RadiusRange(triangle, i);
		draw->AddLine(center, PolygonPoint(center, ray, scale * PolygonDesc::maxRadius), ImGui::GetColorU32(ImGuiCol_TextDisabled));
		for (int end = 0; end < 2; ++end) {
			const int id = 2 * i + end;
			// 左右にずらし、最短と最長が同じ値でも両方をつかめるようにする。
			const ImVec2 point = PolygonPoint(center, ray, scale * (end ? range.y : range.x), end ? side : -side);
			const auto ink = ImGui::GetColorU32(i == selected / 2 ? ImGuiCol_Text : ImGuiCol_SliderGrabActive);
			if (end) draw->AddRectFilled({point.x - side, point.y - side}, {point.x + side, point.y + side}, ink);
			else draw->AddCircleFilled(point, side, ink);
			const float dx = mouse.x - point.x, dy = mouse.y - point.y;
			const float distance = dx * dx + dy * dy;
			if (distance < nearest) { nearest = distance; picked = id; }
		}
	}
	if (clicked) {
		state->SetInt(dragId, picked);
		if (picked >= 0) {
			selected = picked;
			state->SetInt(selectionId, picked);
			const ImVec2 ray = PolygonRay(triangle, picked / 2);
			const auto range = polygon.RadiusRange(triangle, picked / 2);
			const float projection = ((mouse.x - center.x) * ray.x + (mouse.y - center.y) * ray.y) / scale;
			state->SetFloat(grabId, projection - (picked % 2 ? range.y : range.x));
		}
	}
	const int vertex = selected / 2;
	auto& custom = triangle ? polygon.triangleRanges[vertex] : polygon.quadRanges[vertex];
	Vector2 range = polygon.RadiusRange(triangle, vertex);
	bool changed = false;
	if (dragging && state->GetInt(dragId, -1) == selected) {
		const ImVec2 ray = PolygonRay(triangle, vertex);
		const float radius = ((mouse.x - center.x) * ray.x + (mouse.y - center.y) * ray.y) / scale - state->GetFloat(grabId);
		const bool outer = selected % 2 != 0;
		const float value = outer ? std::clamp(radius, range.x, PolygonDesc::maxRadius) : std::clamp(radius, PolygonDesc::minRadius, range.y);
		float& endpoint = outer ? range.y : range.x;
		if (endpoint != value) {
			endpoint = value;
			custom = range;
			changed = true;
		}
	}
	ImGui::Text(text("頂点 %d　最短 %.2f　最長 %.2f", "Vertex %d   Min %.2f   Max %.2f"), vertex + 1, range.x, range.y);
	ImGui::BeginDisabled(!custom);
	if (ImGui::Button(text("この頂点を共通設定に戻す###UseVariation", "Use common variation for this vertex###UseVariation"))) {
		custom.reset();
		changed = true;
	}
	ImGui::EndDisabled();
	ImGui::PopID();
	return changed;
}

bool DrawRandomPolygon(PolygonDesc& polygon, EditorLanguage language) {
	const auto text = [language](const char* ja, const char* en) { return SelectEditorText(language, ja, en); };
	float percent = polygon.triangleRatio * 100.0f;
	bool changed = ImGui::SliderFloat(FitFieldLabel(text("三角形の割合###TriangleRatio", "Triangle share###TriangleRatio")),
		&percent, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
	if (changed) polygon.triangleRatio = percent / 100.0f;
	changed |= ImGui::SliderFloat(FitFieldLabel(text("輪郭のばらつき###OutlineVariation", "Outline variation###OutlineVariation")),
		&polygon.variation, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::Text(text("固定見本　三角形 %.0f%%・四角形 %.0f%%", "Fixed samples   Triangles %.0f%% / Quads %.0f%%"), percent, 100.0f - percent);
	DrawPolygonSamples(polygon);
	if (ImGui::TreeNode(text("頂点を個別に調整###PolygonVertices", "Adjust individual vertices###PolygonVertices"))) {
		ImGui::TextWrapped("%s", text("丸が最短、四角が最長です。点をドラッグすると、その頂点だけ共通のばらつきから独立します。正多角形の半径が1です。",
			"Drag a circle for the minimum or a square for the maximum. That vertex then uses its own range. A regular polygon's radius is 1."));
		if (ImGui::BeginTabBar("PolygonShapes")) {
			if (ImGui::BeginTabItem(text("三角形###Triangle", "Triangle###Triangle"))) {
				changed |= DrawPolygonHandles(polygon, true, language);
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem(text("四角形###Quad", "Quadrilateral###Quad"))) {
				changed |= DrawPolygonHandles(polygon, false, language);
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
		ImGui::TreePop();
	}
	return changed;
}

bool DrawDetailedSettings(ParticleEffectDesc& effect, EditorLanguage language) {
	const auto text = [language](const char* ja, const char* en) { return SelectEditorText(language, ja, en); };
	bool changed = false;
	changed |= ComboBlendMode(language, FitFieldLabel(text("合成方式###BlendMode", "BlendMode###BlendMode")), effect.blendMode);

	if (ImGui::CollapsingHeader(text("エミッター###Emitter", "Emitter###Emitter"))) {
		changed |= ImGui::DragFloat3(FitFieldLabel(text("発生位置###Translate", "Translate###Translate")), &effect.emitter.translate.x, 0.05f);
		if (!effect.behavior.life.isLooping) {
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("発生間隔（秒）###Frequency", "Frequency###Frequency")),
				&effect.emitter.frequency,
				0.001f,
				1.0f / 60.0f,
				10.0f
			);
			if (effect.emitter.frequency <= 0.0f) {
				effect.emitter.frequency = 1.0f / 60.0f;
				changed = true;
			}
		}
	}

	if (ImGui::CollapsingHeader(text("雷###Lightning", "Lightning###Lightning"))) {
		changed |= ImGui::Checkbox(text("雷を有効化###Enable Lightning", "Enable Lightning###Enable Lightning"), &effect.lightning.enabled);
		if (effect.lightning.enabled) {
			ImGui::TextDisabled(text("オフセットはエミッター位置を基準にします。", "Offsets are relative to the emitter position."));
			changed |= ImGui::DragFloat3(
				FitFieldLabel(text("開始オフセット###Start Offset", "Start Offset###Start Offset")),
				&effect.lightning.startOffset.x,
				0.05f
			);
			changed |= ImGui::DragFloat3(
				FitFieldLabel(text("終了オフセット###End Offset", "End Offset###End Offset")),
				&effect.lightning.endOffset.x,
				0.05f
			);
			changed |= ImGui::DragFloat3(
				FitFieldLabel(text("ランダム幅###Random Range", "Random Range###Random Range")),
				&effect.lightning.randomRange.x,
				0.05f,
				0.0f,
				100.0f
			);
			changed |= ImGui::ColorEdit4(
				FitFieldLabel(text("中心色###Core Color", "Core Color###Core Color")),
				&effect.lightning.coreColor.x,
				ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR
			);
			changed |= ImGui::ColorEdit4(
				FitFieldLabel(text("枝の色###Branch Color", "Branch Color###Branch Color")),
				&effect.lightning.branchColor.x,
				ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("太さ###Thickness", "Thickness###Thickness")),
				&effect.lightning.thickness,
				0.001f,
				0.001f,
				1.0f,
				"%.3f"
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("継続時間###Duration", "Duration###Duration")),
				&effect.lightning.duration,
				0.01f,
				0.01f,
				5.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("揺らぎ###Jitter", "Jitter###Jitter")),
				&effect.lightning.jitter,
				0.01f,
				0.0f,
				10.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("枝の長さ###Branch Length", "Branch Length###Branch Length")),
				&effect.lightning.branchLength,
				0.01f,
				0.0f,
				10.0f
			);
			changed |= ImGui::SliderFloat(
				FitFieldLabel(text("分岐確率###Branch Probability", "Branch Probability###Branch Probability")),
				&effect.lightning.branchProbability,
				0.0f,
				1.0f
			);
			int segmentCount = static_cast<int>(effect.lightning.segmentCount);
			if (ImGui::SliderInt(FitFieldLabel(text("分割数###Segments", "Segments###Segments")), &segmentCount, 1, 64)) {
				effect.lightning.segmentCount =
					static_cast<uint32_t>(std::clamp(segmentCount, 1, 64));
				changed = true;
			}

			ImGui::SeparatorText(text("露出フラッシュ", "Exposure Flash"));
			changed |= ImGui::Checkbox(
				text("露出を一時変更###Flash Exposure", "Flash Exposure###Flash Exposure"),
				&effect.lightning.flashExposure
			);
			if (effect.lightning.flashExposure) {
				changed |= ImGui::DragFloat(
					FitFieldLabel(text("フラッシュ露出###Flash Exposure Value", "Flash Exposure Value###Flash Exposure Value")),
					&effect.lightning.flashExposureValue,
					0.01f,
					0.01f,
					20.0f
				);
				changed |= ImGui::DragFloat(
					FitFieldLabel(text("戻る速さ###Return Speed", "Return Speed###Return Speed")),
					&effect.lightning.flashReturnSpeed,
					0.01f,
					0.01f,
					100.0f
				);
			}
		}
	}

	if (ImGui::CollapsingHeader(text("寿命###Life", "Life###Life"))) {
		changed |= ImGui::Checkbox(text("ループ###Loop", "Loop###Loop"), &effect.behavior.life.isLooping);
		if (effect.behavior.life.isLooping) {
			changed |= ImGui::Checkbox(
				text("往復再生###LoopPingPong", "LoopPingPong###LoopPingPong"),
				&effect.behavior.life.loopPingPong
			);
		}
		else {
			changed |= ImGui::Checkbox(text("寿命に応じてフェード###EnableLifeFade", "EnableLifeFade###EnableLifeFade"), &effect.behavior.life.enableLifeFade);
			changed |= ImGui::DragFloat(FitFieldLabel(text("フェード開始割合###FadeOutStartRatio", "FadeOutStartRatio###FadeOutStartRatio")), &effect.behavior.life.fadeOutStartRatio, 0.01f, 0.0f, 0.99f);
		}
	}

	if (ImGui::CollapsingHeader(text("大きさ###Scale", "Scale###Scale"))) {
		auto& scale = effect.behavior.scale;
		changed |= ImGui::Checkbox(text("寿命に応じて拡縮###EnableScaleOverLife", "EnableScaleOverLife###EnableScaleOverLife"), &scale.enableScaleOverLife);
		const char* endMin = scale.lockXZRatio
			? text("終了サイズの最小（幅X・高さY）###EndScaleMinXY", "Minimum End Scale (XY)###EndScaleMinXY")
			: text("終了サイズの最小###EndScaleMin", "EndScaleMin###EndScaleMin");
		const char* endMax = scale.lockXZRatio
			? text("終了サイズの最大（幅X・高さY）###EndScaleMaxXY", "Maximum End Scale (XY)###EndScaleMaxXY")
			: text("終了サイズの最大###EndScaleMax", "EndScaleMax###EndScaleMax");
		changed |= DragParticleScale(FitFieldLabel(endMin), scale.endScaleMin, scale.lockXZRatio);
		changed |= DragParticleScale(FitFieldLabel(endMax), scale.endScaleMax, scale.lockXZRatio);
	}

	if (ImGui::CollapsingHeader(text("回転###Rotation", "Rotation###Rotation"))) {
		changed |= DragVector3(FitFieldLabel(text("初期回転の最小###InitialRotationMin", "InitialRotationMin###InitialRotationMin")), effect.behavior.rotation.initialRotationMin, 0.01f);
		changed |= DragVector3(FitFieldLabel(text("初期回転の最大###InitialRotationMax", "InitialRotationMax###InitialRotationMax")), effect.behavior.rotation.initialRotationMax, 0.01f);
		changed |= ImGui::Checkbox(
			text("時間経過で回転###RotationOverTime", "RotationOverTime###RotationOverTime"),
			&effect.behavior.rotation.enableRotationOverTime
		);
		if (effect.behavior.rotation.enableRotationOverTime) {
			changed |= DragVector3(
				FitFieldLabel(text("回転速度###RotationSpeed", "RotationSpeed###RotationSpeed")),
				effect.behavior.rotation.rotationSpeed,
				0.01f
			);
		}
		changed |= ImGui::Checkbox(
			text("進行方向に揃える###AlignToVelocity", "AlignToVelocity###AlignToVelocity"),
			&effect.behavior.rotation.alignToVelocity
		);
		if (effect.behavior.rotation.alignToVelocity) {
			changed |= ComboAlignmentAxis(FitFieldLabel(text("揃える軸###AlignAxis", "AlignAxis###AlignAxis")), effect.behavior.rotation.alignAxis);
		}
	}

	if (ImGui::CollapsingHeader(text("動き###Motion", "Motion###Motion"))) {
		changed |= ComboMovementMode(language, FitFieldLabel(text("移動方式###MovementMode", "MovementMode###MovementMode")), effect.behavior.motion.mode);

		if (ImGui::TreeNode(text("直線移動###Linear", "Linear###Linear"))) {
			changed |= DragVector3(FitFieldLabel(text("基本速度###BaseVelocity", "BaseVelocity###BaseVelocity")), effect.behavior.motion.linear.baseVelocity, 0.05f);
			changed |= DragVector3(FitFieldLabel(text("速度のランダム幅###VelocityRandomRange", "VelocityRandomRange###VelocityRandomRange")), effect.behavior.motion.linear.velocityRandomRange, 0.05f);
			changed |= ImGui::Checkbox(text("加速度を有効化###EnableAcceleration", "EnableAcceleration###EnableAcceleration"), &effect.behavior.motion.linear.enableAcceleration);
			if (effect.behavior.motion.linear.enableAcceleration) {
				changed |= DragVector3(FitFieldLabel(text("基本加速度###BaseAcceleration", "BaseAcceleration###BaseAcceleration")), effect.behavior.motion.linear.baseAcceleration, 0.01f);
				changed |= DragVector3(FitFieldLabel(text("加速度のランダム幅###AccelerationRandomRange", "AccelerationRandomRange###AccelerationRandomRange")), effect.behavior.motion.linear.accelerationRandomRange, 0.01f);
			}
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(text("揺れ###Sway", "Sway###Sway"))) {
			changed |= ImGui::DragFloat(FitFieldLabel(text("振幅###Amplitude", "Amplitude###Amplitude")), &effect.behavior.motion.sway.amplitude, 0.01f, 0.0f, 100.0f);
			changed |= ImGui::DragFloat(FitFieldLabel(text("発生間隔（秒）###Frequency", "Frequency###Frequency")), &effect.behavior.motion.sway.frequency, 0.01f, 0.0f, 100.0f);
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(text("渦###Vortex", "Vortex###Vortex"))) {
			auto& vortex = effect.behavior.motion.vortex;
			changed |= ImGui::Checkbox(
				text("エミッター位置を基準###UseEmitterOffset", "UseEmitterOffset###UseEmitterOffset"),
				&vortex.useEmitterOffset
			);
			changed |= DragVector3(
				vortex.useEmitterOffset ? text("中心オフセット###CenterOffset", "CenterOffset###CenterOffset") : text("ワールド中心###WorldCenter", "WorldCenter###WorldCenter"),
				vortex.center,
				0.05f
			);
			changed |= ComboVortexAxis(FitFieldLabel(text("軸###Axis", "Axis###Axis")), vortex.axis);

			bool rangeCollapsed = false;
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("角速度の最小###AngularSpeedMin", "AngularSpeedMin###AngularSpeedMin")),
				&vortex.angularSpeedMin,
				0.01f,
				-100.0f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("角速度の最大###AngularSpeedMax", "AngularSpeedMax###AngularSpeedMax")),
				&vortex.angularSpeedMax,
				0.01f,
				-100.0f,
				100.0f
			);
			rangeCollapsed |= CollapseMaxToMin(
				vortex.angularSpeedMin,
				vortex.angularSpeedMax
			);

			changed |= ImGui::DragFloat(
				FitFieldLabel(text("内向き速度の最小###InwardSpeedMin", "InwardSpeedMin###InwardSpeedMin")),
				&vortex.inwardSpeedMin,
				0.01f,
				-100.0f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("内向き速度の最大###InwardSpeedMax", "InwardSpeedMax###InwardSpeedMax")),
				&vortex.inwardSpeedMax,
				0.01f,
				-100.0f,
				100.0f
			);
			rangeCollapsed |= CollapseMaxToMin(
				vortex.inwardSpeedMin,
				vortex.inwardSpeedMax
			);

			changed |= ImGui::DragFloat(
				FitFieldLabel(text("縦方向速度の最小###VerticalSpeedMin", "VerticalSpeedMin###VerticalSpeedMin")),
				&vortex.verticalSpeedMin,
				0.01f,
				-100.0f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("縦方向速度の最大###VerticalSpeedMax", "VerticalSpeedMax###VerticalSpeedMax")),
				&vortex.verticalSpeedMax,
				0.01f,
				-100.0f,
				100.0f
			);
			rangeCollapsed |= CollapseMaxToMin(
				vortex.verticalSpeedMin,
				vortex.verticalSpeedMax
			);
			if (rangeCollapsed) {
				changed = true;
				ImGui::TextDisabled(text("渦の最大値を最小値に揃えました。", "Max collapsed to Min for inverted vortex range."));
			}
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(text("点の力場###Point Field", "Point Field###Point Field"))) {
			auto& field = effect.behavior.motion.pointField;
			changed |= ImGui::Checkbox(text("有効###EnabledPointField", "Enabled###EnabledPointField"), &field.enabled);
			changed |= ImGui::Checkbox(text("エミッター位置を基準###UseEmitterOffsetPointField", "UseEmitterOffset###UseEmitterOffsetPointField"), &field.useEmitterOffset);
			changed |= DragVector3(
				field.useEmitterOffset ? text("中心オフセット###CenterOffsetPointField", "CenterOffset###CenterOffsetPointField") : text("ワールド中心###WorldCenterPointField", "WorldCenter###WorldCenterPointField"),
				field.center,
				0.05f
			);
			changed |= ImGui::DragFloat(FitFieldLabel(text("半径###RadiusPointField", "Radius###RadiusPointField")), &field.radius, 0.05f, 0.0f, 10000.0f);
			changed |= ImGui::DragFloat(FitFieldLabel(text("引力###AttractionPointField", "Attraction###AttractionPointField")), &field.attractionStrength, 0.05f, -1000.0f, 1000.0f);
			changed |= ImGui::DragFloat(FitFieldLabel(text("斥力###RepulsionPointField", "Repulsion###RepulsionPointField")), &field.repulsionStrength, 0.05f, -1000.0f, 1000.0f);
			changed |= ImGui::DragFloat(FitFieldLabel(text("公転の強さ###OrbitPointField", "Orbit###OrbitPointField")), &field.orbitStrength, 0.05f, -1000.0f, 1000.0f);
			changed |= DragVector3(FitFieldLabel(text("公転軸###OrbitAxisPointField", "OrbitAxis###OrbitAxisPointField")), field.orbitAxis, 0.01f);
			changed |= DirectionButton("+X##PointField", field.orbitAxis, { 1.0f, 0.0f, 0.0f });
			ImGui::SameLine();
			changed |= DirectionButton("+Y##PointField", field.orbitAxis, { 0.0f, 1.0f, 0.0f });
			ImGui::SameLine();
			changed |= DirectionButton("+Z##PointField", field.orbitAxis, { 0.0f, 0.0f, 1.0f });
			changed |= ImGui::DragFloat(FitFieldLabel(text("距離減衰###FalloffPointField", "Falloff###FalloffPointField")), &field.falloff, 0.01f, 0.0f, 16.0f);
			changed |= ImGui::DragFloat(FitFieldLabel(text("減衰###DampingPointField", "Damping###DampingPointField")), &field.damping, 0.01f, 0.0f, 100.0f);
			ImGui::TextDisabled(text("点の力場は直線移動の速度に作用します。", "Point Field affects Linear movement velocity."));
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(text("風の力場###Wind Field", "Wind Field###Wind Field"))) {
			auto& wind = effect.behavior.motion.wind;

			changed |= ImGui::Checkbox(text("有効###Enabled", "Enabled###Enabled"), &wind.enabled);
			changed |= ImGui::Checkbox(text("エミッター位置を基準###UseEmitterOffset", "UseEmitterOffset###UseEmitterOffset"), &wind.useEmitterOffset);
			changed |= DragVector3(
				wind.useEmitterOffset ? text("中心オフセット###CenterOffset", "CenterOffset###CenterOffset") : text("ワールド中心###WorldCenter", "WorldCenter###WorldCenter"),
				wind.center,
				0.05f
			);
			changed |= DragVector3(FitFieldLabel(text("力場の大きさ###FieldSize", "FieldSize###FieldSize")), wind.size, 0.05f);
			if (wind.size.x < 0.0f || wind.size.y < 0.0f || wind.size.z < 0.0f) {
				wind.size.x = (std::max)(wind.size.x, 0.0f);
				wind.size.y = (std::max)(wind.size.y, 0.0f);
				wind.size.z = (std::max)(wind.size.z, 0.0f);
				changed = true;
			}
			changed |= DragVector3(FitFieldLabel(text("方向###Direction", "Direction###Direction")), wind.direction, 0.01f);

			changed |= DirectionButton("+X", wind.direction, { 1.0f, 0.0f, 0.0f });
			ImGui::SameLine();
			changed |= DirectionButton("-X", wind.direction, { -1.0f, 0.0f, 0.0f });
			ImGui::SameLine();
			changed |= DirectionButton("+Y", wind.direction, { 0.0f, 1.0f, 0.0f });
			ImGui::SameLine();
			changed |= DirectionButton("-Y", wind.direction, { 0.0f, -1.0f, 0.0f });
			ImGui::SameLine();
			changed |= DirectionButton("+Z", wind.direction, { 0.0f, 0.0f, 1.0f });
			ImGui::SameLine();
			changed |= DirectionButton("-Z", wind.direction, { 0.0f, 0.0f, -1.0f });

			changed |= ImGui::DragFloat(FitFieldLabel(text("強さ###Strength", "Strength###Strength")), &wind.strength, 0.05f, -100.0f, 100.0f);
			changed |= ImGui::Checkbox(text("速度をなめらかに変更###SmoothVelocity", "SmoothVelocity###SmoothVelocity"), &wind.smoothVelocity);
			if (wind.smoothVelocity) {
				changed |= ImGui::DragFloat(FitFieldLabel(text("加速度###Acceleration", "Acceleration###Acceleration")), &wind.acceleration, 0.05f, 0.0f, 1000.0f);
				changed |= ImGui::Checkbox(text("力場の外で速度を復元###RecoverOutsideField", "RecoverOutsideField###RecoverOutsideField"), &wind.recoverOutsideField);
				if (wind.recoverOutsideField) {
					changed |= ImGui::DragFloat(FitFieldLabel(text("減速度###Deceleration", "Deceleration###Deceleration")), &wind.deceleration, 0.05f, 0.0f, 1000.0f);
				}
			}
			changed |= ImGui::Checkbox(text("境界で減衰###BoundaryFalloff", "BoundaryFalloff###BoundaryFalloff"), &wind.enableBoundaryFalloff);
			if (wind.enableBoundaryFalloff) {
				changed |= ImGui::DragFloat(FitFieldLabel(text("減衰距離###FalloffDistance", "FalloffDistance###FalloffDistance")), &wind.boundaryFalloff, 0.05f, 0.0f, 1000.0f);
			}
			changed |= ImGui::DragFloat(FitFieldLabel(text("乱れの強さ###TurbulenceStrength", "TurbulenceStrength###TurbulenceStrength")), &wind.turbulenceStrength, 0.01f, 0.0f, 100.0f);
			changed |= ImGui::DragFloat(FitFieldLabel(text("乱れの頻度###TurbulenceFrequency", "TurbulenceFrequency###TurbulenceFrequency")), &wind.turbulenceFrequency, 0.01f, 0.0f, 100.0f);
			changed |= ImGui::DragFloat(FitFieldLabel(text("乱れの大きさ###TurbulenceScale", "TurbulenceScale###TurbulenceScale")), &wind.turbulenceScale, 0.001f, 0.0f, 100.0f);

			if (ImGui::Button(text("雨向けの風を設定###Rain Wind Preset", "Rain Wind Preset###Rain Wind Preset"))) {
				changed = true;
				wind.enabled = true;
				wind.useEmitterOffset = true;
				wind.center = { 0.0f, -15.0f, 0.0f };
				wind.size = { 100.0f, 32.0f, 100.0f };
				wind.direction = { 1.0f, 0.0f, 0.25f };
				wind.strength = 3.0f;
				wind.smoothVelocity = true;
				wind.acceleration = 7.0f;
				wind.recoverOutsideField = true;
				wind.deceleration = 3.5f;
				wind.enableBoundaryFalloff = true;
				wind.boundaryFalloff = 3.0f;
				wind.turbulenceStrength = 0.8f;
				wind.turbulenceFrequency = 2.2f;
				wind.turbulenceScale = 0.06f;
			}

			ImGui::TreePop();
		}
	}

	if (ImGui::CollapsingHeader(text("色###Color", "Color###Color"))) {
		changed |= ComboColorMode(language, FitFieldLabel(text("色の変化方式###ColorMode", "ColorMode###ColorMode")), effect.behavior.color.mode);
		auto& color = effect.behavior.color;
		const char* samplingChoices[] = {text("RGBAを個別に抽選", "Sample RGBA independently"), text("2色の間を補間", "Interpolate between two colors")};
		int sampling = color.interpolateRange ? 1 : 0;
		if (ImGui::Combo(FitFieldLabel(text("色の抽選方式###ColorSampling", "Color sampling###ColorSampling")),
			&sampling, samplingChoices, IM_ARRAYSIZE(samplingChoices))) {
			color.interpolateRange = sampling == 1;
			changed = true;
		}

		changed |= EditParticleColor(FitFieldLabel(color.interpolateRange ? text("開始色 A###StartColorMin", "Start color A###StartColorMin")
			: text("開始色の最小###StartColorMin", "StartColorMin###StartColorMin")), color.startColorMin);
		changed |= EditParticleColor(FitFieldLabel(color.interpolateRange ? text("開始色 B###StartColorMax", "Start color B###StartColorMax")
			: text("開始色の最大###StartColorMax", "StartColorMax###StartColorMax")), color.startColorMax);
		changed |= EditParticleColor(FitFieldLabel(color.interpolateRange ? text("終了色 A###EndColorMin", "End color A###EndColorMin")
			: text("終了色の最小###EndColorMin", "EndColorMin###EndColorMin")), color.endColorMin);
		changed |= EditParticleColor(FitFieldLabel(color.interpolateRange ? text("終了色 B###EndColorMax", "End color B###EndColorMax")
			: text("終了色の最大###EndColorMax", "EndColorMax###EndColorMax")), color.endColorMax);

		changed |= EditParticleColor(FitFieldLabel(color.interpolateRange ? text("ランダム色 A###RandomColorMin", "Random color A###RandomColorMin")
			: text("ランダム色の最小###RandomColorMin", "RandomColorMin###RandomColorMin")), color.randomColorMin);
		changed |= EditParticleColor(FitFieldLabel(color.interpolateRange ? text("ランダム色 B###RandomColorMax", "Random color B###RandomColorMax")
			: text("ランダム色の最大###RandomColorMax", "RandomColorMax###RandomColorMax")), color.randomColorMax);

		changed |= ImGui::DragFloat(FitFieldLabel(text("色変化間隔の最小###RandomColorIntervalMin", "RandomColorIntervalMin###RandomColorIntervalMin")), &effect.behavior.color.randomColorChangeIntervalMin, 0.01f, 0.001f, 10.0f);
		changed |= ImGui::DragFloat(FitFieldLabel(text("色変化間隔の最大###RandomColorIntervalMax", "RandomColorIntervalMax###RandomColorIntervalMax")), &effect.behavior.color.randomColorChangeIntervalMax, 0.01f, 0.001f, 10.0f);
		changed |= ImGui::DragFloat(FitFieldLabel(text("色の補間速度###RandomColorLerpSpeed", "RandomColorLerpSpeed###RandomColorLerpSpeed")), &effect.behavior.color.randomColorLerpSpeed, 0.01f, 0.0f, 100.0f);
	}

	if (ImGui::CollapsingHeader(text("描画###Render", "Render###Render"))) {
		changed |= ComboBillboardMode(language, FitFieldLabel(text("ビルボード方式###BillboardMode", "BillboardMode###BillboardMode")), effect.behavior.render.billboardMode);
		changed |= ComboPrimitiveType(language, FitFieldLabel(text("形状###PrimitiveType", "PrimitiveType###PrimitiveType")), effect.behavior.render.primitiveType);
		if (effect.behavior.render.primitiveType == ParticleManager::PrimitiveType::kRandomPolygon &&
			effect.simulationType == ParticleSimulationType::kCPU) {
			changed |= DrawRandomPolygon(effect.behavior.render.polygon, language);
		}
		changed |= ImGui::DragFloat2(
			FitFieldLabel(text("UVスクロール速度###UVScrollSpeed", "UVScrollSpeed###UVScrollSpeed")),
			&effect.behavior.render.uvScrollSpeed.x,
			0.01f
		);
		changed |= ImGui::Checkbox(text("Uを反転###FlipU", "FlipU###FlipU"), &effect.behavior.render.flipU);
		ImGui::SameLine();
		changed |= ImGui::Checkbox(text("Vを反転###FlipV", "FlipV###FlipV"), &effect.behavior.render.flipV);
		changed |= ImGui::SliderFloat(
			FitFieldLabel(text("透明部分のしきい値###AlphaCutoff", "AlphaCutoff###AlphaCutoff")),
			&effect.behavior.render.alphaCutoff,
			0.0f,
			1.0f
		);
		changed |= ImGui::SliderFloat(
			FitFieldLabel(text("発光強度###Emissive", "Emissive###Emissive")),
			&effect.behavior.render.emissiveIntensity,
			0.0f,
			20.0f
		);
		changed |= ComboCullMode(language, FitFieldLabel(text("面のカリング###CullMode", "CullMode###CullMode")), effect.behavior.render.cullMode);
		changed |= ImGui::Checkbox(text("深度テスト###DepthTest", "DepthTest###DepthTest"), &effect.behavior.render.depthTest);
		ImGui::SameLine();
		changed |= ImGui::Checkbox(text("深度を書き込む###DepthWrite", "DepthWrite###DepthWrite"), &effect.behavior.render.depthWrite);

		if (effect.behavior.render.primitiveType == ParticleManager::PrimitiveType::kRing) {
			int divisions = static_cast<int>(effect.behavior.render.ring.divisions);
			if (ImGui::DragInt(FitFieldLabel(text("リング分割数###RingDivisions", "RingDivisions###RingDivisions")), &divisions, 1, 3, 256)) {
				changed = true;
				effect.behavior.render.ring.divisions =
					static_cast<uint32_t>(std::clamp(divisions, 3, 256));
			}
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("外半径###OuterRadius", "OuterRadius###OuterRadius")),
				&effect.behavior.render.ring.outerRadius,
				0.01f,
				0.001f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("内半径###InnerRadius", "InnerRadius###InnerRadius")),
				&effect.behavior.render.ring.innerRadius,
				0.01f,
				0.0f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("開始角度###StartAngle", "StartAngle###StartAngle")),
				&effect.behavior.render.ring.startAngle,
				0.01f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("終了角度###EndAngle", "EndAngle###EndAngle")),
				&effect.behavior.render.ring.endAngle,
				0.01f
			);
			changed |= ImGui::ColorEdit4(
				FitFieldLabel(text("外側の色###OuterColor", "OuterColor###OuterColor")),
				&effect.behavior.render.ring.outerColor.x
			);
			changed |= ImGui::ColorEdit4(
				FitFieldLabel(text("内側の色###InnerColor", "InnerColor###InnerColor")),
				&effect.behavior.render.ring.innerColor.x
			);
			changed |= ComboRingUvMode(language, FitFieldLabel(text("リングのUV方向###RingUV", "RingUV###RingUV")), effect.behavior.render.ring.uvMode);
		}
		else if (
			effect.behavior.render.primitiveType ==
			ParticleManager::PrimitiveType::kCylinder
		) {
			int divisions = static_cast<int>(effect.behavior.render.cylinder.divisions);
			if (ImGui::DragInt(FitFieldLabel(text("円柱分割数###CylinderDivisions", "CylinderDivisions###CylinderDivisions")), &divisions, 1, 3, 256)) {
				changed = true;
				effect.behavior.render.cylinder.divisions =
					static_cast<uint32_t>(std::clamp(divisions, 3, 256));
			}
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("上面の半径###TopRadius", "TopRadius###TopRadius")),
				&effect.behavior.render.cylinder.topRadius,
				0.01f,
				0.0f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("下面の半径###BottomRadius", "BottomRadius###BottomRadius")),
				&effect.behavior.render.cylinder.bottomRadius,
				0.01f,
				0.0f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("高さ###Height", "Height###Height")),
				&effect.behavior.render.cylinder.height,
				0.01f,
				0.001f,
				100.0f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("円柱の開始角度###CylinderStartAngle", "CylinderStartAngle###CylinderStartAngle")),
				&effect.behavior.render.cylinder.startAngle,
				0.01f
			);
			changed |= ImGui::DragFloat(
				FitFieldLabel(text("円柱の終了角度###CylinderEndAngle", "CylinderEndAngle###CylinderEndAngle")),
				&effect.behavior.render.cylinder.endAngle,
				0.01f
			);
			changed |= ImGui::ColorEdit4(
				FitFieldLabel(text("上側の色###TopColor", "TopColor###TopColor")),
				&effect.behavior.render.cylinder.topColor.x
			);
			changed |= ImGui::ColorEdit4(
				FitFieldLabel(text("下側の色###BottomColor", "BottomColor###BottomColor")),
				&effect.behavior.render.cylinder.bottomColor.x
			);
			changed |= ComboRingUvMode(language,
				FitFieldLabel(text("円柱のUV方向###CylinderUV", "CylinderUV###CylinderUV")),
				effect.behavior.render.cylinder.uvMode
			);
		}
	}

	return changed;
}

} // namespace

ParticleEffectEditSession::Result ParticleEffectEditSession::Open(const std::string& filePath, bool discardUnsaved) {
	if (dirty_ && !discardUnsaved) return Result::Dirty;
	try {
		if (filePath.empty() || filePath.find('\0') != std::string::npos) return Result::InvalidAsset;
		std::error_code error;
		const auto resources = std::filesystem::canonical(EditableResourcePath::Resolve("resources"), error);
		if (error) return Result::InvalidAsset;
		const auto resolved = std::filesystem::canonical(EditableResourcePath::Resolve(StringUtility::ToPath(filePath)), error);
		const auto relative = resolved.lexically_relative(resources / "particles");
		if (error || relative.empty() || *relative.begin() == ".." || resolved.extension() != ".json" ||
			!std::filesystem::is_regular_file(resolved, error)) return Result::InvalidAsset;

		std::string before;
		if (!EditableResourcePath::ReadTextFile(resolved, before)) return Result::InvalidAsset;
		// 汎用Loadは省略値で任意のJSONも読めるため、既存の素材レシピであることを先に照合する。
		const auto json = nlohmann::json::parse(before, nullptr, false);
		auto assetPath = StringUtility::ToUtf8(std::filesystem::path("resources/particles") / relative);
		ParticleEffectDesc draft;
		ExtendedDraft extended;
		const auto kind = ParticleEffectResource::ReadEffectKind(assetPath);
		if (kind == ParticleEffectKind::WeaponTrail) {
			WeaponTrailEffectDesc effect;
			if (!ParticleEffectResource::LoadWeaponTrailEffect(assetPath, effect)) return Result::InvalidAsset;
			extended = std::move(effect);
		} else if (kind == ParticleEffectKind::RaymarchVolume) {
			RaymarchVolumeEffectDesc effect;
			if (!ParticleEffectResource::LoadRaymarchVolumeEffect(assetPath, effect)) return Result::InvalidAsset;
			extended = effect;
		} else if (!json.is_object() || !json.contains("name") || !json.contains("textureFilePath") ||
			!json.contains("emitter") || !json.at("emitter").is_object() ||
			!ParticleEffectResource::Load(assetPath, draft)) return Result::InvalidAsset;
		std::string after;
		if (!EditableResourcePath::ReadTextFile(resolved, after) || before != after) return Result::DiskChanged;
		std::string savePath;
		std::string savedBytes;
		if (extended.index() != 0) {
			// 実行用コピーと制作元が異なる場合、読んだ版と異なる制作元への上書きを拒否する。
			const auto editable = EditableResourcePath::ResolveForSave(StringUtility::ToPath(assetPath));
			if (!editable.empty()) {
				savePath = StringUtility::ToUtf8(editable);
				if (!EditableResourcePath::ReadTextFile(editable, savedBytes) || savedBytes != after) savedBytes.clear();
			}
		}

		auto resolvedPath = StringUtility::ToUtf8(resolved);
		filePath_ = std::move(assetPath);
		resolvedFilePath_ = std::move(resolvedPath);
		diskBytes_ = std::move(after);
		extendedSavePath_ = std::move(savePath);
		extendedSavedBytes_ = std::move(savedBytes);
		draft_ = std::move(draft);
		extendedDraft_ = std::move(extended);
		undo_.clear();
		redo_.clear();
		dirty_ = false;
		return Result::Ok;
	} catch (const std::exception&) {
		return Result::InvalidAsset;
	}
}

ParticleEffectEditSession::Result ParticleEffectEditSession::Save() {
	if (!IsOpen()) return Result::InvalidAsset;
	if (!dirty_) return Result::Ok;
	try {
		std::error_code error;
		const auto resolved = std::filesystem::canonical(
			EditableResourcePath::Resolve(StringUtility::ToPath(filePath_)), error);
		std::string current;
		// 別Editorや外部編集で更新された素材に、古い下書きを上書きしない。
		if (error || resolved != StringUtility::ToPath(resolvedFilePath_) || diskBytes_.empty() ||
			!EditableResourcePath::ReadTextFile(resolved, current) || current != diskBytes_) {
			return Result::DiskChanged;
		}
		if (IsExtended()) {
			const auto editable = EditableResourcePath::ResolveForSave(StringUtility::ToPath(filePath_));
			if (editable.empty() || editable != StringUtility::ToPath(extendedSavePath_) ||
				extendedSavedBytes_.empty() || !EditableResourcePath::ReadTextFile(editable, current) ||
				current != extendedSavedBytes_) return Result::DiskChanged;
		}
		bool saved = false;
		if (const auto* trail = std::get_if<WeaponTrailEffectDesc>(&extendedDraft_)) {
			if (!ParticleEffectResource::ValidateWeaponTrailEffect(*trail)) return Result::InvalidSettings;
			saved = ParticleEffectResource::SaveWeaponTrailEffect(filePath_, *trail);
		} else if (const auto* volume = std::get_if<RaymarchVolumeEffectDesc>(&extendedDraft_)) {
			if (!ParticleEffectResource::ValidateRaymarchVolumeEffect(*volume)) return Result::InvalidSettings;
			saved = ParticleEffectResource::SaveRaymarchVolumeEffect(filePath_, *volume);
		} else saved = ParticleEffectResource::Save(filePath_, draft_);
		if (!saved) return Result::WriteFailed;

		diskBytes_.clear();
		dirty_ = false;
	} catch (const std::exception&) {
		return Result::WriteFailed;
	}
	// 保存は既に完了している。再観測できない場合は次の上書きを保留する。
	try {
		EditableResourcePath::ReadTextFile(StringUtility::ToPath(resolvedFilePath_), diskBytes_);
		if (IsExtended()) {
			extendedSavedBytes_.clear();
			EditableResourcePath::ReadTextFile(StringUtility::ToPath(extendedSavePath_), extendedSavedBytes_);
		}
	} catch (const std::exception&) {
		diskBytes_.clear();
		extendedSavedBytes_.clear();
	}
	return Result::Ok;
}

void ParticleEffectEditSession::Close() {
	filePath_.clear();
	resolvedFilePath_.clear();
	diskBytes_.clear();
	extendedSavePath_.clear();
	extendedSavedBytes_.clear();
	draft_ = {};
	extendedDraft_ = {};
	undo_.clear();
	redo_.clear();
	dirty_ = false;
}

void ParticleEffectEditSession::SetExtendedDraft(ExtendedDraft draft) {
	undo_.push_back(std::move(extendedDraft_));
	extendedDraft_ = std::move(draft);
	redo_.clear();
	dirty_ = true;
}

bool ParticleEffectEditSession::UndoExtended() {
	if (undo_.empty()) return false;
	redo_.push_back(std::move(extendedDraft_));
	extendedDraft_ = std::move(undo_.back());
	undo_.pop_back();
	dirty_ = true;
	return true;
}

bool ParticleEffectEditSession::RedoExtended() {
	if (redo_.empty()) return false;
	undo_.push_back(std::move(extendedDraft_));
	extendedDraft_ = std::move(redo_.back());
	redo_.pop_back();
	dirty_ = true;
	return true;
}

void ParticleEffectEditor::Initialize(const ParticleEffectDesc& effect) {
	CopyText(name_, sizeof(name_), effect.name);
	CopyText(textureFilePath_, sizeof(textureFilePath_), effect.textureFilePath);
	RefreshTextureFiles();
}

void ParticleEffectEditor::RefreshTextureFiles() {
	textureFilePaths_ = ResourceTextureCatalog::Collect();
}

bool ParticleEffectEditor::DrawImGui(ParticleEffectDesc& effect, EditorLanguage language) {
	const auto text = [language](const char* ja, const char* en) { return SelectEditorText(language, ja, en); };
	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.62f);
	bool nameChanged = false;
	bool textureChanged = false;
	bool changed = ComboSimulationType(language,
		FitFieldLabel(text("シミュレーション###Simulation", "Simulation###Simulation")), effect.simulationType);
	changed |= ImGui::Checkbox(text("自動発生（素材に保存）###Active", "Auto Emit (saved with effect)###Active"),
		&effect.emitter.isActive);
	ImGui::SeparatorText(text("基本設定", "Basic Settings"));
	ImGui::PushItemWidth(-FLT_MIN);
	const char* selectedTexture = textureFilePath_[0] != '\0'
		? textureFilePath_ : text("テクスチャを選択", "Select a texture");
	ImGui::TextUnformatted(text("テクスチャ", "Texture"));
	if (ImGui::BeginCombo("##ResourceTexture", selectedTexture)) {
		for (const auto& texturePath : textureFilePaths_) {
			const bool selected = texturePath == textureFilePath_;
			if (ImGui::Selectable(texturePath.c_str(), selected)) {
				CopyText(textureFilePath_, sizeof(textureFilePath_), texturePath);
				textureChanged = true;
			}
			if (selected) ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}

	ImGui::TextUnformatted(text("発生数", "Count"));
	int count = static_cast<int>(effect.emitter.count);
	if (ImGui::DragInt("##Count", &count, 1, 0, 1000)) {
		effect.emitter.count = static_cast<uint32_t>(count < 0 ? 0 : count);
		changed = true;
	}

	auto& spawnRegion = effect.emitter.spawnRegion;
	const bool cpu = effect.simulationType == ParticleSimulationType::kCPU;
	if (cpu) {
		const char* shapes[] = {
			text("箱", "Box"), text("水平円盤（XZ）", "Horizontal Disk (XZ)"), text("球", "Sphere")
		};
		ImGui::TextUnformatted(text("発生位置の形状", "Spawn Shape"));
		int shape = static_cast<int>(spawnRegion.shape);
		if (ImGui::Combo("##SpawnShape", &shape, shapes, IM_ARRAYSIZE(shapes))) {
			spawnRegion.shape = static_cast<ParticleSpawnShape>(shape);
			changed = true;
		}
		ImGui::SetItemTooltip("%s", text("粒子の初期位置を決めます。描画形状は詳細設定の「描画」で選びます。",
			"Sets the initial position. Choose the rendered shape under Details > Render."));
	}
	if (!cpu || spawnRegion.shape == ParticleSpawnShape::Box) {
		ImGui::TextUnformatted(text("発生範囲（XYZ）", "Spawn Size (XYZ)"));
		changed |= ImGui::DragFloat3("##SpawnSize", &effect.emitter.spawnSize.x, 0.05f);
	} else {
		ImGui::TextUnformatted(text("発生半径", "Spawn Radius"));
		float radius = spawnRegion.radius;
		const char* rejected = text("発生半径を設定できません###SpawnRadiusRejected",
			"Cannot Set Spawn Radius###SpawnRadiusRejected");
		if (ImGui::DragFloat("##SpawnRadius", &radius, 0.05f)) {
			if (std::isfinite(radius) && radius >= 0.0f) {
				spawnRegion.radius = radius;
				changed = true;
			} else ImGui::OpenPopup(rejected);
		}
		ImGui::SetItemTooltip("%s", text("0ではエミッターの位置から発生します。", "At zero, particles spawn at the emitter position."));
		if (ImGui::BeginPopupModal(rejected, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
			ImGui::TextWrapped("%s", text("0以上の有限の半径を入力してください。",
				"Enter a finite radius of zero or greater."));
			if (ImGui::Button(text("閉じる###CloseSpawnRadiusWarning", "Close###CloseSpawnRadiusWarning"))) ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
	}
	auto& life = effect.behavior.life;
	if (life.isLooping) {
		ImGui::TextUnformatted(text("ループ時間（秒）", "Loop Duration (s)"));
		changed |= ImGui::DragFloat("##LoopDuration", &life.loopDuration, 0.01f, 0.001f, 100.0f);
	} else {
		ImGui::TextUnformatted(text("寿命の最小（秒）", "Minimum Lifetime (s)"));
		changed |= ImGui::DragFloat("##LifeTimeMin", &life.lifeTimeMin, 0.01f, 0.0f, 100.0f);
		ImGui::TextUnformatted(text("寿命の最大（秒）", "Maximum Lifetime (s)"));
		changed |= ImGui::DragFloat("##LifeTimeMax", &life.lifeTimeMax, 0.01f, 0.0f, 100.0f);
	}
	auto& scale = effect.behavior.scale;
	changed |= ImGui::Checkbox(text("XZ比率を固定###LockParticleScaleXZ", "Lock XZ Ratio###LockParticleScaleXZ"), &scale.lockXZRatio);
	ImGui::SetItemTooltip("%s", text("開始・終了とも奥行きZを幅Xと比率から決めます。解除すると手入力したZを再び使います。",
		"At start and end, depth Z follows width X and the ratio. Unlocking restores the Z values you entered."));
	ImGui::TextUnformatted(text("奥行き／幅（Z/X）", "Depth / Width (Z/X)"));
	ImGui::BeginDisabled(!scale.lockXZRatio);
	float ratio = scale.depthToWidthRatio;
	const bool ratioEdited = ImGui::InputFloat("##ParticleScaleXZRatio", &ratio, 0.0f, 0.0f, "%.3f", ImGuiInputTextFlags_EnterReturnsTrue);
	ImGui::EndDisabled();
	const char* ratioPopup = text("XZ比率を設定できません###ParticleScaleXZRejected", "Cannot Set XZ Ratio###ParticleScaleXZRejected");
	if (ratioEdited) {
		if (std::isfinite(ratio) && ratio >= 0.0f) {
			scale.depthToWidthRatio = ratio;
			changed = true;
		} else ImGui::OpenPopup(ratioPopup);
	}
	if (ImGui::BeginPopupModal(ratioPopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::TextWrapped("%s", text("奥行き／幅に0以上の有限の数値を入力してください。",
			"Enter a finite depth-to-width ratio of zero or greater."));
		if (ImGui::Button(text("閉じる###CloseParticleScaleXZRejected", "Close###CloseParticleScaleXZRejected"))) ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
	ImGui::TextUnformatted(scale.lockXZRatio ? text("開始サイズの最小（幅X・高さY）", "Minimum Start Scale (XY)")
		: text("開始サイズの最小（XYZ）", "Minimum Start Scale (XYZ)"));
	changed |= DragParticleScale(scale.lockXZRatio ? "##StartScaleMinXY" : "##StartScaleMin", scale.startScaleMin, scale.lockXZRatio);
	ImGui::TextUnformatted(scale.lockXZRatio ? text("開始サイズの最大（幅X・高さY）", "Maximum Start Scale (XY)")
		: text("開始サイズの最大（XYZ）", "Maximum Start Scale (XYZ)"));
	changed |= DragParticleScale(scale.lockXZRatio ? "##StartScaleMaxXY" : "##StartScaleMax", scale.startScaleMax, scale.lockXZRatio);
	ImGui::PopItemWidth();

	if (ImGui::TreeNode(text("詳細設定###Details", "Details###Details"))) {
		ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.44f);
		nameChanged = ImGui::InputText(FitFieldLabel(text("素材名###Name", "Name###Name")), name_, sizeof(name_));
		textureChanged |= ImGui::InputText(FitFieldLabel(text("テクスチャパス###Texture", "Texture Path###Texture")),
			textureFilePath_, sizeof(textureFilePath_));
		if (ImGui::Button(text("テクスチャ一覧を更新###Refresh Textures", "Refresh Textures###Refresh Textures"))) {
			RefreshTextureFiles();
		}
		changed |= DrawDetailedSettings(effect, language);
		ImGui::PopItemWidth();
		ImGui::TreePop();
	}

	if (effect.simulationType == ParticleSimulationType::kGPU) DrawGpuWorkInProgressNotices(language, effect);

	// 既存の入力バッファは変更時だけ反映し、長い既存文字列も開くだけでは切り詰めない。
	if (nameChanged) effect.name = name_;
	if (textureChanged) effect.textureFilePath = textureFilePath_;
	return changed || nameChanged || textureChanged;
}

void ParticleEffectWorkspace::RequestOpen(const std::string& path, Origin origin) {
	if (path.empty() || navigation_) return;
	if (session_.IsOpen()) {
		std::error_code error;
		const auto current = EditableResourcePath::Resolve(StringUtility::ToPath(session_.GetFilePath()));
		const auto requested = EditableResourcePath::Resolve(StringUtility::ToPath(path));
		if (current == requested || std::filesystem::equivalent(current, requested, error)) {
			focusPending_ = true;
			return;
		}
	}
	if (!session_.IsOpen()) origin_ = std::move(origin);
	navigation_ = path;
}

void ParticleEffectWorkspace::FinishNavigation(bool discard) {
	const auto path = std::move(*navigation_);
	navigation_.reset();
	confirmPending_ = false;
	if (path.empty()) {
		session_.Close();
		returnPending_ = true;
		previewResult_ = {};
		pendingApplyRevision_ = 0;
		previewApplyRejected_ = false;
		width_ = height_ = 0;
		return;
	}

	const bool wasOpen = session_.IsOpen();
	issue_ = session_.Open(path, discard);
	if (issue_ != Result::Ok) {
		warningPending_ = true;
		return;
	}
	if (!wasOpen) {
		showGrid_ = showReferenceCube_ = true;
		dockPending_ = true;
	}
	if (!session_.IsExtended()) fields_.Initialize(session_.GetDraft());
	++sessionId_;
	revision_ = 1;
	resetSerial_ = emitSerial_ = 0;
	width_ = height_ = 0;
	yaw_ = 0.65f;
	pitch_ = 0.25f;
	zoom_ = 1.0f;
	previewResult_ = {};
	pendingApplyRevision_ = 0;
	previewApplyRejected_ = false;
	focusPending_ = true;
	saved_ = false;
}

bool ParticleEffectWorkspace::Save() {
	issue_ = session_.Save();
	saved_ = issue_ == Result::Ok;
	return saved_;
}

namespace {
	bool DrawExtendedEffectFields(ParticleEffectEditSession::ExtendedDraft& draft, EditorLanguage language) {
		const auto text = [language](const char* ja, const char* en) { return SelectEditorText(language, ja, en); };
		const auto number = [](const char* label, float& value) {
			return ImGui::InputFloat(label, &value, 0.0f, 0.0f, "%.3f", ImGuiInputTextFlags_EnterReturnsTrue);
		};
		const auto vector = [](const char* label, Vector3& value) {
			float xyz[] = {value.x, value.y, value.z};
			if (!ImGui::InputFloat3(label, xyz, "%.3f", ImGuiInputTextFlags_EnterReturnsTrue)) return false;
			value = {xyz[0], xyz[1], xyz[2]};
			return true;
		};
		const auto color = [&](Vector3& value, bool hdr) {
			static float rgb[3]{};
			const ImGuiColorEditFlags flags = ImGuiColorEditFlags_Float | (hdr ? ImGuiColorEditFlags_HDR : 0);
			const float preview[] = {value.x, value.y, value.z};
			if (ImGui::ColorButton("##EffectColorSwatch", {preview[0], preview[1], preview[2], 1.0f}, flags)) {
				std::copy_n(preview, 3, rgb);
				ImGui::OpenPopup("EffectColorPicker");
			}
			ImGui::SameLine();
			ImGui::TextUnformatted(text("色（線形RGB）", "Color (Linear RGB)"));
			bool accepted = false;
			if (ImGui::BeginPopup("EffectColorPicker")) {
				ImGui::ColorPicker3("##EffectColor", rgb, flags);
				if (ImGui::Button(text("色を適用", "Apply Color"))) {
					value = {rgb[0], rgb[1], rgb[2]};
					accepted = true;
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
			return accepted;
		};
		bool changed = false;
		if (auto* trail = std::get_if<WeaponTrailEffectDesc>(&draft)) {
			if (ImGui::BeginCombo(text("画像###EffectTexture", "Texture###EffectTexture"), trail->textureFilePath.c_str())) {
				static std::vector<std::string> textures;
				if (ImGui::IsWindowAppearing()) textures = ResourceTextureCatalog::Collect();
				for (const auto& path : textures) {
					if (ImGui::Selectable(path.c_str(), trail->textureFilePath == path)) {
						trail->textureFilePath = path;
						changed = true;
					}
				}
				ImGui::EndCombo();
			}
			changed |= color(trail->color, false);
			changed |= number(text("不透明度###TrailOpacity", "Opacity###TrailOpacity"), trail->opacity);
			changed |= number(text("残存時間 (秒)###TrailLife", "Lifetime (s)###TrailLife"), trail->lifetimeSeconds);
			const bool alpha = trail->blendMode == WeaponTrailBlendMode::Alpha;
			if (ImGui::RadioButton(text("アルファ合成", "Alpha"), alpha) && !alpha) {
				trail->blendMode = WeaponTrailBlendMode::Alpha;
				changed = true;
			}
			ImGui::SameLine();
			if (ImGui::RadioButton(text("加算合成", "Additive"), !alpha) && alpha) {
				trail->blendMode = WeaponTrailBlendMode::Add;
				changed = true;
			}
			ImGui::SeparatorText(text("体積光", "Volume Glow"));
			if (trail->volumeOverlayInvalid) {
				ImGui::TextWrapped("%s", text("保存された体積光の値が無効です。現在は帯だけを表示しています。",
					"The saved volume glow is invalid. The preview uses the ribbon alone."));
				if (ImGui::Button(text("帯のみとして保存する候補に戻す", "Reset Draft to Ribbon Only"))) {
					trail->volumeOverlayInvalid = false;
					changed = true;
				}
			}
			bool enabled = trail->volumeOverlay.has_value();
			if (ImGui::Checkbox(text("体積光を有効にする###TrailVolumeEnabled", "Enable Volume Glow###TrailVolumeEnabled"), &enabled)) {
				if (enabled) trail->volumeOverlay.emplace();
				else trail->volumeOverlay.reset();
				trail->volumeOverlayInvalid = false;
				changed = true;
			}
			if (auto& overlay = trail->volumeOverlay; overlay) {
				double thickness = 2.0 * overlay->halfThickness;
				if (ImGui::InputDouble(text("全厚（ワールド単位）###TrailVolumeThickness", "Full Thickness (world units)###TrailVolumeThickness"),
					&thickness, 0.0, 0.0, "%.6g", ImGuiInputTextFlags_EnterReturnsTrue)) {
					if (thickness == 0.0) overlay.reset();
					else {
						// 描画契約は面の両側への半厚。倍精度で換算してfloatの範囲を確認する。
						const double half = thickness * 0.5;
						overlay->halfThickness = half > 0.0 && half <= (std::numeric_limits<float>::max)()
							? static_cast<float>(half) : -1.0f;
					}
					changed = true;
				}
				ImGui::SetItemTooltip("%s", text("全厚0で帯のみ表示します。", "A full thickness of zero shows the ribbon alone."));
				if (overlay) {
					changed |= number(text("縁のぼかし幅（ワールド単位）###TrailVolumeEdge", "Edge Softness (world units)###TrailVolumeEdge"), overlay->edgeSoftness);
					changed |= number(text("HDR発光強度###TrailVolumeEmission", "HDR Emission Intensity###TrailVolumeEmission"), overlay->emissionIntensity);
				}
			}
			ImGui::TextWrapped("%s", text(
				"色・不透明度・残存時間は帯と共通です。剣の攻撃タイムラインで停止し、「帯のみ」と「帯＋体積光」を比較できます。",
				"Glow uses the ribbon's color, opacity and lifetime. Pause the sword's attack timeline to compare Ribbon Only with Ribbon + Volume."));
		} else if (auto* volume = std::get_if<RaymarchVolumeEffectDesc>(&draft)) {
			const bool sphere = volume->shape == RaymarchVolumeShape::Sphere;
			if (ImGui::RadioButton(text("球", "Sphere"), sphere) && !sphere) {
				volume->shape = RaymarchVolumeShape::Sphere;
				changed = true;
			}
			ImGui::SameLine();
			if (ImGui::RadioButton(text("カプセル", "Capsule"), !sphere) && sphere) {
				volume->shape = RaymarchVolumeShape::Capsule;
				changed = true;
			}
			changed |= number(text("半径###VolumeRadius", "Radius###VolumeRadius"), volume->radius);
			if (volume->shape == RaymarchVolumeShape::Capsule)
				changed |= number(text("中心線の半長###VolumeHalfLength", "Center Line Half Length###VolumeHalfLength"), volume->capsuleHalfLength);
			changed |= color(volume->color, true);
			changed |= number(text("発光強度###VolumeIntensity", "Emission Intensity###VolumeIntensity"), volume->emissionIntensity);
			changed |= number(text("密度###VolumeDensity", "Density###VolumeDensity"), volume->density);
			changed |= number(text("縁の厚さ###VolumeEdge", "Edge Thickness###VolumeEdge"), volume->edgeThickness);
			changed |= number(text("ノイズ量###VolumeNoise", "Noise Amount###VolumeNoise"), volume->noiseAmount);
			changed |= number(text("ノイズ周波数###VolumeFrequency", "Noise Frequency###VolumeFrequency"), volume->noiseFrequency);
			changed |= vector(text("流れ (XYZ/秒)###VolumeFlow", "Flow (XYZ/s)###VolumeFlow"), volume->flowVelocity);
			changed |= number(text("単発の寿命 (秒)###VolumeLife", "Once Lifetime (s)###VolumeLife"), volume->lifetimeSeconds);
		}
		return changed;
	}
}

std::optional<ParticleEffectWorkspace::Origin> ParticleEffectWorkspace::TakeReturn() {
	if (!returnPending_) return std::nullopt;
	returnPending_ = false;
	return std::move(origin_);
}

bool ParticleEffectWorkspace::GetPreviewRequest(ParticleEditPreviewRequest& request, bool editing) const {
	if (!session_.IsOpen() || session_.IsExtended()) return false;
	// GameはこのフレームのWorkspace描画より先に要求を取る。
	const bool visible = editing && requestFrame_ == ImGui::GetFrameCount() - 1;
	request = {&session_.GetDraft(), sessionId_, revision_, resetSerial_, emitSerial_,
		visible ? width_ : 0u, visible ? height_ : 0u, yaw_, pitch_, zoom_, showGrid_, showReferenceCube_};
	return true;
}

bool ParticleEffectWorkspace::GetExtendedPreviewRequest(ExtendedParticleEditPreviewRequest& request, bool editing) const {
	if (!session_.IsExtended() || !editing || requestFrame_ != ImGui::GetFrameCount() - 1 || !width_ || !height_) return false;
	request = {session_.GetExtendedDraft(), sessionId_, revision_, resetSerial_, emitSerial_,
		width_, height_, yaw_, pitch_, zoom_, showGrid_, showReferenceCube_};
	return true;
}

const WeaponTrailEffectDesc* ParticleEffectWorkspace::FindUnsavedWeaponTrail(std::string_view path) const {
	if (!session_.IsDirty() || session_.GetFilePath() != path) return nullptr;
	return std::get_if<WeaponTrailEffectDesc>(&session_.GetExtendedDraft());
}

void ParticleEffectWorkspace::SetPreviewResult(const ParticleEditPreviewResult& result) {
	if (!session_.IsOpen() || result.sessionId != sessionId_ || result.revision != revision_) return;
	previewResult_ = result;
	resultFrame_ = ImGui::GetFrameCount();
	if (pendingApplyRevision_ == result.revision && (result.texture.ptr || result.failed)) {
		pendingApplyRevision_ = 0;
		previewApplyRejected_ = result.failed;
	}
}

void ParticleEffectWorkspace::Draw(EditorLanguage language, bool editing, std::uint32_t dockId) {
	width_ = height_ = 0;
	inputFocused_ = false;
	if (!editing) {
		previewResult_ = {};
		return;
	}
	requestFrame_ = ImGui::GetFrameCount();
	const auto text = [language](const char* ja, const char* en) { return SelectEditorText(language, ja, en); };
	auto issueText = [&] {
		switch (issue_) {
		case Result::DiskChanged:
			return text("ファイルが外部で変更されたか、実行用コピーと制作元が異なります。制作元を使うEditorから開き直してください。編集中の値は保持しています。",
				"The file changed on disk, or the runtime copy differs from the source. Reopen it in the editor that uses project source assets. Your edits are still here.");
		case Result::WriteFailed:
			return text("素材を保存できませんでした。保存先の書き込み権限と、トレイルの場合は参照する画像を確認してください。",
				"Could not save the effect. Check write permissions and, for a trail, verify its texture.");
		case Result::InvalidSettings:
			if (std::holds_alternative<WeaponTrailEffectDesc>(session_.GetExtendedDraft())) return text(
				"設定を適用できません。有限値を使い、残存時間は0超〜0.5秒、不透明度は0〜1です。体積光の全厚と発光強度は正、ぼかし幅は0〜全厚の半分です。全厚0で帯のみになります。",
				"Cannot apply these settings. Use finite values, a lifetime above 0 and at most 0.5 s, and opacity from 0 to 1. Glow requires positive thickness and emission intensity, with edge softness from 0 to half the full thickness. Zero thickness shows the ribbon alone.");
			return text("設定を適用できません。レイマーチの半径・密度・寿命と、半径以下の縁の厚さを確認してください。すべて有限値を使います。",
				"Cannot apply these settings. Check the raymarch radius, density, lifetime and edge thickness no greater than the radius. Use finite values.");
		case Result::Dirty:
			return text("未保存の変更の扱いを選んでください。", "Choose how to handle the unsaved changes.");
		case Result::InvalidAsset:
			return text("素材を開けませんでした。resources/particles にある既存のParticle素材JSONを選んでください。",
				"Could not open the effect. Select an existing particle effect JSON in resources/particles.");
		case Result::Ok: return "";
		}
		return "";
	};

	bool openConfirm = false;
	if (navigation_ && !confirmPending_) {
		if (session_.IsDirty()) {
			issue_ = Result::Ok;
			confirmPending_ = true;
			openConfirm = true;
		} else FinishNavigation(false);
	}
	if (session_.IsOpen()) {
		const char* title = text("パーティクル素材###ParticleEditWorkspace", "Particle Effect###ParticleEditWorkspace");
		if (std::holds_alternative<WeaponTrailEffectDesc>(session_.GetExtendedDraft()))
			title = text("武器トレイル###ParticleEditWorkspace", "Weapon Trail###ParticleEditWorkspace");
		if (std::holds_alternative<RaymarchVolumeEffectDesc>(session_.GetExtendedDraft()))
			title = text("レイマーチ###ParticleEditWorkspace", "Raymarch Volume###ParticleEditWorkspace");
		if (dockPending_ && dockId != 0) ImGui::SetNextWindowDockID(dockId, ImGuiCond_Always);
		if (focusPending_) ImGui::SetNextWindowFocus();
		dockPending_ = focusPending_ = false;
		bool keepOpen = true;
		const auto flags = session_.IsDirty() ? ImGuiWindowFlags_UnsavedDocument : ImGuiWindowFlags_None;
		if (ImGui::Begin(title, &keepOpen, flags)) {
			inputFocused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
			ImGui::TextWrapped("%s", session_.GetFilePath().c_str());
			if (saved_) ImGui::TextUnformatted(text("素材を保存しました。", "Effect saved."));
			const bool goBack = ImGui::Button(text("戻る###ReturnParticle", "Back###ReturnParticle"));
			ImGui::SameLine();
			const auto& io = ImGui::GetIO();
			const bool saveRequested = ImGui::Button(text("保存###SaveParticle", "Save###SaveParticle")) ||
				(inputFocused_ && io.KeyCtrl && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_S, false));
			ImGui::SameLine();
			const bool applyRequested = ImGui::Button(text("適用###ApplyParticle", "Apply###ApplyParticle"));
			if (session_.IsExtended()) {
				ImGui::SameLine();
				const bool undo = ImGui::Button(text("元に戻す###EffectUndo", "Undo###EffectUndo"));
				ImGui::SameLine();
				const bool redo = ImGui::Button(text("やり直す###EffectRedo", "Redo###EffectRedo"));
				if ((undo && session_.UndoExtended()) || (redo && session_.RedoExtended())) {
					++revision_;
					pendingApplyRevision_ = 0;
					saved_ = false;
				}
			}
			if (goBack) keepOpen = false;

			const float availableHeight = ImGui::GetContentRegionAvail().y;
			const char* gridLabel = text("グリッド (1単位)###PreviewGrid", "Grid (1 unit)###PreviewGrid");
			const char* cubeLabel = text("立方体 (一辺1単位)###PreviewCube", "Cube (1 unit per side)###PreviewCube");
			const auto& style = ImGui::GetStyle();
			const float guideWidth = ImGui::CalcTextSize(gridLabel, nullptr, true).x + ImGui::CalcTextSize(cubeLabel, nullptr, true).x
				+ 2 * (ImGui::GetFrameHeight() + style.ItemInnerSpacing.x) + style.ItemSpacing.x;
			const bool stackGuides = ImGui::GetContentRegionAvail().x < guideWidth;
			const float rowHeight = ImGui::GetFrameHeightWithSpacing();
			const float minPreviewHeight = rowHeight * (stackGuides ? 5.0f : 4.0f) + ImGui::GetTextLineHeight() * 2;
			const float minFieldsHeight = rowHeight * 2;
			const float splitterHeight = ImGui::GetFontSize() * 0.4f;
			const float paneHeight = availableHeight - splitterHeight - style.ItemSpacing.y * 2;
			const bool canShowPreview = paneHeight >= minFieldsHeight + minPreviewHeight;
			float fieldsHeight = 0.0f;
			if (canShowPreview) {
				float previewHeight = std::clamp(paneHeight * previewHeightRatio_, minPreviewHeight, paneHeight - minFieldsHeight);
				fieldsHeight = paneHeight - previewHeight;
				const ImVec2 cursor = ImGui::GetCursorScreenPos();
				const float top = cursor.y + fieldsHeight + style.ItemSpacing.y;
				const ImRect bar(cursor.x, top, cursor.x + ImGui::GetContentRegionAvail().x, top + splitterHeight);
				const float previousHeight = previewHeight;
				ImGui::SplitterBehavior(bar, ImGui::GetID("##ParticlePaneSplitter"), ImGuiAxis_Y,
					&fieldsHeight, &previewHeight, minFieldsHeight, minPreviewHeight, 0.0f, 0.0f, ImGui::GetColorU32(ImGuiCol_Separator));
				// ウィンドウが一時的に小さくなっても、ドラッグで選んだ配分は保持する。
				if (previewHeight != previousHeight) previewHeightRatio_ = previewHeight / paneHeight;
				ImGui::SetItemTooltip("%s", text("上下にドラッグしてプレビューの高さを調整", "Drag to resize the preview"));
			}
			if (ImGui::BeginChild("ParticleEffectFields", ImVec2(0, fieldsHeight))) {
				if (session_.IsExtended()) {
					auto draft = session_.GetExtendedDraft();
					if (DrawExtendedEffectFields(draft, language)) {
						const auto* trail = std::get_if<WeaponTrailEffectDesc>(&draft);
						const auto* volume = std::get_if<RaymarchVolumeEffectDesc>(&draft);
						const bool valid = trail ? ParticleEffectResource::ValidateWeaponTrailEffect(*trail)
							: volume && ParticleEffectResource::ValidateRaymarchVolumeEffect(*volume);
						if (valid) {
							session_.SetExtendedDraft(std::move(draft));
							++revision_;
							pendingApplyRevision_ = 0;
							saved_ = false;
						} else {
							issue_ = Result::InvalidSettings;
							warningPending_ = true;
						}
					}
				} else if (fields_.DrawImGui(session_.GetDraft(), language)) {
					session_.MarkDirty();
					++revision_;
					pendingApplyRevision_ = 0;
					saved_ = false;
				}
			}
			ImGui::EndChild();
			if (applyRequested) pendingApplyRevision_ = ++revision_;
			if (saveRequested && !Save()) warningPending_ = true;

			if (canShowPreview) {
				ImGui::Dummy(ImVec2(0, splitterHeight));
				ImGui::SeparatorText(text("専用プレビュー", "Particle Preview"));
				ImGui::Checkbox(gridLabel, &showGrid_);
				if (!stackGuides) ImGui::SameLine();
				ImGui::Checkbox(cubeLabel, &showReferenceCube_);
				if (ImGui::Button(text("粒子をリセット###ResetParticlePreview", "Reset Particles###ResetParticlePreview"))) ++resetSerial_;
				ImGui::SameLine();
				if (ImGui::Button(text("1回発生###EmitParticlePreview", "Emit Once###EmitParticlePreview"))) ++emitSerial_;
				const bool current = resultFrame_ == requestFrame_ && previewResult_.sessionId == sessionId_ &&
					previewResult_.revision == revision_;
				ImGui::TextWrapped("%s", current && previewResult_.failed
					? text("プレビューを描けません。素材の設定を確認してください。", "Could not draw the preview. Check the effect settings.")
					: text("ドラッグで回転・ホイールで拡大縮小", "Drag to orbit, wheel to zoom"));
				if (!session_.IsExtended() && session_.GetDraft().lightning.enabled) ImGui::TextWrapped("%s", text(
					"雷と露出フラッシュは素材に保存されます。確認はSceneで行ってください。",
					"Lightning and exposure flash are saved with the effect. View them in the Scene."));

				const auto available = ImGui::GetContentRegionAvail();
				const ImVec2 size((std::max)(1.0f, available.x), (std::max)(1.0f, available.y));
				if (ImGui::IsRectVisible(size) && available.x >= 1.0f && available.y >= 1.0f) {
					width_ = static_cast<std::uint32_t>((std::min)(available.x, 1600.0f));
					height_ = static_cast<std::uint32_t>((std::min)(available.y, 900.0f));
					// SRVは今のGame描画が返した結果だけ使う。編集/切替後は次の結果を待つ。
					if (current && previewResult_.texture.ptr) {
						ImGui::Image(ImTextureRef(static_cast<ImTextureID>(previewResult_.texture.ptr)), size);
					} else {
						ImGui::InvisibleButton("##ParticlePreviewSurface", size);
					}
					ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
					if (ImGui::IsItemHovered() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
						yaw_ += io.MouseDelta.x * 0.01f;
						pitch_ = std::clamp(pitch_ + io.MouseDelta.y * 0.01f, -1.5f, 1.5f);
					}
					if (ImGui::IsItemHovered() && io.MouseWheel != 0.0f) {
						zoom_ = std::clamp(zoom_ - io.MouseWheel * 0.1f, 0.2f, 5.0f);
					}
				}
			}
		}
		ImGui::End();
		if (!keepOpen && !navigation_) {
			navigation_.emplace();
			if (session_.IsDirty()) {
				issue_ = Result::Ok;
				confirmPending_ = true;
				openConfirm = true;
			} else FinishNavigation(false);
		}
	}
	previewResult_ = {};
	resultFrame_ = -1;

	const char* confirm = text("未保存のパーティクル編集###ParticleEditUnsaved", "Unsaved Particle Edits###ParticleEditUnsaved");
	if (openConfirm) ImGui::OpenPopup(confirm);
	if (ImGui::BeginPopupModal(confirm, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		inputFocused_ = true;
		ImGui::TextUnformatted(text("この素材の未保存の変更をどうしますか？", "What should happen to the unsaved changes?"));
		if (ImGui::Button(text("保存して続行###SaveAndContinue", "Save and Continue###SaveAndContinue")) && Save()) {
			FinishNavigation(false);
			ImGui::CloseCurrentPopup();
		}
		if (ImGui::Button(text("破棄して続行###DiscardAndContinue", "Discard and Continue###DiscardAndContinue"))) {
			FinishNavigation(true);
			ImGui::CloseCurrentPopup();
		}
		if (ImGui::Button(text("キャンセル###CancelParticleNavigation", "Cancel###CancelParticleNavigation"))) {
			navigation_.reset();
			confirmPending_ = false;
			focusPending_ = true;
			ImGui::CloseCurrentPopup();
		}
		if (issue_ != Result::Ok && !warningPending_) {
			ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetFontSize() * 27.0f);
			ImGui::TextWrapped("%s", issueText());
			ImGui::PopTextWrapPos();
		}
		ImGui::EndPopup();
	}
	const char* warning = text("パーティクル操作を完了できません###ParticleEditWarning", "Particle Operation Failed###ParticleEditWarning");
	if (warningPending_) {
		warningPending_ = false;
		ImGui::OpenPopup(warning);
	}
	if (ImGui::BeginPopupModal(warning, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		inputFocused_ = true;
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetFontSize() * 27.0f);
		ImGui::TextWrapped("%s", issueText());
		ImGui::PopTextWrapPos();
		if (ImGui::Button(text("閉じる###CloseParticleWarning", "Close###CloseParticleWarning"))) ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
	const char* previewWarning = text("プレビューへ適用できません###ParticlePreviewRejected",
		"Cannot Apply Preview###ParticlePreviewRejected");
	if (previewApplyRejected_) {
		previewApplyRejected_ = false;
		ImGui::OpenPopup(previewWarning);
	}
	if (ImGui::BeginPopupModal(previewWarning, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		inputFocused_ = true;
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetFontSize() * 27.0f);
		ImGui::TextWrapped("%s", text("素材のテクスチャとCPU/GPUの設定を確認し、もう一度適用してください。",
			"Check the effect texture and CPU/GPU settings, then apply again."));
		ImGui::PopTextWrapPos();
		if (ImGui::Button(text("閉じる###ClosePreviewWarning", "Close###ClosePreviewWarning"))) ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
}
