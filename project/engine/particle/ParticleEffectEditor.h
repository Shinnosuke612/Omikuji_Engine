// 役割: パーティクルエフェクトJSONを編集するImGui UIを定義する。
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

#include "../base/EditorLocalization.h"
#include "ParticleEffectResource.h"

// Projectの既存素材一件を編集する。Scene/Prefabとプレビュー資源は所有しない。
class ParticleEffectEditSession {
public:
	enum class Result { Ok, InvalidAsset, InvalidSettings, Dirty, DiskChanged, WriteFailed };
	using ExtendedDraft = std::variant<std::monostate, WeaponTrailEffectDesc, RaymarchVolumeEffectDesc>;

	// 読み込み成功時だけ以前の下書きを解放する。破棄は確認を通過した呼び出しに限る。
	Result Open(const std::string& filePath, bool discardUnsaved = false);
	Result Save();
	void Close();

	bool IsOpen() const { return !filePath_.empty(); }
	bool IsDirty() const { return dirty_; }
	const std::string& GetFilePath() const { return filePath_; }
	ParticleEffectDesc& GetDraft() { return draft_; }
	const ParticleEffectDesc& GetDraft() const { return draft_; }
	void MarkDirty() { dirty_ = true; }
	bool IsExtended() const { return extendedDraft_.index() != 0; }
	const ExtendedDraft& GetExtendedDraft() const { return extendedDraft_; }
	void SetExtendedDraft(ExtendedDraft draft);
	bool UndoExtended();
	bool RedoExtended();

private:
	std::string filePath_;
	std::string resolvedFilePath_;
	std::string diskBytes_;
	std::string extendedSavePath_;
	std::string extendedSavedBytes_;
	ParticleEffectDesc draft_;
	ExtendedDraft extendedDraft_;
	std::vector<ExtendedDraft> undo_;
	std::vector<ExtendedDraft> redo_;
	bool dirty_ = false;
};

// Gameの専用プレビューへ渡す値コピー。Scene・GPU資源を参照しない。
struct ExtendedParticleEditPreviewRequest {
	ParticleEffectEditSession::ExtendedDraft draft;
	std::uint64_t sessionId = 0, revision = 0, resetSerial = 0, emitSerial = 0;
	std::uint32_t width = 0, height = 0;
	float yaw = 0.0f, pitch = 0.0f, zoom = 1.0f;
	bool showGrid = true, showReferenceCube = true;
};

class ParticleEffectEditor {
public:
	void Initialize(const ParticleEffectDesc& effect);
	// 下書きの入力だけを描き、値が変わった時にtrueを返す。Preview/保存は呼出側で行う。
	bool DrawImGui(ParticleEffectDesc& effect, EditorLanguage language);

private:
	void RefreshTextureFiles();

	char name_[128] = {};
	char textureFilePath_[260] = {};
	std::vector<std::string> textureFilePaths_;
};

// タブはEditorが所有する。Gameには下書きとプレビュー要求の値だけを渡す。
class ParticleEffectWorkspace {
public:
	// 素材のパスとは別に、専用タブを閉じた時に戻すProject選択（未選択も含む）を受け取る。
	struct Origin {
		std::string projectFolder;
		std::string projectFile;
		bool prefab = false;
		std::string documentKey;
		std::uint64_t generation = 0;
		std::uint64_t entity = 0, selectionAnchor = 0;
		std::unordered_set<std::uint64_t> sceneSelection;
	};
	void RequestOpen(const std::string& path, Origin origin);
	void Draw(EditorLanguage language, bool editing, std::uint32_t dockId);
	std::optional<Origin> TakeReturn();
	bool HasInputFocus() const { return inputFocused_; }

	bool GetPreviewRequest(ParticleEditPreviewRequest& request, bool editing) const;
	bool GetExtendedPreviewRequest(ExtendedParticleEditPreviewRequest& request, bool editing) const;
	// 同じ素材パスの未保存候補のみ借用。呼出側は現在フレームの描画要求へ値コピーする。
	const WeaponTrailEffectDesc* FindUnsavedWeaponTrail(std::string_view path) const;
	void SetPreviewResult(const ParticleEditPreviewResult& result);

private:
	using Result = ParticleEffectEditSession::Result;
	void FinishNavigation(bool discard);
	bool Save();

	ParticleEffectEditSession session_;
	ParticleEffectEditor fields_;
	std::optional<std::string> navigation_; // 空パスは閉じる要求。
	Origin origin_;
	bool returnPending_ = false;
	bool focusPending_ = false;
	bool dockPending_ = false;
	bool confirmPending_ = false;
	bool warningPending_ = false;
	bool inputFocused_ = false;
	bool saved_ = false;
	Result issue_ = Result::Ok;
	std::uint64_t sessionId_ = 0;
	std::uint64_t revision_ = 0;
	std::uint64_t resetSerial_ = 0;
	std::uint64_t emitSerial_ = 0;
	std::uint32_t width_ = 0;
	std::uint32_t height_ = 0;
	float yaw_ = 0.65f;
	float pitch_ = 0.25f;
	float zoom_ = 1.0f;
	float previewHeightRatio_ = 0.70f;
	bool showGrid_ = true;
	bool showReferenceCube_ = true;
	int requestFrame_ = -1;
	int resultFrame_ = -1;
	std::uint64_t pendingApplyRevision_ = 0;
	bool previewApplyRejected_ = false;
	ParticleEditPreviewResult previewResult_;
};
