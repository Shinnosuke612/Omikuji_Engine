// 役割: 旧V1またはV2モデルからowned IDE artifactとmanifestを生成する。
#include "SolutionGenerationEmitter.h"

#include "../utility/StringUtility.h"
#include "../../externals/nlohmann/json.hpp"

#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <map>
#include <sstream>

namespace {
	using json = nlohmann::json;

	bool IsReparsePoint(const std::filesystem::path& path) {
		const DWORD attributes = GetFileAttributesW(path.c_str());
		return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
	}

	bool HasReparsePointInExistingPath(const std::filesystem::path& path) {
		std::filesystem::path current = path.root_path();
		for (const std::filesystem::path& part : path.relative_path()) {
			current /= part;
			std::error_code error;
			if (!std::filesystem::exists(current, error) || error) break;
			if (IsReparsePoint(current)) return true;
		}
		return !current.empty() && IsReparsePoint(current);
	}

	bool IsPathWithin(const std::filesystem::path& child, const std::filesystem::path& parent) {
		const std::wstring childText = child.lexically_normal().generic_wstring();
		std::wstring parentText = parent.lexically_normal().generic_wstring();
		while (parentText.size() > 1 && parentText.back() == L'/') parentText.pop_back();
		if (CompareStringOrdinal(childText.data(), static_cast<int>(childText.size()), parentText.data(), static_cast<int>(parentText.size()), TRUE) == CSTR_EQUAL) return true;
		return childText.size() > parentText.size() &&
			CompareStringOrdinal(childText.data(), static_cast<int>(parentText.size()), parentText.data(), static_cast<int>(parentText.size()), TRUE) == CSTR_EQUAL &&
			childText[parentText.size()] == L'/';
	}

	std::string EscapeXml(const std::string& value) {
		std::string result;
		for (const char character : value) {
			switch (character) {
			case '&': result += "&amp;"; break;
			case '<': result += "&lt;"; break;
			case '>': result += "&gt;"; break;
			case '\"': result += "&quot;"; break;
			case '\'': result += "&apos;"; break;
			default: result += character; break;
			}
		}
		return result;
	}

	std::string MsBuildPath(const std::filesystem::path& path) {
		std::string result = StringUtility::ToUtf8(path);
		std::replace(result.begin(), result.end(), '/', '\\');
		return EscapeXml(result);
	}

	std::string MsBuildSourcePath(const std::filesystem::path& path) {
		return "$(CGProjectSourceRoot)" + MsBuildPath(path);
	}

	std::string Fnv1a64(const std::string& content) {
		std::uint64_t value = 14695981039346656037ull;
		for (const unsigned char character : content) {
			value ^= character;
			value *= 1099511628211ull;
		}
		std::ostringstream stream;
		stream << std::hex << std::uppercase << std::setfill('0') << std::setw(16) << value;
		return stream.str();
	}

	std::string GeneratedObjectFileName(const std::filesystem::path& projectRelativePath) {
		// 登録順や作業ルートが変わっても同じ翻訳単位のOBJ名を再利用する。
		const auto normalized = projectRelativePath.lexically_normal().generic_u8string();
		return "$(IntDir)src_" + Fnv1a64(std::string(normalized.begin(), normalized.end())) + ".obj";
	}

	bool IsProjectSourcePath(const std::filesystem::path& path, const wchar_t* expected) {
		const std::wstring normalized = path.lexically_normal().generic_wstring();
		return CompareStringOrdinal(normalized.c_str(), -1, expected, -1, TRUE) == CSTR_EQUAL;
	}

	bool HasJsonPchSources(const SolutionGenerationTarget& target) {
		// PCH用ソースを持たない既存Engineモデルへ設定を持ち込まない。
		if (target.kind != SolutionGenerationTargetKind::Engine) return false;
		const bool hasCreator = std::any_of(target.sourceFiles.begin(), target.sourceFiles.end(), [](const SolutionGenerationSourceFile& file) {
			return file.kind == SolutionGenerationFileKind::Compile && IsProjectSourcePath(file.projectRelativePath, L"engine/pch/JsonPch.cpp");
		});
		const bool hasHeader = std::any_of(target.sourceFiles.begin(), target.sourceFiles.end(), [](const SolutionGenerationSourceFile& file) {
			return file.kind == SolutionGenerationFileKind::Include && IsProjectSourcePath(file.projectRelativePath, L"engine/pch/JsonPch.h");
		});
		return hasCreator && hasHeader;
	}

