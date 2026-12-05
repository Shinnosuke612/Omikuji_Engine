// 役割: CPUおよびGPUパーティクルの更新、Emitter、描画を統合管理する。
#pragma once
#include <array>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <wrl.h>
#include <d3d12.h>

#include "../math/Vector3.h"
#include "../math/Vector4.h"
#include "../math/Vector2.h"
#include "../math/Transform.h"
#include "../math/Matrix4x4.h"

#include "ParticleCommon.h"
#include "GpuParticle.h"
#include "../scene/SceneReplayHistory.h"

class SrvManager;
struct DirectFrameResult;
class Camera;
class ParticleEmitter;
struct ParticleEffectDesc;

struct SceneReplayParticleValue {
	Transform transform{};
	Vector4 color{};
	std::array<float, 4> polygonRadii{};
	bool billboard = true;
};

// 採取時の素材値、形状と粒子の描画順。空verticesは共通の6頂点平面を表す。
struct SceneReplayParticleBatch {
	std::string textureKey;
	std::vector<ParticleCommon::VertexData> vertices;
	std::vector<SceneReplayParticleValue> particles;
	Matrix4x4 uvTransform{};
	float alphaCutoff = 0, emissiveIntensity = 1;
	ParticleCommon::BlendMode blend = ParticleCommon::BlendMode::kBlendModeAdd;
	ParticleCommon::CullMode cull = ParticleCommon::CullMode::kNone;
	bool flipU = false, flipV = false, depthTest = true, depthWrite = false;
};

enum class ParticleSpawnShape { Box, DiskXZ, Sphere };

// CPUの初期位置だけを選ぶ。箱は既存のXYZ幅を使い、円盤と球は半径を使う。
struct ParticleSpawnRegion {
	ParticleSpawnShape shape = ParticleSpawnShape::Box;
	float radius = 0.0f;
};

// 編集中の素材はGameのプレビュー描画呼出し中だけ借用する。寸法0では時計を進めない。
struct ParticleEditPreviewRequest {
	const ParticleEffectDesc* effect = nullptr;
	std::uint64_t sessionId = 0;
	std::uint64_t revision = 0;
	std::uint64_t resetSerial = 0, emitSerial = 0;
	std::uint32_t width = 0, height = 0;
	float yaw = 0, pitch = 0, zoom = 1; // ラジアン、距離倍率
	bool showGrid = true, showReferenceCube = true; // ガイド表示は素材のrevisionから独立する。
};

// textureは同フレームのImGui描画でのみ借用できる。失敗や非表示ではptr=0。
struct ParticleEditPreviewResult {
	std::uint64_t sessionId = 0, revision = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE texture{};
	std::uint32_t width = 0, height = 0;
	bool failed = false;
};

class ParticleManager {
private:
	friend struct std::default_delete<ParticleManager>;
	static ParticleManager* instance_;

	ParticleManager() = default;
	~ParticleManager();
	ParticleManager(const ParticleManager&) = delete;
	ParticleManager& operator=(const ParticleManager&) = delete;

public:
	static ParticleManager* GetInstance();
	static void DeleteInstance();
	// 専用の粒子状態と乱数を所有。破棄は前回の描画提出完了後、借用元より先に行う。
	static std::unique_ptr<ParticleManager> CreateEditorPreview(ParticleCommon* common, SrvManager* srv);
	// 編集値をこのインスタンスだけに適用する。通常SceneのEmitterとグループには触れない。
	bool ApplyEditorPreviewEffect(const ParticleEffectDesc& effect, ParticleEmitter& emitter);

public:
	struct TransformationMatrix {
		Matrix4x4 WVP;
		Matrix4x4 World;
		Vector4 color;
		// Particle.VSと同じ配列順。先頭0は通常形状、末尾0は三角形。
		std::array<float, 4> polygonRadii;
	};
	static_assert(sizeof(TransformationMatrix) == 160, "CPU particle instance layout must match Particle.VS.hlsl");

	struct Material {
		Vector4 color;
		int32_t enableLighting;
		float alphaCutoff;
		int32_t flipU;
		int32_t flipV;
		Matrix4x4 uvTransform;
		float emissiveIntensity;
		float padding[3];
	};

	struct DirectionalLight {
		Vector4 color;
		Vector3 direction;
		float intensity;
	};

	enum class ColorChangeMode {
		kConstant,     // 最初の色のまま
		kOverLife,    // 寿命に応じて startColor から endColor へ変化
		kRandomLoop,  // 生存中ずっとランダム色へ変化し続ける
	};

	enum class MovementMode {
		kLinear,        // 通常の速度、加速度移動
		kVortexInward,  // 中心を回りながら吸い込まれる
	};

	enum class VortexAxis {
		kX, // X軸まわり。YZ平面で回る
		kY, // Y軸まわり。XZ平面で回る
		kZ, // Z軸まわり。XY平面で回る
	};

