// 役割: Scene候補の4096² RGBA8 sRGB mipを、mainのDIRECT frame末尾へ記録する。
#pragma once
#include "TextureManager.h"
#include <vector>
#include <string>
class DirectXCommon;

// メインスレッド専用。device を借用し、生成に使う descriptor heap を所有する。
// 前回の DIRECT 記録が GPU で完了してから Prepare を再利用する。
class SceneTextureMipGenerator final {
public:
	static constexpr bool kEnableGpuMips = true; // CPU比較はこの一か所だけfalseにする。
	// 最初の呼び出しでだけ初期化を試みる。以降は初回の成否を返し、diagnostic は更新しない。
	bool Initialize(DirectXCommon& dx, std::string& diagnostic);
	bool IsReady() const noexcept { return ready_; }
	// COPY 完了済みの mip0 と生成先を持つテクスチャを渡す。成功時は view を設定し、
	// GPU 実行完了まで保持する参照を out に渡す。false のときは out を保持する。
	// 参照配列の確保例外は呼び出し側で扱い、CPU 経路へ切り替える。
	bool Prepare(ID3D12Resource& texture, std::vector<Microsoft::WRL::ComPtr<IUnknown>>& out, std::string& diagnostic);
	// Prepare と参照の保持が済んだら、全 mip が COMMON のテクスチャを渡す。
	// 呼び出し側の DIRECT リストに全段の生成と GENERIC_READ への遷移を記録する。提出と完了確認は呼び出し側が行う。
	void Record(ID3D12GraphicsCommandList& list, ID3D12Resource& texture) const noexcept;
private:
	ID3D12Device* device_ = nullptr;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
	UINT increment_ = 0;
	bool attempted_ = false, ready_ = false;
};