	bool IsJsonPchConsumer(const std::filesystem::path& path) {
		// ソース本文から自動拡張せず、承認されたJSON利用CPPだけへ適用する。
		for (const wchar_t* consumer : {
			L"engine/3d/LightManager.cpp",
			L"engine/base/ImGuiManager.cpp",
			L"engine/particle/GpuParticle.cpp",
			L"engine/particle/ParticleEffectResource.cpp",
			L"engine/particle/ParticleManager.cpp",
			L"engine/project/ProjectBuildSpecification.cpp",
			L"engine/project/ProjectDescriptor.cpp",
			L"engine/project/ProjectRegistry.cpp",
			L"engine/project/ProjectSolutionGenerationService.cpp",
			L"engine/project/SolutionGenerationEmitter.cpp",
			L"engine/project/SolutionGenerationTransaction.cpp",
			L"engine/project/VisualStudioLocator.cpp",
			L"engine/scene/PrefabAssetRegistry.cpp",
			L"engine/scene/SceneCatalog.cpp",
			L"engine/scene/SceneDocument.cpp",
			L"engine/transition/SceneTransitionAsset.cpp"
		}) {
			if (IsProjectSourcePath(path, consumer)) return true;
		}
		return false;
	}

	void WriteJsonPchProperties(std::ostringstream& output) {
		// 比較用スイッチはPCHだけを切り替え、最適化やJSON設定を変更しない。
		output << "  <PropertyGroup>\r\n"
			<< "    <CGJsonPchEnabled Condition=\"'$(CGJsonPchEnabled)'==''\">true</CGJsonPchEnabled>\r\n"
			<< "    <_CGJsonPchActive>false</_CGJsonPchActive>\r\n"
			<< "    <_CGJsonPchActive Condition=\"'$(CGJsonPchEnabled)'=='true' And '$(Platform)'=='x64' And ('$(Configuration)'=='Debug' Or '$(Configuration)'=='Development' Or '$(Configuration)'=='Release')\">true</_CGJsonPchActive>\r\n"
			<< "  </PropertyGroup>\r\n";
	}

	void WriteJsonPchMetadata(std::ostringstream& output, const char* mode) {
		// FIとYc/Yuの境界を同一にし、各CPPの既存includeが読み飛ばされることを防ぐ。
		output << "<PrecompiledHeader>NotUsing</PrecompiledHeader>"
			<< "<PrecompiledHeader Condition=\"'$(_CGJsonPchActive)'=='true'\">" << mode << "</PrecompiledHeader>"
			<< "<PrecompiledHeaderFile Condition=\"'$(_CGJsonPchActive)'=='true'\">$(CGProjectSourceRoot)engine\\pch\\JsonPch.h</PrecompiledHeaderFile>"
			<< "<PrecompiledHeaderOutputFile Condition=\"'$(_CGJsonPchActive)'=='true'\">$(IntDir)cg_json.pch</PrecompiledHeaderOutputFile>"
			<< "<ForcedIncludeFiles Condition=\"'$(_CGJsonPchActive)'=='true'\">$(CGProjectSourceRoot)engine\\pch\\JsonPch.h;%(ForcedIncludeFiles)</ForcedIncludeFiles>";
	}

	bool WriteUtf8File(const std::filesystem::path& path, const std::string& content, std::string& errorMessage) {
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		if (!output.is_open()) {
			errorMessage = "Preview artifact could not be opened.";
			return false;
		}
		output.write(content.data(), static_cast<std::streamsize>(content.size()));
		output.flush();
		if (!output.good()) {
			errorMessage = "Preview artifact could not be written.";
			return false;
		}
		return true;
	}

