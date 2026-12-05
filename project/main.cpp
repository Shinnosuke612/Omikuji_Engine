// 役割: Windowsアプリケーションを起動し、Gameのライフサイクルを開始する。
#include <Windows.h>
#include <shellapi.h>
#include "application/Game.h"
#include "engine/base/Framework.h"
#include "engine/utility/EditableResourcePath.h"
#include <string_view>

#pragma comment(lib, "Shell32.lib")

namespace {
	bool HasProjectResourcesArgument() {
		int count = 0;
		auto* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
		if (!arguments) {
			return false;
		}
		bool enabled = false;
		for (int index = 1; index < count; ++index) {
			if (std::wstring_view(arguments[index]) == L"--project-resources") {
				enabled = true;
				break;
			}
		}
		LocalFree(arguments);
		return enabled;
	}
}

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
#if defined(DEVELOPMENT)
	SceneManager::BeginTitleProcessTiming();
#endif
	bool useProject = HasProjectResourcesArgument();
#if defined(_DEBUG) || defined(DEVELOPMENT)
	// F5でローカルの引数が渡らなかった場合も、制作元を持つ開発用exeでEditorを開く。
	if (!useProject && IsDebuggerPresent()) {
		useProject = !EditableResourcePath::FindProjectRootFrom(
			EditableResourcePath::ExecutableDirectory()).empty();
	}
#endif
	if (useProject) {
		if (!EditableResourcePath::UseProjectResources()) {
			MessageBoxW(nullptr,
				L"制作元の project/resources が見つかりません。Visual Studio の作業ディレクトリを確認してください。\n"
				L"Project resources were not found. Check the Visual Studio working directory.",
				L"Weapon Hunter", MB_OK | MB_ICONERROR);
			return 1;
		}
	} else {
		// 既存の相対パスを使う処理も、直接起動ではexeの配置場所を基準にする。
		std::error_code error;
		std::filesystem::current_path(EditableResourcePath::ExecutableDirectory(), error);
		if (error) {
			MessageBoxW(nullptr,
				L"実行ファイルのフォルダを開けません。\nCannot open the executable directory.",
				L"Weapon Hunter", MB_OK | MB_ICONERROR);
			return 1;
		}
	}

	Framework* game = new Game();

	game->Run();

	delete game;

	return 0;
}
