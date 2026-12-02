// Real-folder file box enumeration, safe shell transfers, and folder watching.

#include "shell/file_box_fs.h"

#include "win32_path.h"

#include <objbase.h>
#include <shellapi.h>
#include <sherrors.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/base.h>

#include <algorithm>
#include <cwctype>
#include <unordered_set>

namespace atrium {

namespace {

bool IsSlash(wchar_t ch) { return ch == L'\\' || ch == L'/'; }

bool IsWhitespace(wchar_t ch) { return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n'; }

bool HasDriveLetter(std::wstring_view p) { return p.size() >= 2 && std::iswalpha(static_cast<wint_t>(p[0])) != 0 && p[1] == L':'; }

bool SameDriveLetter(std::wstring_view a, std::wstring_view b)
{
    return HasDriveLetter(a) && HasDriveLetter(b) && std::towupper(static_cast<wint_t>(a[0])) == std::towupper(static_cast<wint_t>(b[0]));
}

bool IsDriveRoot(std::wstring_view p)
{
    return p.size() == 3 && std::iswalpha(static_cast<wint_t>(p[0])) != 0 && p[1] == L':' && IsSlash(p[2]);
}

bool IsReservedWindowsName(std::wstring_view name)
{
    const std::wstring upper = [&] {
        std::wstring out(name);
        for (wchar_t& ch : out)
            ch = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(ch)));
        return out;
    }();
    static constexpr const wchar_t* kReserved[] = {
        L"CON",  L"PRN",  L"AUX",  L"NUL",  L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7",
        L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9",
    };
    for (const wchar_t* r : kReserved) {
        if (upper == r)
            return true;
    }
    return false;
}

bool PathExists(const std::wstring& path)
{
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

int NaturalCompare(const std::wstring& a, const std::wstring& b)
{
    const int r = CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS, a.data(), int(a.size()), b.data(), int(b.size()),
                                  nullptr, nullptr, 0);
    if (r == CSTR_LESS_THAN)
        return -1;
    if (r == CSTR_GREATER_THAN)
        return 1;
    const std::wstring fa = FoldCase(a), fb = FoldCase(b);
    return fa < fb ? -1 : (fa > fb ? 1 : 0);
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
    const DWORD flags = forRecycle ? (FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOFX_RECYCLEONDELETE)
                                   : (FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI | FOF_SILENT | FOF_RENAMEONCOLLISION);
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

std::wstring JoinPath(const std::wstring& dir, const std::wstring& child)
{
    if (dir.empty())
        return child;
    if (IsSlash(dir.back()))
        return dir + child;
    return dir + L"\\" + child;
}

std::wstring KnownFolderString(const KNOWNFOLDERID& id)
{
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &raw)) || !raw)
        return {};
    std::wstring out = NormalizeBoxFolderPath(raw);
    CoTaskMemFree(raw);
    return out;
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

std::wstring ExtensionLower(std::wstring_view fileName, bool isDir)
{
    if (isDir)
        return {};
    const size_t dot = fileName.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= fileName.size())
        return {};
    return FoldCase(std::wstring(fileName.substr(dot)));
}

bool ResolveBoxAndDesktop(const std::wstring& folder, const std::wstring& desktopOverride, std::wstring& cleanFolder, std::wstring& desktop)
{
    cleanFolder = NormalizeBoxFolderPath(folder);
    desktop = desktopOverride.empty() ? UserDesktopDir() : NormalizeBoxFolderPath(desktopOverride);
    return !cleanFolder.empty() && !desktop.empty() && !IsSamePath(cleanFolder, desktop);
}

} // namespace

BoxSortMode ParseBoxSortMode(std::wstring_view text)
{
    if (text == L"modified")
        return BoxSortMode::Modified;
    if (text == L"kind")
        return BoxSortMode::Kind;
    return BoxSortMode::Name;
}

const wchar_t* BoxSortModeName(BoxSortMode mode)
{
    switch (mode) {
    case BoxSortMode::Modified: return L"modified";
    case BoxSortMode::Kind: return L"kind";
    case BoxSortMode::Name:
    default: return L"name";
    }
}

