// 役割: 編集用HDRと深度にだけ専用素材を描き、攻撃表示では元クリップから時刻ごとの武器姿勢を取得する。
#include "WeaponFxPreview.h"
#include "../engine/2d/TextureManager.h"
#include "../engine/3d/ModelManager.h"
#include "../engine/3d/Object3d.h"
#include "../engine/3d/Object3dCommon.h"
#include "../engine/3d/SrvManager.h"
#include "../engine/base/FullscreenCopy.h"
#include "../engine/base/RenderFormats.h"
#include "../engine/debug/DebugRenderer.h"
#include "../engine/debug/EditorGridRenderer.h"
#include "../engine/math/Math.h"
#include "../engine/scene/SceneTransformResolver.h"
#include "../engine/utility/EditableResourcePath.h"
#include "../engine/utility/StringUtility.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace {
	constexpr double kSampleRate = 120.0;

	Vector3 WorldPoint(const Vector3& p, const Matrix4x4& m) {
		return {p.x*m.m[0][0] + p.y*m.m[1][0] + p.z*m.m[2][0] + m.m[3][0],
			p.x*m.m[0][1] + p.y*m.m[1][1] + p.z*m.m[2][1] + m.m[3][1],
			p.x*m.m[0][2] + p.y*m.m[1][2] + p.z*m.m[2][2] + m.m[3][2]};
	}

	// 区間両端も含め、絶対時計の格子点を一度ずつ採る。大きなfloat時刻でもループ回数は有界。
	template<class Sample>
	std::vector<WeaponTrailSample> BuildSamples(float start, float end, Sample sample) {
		std::vector<WeaponTrailSample> points;
		if (!(start < end)) return points;
		auto append = [&](float time) {
			if (!points.empty() && time <= points.back().timeSeconds) return true;
			WeaponTrailSample p{};
			if (!sample(time, p.baseWorld, p.tipWorld)) return false;
			p.timeSeconds = time;
			if (!points.empty()) {
				const auto& last = points.back();
				const float baseStep = Math::Length(Math::Subtract(p.baseWorld, last.baseWorld));
				const float tipStep = Math::Length(Math::Subtract(p.tipWorld, last.tipWorld));
				p.distance = last.distance + 0.5f * (baseStep + tipStep);
			}
			points.push_back(p);
			return true;
		};
		if (!append(start)) return {};
		const double first = std::floor(start * kSampleRate) + 1.0;
		for (int i = 0; i < 94; ++i) {
			const float t = static_cast<float>((first + i) / kSampleRate);
			if (t >= end) break;
			if (!append(t)) return {};
		}
		if (!append(end)) return {};
		return points;
	}

	std::optional<WeaponTrailStrip> MakeStrip(const WeaponTrailEffectDesc& d, std::span<const WeaponTrailSample> points) {
		auto* textures = TextureManager::GetInstance();
		if (points.size() < 2 || !textures->LoadTexture(d.textureFilePath)) return std::nullopt;
		return WeaponTrailStrip{points, {d.color.x, d.color.y, d.color.z, d.opacity}, d.lifetimeSeconds,
			d.blendMode, textures->GetSrvIndex(d.textureFilePath)};
	}
}

WeaponFxPreview::WeaponFxPreview(DirectXCommon& dx, SrvManager& srv) : dx_(dx), srv_(srv) {
	camera_.SetOrbitMode(true);
	camera_.SetFovY(0.7f);
	camera_.SetNearClip(0.01f);
}
WeaponFxPreview::~WeaponFxPreview() = default;

bool WeaponFxPreview::PrepareTarget(std::unique_ptr<SceneRenderTarget>& target, uint32_t width, uint32_t height, bool depth) {
	if (!target) {
		SceneRenderTarget::Desc desc{};
		desc.width = width;
		desc.height = height;
		desc.format = RenderFormats::kSceneHdrFormat;
		desc.createDepth = depth;
		desc.clearColor[0] = 0.035f;
		desc.clearColor[1] = 0.04f;
		desc.clearColor[2] = 0.05f;
		auto fresh = std::make_unique<SceneRenderTarget>();
		if (!fresh->Initialize(&dx_, &srv_, desc)) return false;
		target = std::move(fresh);
	} else if (target->GetWidth() != width || target->GetHeight() != height) {
		target->Resize(width, height);
	}
	return target->GetWidth() == width && target->GetHeight() == height && target->GetSrvGpuHandle().ptr;
}

