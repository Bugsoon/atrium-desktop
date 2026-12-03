// Real-folder file box enumeration, safe shell transfers, and folder watching.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace atrium {

enum class BoxSortMode { Name, Modified, Kind };

struct BoxFileEntry {
    std::wstring name;
    std::wstring displayName;
    std::wstring fullPath;
    std::wstring extension;
    bool isDir = false;
    bool isShortcut = false;
    uint64_t modified = 0;
    uint64_t size = 0;
};

struct BoxTransferResult {
    int succeeded = 0;
    int failed = 0;
    int lockedFailed = 0;
    int accessDeniedFailed = 0;
    int publicDesktopCopied = 0;
    std::vector<std::wstring> destPaths;
};

struct StashedBoxItem {
    std::wstring desktopName;
    std::wstring boxName;
};

struct BoxStashResult {
    int moved = 0;
    int skipped = 0;
    std::vector<StashedBoxItem> items;
};

struct BoxRestoreResult {
    int succeeded = 0;
    int failed = 0;
    std::vector<std::wstring> destPaths;
    std::vector<StashedBoxItem> remainingItems;
};

BoxSortMode ParseBoxSortMode(std::wstring_view text);
const wchar_t* BoxSortModeName(BoxSortMode mode);

std::wstring UserDesktopDir();
std::wstring PublicDesktopDir();
bool IsDesktopDirectoryPath(std::wstring_view dir, std::wstring_view userDesktop, std::wstring_view publicDesktop);
bool ShouldPreferShellMove(std::wstring_view srcPath, std::wstring_view destDir, std::wstring_view userDesktop, std::wstring_view publicDesktop);
std::wstring ResolveManagedBoxesRoot(std::wstring_view desktopDir, std::wstring_view documentsDir, const std::vector<std::wstring>& syncRoots = {});
std::wstring AtriumBoxesRootDir();

std::wstring NormalizeBoxFolderPath(std::wstring_view path);
std::wstring NormalizePathCompare(std::wstring_view path);
bool IsSamePath(std::wstring_view a, std::wstring_view b);
bool IsSubPathOrEqual(std::wstring_view candidate, std::wstring_view parent);
bool IsSafeFileNameSegment(std::wstring_view name);
std::wstring ParentDirOfPath(std::wstring_view path);
std::wstring FileNameOfPath(std::wstring_view path);

std::wstring SanitizeBoxFolderName(std::wstring_view raw);
std::wstring UniqueFolderPath(const std::wstring& parentDir, std::wstring_view desiredName);
std::wstring UniqueChildPath(const std::wstring& destDir, const std::wstring& fileName, const std::vector<std::wstring>* extraReserved = nullptr);

bool EnsureDirectoryTree(const std::wstring& dir);
bool RemoveEmptyBoxDirectory(const std::wstring& dir);
std::wstring EnsureManagedBoxDir(std::wstring_view title, const std::wstring& rootOverride = {});
bool SafeAtomicCrossVolumeMoveFile(const std::wstring& src, const std::wstring& targetPath, const std::atomic<bool>* cancel = nullptr,
                                   DWORD* outError = nullptr);

std::vector<BoxFileEntry> EnumerateBoxFolder(const std::wstring& folder, BoxSortMode sort = BoxSortMode::Name, bool includeHidden = false);

BoxTransferResult TransferFilesToFolder(const std::vector<std::wstring>& sources, const std::wstring& destDir, bool copy,
                                        const std::atomic<bool>* cancel = nullptr);
bool RecycleFile(const std::wstring& path, const std::atomic<bool>* cancel = nullptr);
BoxTransferResult ReturnFolderFilesToDesktop(const std::wstring& folder, const std::wstring& desktopOverride = {}, bool removeEmptyFolder = false,
                                             const std::atomic<bool>* cancel = nullptr);
BoxTransferResult ReturnNamedFilesToDesktop(const std::wstring& folder, const std::vector<std::wstring>& names, const std::wstring& desktopOverride = {},
                                            bool removeEmptyFolder = false, const std::atomic<bool>* cancel = nullptr);
BoxStashResult StashNamedFilesToDesktop(const std::wstring& folder, const std::vector<std::wstring>& names, const std::wstring& desktopOverride = {});
BoxStashResult StashFolderFilesToDesktop(const std::wstring& folder, const std::wstring& desktopOverride = {});
BoxRestoreResult RestoreBoxFilesFromDesktop(const std::wstring& folder, const std::vector<StashedBoxItem>& items, const std::wstring& desktopOverride = {});

class FileBoxWatch {
public:
    FileBoxWatch() = default;
    ~FileBoxWatch();
    FileBoxWatch(const FileBoxWatch&) = delete;
    FileBoxWatch& operator=(const FileBoxWatch&) = delete;

    bool Start(const std::wstring& folder, std::function<void()> onChange);
    void Stop();
    const std::wstring& Folder() const { return folder_; }
    bool Active() const { return dirHandle_ != INVALID_HANDLE_VALUE && thread_.joinable(); }

private:
    void Run();

    std::wstring folder_;
    std::function<void()> onChange_;
    HANDLE dirHandle_ = INVALID_HANDLE_VALUE;
    HANDLE stopEvent_ = nullptr;
    HANDLE ioEvent_ = nullptr;
    HANDLE readyEvent_ = nullptr;
    std::vector<DWORD> buffer_;
    OVERLAPPED overlapped_{};
    std::thread thread_;
};

} // namespace atrium
