// 役割: Windowsユーザー別のカメラ操作・画面表示設定と、保存済みの確定値を保持する。
#pragma once

#include <filesystem>
#include <optional>

enum class HpDisplayMode { Numeric, Battery };

struct GameCameraPreferenceValues {
	static constexpr int minSensitivityPercent = 1;
	static constexpr int maxSensitivityPercent = 200;
	std::optional<float> sensitivityScale; // 未指定の項目は、それぞれ現在のScene値を使う。
	std::optional<bool> invertPitch;
	std::optional<bool> invertYaw;
	HpDisplayMode hpDisplayMode = HpDisplayMode::Numeric;
	bool upgradeDetails = true;
};

// Gameが所有する。Sceneは借用し、下書きは画面を閉じるまでRuntimeScene側で管理する。
class GameCameraPreferences {
public:
	enum class SaveResult { Saved, Unavailable, UnsupportedSchema };
	void Load();
	const GameCameraPreferenceValues& Values() const { return values_; }
	// 置換に成功した場合だけ、全項目の確定値を公開する。
	SaveResult Save(const GameCameraPreferenceValues& draft);
	// 詳細スイッチだけを保存する。設定パネルで編集中の下書きは受け取らない。
	SaveResult SaveUpgradeDetails(bool visible);

private:
	SaveResult SaveChanges(const GameCameraPreferenceValues* draft, std::optional<bool> upgradeDetails);
	std::filesystem::path path_;
	GameCameraPreferenceValues values_;
	bool unsupportedSchema_ = false;
};
