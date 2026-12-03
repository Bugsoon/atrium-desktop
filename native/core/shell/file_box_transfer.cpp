// Safe file box transfers, atomic cross-volume moves, recycle, desktop return, and exit stash/restore.

#include "shell/file_box_fs.h"

#include "win32_path.h"

#include <objbase.h>
#include <shellapi.h>
#include <sherrors.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/base.h>

#include <atomic>
#include <unordered_map>
#include <unordered_set>

namespace atrium {

struct ShellMoveRecord {
    std::wstring src;
    std::wstring targetPath;
    bool isDir = false;
};

struct ShellNotifyEvent {
    LONG eventId = 0;
    UINT flags = 0;
    std::wstring item1;
    std::wstring item2;
};

// Coalesce fast-move shell notifications into buffered per-item events with one trailing non-blocking flush.
// Per-item SHCNF_FLUSHNOWAIT storms and trailing SHCNE_UPDATEDIR resets interrupt Explorer's async IconHandler
// extraction on Desktop shortcuts, leaving cold .url/.lnk icons stuck on class-default placeholders.
std::vector<ShellNotifyEvent> PlanShellMoveNotifications(const std::vector<ShellMoveRecord>& moves)
{
    std::vector<ShellNotifyEvent> events;
    events.reserve(moves.size() * 2 + 1);
    for (const ShellMoveRecord& move : moves) {
        if (move.src.empty() || move.targetPath.empty())
            continue;
        if (IsSamePath(ParentDirOfPath(move.src), ParentDirOfPath(move.targetPath))) {
            events.push_back(ShellNotifyEvent{move.isDir ? SHCNE_RENAMEFOLDER : SHCNE_RENAMEITEM, SHCNF_PATHW, move.src, move.targetPath});
            continue;
        }
        events.push_back(ShellNotifyEvent{move.isDir ? SHCNE_RMDIR : SHCNE_DELETE, SHCNF_PATHW, move.src, {}});
        events.push_back(ShellNotifyEvent{move.isDir ? SHCNE_MKDIR : SHCNE_CREATE, SHCNF_PATHW, move.targetPath, {}});
    }
    if (!events.empty())
        events.push_back(ShellNotifyEvent{0, SHCNF_FLUSHNOWAIT, {}, {}});
    return events;
}

bool IsDesktopDirectoryPath(std::wstring_view dir, std::wstring_view userDesktop, std::wstring_view publicDesktop)
{
    if (dir.empty())
        return false;
    return (!userDesktop.empty() && IsSamePath(dir, userDesktop)) || (!publicDesktop.empty() && IsSamePath(dir, publicDesktop));
}

bool ShouldPreferShellMove(std::wstring_view srcPath, std::wstring_view destDir, std::wstring_view userDesktop, std::wstring_view publicDesktop)
{
    if (IsDesktopDirectoryPath(destDir, userDesktop, publicDesktop))
        return true;
    return !srcPath.empty() && IsDesktopDirectoryPath(ParentDirOfPath(srcPath), userDesktop, publicDesktop);
}

namespace {

bool PathExists(const std::wstring& path) { return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring JoinPath(const std::wstring& dir, const std::wstring& child)
{
    if (dir.empty())
        return child;
    if (dir.back() == L'\\' || dir.back() == L'/')
        return dir + child;
    return dir + L"\\" + child;
}

bool IsSharingLockError(DWORD err) { return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION; }

bool IsAccessDeniedError(DWORD err) { return err == ERROR_ACCESS_DENIED || err == ERROR_PRIVILEGE_NOT_HELD; }

bool CanDeletePath(const std::wstring& path, DWORD& outError)
{
    outError = ERROR_SUCCESS;
    HANDLE h = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    outError = GetLastError();
    return false;
}

DWORD CALLBACK AtomicCopyProgress(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID data)
{
    const auto* cancel = static_cast<const std::atomic<bool>*>(data);
    return (cancel && cancel->load(std::memory_order_relaxed)) ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

bool VerifyAndFlushFile(const std::wstring& path, uint64_t expectedBytes, DWORD& outError)
{
    outError = ERROR_SUCCESS;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        outError = GetLastError();
        return false;
    }
    LARGE_INTEGER actualSize{};
    const bool sizeOk = GetFileSizeEx(h, &actualSize) != FALSE && uint64_t(actualSize.QuadPart) == expectedBytes;
    const bool flushOk = sizeOk && FlushFileBuffers(h) != FALSE;
    if (!flushOk)
        outError = sizeOk ? GetLastError() : ERROR_INVALID_DATA;
    CloseHandle(h);
    return flushOk;
}

bool DeleteSourceFileSafe(const std::wstring& src, DWORD origAttrs, DWORD& outError)
{
    outError = ERROR_SUCCESS;
    if (DeleteFileW(src.c_str()) != FALSE)
        return true;
    outError = GetLastError();
    if (IsAccessDeniedError(outError) && (origAttrs & FILE_ATTRIBUTE_READONLY) != 0) {
        const DWORD cleared = origAttrs & ~FILE_ATTRIBUTE_READONLY;
        if (SetFileAttributesW(src.c_str(), cleared != 0 ? cleared : FILE_ATTRIBUTE_NORMAL) != FALSE) {
            if (DeleteFileW(src.c_str()) != FALSE)
                return true;
            outError = GetLastError();
            SetFileAttributesW(src.c_str(), origAttrs);
        }
    }
    return false;
}

struct ScopedComApt {
    HRESULT hr = E_FAIL;
    explicit ScopedComApt() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ScopedComApt(const ScopedComApt&) = delete;
    ScopedComApt& operator=(const ScopedComApt&) = delete;
    ~ScopedComApt()
    {
        if (SUCCEEDED(hr))
            CoUninitialize();
    }
};

enum class ShellOpKind { InteractiveTransfer, BackgroundMove, Recycle };

winrt::com_ptr<IFileOperation> CreateShellFileOperation(ShellOpKind kind)
{
    winrt::com_ptr<IFileOperation> op;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(op.put()))))
        return {};
    DWORD flags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOFX_NOMINIMIZEBOX;
    if (kind == ShellOpKind::Recycle) {
        flags |= FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE;
    } else {
        flags |= FOF_NOCONFIRMMKDIR | FOF_RENAMEONCOLLISION;
        if (kind == ShellOpKind::InteractiveTransfer)
            flags |= FOF_ALLOWUNDO;
    }
    if (FAILED(op->SetOperationFlags(flags)))
        return {};
    return op;
}