std::wstring UserDesktopDir() { return KnownFolderString(FOLDERID_Desktop); }

std::wstring PublicDesktopDir() { return KnownFolderString(FOLDERID_PublicDesktop); }

namespace {

std::vector<std::wstring> DetectEnvSyncRoots()
{
    std::vector<std::wstring> roots;
    for (const wchar_t* env : {L"OneDrive", L"OneDriveConsumer", L"OneDriveCommercial"}) {
        const DWORD len = GetEnvironmentVariableW(env, nullptr, 0);
        if (len <= 1 || len > 32768)
            continue;
        std::wstring buf(len - 1, L'\0');
        if (GetEnvironmentVariableW(env, buf.data(), len) == len - 1) {
            std::wstring norm = NormalizeBoxFolderPath(buf);
            if (!norm.empty() && std::ranges::none_of(roots, [&](const std::wstring& r) { return IsSamePath(r, norm); }))
                roots.push_back(std::move(norm));
        }
    }
    return roots;
}

std::wstring MatchingSyncRoot(std::wstring_view path, const std::vector<std::wstring>& syncRoots)
{
    std::wstring best;
    for (const std::wstring& root : syncRoots) {
        if (!root.empty() && IsSubPathOrEqual(path, root) && root.size() > best.size())
            best = NormalizePathCompare(root);
    }
    return best;
}

} // namespace

std::wstring ResolveManagedBoxesRoot(std::wstring_view desktopDir, std::wstring_view documentsDir, const std::vector<std::wstring>& syncRoots)
{
    const std::wstring desktop = NormalizeBoxFolderPath(desktopDir);
    const std::wstring docs = NormalizeBoxFolderPath(documentsDir);
    const bool diffDrive = docs.empty() || !SameDriveLetter(desktop, docs);
    const bool diffSyncDomain = !syncRoots.empty() && !docs.empty() && (MatchingSyncRoot(desktop, syncRoots) != MatchingSyncRoot(docs, syncRoots));
    if (!desktop.empty() && HasDriveLetter(desktop) && (diffDrive || diffSyncDomain)) {
        const std::wstring parent = ParentDirOfPath(desktop);
        if (!parent.empty())
            return JoinPath(parent, L"Atrium Boxes");
    }
    return docs.empty() ? std::wstring{} : JoinPath(docs, L"Atrium Boxes");
}

std::wstring AtriumBoxesRootDir()
{
    const std::wstring docs = KnownFolderString(FOLDERID_Documents);
    const std::vector<std::wstring> syncRoots = DetectEnvSyncRoots();
    const std::wstring preferred = ResolveManagedBoxesRoot(UserDesktopDir(), docs, syncRoots);
    if (!preferred.empty() && EnsureDirectoryTree(preferred))
        return preferred;
    return docs.empty() ? std::wstring{} : JoinPath(docs, L"Atrium Boxes");
}

std::wstring NormalizeBoxFolderPath(std::wstring_view path)
{
    size_t start = 0, end = path.size();
    while (start < end && IsWhitespace(path[start]))
        ++start;
    while (end > start && IsWhitespace(path[end - 1]))
        --end;
    std::wstring out(path.substr(start, end - start));
    for (wchar_t& ch : out) {
        if (ch == L'/')
            ch = L'\\';
    }
    while (out.size() > 1 && IsSlash(out.back()) && !IsDriveRoot(out)) {
        if (out.size() == 2 && out[0] == L'\\' && out[1] == L'\\')
            break;
        out.pop_back();
    }
    return out;
}

std::wstring NormalizePathCompare(std::wstring_view path) { return FoldCase(NormalizeBoxFolderPath(path)); }

bool IsSamePath(std::wstring_view a, std::wstring_view b)
{
    const std::wstring na = NormalizePathCompare(a), nb = NormalizePathCompare(b);
    return !na.empty() && na == nb;
}