	enum class ParticleAlignmentAxis {
		kX,
		kY,
		kZ,
	};

	struct ParticleLifeDesc {
		bool isLooping = false;
		float loopDuration = 1.0f;
		bool loopPingPong = true;

		float lifeTimeMin = 1.0f;
		float lifeTimeMax = 1.0f;

		bool enableLifeFade = true;
		float fadeOutStartRatio = 0.7f;
	};

	struct ParticleScaleDesc {
		Vector3 startScaleMin = { 1.0f, 1.0f, 1.0f };
		Vector3 startScaleMax = { 1.0f, 1.0f, 1.0f };

		bool enableScaleOverLife = false;

		Vector3 endScaleMin = { 1.0f, 1.0f, 1.0f };
		Vector3 endScaleMax = { 1.0f, 1.0f, 1.0f };
		// 固定時だけ抽選したXからZを求める。保存済みのZ範囲は独立方式のために保持する。
		bool lockXZRatio = false;
		float depthToWidthRatio = 1.0f;
	};

	struct ParticleRotationDesc {
		Vector3 initialRotationMin = { 0.0f, 0.0f, 0.0f };
		Vector3 initialRotationMax = { 0.0f, 0.0f, 0.0f };
		bool enableRotationOverTime = false;
		Vector3 rotationSpeed = { 0.0f, 0.0f, 0.0f };
		bool alignToVelocity = false;
		ParticleAlignmentAxis alignAxis = ParticleAlignmentAxis::kY;
	};

	struct ParticleLinearMotionDesc {
		Vector3 baseVelocity = { 0.0f, -1.8f, 0.0f };
		Vector3 velocityRandomRange = { 0.0f, 0.0f, 0.01f };

		bool enableAcceleration = true;
		Vector3 baseAcceleration = { 0.0f, -0.001f, 0.0f };
		Vector3 accelerationRandomRange = { 0.0f, 0.0f, 0.0f };
	};

	struct ParticleSwayDesc {
		float amplitude = 0.0f;
		float frequency = 0.0f;
	};

	struct ParticleVortexDesc {
		// trueならEmitter位置からのオフセット、falseならワールド座標として扱う
		bool useEmitterOffset = true;

		// 渦の中心。useEmitterOffsetがtrueならEmitterからのオフセット
		Vector3 center = { 0.0f, 0.0f, 0.0f };

		// 回転軸
		// kX: YZ平面で回る
		// kY: XZ平面で回る
		// kZ: XY平面で回る
		VortexAxis axis = VortexAxis::kY;

		// 角速度。マイナス値を使うと逆回転も可能
		float angularSpeedMin = 4.0f;
		float angularSpeedMax = 8.0f;

		// 中心へ近づく速さ
		float inwardSpeedMin = 0.8f;
		float inwardSpeedMax = 1.8f;

		// 回転軸方向への移動速度
		// axis が kY のときは Y方向、kX のときは X方向、kZ のときは Z方向
		float verticalSpeedMin = -0.1f;
		float verticalSpeedMax = 0.1f;
	};

	// 軸状のVortexとは別に、一点を基準として力を加えるフィールド。
	struct ParticlePointFieldDesc {
		bool enabled = false;
		bool useEmitterOffset = true;
		Vector3 center = { 0.0f, 0.0f, 0.0f };
		float radius = 0.0f; // 0なら距離制限なし
		float attractionStrength = 0.0f;
		float repulsionStrength = 0.0f;
		float orbitStrength = 0.0f;
		Vector3 orbitAxis = { 0.0f, 1.0f, 0.0f };
		float falloff = 1.0f;
		float damping = 0.0f;
	};

	struct ParticleWindFieldDesc {
		bool enabled = false;
		bool useEmitterOffset = true;
		Vector3 center = { 0.0f, 0.0f, 0.0f };
		Vector3 size = { 20.0f, 20.0f, 20.0f };
		Vector3 direction = { 1.0f, 0.0f, 0.0f };
		float strength = 0.0f;
		bool smoothVelocity = true;
		float acceleration = 8.0f;
		bool recoverOutsideField = true;
		float deceleration = 5.0f;
		bool enableBoundaryFalloff = true;
		float boundaryFalloff = 2.0f;
		float turbulenceStrength = 0.0f;
		float turbulenceFrequency = 1.0f;
		float turbulenceScale = 0.1f;
	};

	struct ParticleMotionDesc {
		MovementMode mode = MovementMode::kLinear;

		ParticleLinearMotionDesc linear;
		ParticleSwayDesc sway;
		ParticleVortexDesc vortex;
		ParticlePointFieldDesc pointField;
		ParticleWindFieldDesc wind;
	};

	struct ParticleColorDesc {
		ColorChangeMode mode = ColorChangeMode::kConstant;
		bool interpolateRange = false; // 2色間ではRGBAに共通の補間率を使う。

