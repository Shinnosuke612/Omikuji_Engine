// 役割: 実行プロファイルに対応するScene Controllerを生成する。
#include "SceneFactory.h"

#include "RuntimeScene.h"
#include "GameCameraPreferences.h"
#include "../../engine/utility/Logger.h"
#include "../../externals/nlohmann/json.hpp"
#include <Windows.h>
#include <cmath>
#include <fstream>
#include <utility>

namespace {
	using nlohmann::json;

	enum class ReadState { Missing, Valid, Invalid, Unavailable, Unsupported };

	std::filesystem::path CameraSettingsPath() {
		const DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
		if (!size) return {};
		std::wstring root(size, L'\0');
		const DWORD copied = GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), size);
		if (!copied || copied >= size) return {};
		root.resize(copied);
		const std::filesystem::path directory(root);
		return directory.is_absolute() ? directory / L"WeaponHunter" / L"settings.json" : std::filesystem::path{};
	}

	bool KnownSensitivity(float scale) {
		if (!std::isfinite(scale) || scale < GameCameraPreferenceValues::minSensitivityPercent / 100.0f ||
			scale > GameCameraPreferenceValues::maxSensitivityPercent / 100.0f) return false;
		// v1の数値を保つ。正規の整数%をfloatにした表現なら、従来値も小数表記の往復も受け付ける。
		return scale == static_cast<float>(std::lround(100.0 * scale)) / 100.0f;
	}

	ReadState ReadCameraSettings(const std::filesystem::path& path, GameCameraPreferenceValues& values,
		json* existing = nullptr) {
		std::error_code error;
		const auto status = std::filesystem::status(path, error);
		if (status.type() == std::filesystem::file_type::not_found) return ReadState::Missing;
		if (error || !std::filesystem::is_regular_file(status)) return ReadState::Unavailable;
		std::ifstream input(path, std::ios::binary);
		if (!input) return ReadState::Unavailable;
		constexpr std::streamsize maxBytes = 64 * 1024;
		std::string contents(static_cast<size_t>(maxBytes + 1), '\0');
		input.read(contents.data(), maxBytes + 1);
		if (input.bad() || !input.eof()) return ReadState::Unavailable;
		contents.resize(static_cast<size_t>(input.gcount()));
		const auto document = json::parse(contents, nullptr, false);
		if (!document.is_object()) return ReadState::Invalid;
		const auto version = document.find("schemaVersion");
		if (version == document.end() || !version->is_number_integer()) return ReadState::Invalid;
		if (*version != 1) return ReadState::Unsupported;
		if (existing) *existing = document;
		const auto camera = document.find("camera");
		if (const auto ui = document.find("ui"); ui != document.end() && ui->is_object()) {
			const auto mode = ui->find("hpDisplayMode");
			if (mode != ui->end() && *mode == "Battery") values.hpDisplayMode = HpDisplayMode::Battery;
			if (const auto details = ui->find("upgradeDetails"); details != ui->end() && details->is_boolean())
				values.upgradeDetails = details->get<bool>();
		}
		if (camera == document.end()) return ReadState::Valid;
		if (!camera->is_object()) return ReadState::Invalid;
		if (const auto scale = camera->find("sensitivityScale"); scale != camera->end() && scale->is_number()) {
			const double value = scale->get<double>();
			// JSONに保存されたfloatの端点を、floatへ戻す前の範囲判定でも受け付ける。
			const double minimum = GameCameraPreferenceValues::minSensitivityPercent / 100.0f;
			const double maximum = GameCameraPreferenceValues::maxSensitivityPercent / 100.0f;
			if (value >= minimum && value <= maximum) {
				const float sensitivity = static_cast<float>(value);
				if (KnownSensitivity(sensitivity)) values.sensitivityScale = sensitivity;
			}
		}
		if (const auto pitch = camera->find("invertPitch"); pitch != camera->end() && pitch->is_boolean())
			values.invertPitch = pitch->get<bool>();
		if (const auto yaw = camera->find("invertYaw"); yaw != camera->end() && yaw->is_boolean())
			values.invertYaw = yaw->get<bool>();
		return ReadState::Valid;
	}

	bool ReplaceCameraSettings(const std::filesystem::path& destination, const std::string& contents) {
		const auto directory = destination.parent_path();
		std::error_code error;
		std::filesystem::create_directories(directory, error);
		if (error) return false;
		const auto base = L"settings." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
		for (int attempt = 0; attempt < 16; ++attempt) {
			const auto temporary = directory / (base + L"." + std::to_wstring(attempt) + L".tmp");
			const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE) {
				const DWORD failure = GetLastError();
				if (failure == ERROR_FILE_EXISTS || failure == ERROR_ALREADY_EXISTS) continue;
				return false;
			}
			const auto size = static_cast<DWORD>(contents.size());
			DWORD written = 0;
			const bool flushed = WriteFile(file, contents.data(), size, &written, nullptr) &&
				written == size && FlushFileBuffers(file);
			const bool closed = CloseHandle(file) != FALSE;
			// この呼び出しが作成した同一ディレクトリのファイルだけを置換・後片付けする。
			if (flushed && closed && MoveFileExW(temporary.c_str(), destination.c_str(),
				MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
			DeleteFileW(temporary.c_str());
			return false;
		}
		return false;
	}
}