bool WeaponFxPreview::PrepareGuides(bool grid, bool cube) {
	if (grid && !grid_) grid_ = DebugRenderer::GetInstance()->CreatePreviewRenderer(512);
	if (cube && !cube_) {
		auto* manager = ModelManager::GetInstance();
		manager->LoadModel("Cube.obj");
		auto* model = manager->FindModel("Cube.obj");
		if (!model) return false;
		auto candidate = std::make_unique<Object3d>();
		if (!candidate->Initialize(Object3dCommon::GetInstance()) || !candidate->SetModel(model)) return false;
		cube_ = std::move(candidate);
		cube_->SetEnableLighting(false);
		cube_->SetEnvironmentCoefficient(0.0f);
		cube_->SetColor({0.24f,0.25f,0.28f,1.0f});
	}
	return !grid || grid_ != nullptr;
}

const WeaponTrailEffectDesc* WeaponFxPreview::ResolveTrail(const std::string& path) {
	std::error_code ec;
	const auto stamp = std::filesystem::last_write_time(
		EditableResourcePath::Resolve(StringUtility::ToPath(path)), ec);
	if (ec) return nullptr;
	auto found = assets_.find(path);
	if (found == assets_.end() || found->second.stamp != stamp) {
		CachedTrail asset{stamp, std::nullopt};
		WeaponTrailEffectDesc desc;
		if (ParticleEffectResource::LoadWeaponTrailEffect(path, desc)) asset.desc = std::move(desc);
		if (assets_.size() >= 32 && found == assets_.end()) assets_.clear();
		found = assets_.insert_or_assign(path, std::move(asset)).first;
	}
	return found->second.desc ? &*found->second.desc : nullptr;
}

const Matrix4x4* WeaponFxPreview::ResolveWeaponPose(const SceneDocument& source,
	const PlayerCombatEditor::Subject& subject, float time) {
	auto found = poses_.find(time);
	if (found == poses_.end()) {
		// 保持するのは評価済みの行列だけ。装備・前進・槍の専用軌道は表示コピーと同じ評価器へ委ねる。
		PlayerCombatPreview pose;
		std::optional<Matrix4x4> world;
		if (pose.RebuildAndSample(source, subject, time)) {
			const auto* document = pose.GetDocument();
			if (const auto* weapon = document->FindEntity(subject.entityId))
				world = SceneTransformResolver::ResolveSceneWorldMatrix(*document, *weapon);
		}
		if (poses_.size() >= 256) poses_.clear();
		found = poses_.emplace(time, world).first;
	}
	return found->second ? &*found->second : nullptr;
}

void WeaponFxPreview::DrawAttack(const Camera& camera, const SceneDocument& source,
	const PlayerCombatEditor::Subject& subject, std::span<const SceneParticleRule> rows, float time,
	uint64_t recordingSerial, uint64_t completedSerial, bool showVolume, std::string_view draftPath,
	const WeaponTrailEffectDesc* draft) {
	attackVolume_ = {};
	attackVolume_.nowSeconds = time;
	if (!std::isfinite(time) || recordingSerial <= completedSerial) return;
	if (generation_ != source.GetContentGeneration() || sourceRevision_ != source.GetRevision() ||
		subject_.entityId != subject.entityId || subject_.actorId != subject.actorId ||
		subject_.componentId != subject.componentId || subject_.attackName != subject.attackName) {
		poses_.clear();
		subject_ = subject;
		generation_ = source.GetContentGeneration();
		sourceRevision_ = source.GetRevision();
	}
	std::vector<WeaponTrailStrip> strips;
	for (const auto& row : rows) {
		if (strips.size() == attackSamples_.size()) break;
		if (row.particleAttackName != subject.attackName || time <= row.particleAttackTime ||
			time - row.particleAttackEndTime >= 0.5f || !row.HasValidTrailPoints()) continue;
		const auto* d = draft && !draftPath.empty() && row.particleEffectPath == draftPath
			? draft : ResolveTrail(row.particleEffectPath);
		if (!d || !ParticleEffectResource::ValidateWeaponTrailEffect(*d)) continue;
		float start = (std::max)(row.particleAttackTime, time - d->lifetimeSeconds);
		float end = (std::min)(time, std::nextafter(row.particleAttackEndTime, row.particleAttackTime));
		auto& points = attackSamples_[strips.size()];
		points = BuildSamples(start, end, [&](float t, Vector3& base, Vector3& tip) {
			const auto* m = ResolveWeaponPose(source, subject, t);
			if (!m) return false;
			base = WorldPoint(row.particleTrailBaseLocal, *m);
			tip = WorldPoint(row.particleTrailTipLocal, *m);
			return true;
		});
		if (auto strip = MakeStrip(*d, points)) {
			strips.push_back(*strip);
			if (showVolume && d->volumeOverlay && !d->volumeOverlayInvalid && d->volumeOverlay->halfThickness > 0.0f) {
				attackVolume_.items[attackVolume_.count++] = {points, strip->color, d->lifetimeSeconds, *d->volumeOverlay};
			}
		}
	}
	if (strips.empty()) return;
	std::string diagnostic;
	if (!trailReady_) trailReady_ = trail_.Initialize(dx_, diagnostic);
	if (trailReady_) {
		trail_.Draw(camera.GetViewProjectionMatrix(), strips, time, recordingSerial, completedSerial);
	} else {
		attackVolume_.count = 0;
	}
}