		Vector4 startColorMin = { 1.0f, 1.0f, 1.0f, 1.0f };
		Vector4 startColorMax = { 1.0f, 1.0f, 1.0f, 1.0f };

		Vector4 endColorMin = { 1.0f, 1.0f, 1.0f, 1.0f };
		Vector4 endColorMax = { 1.0f, 1.0f, 1.0f, 1.0f };

		// RandomLoop用
		Vector4 randomColorMin = { 0.0f, 0.0f, 0.0f, 1.0f };
		Vector4 randomColorMax = { 1.0f, 1.0f, 1.0f, 1.0f };

		float randomColorChangeIntervalMin = 0.15f;
		float randomColorChangeIntervalMax = 0.35f;
		float randomColorLerpSpeed = 6.0f;
	};

	enum class BillboardMode {
		kNone,
		kBillboard,
	};

	enum class PrimitiveType {
		kPlane,
		kRing,
		kCylinder,
		kRandomPolygon,
	};

	enum class RingUvMode {
		kHorizontal,
		kVertical,
	};

	struct RingPrimitiveDesc {
		uint32_t divisions = 32;
		float outerRadius = 1.0f;
		float innerRadius = 0.2f;
		float startAngle = 0.0f;
		float endAngle = 6.2831853f;
		Vector4 outerColor = { 1.0f, 1.0f, 1.0f, 1.0f };
		Vector4 innerColor = { 1.0f, 1.0f, 1.0f, 0.0f };
		RingUvMode uvMode = RingUvMode::kHorizontal;
	};

	struct CylinderPrimitiveDesc {
		uint32_t divisions = 32;
		float topRadius = 1.0f;
		float bottomRadius = 1.0f;
		float height = 3.0f;
		float startAngle = 0.0f;
		float endAngle = 6.2831853f;
		Vector4 topColor = { 1.0f, 1.0f, 1.0f, 1.0f };
		Vector4 bottomColor = { 1.0f, 1.0f, 1.0f, 1.0f };
		RingUvMode uvMode = RingUvMode::kHorizontal;
	};

	struct RandomPolygonDesc {
		float triangleRatio = 0.5f;
		float variation = 0.35f;
		static constexpr float minRadius = 0.1f, maxRadius = 2.0f;
		// 未指定の頂点は共通のばらつきに追従。長さは正多角形の半径に対する倍率。
		std::array<std::optional<Vector2>, 3> triangleRanges{};
		std::array<std::optional<Vector2>, 4> quadRanges{};
		Vector2 RadiusRange(bool triangle, size_t vertex) const;
		std::array<float, 4> SampleRadii(bool triangle, const std::array<float, 4>& fractions) const;
	};

	struct ParticleRenderDesc {
		BillboardMode billboardMode = BillboardMode::kBillboard;
		PrimitiveType primitiveType = PrimitiveType::kPlane;
		RingPrimitiveDesc ring;
		CylinderPrimitiveDesc cylinder;
		RandomPolygonDesc polygon;
		Vector2 uvScrollSpeed = { 0.0f, 0.0f };
		bool flipU = false;
		bool flipV = false;
		float alphaCutoff = 0.0f;
		float emissiveIntensity = 1.0f;
		ParticleCommon::CullMode cullMode = ParticleCommon::CullMode::kNone;
		bool depthTest = true;
		bool depthWrite = false;
	};

	struct ParticleBehavior {
		ParticleLifeDesc life;
		ParticleScaleDesc scale;
		ParticleRotationDesc rotation;
		ParticleMotionDesc motion;
		ParticleColorDesc color;
		ParticleRenderDesc render;
	};

	struct LightningEmitterDesc {
		bool enabled = false;
		Vector3 startOffset = { 0.0f, 6.0f, 0.0f };
		Vector3 endOffset = { 0.0f, 0.0f, 0.0f };
		Vector3 randomRange = { 4.0f, 0.0f, 4.0f };
		Vector4 coreColor = { 8.0f, 10.0f, 16.0f, 1.0f };
		Vector4 branchColor = { 2.0f, 4.0f, 12.0f, 1.0f };
		float jitter = 0.45f;
		float branchLength = 0.8f;
		float branchProbability = 0.35f;
		float thickness = 0.04f;
		float duration = 0.12f;
		uint32_t segmentCount = 16;
		bool flashExposure = true;
		float flashExposureValue = 3.5f;
		float flashReturnSpeed = 6.0f;
	};

	struct LightningEvent {
		LightningEmitterDesc desc;
		Vector3 start = { 0.0f, 0.0f, 0.0f };
		Vector3 end = { 0.0f, 0.0f, 0.0f };
		uint32_t seed = 0;
	};

	struct ExposureFlashEvent {
		float exposure = 1.0f;
		float returnSpeed = 6.0f;
	};

