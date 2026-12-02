#include "shell/file_box_fs.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

using namespace atrium;

namespace {

bool Require(bool condition, const char* message)
{
    if (condition)
        return true;
    std::cerr << "FAIL: " << message << '\n';
    return false;
}

struct TempDirGuard {
    std::filesystem::path root;
    explicit TempDirGuard(const std::wstring& prefix)
    {
        std::error_code ec;
        const auto base = std::filesystem::temp_directory_path(ec);
        const DWORD pid = GetCurrentProcessId();
        const ULONGLONG tick = GetTickCount64();
        root = base / (prefix + L"_" + std::to_wstring(pid) + L"_" + std::to_wstring(tick));
        std::filesystem::create_directories(root, ec);
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
    ~TempDirGuard()
    {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

void WriteSampleFile(const std::filesystem::path& p, const std::string& bytes)
{
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), std::streamsize(bytes.size()));
}

bool TestBoxFolderNamingAndTransfers()
{
    TempDirGuard tmp(L"atrium_filebox_fs_test");
    if (!Require(SanitizeBoxFolderName(L"CON") == L"CON Box", "reserved CON name guarded") ||
        !Require(SanitizeBoxFolderName(L"Work: 2026/Q4?") == L"Work_ 2026_Q4_", "illegal chars sanitized") ||
        !Require(SanitizeBoxFolderName(L"   ") == L"File Box", "empty name falls back to File Box")) {
        return false;
    }

    const std::wstring boxesRoot = (tmp.root / L"Boxes").wstring();
    const std::wstring boxA = EnsureManagedBoxDir(L"Work", boxesRoot);
    const std::wstring boxA2 = EnsureManagedBoxDir(L"Work", boxesRoot);
    if (!Require(!boxA.empty() && !boxA2.empty() && !IsSamePath(boxA, boxA2) && boxA2.find(L"Work (2)") != std::wstring::npos,
                 "duplicate box titles receive unique suffix folders")) {
        return false;
    }

    const std::wstring srcDir = (tmp.root / L"Desktop").wstring();
    EnsureDirectoryTree(srcDir);
    EnsureDirectoryTree((tmp.root / L"Desktop\\SubFolder").wstring());
    WriteSampleFile(std::filesystem::path(srcDir) / L"App.url", "[InternetShortcut]\r\nURL=https://example.com\r\n");
    WriteSampleFile(std::filesystem::path(srcDir) / L"Photo.png", "pngdata");
    WriteSampleFile(std::filesystem::path(srcDir) / L"Report10.txt", "ten");
    WriteSampleFile(std::filesystem::path(srcDir) / L"Report2.txt", "two");
    WriteSampleFile(std::filesystem::path(srcDir) / L"desktop.ini", "system");
    SetFileAttributesW((std::filesystem::path(srcDir) / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);

    const auto desktopItems = EnumerateBoxFolder(srcDir, BoxSortMode::Name);
    if (!Require(desktopItems.size() == 5, "desktop enumeration skips hidden desktop.ini and yields 5 items"))
        return false;
    if (!Require(desktopItems[0].isDir && desktopItems[0].displayName == L"SubFolder", "folder sorts first in Name sort") ||
        !Require(desktopItems[1].displayName == L"App" && desktopItems[1].isShortcut, "shortcut strips .url display name") ||
        !Require(desktopItems[2].displayName == L"Photo.png", "Photo follows App") ||
        !Require(desktopItems[3].displayName == L"Report2.txt" && desktopItems[4].displayName == L"Report10.txt",
                 "natural sort orders Report2 before Report10")) {
        return false;
    }

    const std::wstring subBoxDir = (std::filesystem::path(srcDir) / L"ExistingBox").wstring();
    EnsureDirectoryTree(subBoxDir);

    const auto kindSorted = EnumerateBoxFolder(srcDir, BoxSortMode::Kind);
    if (!Require(kindSorted.size() == 6 && kindSorted[0].isDir && kindSorted[1].isDir, "Kind sort groups directories first"))
        return false;

    const std::wstring copySrc = (std::filesystem::path(srcDir) / L"Report2.txt").wstring();
    const BoxTransferResult copy1 = TransferFilesToFolder({copySrc}, boxA, true);
    const BoxTransferResult copy2 = TransferFilesToFolder({copySrc}, boxA, true);
    if (!Require(copy1.succeeded == 1 && copy2.succeeded == 1, "copy into box succeeds twice") ||
        !Require(std::filesystem::exists(copy1.destPaths[0]) && std::filesystem::exists(copy2.destPaths[0]), "both copied files exist") ||
        !Require(copy2.destPaths[0].find(L"Report2 (2).txt") != std::wstring::npos, "conflict copy auto-renames without overwriting")) {
        return false;
    }

    const BoxTransferResult selfGuard = TransferFilesToFolder({srcDir}, subBoxDir, false);
    if (!Require(selfGuard.succeeded == 0 && selfGuard.failed == 1, "moving ancestor folder into its descendant is rejected"))
        return false;

    const std::wstring moveSrc = (std::filesystem::path(srcDir) / L"Report10.txt").wstring();
    const BoxTransferResult moveRes = TransferFilesToFolder({moveSrc}, boxA2, false);
    if (!Require(moveRes.succeeded == 1 && !std::filesystem::exists(moveSrc) && std::filesystem::exists(moveRes.destPaths[0]),
                 "move transfers file into box and removes source")) {
        return false;
    }

    const std::wstring fakeDesktop = (tmp.root / L"ReturnTarget").wstring();
    EnsureDirectoryTree(fakeDesktop);
    const BoxTransferResult retRes = ReturnFolderFilesToDesktop(boxA2, fakeDesktop, true);
    return Require(retRes.succeeded == 1 && !std::filesystem::exists(boxA2) && std::filesystem::exists(std::filesystem::path(fakeDesktop) / L"Report10.txt"),
                   "ReturnFolderFilesToDesktop moves items back and removes empty box directory");
}

bool TestBatchTransfersAndRootResolution()
{
    TempDirGuard tmp(L"atrium_filebox_batch_test");
    const std::wstring srcDir = (tmp.root / L"Desktop").wstring();
    EnsureDirectoryTree(srcDir);

    const std::filesystem::path nestedDirSrc = std::filesystem::path(srcDir) / L"NestedTree";
    EnsureDirectoryTree((nestedDirSrc / L"Sub").wstring());
    WriteSampleFile(nestedDirSrc / L"Sub\\Leaf.txt", "leafdata");
    const std::wstring dirDestParent = (tmp.root / L"DirDest").wstring();
    EnsureDirectoryTree(dirDestParent);
    const BoxTransferResult dirMove = TransferFilesToFolder({nestedDirSrc.wstring()}, dirDestParent, false);
    if (!Require(dirMove.succeeded == 1 && !std::filesystem::exists(nestedDirSrc) &&
                     std::filesystem::exists(std::filesystem::path(dirDestParent) / L"NestedTree\\Sub\\Leaf.txt"),
                 "same-volume directory move relocates tree and preserves nested files")) {
        return false;
    }

    const std::filesystem::path cancelSrc = std::filesystem::path(srcDir) / L"CancelCheck.txt";
    WriteSampleFile(cancelSrc, "keep");
    const std::filesystem::path cancelDestDir = tmp.root / L"CancelDest";
    EnsureDirectoryTree(cancelDestDir.wstring());
    std::atomic<bool> cancel{true};
    const BoxTransferResult cancelRes = TransferFilesToFolder({cancelSrc.wstring()}, cancelDestDir.wstring(), true, &cancel);
    if (!Require(cancelRes.succeeded == 0 && std::filesystem::exists(cancelSrc) && !std::filesystem::exists(cancelDestDir / L"CancelCheck.txt"),
                 "pre-cancelled transfer aborts without copying source")) {
        return false;
    }

    if (!Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\Desktop", L"C:\\Users\\Alice\\Documents") == L"C:\\Users\\Alice\\Documents\\Atrium Boxes",
                 "same-volume Desktop keeps managed boxes under Documents") ||
        !Require(ResolveManagedBoxesRoot(L"D:\\Desktop", L"C:\\Users\\Alice\\Documents") == L"D:\\Atrium Boxes",
                 "cross-volume Desktop places managed boxes on Desktop drive") ||
        !Require(ResolveManagedBoxesRoot(L"D:\\Users\\Alice\\Desktop", L"C:\\Users\\Alice\\Documents") == L"D:\\Users\\Alice\\Atrium Boxes",
                 "cross-volume Desktop under user dir places Atrium Boxes alongside Desktop")) {
        return false;
    }

    const std::filesystem::path batchSrcA = std::filesystem::path(srcDir) / L"BatchA.txt";
    const std::filesystem::path batchSrcB = std::filesystem::path(srcDir) / L"BatchB.txt";
    WriteSampleFile(batchSrcA, "alpha");
    WriteSampleFile(batchSrcB, "beta");
    const std::filesystem::path batchDest = tmp.root / L"BatchDest";
    EnsureDirectoryTree(batchDest.wstring());
    const BoxTransferResult batchCopy = TransferFilesToFolder({batchSrcA.wstring(), batchSrcB.wstring()}, batchDest.wstring(), true);
    if (!Require(batchCopy.succeeded == 2 && batchCopy.failed == 0 && batchCopy.destPaths.size() == 2 && std::filesystem::exists(batchDest / L"BatchA.txt") &&
                     std::filesystem::exists(batchDest / L"BatchB.txt"),
                 "batched multi-file copy transfers all items cleanly")) {
        return false;
    }

    const std::filesystem::path mixedFile = std::filesystem::path(srcDir) / L"MixedLeaf.txt";
    const std::filesystem::path mixedDir = std::filesystem::path(srcDir) / L"MixedFolder";
    WriteSampleFile(mixedFile, "mixedfile");
    EnsureDirectoryTree((mixedDir / L"Inner").wstring());
    WriteSampleFile(mixedDir / L"Inner\\Item.txt", "nesteditem");
    const std::filesystem::path mixedDest = tmp.root / L"MixedDest";
    EnsureDirectoryTree(mixedDest.wstring());
    const BoxTransferResult mixedMove = TransferFilesToFolder({mixedFile.wstring(), mixedDir.wstring()}, mixedDest.wstring(), false);
    return Require(mixedMove.succeeded == 2 && mixedMove.failed == 0 && !std::filesystem::exists(mixedFile) && !std::filesystem::exists(mixedDir) &&
                       std::filesystem::exists(mixedDest / L"MixedLeaf.txt") && std::filesystem::exists(mixedDest / L"MixedFolder\\Inner\\Item.txt"),
                   "mixed batch move removes both file and directory sources and preserves nested contents");
}

bool TestFileBoxWatch()
{
    TempDirGuard tmp(L"atrium_filebox_watch_test");
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<int> hits{0};

    FileBoxWatch watch;
    if (!Require(watch.Start(tmp.root.wstring(),
                             [&]() {
                                 hits.fetch_add(1);
                                 std::lock_guard lock(mu);
                                 cv.notify_all();
                             }),
                 "FileBoxWatch starts on temp directory")) {
        return false;
    }

    WriteSampleFile(tmp.root / L"hello.txt", "world");
    {
        std::unique_lock lock(mu);
        cv.wait_for(lock, std::chrono::milliseconds(3000), [&]() { return hits.load() > 0; });
    }
    if (!Require(hits.load() > 0, "FileBoxWatch observes newly created file"))
        return false;

    watch.Stop();
    return Require(!watch.Active(), "FileBoxWatch stops cleanly");
}

bool TestStashAndRestoreDesktop()
{
    if (IsSafeFileNameSegment(L"") || IsSafeFileNameSegment(L".") || IsSafeFileNameSegment(L"..") || IsSafeFileNameSegment(L"a\\b") ||
        IsSafeFileNameSegment(L"a/b") || IsSafeFileNameSegment(L"C:x") || !IsSafeFileNameSegment(L"笔记.txt")) {
        return Require(false, "IsSafeFileNameSegment validates segments properly");
    }

    TempDirGuard tmp(L"atrium_filebox_stash_test");
    const std::filesystem::path desktop = tmp.root / L"Desktop";
    const std::filesystem::path box1 = tmp.root / L"Boxes\\Box1";
    const std::filesystem::path box2 = tmp.root / L"Boxes\\Box2";
    EnsureDirectoryTree(desktop.wstring());
    EnsureDirectoryTree(box1.wstring());
    EnsureDirectoryTree(box2.wstring());

    WriteSampleFile(desktop / L"README.md", "existing desktop");
    WriteSampleFile(box1 / L"README.md", "from box 1");
    EnsureDirectoryTree((box1 / L"Docs").wstring());
    WriteSampleFile(box1 / L"Docs\\Plan.txt", "plan");
    WriteSampleFile(box2 / L"README.md", "from box 2");
    WriteSampleFile(box2 / L"DeletedWhileClosed.txt", "transient");

    const BoxStashResult stash1 = StashFolderFilesToDesktop(box1.wstring(), desktop.wstring());
    const BoxStashResult stash2 = StashFolderFilesToDesktop(box2.wstring(), desktop.wstring());
    if (!Require(stash1.moved == 2 && stash1.skipped == 0 && stash2.moved == 2 && stash2.skipped == 0, "stashing both boxes moves all items to desktop") ||
        !Require(std::filesystem::exists(desktop / L"README (2).md") && std::filesystem::exists(desktop / L"README (3).md") &&
                     std::filesystem::exists(desktop / L"Docs\\Plan.txt") && std::filesystem::exists(box1) && std::filesystem::exists(box2) &&
                     EnumerateBoxFolder(box1.wstring(), BoxSortMode::Name).empty() && EnumerateBoxFolder(box2.wstring(), BoxSortMode::Name).empty(),
                 "stashed conflicts auto-rename and keep empty box folders") ||
        !Require(std::filesystem::exists(desktop / L"README.md"), "existing desktop README.md remains untouched")) {
        return false;
    }

    std::error_code ec;
    std::filesystem::remove(desktop / L"DeletedWhileClosed.txt", ec);

    const BoxRestoreResult restore1 = RestoreBoxFilesFromDesktop(box1.wstring(), stash1.items, desktop.wstring());
    const BoxRestoreResult restore2 = RestoreBoxFilesFromDesktop(box2.wstring(), stash2.items, desktop.wstring());
    if (!Require(restore1.succeeded == 2 && restore1.failed == 0 && restore1.remainingItems.empty() && restore2.succeeded == 1 && restore2.failed == 0 &&
                     restore2.remainingItems.empty(),
                 "restore moves surviving stashed items back and skips deleted ones") ||
        !Require(std::filesystem::exists(box1 / L"README.md") && std::filesystem::exists(box1 / L"Docs\\Plan.txt") &&
                     std::filesystem::exists(box2 / L"README.md") && !std::filesystem::exists(desktop / L"README (2).md") &&
                     !std::filesystem::exists(desktop / L"README (3).md"),
                 "restored files regain original box names cleanly")) {
        return false;
    }

    std::ifstream checkDesktop(desktop / L"README.md", std::ios::binary);
    std::ifstream checkBox1(box1 / L"README.md", std::ios::binary);
    std::ifstream checkBox2(box2 / L"README.md", std::ios::binary);
    std::string dBytes, b1Bytes, b2Bytes;
    std::getline(checkDesktop, dBytes);
    std::getline(checkBox1, b1Bytes);
    std::getline(checkBox2, b2Bytes);
    return Require(dBytes == "existing desktop" && b1Bytes == "from box 1" && b2Bytes == "from box 2",
                   "existing desktop and per-box contents stay isolated across stash/restore");
}

bool TestFlatPoolAndSafeDirCleanup()
{
    TempDirGuard tmp(L"atrium_flat_pool_test");
    const std::filesystem::path emptyDir = tmp.root / L"EmptyBox";
    const std::filesystem::path metaOnlyDir = tmp.root / L"MetaOnlyBox";
    const std::filesystem::path guardedDir = tmp.root / L"GuardedBox";
    EnsureDirectoryTree(emptyDir.wstring());
    EnsureDirectoryTree(metaOnlyDir.wstring());
    EnsureDirectoryTree(guardedDir.wstring());
    WriteSampleFile(metaOnlyDir / L"desktop.ini", "ini");
    SetFileAttributesW((metaOnlyDir / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    WriteSampleFile(metaOnlyDir / L"Thumbs.db", "thumbs");
    WriteSampleFile(guardedDir / L"hidden_user.txt", "keepme");
    SetFileAttributesW((guardedDir / L"hidden_user.txt").c_str(), FILE_ATTRIBUTE_HIDDEN);

    if (!Require(RemoveEmptyBoxDirectory(emptyDir.wstring()) && !std::filesystem::exists(emptyDir), "RemoveEmptyBoxDirectory deletes empty dir") ||
        !Require(RemoveEmptyBoxDirectory(metaOnlyDir.wstring()) && !std::filesystem::exists(metaOnlyDir),
                 "RemoveEmptyBoxDirectory removes shell metadata-only dir") ||
        !Require(!RemoveEmptyBoxDirectory(guardedDir.wstring()) && std::filesystem::exists(guardedDir / L"hidden_user.txt"),
                 "RemoveEmptyBoxDirectory preserves dir with hidden user file")) {
        return false;
    }

    const std::filesystem::path desktop = tmp.root / L"Desktop";
    const std::filesystem::path pool = tmp.root / L"Atrium Boxes";
    EnsureDirectoryTree(desktop.wstring());
    EnsureDirectoryTree(pool.wstring());
    WriteSampleFile(pool / L"box1.txt", "one");
    WriteSampleFile(pool / L"box2.txt", "two");
    WriteSampleFile(pool / L"desktop.ini", "ini");
    SetFileAttributesW((pool / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);

    FileBoxWatch watch;
    if (!Require(watch.Start(pool.wstring(), []() {}), "FileBoxWatch attaches to shared flat pool"))
        return false;

    const BoxTransferResult ret1 = ReturnNamedFilesToDesktop(pool.wstring(), {L"box1.txt"}, desktop.wstring(), false);
    if (!Require(ret1.succeeded == 1 && std::filesystem::exists(desktop / L"box1.txt") && std::filesystem::exists(pool / L"box2.txt") &&
                     std::filesystem::exists(pool),
                 "removing first managed box returns only its items and keeps pool for remaining boxes")) {
        return false;
    }

    watch.Stop();
    const BoxTransferResult ret2 = ReturnNamedFilesToDesktop(pool.wstring(), {L"box2.txt"}, desktop.wstring(), true);
    if (!Require(ret2.succeeded == 1 && std::filesystem::exists(desktop / L"box2.txt") && !std::filesystem::exists(pool),
                 "stopping watch before removing last box deletes empty shared pool directory cleanly")) {
        return false;
    }

    EnsureDirectoryTree(pool.wstring());
    WriteSampleFile(desktop / L"Shared.txt", "desktopcopy");
    WriteSampleFile(pool / L"Shared.txt", "inboxa");
    WriteSampleFile(pool / L"KeepInB.txt", "inboxb");
    const BoxStashResult stashA = StashNamedFilesToDesktop(pool.wstring(), {L"Shared.txt"}, desktop.wstring());
    if (!Require(stashA.moved == 1 && std::filesystem::exists(desktop / L"Shared (2).txt") && std::filesystem::exists(pool / L"KeepInB.txt"),
                 "StashNamedFilesToDesktop moves only owned item and auto-renames desktop conflict")) {
        return false;
    }
    const BoxRestoreResult restoreA = RestoreBoxFilesFromDesktop(pool.wstring(), stashA.items, desktop.wstring());
    return Require(restoreA.succeeded == 1 && restoreA.remainingItems.empty() && std::filesystem::exists(pool / L"Shared.txt") &&
                       !std::filesystem::exists(desktop / L"Shared (2).txt") && std::filesystem::exists(desktop / L"Shared.txt"),
                   "RestoreBoxFilesFromDesktop restores box file without clobbering desktop file");
}

bool TestLockedFilesAndAtomicCrossMove()
{
    TempDirGuard tmp(L"atrium_filebox_safety_test");
    const std::filesystem::path srcDir = tmp.root / L"Src";
    const std::filesystem::path dstDir = tmp.root / L"Dst";
    EnsureDirectoryTree(srcDir.wstring());
    EnsureDirectoryTree(dstDir.wstring());

    WriteSampleFile(dstDir / L"Report.pdf", "existing-upper");
    WriteSampleFile(srcDir / L"report.pdf", "incoming-lower");
    const BoxTransferResult caseMove = TransferFilesToFolder({(srcDir / L"report.pdf").wstring()}, dstDir.wstring(), false);
    if (!Require(caseMove.succeeded == 1 && caseMove.failed == 0 && std::filesystem::exists(dstDir / L"Report.pdf") &&
                     std::filesystem::exists(dstDir / L"report (2).pdf"),
                 "case-insensitive collision generates numbered filename without overwriting")) {
        return false;
    }

    const std::filesystem::path lockedFile = srcDir / L"Locked.docx";
    const std::filesystem::path freeFile = srcDir / L"Free.txt";
    WriteSampleFile(lockedFile, "locked-content");
    WriteSampleFile(freeFile, "free-content");
    HANDLE lockHandle = CreateFileW(lockedFile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!Require(lockHandle != INVALID_HANDLE_VALUE, "acquire exclusive handle on test file"))
        return false;

    const BoxTransferResult mixedRes = TransferFilesToFolder({lockedFile.wstring(), freeFile.wstring()}, dstDir.wstring(), false);
    CloseHandle(lockHandle);
    if (!Require(mixedRes.succeeded == 1 && mixedRes.failed == 1 && mixedRes.lockedFailed == 1 && mixedRes.destPaths.size() == 1 &&
                     std::filesystem::exists(lockedFile) && !std::filesystem::exists(dstDir / L"Locked.docx") && !std::filesystem::exists(freeFile) &&
                     std::filesystem::exists(dstDir / L"Free.txt"),
                 "locked file fails safely without losing sibling transfer tracking")) {
        return false;
    }

    const std::filesystem::path atomicSrc = srcDir / L"Atomic.bin";
    const std::filesystem::path atomicDst = dstDir / L"Atomic.bin";
    WriteSampleFile(atomicSrc, "atomic-payload-12345");
    DWORD err = ERROR_SUCCESS;
    if (!Require(SafeAtomicCrossVolumeMoveFile(atomicSrc.wstring(), atomicDst.wstring(), nullptr, &err) && err == ERROR_SUCCESS &&
                     !std::filesystem::exists(atomicSrc) && std::filesystem::exists(atomicDst),
                 "SafeAtomicCrossVolumeMoveFile copies via temp, verifies, renames, and deletes source")) {
        return false;
    }
    WriteSampleFile(atomicSrc, "second-payload");
    if (!Require(!SafeAtomicCrossVolumeMoveFile(atomicSrc.wstring(), atomicDst.wstring(), nullptr, &err) && err == ERROR_ALREADY_EXISTS &&
                     std::filesystem::exists(atomicSrc),
                 "SafeAtomicCrossVolumeMoveFile refuses to overwrite existing destination")) {
        return false;
    }

    const std::filesystem::path roSrc = srcDir / L"ReadOnly.txt";
    const std::filesystem::path roDst = dstDir / L"ReadOnly.txt";
    WriteSampleFile(roSrc, "readonly-payload");
    SetFileAttributesW(roSrc.c_str(), FILE_ATTRIBUTE_READONLY);
    if (!Require(SafeAtomicCrossVolumeMoveFile(roSrc.wstring(), roDst.wstring(), nullptr, &err) && err == ERROR_SUCCESS && !std::filesystem::exists(roSrc) &&
                     std::filesystem::exists(roDst) && (GetFileAttributesW(roDst.c_str()) & FILE_ATTRIBUTE_READONLY) != 0,
                 "SafeAtomicCrossVolumeMoveFile moves read-only file and preserves read-only attribute")) {
        SetFileAttributesW(roSrc.c_str(), FILE_ATTRIBUTE_NORMAL);
        SetFileAttributesW(roDst.c_str(), FILE_ATTRIBUTE_NORMAL);
        return false;
    }
    SetFileAttributesW(roDst.c_str(), FILE_ATTRIBUTE_NORMAL);

    return std::ranges::all_of(std::filesystem::directory_iterator(dstDir), std::filesystem::directory_iterator{}, [](const auto& entry) {
        return Require(!entry.path().filename().wstring().starts_with(L".atrium-tmp-"), "no stray .atrium-tmp files left behind");
    });
}

bool TestHiddenFilesSyncDomainsAndLockedRestore()
{
    TempDirGuard tmp(L"atrium_filebox_domain_test");
    const std::filesystem::path hidBox = tmp.root / L"HiddenBox";
    const std::filesystem::path hidDesk = tmp.root / L"HiddenDesk";
    EnsureDirectoryTree(hidBox.wstring());
    EnsureDirectoryTree(hidDesk.wstring());
    WriteSampleFile(hidBox / L"secret.env", "token=1");
    SetFileAttributesW((hidBox / L"secret.env").c_str(), FILE_ATTRIBUTE_HIDDEN);
    WriteSampleFile(hidBox / L"desktop.ini", "meta");
    SetFileAttributesW((hidBox / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    const BoxTransferResult hidRet = ReturnFolderFilesToDesktop(hidBox.wstring(), hidDesk.wstring(), true);
    if (!Require(hidRet.succeeded == 1 && hidRet.failed == 0 && std::filesystem::exists(hidDesk / L"secret.env") &&
                     !std::filesystem::exists(hidDesk / L"desktop.ini") && !std::filesystem::exists(hidBox),
                 "ReturnFolderFilesToDesktop returns hidden user files while skipping desktop.ini and removing empty box dir")) {
        return false;
    }

    const std::vector<std::wstring> syncRoots = {L"C:\\Users\\Alice\\OneDrive"};
    if (!Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\OneDrive\\Desktop", L"C:\\Users\\Alice\\Documents", syncRoots) ==
                     L"C:\\Users\\Alice\\OneDrive\\Atrium Boxes",
                 "OneDrive Desktop with local Documents keeps Atrium Boxes inside OneDrive") ||
        !Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\Desktop", L"C:\\Users\\Alice\\OneDrive\\Documents", syncRoots) ==
                     L"C:\\Users\\Alice\\Atrium Boxes",
                 "local Desktop with OneDrive Documents keeps Atrium Boxes local alongside Desktop") ||
        !Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\OneDrive\\Desktop", L"C:\\Users\\Alice\\OneDrive\\Documents", syncRoots) ==
                     L"C:\\Users\\Alice\\OneDrive\\Documents\\Atrium Boxes",
                 "Desktop and Documents both inside OneDrive keep Atrium Boxes under OneDrive Documents")) {
        return false;
    }

    const std::filesystem::path stashDesk = tmp.root / L"StashDesk";
    const std::filesystem::path stashBox = tmp.root / L"StashBox";
    EnsureDirectoryTree(stashDesk.wstring());
    EnsureDirectoryTree(stashBox.wstring());
    const std::filesystem::path busyDesktopFile = stashDesk / L"Busy.txt";
    WriteSampleFile(busyDesktopFile, "busy");
    HANDLE busyHandle = CreateFileW(busyDesktopFile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!Require(busyHandle != INVALID_HANDLE_VALUE, "lock stashed desktop file for restore check"))
        return false;
    const BoxRestoreResult failedRestore = RestoreBoxFilesFromDesktop(stashBox.wstring(), {StashedBoxItem{L"Busy.txt", L"Busy.txt"}}, stashDesk.wstring());
    CloseHandle(busyHandle);
    return Require(failedRestore.succeeded == 0 && failedRestore.failed == 1 && failedRestore.remainingItems.size() == 1 &&
                       failedRestore.remainingItems[0].desktopName == L"Busy.txt",
                   "RestoreBoxFilesFromDesktop keeps locked items in remainingItems for retry");
}

} // namespace

int main()
{
    const bool ok = TestBoxFolderNamingAndTransfers() && TestBatchTransfersAndRootResolution() && TestFileBoxWatch() && TestStashAndRestoreDesktop() &&
                    TestFlatPoolAndSafeDirCleanup() && TestLockedFilesAndAtomicCrossMove() && TestHiddenFilesSyncDomainsAndLockedRestore();
    return ok ? 0 : 1;
}
