// 役割: パーティクルエフェクトの保存形式とリソース読み込みを定義する。
#pragma once
#include <cstdint>
#include <optional>
#include <string>

#include "ParticleCommon.h"
#include "ParticleEmitter.h"
#include "ParticleManager.h"
#include "../math/Vector3.h"

enum class ParticleSimulationType {
	kCPU,
	kGPU
};

// 素材の保存種別。新しい演出をCPU/GPUのシミュレーション種別へ混ぜない。
enum class ParticleEffectKind { Invalid, CpuParticle, GpuParticle, WeaponTrail, RaymarchVolume };
enum class WeaponTrailBlendMode { Alpha, Add };
enum class RaymarchVolumeShape { Sphere, Capsule };

struct WeaponTrailVolumeOverlayDesc {
	float halfThickness = 0.10f; // 帯の面からの距離と縁のぼかし幅はワールド単位。
	float edgeSoftness = 0.06f;
	float emissionIntensity = 2.0f; // 線形HDR
};

struct WeaponTrailEffectDesc {
	std::string textureFilePath = "resources/circle.png";
	Vector3 color = {1.0f, 1.0f, 1.0f}; // 線形RGB
	float opacity = 1.0f;
	float lifetimeSeconds = 0.16f;
	WeaponTrailBlendMode blendMode = WeaponTrailBlendMode::Alpha;
	std::optional<WeaponTrailVolumeOverlayDesc> volumeOverlay; // 未設定は帯のみ。
	bool volumeOverlayInvalid = false; // 読込時の診断。壊れた体積光を無効化した場合に立ち、保存しない。
};

struct RaymarchVolumeEffectDesc {
	RaymarchVolumeShape shape = RaymarchVolumeShape::Sphere;
	float radius = 0.75f;
	float capsuleHalfLength = 0.60f; // ローカルY軸の中心線半長
	Vector3 color = {1.0f, 1.0f, 1.0f}; // 線形HDR RGB
	float emissionIntensity = 2.0f;
	float density = 1.0f;
	float edgeThickness = 0.15f;
	float noiseAmount = 0.25f;
	float noiseFrequency = 3.0f;
	Vector3 flowVelocity = {0.0f, 0.5f, 0.0f}; // ローカル座標/秒
	float lifetimeSeconds = 0.8f;
};

// Particleそのものではなく、ParticleGroup + Emitter + Behavior の「レシピ」を保存するための構造体
struct ParticleEmitterDesc {
	Vector3 translate = { 0.0f, 0.0f, 0.0f };
	Vector3 spawnSize = { 1.0f, 1.0f, 1.0f };
	uint32_t count = 1;
	float frequency = 0.1f;
	bool isActive = true;
	ParticleSpawnRegion spawnRegion;
};

struct ParticleEffectDesc {
	std::string name = "newParticle";
	std::string textureFilePath = "resources/circle.png";
	ParticleSimulationType simulationType = ParticleSimulationType::kCPU;

	ParticleCommon::BlendMode blendMode = ParticleCommon::BlendMode::kBlendModeAdd;

	ParticleEmitterDesc emitter;
	ParticleManager::ParticleBehavior behavior;
	ParticleManager::LightningEmitterDesc lightning;
};

namespace ParticleEffectResource {

bool Load(const std::string& filePath, ParticleEffectDesc& outEffect);
// resources/particles配下のProject相対JSONを、バックアップやGPU登録を使わず検証する。
// テクスチャはメタデータまで確認し、画素の読込は再生側に委ねる。
// CPU一発素材として読めた時だけoutEffectを置換する。呼出元はWIC用COMを初期化しておく。
bool LoadOneShotCpuEffect(const std::string& filePath, ParticleEffectDesc& outEffect);
// 武器選択光用のCPU素材。読み取り専用深度と正の有限寿命を要求し、正の有限周期のループを許可する。
// 成功時だけoutEffectを置換する。画像メタデータ検査のため呼出元でWIC用COMを初期化する。
bool LoadWeaponSelectionAuraEffect(const std::string& filePath, ParticleEffectDesc& outEffect);
// 同じProjectパスと素材検査で、コンポーネント行向けの有限寿命CPU/GPU素材を読む。
// 成功時だけoutEffectを置換する。GPUの個数・寿命・間隔は再生時の有効値。WIC用COMは呼出元で初期化する。
bool LoadComponentParticleEffect(const std::string& filePath, ParticleEffectDesc& outEffect);
bool Save(const std::string& filePath, const ParticleEffectDesc& effect);
enum class CreateResult { Created, InvalidName, AlreadyExists, TextureUnavailable, WriteFailed };
// Project相対の素材JSONを分類する。本文を検証するが画像や描画資源はロードしない。
ParticleEffectKind ReadEffectKind(const std::string& filePath);
// Validateは保存値の検査。トレイル画像の実体はLoad/Save/Createで検査する（WIC用COMは呼出元）。
bool ValidateWeaponTrailEffect(const WeaponTrailEffectDesc& effect);
bool ValidateRaymarchVolumeEffect(const RaymarchVolumeEffectDesc& effect);
// 読込は成功時だけ出力を置換。保存は同種の既存素材を原子的に更新する。
bool LoadWeaponTrailEffect(const std::string& filePath, WeaponTrailEffectDesc& outEffect);
bool LoadRaymarchVolumeEffect(const std::string& filePath, RaymarchVolumeEffectDesc& outEffect);
bool SaveWeaponTrailEffect(const std::string& filePath, const WeaponTrailEffectDesc& effect);
bool SaveRaymarchVolumeEffect(const std::string& filePath, const RaymarchVolumeEffectDesc& effect);
// 既定値で新規作成し、成功時だけProject相対パスを返す。同名ファイルは上書きしない。
CreateResult CreateWeaponTrailEffect(const std::string& name, std::string& outFilePath);
CreateResult CreateRaymarchVolumeEffect(const std::string& name, std::string& outFilePath);
// 現在のProjectのparticles直下に既定のCPU素材を新規作成する。成功時だけ選択用の相対パスを返す。
CreateResult CreateForComponent(const std::string& name, std::string& outFilePath);

// ParticleManager側にGroupを用意し、BlendModeを反映する
// clearParticlesがtrueなら、既存粒子だけ消してから使う
bool PrepareParticleGroup(const ParticleEffectDesc& effect, bool clearParticles = true);

// 既存Emitterに設定を流し込む
void ApplyToEmitter(ParticleEmitter& emitter, const ParticleEffectDesc& effect);

// new ParticleEmitterして返す。所有権は呼び出し側
ParticleEmitter* CreateEmitter(const ParticleEffectDesc& effect);

} // namespace ParticleEffectResource