class TransferProgressSink : public winrt::implements<TransferProgressSink, IFileOperationProgressSink> {
public:
    TransferProgressSink(const std::atomic<bool>* cancel, std::unordered_map<std::wstring, std::wstring>* actualDests = nullptr) noexcept
        : cancel_(cancel), actualDests_(actualDests) {}

    HRESULT __stdcall StartOperations() override { return CheckCancel(); }
    HRESULT __stdcall FinishOperations(HRESULT) override { return S_OK; }
    HRESULT __stdcall PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return CheckCancel(); }
    HRESULT __stdcall PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT __stdcall PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return CheckCancel(); }
    HRESULT __stdcall PostMoveItem(DWORD, IShellItem* src, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* dst) override { return RecordCreated(src, hr, dst); }
    HRESULT __stdcall PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return CheckCancel(); }
    HRESULT __stdcall PostCopyItem(DWORD, IShellItem* src, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* dst) override { return RecordCreated(src, hr, dst); }
    HRESULT __stdcall PreDeleteItem(DWORD, IShellItem*) override { return CheckCancel(); }
    HRESULT __stdcall PostDeleteItem(DWORD, IShellItem*, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT __stdcall PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return CheckCancel(); }
    HRESULT __stdcall PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT __stdcall UpdateProgress(UINT, UINT) override { return CheckCancel(); }
    HRESULT __stdcall ResetTimer() override { return S_OK; }
    HRESULT __stdcall PauseTimer() override { return S_OK; }
    HRESULT __stdcall ResumeTimer() override { return S_OK; }

private:
    HRESULT CheckCancel() const noexcept { return (cancel_ && cancel_->load(std::memory_order_relaxed)) ? COPYENGINE_E_USER_CANCELLED : S_OK; }

    HRESULT RecordCreated(IShellItem* psiItem, HRESULT hrOp, IShellItem* psiNewlyCreated)
    {
        if (!actualDests_ || FAILED(hrOp) || !psiItem || !psiNewlyCreated)
            return S_OK;
        PWSTR srcRaw = nullptr, dstRaw = nullptr;
        if (SUCCEEDED(psiItem->GetDisplayName(SIGDN_FILESYSPATH, &srcRaw)) && srcRaw &&
            SUCCEEDED(psiNewlyCreated->GetDisplayName(SIGDN_FILESYSPATH, &dstRaw)) && dstRaw) {
            (*actualDests_)[NormalizePathCompare(srcRaw)] = NormalizeBoxFolderPath(dstRaw);
        }
        CoTaskMemFree(srcRaw);
        CoTaskMemFree(dstRaw);
        return S_OK;
    }

    const std::atomic<bool>* cancel_ = nullptr;
    std::unordered_map<std::wstring, std::wstring>* actualDests_ = nullptr;
};