	// Effectだけが公開値を更新する。粒は発生時の原点と公開番号を値で持つ。
	struct SourceTranslation {
		Vector3 origin{};
		uint64_t publication = 0;
	};
	struct SourceTranslationAtSpawn {
		std::shared_ptr<const SourceTranslation> source;
		Vector3 origin{};
		uint64_t publication = 0;
	};

	struct Particle {
		uint64_t manualHandle = 0; // 呼出側の時計で姿勢を指定するCPU粒だけ非ゼロ。
		Transform transform;
		SourceTranslationAtSpawn sourceTranslation;
		SceneReplayParticleOwner replayOwner;
		std::array<float, 4> polygonRadii{};

		Vector3 velocity;
		Vector3 acceleration;

		Vector3 startScale = { 1.0f, 1.0f, 1.0f };
		Vector3 endScale = { 1.0f, 1.0f, 1.0f };
		bool enableScaleOverLife = false;

		float currentTime = 0.0f;
		float lifeTime = 1.0f;
		bool isLooping = false;
		float loopDuration = 1.0f;
		bool loopPingPong = true;

		Vector4 color;
		Vector4 startColor;
		Vector4 endColor;

		ColorChangeMode colorChangeMode = ColorChangeMode::kConstant;
		bool interpolateColorRange = false;

		Vector4 randomCurrentColor;
		Vector4 randomTargetColor;
		Vector4 randomColorMin;
		Vector4 randomColorMax;

		float randomColorChangeTimer = 0.0f;
		float randomColorChangeInterval = 0.0f;
		float randomColorChangeIntervalMin = 0.0f;
		float randomColorChangeIntervalMax = 0.0f;
		float randomColorLerpSpeed = 0.0f;

		bool enableLifeFade = true;
		float fadeOutStartRatio = 0.7f;
		bool enableRotationOverTime = false;
		Vector3 rotationSpeed = { 0.0f, 0.0f, 0.0f };
		Vector3 rotationOffset = { 0.0f, 0.0f, 0.0f };
		bool alignToVelocity = false;
		ParticleAlignmentAxis alignAxis = ParticleAlignmentAxis::kY;
		Vector3 velocityAlignmentDirection = { 0.0f, -1.0f, 0.0f };
		bool hasVelocityAlignmentDirection = false;

		MovementMode movementMode = MovementMode::kLinear;
		bool linearAccelerationEnabled = true;

		float swayTime = 0.0f;
		float swayPhase = 0.0f;
		Vector3 swayAxis = { 0.0f, 0.0f, 0.0f };
		float swayAmplitude = 0.0f;
		float swayFrequency = 0.0f;

		Vector3 vortexCenter = { 0.0f, 0.0f, 0.0f };
		VortexAxis vortexAxis = VortexAxis::kY;

		float vortexAngle = 0.0f;
		float vortexRadius = 0.0f;
		float vortexAngularSpeed = 0.0f;
		float vortexInwardSpeed = 0.0f;
		float vortexVerticalSpeed = 0.0f;
		float vortexHeightOffset = 0.0f;

		bool pointFieldEnabled = false;
		Vector3 pointFieldCenter = { 0.0f, 0.0f, 0.0f };
		float pointFieldRadius = 0.0f;
		float pointFieldAttraction = 0.0f;
		float pointFieldRepulsion = 0.0f;
		float pointFieldOrbit = 0.0f;
		Vector3 pointFieldOrbitAxis = { 0.0f, 1.0f, 0.0f };
		float pointFieldFalloff = 1.0f;
		float pointFieldDamping = 0.0f;

		bool windEnabled = false;
		Vector3 windFieldCenter = { 0.0f, 0.0f, 0.0f };
		Vector3 windFieldHalfSize = { 10.0f, 10.0f, 10.0f };
		Vector3 windDirection = { 1.0f, 0.0f, 0.0f };
		float windStrength = 0.0f;
		Vector3 windVelocity = { 0.0f, 0.0f, 0.0f };
		bool windSmoothVelocity = true;
		float windAcceleration = 8.0f;
		bool windRecoverOutsideField = true;
		float windDeceleration = 5.0f;
		bool windBoundaryFalloffEnabled = true;
		float windBoundaryFalloff = 2.0f;
		float windTurbulenceStrength = 0.0f;
		float windTurbulenceFrequency = 1.0f;
		float windTurbulenceScale = 0.1f;
		float windPhase = 0.0f;
		Vector3 windTurbulenceAxis = { 0.0f, 0.0f, 1.0f };

		BillboardMode billboardMode = BillboardMode::kBillboard;
	};

private:
	struct WeaponBreakClock {
		SceneReplayParticleOwner owner{};
		bool firstUpdate = true;
	};
	struct ParticleGroup {
		std::string textureFilePath;
		uint32_t textureSrvIndex = 0;

		std::vector<Particle> particles;
		std::vector<ParticleCommon::VertexData> replayVertices;

