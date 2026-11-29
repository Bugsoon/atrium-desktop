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

winrt::com_ptr<IFileOperation> CreateShellFileOperation()
{
    winrt::com_ptr<IFileOperation> op;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(op.put()))))
        return {};
    if (FAILED(op->SetOperationFlags(FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI | FOF_SILENT)))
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

std::wstring PublicDesktopDir() { return KnownFolderString(FOLDERID_PublicDesktop); }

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

bool TryFastMove(const std::wstring& src, const std::wstring& targetPath, DWORD srcAttrs)
{
    const bool isDir = (srcAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (MoveFileExW(src.c_str(), targetPath.c_str(), 0)) {
        NotifyShellMoved(src, targetPath, isDir);
        return true;
    }
    if (GetLastError() == ERROR_NOT_SAME_DEVICE && !isDir && (srcAttrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad)) {
            const uint64_t bytes = (uint64_t(fad.nFileSizeHigh) << 32) | uint64_t(fad.nFileSizeLow);
            if (bytes <= 32ull * 1024ull * 1024ull && MoveFileExW(src.c_str(), targetPath.c_str(), MOVEFILE_COPY_ALLOWED)) {
                NotifyShellMoved(src, targetPath, false);
                return true;
            }
        }
    }
    return false;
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

std::wstring ResolveManagedBoxesRoot(std::wstring_view desktopDir, std::wstring_view documentsDir)
{
    const std::wstring desktop = NormalizeBoxFolderPath(desktopDir);
    const std::wstring docs = NormalizeBoxFolderPath(documentsDir);
    if (!desktop.empty() && HasDriveLetter(desktop) && (docs.empty() || !SameDriveLetter(desktop, docs))) {
        const std::wstring parent = ParentDirOfPath(desktop);
        if (!parent.empty())
            return JoinPath(parent, L"Atrium Boxes");
    }
    return docs.empty() ? std::wstring{} : JoinPath(docs, L"Atrium Boxes");
}

std::wstring AtriumBoxesRootDir()
{
    const std::wstring docs = KnownFolderString(FOLDERID_Documents);
    const std::wstring preferred = ResolveManagedBoxesRoot(UserDesktopDir(), docs);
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
    return candidate;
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
    return candidate;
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

std::vector<BoxFileEntry> EnumerateBoxFolder(const std::wstring& folder, BoxSortMode sort)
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
        if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0)
            continue;
        const std::wstring folded = FoldCase(fileName);
        if (folded == L"desktop.ini" || folded == L"thumbs.db")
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
    };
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
        if (!copy && IsSamePath(ParentDirOfPath(src), cleanDest))
            continue;

        const std::wstring fileName = FileNameOfPath(src);
        const std::wstring targetPath = UniqueChildPath(cleanDest, fileName, &reserved);
        const std::wstring targetName = FileNameOfPath(targetPath);

        if (!copy && TryFastMove(src, targetPath, srcAttrs)) {
            reserved.push_back(targetPath);
            result.destPaths.push_back(targetPath);
            ++result.succeeded;
            recordNotifyDir(ParentDirOfPath(src));
            recordNotifyDir(cleanDest);
            continue;
        }

        reserved.push_back(targetPath);
        shellBatch.push_back(PendingShellOp{src, targetPath, targetName});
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
                const HRESULT hrQueue = copy ? op->CopyItem(srcItem.get(), destItem.get(), item.targetName.c_str(), nullptr)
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
                const HRESULT hrPerf = op->PerformOperations();
                if (advised)
                    op->Unadvise(cookie);
                BOOL aborted = FALSE;
                const bool anyAborted = SUCCEEDED(op->GetAnyOperationsAborted(&aborted)) && aborted;
                const bool okAll = SUCCEEDED(hrPerf) && !anyAborted && (!cancel || !cancel->load(std::memory_order_relaxed));
                for (const PendingShellOp& item : queued) {
                    const bool destReady = PathExists(item.targetPath);
                    const bool srcGone = copy || !PathExists(item.src);
                    if (okAll && destReady && srcGone) {
                        result.destPaths.push_back(item.targetPath);
                        ++result.succeeded;
                        if (!copy)
                            recordNotifyDir(ParentDirOfPath(item.src));
                        recordNotifyDir(cleanDest);
                    } else {
                        ++result.failed;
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
    winrt::com_ptr<IFileOperation> op = CreateShellFileOperation();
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
    const std::wstring desktop = desktopOverride.empty() ? UserDesktopDir() : NormalizeBoxFolderPath(desktopOverride);
    if (cleanFolder.empty() || desktop.empty() || IsSamePath(cleanFolder, desktop))
        return {};

    const std::vector<BoxFileEntry> entries = EnumerateBoxFolder(cleanFolder, BoxSortMode::Name);
    std::vector<std::wstring> sources;
    sources.reserve(entries.size());
    for (const auto& e : entries)
        sources.push_back(e.fullPath);

    BoxTransferResult res = TransferFilesToFolder(sources, desktop, false, cancel);
    const bool cancelled = cancel && cancel->load(std::memory_order_relaxed);
    if (removeEmptyFolder && !cancelled && res.failed == 0 && EnumerateBoxFolder(cleanFolder, BoxSortMode::Name).empty())
        RemoveDirectoryW(cleanFolder.c_str());
    return res;
}

FileBoxWatch::~FileBoxWatch() { Stop(); }

bool FileBoxWatch::Start(const std::wstring& folder, std::function<void()> onChange)
{
    Stop();
    const std::wstring clean = NormalizeBoxFolderPath(folder);
    if (clean.empty() || !onChange)
        return false;

    const HANDLE dir = CreateFileW(clean.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (dir == INVALID_HANDLE_VALUE)
        return false;

    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE io = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop || !io || !ready) {
        if (stop)
            CloseHandle(stop);
        if (io)
            CloseHandle(io);
        if (ready)
            CloseHandle(ready);
        CloseHandle(dir);
        return false;
    }

    folder_ = clean;
    onChange_ = std::move(onChange);
    dirHandle_ = dir;
    stopEvent_ = stop;
    ioEvent_ = io;
    readyEvent_ = ready;
    buffer_.assign(2048, 0);
    overlapped_ = {};
    overlapped_.hEvent = ioEvent_;
    thread_ = std::thread([this]() { Run(); });
    WaitForSingleObject(readyEvent_, 2000);
    return true;
}

void FileBoxWatch::Stop()
{
    if (stopEvent_)
        SetEvent(stopEvent_);
    if (dirHandle_ != INVALID_HANDLE_VALUE)
        CancelIoEx(dirHandle_, nullptr);
    if (thread_.joinable())
        thread_.join();

    if (dirHandle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(dirHandle_);
        dirHandle_ = INVALID_HANDLE_VALUE;
    }
    if (readyEvent_) {
        CloseHandle(readyEvent_);
        readyEvent_ = nullptr;
    }
    if (ioEvent_) {
        CloseHandle(ioEvent_);
        ioEvent_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    buffer_.clear();
    overlapped_ = {};
    onChange_ = nullptr;
    folder_.clear();
}

void FileBoxWatch::Run()
{
    constexpr DWORD kFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
    bool signaledReady = false;
    auto markReady = [&] {
        if (!signaledReady && readyEvent_) {
            signaledReady = true;
            SetEvent(readyEvent_);
        }
    };

    while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
        ResetEvent(ioEvent_);
        overlapped_ = {};
        overlapped_.hEvent = ioEvent_;
        DWORD bytes = 0;
        const BOOL ok =
            ReadDirectoryChangesW(dirHandle_, buffer_.data(), DWORD(buffer_.size() * sizeof(DWORD)), FALSE, kFilter, &bytes, &overlapped_, nullptr);
        if (!ok && GetLastError() != ERROR_IO_PENDING) {
            markReady();
            break;
        }
        markReady();

        const HANDLE handles[2] = {stopEvent_, ioEvent_};
        bool ioDone = false;
        while (!ioDone) {
            const DWORD w = WaitForMultipleObjects(2, handles, FALSE, 250);
            if (w == WAIT_OBJECT_0) {
                CancelIoEx(dirHandle_, &overlapped_);
                DWORD dummy = 0;
                GetOverlappedResult(dirHandle_, &overlapped_, &dummy, TRUE);
                return;
            }
            if (w == WAIT_OBJECT_0 + 1) {
                ioDone = true;
                break;
            }
            if (w != WAIT_TIMEOUT) {
                CancelIoEx(dirHandle_, &overlapped_);
                DWORD dummy = 0;
                GetOverlappedResult(dirHandle_, &overlapped_, &dummy, TRUE);
                return;
            }
        }
        if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
            CancelIoEx(dirHandle_, &overlapped_);
            DWORD dummy = 0;
            GetOverlappedResult(dirHandle_, &overlapped_, &dummy, TRUE);
            return;
        }

        DWORD transferred = 0;
        if (!GetOverlappedResult(dirHandle_, &overlapped_, &transferred, FALSE)) {
            if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0)
                return;
            if (onChange_)
                onChange_();
            break;
        }

        if (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0 && onChange_)
            onChange_();
    }
    markReady();
}

} // namespace atrium