D3D12_GPU_DESCRIPTOR_HANDLE WeaponFxPreview::ComposeAttack(const Camera& camera, const SceneRenderTarget& scene,
	uint64_t recordingSerial, uint64_t completedSerial) {
	if (!attackVolume_.count || !scene.GetDepthSrvGpuHandle().ptr || !volume_.Initialize(dx_) ||
		!PrepareTarget(attackComposite_, scene.GetWidth(), scene.GetHeight(), false)) return {};
	if (!attackCopy_) {
		attackCopy_ = std::make_unique<FullscreenCopy>();
		attackCopy_->Initialize(&dx_);
	}
	if (attackCopySerial_ != recordingSerial) {
		attackCopy_->BeginFrame();
		attackCopySerial_ = recordingSerial;
	}
	const auto color = scene.GetSrvGpuHandle();
	attackComposite_->Begin();
	srv_.PreDraw();
	attackCopy_->SetParameters({});
	attackCopy_->Draw(color, scene.GetDepthSrvGpuHandle(), color,
		FullscreenCopy::Effect::kCopy, FullscreenCopy::OutputFormat::kSceneHdr);
	const auto submitted = volume_.Draw(camera, *attackComposite_, scene, {}, &attackVolume_, recordingSerial, completedSerial);
	attackComposite_->End();
	attackVolume_.count = 0;
	return submitted ? attackComposite_->GetSrvGpuHandle() : D3D12_GPU_DESCRIPTOR_HANDLE{};
}
 