		Microsoft::WRL::ComPtr<ID3D12Resource> materialResource;
		Material* materialData = nullptr;

		Microsoft::WRL::ComPtr<ID3D12Resource> instancingResource;
		TransformationMatrix* instancingData = nullptr;

		uint32_t instanceSrvIndex = 0;
		uint32_t instanceCount = 0;
		uint32_t instanceCapacity = 0;
		bool selectionAuraOnly = false;
		bool weaponBreakOnly = false;
		std::optional<WeaponBreakClock> weaponBreakClock;
		SceneReplayParticleOwner uvClockOwner{};

		ParticleCommon::BlendMode blendMode = ParticleCommon::BlendMode::kBlendModeAdd;
		ParticleRenderDesc render;
		Microsoft::WRL::ComPtr<ID3D12Resource> vertexResource;
		D3D12_VERTEX_BUFFER_VIEW vertexBufferView{};
		uint32_t vertexCount = 0;
		Vector2 uvOffset{};
	};

public:
	static const uint32_t kMaxInstanceCount = 20480;

public:
	enum class WaterDrawMode {
		kAll,
		kRefracted,
		kForeground,
	};

	struct WaterDrawFilter {
		WaterDrawMode mode = WaterDrawMode::kAll;
		Vector3 cameraPosition{};
		Vector3 waterCenter{};
		Vector3 waterHalfSize{};
	};

	void Initialize(ParticleCommon* particleCommon, SrvManager* srvManager);
	void Reset();
	void Update();
	// SceneManagerがライブ主Sceneの一更新を開閉し、Runtimeがその間に時計を一回確定する。
	void BeginGameplayParticleFrame(uint64_t activeInstance);
	void EndGameplayParticleFrame();
	void PublishGameplayParticleClock(SceneReplayParticleOwner owner, uint64_t updateSerial,
		bool swapActive, float effectiveScale, float gameplayDelta, bool paused);
	float GetGameplayParticleStep(float normalStep) const;
	// スコープ中のCPU発生だけにScene所属を刻み、終了時に以前の所属へ戻す。
	class ReplayParticleScope {
	public:
		ReplayParticleScope(ParticleManager& manager, SceneReplayParticleOwner owner) noexcept;
		~ReplayParticleScope();
		ReplayParticleScope(const ReplayParticleScope&) = delete;
		ReplayParticleScope& operator=(const ReplayParticleScope&) = delete;
	private:
		ParticleManager& manager_;
		SceneReplayParticleOwner previous_;
	};
	// 同じ描画前採取中に見積り→予算予約→値コピーの順で呼ぶ。
	bool EstimateReplayParticles(SceneReplayParticleOwner owner, uint64_t& bytes) const;
	std::shared_ptr<const std::vector<SceneReplayParticleBatch>> CaptureReplayParticles(SceneReplayParticleOwner owner) const;
	// リプレイもliveと同じ視線分と水Volumeの交差規則で前後を分ける。
	static bool IntersectsWaterVolume(const Vector3& cameraPosition, const Vector3& particlePosition,
		const SceneReplayParticleWaterPass& water);
	void RefreshCpuParticleInstancesForCamera(Camera* camera);
	void RefreshCpuParticleInstancesForCamera(
		Camera* camera,
		const WaterDrawFilter& filter
	);
	// GPU保持中も粒子は表示する。更新停止はUpdateを抑止する呼出し側と組み合わせる。
	void Draw(bool drawGpuParticles = true, bool advanceGpuSimulation = true);

	bool CreateParticleGroup(const std::string& name, const std::string& textureFilePath);

	bool HasParticleGroup(const std::string& name) const;
	void ClearParticleGroup(const std::string& name);
	void ClearActiveParticles();
	bool CreateParticleGroupIfNeeded(
		const std::string& name,
		const std::string& textureFilePath
	);
	bool SetParticleGroupTexture(
		const std::string& name,
		const std::string& textureFilePath
	);

