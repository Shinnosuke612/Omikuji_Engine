// 役割: AudioSourceの有効状態とEvent要求を2D／3D Audio Voiceへ反映する。
#include "SceneAudioSystem.h"

#include "../events/SceneEventSystem.h"
#include "../../../../engine/3d/Camera.h"
#include "../../../../engine/scene/SceneDocument.h"
#include "../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../engine/scene/SceneTransformResolver.h"
#include "../../../../engine/math/Math.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace {
	struct SpatialPose {
		Vector3 position{};
		Vector3 front = { 0.0f, 0.0f, 1.0f };
		Vector3 top = { 0.0f, 1.0f, 0.0f };
	};

	AudioBus ToAudioBus(const std::string& value) {
		if (value == "BGM") return AudioBus::BGM;
		if (value == "UI") return AudioBus::UI;
		if (value == "Ambience") return AudioBus::Ambience;
		return AudioBus::SFX;
	}

	Vector3 NormalizeOr(const Vector3& value, const Vector3& fallback) {
		return Math::Length(value) > 0.0001f
			? Math::Normalize(value)
			: fallback;
	}

	SpatialPose MakePose(const Matrix4x4& world) {
		SpatialPose result{};
		result.position = { world.m[3][0], world.m[3][1], world.m[3][2] };
		result.front = NormalizeOr(
			{ world.m[2][0], world.m[2][1], world.m[2][2] },
			{ 0.0f, 0.0f, 1.0f }
		);
		Vector3 top = {
			world.m[1][0], world.m[1][1], world.m[1][2]
		};
		top = Math::Subtract(
			top,
			Math::Multiply(result.front, Math::Dot(top, result.front))
		);
		if (Math::Length(top) <= 0.0001f) {
			const Vector3 fallback = std::abs(result.front.y) < 0.99f
				? Vector3{ 0.0f, 1.0f, 0.0f }
				: Vector3{ 0.0f, 0.0f, 1.0f };
			top = Math::Subtract(
				fallback,
				Math::Multiply(result.front, Math::Dot(fallback, result.front))
			);
		}
		result.top = NormalizeOr(top, { 0.0f, 1.0f, 0.0f });
		return result;
	}

	bool IsActiveListener(
		const SceneDocument& document,
		const SceneEntity& entity,
		const SceneComponent& component
	) {
		return component.type == "AudioListener" && component.enabled &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, entity);
	}

	bool UsesSpatialPlayback(const SceneComponent& component) {
		return component.audioSpatialMode == "ThreeD" ||
			component.audioSpatialMode == "ThreeDPointDownmix" ||
			component.audioSpatialMode == "ThreeDStereoArea";
	}

	float DopplerScale(const SceneComponent& component) {
		if (component.audioStreamFromDisk || (component.audioSpatialMode != "ThreeD" &&
			component.audioSpatialMode != "ThreeDPointDownmix") || !std::isfinite(component.audioDopplerScale)) return 0.0f;
		return std::clamp(component.audioDopplerScale, 0.0f, 1.0f);
	}

	bool FinitePosition(const Vector3& p) {
		return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
	}

	bool AffectedByPoseChange(const SceneDocument& document, uint64_t entity,
		const std::unordered_set<uint64_t>& discontinuities) {
		if (discontinuities.empty()) return false;
		for (size_t i = 0; entity && i < document.GetEntities().size(); ++i) {
			if (discontinuities.contains(entity)) return true;
			const auto* node = document.FindEntity(entity);
			entity = node ? node->parentId : 0;
		}
		return false;
	}

	std::optional<Vector3> Velocity(const Vector3& now, const Vector3& previous, float elapsed) {
		const auto velocity = Math::Multiply(Math::Subtract(now, previous), 1.0f / elapsed);
		return FinitePosition(velocity) ? std::optional<Vector3>{velocity} : std::nullopt;
	}

	bool IsStreamCompatible(const SceneComponent& component) {
		return component.audioStreamFromDisk &&
			component.audioSpatialMode == "TwoD" && component.audioBus == "BGM";
	}

	bool IsPersistentBgm(const SceneComponent& component, bool activeScene) {
		return activeScene && IsStreamCompatible(component) &&
			component.audioPersistAcrossScenes;
	}
}

