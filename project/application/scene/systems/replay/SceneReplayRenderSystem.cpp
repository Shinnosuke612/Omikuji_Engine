// 役割: 全対象を先に用意し、全姿勢適用成功後だけReplay frameを公開する。
#include "SceneReplayRenderSystem.h"
#include "../../../../engine/3d/Model.h"
#include "../../../../engine/3d/ModelManager.h"
#include "../../../../engine/3d/SkinCluster.h"
#include "../../../../engine/3d/Skybox.h"
#include "../../../../engine/base/DirectXCommon.h"
#include "../../../../engine/2d/TextureManager.h"
#include "../../../../engine/3d/SrvManager.h"
#include "../../../../engine/particle/ParticleManager.h"
#include "../../../../engine/particle/GpuParticle.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <bit>
#include <cstddef>
#include <map>

namespace {
void Merge(Object3d::ReplayBounds& target, const Object3d::ReplayBounds& source) {
    if (!source.valid) return;
    if (!target.valid) { target = source; return; }
    target.min = {(std::min)(target.min.x,source.min.x),(std::min)(target.min.y,source.min.y),(std::min)(target.min.z,source.min.z)};
    target.max = {(std::max)(target.max.x,source.max.x),(std::max)(target.max.y,source.max.y),(std::max)(target.max.z,source.max.z)};
}
bool AddBytes(uint64_t& total, uint64_t value) {
    if (value > (std::numeric_limits<uint64_t>::max)() - total) return false;
    total += value; return true;
}
}

namespace {
using Microsoft::WRL::ComPtr;
constexpr uint32_t gpuRows = 4;
constexpr uint32_t slotsPerPage = 8;
constexpr uint32_t gpuCapacity = GpuParticle::kMaxParticles;
constexpr uint64_t bytesPerSample = uint64_t(gpuCapacity) * sizeof(uint32_t);
// 30Hz/1.5s+始点の既定46点を8点単位で確保する。超過はGPUレイヤー欠損として扱う。
constexpr uint64_t gpuRecordingLimit = gpuRows * 6 * slotsPerPage * bytesPerSample;

bool CreateReplayDefaultBuffer(ID3D12Device& device, uint64_t size, ComPtr<ID3D12Resource>& out) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&out)));
}

void ReplayBufferBarrier(ID3D12GraphicsCommandList& list, ID3D12Resource* resource,
    D3D12_RESOURCE_STATES& current, D3D12_RESOURCE_STATES next) {
    if (current == next) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, current, next};
    list.ResourceBarrier(1, &barrier);
    current = next;
}