	// CPU用。形状指定を省略するとXYZ幅の箱。追従基準は任意で、粒ごとにコピーする。
	void Emit(
		const std::string& name,
		const Vector3& position,
		const Vector3& spawnSize,
		uint32_t count,
		const ParticleBehavior& behavior,
		const ParticleSpawnRegion& spawnRegion = {},
		const std::optional<SourceTranslationAtSpawn>& sourceTranslation = std::nullopt
	);
	// 事前準備済みのCPU枠を発生ごとに借り、新規発生は最初のUpdateで年齢0を保つ。
	bool PrepareWeaponBreakBurst(const std::string& path, const ParticleEffectDesc& effect);
	bool EmitWeaponBreakBurst(const std::string& path, const ParticleEffectDesc& effect, const Vector3& position,
		SceneReplayParticleOwner owner, uint64_t swapSerial);
	// instanceを指定し、generation 0の場合はそのインスタンスの全世代を回収する。
	void ClearWeaponBreakBursts(SceneReplayParticleOwner owner);
	// 専用の一粒だけを進行度で同期する。解除は他の同素材粒子に影響しない。
	uint64_t CreateManualParticle(const std::string& name, const Vector3& position, const ParticleBehavior& behavior);
	bool SetManualParticle(const std::string& name, uint64_t handle, const Vector3& position, float progress);
	void RemoveManualParticle(const std::string& name, uint64_t handle);
	// 選択光は素材につき一粒。通常提出から除外し、呼出し元が秒単位の更新と主ターゲットへの描画を行う。
	bool PrepareSelectionAura(const std::string& path, const ParticleEffectDesc& effect);
	uint64_t StartSelectionAura(const std::string& path, const ParticleBehavior& behavior);
	bool AdvanceSelectionAura(const std::string& path, uint64_t handle, float delta);
	bool DrawSelectionAuraToDisplay(const std::string& path, uint64_t handle, const Vector3& position, Camera* camera);
	void RemoveSelectionAura(const std::string& path, uint64_t handle);

	struct ComponentGpuRow {
		uint64_t sceneInstance = 0, documentGeneration = 0;
		uint64_t ownerEntity = 0, sourceEntity = 0, componentLocalId = 0;
		size_t row = 0;
		uint64_t ruleGeneration = 0;
		bool operator==(const ComponentGpuRow&) const = default;
	};
	enum class ComponentGpuBurstResult { Accepted, CapacityExceeded, Unavailable };
	// 主SceneのLive step開始時に前stepの未消費要求を捨てる。発生要求はここではGPUに記録しない。
	void BeginComponentGpuBursts(uint64_t sceneInstance, float liveDelta);
	// positionは行オフセット適用済みの世界座標。同一step・同一行の個数は実体容量まで合算する。
	ComponentGpuBurstResult QueueComponentGpuBurst(const ComponentGpuRow& row, const ParticleEffectDesc& effect,
		const Vector3& position, uint32_t count);
	void CancelComponentGpuBurst(const ComponentGpuRow& row);
	// Scene切替・終了では要求を捨て、対象SceneのGPU実体を退役させる。
	void DiscardComponentGpuBursts(uint64_t sceneInstance);
	// 通常DIRECT listにSceneを記録する前にだけ構築・素材読込を行う。
	void PrepareComponentGpuFrame(uint64_t serial, uint64_t sceneInstance, uint64_t generation, bool advance);
	// Gameが主画面のSceneとその前景Passを記録する間だけ開く。
	void SetComponentGpuMainView(bool active) { componentGpuMainView_ = active; }
	void DrawComponentGpuFrame(uint64_t sceneInstance, uint64_t generation, Camera* camera);
	// 主画面が同じserialで実Drawした順の借用値。呼出側は次のGPU更新や退役を越えて保持しない。
	size_t GetComponentGpuReplayRows(uint64_t serial, std::array<SceneReplayGpuRowView, 4>& rows) const;
	bool ResolveComponentGpuFrame(uint64_t serial, const DirectFrameResult& result) noexcept;
	// 未解決の提出がある場合は解放せずfalseを返し、呼出元が即時終了する。
	bool FinalizeComponentGpu() noexcept;

	struct RuntimeStats {
		float cpuParticleUpdateMs = 0.0f;
		float gpuParticleCpuUpdateMs = 0.0f;
		float totalParticleUpdateMs = 0.0f;
		uint32_t cpuParticleActiveCount = 0;
		uint32_t cpuParticleInstanceCount = 0;
		uint32_t gpuParticleInstanceCount = 0;
		bool gpuParticleEnabled = false;
		GpuParticle::RuntimeInfo gpuParticle;
	};

	void SetCamera(Camera* camera) { camera_ = camera; }

	void SetGroupBlendMode(const std::string& name, ParticleCommon::BlendMode blendMode);
	void SetGroupRenderDesc(const std::string& name, const ParticleRenderDesc& render);
	void SetGpuParticleEnabled(bool enabled);
	bool IsGpuParticleEnabled() const { return gpuParticleEnabled_; }
	bool ApplyGpuParticleEffect(const ParticleEffectDesc& effect);
	void ClearGpuParticles();
	void ClearGpuParticlePreview();
	void RequestGpuParticleReset();
	void EmitGpuParticleOnce();
	const RuntimeStats& GetRuntimeStats() const { return runtimeStats_; }

	bool LoadSceneParticleLayout(
		const std::string& filePath = "resources/particles/scene_particles.json",
		bool resumeGpuSync = false
	);
	bool SaveSceneParticleLayout(const std::string& filePath = "resources/particles/scene_particles.json") const;
	// 従来のScene名入口。内部で現在のScene所有者と確定した粒子刻みを解決する。
	void UpdateSceneParticles(const std::string& sceneName);
	void ReleaseSceneParticles(const std::string& sceneName);
	void CycleSceneParticleAssets(const std::string& sceneName);
	void DrawSceneParticleImGui(
		const std::string& currentSceneName,
		const char* windowTitle = "Scene Particles"
	);
	void RefreshPlacementAssetsForEffect(const std::string& effectFilePath);

