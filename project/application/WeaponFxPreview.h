// 役割: 素材draftの隔離ビューと、攻撃編集時だけ再構成する帯のGPU資源を所有する。
#pragma once

#include "../engine/3d/Camera.h"
#include "../engine/base/PlayerCombatPreview.h"
#include "../engine/base/SceneRenderTarget.h"
#include "../engine/effect/RaymarchVolumeRenderer.h"
#include "../engine/effect/WeaponTrailRenderer.h"
#include "../engine/particle/ParticleEffectEditor.h"
#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

class DebugRenderer;
class FullscreenCopy;
class Object3d;
class SrvManager;

class WeaponFxPreview final {
public:
	WeaponFxPreview(DirectXCommon& dx, SrvManager& srv);
	~WeaponFxPreview();
	// 呼出元は前回のGPU提出完了後に使用・破棄する。戻り値のSRVは当該ImGuiフレーム用。
	ParticleEditPreviewResult DrawDraft(const ExtendedParticleEditPreviewRequest& request, FullscreenCopy& copy,
		float deltaSeconds, uint64_t recordingSerial, uint64_t completedSerial);
	// 対象PrefabのHDRと深度が結合済みの間に描画。編集元・攻撃時計・ゲームの発生器は変更しない。
	void DrawAttack(const Camera& camera, const SceneDocument& source, const PlayerCombatEditor::Subject& subject,
		std::span<const SceneParticleRule> rows, float time, uint64_t recordingSerial, uint64_t completedSerial,
		bool showVolume, std::string_view draftPath, const WeaponTrailEffectDesc* draft);
	// Call after closing the Prefab HDR pass with the same view and serial. Empty means use the original color.
	D3D12_GPU_DESCRIPTOR_HANDLE ComposeAttack(const Camera& camera, const SceneRenderTarget& scene,
		uint64_t recordingSerial, uint64_t completedSerial);
private:
	bool PrepareTarget(std::unique_ptr<SceneRenderTarget>& target, uint32_t width, uint32_t height, bool depth);
	bool PrepareGuides(bool grid, bool cube);
	const WeaponTrailEffectDesc* ResolveTrail(const std::string& path);
	const Matrix4x4* ResolveWeaponPose(const SceneDocument& source, const PlayerCombatEditor::Subject& subject, float time);
	static constexpr size_t kMaxAttackStrips = 8;
	// Own the samples borrowed by the volume view until ComposeAttack consumes it.
	std::array<std::vector<WeaponTrailSample>, kMaxAttackStrips> attackSamples_;
	RaymarchTrailVolumeView attackVolume_;
	std::unique_ptr<SceneRenderTarget> attackComposite_;
	std::unique_ptr<FullscreenCopy> attackCopy_;
	uint64_t attackCopySerial_ = 0;
	DirectXCommon& dx_;
	SrvManager& srv_;
	WeaponTrailRenderer trail_;
	RaymarchVolumeRenderer volume_;
	bool trailReady_ = false;
	Camera camera_;
	std::unique_ptr<SceneRenderTarget> scene_, composite_;
	std::unique_ptr<Object3d> cube_;
	std::unique_ptr<DebugRenderer> grid_;
	uint64_t session_ = 0, revision_ = 0, reset_ = 0, emit_ = 0;
	double clock_ = 0;
	bool single_ = false;
	struct CachedTrail {
		std::filesystem::file_time_type stamp{};
		std::optional<WeaponTrailEffectDesc> desc;
	};
	std::map<std::string, CachedTrail> assets_;
	PlayerCombatEditor::Subject subject_;
	uint64_t generation_ = 0, sourceRevision_ = 0;
	std::map<float, std::optional<Matrix4x4>> poses_;
};