ParticleEditPreviewResult WeaponFxPreview::DrawDraft(const ExtendedParticleEditPreviewRequest& r,
	FullscreenCopy& copy, float deltaSeconds, uint64_t recordingSerial, uint64_t completedSerial) {
	ParticleEditPreviewResult result{};
	result.sessionId = r.sessionId;
	result.revision = r.revision;
	result.failed = true;
	const auto* ribbon = std::get_if<WeaponTrailEffectDesc>(&r.draft);
	const auto* volume = std::get_if<RaymarchVolumeEffectDesc>(&r.draft);
	if (!r.sessionId || !r.width || !r.height || r.width > 4096 || r.height > 4096 ||
		!std::isfinite(r.yaw) || !std::isfinite(r.pitch) || !std::isfinite(r.zoom) ||
		recordingSerial <= completedSerial) return result;

	if (ribbon && ParticleEffectResource::ValidateWeaponTrailEffect(*ribbon)) {
		std::string diagnostic;
		if (!trailReady_) trailReady_ = trail_.Initialize(dx_, diagnostic);
		if (!trailReady_ || !TextureManager::GetInstance()->LoadTexture(ribbon->textureFilePath)) return result;
	} else if (volume && ParticleEffectResource::ValidateRaymarchVolumeEffect(*volume)) {
		if (!volume_.Initialize(dx_) || !PrepareTarget(composite_, r.width, r.height, false)) return result;
	} else {
		return result;
	}
	if (!PrepareTarget(scene_, r.width, r.height, true) || !PrepareGuides(r.showGrid, r.showReferenceCube)) return result;

	if (session_ != r.sessionId || revision_ != r.revision || reset_ != r.resetSerial || emit_ != r.emitSerial) {
		single_ = session_ == r.sessionId && emit_ != r.emitSerial;
		clock_ = 0.0;
	} else if (std::isfinite(deltaSeconds)) {
		clock_ += std::clamp(deltaSeconds, 0.0f, 0.1f);
	}
	session_ = r.sessionId;
	revision_ = r.revision;
	reset_ = r.resetSerial;
	emit_ = r.emitSerial;
	const float extent = volume ? volume->radius +
		(volume->shape == RaymarchVolumeShape::Capsule ? volume->capsuleHalfLength : 0.0f) : 1.5f;
	const Vector3 center{0.0f, extent, 0.0f};
	const float aspect = static_cast<float>(r.width) / r.height;
	const float distance = extent * 3.6f * std::clamp(r.zoom, 0.2f, 5.0f) / (std::min)(1.0f, aspect);
	camera_.SetOrbitTarget(center);
	camera_.SetAspectRatio(aspect);
	camera_.SetNearClip((std::max)(0.00001f, extent * 0.002f));
	camera_.SetFarClip(distance + extent * 16.0f);
	camera_.SetOrbitDistance(distance);
	camera_.SetOrbitAngle(r.yaw, r.pitch);
	camera_.UpdatePreviewMatrices();

	scene_->Begin();
	srv_.PreDraw();
	if (r.showReferenceCube) {
		const float offset = volume ? volume->radius * 0.7f : 1.0f;
		cube_->SetCamera(&camera_);
		// Cube.obj は各軸 -1～+1。基準物の一辺は素材寸法によらず1ワールド単位。
		cube_->SetScale({0.5f, 0.5f, 0.5f});
		cube_->SetTranslate({offset + 0.35f, center.y, -0.15f});
		cube_->UpdateForCamera(&camera_);
		Object3dCommon::GetInstance()->SetCommonRenderState();
		cube_->Draw();
	}
	if (r.showGrid) {
		EditorGridSettings settings;
		settings.spacing = 1.0f;
		settings.extent = 50.0f;
		grid_->Clear();
		EditorGridRenderer::AddGrid(*grid_, settings);
		grid_->Draw(&camera_);
	}
	std::vector<WeaponTrailSample> draftPoints;
	RaymarchTrailVolumeView draftVolume{};
	if (ribbon) {
		const float now = static_cast<float>(single_ ? clock_ : std::fmod(clock_, 1024.0));
		const float start = (std::max)(0.0f, now - ribbon->lifetimeSeconds);
		const float end = single_ ? (std::min)(now, 0.65f) : now;
		draftPoints = BuildSamples(start, end, [&](float t, Vector3& base, Vector3& tip) {
			const float angle = 5.0f * t;
			const float x = std::sin(angle), z = std::cos(angle);
			base = {0.48f*x, center.y + 0.12f*x, 0.48f*z};
			tip = {1.48f*x, center.y + 0.48f*x, 1.48f*z};
			return true;
		});
		if (auto strip = MakeStrip(*ribbon, draftPoints)) {
			trail_.Draw(camera_.GetViewProjectionMatrix(), std::span(&*strip, 1), now, recordingSerial, completedSerial);
			if (ribbon->volumeOverlay && !ribbon->volumeOverlayInvalid && ribbon->volumeOverlay->halfThickness > 0.0f) {
				draftVolume.items[0] = {draftPoints, strip->color, ribbon->lifetimeSeconds, *ribbon->volumeOverlay};
				draftVolume.count = 1;
				draftVolume.nowSeconds = now;
			}
		}
	}
	scene_->End();

	auto* output = scene_.get();
	const bool composeTrail = draftVolume.count && volume_.Initialize(dx_) && PrepareTarget(composite_, r.width, r.height, false);
	if (volume || composeTrail) {
		// 同じカメラの不透明色をコピーしてから、読み取り専用の元深度で積分区間を切る。
		composite_->Begin();
		srv_.PreDraw();
		copy.SetParameters({});
		copy.Draw(scene_->GetSrvGpuHandle(), scene_->GetDepthSrvGpuHandle(), scene_->GetSrvGpuHandle(),
			FullscreenCopy::Effect::kCopy, FullscreenCopy::OutputFormat::kSceneHdr);
		if (composeTrail) {
			volume_.Draw(camera_, *composite_, *scene_, {}, &draftVolume, recordingSerial, completedSerial);
		} else if (!single_ || clock_ < volume->lifetimeSeconds) {
			RaymarchVolumeDrawItem item;
			item.id = r.sessionId;
			item.localToWorld = MakeTranslateMatrix(center);
			item.shape = volume->shape;
			item.radius = volume->radius;
			item.halfLength = volume->capsuleHalfLength;
			item.color = volume->color;
			item.intensity = volume->emissionIntensity;
			item.density = volume->density;
			item.edgeThickness = volume->edgeThickness;
			item.noiseAmount = volume->noiseAmount;
			item.noiseFrequency = volume->noiseFrequency;
			item.flow = volume->flowVelocity;
			item.elapsedSeconds = static_cast<float>(std::fmod(clock_, static_cast<double>(volume->lifetimeSeconds)));
			volume_.Draw(camera_, *composite_, *scene_, std::span(&item, 1));
		}
		composite_->End();
		output = composite_.get();
	}
	result.texture = output->GetSrvGpuHandle();
	result.width = output->GetWidth();
	result.height = output->GetHeight();
	result.failed = false;
	return result;
}