	void QueueLightning(
		const LightningEmitterDesc& desc,
		const Vector3& emitterPosition
	);
	bool ConsumeLightningEvent(LightningEvent& outEvent);
	bool ConsumeExposureFlashEvent(ExposureFlashEvent& outEvent);

private:
	struct SceneParticlePlacement {
		std::string label = "Particle";
		std::string effectFilePath = "resources/particles/core_burst.json";
		bool enabled = true;
		bool emitterActive = true;
		Vector3 translate = { 0.0f, 0.0f, 0.0f };
		Vector3 spawnSize = { 1.0f, 1.0f, 1.0f };
		uint32_t count = 1;
		float frequency = 0.1f;
		ParticleEffectDesc* effect = nullptr;
		ParticleEmitter* emitter = nullptr;
	};
	struct ParticlePlacementAsset {
		std::string name;
		std::vector<SceneParticlePlacement> placements;
	};
	struct SceneParticleAssetInstance {
		std::string label = "Particle Asset";
		std::string assetName;
		bool enabled = true;
		Vector3 translate = { 0.0f, 0.0f, 0.0f };
		std::vector<SceneParticlePlacement> runtimePlacements;
	};

	void CreateDirectionalLightResource();
	void CreateGroupVertexResource(ParticleGroup& group);
	void RebuildSceneParticleEmitter(
		SceneParticlePlacement& placement,
		bool clearParticles,
		bool useEffectEmitterSettings = false
	);
	void ApplySceneParticleEmitterSettings(SceneParticlePlacement& placement);
	void ReleasePlacements(std::vector<SceneParticlePlacement>& placements);
	void RebuildParticleAssetInstance(SceneParticleAssetInstance& instance);
	void RebuildInstancesUsingAsset(const std::string& assetName);
	bool LoadPlacementEmitterSettings(SceneParticlePlacement& placement);
	GpuParticle* GetOrCreateGpuParticle(const std::string& key);
	GpuParticle* FindGpuParticle(const std::string& key);
	bool ApplyGpuParticleEffectToKey(
		const std::string& key,
		const ParticleEffectDesc& effect
	);
	void EraseGpuParticle(const std::string& key);
	std::string MakeSceneGpuParticleKey(
		const std::string& sceneName,
		size_t instanceIndex,
		size_t placementIndex,
		const SceneParticleAssetInstance& instance,
		const SceneParticlePlacement& placement
	) const;
	bool SceneParticlePlacementUsesGpu(const SceneParticlePlacement& placement) const;
	bool SceneParticleAssetContainsGpuPlacement(const std::string& assetName) const;
	bool SceneParticleAssetHasEnabledInstance(const std::string& assetName) const;
	bool SceneParticleInstanceContainsGpuPlacement(
		const SceneParticleAssetInstance& instance
	) const;
	bool SceneParticleSceneContainsEnabledGpuPlacement(
		const std::string& sceneName
	) const;
	void ApplySceneParticlePlacement(
		SceneParticlePlacement& placement,
		const std::string& syncKey = {}
	);
	void SyncSceneGpuParticle(const std::string& sceneName);
	void ApplySceneGpuPlacement(
		SceneParticlePlacement& placement,
		const std::string& syncKey
	);
	void MarkSceneGpuParticleSyncDirty(bool resumeGpuSync);

	float RandomRange(float min, float max);
	std::optional<std::mt19937> previewRandomEngine_;
	Vector3 RandomVector3Range(const Vector3& min, const Vector3& max);
	Vector3 SampleSpawnOffset(const Vector3& spawnSize, const ParticleSpawnRegion& region);
	Vector4 SampleColorRange(const Vector4& min, const Vector4& max, bool interpolate);

	Vector4 LerpColor(const Vector4& start, const Vector4& end, float t);

	void InitializeParticleLife(Particle& particle, const ParticleBehavior& behavior);
	void InitializeParticleMotion(
		Particle& particle,
		const ParticleBehavior& behavior,
		const Vector3& emitterPosition
	);
	void InitializeParticleColor(Particle& particle, const ParticleBehavior& behavior);

	void UpdateParticleMotion(Particle& particle, float step);
	void UpdateParticleColor(Particle& particle, float delta);
	void UpdateParticleRotation(Particle& particle, float delta);

	bool IsDeadParticle(const Particle& particle) const;
	float GetAnimationRatio(const Particle& particle) const;