	std::string BuildProps(const SolutionGenerationModel& model) {
		std::ostringstream output;
		output << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<Project xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\r\n";
		// IDE配置に応じたGame root深度だけを変更し、SourceとBuild出力は維持する。
		if (model.outputLayout == SolutionGenerationLayout::ProjectFilesV2) {
			output << "  <PropertyGroup>\r\n"
				<< "    <CGGameRoot>$(MSBuildThisFileDirectory)..\\..\\</CGGameRoot>\r\n"
				<< "    <CGProjectSourceRoot>$(CGGameRoot)project\\</CGProjectSourceRoot>\r\n"
				<< "  </PropertyGroup>\r\n";
		} else {
			output << "  <PropertyGroup>\r\n"
				<< "    <CGProjectSourceRoot>$(MSBuildThisFileDirectory)..\\..\\..\\</CGProjectSourceRoot>\r\n"
				<< "    <CGGameRoot>$(CGProjectSourceRoot)..\\</CGGameRoot>\r\n"
				<< "  </PropertyGroup>\r\n";
		}
		// CPP別のOBJ名を保ったままMTTで並列化する。既定は2プロセスに抑え、false指定で逐次CLへ戻す。
		output << "  <PropertyGroup>\r\n"
			<< "    <CGParallelCompileEnabled Condition=\"'$(CGParallelCompileEnabled)'==''\">true</CGParallelCompileEnabled>\r\n"
			<< "    <CGCompileProcessCount Condition=\"'$(CGCompileProcessCount)'==''\">2</CGCompileProcessCount>\r\n"
			<< "    <MultiProcCL>$(CGParallelCompileEnabled)</MultiProcCL>\r\n"
			<< "    <MultiProcMaxCount Condition=\"'$(CGParallelCompileEnabled)'=='true'\">$(CGCompileProcessCount)</MultiProcMaxCount>\r\n"
			<< "    <EnforceProcessCountAcrossBuilds Condition=\"'$(CGParallelCompileEnabled)'=='true'\">true</EnforceProcessCountAcrossBuilds>\r\n"
			<< "  </PropertyGroup>\r\n";
		for (const std::string& configuration : model.configurations) {
			const bool debug = configuration == "Debug";
			const bool development = configuration == "Development";
			output << "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='" << configuration << "|x64'\">\r\n"
				<< "    <OutDir>$(CGGameRoot)generated\\outputs\\$(ProjectName)\\$(Configuration)\\</OutDir>\r\n"
				<< "    <IntDir>$(CGGameRoot)generated\\obj\\$(ProjectName)\\$(Configuration)\\</IntDir>\r\n"
				<< "  </PropertyGroup>\r\n  <ItemDefinitionGroup Condition=\"'$(Configuration)|$(Platform)'=='" << configuration << "|x64'\">\r\n"
				<< "    <ClCompile><WarningLevel>Level3</WarningLevel><SDLCheck>true</SDLCheck><ConformanceMode>true</ConformanceMode><LanguageStandard>stdcpp20</LanguageStandard><AdditionalOptions>/utf-8 /FS %(AdditionalOptions)</AdditionalOptions><MultiProcessorCompilation>false</MultiProcessorCompilation><RuntimeLibrary>" << (debug ? "MultiThreadedDebug" : "MultiThreadedDLL") << "</RuntimeLibrary><PreprocessorDefinitions>" << (debug ? "_DEBUG;_WINDOWS" : development ? "NDEBUG;DEVELOPMENT;_WINDOWS" : "NDEBUG;_WINDOWS") << ";%(PreprocessorDefinitions)</PreprocessorDefinitions><AdditionalIncludeDirectories>$(CGProjectSourceRoot)externals\\DirectXTex;$(CGProjectSourceRoot)externals\\assimp\\include;$(CGProjectSourceRoot)externals\\imgui;$(CGProjectSourceRoot)externals\\ImGuizmo;$(CGProjectSourceRoot);$(CGProjectSourceRoot)Vector;$(CGProjectSourceRoot)Matrix</AdditionalIncludeDirectories></ClCompile>\r\n"
				<< "    <Link><SubSystem>Windows</SubSystem><GenerateDebugInformation>true</GenerateDebugInformation><AdditionalDependencies>DirectXTex.lib;" << (debug ? "assimp-vc143-mtd.lib" : "assimp-vc143-md.lib") << ";%(AdditionalDependencies)</AdditionalDependencies><AdditionalLibraryDirectories>$(CGProjectSourceRoot)externals\\DirectXTex\\Bin\\Desktop_2022_Win10\\x64\\" << (debug ? "Debug" : "Release") << "\\;$(CGProjectSourceRoot)externals\\assimp\\lib\\" << (debug ? "Debug" : "Release") << "</AdditionalLibraryDirectories></Link>\r\n"
				<< "  </ItemDefinitionGroup>\r\n";
		}
		return output.str() + "</Project>\r\n";
	}