void GameCameraPreferences::Load() {
	values_ = {};
	unsupportedSchema_ = false;
	try {
		path_ = CameraSettingsPath();
		const auto state = path_.empty() ? ReadState::Unavailable : ReadCameraSettings(path_, values_);
		unsupportedSchema_ = state == ReadState::Unsupported;
		if (state != ReadState::Valid && state != ReadState::Missing)
			Logger::Log("[GameCameraOptions] Using scene defaults; settings could not be loaded or use an unsupported schema.\n");
	} catch (const std::exception&) {
		values_ = {};
		Logger::Log("[GameCameraOptions] Using scene defaults; settings could not be loaded.\n");
	}
}

GameCameraPreferences::SaveResult GameCameraPreferences::Save(const GameCameraPreferenceValues& draft) {
	if (draft.sensitivityScale && !KnownSensitivity(*draft.sensitivityScale)) return SaveResult::Unavailable;
	return SaveChanges(&draft, std::nullopt);
}

GameCameraPreferences::SaveResult GameCameraPreferences::SaveUpgradeDetails(bool visible) {
	return SaveChanges(nullptr, visible);
}

GameCameraPreferences::SaveResult GameCameraPreferences::SaveChanges(const GameCameraPreferenceValues* draft,
	std::optional<bool> upgradeDetails) {
	if (unsupportedSchema_) return SaveResult::UnsupportedSchema;
	if (path_.empty()) return SaveResult::Unavailable;
	try {
		GameCameraPreferenceValues diskValues;
		json document = json::object();
		const auto state = ReadCameraSettings(path_, diskValues, &document);
		if (state == ReadState::Unsupported) {
			unsupportedSchema_ = true;
			return SaveResult::UnsupportedSchema;
		}
		if (state == ReadState::Unavailable) return SaveResult::Unavailable;
		document["schemaVersion"] = 1;
		if (draft) {
			auto& camera = document["camera"];
			if (!camera.is_object()) camera = json::object();
			// 別の設定キーを保ったまま、今回のパネルが編集した項目だけを反映する。
			const auto apply = [&](const char* key, const auto& current, const auto& next, auto& saved) {
				if (state == ReadState::Valid && current == next) return;
				if (next) camera[key] = *next;
				else camera.erase(key);
				saved = next;
			};
			apply("sensitivityScale", values_.sensitivityScale, draft->sensitivityScale, diskValues.sensitivityScale);
			apply("invertPitch", values_.invertPitch, draft->invertPitch, diskValues.invertPitch);
			apply("invertYaw", values_.invertYaw, draft->invertYaw, diskValues.invertYaw);
		}
		const bool updateHp = draft && (draft->hpDisplayMode != values_.hpDisplayMode || state == ReadState::Missing);
		if (updateHp || upgradeDetails.has_value()) {
			auto& ui = document["ui"];
			if (!ui.is_object()) ui = json::object();
			if (updateHp) {
				ui["hpDisplayMode"] = draft->hpDisplayMode == HpDisplayMode::Battery ? "Battery" : "Numeric";
				diskValues.hpDisplayMode = draft->hpDisplayMode;
			}
			if (upgradeDetails) {
				ui["upgradeDetails"] = *upgradeDetails;
				diskValues.upgradeDetails = *upgradeDetails;
			}
		}
		if (!ReplaceCameraSettings(path_, document.dump(2) + "\n")) return SaveResult::Unavailable;
		values_ = diskValues;
		return SaveResult::Saved;
	} catch (const std::exception&) {
		return SaveResult::Unavailable;
	}
}

BaseScene* SceneFactory::CreateScene(const std::string& runtimeProfile) {
	if (runtimeProfile == "RUNTIME") {
		return new RuntimeScene(cameraPreferences_);
	}

	return nullptr;
}