void FlushShellMoveNotifications(const std::vector<ShellMoveRecord>& moves)
{
    const std::vector<ShellNotifyEvent> events = PlanShellMoveNotifications(moves);
    for (const ShellNotifyEvent& ev : events) {
        const wchar_t* item1 = ev.item1.empty() ? nullptr : ev.item1.c_str();
        const wchar_t* item2 = ev.item2.empty() ? nullptr : ev.item2.c_str();
        SHChangeNotify(ev.eventId, ev.flags, item1, item2);
    }
}

enum class FastMoveOutcome { Moved, FallbackShell, Locked, AccessDenied, Cancelled };

FastMoveOutcome TryFastMove(const std::wstring& src, const std::wstring& targetPath, DWORD srcAttrs, const std::atomic<bool>* cancel,
                            std::vector<ShellMoveRecord>& movedOut)
{
    if (cancel && cancel->load(std::memory_order_relaxed))
        return FastMoveOutcome::Cancelled;
    const bool isDir = (srcAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (MoveFileExW(src.c_str(), targetPath.c_str(), 0) != FALSE) {
        movedOut.push_back(ShellMoveRecord{src, targetPath, isDir});
        return FastMoveOutcome::Moved;
    }
    const DWORD err = GetLastError();
    if (IsSharingLockError(err))
        return FastMoveOutcome::Locked;
    if (IsAccessDeniedError(err))
        return FastMoveOutcome::AccessDenied;
    if (err == ERROR_NOT_SAME_DEVICE && !isDir && (srcAttrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        DWORD crossErr = ERROR_SUCCESS;
        if (SafeAtomicCrossVolumeMoveFile(src, targetPath, cancel, &crossErr)) {
            movedOut.push_back(ShellMoveRecord{src, targetPath, false});
            return FastMoveOutcome::Moved;
        }
        if (crossErr == ERROR_REQUEST_ABORTED || (cancel && cancel->load(std::memory_order_relaxed)))
            return FastMoveOutcome::Cancelled;
        if (IsSharingLockError(crossErr))
            return FastMoveOutcome::Locked;
        if (IsAccessDeniedError(crossErr))
            return FastMoveOutcome::AccessDenied;
    }
    return FastMoveOutcome::FallbackShell;
}

bool ResolveBoxAndDesktop(const std::wstring& folder, const std::wstring& desktopOverride, std::wstring& cleanFolder, std::wstring& desktop)
{
    cleanFolder = NormalizeBoxFolderPath(folder);
    desktop = desktopOverride.empty() ? UserDesktopDir() : NormalizeBoxFolderPath(desktopOverride);
    return !cleanFolder.empty() && !desktop.empty() && !IsSamePath(cleanFolder, desktop);
}

struct PendingShellOp {
    std::wstring src;
    std::wstring targetPath;
    std::wstring targetName;
    std::wstring finalPath;
    DWORD srcAttrs = INVALID_FILE_ATTRIBUTES;
    bool copy = false;
    bool publicDesktopCopy = false;
    bool allowFastFallback = false;
    bool moved = false;
};

struct TransferContext {
    std::wstring cleanDest;
    std::wstring userDesktop;
    std::wstring publicDesktop;
    ShellOpKind shellOpKind = ShellOpKind::InteractiveTransfer;
    bool forceShellInitFail = false;
    std::vector<PendingShellOp> shellBatch;
    std::vector<std::wstring> reserved;
    std::unordered_set<std::wstring> seenSources;
    std::vector<ShellMoveRecord> fastMoves;
};

void RecordFastMoveFailure(FastMoveOutcome outcome, BoxTransferResult& result, bool* aborted = nullptr)
{
    ++result.failed;
    if (outcome == FastMoveOutcome::Locked)
        ++result.lockedFailed;
    else if (outcome == FastMoveOutcome::AccessDenied)
        ++result.accessDeniedFailed;
    else if (outcome == FastMoveOutcome::Cancelled && aborted)
        *aborted = true;
}

bool PrecheckShellMoveAccess(const std::wstring& src, BoxTransferResult& result)
{
    DWORD probeErr = ERROR_SUCCESS;
    if (CanDeletePath(src, probeErr))
        return true;
    if (IsSharingLockError(probeErr)) {
        RecordFastMoveFailure(FastMoveOutcome::Locked, result);
        return false;
    }
    if (IsAccessDeniedError(probeErr)) {
        RecordFastMoveFailure(FastMoveOutcome::AccessDenied, result);
        return false;
    }
    return true;
}

void ProcessTransferSource(const std::wstring& rawSrc, bool copy, const std::atomic<bool>* cancel, TransferContext& ctx, BoxTransferResult& result,
                           bool& aborted)
{
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        RecordFastMoveFailure(FastMoveOutcome::Cancelled, result, &aborted);
        return;
    }
    const std::wstring src = NormalizeBoxFolderPath(rawSrc);
    if (src.empty() || !PathExists(src)) {
        ++result.failed;
        return;
    }
    if (!ctx.seenSources.insert(NormalizePathCompare(src)).second)
        return;
    const DWORD srcAttrs = GetFileAttributesW(src.c_str());
    if (srcAttrs != INVALID_FILE_ATTRIBUTES && (srcAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0 && IsSubPathOrEqual(ctx.cleanDest, src)) {
        ++result.failed;
        return;
    }

    bool itemCopy = copy;
    bool publicDesktopCopy = false;
    if (!itemCopy && !ctx.publicDesktop.empty() && IsSubPathOrEqual(src, ctx.publicDesktop)) {
        DWORD delErr = ERROR_SUCCESS;
        if (!CanDeletePath(src, delErr) && IsAccessDeniedError(delErr)) {
            itemCopy = true;
            publicDesktopCopy = true;
        }
    }
    if (!itemCopy && IsSamePath(ParentDirOfPath(src), ctx.cleanDest))
        return;

    const std::wstring targetPath = UniqueChildPath(ctx.cleanDest, FileNameOfPath(src), &ctx.reserved);
    if (targetPath.empty()) {
        ++result.failed;
        return;
    }

    const bool preferShell = !itemCopy && ShouldPreferShellMove(src, ctx.cleanDest, ctx.userDesktop, ctx.publicDesktop);
    if (!itemCopy && !preferShell) {
        const FastMoveOutcome outcome = TryFastMove(src, targetPath, srcAttrs, cancel, ctx.fastMoves);
        if (outcome == FastMoveOutcome::Moved) {
            ctx.reserved.push_back(targetPath);
            result.destPaths.push_back(targetPath);
            ++result.succeeded;
            return;
        }
        if (outcome != FastMoveOutcome::FallbackShell) {
            RecordFastMoveFailure(outcome, result, &aborted);
            return;
        }
    } else if (preferShell && !PrecheckShellMoveAccess(src, result)) {
        return;
    }

    ctx.reserved.push_back(targetPath);
    ctx.shellBatch.push_back(PendingShellOp{src, targetPath, FileNameOfPath(targetPath), {}, srcAttrs, itemCopy, publicDesktopCopy, preferShell, false});
}

void RunFastMoveFallback(PendingShellOp& item, const std::atomic<bool>* cancel, std::vector<ShellMoveRecord>& fastMoves, BoxTransferResult& result)
{
    if (!item.allowFastFallback || item.copy) {
        ++result.failed;
        return;
    }
    const FastMoveOutcome outcome = TryFastMove(item.src, item.targetPath, item.srcAttrs, cancel, fastMoves);
    if (outcome == FastMoveOutcome::Moved) {
        item.finalPath = item.targetPath;
        item.moved = true;
        result.destPaths.push_back(item.targetPath);
        ++result.succeeded;
        return;
    }
    RecordFastMoveFailure(outcome, result);
}

void RecordShellBatchOutcomes(std::vector<PendingShellOp>& batch, const std::vector<size_t>& queuedIndices,
                              const std::unordered_map<std::wstring, std::wstring>& actualDests, BoxTransferResult& result)
{
    for (const size_t idx : queuedIndices) {
        PendingShellOp& item = batch[idx];
        const auto found = actualDests.find(NormalizePathCompare(item.src));
        const std::wstring finalPath = (found != actualDests.end() && !found->second.empty()) ? found->second : item.targetPath;
        const bool destReady = PathExists(finalPath);
        const bool srcGone = item.copy || !PathExists(item.src);
        if (destReady && srcGone) {
            item.finalPath = finalPath;
            item.moved = true;
            result.destPaths.push_back(finalPath);
            ++result.succeeded;
            if (item.publicDesktopCopy)
                ++result.publicDesktopCopied;
            continue;
        }
        ++result.failed;
        DWORD probeErr = ERROR_SUCCESS;
        if (!item.copy && !CanDeletePath(item.src, probeErr)) {
            if (IsSharingLockError(probeErr))
                ++result.lockedFailed;
            else if (IsAccessDeniedError(probeErr))
                ++result.accessDeniedFailed;
        }
    }
}

void ExecuteShellTransferBatch(TransferContext& ctx, const std::atomic<bool>* cancel, BoxTransferResult& result)
{
    if (ctx.shellBatch.empty())
        return;
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        result.failed += int(ctx.shellBatch.size());
        return;
    }
    winrt::com_ptr<IShellItem> destItem;
    const bool haveDestItem =
        !ctx.forceShellInitFail && SUCCEEDED(SHCreateItemFromParsingName(ctx.cleanDest.c_str(), nullptr, IID_PPV_ARGS(destItem.put()))) && destItem;
    winrt::com_ptr<IFileOperation> op = haveDestItem ? CreateShellFileOperation(ctx.shellOpKind) : winrt::com_ptr<IFileOperation>{};
    if (!op) {
        for (PendingShellOp& item : ctx.shellBatch)
            RunFastMoveFallback(item, cancel, ctx.fastMoves, result);
        return;
    }

    std::vector<size_t> queuedIndices;
    queuedIndices.reserve(ctx.shellBatch.size());
    for (size_t i = 0; i < ctx.shellBatch.size(); ++i) {
        PendingShellOp& item = ctx.shellBatch[i];
        winrt::com_ptr<IShellItem> srcItem;
        if (FAILED(SHCreateItemFromParsingName(item.src.c_str(), nullptr, IID_PPV_ARGS(srcItem.put()))) || !srcItem) {
            RunFastMoveFallback(item, cancel, ctx.fastMoves, result);
            continue;
        }
        const bool sameName = IsSamePath(item.targetName, FileNameOfPath(item.src));
        const LPCWSTR newName = sameName ? nullptr : item.targetName.c_str();
        const HRESULT hrQueue = item.copy ? op->CopyItem(srcItem.get(), destItem.get(), newName, nullptr) :
                                            op->MoveItem(srcItem.get(), destItem.get(), newName, nullptr);
        if (FAILED(hrQueue)) {
            RunFastMoveFallback(item, cancel, ctx.fastMoves, result);
            continue;
        }
        queuedIndices.push_back(i);
    }
    if (queuedIndices.empty())
        return;

    std::unordered_map<std::wstring, std::wstring> actualDests;
    DWORD cookie = 0;
    auto sink = winrt::make_self<TransferProgressSink>(cancel, &actualDests);
    const bool advised = SUCCEEDED(op->Advise(sink.get(), &cookie));
    (void)op->PerformOperations();
    if (advised)
        op->Unadvise(cookie);
    RecordShellBatchOutcomes(ctx.shellBatch, queuedIndices, actualDests, result);
}

enum class BgMoveState { QueuedShell, MovedFast, Failed };

BgMoveState StageBackgroundMove(const std::wstring& src, const std::wstring& targetPath, DWORD attrs, bool preferShell, TransferContext& ctx)
{
    if (targetPath.empty())
        return BgMoveState::Failed;
    if (preferShell) {
        DWORD probeErr = ERROR_SUCCESS;
        if (!CanDeletePath(src, probeErr) && (IsSharingLockError(probeErr) || IsAccessDeniedError(probeErr)))
            return BgMoveState::Failed;
        ctx.reserved.push_back(targetPath);
        ctx.shellBatch.push_back(PendingShellOp{src, targetPath, FileNameOfPath(targetPath), {}, attrs, false, false, true, false});
        return BgMoveState::QueuedShell;
    }
    if (TryFastMove(src, targetPath, attrs, nullptr, ctx.fastMoves) == FastMoveOutcome::Moved) {
        ctx.reserved.push_back(targetPath);
        return BgMoveState::MovedFast;
    }
    return BgMoveState::Failed;
}

void RunBackgroundShellBatch(TransferContext& ctx)
{
    if (!ctx.shellBatch.empty()) {
        ScopedComApt com;
        BoxTransferResult ignore;
        ExecuteShellTransferBatch(ctx, nullptr, ignore);
    }
    if (!ctx.fastMoves.empty())
        FlushShellMoveNotifications(ctx.fastMoves);
}

} // namespace