	const char* FilterName(SolutionGenerationTargetKind kind) {
		switch (kind) {
		case SolutionGenerationTargetKind::Engine: return "Engine";
		case SolutionGenerationTargetKind::Game: return "Application";
		case SolutionGenerationTargetKind::Host: return "Host";
		default: return "Source";
		}
	}

	bool BuildProject(const SolutionGenerationModel& model, const SolutionGenerationTarget& target, const SolutionGenerationTarget& engine, const SolutionGenerationTarget& game, const SolutionGenerationTarget& host,
		std::string& content, std::string& errorMessage) {
		const bool isHost = target.kind == SolutionGenerationTargetKind::Host;
		const bool isGame = target.kind == SolutionGenerationTargetKind::Game;
		const bool hasJsonPchSources = HasJsonPchSources(target);
		std::ostringstream output;
		output << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<Project DefaultTargets=\"Build\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\r\n  <ItemGroup Label=\"ProjectConfigurations\">\r\n";
		for (const std::string& configuration : model.configurations) output << "    <ProjectConfiguration Include=\"" << configuration << "|x64\"><Configuration>" << configuration << "</Configuration><Platform>x64</Platform></ProjectConfiguration>\r\n";
		output << "  </ItemGroup>\r\n  <PropertyGroup Label=\"Globals\"><VCProjectVersion>17.0</VCProjectVersion><Keyword>Win32Proj</Keyword><ProjectGuid>" << target.stableGuid << "</ProjectGuid><RootNamespace>" << EscapeXml(target.name) << "</RootNamespace><WindowsTargetPlatformVersion>" << model.toolchain.windowsSdk << "</WindowsTargetPlatformVersion></PropertyGroup>\r\n  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.Default.props\" />\r\n";
		for (const std::string& configuration : model.configurations) output << "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='" << configuration << "|x64'\" Label=\"Configuration\"><ConfigurationType>" << (isHost ? "Application" : "StaticLibrary") << "</ConfigurationType><UseDebugLibraries>" << (configuration == "Debug" ? "true" : "false") << "</UseDebugLibraries><PlatformToolset>" << model.toolchain.platformToolset << "</PlatformToolset><CharacterSet>Unicode</CharacterSet></PropertyGroup>\r\n";
		output << "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.props\" />\r\n  <Import Project=\"$(MSBuildThisFileDirectory)" << EscapeXml(host.name) << ".Common.props\" />\r\n";
		if (hasJsonPchSources) WriteJsonPchProperties(output);
		output << "  <ItemGroup>\r\n";
		std::map<std::string, std::filesystem::path> sourcesByObjectFileName;
		const auto beginCompileItem = [&](const std::filesystem::path& source, const std::string& objectFileName) {
			// 外部ソースとPCH専用CPPも同じターゲットの中間出力先を共有する。
			const auto [existing, inserted] = sourcesByObjectFileName.try_emplace(objectFileName, source);
			if (!inserted) {
				errorMessage = "Object file name collision in target " + target.name + ": " + objectFileName
					+ " (" + StringUtility::ToUtf8(existing->second) + " and " + StringUtility::ToUtf8(source) + ").";
				return false;
			}
			output << "    <ClCompile Include=\"" << MsBuildSourcePath(source) << "\"><ObjectFileName>" << objectFileName << "</ObjectFileName>";
			return true;
		};
		if (target.kind == SolutionGenerationTargetKind::Engine) {
			const std::initializer_list<std::filesystem::path> engineExternalSources = {
				"externals/ImGuizmo/ImGuizmo.cpp",
				"externals/imgui/imgui.cpp",
				"externals/imgui/imgui_demo.cpp",
				"externals/imgui/imgui_draw.cpp",
				"externals/imgui/imgui_impl_dx12.cpp",
				"externals/imgui/imgui_impl_win32.cpp",
				"externals/imgui/imgui_tables.cpp",
				"externals/imgui/imgui_widgets.cpp"
			};
			for (const std::filesystem::path& externalSource : engineExternalSources) {
				if (!beginCompileItem(externalSource, GeneratedObjectFileName(externalSource))) return false;
				if (externalSource == "externals/imgui/imgui_demo.cpp") output << "<ExcludedFromBuild>true</ExcludedFromBuild>";
				output << "</ClCompile>\r\n";
			}
		}
		for (const SolutionGenerationSourceFile& file : target.sourceFiles) if (file.kind == SolutionGenerationFileKind::Compile) {
			const bool isJsonPchCreator = target.kind == SolutionGenerationTargetKind::Engine && IsProjectSourcePath(file.projectRelativePath, L"engine/pch/JsonPch.cpp");
			const std::string objectFileName = isJsonPchCreator ? "$(IntDir)cg_json_pch.obj" : GeneratedObjectFileName(file.projectRelativePath);
			if (!beginCompileItem(file.projectRelativePath, objectFileName)) return false;
			// Debugで標準COFFのセクション上限を超える翻訳単位にだけ拡張形式を使う。
			if (target.kind == SolutionGenerationTargetKind::Engine &&
				(IsProjectSourcePath(file.projectRelativePath, L"engine/base/ImGuiManager.cpp") ||
					IsProjectSourcePath(file.projectRelativePath, L"engine/scene/SceneDocument.cpp"))) {
				output << "<AdditionalOptions Condition=\"'$(Configuration)|$(Platform)'=='Debug|x64'\">/bigobj %(AdditionalOptions)</AdditionalOptions>";
			}
			if (hasJsonPchSources && (isJsonPchCreator || IsJsonPchConsumer(file.projectRelativePath))) {
				if (isJsonPchCreator) output << "<ExcludedFromBuild>false</ExcludedFromBuild><ExcludedFromBuild Condition=\"'$(_CGJsonPchActive)'!='true'\">true</ExcludedFromBuild>";
				WriteJsonPchMetadata(output, isJsonPchCreator ? "Create" : "Use");
			}
			output << "</ClCompile>\r\n";
		}
		output << "  </ItemGroup>\r\n  <ItemGroup>\r\n";
		for (const SolutionGenerationSourceFile& file : target.sourceFiles) if (file.kind == SolutionGenerationFileKind::Include) output << "    <ClInclude Include=\"" << MsBuildSourcePath(file.projectRelativePath) << "\" />\r\n";
		output << "  </ItemGroup>\r\n";
		if (isHost) output << "  <ItemGroup><ProjectReference Include=\"" << EscapeXml(game.name) << ".vcxproj\"><Project>" << game.stableGuid << "</Project></ProjectReference><ProjectReference Include=\"" << EscapeXml(engine.name) << ".vcxproj\"><Project>" << engine.stableGuid << "</Project></ProjectReference></ItemGroup>\r\n";
		else if (isGame) output << "  <ItemGroup><ProjectReference Include=\"" << EscapeXml(engine.name) << ".vcxproj\"><Project>" << engine.stableGuid << "</Project></ProjectReference></ItemGroup>\r\n";
		output << "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />\r\n";
		// JSONバックアップの復旧経路は残し、制作用データと確認済みの不要バックアップだけをコピー対象外にする。
		if (isHost) output << "  <Target Name=\"CopyRuntimeDlls\" AfterTargets=\"Build\"><ItemGroup><RuntimeDll Include=\"$(WindowsSdkDir)Redist\\D3D\\x64\\dxcompiler.dll\" Condition=\"!Exists('$(TargetDir)dxcompiler.dll')\" /><RuntimeDll Include=\"$(WindowsSdkDir)Redist\\D3D\\x64\\dxil.dll\" Condition=\"!Exists('$(TargetDir)dxil.dll')\" /></ItemGroup><Copy SourceFiles=\"@(RuntimeDll)\" DestinationFolder=\"$(TargetDir)\" SkipUnchangedFiles=\"true\" Condition=\"'@(RuntimeDll)' != ''\" /></Target>\r\n  <Target Name=\"CopyRuntimeAssets\" AfterTargets=\"Build\"><ItemGroup><RuntimeResource Include=\"$(CGProjectSourceRoot)resources\\**\\*\" Exclude=\"$(CGProjectSourceRoot)resources\\**\\*.blend;$(CGProjectSourceRoot)resources\\skyboxes\\generated_space.dds.bak;$(CGProjectSourceRoot)resources\\scenes\\title_presentation_verify.scene.json.bak;$(CGProjectSourceRoot)resources\\font\\*.zip\" /></ItemGroup><Copy SourceFiles=\"@(RuntimeResource)\" DestinationFiles=\"@(RuntimeResource->'$(TargetDir)resources\\%(RecursiveDir)%(Filename)%(Extension)')\" SkipUnchangedFiles=\"true\" /></Target>\r\n";
		content = output.str() + "</Project>\r\n";
		return true;
	}

