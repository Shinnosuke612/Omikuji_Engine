// 役割: 保存可能なPostEffect設定だけを共通のImGui UIとして編集する。
#pragma once

#include "EditorLocalization.h"
#include <cstdint>

struct ScenePostProcessSettings;
enum class SceneWeaponSwapEffectGroup : uint8_t;

// 呼出し側がDirtyとRuntime反映を所有する。Runtime専用の値は扱わない。
bool DrawPostProcessSettingsEditor(ScenePostProcessSettings& settings);
// 持ち替えInspectorでは有効な上書き群のWidgetだけを表示する。
const char* PostProcessEffectGroupLabel(SceneWeaponSwapEffectGroup group, EditorLanguage language);
bool DrawPostProcessEffectGroup(ScenePostProcessSettings& settings, SceneWeaponSwapEffectGroup group,
	EditorLanguage language, bool showTree = false);
