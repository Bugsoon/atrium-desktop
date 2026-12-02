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
#include <unordered_set>

namespace atrium {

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

winrt::com_ptr<IFileOperation> CreateShellFileOperation(bool forRecycle = false)
{
    winrt::com_ptr<IFileOperation> op;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(op.put()))))
        return {};
    const DWORD flags = forRecycle ? (FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOFX_RECYCLEONDELETE) :
                                     (FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI | FOF_SILENT | FOF_RENAMEONCOLLISION);
    if (FAILED(op->SetOperationFlags(flags)))
        return {};
    return op;
}

class CancelProgressSink : public winrt::implements<CancelProgressSink, IFileOperationProgressSink> {
public:
    explicit CancelProgressSink(const std::atomic<bool>* cancel) noexcept : cancel_(cancel) {}

    HRESULT __stdcall StartOperations() override { return CheckCancel(); }
    HRESULT __stdcall FinishOperations(HRESULT) override { return S_OK; }
    HRESULT __stdcall PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return CheckCancel(); }
    HRESULT __stdcall PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT __stdcall PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return CheckCancel(); }
    HRESULT __stdcall PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT __stdcall PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return CheckCancel(); }
    HRESULT __stdcall PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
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

    const std::atomic<bool>* cancel_ = nullptr;
};

void NotifyShellMoved(const std::wstring& src, const std::wstring& targetPath, bool isDir)
{
    if (IsSamePath(ParentDirOfPath(src), ParentDirOfPath(targetPath))) {
        SHChangeNotify(isDir ? SHCNE_RENAMEFOLDER : SHCNE_RENAMEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, src.c_str(), targetPath.c_str());
        return;
    }
    SHChangeNotify(isDir ? SHCNE_RMDIR : SHCNE_DELETE, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, src.c_str(), nullptr);
    SHChangeNotify(isDir ? SHCNE_MKDIR : SHCNE_CREATE, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, targetPath.c_str(), nullptr);
}

void NotifyShellDirsUpdated(const std::vector<std::wstring>& dirs)
{
    const std::wstring userDesktop = UserDesktopDir();
    const std::wstring publicDesktop = PublicDesktopDir();
    bool touchedDesktop = false;
    for (const std::wstring& dir : dirs) {
        if (dir.empty())
            continue;
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, dir.c_str(), nullptr);
        if ((!userDesktop.empty() && IsSamePath(dir, userDesktop)) || (!publicDesktop.empty() && IsSamePath(dir, publicDesktop)))
            touchedDesktop = true;
    }
    if (touchedDesktop) {
        PIDLIST_ABSOLUTE desktopPidl = nullptr;
        if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_Desktop, 0, nullptr, &desktopPidl)) && desktopPidl) {
            SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, desktopPidl, nullptr);
            CoTaskMemFree(desktopPidl);
        }
    }
}

enum class FastMoveOutcome { Moved, FallbackShell, Locked, AccessDenied, Cancelled };