	std::string GameFilterPath(const std::filesystem::path& sourcePath) {
		std::string result = "Application";
		const std::filesystem::path parent = sourcePath.parent_path();
		auto part = parent.begin();
		if (part != parent.end() && *part == "application") ++part;
		for (; part != parent.end(); ++part) {
			result += '\\';
			result += StringUtility::ToUtf8(*part);
		}
		return result;
	}

	std::string BuildFilters(const SolutionGenerationTarget& target) {
		const bool isGame = target.kind == SolutionGenerationTargetKind::Game;
		std::ostringstream output;
		output << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<Project ToolsVersion=\"4.0\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\r\n";
		if (isGame) {
			std::map<std::string, bool> filters;
			filters.emplace("Application", true);
			for (const SolutionGenerationSourceFile& file : target.sourceFiles) {
				std::string filter = GameFilterPath(file.projectRelativePath);
				for (;;) {
					filters.emplace(filter, true);
					const std::size_t separator = filter.find_last_of('\\');
					if (separator == std::string::npos) break;
					filter.resize(separator);
				}
			}
			output << "  <ItemGroup>\r\n";
			for (const auto& filter : filters) output << "    <Filter Include=\"" << EscapeXml(filter.first) << "\" />\r\n";
			output << "  </ItemGroup>\r\n";
		}
		else {
			output << "  <ItemGroup><Filter Include=\"" << FilterName(target.kind) << "\" /></ItemGroup>\r\n";
		}
		output << "  <ItemGroup>\r\n";
		for (const SolutionGenerationSourceFile& file : target.sourceFiles) {
			const char* item = file.kind == SolutionGenerationFileKind::Compile ? "ClCompile" : "ClInclude";
			const std::string filter = isGame ? GameFilterPath(file.projectRelativePath) : FilterName(target.kind);
			output << "    <" << item << " Include=\"" << MsBuildSourcePath(file.projectRelativePath) << "\"><Filter>" << EscapeXml(filter) << "</Filter></" << item << ">\r\n";
		}
		return output.str() + "  </ItemGroup>\r\n</Project>\r\n";
	}