bool IsSubPathOrEqual(std::wstring_view candidate, std::wstring_view parent)
{
    const std::wstring nc = NormalizePathCompare(candidate), np = NormalizePathCompare(parent);
    if (nc.empty() || np.empty())
        return false;
    if (nc == np)
        return true;
    if (nc.size() <= np.size() || nc.compare(0, np.size(), np) != 0)
        return false;
    return np.back() == L'\\' || nc[np.size()] == L'\\';
}

bool IsSafeFileNameSegment(std::wstring_view name)
{
    if (name.empty() || name == L"." || name == L"..")
        return false;
    for (wchar_t ch : name) {
        if (ch == L'\\' || ch == L'/' || ch == L':')
            return false;
    }
    return true;
}

std::wstring ParentDirOfPath(std::wstring_view path)
{
    const std::wstring norm = NormalizeBoxFolderPath(path);
    if (norm.empty() || IsDriveRoot(norm))
        return {};
    const size_t slash = norm.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash == 0)
        return {};
    if (slash == 2 && norm[1] == L':')
        return norm.substr(0, 3);
    return norm.substr(0, slash);
}

std::wstring FileNameOfPath(std::wstring_view path)
{
    const std::wstring norm = NormalizeBoxFolderPath(path);
    if (norm.empty() || IsDriveRoot(norm))
        return {};
    const size_t slash = norm.find_last_of(L'\\');
    return slash == std::wstring::npos ? norm : norm.substr(slash + 1);
}

std::wstring SanitizeBoxFolderName(std::wstring_view raw)
{
    std::wstring clean;
    clean.reserve(raw.size());
    for (wchar_t ch : raw) {
        if (ch < 0x20 || std::wstring_view(L"<>:\"/\\|?*").find(ch) != std::wstring_view::npos)
            clean.push_back(L'_');
        else
            clean.push_back(ch);
    }
    while (!clean.empty() && (IsWhitespace(clean.front()) || clean.front() == L'.'))
        clean.erase(clean.begin());
    while (!clean.empty() && (IsWhitespace(clean.back()) || clean.back() == L'.'))
        clean.pop_back();
    if (clean.empty())
        clean = L"File Box";
    if (IsReservedWindowsName(clean))
        clean += L" Box";
    if (clean.size() > 80)
        clean.resize(80);
    return clean;
}

std::wstring UniqueFolderPath(const std::wstring& parentDir, std::wstring_view desiredName)
{
    const std::wstring baseParent = NormalizeBoxFolderPath(parentDir);
    if (baseParent.empty())
        return {};
    const std::wstring baseName = SanitizeBoxFolderName(desiredName);
    std::wstring candidate = JoinPath(baseParent, baseName);
    if (!PathExists(candidate))
        return candidate;
    for (int i = 2; i < 10000; ++i) {
        std::wstring next = JoinPath(baseParent, baseName + L" (" + std::to_wstring(i) + L")");
        if (!PathExists(next))
            return next;
    }
    static std::atomic<uint64_t> fallbackSeq{0};
    std::wstring fallback = JoinPath(baseParent, baseName + L" (" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                                     std::to_wstring(GetTickCount64()) + L"-" +
                                                     std::to_wstring(fallbackSeq.fetch_add(1, std::memory_order_relaxed)) + L")");
    return PathExists(fallback) ? std::wstring{} : fallback;
}

std::wstring UniqueChildPath(const std::wstring& destDir, const std::wstring& fileName, const std::vector<std::wstring>* extraReserved)
{
    const std::wstring baseDir = NormalizeBoxFolderPath(destDir);
    if (baseDir.empty() || fileName.empty())
        return {};

    auto isTaken = [&](const std::wstring& p) {
        if (PathExists(p))
            return true;
        if (!extraReserved)
            return false;
        const std::wstring np = NormalizePathCompare(p);
        for (const std::wstring& reserved : *extraReserved) {
            if (NormalizePathCompare(reserved) == np)
                return true;
        }
        return false;
    };

    std::wstring candidate = JoinPath(baseDir, fileName);
    if (!isTaken(candidate))
        return candidate;

    const size_t dot = fileName.find_last_of(L'.');
    const bool hasExt = dot != std::wstring::npos && dot > 0 && dot + 1 < fileName.size();
    const std::wstring stem = hasExt ? fileName.substr(0, dot) : fileName;
    const std::wstring ext = hasExt ? fileName.substr(dot) : std::wstring{};

    for (int i = 2; i < 10000; ++i) {
        std::wstring numbered = JoinPath(baseDir, stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (!isTaken(numbered))
            return numbered;
    }
    static std::atomic<uint64_t> fallbackSeq{0};
    std::wstring fallback = JoinPath(baseDir, stem + L" (" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) +
                                                  L"-" + std::to_wstring(fallbackSeq.fetch_add(1, std::memory_order_relaxed)) + L")" + ext);
    return isTaken(fallback) ? std::wstring{} : fallback;
}