uint64_t SceneAudioSystem::MakeBindingKey(uint64_t entityId, uint64_t componentLocalId) {
	return (entityId << 32) ^ componentLocalId;
}

void SceneAudioSystem::Preload(
	const SceneComponent& component,
	Binding& binding
) {
	if (
		binding.clipPath != component.audioClipPath ||
		binding.spatialMode != component.audioSpatialMode ||
		binding.streamFromDisk != component.audioStreamFromDisk
	) {
		Audio::GetInstance()->SoundStop(binding.handle);
		binding.previousPosition.reset();
		binding.clip.reset();
		binding.clipPath = component.audioClipPath;
		binding.spatialMode = component.audioSpatialMode;
		binding.streamFromDisk = component.audioStreamFromDisk;
	}
	if (
		component.audioStreamFromDisk ||
		!component.audioDecompressOnLoad ||
		component.audioClipPath.empty() ||
		binding.clip
	) {
		return;
	}
	PrepareClip(component, binding);
}

AudioClipPtr SceneAudioSystem::PrepareClip(
	const SceneComponent& component,
	Binding& binding
) {
	if (binding.clip) {
		return binding.clip;
	}
	std::string error;
	AudioClipPtr clip = Audio::GetInstance()->LoadAudioFile(
		component.audioClipPath.c_str(),
		&error
	);
	if (!clip) {
		return {};
	}
	if (component.audioSpatialMode == "ThreeDPointDownmix") {
		clip = Audio::GetInstance()->GetOrCreatePointDownmixClip(clip, &error);
	}
	binding.clip = clip;
	return binding.clip;
}

Audio::PlaybackHandle SceneAudioSystem::Play(
	const SceneComponent& component,
	Binding& binding
) {
	binding.previousPosition.reset();
	binding.initialSpatialPending = false;
	if (component.audioClipPath.empty()) {
		return {};
	}
	if (component.audioStreamFromDisk) {
		if (!IsStreamCompatible(component)) {
			return {};
		}
		std::string error;
		return Audio::GetInstance()->PlayAudioStream(
			component.audioClipPath.c_str(),
			{
				ToAudioBus(component.audioBus), component.audioVolume,
				component.audioPitch, component.audioLoop, true
			},
			&error
		);
	}
	Preload(component, binding);
	AudioClipPtr clip = PrepareClip(component, binding);
	if (!clip) {
		return {};
	}
	if (
		(component.audioSpatialMode == "ThreeD" && clip->channelCount != 1) ||
		(component.audioSpatialMode == "ThreeDPointDownmix" && clip->channelCount != 1) ||
		(component.audioSpatialMode == "ThreeDStereoArea" && clip->channelCount != 2)
	) {
		return {};
	}
	binding.initialSpatialPending = component.audioPlayOnEnable && UsesSpatialPlayback(component);
	return Audio::GetInstance()->PlayAudioClip(clip, {
		ToAudioBus(component.audioBus), component.audioVolume,
		component.audioPitch, component.audioLoop, true, DopplerScale(component) > 0.0f,
		binding.initialSpatialPending
	});
}

