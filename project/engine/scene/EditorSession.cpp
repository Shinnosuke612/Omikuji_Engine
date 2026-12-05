// 役割: 編集用と実行用のSceneDocumentを切り替える処理を実装する。
#include "EditorSession.h"
#include "SceneCatalog.h"
#if defined(DEVELOPMENT)
#include "SceneManager.h"
#endif

#include <algorithm>
#include <utility>

namespace {
	constexpr size_t kMaxUndoSnapshots = 100;
}

bool EditorSession::PrepareVisualReference(SceneDocument& document) {
	// Editで解決した読み取り専用の景色はPlayコピーでも共有する。参照設定の編集時はDocumentが破棄する。
	if (!document.GetVisualReference() || document.GetResolvedVisualBackground()) return true;
	if (!catalog_) {
		lastLoadError_ = "Scene catalog is unavailable for the visual reference.";
		return false;
	}
	return PrepareSceneVisualReference(document, *catalog_, lastLoadError_);
}

bool EditorSession::LoadSceneCandidate(SceneDocument& document, const std::string& path) {
	if (!document.Load(path)) {
		lastLoadError_ = document.GetLastLoadError();
		return false;
	}
	return PrepareVisualReference(document);
}

bool EditorSession::Initialize(
	const std::string& sceneId,
	const std::string& sceneName,
	const std::string& sceneFilePath,
	const SceneCatalog* catalog
) {
	catalog_ = catalog;
	visualReferencePlayError_.clear();
	++editSceneEpoch_;
	editSceneId_ = sceneId;
	editSceneFilePath_ = sceneFilePath;
	runtime_->sceneId.clear();
	runtime_->filePath.clear();
	state_ = EditorPlayState::Edit;
	reloadRequested_ = false;
	deferPlayForProgressiveEdit_ = deferredPlayRequested_ = false;
	editFrameActive_ = false;
	frameStartRevision_ = 0;
	undoStack_.clear();
	redoStack_.clear();
	lastLoadError_.clear();

	if (LoadSceneCandidate(editDocument_, editSceneFilePath_)) {
		menuOrderCache_.Adopt(editDocument_);
		frameStartDocument_ = editDocument_;
		return true;
	}

	editDocument_.Clear(sceneName);
	menuOrderCache_.Adopt(editDocument_);
	frameStartDocument_ = editDocument_;
	return false;
}

bool EditorSession::OpenEditScene(
	const std::string& sceneId,
	const std::string& sceneName,
	const std::string& sceneFilePath,
	bool discardUnsavedChanges
) {
	lastLoadError_.clear();
	if (!IsEditing() || sceneId.empty() || sceneFilePath.empty()) {
		return false;
	}
	if (editDocument_.IsDirty() && !discardUnsavedChanges) {
		return false;
	}

	SceneDocument loadedDocument;
	if (!LoadSceneCandidate(loadedDocument, sceneFilePath)) return false;
	if (loadedDocument.GetSceneName().empty()) {
		loadedDocument.SetSceneName(sceneName);
		loadedDocument.MarkClean();
	}

	++editSceneEpoch_;
	editDocument_ = std::move(loadedDocument);
	editSceneId_ = sceneId;
	editSceneFilePath_ = sceneFilePath;
	menuOrderCache_.Adopt(editDocument_);
	frameStartDocument_ = editDocument_;
	frameStartRevision_ = editDocument_.GetRevision();
	editFrameActive_ = false;
	undoStack_.clear();
	redoStack_.clear();
	reloadRequested_ = true;
	deferPlayForProgressiveEdit_ = deferredPlayRequested_ = false;
	lastLoadError_.clear();
	return true;
}

