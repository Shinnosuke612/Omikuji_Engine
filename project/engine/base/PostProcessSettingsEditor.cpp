// 役割: Scene標準設定・Profile・武器持ち替えで使うPostEffect編集UIを実装する。
#include "PostProcessSettingsEditor.h"

#include "../../externals/imgui/imgui.h"
#include "../scene/SceneDocument.h"

namespace {
	using Group = SceneWeaponSwapEffectGroup;
	struct EffectLabels { const char* id; const char* ja; const char* en; };
	constexpr EffectLabels kEffects[] = {
		{"HDRBloom", "HDR・ブルーム・トーンマップ", "HDR / Bloom / ToneMap"},
		{"Grayscale", "グレースケール", "Grayscale"},
		{"Vignette", "周辺減光", "Vignette"},
		{"BoxBlur", "ボックスぼかし", "Box Blur"},
		{"GaussianBlur", "ガウスぼかし", "Gaussian Blur"},
		{"DepthOfField", "被写界深度", "Depth Of Field"},
		{"MotionBlur", "モーションブラー", "Motion Blur"},
		{"RadialBlur", "放射状ぼかし", "Radial Blur"},
		{"Noise", "ノイズ", "Noise"},
		{"Dissolve", "ディゾルブ", "Dissolve"},
		{"Outline", "全画面輪郭", "Outline"},
		{"Underwater", "水中効果", "Underwater"},
		{"WaterRefraction", "水面屈折", "Water Refraction"},
		{"Pixelation", "ピクセル化", "Pixelation"},
		{"ChromaticAberration", "色収差", "Chromatic Aberration"},
	};
	static_assert(IM_ARRAYSIZE(kEffects) == static_cast<int>(Group::Count));
}

const char* PostProcessEffectGroupLabel(Group group, EditorLanguage language) {
	const auto& labels = kEffects[static_cast<size_t>(group)];
	return SelectEditorText(language, labels.ja, labels.en);
}