void SceneAudioSystem::Sync(
	const SceneDocument& document,
	bool playing,
	uint64_t sceneOwnerId,
	bool activeScene,
	bool finalPose
) {
	if ((sceneOwnerId_ && sceneOwnerId_ != sceneOwnerId) ||
		(documentGeneration_ && documentGeneration_ != document.GetContentGeneration())) {
		Clear();
	}
	sceneOwnerId_ = sceneOwnerId;
	documentGeneration_ = document.GetContentGeneration();
	if (activeScene_ && !activeScene && sceneOwnerId_ != 0) {
		StopAttackSfx();
		Audio::GetInstance()->ReleasePersistentBgmOwner(sceneOwnerId_);
	}
	if (activeScene_ != activeScene) {
		playSessionStarted_ = false;
		ResetSpatialHistory();
		for (auto& [key, binding] : bindings_) {
			if (binding.playOnEnable) {
				Audio::GetInstance()->SoundStop(binding.handle);
				binding.wasActive = false;
			}
		}
	}
	activeScene_ = activeScene;
	if (!playing) {
		Clear();
		return;
	}
	std::unordered_set<uint64_t> requiredBindings;
	const SceneComponent* persistentPlayOnStart = nullptr;
	uint64_t persistentPlayOnStartKey = 0;
	for (const SceneEntity& entity : document.GetEntities()) {
		for (const SceneComponent& component : entity.components) {
			if (component.type != "AudioSource") continue;
			const uint64_t key = MakeBindingKey(entity.id, component.localId);
			requiredBindings.insert(key);
			Binding& binding = bindings_[key];
			binding.entityId = entity.id;
			binding.componentLocalId = component.localId;
			binding.playOnEnable = component.audioPlayOnEnable;
			const bool wasPersistent = binding.persistent;
			binding.persistent = IsPersistentBgm(component, activeScene_);
			if (wasPersistent && !binding.persistent) {
				Audio::GetInstance()->StopPersistentBgm(sceneOwnerId_, key);
			}
			const bool active = component.enabled &&
				SceneEntityQuery::IsEntityActiveInHierarchy(document, entity);
			if (active || (binding.playOnEnable && component.enabled)) {
				Preload(component, binding);
			}
			// ActiveトラックとEventの最終結果を待つ。旧PlayOnStartは従来の先行Syncを使う。
			if (binding.playOnEnable && !finalPose && !(binding.persistent && component.audioPlayOnStart)) continue;
			if (!active) {
				binding.previousPosition.reset();
				Audio::GetInstance()->ResetSpatialPitch(binding.handle);
			}
			if (!active && binding.wasActive && component.audioStopOnDisable) {
				if (binding.persistent) {
					Audio::GetInstance()->StopPersistentBgm(sceneOwnerId_, key);
				} else {
					Audio::GetInstance()->SoundStop(binding.handle);
				}
			}
			const bool playOnStart = !playSessionStarted_ && component.audioPlayOnStart;
			const bool playOnEnable = finalPose && activeScene_ && binding.playOnEnable && !binding.wasActive;
			if (active && (!binding.playOnEnable || !binding.explicitRequest) && (playOnStart || playOnEnable)) {
				if (binding.persistent) {
					if (playOnEnable) {
						Audio::GetInstance()->ResolvePersistentBgm({
							sceneOwnerId_, key, component.audioClipPath,
							{ToAudioBus(component.audioBus), component.audioVolume, component.audioPitch, component.audioLoop, true},
							component.audioBgmFadeSeconds
						});
					} else if (!persistentPlayOnStart) {
						persistentPlayOnStart = &component;
						persistentPlayOnStartKey = key;
					}
				} else {
					if (playOnEnable) Audio::GetInstance()->SoundStop(binding.handle);
					binding.handle = Play(component, binding);
				}
			}
			binding.wasActive = active;
			if (finalPose) binding.explicitRequest = false;
		}
	}
	for (auto iterator = bindings_.begin(); iterator != bindings_.end();) {
		if (!requiredBindings.contains(iterator->first)) {
			if (iterator->second.persistent) {
				Audio::GetInstance()->StopPersistentBgm(sceneOwnerId_, iterator->first);
			} else {
				Audio::GetInstance()->SoundStop(iterator->second.handle);
			}
			iterator = bindings_.erase(iterator);
		} else {
			++iterator;
		}
	}
	if (!playSessionStarted_ && activeScene_) {
		if (persistentPlayOnStart) {
			Audio::GetInstance()->ResolvePersistentBgm({
				sceneOwnerId_,
				persistentPlayOnStartKey,
				persistentPlayOnStart->audioClipPath,
				{
					ToAudioBus(persistentPlayOnStart->audioBus),
					persistentPlayOnStart->audioVolume,
					persistentPlayOnStart->audioPitch,
					persistentPlayOnStart->audioLoop,
					true
				},
				persistentPlayOnStart->audioBgmFadeSeconds
			});
		} else {
			Audio::GetInstance()->ResolveNoPersistentBgm(sceneOwnerId_);
		}
	}
	playSessionStarted_ = true;
}

