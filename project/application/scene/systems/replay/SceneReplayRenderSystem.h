// 役割: 履歴専用Object/影/環境を所有し、元世界を変更せず描画する。Sequenceは担当しない。
#pragma once
#include "SceneReplayHistorySystem.h"
#include "../rendering/SceneEnvironmentSystem.h"
#include "../rendering/SceneLightingSystem.h"
#include "../../../../engine/3d/Camera.h"
class Skybox;
class DirectXCommon;
class SrvManager;
struct DirectFrameResult;

class SceneReplayRenderSystem {
public:
    SceneReplayRenderSystem();
    ~SceneReplayRenderSystem();
    SceneReplayRenderSystem(const SceneReplayRenderSystem&) = delete;
    SceneReplayRenderSystem& operator=(const SceneReplayRenderSystem&) = delete;
    // 前frame全GPU利用完了後、最初のcommand記録前に呼ぶ。失敗時の途中資源は即破棄可能。
    bool Prepare(const SceneReplayHistorySystem&, DirectXCommon*, SrvManager*,
        const SceneLightingSystem&, const SceneEnvironmentSystem::ReplaySnapshot&);
    bool ApplyEvaluatedFrame(const SceneReplayFrame&, const Camera&);
    // CPU採取に成功したserialだけ予約し、同じ主Game Viewから行を受け取る。
    void ReserveGpuReplaySample(const SceneReplayGpuSample&, const SceneReplayHistorySystem&) noexcept;
    bool QueryGpuReplayCapture(uint64_t drawSerial, SceneReplayGpuSample&) const noexcept;
    // 借用したライブ資源をこの時点で読取記録し、Replayが使う描画資源の参照は保持する。
    void RecordGpuReplayRow(const SceneReplayGpuSample&, const SceneReplayGpuRowView&,
        const SceneReplayHistorySystem&, DirectXCommon&, SrvManager&) noexcept;
    // 対象行が空でも主Viewの最後に閉じ、同一serialのPostDraw結果で終端を確定する。
    void CloseGpuReplayCapture(const SceneReplayGpuSample&) noexcept;
    void ResolveGpuReplayCapture(uint64_t drawSerial, const DirectFrameResult&) noexcept;
    void ExpireGpuReplayCaptureBefore(uint64_t drawSerial) noexcept;
    bool IsGpuReplayTerminalResolved() const noexcept;
    const char* GpuReplayDiagnostic() const noexcept;
    // 同一Applyにつき影→色を一回ずつ。Game View以外へこのCamera/bufferを流用しない。
    bool DrawShadow();
    bool DrawWorld(bool deferForeground, const std::optional<SceneReplayParticleWaterPass>& water);
    // 屈折合成後に一回。DrawWorldと別のinstance bufferを使用する。
    void DrawForeground();
    void Cancel(); // 受付を止めるだけ。提出済み資源は完了通知まで保持。
    void NotifyGpuCompleted(); // GameのPostDraw+切離しWindowの最終利用完了後だけ。
    bool ReleaseAtSafeBoundary();
    bool HasPendingGpuUse() const { return pendingGpuUse_; }
    bool IsPrepared() const { return prepared_; }
    const SceneReplayIdentity& Identity() const { return identity_; }
    const Object3d::ReplayBounds& OriginBounds() const { return originBounds_; }
    const Object3d::ReplayBounds& ClipBounds() const { return clipBounds_; }
    const SceneReplayOwnerBasis& OriginBasis() const { return originBasis_; }
    uint64_t EstimatedGpuBytes() const { return estimatedGpuBytes_; }
    uint64_t EstimatedDescriptors() const { return estimatedDescriptors_; }
private:
    struct Entry {
        uint64_t entity = 0, incarnation = 0;
        std::string modelKey;
        std::vector<std::pair<std::string, int32_t>> skeleton;
        std::unique_ptr<Object3d> object;
        bool visible = false, shadow = false;
        bool Matches(const SceneReplaySubject&) const;
    };
    struct Water {
        SceneEnvironmentSystem::ReplayWater value;
        std::unique_ptr<WaterSurfaceRenderer> renderer;
    };
    struct ParticleBatch;
    struct GpuHistory;
    bool PrepareGpuReplayDraw(const SceneReplayHistorySystem&);
    void DrawGpuReplayParticles();
    bool PrepareParticles(const SceneReplayHistorySystem&, DirectXCommon*, SrvManager*, uint64_t& cpuBytes);
    bool ApplyParticles(const SceneReplayFrame&);
    void DrawParticles(bool refracted);
    void DrawWater();
    bool BuildConservativeClipBounds(const SceneReplayHistorySystem&);
    bool PrepareInternal(const SceneReplayHistorySystem&, DirectXCommon*, SrvManager*,
        const SceneLightingSystem&, const SceneEnvironmentSystem::ReplaySnapshot&);
    SceneReplayIdentity identity_;
    SceneReplayOwnerBasis originBasis_;
    Object3d::ReplayBounds originBounds_, clipBounds_;
    std::vector<Entry> entries_;
    std::vector<Object3d*> casters_;
    std::vector<Water> waters_;
    std::vector<std::unique_ptr<ParticleBatch>> particleBatches_;
    Microsoft::WRL::ComPtr<ID3D12Resource> particleLight_;
    std::shared_ptr<const std::vector<SceneReplayParticleBatch>> frameParticles_;
    std::optional<SceneReplayParticleWaterPass> particleWater_;
    bool foregroundPending_ = false;
    std::unique_ptr<Skybox> skybox_;
    SceneLightingSystem lighting_;
    Camera camera_;
    std::optional<float> waterTime_;
    uint64_t estimatedGpuBytes_ = 0, estimatedDescriptors_ = 0;
    bool prepared_ = false, frameReady_ = false, pendingGpuUse_ = false;
    bool shadowDrawn_ = false, worldDrawn_ = false, cancelled_ = false;
    std::unique_ptr<GpuHistory> gpuHistory_;
    uint64_t gpuReplayDrawSerial_ = 0;
    const char* gpuReplayDiagnostic_ = nullptr;
    const char* gpuReplayRowWarning_ = nullptr;
};