	std::string BuildSolution(const SolutionGenerationModel& model, const SolutionGenerationTarget& engine, const SolutionGenerationTarget& game, const SolutionGenerationTarget& host) {
		std::ostringstream output;
		output << "Microsoft Visual Studio Solution File, Format Version 12.00\r\n# Visual Studio Version 17\r\nVisualStudioVersion = 17.13.35931.197\r\nMinimumVisualStudioVersion = 10.0.40219.1\r\n"
			<< "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"" << engine.name << "\", \"" << engine.name << ".vcxproj\", \"" << engine.stableGuid << "\"\r\nEndProject\r\n"
			<< "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"" << game.name << "\", \"" << game.name << ".vcxproj\", \"" << game.stableGuid << "\"\r\n\tProjectSection(ProjectDependencies) = postProject\r\n\t\t" << engine.stableGuid << " = " << engine.stableGuid << "\r\n\tEndProjectSection\r\nEndProject\r\n"
			<< "Project(\"{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}\") = \"" << host.name << "\", \"" << host.name << ".vcxproj\", \"" << host.stableGuid << "\"\r\n\tProjectSection(ProjectDependencies) = postProject\r\n\t\t" << game.stableGuid << " = " << game.stableGuid << "\r\n\t\t" << engine.stableGuid << " = " << engine.stableGuid << "\r\n\tEndProjectSection\r\nEndProject\r\nGlobal\r\n\tGlobalSection(SolutionConfigurationPlatforms) = preSolution\r\n";
		for (const std::string& configuration : model.configurations) output << "\t\t" << configuration << "|x64 = " << configuration << "|x64\r\n";
		output << "\tEndGlobalSection\r\n\tGlobalSection(ProjectConfigurationPlatforms) = postSolution\r\n";
		for (const std::string& configuration : model.configurations) {
			const std::initializer_list<std::string> projectGuids = { engine.stableGuid, game.stableGuid, host.stableGuid };
			for (const std::string& projectGuid : projectGuids) {
				output << "\t\t" << projectGuid << "." << configuration << "|x64.ActiveCfg = " << configuration << "|x64\r\n"
					<< "\t\t" << projectGuid << "." << configuration << "|x64.Build.0 = " << configuration << "|x64\r\n";
			}
		}
		return output.str() + "\tEndGlobalSection\r\nEndGlobal\r\n";
	}
}