bool SceneAudioSystem::ListenerSample::SameSource(const ListenerSample& other) const {
	return camera == other.camera && entity == other.entity && component == other.component &&
		cameraEntity == other.cameraEntity && cameraPath == other.cameraPath &&
		cameraFollowOwner == other.cameraFollowOwner && hybrid == other.hybrid && firstPerson == other.firstPerson;
}

void SceneAudioSystem::UpdateSpatial(const SceneDocument& document, const Camera* camera, float elapsedSeconds,
	uint64_t cameraEntity, uint64_t cameraPath, uint64_t cameraFollowOwner, bool firstPerson,
	const std::unordered_set<uint64_t>& discontinuities) {
	const SceneEntity* listenerEntity = nullptr;
	const SceneComponent* listenerComponent = nullptr;
	for (const SceneEntity& entity : document.GetEntities()) {
		for (const SceneComponent& component : entity.components) {
			if (!IsActiveListener(document, entity, component)) {
				continue;
			}
			// Validatorは複数をErrorにする。RuntimeはDocument順の最初を選び続ける。
			listenerEntity = &entity;
			listenerComponent = &component;
			break;
		}
		if (listenerComponent) {
			break;
		}
	}

	if (!camera && (!listenerComponent || listenerComponent->audioListenerMode != "Entity")) {
		ResetSpatialHistory();
		ResumePoseAudio();
		return;
	}
	SpatialPose listener = camera
		? MakePose(camera->GetWorldMatrix())
		: SpatialPose{};
	if (listenerEntity && listenerComponent) {
		const SpatialPose entityPose = MakePose(
			SceneTransformResolver::ResolveSceneWorldMatrix(document, *listenerEntity)
		);
		if (listenerComponent->audioListenerMode == "Entity") {
			listener = entityPose;
		} else if (listenerComponent->audioListenerMode == "Hybrid") {
			// HybridはPlayer等の位置を保ち、三人称Cameraの最終姿勢だけを借用する。
			listener.position = entityPose.position;
		}
	}

	if (!FinitePosition(listener.position)) {
		// 無効な標本をパンへ渡さず、直前の定位のまま音程を戻す。
		ResetSpatialHistory();
		ResumePoseAudio();
		return;
	}
	const bool entityPosition = listenerComponent &&
		(listenerComponent->audioListenerMode == "Entity" || listenerComponent->audioListenerMode == "Hybrid");
	const bool usesCamera = !entityPosition || listenerComponent->audioListenerMode == "Hybrid";
	const ListenerSample current{listener.position, usesCamera ? camera : nullptr,
		listenerEntity ? listenerEntity->id : 0, listenerComponent ? listenerComponent->localId : 0,
		usesCamera ? cameraEntity : 0, usesCamera ? cameraPath : 0, usesCamera ? cameraFollowOwner : 0,
		entityPosition && usesCamera, usesCamera && firstPerson};
	const bool listenerCut = (entityPosition && AffectedByPoseChange(document, current.entity, discontinuities)) ||
		(usesCamera && (AffectedByPoseChange(document, cameraEntity, discontinuities) ||
			AffectedByPoseChange(document, cameraPath, discontinuities) ||
			AffectedByPoseChange(document, cameraFollowOwner, discontinuities)));
	const auto listenerVelocity = !poseAudioSuspended_ && previousListener_ &&
		current.SameSource(*previousListener_) && !listenerCut && std::isfinite(elapsedSeconds) && elapsedSeconds > 0.0f
		? Velocity(listener.position, previousListener_->position, elapsedSeconds) : std::nullopt;
	previousListener_ = current;

	for (const SceneEntity& entity : document.GetEntities()) {
		std::optional<SpatialPose> emitter;
		for (const SceneComponent& component : entity.components) {
			if (
				component.type != "AudioSource" ||
				!UsesSpatialPlayback(component) ||
				!component.enabled ||
				!SceneEntityQuery::IsEntityActiveInHierarchy(document, entity)
			) {
				continue;
			}
			const auto found = bindings_.find(MakeBindingKey(entity.id, component.localId));
			if (found == bindings_.end() || !found->second.handle.IsValid()) {
				continue;
			}
			if (!emitter) emitter = MakePose(SceneTransformResolver::ResolveSceneWorldMatrix(document, entity));
			auto& binding = found->second;
			if (!FinitePosition(emitter->position)) {
				binding.previousPosition.reset();
				Audio::GetInstance()->ResetSpatialPitch(binding.handle);
				continue;
			}
			const float doppler = DopplerScale(component);
			const auto emitterVelocity = doppler > 0.0f && listenerVelocity && binding.previousPosition &&
				!AffectedByPoseChange(document, entity.id, discontinuities)
				? Velocity(emitter->position, *binding.previousPosition, elapsedSeconds) : std::nullopt;
			binding.previousPosition = doppler > 0.0f ? std::optional<Vector3>{emitter->position} : std::nullopt;
			const bool localized = Audio::GetInstance()->SetSpatialParameters(binding.handle, {
				listener.position,
				listener.front,
				listener.top,
				emitter->position,
				emitter->front,
				emitter->top,
				component.audioMinimumDistance,
				component.audioMaximumDistance,
				component.audioSpatialMode == "ThreeDStereoArea"
					? AudioSpatialLayout::StereoArea
					: AudioSpatialLayout::Point,
				component.audioStereoAreaWidth,
				listenerVelocity.value_or(Vector3{}), emitterVelocity.value_or(Vector3{}),
				emitterVelocity ? doppler : 0.0f
			});
			if (localized) binding.initialSpatialPending = false;
		}
	}
	ResumePoseAudio();
}