bool SafeAtomicCrossVolumeMoveFile(const std::wstring& src, const std::wstring& targetPath, const std::atomic<bool>* cancel, DWORD* outError)
{
    auto fail = [&](DWORD err) {
        if (outError)
            *outError = err;
        return false;
    };
    if (cancel && cancel->load(std::memory_order_relaxed))
        return fail(ERROR_REQUEST_ABORTED);
    if (src.empty() || targetPath.empty())
        return fail(ERROR_INVALID_PARAMETER);
    if (PathExists(targetPath))
        return fail(ERROR_ALREADY_EXISTS);

    WIN32_FILE_ATTRIBUTE_DATA srcInfo{};
    if (GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &srcInfo) == FALSE)
        return fail(GetLastError());
    if ((srcInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return fail(ERROR_NOT_SUPPORTED);

    DWORD delCheckErr = ERROR_SUCCESS;
    if (!CanDeletePath(src, delCheckErr))
        return fail(delCheckErr);

    const std::wstring destDir = ParentDirOfPath(targetPath);
    if (destDir.empty())
        return fail(ERROR_PATH_NOT_FOUND);

    static std::atomic<uint64_t> tmpSeq{0};
    const std::wstring tmpPath =
        JoinPath(destDir, L".atrium-tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(tmpSeq.fetch_add(1, std::memory_order_relaxed)));

    BOOL copyCancel = FALSE;
    const BOOL copied =
        CopyFileExW(src.c_str(), tmpPath.c_str(), AtomicCopyProgress, const_cast<std::atomic<bool>*>(cancel), &copyCancel, COPY_FILE_FAIL_IF_EXISTS);
    auto cleanupTmp = [&]() {
        DWORD ignoreErr = ERROR_SUCCESS;
        DeleteSourceFileSafe(tmpPath, FILE_ATTRIBUTE_READONLY, ignoreErr);
    };
    if (copied == FALSE) {
        const DWORD err = GetLastError();
        cleanupTmp();
        return fail(err);
    }

    const bool srcReadOnly = (srcInfo.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    if (srcReadOnly) {
        const DWORD writableAttrs = srcInfo.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY;
        SetFileAttributesW(tmpPath.c_str(), writableAttrs != 0 ? writableAttrs : FILE_ATTRIBUTE_NORMAL);
    }

    const uint64_t expectedBytes = (uint64_t(srcInfo.nFileSizeHigh) << 32) | uint64_t(srcInfo.nFileSizeLow);
    DWORD verifyErr = ERROR_SUCCESS;
    if (!VerifyAndFlushFile(tmpPath, expectedBytes, verifyErr)) {
        cleanupTmp();
        return fail(verifyErr);
    }

    if (MoveFileExW(tmpPath.c_str(), targetPath.c_str(), 0) == FALSE) {
        const DWORD err = GetLastError();
        cleanupTmp();
        return fail(err);
    }

    if (srcReadOnly)
        SetFileAttributesW(targetPath.c_str(), srcInfo.dwFileAttributes);

    DWORD delErr = ERROR_SUCCESS;
    if (!DeleteSourceFileSafe(src, srcInfo.dwFileAttributes, delErr)) {
        DWORD ignoreErr = ERROR_SUCCESS;
        DeleteSourceFileSafe(targetPath, srcInfo.dwFileAttributes, ignoreErr);
        return fail(delErr);
    }

    if (outError)
        *outError = ERROR_SUCCESS;
    return true;
}

BoxTransferResult TransferFilesToFolderWithPolicy(const std::vector<std::wstring>& sources, const std::wstring& destDir, bool copy,
                                                  const std::atomic<bool>* cancel, std::wstring_view userDesktop, std::wstring_view publicDesktop,
                                                  bool forceShellInitFail)
{
    BoxTransferResult result;
    if (cancel && cancel->load(std::memory_order_relaxed))
        return result;
    const std::wstring cleanDest = NormalizeBoxFolderPath(destDir);
    if (sources.empty() || !EnsureDirectoryTree(cleanDest)) {
        result.failed = int(sources.size());
        return result;
    }

    ScopedComApt com;
    TransferContext ctx{cleanDest, std::wstring(userDesktop), std::wstring(publicDesktop), ShellOpKind::InteractiveTransfer, forceShellInitFail};

    bool aborted = false;
    for (const std::wstring& rawSrc : sources) {
        ProcessTransferSource(rawSrc, copy, cancel, ctx, result, aborted);
        if (aborted)
            break;
    }
    ExecuteShellTransferBatch(ctx, cancel, result);

    if (!ctx.fastMoves.empty())
        FlushShellMoveNotifications(ctx.fastMoves);
    return result;
}

BoxTransferResult TransferFilesToFolder(const std::vector<std::wstring>& sources, const std::wstring& destDir, bool copy, const std::atomic<bool>* cancel)
{
    return TransferFilesToFolderWithPolicy(sources, destDir, copy, cancel, UserDesktopDir(), PublicDesktopDir(), false);
}

bool RecycleFile(const std::wstring& path, const std::atomic<bool>* cancel)
{
    if (cancel && cancel->load(std::memory_order_relaxed))
        return false;
    const std::wstring clean = NormalizeBoxFolderPath(path);
    if (!PathExists(clean))
        return false;
    ScopedComApt com;
    winrt::com_ptr<IShellItem> item;
    winrt::com_ptr<IFileOperation> op = CreateShellFileOperation(ShellOpKind::Recycle);
    if (!op || FAILED(SHCreateItemFromParsingName(clean.c_str(), nullptr, IID_PPV_ARGS(item.put()))) || !item)
        return false;

    DWORD cookie = 0;
    bool advised = false;
    if (cancel) {
        auto sink = winrt::make_self<TransferProgressSink>(cancel);
        advised = SUCCEEDED(op->Advise(sink.get(), &cookie));
    }
    const HRESULT hrQueue = op->DeleteItem(item.get(), nullptr);
    const HRESULT hrPerf = SUCCEEDED(hrQueue) ? op->PerformOperations() : hrQueue;
    if (advised)
        op->Unadvise(cookie);
    if (FAILED(hrQueue) || FAILED(hrPerf))
        return false;
    BOOL aborted = FALSE;
    return SUCCEEDED(op->GetAnyOperationsAborted(&aborted)) && !aborted;
}

BoxTransferResult ReturnFolderFilesToDesktop(const std::wstring& folder, const std::wstring& desktopOverride, bool removeEmptyFolder,
                                             const std::atomic<bool>* cancel)
{
    const std::wstring cleanFolder = NormalizeBoxFolderPath(folder);
    std::vector<std::wstring> names;
    for (const BoxFileEntry& e : EnumerateBoxFolder(cleanFolder, BoxSortMode::Name, true))
        names.push_back(e.name);
    return ReturnNamedFilesToDesktop(cleanFolder, names, desktopOverride, removeEmptyFolder, cancel);
}

BoxTransferResult ReturnNamedFilesToDesktop(const std::wstring& folder, const std::vector<std::wstring>& names, const std::wstring& desktopOverride,
                                            bool removeEmptyFolder, const std::atomic<bool>* cancel)
{
    std::wstring cleanFolder, desktop;
    if (!ResolveBoxAndDesktop(folder, desktopOverride, cleanFolder, desktop))
        return {};

    std::vector<std::wstring> sources;
    sources.reserve(names.size());
    std::unordered_set<std::wstring> seen;
    for (const std::wstring& name : names) {
        if (!IsSafeFileNameSegment(name) || !seen.insert(FoldCase(name)).second)
            continue;
        const std::wstring src = JoinPath(cleanFolder, name);
        if (PathExists(src))
            sources.push_back(src);
    }

    BoxTransferResult res = TransferFilesToFolder(sources, desktop, false, cancel);
    const bool cancelled = cancel && cancel->load(std::memory_order_relaxed);
    if (removeEmptyFolder && !cancelled && res.failed == 0)
        RemoveEmptyBoxDirectory(cleanFolder);
    return res;
}

BoxStashResult StashNamedFilesToDesktopWithPolicy(const std::wstring& folder, const std::vector<std::wstring>& names, const std::wstring& desktopOverride,
                                                  std::wstring_view userDesktop, std::wstring_view publicDesktop, bool forceShellInitFail)
{
    BoxStashResult res;
    std::wstring cleanFolder, desktop;
    if (!ResolveBoxAndDesktop(folder, desktopOverride, cleanFolder, desktop) || names.empty() || !EnsureDirectoryTree(desktop))
        return res;

    TransferContext ctx{desktop, {}, {}, ShellOpKind::BackgroundMove, forceShellInitFail};
    const bool preferShell = IsDesktopDirectoryPath(desktop, userDesktop, publicDesktop) || IsDesktopDirectoryPath(cleanFolder, userDesktop, publicDesktop);
    std::unordered_set<std::wstring> seen;
    std::vector<std::wstring> pendingOrigNames;
    for (const std::wstring& name : names) {
        if (!IsSafeFileNameSegment(name) || !seen.insert(FoldCase(name)).second)
            continue;
        const std::wstring src = JoinPath(cleanFolder, name);
        const DWORD attrs = GetFileAttributesW(src.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            continue;
        const std::wstring targetPath = UniqueChildPath(desktop, name, &ctx.reserved);
        const BgMoveState st = StageBackgroundMove(src, targetPath, attrs, preferShell, ctx);
        if (st == BgMoveState::QueuedShell)
            pendingOrigNames.push_back(name);
        else if (st == BgMoveState::MovedFast) {
            res.items.push_back(StashedBoxItem{FileNameOfPath(targetPath), name});
            ++res.moved;
        } else
            ++res.skipped;
    }
    RunBackgroundShellBatch(ctx);
    for (size_t i = 0; i < ctx.shellBatch.size(); ++i) {
        if (ctx.shellBatch[i].moved) {
            res.items.push_back(StashedBoxItem{FileNameOfPath(ctx.shellBatch[i].finalPath), pendingOrigNames[i]});
            ++res.moved;
        } else
            ++res.skipped;
    }
    return res;
}

BoxStashResult StashNamedFilesToDesktop(const std::wstring& folder, const std::vector<std::wstring>& names, const std::wstring& desktopOverride)
{
    return StashNamedFilesToDesktopWithPolicy(folder, names, desktopOverride, UserDesktopDir(), PublicDesktopDir(), false);
}

BoxStashResult StashFolderFilesToDesktop(const std::wstring& folder, const std::wstring& desktopOverride)
{
    const std::wstring cleanFolder = NormalizeBoxFolderPath(folder);
    std::vector<std::wstring> names;
    for (const BoxFileEntry& e : EnumerateBoxFolder(cleanFolder, BoxSortMode::Name, true))
        names.push_back(e.name);
    return StashNamedFilesToDesktop(cleanFolder, names, desktopOverride);
}

BoxRestoreResult RestoreBoxFilesFromDesktopWithPolicy(const std::wstring& folder, const std::vector<StashedBoxItem>& items,
                                                      const std::wstring& desktopOverride, std::wstring_view userDesktop, std::wstring_view publicDesktop,
                                                      bool forceShellInitFail)
{
    BoxRestoreResult res;
    std::wstring cleanFolder, desktop;
    if (!ResolveBoxAndDesktop(folder, desktopOverride, cleanFolder, desktop) || items.empty() || !EnsureDirectoryTree(cleanFolder)) {
        res.remainingItems = items;
        return res;
    }

    TransferContext ctx{cleanFolder, {}, {}, ShellOpKind::BackgroundMove, forceShellInitFail};
    const bool preferShell = IsDesktopDirectoryPath(desktop, userDesktop, publicDesktop) || IsDesktopDirectoryPath(cleanFolder, userDesktop, publicDesktop);
    std::unordered_set<std::wstring> seenDesktop;
    std::vector<StashedBoxItem> pendingItems;
    for (const StashedBoxItem& item : items) {
        if (!IsSafeFileNameSegment(item.desktopName) || !IsSafeFileNameSegment(item.boxName) || !seenDesktop.insert(FoldCase(item.desktopName)).second)
            continue;
        const std::wstring src = JoinPath(desktop, item.desktopName);
        const DWORD attrs = GetFileAttributesW(src.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            continue;
        const bool badTree = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 && IsSubPathOrEqual(cleanFolder, src);
        const std::wstring targetPath = badTree ? std::wstring{} : UniqueChildPath(cleanFolder, item.boxName, &ctx.reserved);
        const BgMoveState st = StageBackgroundMove(src, targetPath, attrs, preferShell, ctx);
        if (st == BgMoveState::QueuedShell)
            pendingItems.push_back(item);
        else if (st == BgMoveState::MovedFast) {
            res.destPaths.push_back(targetPath);
            ++res.succeeded;
        } else {
            ++res.failed;
            res.remainingItems.push_back(item);
        }
    }
    RunBackgroundShellBatch(ctx);
    for (size_t i = 0; i < ctx.shellBatch.size(); ++i) {
        if (ctx.shellBatch[i].moved) {
            res.destPaths.push_back(ctx.shellBatch[i].finalPath);
            ++res.succeeded;
        } else {
            ++res.failed;
            res.remainingItems.push_back(pendingItems[i]);
        }
    }
    return res;
}

BoxRestoreResult RestoreBoxFilesFromDesktop(const std::wstring& folder, const std::vector<StashedBoxItem>& items, const std::wstring& desktopOverride)
{
    return RestoreBoxFilesFromDesktopWithPolicy(folder, items, desktopOverride, UserDesktopDir(), PublicDesktopDir(), false);
}

} // namespace atrium