bool SolutionGenerationEmitter::EmitPreview(const SolutionGenerationModel& model, const std::filesystem::path& stagingRoot, SolutionGenerationPreview& output, std::string& errorMessage) const {
	output = {};
	std::error_code error;
	const std::filesystem::path root = std::filesystem::absolute(stagingRoot).lexically_normal();
	if (root.empty() || !std::filesystem::is_directory(root, error) || error || HasReparsePointInExistingPath(root) || !std::filesystem::is_empty(root, error) || error) {
		errorMessage = "Preview staging root must be an empty non-reparse directory.";
		return false;
	}
	const SolutionGenerationTarget* engine = nullptr;
	const SolutionGenerationTarget* game = nullptr;
	const SolutionGenerationTarget* host = nullptr;
	for (const SolutionGenerationTarget& target : model.targets) {
		if (target.kind == SolutionGenerationTargetKind::Engine) engine = &target;
		else if (target.kind == SolutionGenerationTargetKind::Game) game = &target;
		else if (target.kind == SolutionGenerationTargetKind::Host) host = &target;
	}
	if (!engine || !game || !host || model.sourceDirectory.empty() || model.artifactDirectory.empty() || model.configurations.empty()) {
		errorMessage = "Solution generation model is incomplete.";
		return false;
	}
	std::error_code relativeError;
	const std::filesystem::path artifactRelativeDirectory = std::filesystem::relative(model.artifactDirectory, model.projectRoot, relativeError).lexically_normal();
	if (relativeError || artifactRelativeDirectory.empty() || artifactRelativeDirectory.is_absolute() || artifactRelativeDirectory.has_root_name() || artifactRelativeDirectory.has_root_directory()) {
		errorMessage = "Solution generation artifact directory is invalid.";
		return false;
	}
	std::string engineProject;
	std::string gameProject;
	std::string hostProject;
	if (!BuildProject(model, *engine, *engine, *game, *host, engineProject, errorMessage) ||
		!BuildProject(model, *game, *engine, *game, *host, gameProject, errorMessage) ||
		!BuildProject(model, *host, *engine, *game, *host, hostProject, errorMessage)) return false;
	const std::filesystem::path generated = root / artifactRelativeDirectory;
	std::filesystem::create_directories(generated, error);
	if (error || !IsPathWithin(generated, root)) {
		errorMessage = "Preview staging directory could not be created.";
		return false;
	}
	const std::map<std::filesystem::path, std::string> artifacts = {
		{ artifactRelativeDirectory / StringUtility::ToPath(host->name + ".sln"), BuildSolution(model, *engine, *game, *host) },
		{ artifactRelativeDirectory / StringUtility::ToPath(engine->name + ".vcxproj"), engineProject },
		{ artifactRelativeDirectory / StringUtility::ToPath(engine->name + ".vcxproj.filters"), BuildFilters(*engine) },
		{ artifactRelativeDirectory / StringUtility::ToPath(game->name + ".vcxproj"), gameProject },
		{ artifactRelativeDirectory / StringUtility::ToPath(game->name + ".vcxproj.filters"), BuildFilters(*game) },
		{ artifactRelativeDirectory / StringUtility::ToPath(host->name + ".vcxproj"), hostProject },
		{ artifactRelativeDirectory / StringUtility::ToPath(host->name + ".vcxproj.filters"), BuildFilters(*host) },
		{ artifactRelativeDirectory / StringUtility::ToPath(host->name + ".Common.props"), BuildProps(model) }
	};
	output.stagingRoot = root;
	output.inputIdentity = ComputeInputIdentity(model);
	for (const auto& [relativePath, content] : artifacts) {
		const std::filesystem::path target = (root / relativePath).lexically_normal();
		if (!IsPathWithin(target, root)) {
			errorMessage = "Preview artifact path is outside the staging root.";
			output = {};
			return false;
		}
		std::filesystem::create_directories(target.parent_path(), error);
		if (error || !WriteUtf8File(target, content, errorMessage)) {
			output = {};
			return false;
		}
		output.artifacts.push_back({ relativePath, Fnv1a64(content) });
	}
	json manifest = { { "artifacts", json::array() }, { "inputIdentity", output.inputIdentity }, { "schemaVersion", 1 } };
	for (const SolutionGenerationArtifact& artifact : output.artifacts) manifest["artifacts"].push_back({ { "contentHash", artifact.contentHash }, { "path", StringUtility::ToUtf8(artifact.relativePath) } });
	output.manifestPath = model.outputLayout == SolutionGenerationLayout::ProjectFilesV2 ? std::filesystem::path(L"intermediate/project-files/solution-generation.json") : std::filesystem::path(L"project/build/generated/solution-generation.json");
	const std::filesystem::path manifestTarget = root / output.manifestPath;
	if (!WriteUtf8File(manifestTarget, manifest.dump(2) + "\n", errorMessage)) {
		output = {};
		return false;
	}
	return true;
}