void SceneAudioSystem::ResetSpatialHistory() {
	previousListener_.reset();
	for (auto& [key, binding] : bindings_) {
		binding.previousPosition.reset();
		Audio::GetInstance()->ResetSpatialPitch(binding.handle);
	}
}

void SceneAudioSystem::SuspendPoseAudio() {
	if (poseAudioSuspended_) return;
	poseAudioSuspended_ = true;
	ResetSpatialHistory();
	for (auto& [key, binding] : bindings_) {
		if (binding.playOnEnable) Audio::GetInstance()->SetScenePlaybackSuspended(binding.handle, true);
	}
}

void SceneAudioSystem::ResumePoseAudio() {
	// 新規の飛行Voiceも、初回の定位と音程を反映した後で開始する。
	poseAudioSuspended_ = false;
	for (auto& [key, binding] : bindings_) {
		if (binding.playOnEnable && !binding.initialSpatialPending)
			Audio::GetInstance()->SetScenePlaybackSuspended(binding.handle, false);
	}
}

std::vector<uint64_t> SceneAudioSystem::ConsumeFinishedEntityIds(
	const SceneDocument& document
) {
	std::vector<uint64_t> finishedEntityIds;
	std::unordered_set<uint64_t> emittedEntityIds;
	for (auto& [bindingKey, binding] : bindings_) {
		const SceneEntity* entity = document.FindEntity(binding.entityId);
		const SceneComponent* component = nullptr;
		if (entity) {
			const auto foundComponent = std::find_if(
				entity->components.begin(),
				entity->components.end(),
				[componentLocalId = binding.componentLocalId](
					const SceneComponent& candidate
				) {
					return candidate.type == "AudioSource" &&
						candidate.localId == componentLocalId;
				}
			);
			if (foundComponent != entity->components.end()) {
				component = &*foundComponent;
			}
		}
		const bool activeBinding = component && component->enabled &&
			SceneEntityQuery::IsEntityActiveInHierarchy(document, *entity);
		bool finished = false;
		if (binding.persistent) {
			finished = Audio::GetInstance()->ConsumePersistentBgmCompletion(
				sceneOwnerId_, bindingKey
			);
		} else {
			finished = Audio::GetInstance()->ConsumeNaturalCompletion(binding.handle);
			if (finished) {
				binding.handle = {};
			}
		}
		if (finished && activeBinding && emittedEntityIds.insert(entity->id).second) {
			finishedEntityIds.push_back(entity->id);
		}
	}
	return finishedEntityIds;
}

