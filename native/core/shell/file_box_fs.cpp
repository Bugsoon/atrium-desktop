// Real-folder file box path helpers, directory lifecycle, and folder enumeration.

#include "shell/file_box_fs.h"

#include "win32_path.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cwctype>

namespace atrium {

namespace {

bool IsSlash(wchar_t ch) { return ch == L'\\' || ch == L'/'; }

bool IsWhitespace(wchar_t ch) { return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n'; }

bool HasDriveLetter(std::wstring_view p) { return p.size() >= 2 && std::iswalpha(static_cast<wint_t>(p[0])) != 0 && p[1] == L':'; }

bool SameDriveLetter(std::wstring_view a, std::wstring_view b)
{
    return HasDriveLetter(a) && HasDriveLetter(b) && std::towupper(static_cast<wint_t>(a[0])) == std::towupper(static_cast<wint_t>(b[0]));
}

bool IsDriveRoot(std::wstring_view p) { return p.size() == 3 && std::iswalpha(static_cast<wint_t>(p[0])) != 0 && p[1] == L':' && IsSlash(p[2]); }

bool IsReservedWindowsName(std::wstring_view name)
{
    std::wstring upper(name);
    for (wchar_t& ch : upper)
        ch = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(ch)));
    static constexpr const wchar_t* kReserved[] = {
        L"CON",  L"PRN",  L"AUX",  L"NUL",  L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7",
        L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9",
    };
    return std::ranges::any_of(kReserved, [&](const wchar_t* r) { return upper == r; });
}

bool PathExists(const std::wstring& path) { return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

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

std::wstring ExtensionLower(std::wstring_view fileName, bool isDir)
{
    if (isDir)
        return {};
    const size_t dot = fileName.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= fileName.size())
        return {};
    return FoldCase(std::wstring(fileName.substr(dot)));
}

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
    std::wstring preferred = ResolveManagedBoxesRoot(UserDesktopDir(), docs, syncRoots);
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
    if (nc.size() <= np.size() || !nc.starts_with(np))
        return false;
    return np.back() == L'\\' || nc[np.size()] == L'\\';
}

bool IsSafeFileNameSegment(std::wstring_view name)
{
    if (name.empty() || name == L"." || name == L"..")
        return false;
    return std::ranges::all_of(name, [](wchar_t ch) { return ch != L'\\' && ch != L'/' && ch != L':'; });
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
    std::wstring fallback = JoinPath(baseParent, baseName + L" (" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L"-" +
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
        return std::ranges::any_of(*extraReserved, [&](const std::wstring& reserved) { return NormalizePathCompare(reserved) == np; });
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
    std::wstring fallback = JoinPath(baseDir, stem + L" (" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L"-" +
                                                  std::to_wstring(fallbackSeq.fetch_add(1, std::memory_order_relaxed)) + L")" + ext);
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

    std::ranges::sort(entries, [sort](const BoxFileEntry& a, const BoxFileEntry& b) {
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
    const std::wstring parent = ParentDirOfPath(clean);
    if (!parent.empty())
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, parent.c_str(), nullptr);
    return true;
}

} // namespace atrium
