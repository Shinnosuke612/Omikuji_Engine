// 役割: AudioSourceのSceneライフサイクルとAudio Playback Handleの対応を所有する。
#pragma once

#include "../../../../engine/Audio/Audio.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class SceneDocument;
struct SceneComponent;
struct SceneAudioRequest;
class Camera;

class SceneAudioSystem {
public:
	void Sync(
		const SceneDocument& document,
		bool playing,
		uint64_t sceneOwnerId,
		bool activeScene,
		bool finalPose = false
	);
	// Camera AfterSimulation後に一回。elapsedSecondsは前の最終標本からの実秒。
	void UpdateSpatial(const SceneDocument& document, const Camera* camera, float elapsedSeconds,
		uint64_t cameraEntity, uint64_t cameraPath, uint64_t cameraFollowOwner, bool firstPerson,
		const std::unordered_set<uint64_t>& discontinuities);
	// Pause/遷移保持中の一時停止。飛行窓のVoiceだけを停止し、履歴はすべて無効にする。
	void SuspendPoseAudio();
	// Event評価直前に、現行Bindingへ対応する自然終了Entityを一回だけ回収する。
	std::vector<uint64_t> ConsumeFinishedEntityIds(const SceneDocument& document);
	// 全要求の同期受付結果。非同期Streamingの後続障害は既存音声診断に残す。
	bool ApplyRequests(const SceneDocument& document, const std::vector<SceneAudioRequest>& requests);
	// 攻撃側が重複を除いた通知をActive Sceneの非ループSFXへ渡す。
	void PlayAttackSfx(const std::string& clipPath);
	void PrepareForSceneTransition();
	void Clear();

private:
	struct Binding {
		Audio::PlaybackHandle handle;
		AudioClipPtr clip;
		uint64_t entityId = 0;
		uint64_t componentLocalId = 0;
		std::string clipPath;
		std::string spatialMode;
		bool wasActive = false;
		bool streamFromDisk = false;
		bool persistent = false;
		bool playOnEnable = false;
		bool explicitRequest = false;
		bool initialSpatialPending = false;
		std::optional<Vector3> previousPosition;
	};
	struct ListenerSample {
		Vector3 position{};
		const Camera* camera = nullptr;
		uint64_t entity = 0, component = 0, cameraEntity = 0, cameraPath = 0, cameraFollowOwner = 0;
		bool hybrid = false, firstPerson = false;
		bool SameSource(const ListenerSample& other) const;
	};

	static uint64_t MakeBindingKey(uint64_t entityId, uint64_t componentLocalId);
	void Preload(const SceneComponent& component, Binding& binding);
	AudioClipPtr PrepareClip(const SceneComponent& component, Binding& binding);
	Audio::PlaybackHandle Play(const SceneComponent& component, Binding& binding);
	void StopAttackSfx();
	void ResetSpatialHistory();
	void ResumePoseAudio();
	std::optional<ListenerSample> previousListener_;
	bool poseAudioSuspended_ = false;
	std::unordered_map<uint64_t, Binding> bindings_;
	std::unordered_map<std::string, AudioClipPtr> attackClips_;
	std::vector<Audio::PlaybackHandle> attackVoices_;
	bool playSessionStarted_ = false;
	bool activeScene_ = false;
	uint64_t sceneOwnerId_ = 0;
	uint64_t documentGeneration_ = 0;
};