FastMoveOutcome TryFastMove(const std::wstring& src, const std::wstring& targetPath, DWORD srcAttrs, const std::atomic<bool>* cancel)
{
    if (cancel && cancel->load(std::memory_order_relaxed))
        return FastMoveOutcome::Cancelled;
    const bool isDir = (srcAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (MoveFileExW(src.c_str(), targetPath.c_str(), 0) != FALSE) {
        NotifyShellMoved(src, targetPath, isDir);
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
            NotifyShellMoved(src, targetPath, false);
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
    bool copy = false;
    bool publicDesktopCopy = false;
};

struct TransferContext {
    std::wstring cleanDest;
    std::wstring publicDesktop;
    std::vector<PendingShellOp> shellBatch;
    std::vector<std::wstring> reserved;
    std::unordered_set<std::wstring> seenSources;
    std::vector<std::wstring> notifyDirs;
    std::unordered_set<std::wstring> seenNotifyDirs;

    void RecordNotifyDir(const std::wstring& dir)
    {
        const std::wstring clean = NormalizeBoxFolderPath(dir);
        if (!clean.empty() && seenNotifyDirs.insert(NormalizePathCompare(clean)).second)
            notifyDirs.push_back(clean);
    }
};

void ProcessTransferSource(const std::wstring& rawSrc, bool copy, const std::atomic<bool>* cancel, TransferContext& ctx, BoxTransferResult& result,
                           bool& aborted)
{
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        ++result.failed;
        aborted = true;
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

    if (!itemCopy) {
        const FastMoveOutcome outcome = TryFastMove(src, targetPath, srcAttrs, cancel);
        if (outcome == FastMoveOutcome::Moved) {
            ctx.reserved.push_back(targetPath);
            result.destPaths.push_back(targetPath);
            ++result.succeeded;
            ctx.RecordNotifyDir(ParentDirOfPath(src));
            ctx.RecordNotifyDir(ctx.cleanDest);
            return;
        }
        if (outcome == FastMoveOutcome::Locked) {
            ++result.failed;
            ++result.lockedFailed;
            return;
        }
        if (outcome == FastMoveOutcome::AccessDenied) {
            ++result.failed;
            ++result.accessDeniedFailed;
            return;
        }
        if (outcome == FastMoveOutcome::Cancelled) {
            ++result.failed;
            aborted = true;
            return;
        }
    }

    ctx.reserved.push_back(targetPath);
    ctx.shellBatch.push_back(PendingShellOp{src, targetPath, FileNameOfPath(targetPath), itemCopy, publicDesktopCopy});
}

void RecordShellBatchOutcomes(const std::vector<PendingShellOp>& queued, TransferContext& ctx, BoxTransferResult& result)
{
    for (const PendingShellOp& item : queued) {
        const bool destReady = PathExists(item.targetPath);
        const bool srcGone = item.copy || !PathExists(item.src);
        if (destReady && srcGone) {
            result.destPaths.push_back(item.targetPath);
            ++result.succeeded;
            if (item.publicDesktopCopy)
                ++result.publicDesktopCopied;
            if (!item.copy)
                ctx.RecordNotifyDir(ParentDirOfPath(item.src));
            ctx.RecordNotifyDir(ctx.cleanDest);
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
    winrt::com_ptr<IShellItem> destItem;
    const bool haveDestItem = SUCCEEDED(SHCreateItemFromParsingName(ctx.cleanDest.c_str(), nullptr, IID_PPV_ARGS(destItem.put()))) && destItem;
    winrt::com_ptr<IFileOperation> op =
        (!haveDestItem || (cancel && cancel->load(std::memory_order_relaxed))) ? winrt::com_ptr<IFileOperation>{} : CreateShellFileOperation();
    if (!op) {
        result.failed += int(ctx.shellBatch.size());
        return;
    }

    std::vector<PendingShellOp> queued;
    queued.reserve(ctx.shellBatch.size());
    for (const PendingShellOp& item : ctx.shellBatch) {
        winrt::com_ptr<IShellItem> srcItem;
        if (FAILED(SHCreateItemFromParsingName(item.src.c_str(), nullptr, IID_PPV_ARGS(srcItem.put()))) || !srcItem) {
            ++result.failed;
            continue;
        }
        const HRESULT hrQueue = item.copy ? op->CopyItem(srcItem.get(), destItem.get(), item.targetName.c_str(), nullptr) :
                                            op->MoveItem(srcItem.get(), destItem.get(), item.targetName.c_str(), nullptr);
        if (FAILED(hrQueue)) {
            ++result.failed;
            continue;
        }
        queued.push_back(item);
    }
    if (queued.empty())
        return;

    DWORD cookie = 0;
    bool advised = false;
    if (cancel) {
        auto sink = winrt::make_self<CancelProgressSink>(cancel);
        advised = SUCCEEDED(op->Advise(sink.get(), &cookie));
    }
    (void)op->PerformOperations();
    if (advised)
        op->Unadvise(cookie);
    RecordShellBatchOutcomes(queued, ctx, result);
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

BoxTransferResult TransferFilesToFolder(const std::vector<std::wstring>& sources, const std::wstring& destDir, bool copy, const std::atomic<bool>* cancel)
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
    TransferContext ctx;
    ctx.cleanDest = cleanDest;
    ctx.publicDesktop = PublicDesktopDir();

    bool aborted = false;
    for (const std::wstring& rawSrc : sources) {
        ProcessTransferSource(rawSrc, copy, cancel, ctx, result, aborted);
        if (aborted)
            break;
    }
    ExecuteShellTransferBatch(ctx, cancel, result);

    if (!ctx.notifyDirs.empty())
        NotifyShellDirsUpdated(ctx.notifyDirs);
    return result;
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
    winrt::com_ptr<IFileOperation> op = CreateShellFileOperation(true);
    if (!op || FAILED(SHCreateItemFromParsingName(clean.c_str(), nullptr, IID_PPV_ARGS(item.put()))) || !item)
        return false;

    DWORD cookie = 0;
    bool advised = false;
    if (cancel) {
        auto sink = winrt::make_self<CancelProgressSink>(cancel);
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

BoxStashResult StashNamedFilesToDesktop(const std::wstring& folder, const std::vector<std::wstring>& names, const std::wstring& desktopOverride)
{
    BoxStashResult res;
    std::wstring cleanFolder, desktop;
    if (!ResolveBoxAndDesktop(folder, desktopOverride, cleanFolder, desktop) || names.empty() || !EnsureDirectoryTree(desktop))
        return res;

    std::vector<std::wstring> reserved;
    std::unordered_set<std::wstring> seen;
    for (const std::wstring& name : names) {
        if (!IsSafeFileNameSegment(name) || !seen.insert(FoldCase(name)).second)
            continue;
        const std::wstring src = JoinPath(cleanFolder, name);
        const DWORD attrs = GetFileAttributesW(src.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            continue;
        const std::wstring targetPath = UniqueChildPath(desktop, name, &reserved);
        if (!targetPath.empty() && TryFastMove(src, targetPath, attrs, nullptr) == FastMoveOutcome::Moved) {
            reserved.push_back(targetPath);
            res.items.push_back(StashedBoxItem{FileNameOfPath(targetPath), name});
            ++res.moved;
        } else {
            ++res.skipped;
        }
    }
    if (res.moved > 0)
        NotifyShellDirsUpdated({cleanFolder, desktop});
    return res;
}

BoxStashResult StashFolderFilesToDesktop(const std::wstring& folder, const std::wstring& desktopOverride)
{
    const std::wstring cleanFolder = NormalizeBoxFolderPath(folder);
    std::vector<std::wstring> names;
    for (const BoxFileEntry& e : EnumerateBoxFolder(cleanFolder, BoxSortMode::Name, true))
        names.push_back(e.name);
    return StashNamedFilesToDesktop(cleanFolder, names, desktopOverride);
}

BoxRestoreResult RestoreBoxFilesFromDesktop(const std::wstring& folder, const std::vector<StashedBoxItem>& items, const std::wstring& desktopOverride)
{
    BoxRestoreResult res;
    std::wstring cleanFolder, desktop;
    if (!ResolveBoxAndDesktop(folder, desktopOverride, cleanFolder, desktop) || items.empty() || !EnsureDirectoryTree(cleanFolder)) {
        res.remainingItems = items;
        return res;
    }

    std::vector<std::wstring> reserved;
    std::unordered_set<std::wstring> seenDesktop;
    for (const StashedBoxItem& item : items) {
        if (!IsSafeFileNameSegment(item.desktopName) || !IsSafeFileNameSegment(item.boxName) || !seenDesktop.insert(FoldCase(item.desktopName)).second)
            continue;
        const std::wstring src = JoinPath(desktop, item.desktopName);
        const DWORD attrs = GetFileAttributesW(src.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            continue;
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 && IsSubPathOrEqual(cleanFolder, src)) {
            ++res.failed;
            res.remainingItems.push_back(item);
            continue;
        }
        const std::wstring targetPath = UniqueChildPath(cleanFolder, item.boxName, &reserved);
        if (!targetPath.empty() && TryFastMove(src, targetPath, attrs, nullptr) == FastMoveOutcome::Moved) {
            reserved.push_back(targetPath);
            res.destPaths.push_back(targetPath);
            ++res.succeeded;
        } else {
            ++res.failed;
            res.remainingItems.push_back(item);
        }
    }
    if (res.succeeded > 0)
        NotifyShellDirsUpdated({desktop, cleanFolder});
    return res;
}

} // namespace atrium