bool EnsureDirectoryTree(const std::wstring& dir)
{
    const std::wstring clean = NormalizeBoxFolderPath(dir);
    if (clean.empty())
        return false;
    const int rc = SHCreateDirectoryExW(nullptr, clean.c_str(), nullptr);
    return rc == ERROR_SUCCESS || rc == ERROR_ALREADY_EXISTS || rc == ERROR_FILE_EXISTS;
}

std::wstring EnsureManagedBoxDir(std::wstring_view title, const std::wstring& rootOverride)
{
    const std::wstring root = rootOverride.empty() ? AtriumBoxesRootDir() : NormalizeBoxFolderPath(rootOverride);
    if (!EnsureDirectoryTree(root))
        return {};
    const std::wstring folder = UniqueFolderPath(root, title.empty() ? L"File Box" : title);
    return EnsureDirectoryTree(folder) ? folder : std::wstring{};
}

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

    // Reject locked/protected source early before copying bytes across volumes.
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
    const BOOL copied = CopyFileExW(src.c_str(), tmpPath.c_str(), AtomicCopyProgress, const_cast<std::atomic<bool>*>(cancel), &copyCancel,
                                    COPY_FILE_FAIL_IF_EXISTS);
    auto cleanupTmp = [&]() {
        DWORD ignoreErr = ERROR_SUCCESS;
        DeleteSourceFileSafe(tmpPath, FILE_ATTRIBUTE_READONLY, ignoreErr);
    };
    if (copied == FALSE) {
        const DWORD err = GetLastError();
        cleanupTmp();
        return fail(err);
    }

    // CopyFileExW copies FILE_ATTRIBUTE_READONLY onto tmpPath; temporarily clear it so VerifyAndFlushFile can open GENERIC_WRITE.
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
        // Source became locked/protected mid-transfer: roll back destination so we never leave duplicates or half-moves.
        DWORD ignoreErr = ERROR_SUCCESS;
        DeleteSourceFileSafe(targetPath, srcInfo.dwFileAttributes, ignoreErr);
        return fail(delErr);
    }

    if (outError)
        *outError = ERROR_SUCCESS;
    return true;
}