bool EditorSession::PrepareEditOpen(const std::string& sceneId, const std::string& sceneName,
	const std::string& sceneFilePath, bool discardUnsavedChanges, PreparedEditOpen& out) {
	lastLoadError_.clear();
	if (!IsEditing() || sceneId.empty() || sceneFilePath.empty() ||
		(editDocument_.IsDirty() && !discardUnsavedChanges)) return false;
	PreparedEditOpen prepared;
	if (!LoadSceneCandidate(prepared.document, sceneFilePath)) return false;
	if (prepared.document.GetSceneName().empty()) {
		const bool recovered = prepared.document.IsDirty();
		prepared.document.SetSceneName(sceneName);
		if (!recovered) prepared.document.MarkClean();
	}
	prepared.sceneId = sceneId;
	prepared.filePath = sceneFilePath;
	prepared.menuOrder.Adopt(prepared.document);
	prepared.frameStart = prepared.document;
	out = std::move(prepared);
	return true;
}

void EditorSession::AdoptPreparedEditOpen(PreparedEditOpen&& prepared, bool progressive) noexcept {
	++editSceneEpoch_;
	editDocument_ = std::move(prepared.document);
	editSceneId_.swap(prepared.sceneId);
	editSceneFilePath_.swap(prepared.filePath);
	menuOrderCache_ = std::move(prepared.menuOrder);
	frameStartDocument_ = std::move(prepared.frameStart);
	frameStartRevision_ = editDocument_.GetRevision();
	editFrameActive_ = false;
	undoStack_.clear();
	redoStack_.clear();
	reloadRequested_ = false;
	deferPlayForProgressiveEdit_ = progressive;
	deferredPlayRequested_ = false;
	lastLoadError_.clear();
}

bool EditorSession::LoadRuntimeScene(
	const std::string& sceneId,
	const std::string& sceneFilePath
) {
	if (IsEditing() || sceneId.empty() || sceneFilePath.empty()) {
		return false;
	}

	SceneDocument loadedDocument;
	if (!LoadSceneCandidate(loadedDocument, sceneFilePath)) return false;
	loadedDocument.MarkClean();
	*runtime_->document = std::move(loadedDocument);
	runtime_->sceneId = sceneId;
	runtime_->filePath = sceneFilePath;
	lastLoadError_.clear();
	return true;
}

void EditorSession::ExchangePreparedRuntime(std::unique_ptr<SceneRuntimeDocumentState>& state) noexcept {
	runtime_.swap(state);
	lastLoadError_.clear();
}

void EditorSession::Play() {
	if (state_ != EditorPlayState::Edit) {
		return;
	}
	if (deferPlayForProgressiveEdit_) {
		deferredPlayRequested_ = true;
		return;
	}
	if (!PrepareVisualReference(editDocument_)) {
		visualReferencePlayError_ = lastLoadError_;
		return;
	}
	lastLoadError_.clear();
	visualReferencePlayError_.clear();
#if defined(DEVELOPMENT)
	if (editSceneId_ == "title") SceneManager::MarkTitleEditorPlay();
#endif
	BeginEditFrame();
	menuOrderCache_.Refresh(editDocument_, true);
	EndEditFrame(true);
	*runtime_->document = editDocument_;
	runtime_->document->MarkClean();
	runtime_->sceneId = editSceneId_;
	runtime_->filePath = editSceneFilePath_;
	state_ = EditorPlayState::Playing;
	reloadRequested_ = true;
}

bool EditorSession::ConsumeVisualReferencePlayError(std::string& diagnostic) {
	if (visualReferencePlayError_.empty()) return false;
	diagnostic = std::move(visualReferencePlayError_);
	visualReferencePlayError_.clear();
	return true;
}

void EditorSession::StartDeferredPlay() {
	if (!deferredPlayRequested_) return;
	deferPlayForProgressiveEdit_ = deferredPlayRequested_ = false;
	Play();
	// 参照を直して再度Playするときにも、段階編集の搬送完了を待つ。
	if (IsEditing()) deferPlayForProgressiveEdit_ = true;
}

void EditorSession::Pause() {
	if (state_ == EditorPlayState::Playing) {
		state_ = EditorPlayState::Paused;
	}
}