std::string SolutionGenerationEmitter::ComputeInputIdentity(const SolutionGenerationModel& model) const {
	std::ostringstream input;
	input << (model.outputLayout == SolutionGenerationLayout::ProjectFilesV2 ? "cg3.solution-generation/input/v12\nlayout=project-files-v2\n" : "cg3.solution-generation/input/v12\nlayout=grouped-v1\n");
	if (model.outputLayout == SolutionGenerationLayout::ProjectFilesV2) input << "policy=" << kPolicyRevision << '\n';
	std::error_code relativeError;
	const std::filesystem::path artifactRelativeDirectory = std::filesystem::relative(model.artifactDirectory, model.projectRoot, relativeError).lexically_normal();
	if (!relativeError) {
		input << "artifactDirectory=" << artifactRelativeDirectory.generic_string() << '\n';
	}
	for (const std::string& configuration : model.configurations) input << "configuration=" << configuration << '\n';
	input << "platform=" << model.toolchain.platform << '\n'
		<< "toolset=" << model.toolchain.platformToolset << '\n'
		<< "sdk=" << model.toolchain.windowsSdk << '\n'
		<< "assimp=" << model.externals.assimp << '\n'
		<< "directXTex=" << model.externals.directXTexProject << '\n'
		<< "imgui=" << model.externals.imguiProject << '\n'
		<< "copyResources=" << (model.runtime.copyResources ? "true" : "false") << '\n'
		<< "resourceRoot=" << model.runtime.resourceRoot << '\n';
	for (const SolutionGenerationTarget& target : model.targets) {
		input << "target=" << static_cast<int>(target.kind) << ':' << target.name << ':' << target.stableGuid << '\n';
		for (const SolutionGenerationSourceFile& file : target.sourceFiles) {
			input << "source=" << static_cast<int>(file.kind) << ':' << file.projectRelativePath.generic_string() << '\n';
		}
	}
	return Fnv1a64(input.str());
}
