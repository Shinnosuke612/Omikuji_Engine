// 役割: 世代付きの編集操作を直列に処理し、保存前の候補準備と保存後の無割当採用を行う。
#include "TransitionAssetEditorSession.h"

#include <limits>
#include <type_traits>
#include <utility>

namespace SceneTransitionAsset {
namespace {
using Status = TransitionEditorStatus;
constexpr auto CounterMax = std::numeric_limits<std::uint64_t>::max();

bool SameTag(const LoadLinkedEditorOperationTag& a, const LoadLinkedEditorOperationTag& b) noexcept {
    return a.context == b.context && a.sessionEpoch == b.sessionEpoch &&
        a.revision == b.revision && a.operationSerial == b.operationSerial;
}
TransitionEditorResult Result(Status status) noexcept {
    TransitionEditorResult result;
    result.status = status;
    return result;
}
// 保存後のResult返却も含め、標準allocatorでの所有移動に割当を要求しない。
static_assert(std::is_nothrow_move_constructible_v<TransitionEditorOperation>);
static_assert(std::is_nothrow_move_assignable_v<TransitionEditorOperation>);
static_assert(std::is_nothrow_move_constructible_v<TransitionEditorResult>);
static_assert(std::is_nothrow_move_assignable_v<TransitionEditorResult>);
static_assert(std::is_nothrow_default_constructible_v<TransitionEditorResult>);
static_assert(std::is_nothrow_move_constructible_v<LoadLinkedWriteResult>);
static_assert(std::is_nothrow_copy_constructible_v<LoadLinkedDraftPtr>);
static_assert(std::is_nothrow_swappable_v<LoadLinkedDraftPtr>);
static_assert(std::is_nothrow_swappable_v<LoadLinkedDiskSnapshotPtr>);
} // namespace

void TransitionAssetEditorSession::History::Push(LoadLinkedDraftPtr value) noexcept {
    if (count == HistoryLimit) {
        for (std::size_t index = 1; index < count; ++index) {
            values[index - 1] = std::move(values[index]);
        }
        --count;
    }
    values[count++] = std::move(value);
}
LoadLinkedDraftPtr TransitionAssetEditorSession::History::Pop() noexcept {
    return std::move(values[--count]);
}
void TransitionAssetEditorSession::History::Clear() noexcept {
    while (count != 0) values[--count].reset();
}

TransitionAssetEditorSession::TransitionAssetEditorSession(
    EditorAssetContextPtr context, std::uint64_t& hostSessionEpochCounter) noexcept
    : context_(std::move(context)), hostEpochCounter_(hostSessionEpochCounter) {
    if (hostEpochCounter_ != CounterMax) epoch_ = ++hostEpochCounter_;
}

TransitionEditorView TransitionAssetEditorSession::GetView() const noexcept {
    TransitionEditorView view;
    view.context = context_;
    view.sessionEpoch = epoch_;
    view.revision = revision_;
    view.draft = draft_;
    view.baseline = baseline_;
    if (navigation_) view.pending = navigation_->tag;
    view.dirty = draft_ && (!baseline_ || !EqualLoadLinkedSavedValues(*draft_, *baseline_->Value()));
    view.hasPendingEdits = view.dirty || HasInput();
    view.needsSaveRecheck = needsSaveRecheck_;
    return view;
}

Status TransitionAssetEditorSession::Check(
    std::uint64_t epoch, std::uint64_t revision, const TransitionEditorHostState& host) const noexcept {
    if (epoch_ == 0) return Status::CounterExhausted;
    if (!context_ || context_ != host.activeContext ||
        context_->HostEpoch() != host.activeContext->HostEpoch() ||
        epoch != epoch_ || revision != revision_) return Status::Stale;
    if (host.readOnly) return Status::ReadOnly;
    if (executing_ || writeContractFailed_) return Status::Busy;
    return Status::Applied;
}

Status TransitionAssetEditorSession::ObserveInput(
    std::uint64_t epoch, std::uint64_t revision, const TransitionEditorHostState& host,
    TransitionEditorInputState input) noexcept {
    const auto status = Check(epoch, revision, host);
    if (status != Status::Applied) return status;
    if (navigation_ || queued_) return Status::Busy;
    input_ = input;
    return Status::Applied;
}

bool TransitionAssetEditorSession::HasCounterSpace(
    std::uint64_t serials, bool epoch, bool revision) const noexcept {
    return serials <= CounterMax - serial_ &&
        (!epoch || hostEpochCounter_ != CounterMax) && (!revision || revision_ != CounterMax);
}
LoadLinkedEditorOperationTag TransitionAssetEditorSession::MakeTag() noexcept {
    return {context_, epoch_, revision_, ++serial_};
}
bool TransitionAssetEditorSession::HasInput() const noexcept {
    return input_.hasInvalidBuffer || input_.hasActiveTransaction;
}

Status TransitionAssetEditorSession::TryEnqueue(
    std::uint64_t epoch, std::uint64_t revision, const TransitionEditorHostState& host,
    TransitionEditorOperation&& operation, LoadLinkedEditorOperationTag& out) {
    const auto status = Check(epoch, revision, host);
    if (status != Status::Applied) return status;
    if (queued_) return Status::Busy;
    if (operation.valueless_by_exception()) return Status::InvalidInput;
    const auto* response = std::get_if<TransitionEditorResolveNavigation>(&operation);
    if (navigation_) {
        if (!response) return Status::Busy;
        if (!SameTag(response->request, navigation_->tag)) return Status::Stale;
    } else if (response) {
        return Status::Stale;
    }
    if (!HasCounterSpace(1, false, false)) return Status::CounterExhausted;
    const auto tag = MakeTag();
    queued_.emplace(Queued{tag, std::move(operation)});
    out = tag;
    return Status::Applied;
}

TransitionEditorResult TransitionAssetEditorSession::Execute(
    const LoadLinkedEditorOperationTag& tag, const TransitionEditorHostState& host) {
    if (executing_) return Result(Status::Busy);
    if (!queued_ || !SameTag(tag, queued_->tag)) return Result(Status::Stale);
    // 正しい要求はhostが変わって拒否されても消費する。別tagでslotは消さない。
    auto queued = std::move(*queued_);
    queued_.reset();
    const auto status = Check(tag.sessionEpoch, tag.revision, host);
    if (status != Status::Applied) return Result(status);
    executing_ = true;
    TransitionEditorResult result;
    try {
        result = Apply(std::move(queued.operation), tag);
    } catch (...) {
        // 候補や診断の確保に失敗しても、保存済みbaselineや保留候補は残す。
        result.status = Status::Failed;
    }
    executing_ = false;
    return result;
}

bool TransitionAssetEditorSession::PrepareNavigation(
    Navigation& candidate, LoadLinkedDiagnostics& diagnostics) {
    candidate.ready = false;
    if (const auto* create = std::get_if<TransitionEditorNew>(&candidate.operation)) {
        candidate.draft = std::make_shared<const LoadLinkedAsset>(MakeDefaultLoadLinked(create->language));
        candidate.snapshot.reset();
        candidate.ready = true;
        return true;
    }
    if (std::holds_alternative<TransitionEditorClose>(candidate.operation)) {
        candidate.draft.reset();
        candidate.snapshot.reset();
        candidate.ready = true;
        return true;
    }
    const auto* open = std::get_if<TransitionEditorOpen>(&candidate.operation);
    const std::string* path = open ? &open->logicalPath : nullptr;
    if (std::holds_alternative<TransitionEditorReload>(candidate.operation) && baseline_) {
        path = &baseline_->LogicalPath();
    }
    if (!path) return false;
    LoadLinkedDiskSnapshotPtr snapshot;
    if (!TryReadLoadLinkedFile(context_, *path, snapshot, diagnostics)) return false;
    candidate.draft = snapshot->Value();
    candidate.snapshot = std::move(snapshot);
    candidate.ready = true;
    return true;
}

void TransitionAssetEditorSession::AdoptNavigation(Navigation&& candidate) noexcept {
    draft_.swap(candidate.draft);
    baseline_.swap(candidate.snapshot);
    epoch_ = ++hostEpochCounter_;
    undo_.Clear();
    redo_.Clear();
    input_ = {};
    needsSaveRecheck_ = false;
    navigation_.reset();
}

TransitionEditorResult TransitionAssetEditorSession::Navigate(TransitionEditorOperation&& operation) {
    if (!HasCounterSpace(1, true, false)) return Result(Status::CounterExhausted);
    TransitionEditorResult result;
    Navigation candidate{std::move(operation), {}, {}, {}};
    if (!PrepareNavigation(candidate, result.diagnostics)) return result;
    if (GetView().hasPendingEdits) {
        candidate.tag = MakeTag();
        navigation_.emplace(std::move(candidate));
        result.status = Status::AwaitingDecision;
    } else {
        AdoptNavigation(std::move(candidate));
        result.status = Status::Applied;
    }
    return result;
}

TransitionEditorResult TransitionAssetEditorSession::Save(
    const LoadLinkedEditorOperationTag& tag, const std::string* saveAsPath) noexcept {
    if (!draft_ || HasInput()) return Result(Status::InvalidInput);
    if (needsSaveRecheck_ && !saveAsPath) return Result(Status::InvalidInput);
    if (!saveAsPath && !baseline_) return Result(Status::MissingSavePath);
    if (!HasCounterSpace(0, false, true)) return Result(Status::CounterExhausted);
    const auto& path = saveAsPath ? *saveAsPath : baseline_->LogicalPath();
    const LoadLinkedWriteExpectation expectation = saveAsPath
        ? LoadLinkedWriteExpectation{LoadLinkedMustNotExist{}}
        : LoadLinkedWriteExpectation{LoadLinkedMatchSnapshot{baseline_}};
    TransitionEditorResult result;
    result.write.emplace(WriteLoadLinkedFile(context_, path, *draft_, expectation));
    auto& write = *result.write;
    if (write.status != LoadLinkedWriteStatus::Written) {
        if (write.status == LoadLinkedWriteStatus::Indeterminate) needsSaveRecheck_ = true;
        return result;
    }
    // ここからは所有交換とscalar更新のみ。codecが検証したtargetを再解決しない。
    if (tag.context != context_ || tag.sessionEpoch != epoch_ || tag.revision != revision_ ||
        !write.snapshot || write.snapshot->Context() != context_ || !write.snapshot->Value()) {
        quarantinedWrite_ = write.snapshot;
        writeContractFailed_ = true;
        needsSaveRecheck_ = true;
        result.status = Status::InternalFailure;
        return result;
    }
    auto nextDraft = write.snapshot->Value();
    auto nextBaseline = write.snapshot;
    draft_.swap(nextDraft);
    baseline_.swap(nextBaseline);
    ++revision_;
    needsSaveRecheck_ = false;
    result.status = Status::Applied;
    return result;
}

TransitionEditorResult TransitionAssetEditorSession::Resolve(TransitionEditorResolveNavigation& response) {
    if (!navigation_ || !SameTag(response.request, navigation_->tag)) return Result(Status::Stale);
    using Choice = TransitionEditorNavigationChoice;
    if (response.choice == Choice::Cancel) {
        navigation_.reset();
        return Result(Status::Applied);
    }
    // 消費後に再提示できるserialと、続行時のepochをIOより先に確保する。
    if (!HasCounterSpace(1, true, response.choice == Choice::Save)) {
        return Result(Status::CounterExhausted);
    }
    navigation_->tag = MakeTag();
    if (response.choice == Choice::Save) {
        auto result = Save(response.request, response.saveAsPath ? &*response.saveAsPath : nullptr);
        // Write成功は取り消さない。以後の候補失敗でもこのbaseline/revisionを維持する。
        navigation_->tag.revision = revision_;
        if (result.status != Status::Applied) return result;
        if (std::holds_alternative<TransitionEditorReload>(navigation_->operation)) {
            navigation_->snapshot = baseline_;
            navigation_->draft = draft_;
            navigation_->ready = true;
        } else if (std::holds_alternative<TransitionEditorOpen>(navigation_->operation)) {
            LoadLinkedDiagnostics diagnostics;
            try {
                if (!PrepareNavigation(*navigation_, diagnostics)) {
                    result.status = Status::Failed;
                    result.diagnostics = std::move(diagnostics);
                    return result;
                }
            } catch (...) {
                result.status = Status::Failed;
                return result;
            }
        }
        auto candidate = std::move(*navigation_);
        AdoptNavigation(std::move(candidate));
        return result;
    }
    if (response.choice == Choice::Retry) {
        TransitionEditorResult result;
        navigation_->ready = false;
        Navigation candidate{navigation_->operation, {}, {}, navigation_->tag};
        if (!PrepareNavigation(candidate, result.diagnostics)) return result;
        navigation_ = std::move(candidate);
        result.status = Status::AwaitingDecision;
        return result;
    }
    if (response.choice != Choice::Discard) return Result(Status::InvalidInput);
    if (!navigation_->ready) {
        TransitionEditorResult result;
        if (!PrepareNavigation(*navigation_, result.diagnostics)) return result;
    }
    auto candidate = std::move(*navigation_);
    AdoptNavigation(std::move(candidate));
    return Result(Status::Applied);
}

TransitionEditorResult TransitionAssetEditorSession::Apply(
    TransitionEditorOperation&& operation, const LoadLinkedEditorOperationTag& tag) {
    if (auto* response = std::get_if<TransitionEditorResolveNavigation>(&operation)) {
        return Resolve(*response);
    }
    if (auto* edit = std::get_if<TransitionEditorCommitEdit>(&operation)) {
        if (!draft_) return Result(Status::InvalidInput);
        if (EqualLoadLinkedSavedValues(*draft_, edit->candidate)) {
            return Result(Status::NoChange);
        }
        if (!HasCounterSpace(0, false, true)) return Result(Status::CounterExhausted);
        auto candidate = std::make_shared<const LoadLinkedAsset>(std::move(edit->candidate));
        undo_.Push(draft_);
        draft_ = std::move(candidate);
        redo_.Clear();
        ++revision_;
        return Result(Status::Applied);
    }
    if (std::holds_alternative<TransitionEditorCancelEdit>(operation)) {
        // Panelが取消後の集約状態をObserveInputで渡す。他widgetの入力は消さない。
        return Result(Status::Applied);
    }
    const bool undo = std::holds_alternative<TransitionEditorUndo>(operation);
    if (undo || std::holds_alternative<TransitionEditorRedo>(operation)) {
        if (!draft_ || HasInput()) return Result(Status::InvalidInput);
        auto& source = undo ? undo_ : redo_;
        auto& destination = undo ? redo_ : undo_;
        if (source.count == 0) return Result(Status::NoChange);
        if (!HasCounterSpace(0, false, true)) return Result(Status::CounterExhausted);
        destination.Push(draft_);
        draft_ = source.Pop();
        ++revision_;
        return Result(Status::Applied);
    }
    if (std::holds_alternative<TransitionEditorSave>(operation)) return Save(tag, nullptr);
    if (const auto* save = std::get_if<TransitionEditorSaveAs>(&operation)) {
        return Save(tag, &save->logicalPath);
    }
    return Navigate(std::move(operation));
}
} // namespace SceneTransitionAsset
