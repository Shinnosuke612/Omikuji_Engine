// 役割: アプリケーションのメッセージをログファイルへ出力する。
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

// ログ出力
namespace Logger
{
	// ログファイルの初期化
	void Initialize();

	// ログ出力
	void Log(const std::string& message);
	void Log(const std::wstring& message);

	// 比較ログ専用。main限定で一行を値コピーし、満杯/停止時は欠測として記録する。
	bool TryEnqueueUploadTrace(std::string_view line) noexcept;
	void NoteUploadTraceDrop() noexcept;
	std::uint64_t UploadTraceDroppedTotal() noexcept;
	bool IsUploadTraceHealthy() noexcept;

	// ログファイルの終了処理
	void Finalize();
}

#if defined(DEVELOPMENT)
#include <chrono>
#include <vector>

// タイトル背景の同期構築中だけ有効。CPUの経過時間と、転送完了待ちを含む時間を区別する。
namespace TitleAssetTrace {
	using Clock = std::chrono::steady_clock;
	void SetActive(bool active) noexcept;
	Clock::time_point Start() noexcept;
	void Finish(Clock::time_point start, std::string_view stage, std::string_view key,
		std::uint64_t payloadBytes = 0) noexcept;
}

// TEMP: 敵出現ボトルネックの比較が終わったら計測呼出しと合わせて撤去する。
namespace EnemySpawnTrace {
	using Clock = std::chrono::steady_clock;
	enum class Stage { ObjectCreate, LoadModel, SetModel, BuildInfluences, GpuAllocate, Count };
	void BeginFrame();
	void EndFrame();
	bool IsFrameOpen();
	void RecordSpawn(uint64_t generation, uint64_t root, const char* kind, bool reused,
		double prefabMs, std::vector<uint64_t> branch, uint64_t brawlerId);

	// 同期呼出し中だけ対象個体を選ぶ。IDはDocument世代付きで照合する。
	class ObjectScope {
	public:
		ObjectScope(uint64_t generation, uint64_t entityId);
		~ObjectScope();
		ObjectScope(const ObjectScope&) = delete;
		ObjectScope& operator=(const ObjectScope&) = delete;
	};

	class Timer {
	public:
		explicit Timer(Stage stage);
		~Timer();
		void Stop();
		Timer(const Timer&) = delete;
		Timer& operator=(const Timer&) = delete;
	private:
		Stage stage_;
		Clock::time_point start_{};
		bool active_ = false;
	};

	// LoadModel自身がキャッシュ分岐を記録する。
	void RecordCache(const char* result);
}
#endif