bool SceneAudioSystem::ApplyRequests(const SceneDocument& document, const std::vector<SceneAudioRequest>& requests) {
	bool accepted = true;
	for (const SceneAudioRequest& request : requests) {
		const SceneEntity* entity = request.entityId != 0 ? document.FindEntity(request.entityId) : nullptr;
		if (!entity || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *entity)) { accepted = false; continue; }
		const SceneComponent* component = SceneEntityQuery::FindEnabledComponent(*entity, "AudioSource");
		if (!component) { accepted = false; continue; }
		Binding& binding = bindings_[MakeBindingKey(entity->id, component->localId)];
		const uint64_t bindingKey = MakeBindingKey(entity->id, component->localId);
		binding.entityId = entity->id;
		binding.componentLocalId = component->localId;
		binding.playOnEnable = component->audioPlayOnEnable;
		binding.explicitRequest = true;
		binding.persistent = IsPersistentBgm(*component, activeScene_);
		if (request.type == SceneAudioRequestType::Play) {
			if (binding.persistent) {
				accepted &= Audio::GetInstance()->ResolvePersistentBgm({
					sceneOwnerId_, bindingKey, component->audioClipPath,
					{
						ToAudioBus(component->audioBus), component->audioVolume,
						component->audioPitch, component->audioLoop, true
					},
					component->audioBgmFadeSeconds
				});
			} else {
				Audio::GetInstance()->SoundStop(binding.handle);
				binding.handle = Play(*component, binding);
				accepted &= binding.handle.IsValid();
			}
		} else if (request.type == SceneAudioRequestType::Stop) {
			if (binding.persistent) Audio::GetInstance()->StopPersistentBgm(sceneOwnerId_, bindingKey);
			else Audio::GetInstance()->SoundStop(binding.handle);
		} else if (request.type == SceneAudioRequestType::Pause) {
			binding.previousPosition.reset();
			Audio::GetInstance()->ResetSpatialPitch(binding.handle);
			if (binding.persistent) Audio::GetInstance()->PausePersistentBgm(sceneOwnerId_, bindingKey);
			else Audio::GetInstance()->Pause(binding.handle);
		} else if (request.type == SceneAudioRequestType::Resume) {
			binding.previousPosition.reset();
			Audio::GetInstance()->ResetSpatialPitch(binding.handle);
			if (binding.persistent) Audio::GetInstance()->ResumePersistentBgm(sceneOwnerId_, bindingKey);
			else Audio::GetInstance()->Resume(binding.handle);
		}
	}
	return accepted;
}

void SceneAudioSystem::PlayAttackSfx(const std::string& clipPath) {
	if (!activeScene_ || !playSessionStarted_ || clipPath.empty()) return;
	auto* audio = Audio::GetInstance();
	std::erase_if(attackVoices_, [&](const Audio::PlaybackHandle& handle) { return !audio->IsPlaying(handle); });
	auto [clip, inserted] = attackClips_.try_emplace(clipPath);
	if (inserted) clip->second = audio->LoadAudioFile(clipPath.c_str());
	if (clip->second) {
		const auto voice = audio->PlayAudioClip(clip->second, {AudioBus::SFX});
		if (voice.IsValid()) attackVoices_.push_back(voice);
	}
}

void SceneAudioSystem::StopAttackSfx() {
	for (auto& voice : attackVoices_) Audio::GetInstance()->SoundStop(voice);
	attackVoices_.clear();
}

void SceneAudioSystem::PrepareForSceneTransition() {
	StopAttackSfx();
	if (sceneOwnerId_ != 0) {
		Audio::GetInstance()->BeginPersistentBgmSceneTransition(sceneOwnerId_);
	}
}

void SceneAudioSystem::Clear() {
	StopAttackSfx();
	attackClips_.clear();
	for (auto& [key, binding] : bindings_) {
		Audio::GetInstance()->SoundStop(binding.handle);
	}
	if (sceneOwnerId_ != 0) {
		Audio::GetInstance()->ReleasePersistentBgmOwner(sceneOwnerId_);
	}
	bindings_.clear();
	previousListener_.reset();
	poseAudioSuspended_ = false;
	documentGeneration_ = 0;
	playSessionStarted_ = false;
	activeScene_ = false;
	sceneOwnerId_ = 0;
}