std::vector<BoxFileEntry> EnumerateBoxFolder(const std::wstring& folder, BoxSortMode sort, bool includeHidden)
{
    std::vector<BoxFileEntry> entries;
    const std::wstring clean = NormalizeBoxFolderPath(folder);
    if (clean.empty())
        return entries;

    const DWORD attrs = GetFileAttributesW(clean.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
        return entries;

    const std::wstring pattern = JoinPath(clean, L"*");
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE)
        return entries;

    do {
        const std::wstring fileName = fd.cFileName;
        if (fileName == L"." || fileName == L"..")
            continue;
        if (!includeHidden && (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0)
            continue;
        const std::wstring folded = FoldCase(fileName);
        if (folded == L"desktop.ini" || folded == L"thumbs.db" || folded.starts_with(L".atrium-tmp-"))
            continue;

        BoxFileEntry e;
        e.name = fileName;
        e.isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e.extension = ExtensionLower(fileName, e.isDir);
        e.isShortcut = !e.isDir && (e.extension == L".lnk" || e.extension == L".url");
        if (e.isShortcut) {
            const size_t dot = fileName.find_last_of(L'.');
            e.displayName = dot != std::wstring::npos && dot > 0 ? fileName.substr(0, dot) : fileName;
        } else {
            e.displayName = fileName;
        }
        e.fullPath = JoinPath(clean, fileName);
        e.modified = (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | uint64_t(fd.ftLastWriteTime.dwLowDateTime);
        e.size = e.isDir ? 0 : ((uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow));
        entries.push_back(std::move(e));
    } while (FindNextFileW(find, &fd));

    FindClose(find);

    std::sort(entries.begin(), entries.end(), [sort](const BoxFileEntry& a, const BoxFileEntry& b) {
        if (sort == BoxSortMode::Modified) {
            if (a.modified != b.modified)
                return a.modified > b.modified;
        } else {
            if (a.isDir != b.isDir)
                return a.isDir > b.isDir;
            if (sort == BoxSortMode::Kind && a.extension != b.extension)
                return NaturalCompare(a.extension, b.extension) < 0;
        }
        const int nameCmp = NaturalCompare(a.displayName, b.displayName);
        if (nameCmp != 0)
            return nameCmp < 0;
        return NaturalCompare(a.name, b.name) < 0;
    });

    return entries;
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
    winrt::com_ptr<IShellItem> destItem;
    const bool haveDestItem = SUCCEEDED(SHCreateItemFromParsingName(cleanDest.c_str(), nullptr, IID_PPV_ARGS(destItem.put()))) && destItem;

    struct PendingShellOp {
        std::wstring src;
        std::wstring targetPath;
        std::wstring targetName;
        bool copy = false;
        bool publicDesktopCopy = false;
    };
    const std::wstring publicDesktop = PublicDesktopDir();
    std::vector<PendingShellOp> shellBatch;
    std::vector<std::wstring> reserved;
    std::unordered_set<std::wstring> seenSources;
    std::vector<std::wstring> notifyDirs;
    std::unordered_set<std::wstring> seenNotifyDirs;
    auto recordNotifyDir = [&](const std::wstring& dir) {
        const std::wstring clean = NormalizeBoxFolderPath(dir);
        if (clean.empty())
            return;
        if (seenNotifyDirs.insert(NormalizePathCompare(clean)).second)
            notifyDirs.push_back(clean);
    };

    for (const std::wstring& rawSrc : sources) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            ++result.failed;
            break;
        }
        const std::wstring src = NormalizeBoxFolderPath(rawSrc);
        if (src.empty() || !PathExists(src)) {
            ++result.failed;
            continue;
        }
        if (!seenSources.insert(NormalizePathCompare(src)).second)
            continue;
        const DWORD srcAttrs = GetFileAttributesW(src.c_str());
        const bool srcIsDir = srcAttrs != INVALID_FILE_ATTRIBUTES && (srcAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (srcIsDir && IsSubPathOrEqual(cleanDest, src)) {
            ++result.failed;
            continue;
        }
        bool itemCopy = copy;
        bool publicDesktopCopy = false;
        if (!itemCopy && !publicDesktop.empty() && IsSubPathOrEqual(src, publicDesktop)) {
            DWORD delErr = ERROR_SUCCESS;
            if (!CanDeletePath(src, delErr) && IsAccessDeniedError(delErr)) {
                itemCopy = true;
                publicDesktopCopy = true;
            }
        }
        if (!itemCopy && IsSamePath(ParentDirOfPath(src), cleanDest))
            continue;

        const std::wstring fileName = FileNameOfPath(src);
        const std::wstring targetPath = UniqueChildPath(cleanDest, fileName, &reserved);
        if (targetPath.empty()) {
            ++result.failed;
            continue;
        }
        const std::wstring targetName = FileNameOfPath(targetPath);

        if (!itemCopy) {
            const FastMoveOutcome outcome = TryFastMove(src, targetPath, srcAttrs, cancel);
            if (outcome == FastMoveOutcome::Moved) {
                reserved.push_back(targetPath);
                result.destPaths.push_back(targetPath);
                ++result.succeeded;
                recordNotifyDir(ParentDirOfPath(src));
                recordNotifyDir(cleanDest);
                continue;
            }
            if (outcome == FastMoveOutcome::Locked) {
                ++result.failed;
                ++result.lockedFailed;
                continue;
            }
            if (outcome == FastMoveOutcome::AccessDenied) {
                ++result.failed;
                ++result.accessDeniedFailed;
                continue;
            }
            if (outcome == FastMoveOutcome::Cancelled) {
                ++result.failed;
                break;
            }
        }

        reserved.push_back(targetPath);
        shellBatch.push_back(PendingShellOp{src, targetPath, targetName, itemCopy, publicDesktopCopy});
    }

    if (!shellBatch.empty()) {
        winrt::com_ptr<IFileOperation> op = (!haveDestItem || (cancel && cancel->load(std::memory_order_relaxed)))
                                                ? winrt::com_ptr<IFileOperation>{}
                                                : CreateShellFileOperation();
        if (!op) {
            result.failed += int(shellBatch.size());
        } else {
            std::vector<PendingShellOp> queued;
            queued.reserve(shellBatch.size());
            for (const PendingShellOp& item : shellBatch) {
                winrt::com_ptr<IShellItem> srcItem;
                if (FAILED(SHCreateItemFromParsingName(item.src.c_str(), nullptr, IID_PPV_ARGS(srcItem.put()))) || !srcItem) {
                    ++result.failed;
                    continue;
                }
                const HRESULT hrQueue = item.copy ? op->CopyItem(srcItem.get(), destItem.get(), item.targetName.c_str(), nullptr)
                                                  : op->MoveItem(srcItem.get(), destItem.get(), item.targetName.c_str(), nullptr);
                if (FAILED(hrQueue)) {
                    ++result.failed;
                    continue;
                }
                queued.push_back(item);
            }
            if (!queued.empty()) {
                DWORD cookie = 0;
                bool advised = false;
                if (cancel) {
                    auto sink = winrt::make_self<CancelProgressSink>(cancel);
                    advised = SUCCEEDED(op->Advise(sink.get(), &cookie));
                }
                (void)op->PerformOperations();
                if (advised)
                    op->Unadvise(cookie);
                for (const PendingShellOp& item : queued) {
                    const bool destReady = PathExists(item.targetPath);
                    const bool srcGone = item.copy || !PathExists(item.src);
                    if (destReady && srcGone) {
                        result.destPaths.push_back(item.targetPath);
                        ++result.succeeded;
                        if (item.publicDesktopCopy)
                            ++result.publicDesktopCopied;
                        if (!item.copy)
                            recordNotifyDir(ParentDirOfPath(item.src));
                        recordNotifyDir(cleanDest);
                    } else {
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
            }
        }
    }

    if (!notifyDirs.empty())
        NotifyShellDirsUpdated(notifyDirs);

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

bool RemoveEmptyBoxDirectory(const std::wstring& dir)
{
    const std::wstring clean = NormalizeBoxFolderPath(dir);
    if (clean.empty() || IsDriveRoot(clean) || IsSamePath(clean, UserDesktopDir()))
        return false;
    const DWORD attrs = GetFileAttributesW(clean.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return false;

    std::vector<std::wstring> autoMetadata;
    bool hasOther = false;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW(JoinPath(clean, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..")
                continue;
            const std::wstring folded = FoldCase(name);
            const bool isMeta = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 && (folded == L"desktop.ini" || folded == L"thumbs.db");
            if (!isMeta) {
                hasOther = true;
                break;
            }
            autoMetadata.push_back(JoinPath(clean, name));
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    if (hasOther)
        return false;
    for (const std::wstring& meta : autoMetadata) {
        SetFileAttributesW(meta.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(meta.c_str());
    }
    if (!RemoveDirectoryW(clean.c_str()))
        return false;
    SHChangeNotify(SHCNE_RMDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, clean.c_str(), nullptr);
    NotifyShellDirsUpdated({ParentDirOfPath(clean)});
    return true;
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
            continue; // User removed or moved the file while Atrium was closed.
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