void EditorSession::Resume() {
	if (state_ == EditorPlayState::Paused) {
		state_ = EditorPlayState::Playing;
	}
}

void EditorSession::Stop() {
	if (state_ == EditorPlayState::Edit) {
		return;
	}
	state_ = EditorPlayState::Edit;
	runtime_->document->Clear();
	runtime_->sceneId.clear();
	runtime_->filePath.clear();
	reloadRequested_ = true;
}

bool EditorSession::Save() {
	if (!IsEditing() || editSceneFilePath_.empty()) {
		return false;
	}
	BeginEditFrame();
	menuOrderCache_.Refresh(editDocument_, true);
	EndEditFrame(true);
	const bool saved = editDocument_.Save(editSceneFilePath_);
	if (saved) {
		menuOrderCache_.Adopt(editDocument_);
		frameStartDocument_ = editDocument_;
		frameStartRevision_ = editDocument_.GetRevision();
		editFrameActive_ = false;
	}
	return saved;
}

void EditorSession::BeginEditFrame() {
	if (!IsEditing() || editFrameActive_) {
		return;
	}
	frameStartDocument_ = editDocument_;
	frameStartRevision_ = editDocument_.GetRevision();
	editFrameActive_ = true;
}

void EditorSession::EndEditFrame(bool commit) {
	if (!editFrameActive_) {
		return;
	}
	if (!IsEditing()) {
		editFrameActive_ = false;
		return;
	}
	// 配置と派生した選択順を同じUndo snapshotへ収める。
	if (editDocument_.GetRevision() != frameStartRevision_) menuOrderCache_.Refresh(editDocument_);
	if (editDocument_.GetRevision() == frameStartRevision_) {
		editFrameActive_ = false;
		return;
	}
	if (!commit) {
		return;
	}
	editFrameActive_ = false;
	PushUndoSnapshot(frameStartDocument_);
	redoStack_.clear();
}

bool EditorSession::Undo() {
	if (!IsEditing() || undoStack_.empty()) {
		return false;
	}
	redoStack_.push_back(editDocument_);
	editDocument_ = undoStack_.back();
	undoStack_.pop_back();
	editDocument_.MarkDirty();
	menuOrderCache_.Adopt(editDocument_);
	frameStartDocument_ = editDocument_;
	frameStartRevision_ = editDocument_.GetRevision();
	editFrameActive_ = false;
	reloadRequested_ = true;
	return true;
}

bool EditorSession::Redo() {
	if (!IsEditing() || redoStack_.empty()) {
		return false;
	}
	undoStack_.push_back(editDocument_);
	editDocument_ = redoStack_.back();
	redoStack_.pop_back();
	editDocument_.MarkDirty();
	menuOrderCache_.Adopt(editDocument_);
	frameStartDocument_ = editDocument_;
	frameStartRevision_ = editDocument_.GetRevision();
	editFrameActive_ = false;
	reloadRequested_ = true;
	return true;
}

SceneDocument& EditorSession::GetActiveDocument() {
	return IsEditing() ? editDocument_ : *runtime_->document;
}

const SceneDocument& EditorSession::GetActiveDocument() const {
	return IsEditing() ? editDocument_ : *runtime_->document;
}

const std::string& EditorSession::GetActiveSceneId() const {
	return IsEditing() ? editSceneId_ : runtime_->sceneId;
}

const std::string& EditorSession::GetActiveSceneFilePath() const {
	return IsEditing() ? editSceneFilePath_ : runtime_->filePath;
}

bool EditorSession::ConsumeReloadRequest() {
	const bool requested = reloadRequested_;
	reloadRequested_ = false;
	return requested;
}

void EditorSession::PushUndoSnapshot(const SceneDocument& snapshot) {
	undoStack_.push_back(snapshot);
	if (undoStack_.size() > kMaxUndoSnapshots) {
		undoStack_.erase(undoStack_.begin());
	}
}