bool CreateReplayCompute(DirectXCommon& dx, const wchar_t* file, bool rebuild,
    ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso) {
    D3D12_ROOT_PARAMETER inputs[5]{};
    inputs[0].ParameterType = inputs[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    inputs[1].Descriptor.ShaderRegister = 1;
    inputs[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    inputs[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    inputs[3].Constants.Num32BitValues = rebuild ? 3 : 1;
    inputs[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    inputs[4].Descriptor.ShaderRegister = 1;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = rebuild ? 5 : 4;
    desc.pParameters = inputs;
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(dx.GetDevice()->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) return false;
    ComPtr<IDxcBlob> shader;
    std::string diagnostic;
    if (!dx.TryCompileShader(file, L"cs_6_0", shader, diagnostic) || !shader) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root.Get();
    pipeline.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
    return SUCCEEDED(dx.GetDevice()->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&pso)));
}
}

struct SceneReplayRenderSystem::GpuHistory {
    struct ShaderBirth { Vector4 centerAndTime, sizeAndRadius, elapsedSquaresSequenceShape; };
    static_assert(sizeof(ShaderBirth) == 48 && sizeof(GpuParticle::ParticleData) == 224 &&
        sizeof(std::array<Vector4,25>) == sizeof(GpuParticle::BehaviorForGPU));
    struct Page {
        ComPtr<ID3D12Resource> buffer;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        std::array<bool,slotsPerPage> used{};
    };
    struct Row {
        uint64_t id = 0, generation = 0;
        size_t page = 0;
        uint32_t slot = 0;
        ComPtr<ID3D12Resource> texture;
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12PipelineState> pso;
        DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
        bool billboard = false;
        float lastStep = 0;
        std::array<Vector4,25> behavior{};
        GpuParticle::Material material{};
        GpuParticle::DirectionalLight light{};
        std::vector<ShaderBirth> births;
    };
    struct Sample {
        std::vector<Row> rows;
        bool closed = false;
    };
    // 各行のCBVは同一提出中に再利用しない。birthsはアラインされた末尾領域。
    struct Constants {
        alignas(256) std::array<Vector4,25> behavior;
        alignas(256) GpuParticle::Material material;
        alignas(256) GpuParticle::DirectionalLight light;
        alignas(256) GpuParticle::PerView view;
    };
    struct DrawRow {
        ComPtr<ID3D12Resource> upload;
        void* mapped = nullptr;
        uint32_t textureSrv = SrvManager::kInvalidIndex;
    };
    ~GpuHistory() {
        if (!srv) return;
        for (const auto& row : drawRows) if (row.textureSrv != SrvManager::kInvalidIndex) srv->Free(row.textureSrv);
        if (scratchSrv != SrvManager::kInvalidIndex) srv->Free(scratchSrv);
    }
    SceneReplayGpuSample pending;
    std::map<uint64_t,Sample> samples;
    std::vector<Page> pages;
    ComPtr<ID3D12RootSignature> captureRoot, rebuildRoot;
    ComPtr<ID3D12PipelineState> capturePso, rebuildPso;
    ComPtr<ID3D12Resource> scratch;
    D3D12_RESOURCE_STATES scratchState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    uint32_t scratchSrv = SrvManager::kInvalidIndex;
    std::array<DrawRow,gpuRows> drawRows;
    DirectXCommon* dx = nullptr;
    SrvManager* srv = nullptr;
    uint64_t recordingBytes = 0, metadataBytes = 0;
    bool terminalResolved = false;

    void FreeSample(const Sample& sample) noexcept {
        for (const auto& row : sample.rows) {
            pages[row.page].used[row.slot] = false;
            metadataBytes -= sizeof(Row) + row.births.capacity() * sizeof(ShaderBirth);
        }
    }

    bool ReserveSlot(size_t& page, uint32_t& slot) {
        for (page = 0; page < pages.size(); ++page) {
            for (slot = 0; slot < slotsPerPage; ++slot) if (!pages[page].used[slot]) return true;
        }
        constexpr auto size = slotsPerPage * bytesPerSample;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const auto allocation = dx->GetDevice()->GetResourceAllocationInfo(0, 1, &desc);
        if (!allocation.SizeInBytes || allocation.SizeInBytes > gpuRecordingLimit - recordingBytes) return false;
        Page value;
        if (!CreateReplayDefaultBuffer(*dx->GetDevice(), size, value.buffer)) return false;
        pages.push_back(std::move(value));
        recordingBytes += allocation.SizeInBytes;
        slot = 0;
        return true;
    }

    D3D12_GPU_VIRTUAL_ADDRESS Address(const Row& row) const {
        return pages[row.page].buffer->GetGPUVirtualAddress() + bytesPerSample * row.slot;
    }
};

// GPU所有はhistoryと分離。屈折前後のVB/Materialは同じ値、instanceは別領域。
struct SceneReplayRenderSystem::ParticleBatch {
    using Instance = ParticleManager::TransformationMatrix;
    struct Pass {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        Instance* data = nullptr;
        uint32_t srvIndex = SrvManager::kInvalidIndex;
    };
    ~ParticleBatch() {
        for (const auto& pass : passes) if (pass.srvIndex != SrvManager::kInvalidIndex) srv->Free(pass.srvIndex);
    }
    SrvManager* srv = nullptr;
    DirectXCommon* dx = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> vertices, material;
    void* vertexData = nullptr;
    ParticleManager::Material* materialData = nullptr;
    std::array<Pass,2> passes;
    uint32_t maxVertices = 0, maxParticles = 0;
    D3D12_GPU_DESCRIPTOR_HANDLE texture{};
};

bool SceneReplayRenderSystem::PrepareParticles(const SceneReplayHistorySystem& history,
    DirectXCommon* dx, SrvManager* srv, uint64_t& cpuBytes) {
    const auto* frames = history.SealedFrames();
    auto* textures = TextureManager::GetInstance();
    for (const auto& frame : *frames) {
        if (!frame.particles) continue;
        for (size_t i = 0; i < frame.particles->size(); ++i) {
            const auto& source = (*frame.particles)[i];
            if (source.particles.empty() || source.particles.size() > ParticleManager::kMaxInstanceCount ||
                source.vertices.size() > 256u * 6u || !textures->HasTexture(source.textureKey)) return false;
            if (particleBatches_.size() <= i) {
                if (!AddBytes(cpuBytes, 2 * (sizeof(ParticleBatch) + sizeof(void*))) ||
                    !history.FitsScratch(cpuBytes)) return false;
                particleBatches_.push_back(std::make_unique<ParticleBatch>());
            }
            auto& batch = *particleBatches_[i];
            batch.maxParticles = (std::max)(batch.maxParticles, static_cast<uint32_t>(source.particles.size()));
            batch.maxVertices = (std::max)(batch.maxVertices, static_cast<uint32_t>(source.vertices.size()));
        }
    }
    for (auto& entry : particleBatches_) {
        auto& batch = *entry;
        batch.srv = srv;
        batch.dx = dx;
        const size_t vertexBytes = batch.maxVertices * sizeof(ParticleCommon::VertexData);
        const size_t instanceBytes = batch.maxParticles * sizeof(ParticleBatch::Instance);
        if (!AddBytes(estimatedGpuBytes_, vertexBytes + sizeof(ParticleManager::Material) + 2 * instanceBytes) ||
            !AddBytes(estimatedDescriptors_, 2)) return false;
        if (vertexBytes && (!dx->TryCreateBufferResource(vertexBytes, batch.vertices) ||
            FAILED(batch.vertices->Map(0, nullptr, &batch.vertexData)))) return false;
        if (!dx->TryCreateBufferResource(sizeof(ParticleManager::Material), batch.material) ||
            FAILED(batch.material->Map(0, nullptr, reinterpret_cast<void**>(&batch.materialData)))) return false;
        for (auto& pass : batch.passes) {
            if (!dx->TryCreateBufferResource(instanceBytes, pass.buffer) ||
                FAILED(pass.buffer->Map(0, nullptr, reinterpret_cast<void**>(&pass.data))) ||
                !srv->TryAllocate(pass.srvIndex) ||
                !srv->CreateSRVforStructuredBuffer(pass.srvIndex, pass.buffer.Get(), batch.maxParticles,
                    sizeof(ParticleBatch::Instance))) return false;
        }
    }
    if (!particleBatches_.empty()) {
        ParticleManager::DirectionalLight* light = nullptr;
        if (!AddBytes(estimatedGpuBytes_, sizeof(*light)) ||
            !dx->TryCreateBufferResource(sizeof(*light), particleLight_) ||
            FAILED(particleLight_->Map(0, nullptr, reinterpret_cast<void**>(&light)))) return false;
        *light = {{1,1,1,1}, {0,-1,0}, 1};
    }
    return true;
}

bool SceneReplayRenderSystem::ApplyParticles(const SceneReplayFrame& frame) {
    frameParticles_.reset();
    if (!frame.particles) return true;
    auto* textures = TextureManager::GetInstance();
    if (frame.particles->size() > particleBatches_.size()) return false;
    for (size_t i = 0; i < frame.particles->size(); ++i) {
        const auto& source = (*frame.particles)[i];
        auto& batch = *particleBatches_[i];
        if (!textures->HasTexture(source.textureKey) || source.particles.size() > batch.maxParticles ||
            source.vertices.size() > batch.maxVertices) return false;
        batch.texture = textures->GetSrvHandleGPU(source.textureKey);
        if (!batch.texture.ptr) return false;
        if (!source.vertices.empty())
            std::memcpy(batch.vertexData, source.vertices.data(), source.vertices.size() * sizeof(source.vertices[0]));
        *batch.materialData = {{1,1,1,1}, 0, source.alphaCutoff, source.flipU ? 1 : 0, source.flipV ? 1 : 0,
            source.uvTransform, source.emissiveIntensity, {}};
    }
    frameParticles_ = frame.particles;
    return true;
}

void SceneReplayRenderSystem::DrawParticles(bool refracted) {
    if (!frameParticles_ || (refracted && !particleWater_)) return;
    auto* common = ParticleCommon::GetInstance();
    for (size_t i = 0; i < frameParticles_->size(); ++i) {
        const auto& source = (*frameParticles_)[i];
        auto& batch = *particleBatches_[i];
        auto& pass = batch.passes[refracted ? 1 : 0];
        uint32_t count = 0;
        for (const auto& particle : source.particles) {
            const auto& t = particle.transform;
            const bool inWater = particleWater_ &&
                ParticleManager::IntersectsWaterVolume(camera_.GetTranslate(), t.translate, *particleWater_);
            if (inWater != refracted) continue;
            const auto world = particle.billboard
                ? MakeBillboardMatrix(camera_.GetWorldMatrix(), t.scale, t.translate, t.rotate.z)
                : MakeAffineMatrix(t.scale, t.rotate, t.translate);
            pass.data[count++] = {Multiply(world,camera_.GetViewProjectionMatrix()), world, particle.color, particle.polygonRadii};
        }
        if (!count) continue;
        common->SetRenderState(source.blend, source.cull, source.depthTest, source.depthWrite);
        common->SetCommonRenderState();
        auto* cmd = batch.dx->GetCommandList();
        auto vertexView = common->GetVertexBufferView();
        const uint32_t vertexCount = source.vertices.empty() ? 6u : static_cast<uint32_t>(source.vertices.size());
        if (!source.vertices.empty()) vertexView = {batch.vertices->GetGPUVirtualAddress(),
            static_cast<uint32_t>(vertexCount * sizeof(ParticleCommon::VertexData)), sizeof(ParticleCommon::VertexData)};
        cmd->IASetVertexBuffers(0, 1, &vertexView);
        cmd->SetGraphicsRootConstantBufferView(0, batch.material->GetGPUVirtualAddress());
        if (!batch.srv->SetGraphicsRootDescriptorTable(1, pass.srvIndex)) continue;
        cmd->SetGraphicsRootDescriptorTable(2, batch.texture);
        cmd->SetGraphicsRootConstantBufferView(3, particleLight_->GetGPUVirtualAddress());
        cmd->DrawInstanced(vertexCount, count, 0, 0);
    }
}
SceneReplayRenderSystem::SceneReplayRenderSystem() = default;
SceneReplayRenderSystem::~SceneReplayRenderSystem() {
    // 所有RuntimeがFinalize前にdrainする。GPUが使用中のdescriptorを返却しない。
    assert(!pendingGpuUse_);
}
void SceneReplayRenderSystem::ExpireGpuReplayCaptureBefore(uint64_t drawSerial) noexcept {
    if (!gpuHistory_ || !gpuHistory_->pending.drawSerial || gpuHistory_->pending.drawSerial >= drawSerial) return;
    // Gameの主Viewが終端を渡さなかったsampleは空扱いにしない。直前のGPU使用解決前は所有を残す。
    gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesMissingView";
    if (pendingGpuUse_) return;
    gpuHistory_->terminalResolved = gpuHistory_->pending.terminal;
    gpuHistory_->pending = {};
}

void SceneReplayRenderSystem::ReserveGpuReplaySample(const SceneReplayGpuSample& sample,
    const SceneReplayHistorySystem& history) noexcept {
    if (cancelled_ || prepared_ || !sample.drawSerial) return;
    try {
        if (!gpuHistory_) gpuHistory_ = std::make_unique<GpuHistory>();
        auto& gpu = *gpuHistory_;
        if (gpu.pending.drawSerial || pendingGpuUse_) {
            gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesMissingView";
            return;
        }
        if (gpuReplayDiagnostic_) {
            gpu.terminalResolved = gpu.terminalResolved || sample.terminal;
            return;
        }
        for (auto it = gpu.samples.begin(); it != gpu.samples.end();) {
            if (history.RetainsCapture(it->first)) { ++it; continue; }
            gpu.FreeSample(it->second);
            it = gpu.samples.erase(it);
        }
        gpu.samples.try_emplace(sample.drawSerial);
        gpu.pending = sample;
    } catch (...) { gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesCapacity"; }
}

bool SceneReplayRenderSystem::QueryGpuReplayCapture(uint64_t serial, SceneReplayGpuSample& out) const noexcept {
    if (!gpuHistory_ || cancelled_ || gpuReplayDiagnostic_ || !serial || gpuHistory_->pending.drawSerial != serial) return false;
    out = gpuHistory_->pending;
    return true;
}

void SceneReplayRenderSystem::RecordGpuReplayRow(const SceneReplayGpuSample& sample, const SceneReplayGpuRowView& source,
    const SceneReplayHistorySystem& history, DirectXCommon& dx, SrvManager& srv) noexcept {
    SceneReplayGpuSample pending;
    if (!QueryGpuReplayCapture(sample.drawSerial, pending) || !(sample.identity == pending.identity) ||
        source.owner != SceneReplayParticleOwner{pending.identity.instance, pending.identity.generation}) return;
    // 渦などの非対応行を読み飛ばしても、同じsample内や後続sampleの雨は採り続ける。
    if (!source.compatible || source.behavior[21].x != 0.0f ||
        source.behavior[16].x != 0.0f || source.behavior[17].x > 0.5f) {
        gpuReplayRowWarning_ = "DeathResponse:GpuParticleRowUnavailable";
        return;
    }
    try {
        auto& gpu = *gpuHistory_;
        auto& target = gpu.samples.at(pending.drawSerial);
        if (target.closed) return;
        if (!source.rowInstance || !source.settingsGeneration || source.capacity != gpuCapacity ||
            !source.particlesAddress || !source.birthIdsAddress || !source.texture || !source.textureSrvFormat ||
            !source.graphicsRoot || !source.graphicsPipeline || source.births.size() > gpuCapacity ||
            target.rows.size() >= gpuRows || !std::isfinite(source.simulatedSeconds) ||
            !std::isfinite(source.simulatedSquaredSeconds) || !std::isfinite(source.lastStepSeconds) ||
            std::any_of(target.rows.begin(), target.rows.end(), [&](const auto& row) { return row.id == source.rowInstance; })) {
            gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesCapacity";
            return;
        }
        const auto desc = source.texture->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
            !desc.MipLevels || desc.SampleDesc.Count != 1) {
            gpuReplayRowWarning_ = "DeathResponse:GpuParticleRowUnavailable";
            return;
        }
        const uint64_t bytes = sizeof(GpuHistory::Row) + source.births.size() * sizeof(GpuHistory::ShaderBirth);
        if (!history.FitsScratch(gpu.metadataBytes + bytes)) {
            gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesCapacity";
            return;
        }
        if (!gpu.capturePso) {
            gpu.dx = &dx; gpu.srv = &srv;
            if (!CreateReplayCompute(dx, L"resources/shaders/CaptureReplayGpuParticles.CS.hlsl", false, gpu.captureRoot, gpu.capturePso)) {
                gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesPreparation";
                return;
            }
        }
        GpuHistory::Row row;
        row.id = source.rowInstance; row.generation = source.settingsGeneration;
        row.texture = source.texture; row.root = source.graphicsRoot; row.pso = source.graphicsPipeline;
        row.textureFormat = static_cast<DXGI_FORMAT>(source.textureSrvFormat);
        row.billboard = source.billboard; row.lastStep = source.lastStepSeconds;
        row.behavior = source.behavior;
        row.material = {source.materialColor, source.materialLighting, source.materialAlphaCutoff,
            source.materialFlipU, source.materialFlipV, source.materialUv, source.materialEmissive, {}};
        row.light = {source.lightColor, source.lightDirection, source.lightIntensity};
        row.births.reserve(source.births.size());
        uint32_t previous = 0;
        for (const auto& birth : source.births) {
            const double elapsed = source.simulatedSeconds - birth.secondsBefore;
            const double squares = source.simulatedSquaredSeconds - birth.squaredSecondsBefore;
            if (birth.sequence <= previous || birth.sequence > 0x1FFFF || birth.shape > 1 ||
                !std::isfinite(elapsed) || elapsed < 0 || elapsed > (std::numeric_limits<float>::max)() ||
                !std::isfinite(squares) || squares < 0 || squares > (std::numeric_limits<float>::max)() ||
                !std::isfinite(birth.shaderTime)) {
                gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesClock";
                return;
            }
            previous = birth.sequence;
            row.births.push_back({{birth.center.x,birth.center.y,birth.center.z,birth.shaderTime},
                {birth.spawnSize.x,birth.spawnSize.y,birth.spawnSize.z,birth.radius},
                {static_cast<float>(elapsed),static_cast<float>(squares),static_cast<float>(birth.sequence),static_cast<float>(birth.shape)}});
        }
        if (!gpu.ReserveSlot(row.page, row.slot)) {
            gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesCapacity";
            return;
        }
        target.rows.push_back(std::move(row));
        const auto& recordedRow = target.rows.back();
        gpu.pages[recordedRow.page].used[recordedRow.slot] = true;
        gpu.metadataBytes += sizeof(recordedRow) + recordedRow.births.capacity() * sizeof(GpuHistory::ShaderBirth);
        auto* list = dx.GetCommandList();
        list->SetComputeRootSignature(gpu.captureRoot.Get());
        list->SetPipelineState(gpu.capturePso.Get());
        list->SetComputeRootShaderResourceView(0, source.particlesAddress);
        list->SetComputeRootShaderResourceView(1, source.birthIdsAddress);
        list->SetComputeRootUnorderedAccessView(2, gpu.Address(recordedRow));
        list->SetComputeRoot32BitConstant(3, gpuCapacity, 0);
        list->Dispatch((gpuCapacity+63)/64,1,1);
        pendingGpuUse_ = true;
    } catch (...) { gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesPreparation"; }
}

void SceneReplayRenderSystem::CloseGpuReplayCapture(const SceneReplayGpuSample& sample) noexcept {
    if (!gpuHistory_ || !sample.drawSerial || gpuHistory_->pending.drawSerial != sample.drawSerial ||
        !(gpuHistory_->pending.identity == sample.identity)) return;
    if (const auto found = gpuHistory_->samples.find(sample.drawSerial); found != gpuHistory_->samples.end()) found->second.closed = true;
}

void SceneReplayRenderSystem::ResolveGpuReplayCapture(uint64_t serial, const DirectFrameResult& result) noexcept {
    if (!gpuHistory_ || !serial || gpuHistory_->pending.drawSerial != serial) return;
    auto& gpu = *gpuHistory_;
    const auto sample = gpu.samples.find(serial);
    constexpr auto invalidFence = (std::numeric_limits<uint64_t>::max)();
    if (result.gpuState == DirectFrameGpuState::Unconfirmed) {
        gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesFence";
        return;
    }
    if (sample == gpu.samples.end() || !sample->second.closed || !result.CanContinue() || !result.signaledFence ||
        result.completedFence < result.signaledFence || result.completedFence == invalidFence) {
        gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesFence";
    }
    gpu.terminalResolved = gpu.pending.terminal;
    gpu.pending = {};
}

bool SceneReplayRenderSystem::IsGpuReplayTerminalResolved() const noexcept {
    return !gpuHistory_ || gpuHistory_->terminalResolved || (gpuReplayDiagnostic_ && !gpuHistory_->pending.drawSerial);
}

const char* SceneReplayRenderSystem::GpuReplayDiagnostic() const noexcept {
    return gpuReplayDiagnostic_ ? gpuReplayDiagnostic_ : gpuReplayRowWarning_;
}

bool SceneReplayRenderSystem::PrepareGpuReplayDraw(const SceneReplayHistorySystem& history) {
    if (!gpuHistory_ || gpuReplayDiagnostic_) return true;
    auto& gpu = *gpuHistory_;
    std::array<size_t,gpuRows> maxBirths{};
    size_t drawCount = 0;
    for (const auto& [serial,sample] : gpu.samples) {
        if (!history.RetainsCapture(serial)) continue;
        drawCount = (std::max)(drawCount, sample.rows.size());
        for (size_t i=0; i<sample.rows.size(); ++i)
            maxBirths[i] = (std::max)(maxBirths[i], sample.rows[i].births.size());
    }
    if (!drawCount) return true;
    if (!history.FitsScratch(gpu.metadataBytes) || !gpu.dx || !gpu.srv ||
        !CreateReplayCompute(*gpu.dx, L"resources/shaders/RebuildReplayGpuParticles.CS.hlsl", true,
            gpu.rebuildRoot, gpu.rebuildPso) ||
        !CreateReplayDefaultBuffer(*gpu.dx->GetDevice(), uint64_t(gpuCapacity) * sizeof(GpuParticle::ParticleData), gpu.scratch) ||
        !gpu.srv->TryAllocate(gpu.scratchSrv) ||
        !gpu.srv->CreateSRVforStructuredBuffer(gpu.scratchSrv, gpu.scratch.Get(), gpuCapacity, sizeof(GpuParticle::ParticleData)))
        return false;
    if (!AddBytes(estimatedGpuBytes_, gpu.recordingBytes + gpu.scratch->GetDesc().Width) ||
        !AddBytes(estimatedDescriptors_, drawCount + 1)) return false;
    for (size_t i=0; i<drawCount; ++i) {
        auto& row = gpu.drawRows[i];
        const size_t bytes = sizeof(GpuHistory::Constants) + (std::max)(size_t{1}, maxBirths[i]) * sizeof(GpuHistory::ShaderBirth);
        if (!AddBytes(estimatedGpuBytes_,bytes) || !gpu.dx->TryCreateBufferResource(bytes, row.upload) ||
            FAILED(row.upload->Map(0, nullptr, &row.mapped)) || !gpu.srv->TryAllocate(row.textureSrv)) return false;
    }
    return true;
}

void SceneReplayRenderSystem::DrawGpuReplayParticles() {
    if (!gpuHistory_ || !gpuReplayDrawSerial_ || gpuReplayDiagnostic_ || !gpuHistory_->scratch) return;
    auto& gpu = *gpuHistory_;
    const auto found = gpu.samples.find(gpuReplayDrawSerial_);
    if (found == gpu.samples.end() || !found->second.closed) {
        gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesMissingView";
        return;
    }
    auto* common = ParticleCommon::GetInstance();
    auto* list = gpu.dx->GetCommandList();
    if (!common || !list) return;
    // 全行のSRVを先に確保し、欠けた行を描画成功として数えない。
    for (size_t i=0; i<found->second.rows.size(); ++i) {
        const auto& row = found->second.rows[i];
        if (!gpu.srv->CreateSRVforTexture2D(gpu.drawRows[i].textureSrv, row.texture.Get(), row.textureFormat,
            row.texture->GetDesc().MipLevels)) {
            gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesPreparation";
            return;
        }
    }
    for (size_t i=0; i<found->second.rows.size(); ++i) {
        const auto& row = found->second.rows[i];
        auto& draw = gpu.drawRows[i];
        auto& page = gpu.pages[row.page];
        GpuHistory::Constants value{};
        value.behavior = row.behavior; value.material = row.material; value.light = row.light;
        value.view.viewProjection = camera_.GetViewProjectionMatrix();
        value.view.billboardMatrix = camera_.GetWorldMatrix();
        value.view.billboardMatrix.m[3][0] = value.view.billboardMatrix.m[3][1] = value.view.billboardMatrix.m[3][2] = 0;
        value.view.renderFlags = {row.billboard ? 1.0f : 0.0f, 0, 0, 0};
        std::memcpy(draw.mapped, &value, sizeof(value));
        if (!row.births.empty()) std::memcpy(static_cast<std::byte*>(draw.mapped)+sizeof(value),
            row.births.data(), row.births.size()*sizeof(row.births[0]));
        const auto cb = draw.upload->GetGPUVirtualAddress();
        ReplayBufferBarrier(*list, page.buffer.Get(), page.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ReplayBufferBarrier(*list, gpu.scratch.Get(), gpu.scratchState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const uint32_t parameters[]{gpuCapacity, static_cast<uint32_t>(row.births.size()), std::bit_cast<uint32_t>(row.lastStep)};
        list->SetComputeRootSignature(gpu.rebuildRoot.Get());
        list->SetPipelineState(gpu.rebuildPso.Get());
        list->SetComputeRootShaderResourceView(0, gpu.Address(row));
        list->SetComputeRootShaderResourceView(1, cb + sizeof(GpuHistory::Constants));
        list->SetComputeRootUnorderedAccessView(2, gpu.scratch->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstants(3, 3, parameters, 0);
        list->SetComputeRootConstantBufferView(4, cb + offsetof(GpuHistory::Constants, behavior));
        list->Dispatch((gpuCapacity+63)/64,1,1);
        ReplayBufferBarrier(*list, gpu.scratch.Get(), gpu.scratchState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        // 保存した行の描画順・既存blendとPSを使い、Replayカメラでだけ投影する。
        gpu.srv->PreDraw();
        list->SetGraphicsRootSignature(row.root.Get());
        list->SetPipelineState(row.pso.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto& vertex = common->GetVertexBufferView();
        list->IASetVertexBuffers(0,1,&vertex);
        list->SetGraphicsRootConstantBufferView(0, cb + offsetof(GpuHistory::Constants, material));
        if (!gpu.srv->SetGraphicsRootDescriptorTable(1, gpu.scratchSrv) ||
            !gpu.srv->SetGraphicsRootDescriptorTable(2, draw.textureSrv)) {
            gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesPreparation";
            return;
        }
        list->SetGraphicsRootConstantBufferView(3, cb + offsetof(GpuHistory::Constants, light));
        list->SetGraphicsRootConstantBufferView(4, cb + offsetof(GpuHistory::Constants, view));
        list->DrawInstanced(6,gpuCapacity,0,0);
    }
}
bool SceneReplayRenderSystem::Entry::Matches(const SceneReplaySubject& subject) const {
    if (!subject.pose || entity != subject.entityId || incarnation != subject.incarnation ||
        modelKey != subject.pose->modelKey || skeleton.size() != subject.pose->joints.size()) return false;
    for (size_t i=0;i<skeleton.size();++i)
        if (skeleton[i].first != subject.pose->joints[i].name || skeleton[i].second != subject.pose->joints[i].parent) return false;
    return true;
}
bool SceneReplayRenderSystem::Prepare(const SceneReplayHistorySystem& history, DirectXCommon* dx, SrvManager* srv,
    const SceneLightingSystem& lighting, const SceneEnvironmentSystem::ReplaySnapshot& environment) {
    if (pendingGpuUse_ || prepared_ || cancelled_) return false;
    bool result = false;
    try { result = PrepareInternal(history,dx,srv,lighting,environment); }
    catch (const std::bad_alloc&) {} catch (const std::length_error&) {}
    if (!result) { ReleaseAtSafeBoundary(); return false; }
    try {
        if (!PrepareGpuReplayDraw(history)) gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesPreparation";
    } catch (...) { gpuReplayDiagnostic_ = "DeathResponse:GpuParticlesPreparation"; }
    prepared_ = true;
    return true;
}
bool SceneReplayRenderSystem::PrepareInternal(const SceneReplayHistorySystem& history, DirectXCommon* dx, SrvManager* srv,
    const SceneLightingSystem& lighting, const SceneEnvironmentSystem::ReplaySnapshot& environment) {
    const auto* frames = history.SealedFrames();
    if (!frames || !dx || !srv) return false;
    identity_ = history.Identity(); originBasis_ = frames->front().ownerBasis;
    for (const auto& origin : frames->front().originSubjects) Merge(originBounds_,origin.bounds);
    uint64_t cpuBytes = sizeof(*this), maxScratch = 0;
    estimatedGpuBytes_ = lighting.EstimateReplayGpuBytes(); estimatedDescriptors_ = 1;
    for (const auto& frame : *frames) {
        if (!(frame.identity == identity_)) return false;
        for (const auto& subject : frame.subjects) {
            if (!subject.pose) return false;
            const auto& pose = *subject.pose;
            auto* model = ModelManager::GetInstance()->FindModel(pose.modelKey);
            if (!model) return false;
            const uint64_t scratch = uint64_t(model->GetVertexCount()) * sizeof(SkinCluster::VertexInfluence) +
                uint64_t(pose.joints.size()) * (sizeof(Matrix4x4) * 4 + sizeof(Object3d::ReplayJoint) * 4);
            if (!history.FitsScratch(cpuBytes) || !history.FitsScratch(scratch) ||
                scratch > (std::numeric_limits<uint64_t>::max)() - cpuBytes || !history.FitsScratch(cpuBytes+scratch)) return false;
            maxScratch=(std::max)(maxScratch,scratch);
            Object3d::ReplayBounds bounds;
            if (!Object3d::ComputeReplayBounds(pose,bounds)) return false;
            Merge(clipBounds_,bounds);
            const auto existing = std::find_if(entries_.begin(),entries_.end(),[&](const Entry& e){return e.Matches(subject);});
            if (existing != entries_.end()) continue;
            // 計数はbuffer payloadの推定。allocator/共有Model/texture/driver heapは含めない。
            uint64_t entryCpu = sizeof(Entry) + sizeof(Object3d) + pose.modelKey.capacity()+1;
            for (const auto& joint : pose.joints) {
                if (!AddBytes(entryCpu, sizeof(Object3d::ReplayJoint)*4 + joint.name.capacity()*4+4)) return false;
            }
            for (const auto& material : pose.materials)
                if (!AddBytes(entryCpu, sizeof(Object3d::ReplayMaterial)*4 + material.textureKey.capacity()*4+4)) return false;
            if (entryCpu > (std::numeric_limits<uint64_t>::max)()/2 || !AddBytes(cpuBytes,entryCpu*2) ||
                scratch > (std::numeric_limits<uint64_t>::max)()-cpuBytes || !history.FitsScratch(cpuBytes+scratch)) return false;
            uint64_t gpu = 512 + uint64_t(pose.materials.size())*256;
            if (model->HasSkinning()) {
                if (!AddBytes(gpu, uint64_t(model->GetVertexCount())*(sizeof(Model::VertexData)+sizeof(SkinCluster::VertexInfluence))) ||
                    !AddBytes(gpu, uint64_t(pose.joints.size())*sizeof(SkinCluster::PaletteWell)+256) ||
                    !AddBytes(estimatedDescriptors_,4)) return false;
            }
            if (!AddBytes(estimatedGpuBytes_,gpu)) return false;
            Entry entry; entry.entity=subject.entityId; entry.incarnation=subject.incarnation; entry.modelKey=pose.modelKey;
            for (const auto& joint : pose.joints) entry.skeleton.emplace_back(joint.name,joint.parent);
            entry.object=std::make_unique<Object3d>();
            if (!entry.object->TryInitializeReplay(Object3dCommon::GetInstance(),pose)) return false;
            entries_.push_back(std::move(entry));
        }
    }
    if (!lighting_.TryInitializeReplay(dx,srv,lighting)) return false;
    if (!environment.skyboxKey.empty()) {
        skybox_=std::make_unique<Skybox>();
        if (!skybox_->TryInitializeReplay(Object3dCommon::GetInstance(),environment.skyboxKey)) return false;
        skybox_->SetColor(environment.skyboxColor);
        if (!AddBytes(estimatedGpuBytes_,256)) return false;
    }
    for (const auto& value : environment.waters) {
        if (!AddBytes(cpuBytes,sizeof(Water)*2+uint64_t(72)*72*6*20) || !history.FitsScratch(cpuBytes)) return false;
        Water water; water.value=value; water.renderer=std::make_unique<WaterSurfaceRenderer>();
        if (!water.renderer->TryInitializeReplay(dx)) return false;
        waters_.push_back(std::move(water));
        if (!AddBytes(estimatedGpuBytes_,uint64_t(72)*72*6*20+256)) return false;
    }
    if (!PrepareParticles(history, dx, srv, cpuBytes)) return false;
    casters_.reserve(entries_.size());
    if (maxScratch > (std::numeric_limits<uint64_t>::max)()-cpuBytes || !history.FitsScratch(cpuBytes+maxScratch)) return false;
    return BuildConservativeClipBounds(history);
}
bool SceneReplayRenderSystem::ApplyEvaluatedFrame(const SceneReplayFrame& frame, const Camera& camera) {
    if (!prepared_ || cancelled_ || pendingGpuUse_ || !(frame.identity==identity_)) return false;
    frameReady_=false; shadowDrawn_=worldDrawn_=foregroundPending_=false;
    try {
        // 集合不一致は一体も適用する前に拒否。途中Apply失敗でもframeReadyは公開しない。
        for (const auto& subject : frame.subjects)
            if (std::none_of(entries_.begin(),entries_.end(),[&](const Entry& e){return e.Matches(subject);})) return false;
        if (!ApplyParticles(frame)) return false;
        camera_=camera;
        for (auto& entry : entries_) { entry.visible=false; entry.shadow=false; }
        casters_.clear();
        for (const auto& subject : frame.subjects) {
            auto found=std::find_if(entries_.begin(),entries_.end(),[&](const Entry& e){return e.Matches(subject);});
            if (!found->object->ApplyReplayPose(*subject.pose)) return false;
            found->object->UpdateForCamera(&camera_);
            found->visible=subject.visible; found->shadow=subject.castsShadow;
            if (found->shadow) casters_.push_back(found->object.get());
        }
        if (skybox_) { skybox_->SetCamera(&camera_); skybox_->Update(); }
        waterTime_=frame.waterTime;
        gpuReplayDrawSerial_ = frame.captureDrawSerial;
        frameReady_=true;
        return true;
    } catch (const std::bad_alloc&) { return false; } catch (const std::length_error&) { return false; }
}
bool SceneReplayRenderSystem::DrawShadow() {
    if (!frameReady_ || cancelled_ || shadowDrawn_) return false;
    pendingGpuUse_=shadowDrawn_=true;
    lighting_.RenderShadows(casters_);
    return true;
}
bool SceneReplayRenderSystem::DrawWorld(bool deferForeground, const std::optional<SceneReplayParticleWaterPass>& water) {
    if (!frameReady_ || cancelled_ || !shadowDrawn_ || worldDrawn_) return false;
    pendingGpuUse_=worldDrawn_=true;
    if (skybox_) skybox_->Draw();
    Object3dCommon::GetInstance()->SetCommonRenderState();
    lighting_.Bind();
    for (auto& entry : entries_) if (entry.visible) entry.object->Draw();
    foregroundPending_ = deferForeground;
    particleWater_ = deferForeground ? water : std::nullopt;
    if (deferForeground) DrawParticles(true);
    else {
        DrawWater();
        DrawParticles(false);
        DrawGpuReplayParticles();
    }
    return true;
}
void SceneReplayRenderSystem::DrawForeground() {
    if (!frameReady_ || cancelled_ || !worldDrawn_ || !foregroundPending_) return;
    foregroundPending_ = false;
    DrawWater();
    DrawParticles(false);
    DrawGpuReplayParticles();
}
void SceneReplayRenderSystem::DrawWater() {
    if (waterTime_) for (auto& water : waters_)
        water.renderer->DrawAtTime(&camera_,water.value.center,water.value.halfSize,water.value.settings,*waterTime_);
}
void SceneReplayRenderSystem::Cancel() { cancelled_=true; frameReady_=false; }
void SceneReplayRenderSystem::NotifyGpuCompleted() {
    pendingGpuUse_=false;
    if (cancelled_) ReleaseAtSafeBoundary();
}
bool SceneReplayRenderSystem::ReleaseAtSafeBoundary() {
    if (pendingGpuUse_) return false;
    std::vector<Entry>().swap(entries_);
    std::vector<Object3d*>().swap(casters_);
    std::vector<Water>().swap(waters_);
    std::vector<std::unique_ptr<ParticleBatch>>().swap(particleBatches_);
    frameParticles_.reset(); particleLight_.Reset(); particleWater_.reset();
    gpuHistory_.reset(); gpuReplayDrawSerial_ = 0;
    gpuReplayDiagnostic_ = gpuReplayRowWarning_ = nullptr;
    skybox_.reset(); lighting_.Finalize();
    identity_={}; originBasis_={}; originBounds_={}; clipBounds_={}; waterTime_.reset();
    estimatedGpuBytes_=estimatedDescriptors_=0;
    prepared_=frameReady_=shadowDrawn_=worldDrawn_=foregroundPending_=cancelled_=false;
    return true;
}

bool SceneReplayRenderSystem::BuildConservativeClipBounds(const SceneReplayHistorySystem& history) {
    const auto* frames=history.SealedFrames();
    if (!frames) return false;
    auto length=[](const Vector3& v) { return std::hypot(double(v.x),double(v.y),double(v.z)); };
    auto linearNorm=[](const Matrix4x4& m) {
        double sum=0; for(int r=0;r<3;++r) for(int c=0;c<3;++c) sum+=double(m.m[r][c])*m.m[r][c];
        return std::sqrt(sum); // Frobenius normは非一様scale/shearでも上界。
    };
    Object3d::ReplayBounds result;
    for (const auto& entry : entries_) {
        const auto* model=ModelManager::GetInstance()->FindModel(entry.modelKey);
        if (!model) return false;
        double vertexRadius=0;
        for (const auto& v : model->GetVertices()) vertexRadius=(std::max)(vertexRadius,length({v.position.x,v.position.y,v.position.z}));
        double bindRadius=vertexRadius;
        for (const auto& pair : model->GetSkinClusterData()) {
            const auto& m=pair.second.inverseBindPoseMatrix;
            bindRadius=(std::max)(bindRadius,linearNorm(m)*vertexRadius+length({m.m[3][0],m.m[3][1],m.m[3][2]}));
        }
        double weightFactor=1;
        if(model->HasSkinning()) {
            auto skeleton=CreateSkeleton(model->GetRootNode());
            const auto skin = model->GetSkinInfluences(skeleton);
            for(const auto& influence : skin->vertices) {
                double absoluteSum=0;
                for(float weight : influence.weights) absoluteSum+=std::abs(double(weight));
                if(!std::isfinite(absoluteSum)) return false;
                weightFactor=(std::max)(weightFactor,absoluteSum);
            }
        }
        std::vector<double> scales(entry.skeleton.size()), offsets(entry.skeleton.size());
        double worldScale=0;
        Object3d::ReplayBounds centers;
        for (const auto& frame : *frames) for (const auto& subject : frame.subjects) if (entry.Matches(subject)) {
            const auto& pose=*subject.pose;
            worldScale=(std::max)(worldScale,linearNorm(pose.renderWorld));
            Object3d::ReplayBounds center; center.valid=true;
            center.min=center.max={pose.renderWorld.m[3][0],pose.renderWorld.m[3][1],pose.renderWorld.m[3][2]};
            Merge(centers,center);
            for(size_t j=0;j<scales.size();++j) {
                const auto& transform=pose.joints[j].transform;
                scales[j]=(std::max)(scales[j],(std::max)({std::abs(double(transform.scale.x)),std::abs(double(transform.scale.y)),std::abs(double(transform.scale.z))}));
                offsets[j]=(std::max)(offsets[j],length(transform.translate));
            }
        }
        double poseRadius=vertexRadius;
        if(model->HasSkinning()) for(size_t j=0;j<scales.size();++j) {
            const int parent=entry.skeleton[j].second;
            if(parent>=0) {
                if(static_cast<size_t>(parent)>=j) return false;
                offsets[j]=offsets[parent]+scales[parent]*offsets[j];
                scales[j]*=scales[parent];
            }
            poseRadius=(std::max)(poseRadius,offsets[j]+scales[j]*bindRadius);
        }
        // 補間中の回転も球の中に入る。sample AABBの和だけでは回転の途中を覆えない。
        const double radius=poseRadius*worldScale*weightFactor;
        if(!centers.valid || !std::isfinite(radius) || radius>(std::numeric_limits<float>::max)()/4) return false;
        const float r=static_cast<float>(radius);
        centers.min={centers.min.x-r,centers.min.y-r,centers.min.z-r};
        centers.max={centers.max.x+r,centers.max.y+r,centers.max.z+r};
        if (!std::isfinite(centers.min.x) || !std::isfinite(centers.min.y) || !std::isfinite(centers.min.z) ||
            !std::isfinite(centers.max.x) || !std::isfinite(centers.max.y) || !std::isfinite(centers.max.z)) return false;
        Merge(result,centers);
    }
    // WaterSurfaceのGerstner式の最大変位も含める。Skyboxはfullscreenのためclip対象外。
    for (const auto& water : waters_) {
        const auto& v=water.value;
        const float fit=(std::clamp)((std::max)(v.halfSize.x,v.halfSize.z)/8.0f,0.45f,1.6f);
        const float lateral=0.52f*(5.8f+3.1f+1.65f)*(std::max)(fit,0.65f)/(6.0f*3.1415926535f);
        const float height=(0.12f+0.075f+0.045f)*std::abs(v.settings.waveScale)*fit+0.0003f;
        Object3d::ReplayBounds bounds;
        bounds.valid=true;
        bounds.min={v.center.x-v.halfSize.x-lateral,v.center.y+v.halfSize.y-height,v.center.z-v.halfSize.z-lateral};
        bounds.max={v.center.x+v.halfSize.x+lateral,v.center.y+v.halfSize.y+height,v.center.z+v.halfSize.z+lateral};
        if (!std::isfinite(bounds.min.x) || !std::isfinite(bounds.min.y) || !std::isfinite(bounds.min.z) ||
            !std::isfinite(bounds.max.x) || !std::isfinite(bounds.max.y) || !std::isfinite(bounds.max.z)) return false;
        Merge(result,bounds);
    }
    clipBounds_=result;
    return true;
}
