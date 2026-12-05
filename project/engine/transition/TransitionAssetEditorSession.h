// 役割: ロードAssetのCPU編集値、Undo、未保存navigationと保存結果の採用を管理する。
#pragma once

#include "SceneTransitionAsset.h"
#include <array>
#include <optional>

namespace SceneTransitionAsset {
using LoadLinkedDraftPtr = std::shared_ptr<const LoadLinkedAsset>;

struct LoadLinkedEditorOperationTag {
    EditorAssetContextPtr context;
    std::uint64_t sessionEpoch = 0;
    std::uint64_t revision = 0;
    std::uint64_t operationSerial = 0;
};
struct TransitionEditorInputState {
    bool hasInvalidBuffer = false;
    bool hasActiveTransaction = false;
};
struct TransitionEditorHostState {
    EditorAssetContextPtr activeContext;
    bool readOnly = true; // hostがPlay/Paused、context失効、guard中を反映する。
};
struct TransitionEditorNew { LoadLinkedDefaultLanguage language; };
struct TransitionEditorOpen { std::string logicalPath; };
struct TransitionEditorCommitEdit { LoadLinkedAsset candidate; };
struct TransitionEditorCancelEdit {};
struct TransitionEditorUndo {};
struct TransitionEditorRedo {};
struct TransitionEditorSave {};
struct TransitionEditorSaveAs { std::string logicalPath; };
struct TransitionEditorReload {};
struct TransitionEditorClose {};
enum class TransitionEditorNavigationChoice { Save, Discard, Cancel, Retry };
struct TransitionEditorResolveNavigation {
    LoadLinkedEditorOperationTag request;
    TransitionEditorNavigationChoice choice;
    std::optional<std::string> saveAsPath;
};
using TransitionEditorOperation = std::variant<
    TransitionEditorNew, TransitionEditorOpen, TransitionEditorCommitEdit,
    TransitionEditorCancelEdit, TransitionEditorUndo, TransitionEditorRedo,
    TransitionEditorSave, TransitionEditorSaveAs, TransitionEditorReload,
    TransitionEditorClose, TransitionEditorResolveNavigation>;

// shared_ptrは値を所有し、Panelが保持してもSessionの変更で参照先は書き換わらない。
struct TransitionEditorView {
    EditorAssetContextPtr context;
    std::uint64_t sessionEpoch = 0, revision = 0;
    LoadLinkedDraftPtr draft;
    LoadLinkedDiskSnapshotPtr baseline;
    std::optional<LoadLinkedEditorOperationTag> pending;
    bool dirty = false;
    bool hasPendingEdits = false;
    bool needsSaveRecheck = false;
};
enum class TransitionEditorStatus {
    Applied, NoChange, AwaitingDecision, Stale, ReadOnly, Busy,
    InvalidInput, MissingSavePath, CounterExhausted, Failed, InternalFailure
};
struct TransitionEditorResult {
    TransitionEditorStatus status = TransitionEditorStatus::Failed;
    LoadLinkedDiagnostics diagnostics;
    std::optional<LoadLinkedWriteResult> write;
};

// main専用。host counterは全Sessionより長寿命で、再作成やProject再接続でも戻さない。
// hostは安全なUpdateで操作を実行し、同期IO中のProject/Play変更と再入を禁止する。
class TransitionAssetEditorSession final {
public:
    TransitionAssetEditorSession(
        EditorAssetContextPtr, std::uint64_t& hostSessionEpochCounter) noexcept;
    TransitionAssetEditorSession(const TransitionAssetEditorSession&) = delete;
    TransitionAssetEditorSession& operator=(const TransitionAssetEditorSession&) = delete;

    TransitionEditorView GetView() const noexcept;
    // Panel所有の全buffer/transactionの集約状態。確定/取消後も集約し直して伝える。
    // Sessionは他widgetの入力を推測で消さず、非表示中も最後の状態を保持する。
    // Play開始で暗黙に確定/取消せず、readOnly時は最後の状態を維持する。
    TransitionEditorStatus ObserveInput(
        std::uint64_t sessionEpoch, std::uint64_t revision,
        const TransitionEditorHostState&, TransitionEditorInputState) noexcept;
    // IOなし。一件のslotへ移す。拒否時はslot/outを保持する。
    // 候補/variantの移動は無割当。成功時に発行したtagでExecuteを呼ぶ。
    TransitionEditorStatus TryEnqueue(
        std::uint64_t sessionEpoch, std::uint64_t revision,
        const TransitionEditorHostState&, TransitionEditorOperation&&,
        LoadLinkedEditorOperationTag& out);
    // 正しいtagは一度だけ消費。受付後のhost変化も拒否する。
    // Read/候補確保の例外はFailedとして旧編集を保持。Writeの詳細結果も返す。
    TransitionEditorResult Execute(
        const LoadLinkedEditorOperationTag&, const TransitionEditorHostState&);

private:
    static constexpr std::size_t HistoryLimit = 32;
    struct History {
        std::array<LoadLinkedDraftPtr, HistoryLimit> values{};
        std::size_t count = 0;
        void Push(LoadLinkedDraftPtr) noexcept;
        LoadLinkedDraftPtr Pop() noexcept;
        void Clear() noexcept;
    };
    struct Queued {
        LoadLinkedEditorOperationTag tag;
        TransitionEditorOperation operation;
    };
    struct Navigation {
        TransitionEditorOperation operation;
        LoadLinkedDraftPtr draft;
        LoadLinkedDiskSnapshotPtr snapshot;
        LoadLinkedEditorOperationTag tag;
        bool ready = false;
    };

    TransitionEditorStatus Check(
        std::uint64_t epoch, std::uint64_t revision,
        const TransitionEditorHostState&) const noexcept;
    LoadLinkedEditorOperationTag MakeTag() noexcept;
    bool HasInput() const noexcept;
    bool HasCounterSpace(std::uint64_t serials, bool epoch, bool revision) const noexcept;
    bool PrepareNavigation(Navigation&, LoadLinkedDiagnostics&);
    void AdoptNavigation(Navigation&&) noexcept;
    TransitionEditorResult Navigate(TransitionEditorOperation&&);
    TransitionEditorResult Resolve(TransitionEditorResolveNavigation&);
    TransitionEditorResult Save(
        const LoadLinkedEditorOperationTag&, const std::string* saveAsPath) noexcept;
    TransitionEditorResult Apply(
        TransitionEditorOperation&&, const LoadLinkedEditorOperationTag&);

    EditorAssetContextPtr context_;
    std::uint64_t& hostEpochCounter_;
    std::uint64_t epoch_ = 0, revision_ = 0, serial_ = 0;
    LoadLinkedDraftPtr draft_;
    LoadLinkedDiskSnapshotPtr baseline_;
    History undo_, redo_;
    TransitionEditorInputState input_;
    std::optional<Queued> queued_;
    std::optional<Navigation> navigation_;
    LoadLinkedDiskSnapshotPtr quarantinedWrite_;
    bool executing_ = false;
    bool needsSaveRecheck_ = false;
    bool writeContractFailed_ = false;
};
} // namespace SceneTransitionAsset