bool DrawPostProcessEffectGroup(ScenePostProcessSettings& settings, Group group, EditorLanguage language, bool showTree) {
	if (group == Group::Count) return false;
	const auto text = [language](const char* ja, const char* en) { return SelectEditorText(language, ja, en); };
	const char* label = PostProcessEffectGroupLabel(group, language);
	bool changed = false;
	ImGui::PushID(kEffects[static_cast<size_t>(group)].id);
	switch (group) {
	case Group::Bloom: {
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::Checkbox(text("ブルーム", "Bloom"), &settings.bloomEnabled);
			changed |= ImGui::SliderFloat(text("基準露光", "Base Exposure"), &settings.baseExposure, 0.01f, 5.0f);
			const char* toneMapNames[] = { "ACES", "Reinhard" };
			changed |= ImGui::Combo(text("トーンマップ", "Tone Map"), &settings.toneMapMode, toneMapNames, IM_ARRAYSIZE(toneMapNames));
			changed |= ImGui::SliderFloat(text("しきい値", "Threshold"), &settings.bloomThreshold, 0.0f, 10.0f);
			changed |= ImGui::SliderFloat(text("しきい値のなめらかさ", "Soft Knee"), &settings.bloomSoftKnee, 0.0f, 1.0f);
			changed |= ImGui::SliderFloat(text("強度", "Intensity"), &settings.bloomIntensity, 0.0f, 5.0f);
			changed |= ImGui::SliderInt(text("ぼかし回数", "Blur Iterations"), &settings.bloomBlurIterations, 0, 12);
			changed |= ImGui::SliderInt(text("縮小倍率", "Downsample"), &settings.bloomDownsampleScale, 1, 8);
			changed |= ImGui::SliderFloat(text("ぼかし半径", "Blur Radius"), &settings.bloomBlurRadius, 0.0f, 8.0f);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::Grayscale: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.grayscaleEnabled);
		if (showTree) ImGui::SameLine();
		if (showTree) ImGui::TextUnformatted(label);
		break;
	}
	case Group::Vignette: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.vignetteEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::SliderFloat(text("拡大率", "Scale"), &settings.vignetteScale, 0.0f, 32.0f);
			changed |= ImGui::SliderFloat(text("指数", "Power"), &settings.vignettePower, 0.05f, 4.0f);
			changed |= ImGui::SliderFloat(text("強度", "Intensity"), &settings.vignetteIntensity, 0.0f, 1.0f);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::BoxBlur: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.boxBlurEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			const char* kernelNames[] = { "3 x 3", "5 x 5" };
			int kernelIndex = settings.boxBlurKernelSize == 5 ? 1 : 0;
			if (ImGui::Combo(text("カーネル", "Kernel"), &kernelIndex, kernelNames, IM_ARRAYSIZE(kernelNames))) {
				settings.boxBlurKernelSize = kernelIndex == 1 ? 5 : 3;
				changed = true;
			}
			changed |= ImGui::SliderFloat(text("強度", "Strength"), &settings.boxBlurStrength, 0.0f, 1.0f);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::GaussianBlur: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.gaussianBlurEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			const char* kernelNames[] = { "3 x 3", "5 x 5" };
			int kernelIndex = settings.gaussianBlurKernelSize == 5 ? 1 : 0;
			if (ImGui::Combo(text("カーネル", "Kernel"), &kernelIndex, kernelNames, IM_ARRAYSIZE(kernelNames))) {
				settings.gaussianBlurKernelSize = kernelIndex == 1 ? 5 : 3;
				changed = true;
			}
			changed |= ImGui::SliderFloat(text("シグマ", "Sigma"), &settings.gaussianBlurSigma, 0.1f, 5.0f);
			changed |= ImGui::SliderFloat(text("強度", "Strength"), &settings.gaussianBlurStrength, 0.0f, 1.0f);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::DepthOfField: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.depthOfFieldEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			ImGui::TextDisabled(text("深度に応じて焦点外をぼかします", "Depth based focus blur"));
			changed |= ImGui::SliderFloat(text("焦点距離", "Focus Distance"), &settings.depthOfFieldFocusDistance, 0.1f, 200.0f);
			changed |= ImGui::SliderFloat(text("焦点範囲", "Focus Range"), &settings.depthOfFieldFocusRange, 0.1f, 100.0f);
			changed |= ImGui::SliderFloat(text("ぼかし強度", "Blur Strength"), &settings.depthOfFieldBlurStrength, 0.0f, 1.0f);
			changed |= ImGui::SliderFloat(text("最大半径", "Max Radius"), &settings.depthOfFieldMaxRadius, 0.0f, 8.0f);
			changed |= ImGui::SliderFloat(text("手前の強度", "Near Strength"), &settings.depthOfFieldNearStrength, 0.0f, 2.0f);
			changed |= ImGui::SliderFloat(text("奥の強度", "Far Strength"), &settings.depthOfFieldFarStrength, 0.0f, 2.0f);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::MotionBlur: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.motionBlurEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			ImGui::TextDisabled(text("カメラ移動に応じた画面効果", "Camera motion only"));
			changed |= ImGui::SliderFloat(text("強度", "Strength"), &settings.motionBlurStrength, 0.0f, 1.0f);
			changed |= ImGui::SliderInt(text("サンプル数", "Samples"), &settings.motionBlurSamples, 2, 32);
			changed |= ImGui::SliderFloat(text("最大半径", "Max Radius"), &settings.motionBlurMaxRadius, 0.0f, 64.0f);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::RadialBlur: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.radialBlurEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::DragFloat2(text("中心", "Center"), &settings.radialBlurCenter.x, 0.005f, 0.0f, 1.0f, "%.3f");
			changed |= ImGui::SliderFloat(text("ぼかし幅", "Blur Width"), &settings.radialBlurWidth, 0.0f, 0.1f, "%.4f");
			changed |= ImGui::SliderInt(text("サンプル数", "Samples"), &settings.radialBlurSamples, 2, 32);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::Noise: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.noiseEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::Checkbox(text("時間で変化", "Animate"), &settings.noiseAnimate);
			changed |= ImGui::SliderFloat(text("量", "Amount"), &settings.noiseAmount, 0.0f, 1.0f);
			changed |= ImGui::SliderFloat(text("拡大率", "Scale"), &settings.noiseScale, 0.25f, 8.0f);
			if (settings.noiseAnimate) {
				changed |= ImGui::SliderFloat(text("速度", "Speed"), &settings.noiseSpeed, 0.0f, 10.0f);
			}
			changed |= ImGui::DragFloat(text("シード", "Seed"), &settings.noiseSeed, 0.01f);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::Dissolve: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.dissolveEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			const char* maskNames[] = { text("ノイズ 0", "Noise 0"), text("ノイズ 1", "Noise 1") };
			changed |= ImGui::Combo(text("マスク", "Mask"), &settings.dissolveMaskIndex, maskNames, IM_ARRAYSIZE(maskNames));
			changed |= ImGui::SliderFloat(text("しきい値", "Threshold"), &settings.dissolveThreshold, 0.0f, 1.0f);
			changed |= ImGui::SliderFloat(text("境界幅", "Edge Width"), &settings.dissolveEdgeWidth, 0.001f, 0.25f);
			changed |= ImGui::ColorEdit4(text("境界色", "Edge Color"), &settings.dissolveEdgeColor.x);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::Outline: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.outlineEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			ImGui::TextUnformatted(text("検出元", "Sources"));
			changed |= ImGui::Checkbox(text("輝度", "Luminance"), &settings.outlineLuminanceEnabled);
			ImGui::SameLine();
			changed |= ImGui::Checkbox(text("深度", "Depth"), &settings.outlineDepthEnabled);
			if (!settings.outlineLuminanceEnabled && !settings.outlineDepthEnabled) {
				ImGui::TextDisabled(text("検出元を一つ以上有効にしてください", "Enable at least one source"));
			}
			ImGui::SeparatorText(text("検出設定", "Detection"));
			if (settings.outlineLuminanceEnabled) {
				changed |= ImGui::SliderFloat(text("輝度の重み", "Luminance Weight"), &settings.outlineLuminanceWeight, 0.0f, 10.0f);
			}
			if (settings.outlineDepthEnabled) {
				changed |= ImGui::SliderFloat(text("深度の重み", "Depth Weight"), &settings.outlineDepthWeight, 0.0f, 10.0f);
			}
			changed |= ImGui::SliderFloat(text("しきい値", "Threshold"), &settings.outlineThreshold, 0.0f, 2.0f);
			changed |= ImGui::SliderFloat(text("なめらかさ", "Softness"), &settings.outlineSoftness, 0.001f, 1.0f);
			changed |= ImGui::SliderFloat(text("太さ", "Thickness"), &settings.outlineThickness, 1.0f, 5.0f);
			changed |= ImGui::ColorEdit4(text("色", "Color"), &settings.outlineColor.x);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::Underwater: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.underwaterEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::ColorEdit4(text("色味", "Tint"), &settings.underwaterTintColor.x);
			changed |= ImGui::SliderFloat(text("強度", "Intensity"), &settings.underwaterIntensity, 0.0f, 1.0f);
			changed |= ImGui::SliderFloat(text("霧の濃さ", "Fog Density"), &settings.underwaterFogDensity, 0.0f, 0.25f, "%.4f");
			changed |= ImGui::SliderFloat(text("ゆがみ", "Distortion"), &settings.underwaterDistortion, 0.0f, 0.08f, "%.4f");
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::WaterRefraction: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.waterRefractionEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::ColorEdit4(text("色味", "Tint"), &settings.waterRefractionTintColor.x);
			changed |= ImGui::SliderFloat(text("強度", "Strength"), &settings.waterRefractionStrength, 0.0f, 0.08f, "%.4f");
			changed |= ImGui::SliderFloat(text("境界のなめらかさ", "Edge Softness"), &settings.waterRefractionEdgeSoftness, 0.0f, 1.0f, "%.4f");
			changed |= ImGui::SliderFloat(text("色味の強度", "Tint Strength"), &settings.waterRefractionTintStrength, 0.0f, 1.0f, "%.4f");
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::Pixelation: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.pixelationEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::DragInt(text("ブロックサイズ", "Block Size"), &settings.pixelationBlockSize, 1.0f, 1, 64);
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::ChromaticAberration: {
		changed |= ImGui::Checkbox(showTree ? "##Enabled" : text("有効", "Enabled"), &settings.chromaticAberrationEnabled);
		if (showTree) ImGui::SameLine();
		if (!showTree || ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAvailWidth)) {
			changed |= ImGui::DragFloat2(text("中心", "Center"), &settings.chromaticAberrationCenter.x, 0.005f, 0.0f, 1.0f, "%.3f");
			changed |= ImGui::DragFloat(text("強度", "Intensity"), &settings.chromaticAberrationIntensity, 0.0001f, 0.0f, 0.05f, "%.4f");
			changed |= ImGui::DragFloat(text("減衰", "Falloff"), &settings.chromaticAberrationFalloff, 0.01f, 0.01f, 8.0f, "%.2f");
			if (showTree) ImGui::TreePop();
		}
		break;
	}
	case Group::Count:
		break;
	}
	ImGui::PopID();
	return changed;
}

bool DrawPostProcessSettingsEditor(ScenePostProcessSettings& settings) {
	bool changed = false;
	ImGui::BeginChild("EffectStack", ImVec2(0.0f, 0.0f), true);
	for (int i = 0; i < IM_ARRAYSIZE(kEffects); ++i) {
		if (i > 0) ImGui::Separator();
		changed |= DrawPostProcessEffectGroup(settings, static_cast<Group>(i), EditorLanguage::English, true);
	}
	ImGui::EndChild();
	return changed;
}