	Vector3 LerpVector3(const Vector3& start, const Vector3& end, float t);
	void UpdateParticleScale(Particle& particle);
	bool CreateCpuParticleGroup(const std::string& name, const std::string& textureFilePath, uint32_t capacity);
	ParticleGroup* FindSelectionAuraGroup(const std::string& path, uint64_t handle);
	uint32_t RebuildCpuParticleGroup(ParticleGroup& group, Camera* camera, const WaterDrawFilter& filter);
	bool DrawCpuParticleGroup(const ParticleGroup& group, bool selectionDisplay = false);
	uint32_t RebuildCpuParticleInstances(
		Camera* camera,
		const WaterDrawFilter& filter
	);

private:
	ParticleCommon* particleCommon_ = nullptr;
	SrvManager* srvManager_ = nullptr;
	Camera* camera_ = nullptr;

	std::unordered_map<std::string, ParticleGroup> particleGroups_;
	uint64_t nextManualHandle_ = 0;
	float ResolveGameplayParticleStep(SceneReplayParticleOwner owner, float normalStep) const;
	ParticleGroup* FindOwnedUvGroup(const std::string& name, const ParticleGroup& base);
	void EmitIntoCpuGroup(ParticleGroup&, const Vector3&, const Vector3&, uint32_t, const ParticleBehavior&,
		const ParticleSpawnRegion&, const std::optional<SourceTranslationAtSpawn>&);
	struct GameplayParticleClock {
		SceneReplayParticleOwner owner{};
		uint64_t updateSerial = 0;
		float scale = 1.0f;
	};
	uint64_t gameplayParticleInstance_ = 0;
	std::optional<GameplayParticleClock> gameplayParticleClock_;
	void TickSceneParticles(const std::string& sceneName, float step);
	struct SceneParticleTick { std::string sceneName; SceneReplayParticleOwner owner; float step; };
	bool gameplayParticleFrameOpen_ = false;
	std::vector<SceneParticleTick> sceneParticleTicks_;
	std::unordered_map<std::string, float> sceneGpuParticleSteps_;
	SceneReplayParticleOwner replayParticleOwner_;
	struct ComponentGpuBurst {
		ComponentGpuRow row;
		std::shared_ptr<const ParticleEffectDesc> effect;
		Vector3 center{};
		uint32_t count = 0;
		std::unique_ptr<GpuParticle> particle;
		float ageOfNewestBurst = 0.0f;
		uint64_t recordedSerial = 0;
		uint64_t replayInstance = 0;
		uint32_t nextBirthId = 1;
		double replaySeconds = 0.0, replaySquaredSeconds = 0.0;
		float replayLastStep = 0.0f;
		std::vector<SceneReplayGpuBirth> replayBirths;
		std::vector<float> replayBirthAges;
		Microsoft::WRL::ComPtr<ID3D12Resource> replayTexture;
		DXGI_FORMAT replayTextureFormat = DXGI_FORMAT_UNKNOWN;
		bool replayCompatible = false, drawn = false;
		bool retiring = false;
	};
	void ReleaseComponentGpuSlot(ComponentGpuBurst& slot) noexcept;
	static constexpr size_t kComponentGpuSlots = 4;
	std::array<ComponentGpuBurst, kComponentGpuSlots> componentGpuBursts_{};
	// 構築で失敗した世代は、同じTimed要求で初期化を繰り返さない。
	std::vector<ComponentGpuRow> rejectedComponentGpuRows_;
	uint64_t componentGpuBurstScene_ = 0;
	uint64_t componentGpuFrameSerial_ = 0, componentGpuFrameScene_ = 0, componentGpuFrameGeneration_ = 0;
	uint64_t componentGpuReplayInstance_ = 0;
	float componentGpuLiveDelta_ = 0.0f, componentGpuFrameDelta_ = 0.0f;
	bool componentGpuMainView_ = false, componentGpuClosed_ = false, componentGpuCapacityReported_ = false;
	std::unordered_map<std::string, std::unique_ptr<GpuParticle>> gpuParticles_;
	std::unordered_set<std::string> sceneGpuParticleKeys_;
	bool gpuParticleEnabled_ = false;
	std::unordered_map<std::string, ParticlePlacementAsset> particlePlacementAssets_;
	std::unordered_map<std::string, std::vector<SceneParticleAssetInstance>> sceneParticleAssetInstances_;
	std::unordered_map<std::string, size_t> sceneParticleAssetCycleSteps_;
	bool sceneParticleLayoutLoaded_ = false;
	mutable bool sceneParticleLayoutDirty_ = false;
	mutable std::string sceneParticlePersistenceMessage_;
	std::vector<LightningEvent> pendingLightningEvents_;
	std::vector<ExposureFlashEvent> pendingExposureFlashEvents_;
	uint32_t lightningSeed_ = 1;

	Microsoft::WRL::ComPtr<ID3D12Resource> directionalLightResource_;
	DirectionalLight* directionalLightData_ = nullptr;

	RuntimeStats runtimeStats_;
	float deltaTime_ = 1.0f / 60.0f;
};
