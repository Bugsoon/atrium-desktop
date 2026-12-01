#include "shell/folder_stacks.h"

#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace atrium;

namespace {

bool Require(bool condition, const char* message)
{
    if (condition)
        return true;
    std::cerr << message << '\n';
    return false;
}

bool CheckNormalize()
{
    return Require(NormalizeFolderPath(L"").empty(), "empty path stays empty") &&
           Require(NormalizeFolderPath(L"   \t\r\n  ").empty(), "whitespace-only path becomes empty") &&
           Require(NormalizeFolderPath(L"  C:\\Users\\Alice\\  ") == L"C:\\Users\\Alice", "trims whitespace and trailing backslash") &&
           Require(NormalizeFolderPath(L"C:\\Users\\Alice\\\\\\") == L"C:\\Users\\Alice", "strips multiple trailing backslashes") &&
           Require(NormalizeFolderPath(L"D:/Work/Projects/") == L"D:/Work/Projects", "strips trailing forward slash") &&
           Require(NormalizeFolderPath(L"C:\\") == L"C:\\", "preserves drive root backslash") &&
           Require(NormalizeFolderPath(L"C:\\\\\\") == L"C:\\", "collapses extra slashes on drive root") &&
           Require(NormalizeFolderPath(L"C:/") == L"C:/", "preserves drive root forward slash") &&
           Require(NormalizeFolderPath(L"\\\\?\\C:\\") == L"\\\\?\\C:\\", "preserves extended drive root") &&
           Require(NormalizeFolderPath(L"\\\\?\\C:\\dir ") == L"\\\\?\\C:\\dir ", "preserves trailing space in extended path") &&
           Require(NormalizeFolderPath(L"\\\\?\\C:\\dir \\") == L"\\\\?\\C:\\dir ", "strips trailing slash while keeping trailing space in extended path") &&
           Require(NormalizeFolderPath(L"\\\\?\\UNC\\server\\share ") == L"\\\\?\\UNC\\server\\share ", "preserves trailing space in extended UNC path") &&
           Require(NormalizeFolderPath(L"\\") == L"\\", "preserves single root slash") &&
           Require(NormalizeFolderPath(L"  \\\\server\\share\\  ") == L"\\\\server\\share", "strips trailing slash from UNC share");
}

bool CheckDedupe()
{
    if (!Require(DedupeFolders({}, 8).empty(), "empty input yields empty output"))
        return false;
    if (!Require(DedupeFolders({L"C:\\Temp"}, 0).empty(), "maxCount 0 yields empty output"))
        return false;

    const std::vector<std::wstring> raw = {
        L"   ", L"  C:\\Users\\Docs\\ ", L"c:\\users\\docs", L"C:/Users/Docs/", L"D:\\Projects\\", L"C:\\Übung", L"c:\\übung\\", L"E:\\Extra",
    };
    const std::vector<std::wstring> deduped = DedupeFolders(raw, 8);
    if (!Require(deduped.size() == 4, "dedupe keeps 4 unique folders"))
        return false;
    if (!Require(deduped[0] == L"C:\\Users\\Docs" && deduped[1] == L"D:\\Projects" && deduped[2] == L"C:\\Übung" && deduped[3] == L"E:\\Extra",
                 "dedupe preserves first normalized occurrence"))
        return false;

    const std::vector<std::wstring> trailingSpace = DedupeFolders({L"\\\\?\\C:\\dir ", L"\\\\?\\C:\\dir"}, 8);
    if (!Require(trailingSpace.size() == 2 && trailingSpace[0] == L"\\\\?\\C:\\dir " && trailingSpace[1] == L"\\\\?\\C:\\dir",
                 "dedupe keeps trailing-space extended path distinct"))
        return false;

    const std::vector<std::wstring> capped = DedupeFolders(raw, 2);
    return Require(capped.size() == 2 && capped[0] == L"C:\\Users\\Docs" && capped[1] == L"D:\\Projects", "dedupe truncates to maxCount");
}

std::vector<StackFolder> WaitForSnapshot(FolderStackModel& model)
{
    std::vector<StackFolder> snap;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        snap = model.Snapshot();
        if (!snap.empty())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return snap;
}

bool CheckModelRemoteAndMissing()
{
    FolderStackModel model(nullptr, 0);
    model.SetFolders({L"\\\\nonexistent-server\\share\\docs\\", L"\\\\NONEXISTENT-SERVER\\SHARE\\DOCS", L"C:\\__atrium_missing_folder_test__\\"},
                     {L"\\\\nonexistent-server\\share\\deck.pptx", L"C:\\__atrium_missing_file_test__.pdf"}, 32);

    const std::vector<StackFolder> snap = WaitForSnapshot(model);

    return Require(snap.size() == 4, "model resolves folders and files") &&
           Require(snap[0].path == L"\\\\nonexistent-server\\share\\docs" && snap[0].name == L"docs" && !snap[0].missing && !snap[0].isFile &&
                       snap[0].icon.Empty(),
                   "remote path skips disk probe and uses tail segment") &&
           Require(snap[1].path == L"C:\\__atrium_missing_folder_test__" && snap[1].name == L"__atrium_missing_folder_test__" && snap[1].missing &&
                       !snap[1].isFile,
                   "missing local path marks missing and keeps tail name") &&
           Require(snap[2].path == L"\\\\nonexistent-server\\share\\deck.pptx" && snap[2].name == L"deck" && !snap[2].missing && snap[2].isFile &&
                       snap[2].icon.Empty(),
                   "remote file strips extension and sets isFile") &&
           Require(snap[3].path == L"C:\\__atrium_missing_file_test__.pdf" && snap[3].name == L"__atrium_missing_file_test__" && snap[3].missing &&
                       snap[3].isFile,
                   "missing local file marks missing and strips extension");
}

bool CheckModelTrailingSpace()
{
    FolderStackModel model(nullptr, 0);
    model.SetFolders({L"\\\\?\\C:\\__atrium_missing_space_dir "}, {L"\\\\?\\C:\\__atrium_missing_space_file "}, 32);

    const std::vector<StackFolder> snap = WaitForSnapshot(model);

    return Require(snap.size() == 2, "model resolves trailing-space extended entries") &&
           Require(snap[0].path == L"\\\\?\\C:\\__atrium_missing_space_dir " && snap[0].name == L"__atrium_missing_space_dir " && snap[0].missing &&
                       !snap[0].isFile,
                   "extended folder path preserves trailing space in path and fallback name") &&
           Require(snap[1].path == L"\\\\?\\C:\\__atrium_missing_space_file " && snap[1].name == L"__atrium_missing_space_file " && snap[1].missing &&
                       snap[1].isFile,
                   "extended file path preserves trailing space in path and stem");
}

bool CheckShellFriendlyPath()
{
    const std::wstring longDrive = L"\\\\?\\C:\\" + std::wstring(260, L'a');
    const std::wstring longUnc = L"\\\\?\\UNC\\server\\share\\" + std::wstring(250, L'b');
    return Require(ShellFriendlyPath(L"").empty(), "empty path stays empty") && Require(ShellFriendlyPath(L"C:\\") == L"C:\\", "preserves drive root C:\\") &&
           Require(ShellFriendlyPath(L"D:/") == L"D:\\", "converts D:/ to D:\\") &&
           Require(ShellFriendlyPath(LR"(\\?\E:\)") == L"E:\\", R"(strips \\?\ from normal drive root)") &&
           Require(ShellFriendlyPath(LR"(\\?\UNC\server\share\)") == L"\\\\server\\share", R"(strips \\?\UNC\ from normal UNC path)") &&
           Require(ShellFriendlyPath(LR"(\\?\C:\dir.\)") == LR"(\\?\C:\dir.)", R"(preserves \\?\ when component ends with dot)") &&
           Require(ShellFriendlyPath(LR"(\\?\C:\dir )") == LR"(\\?\C:\dir )", R"(preserves \\?\ and trailing space on final component)") &&
           Require(ShellFriendlyPath(LR"(\\?\C:\dir \sub)") == LR"(\\?\C:\dir \sub)", R"(preserves \\?\ when component ends with space)") &&
           Require(ShellFriendlyPath(LR"(\\?\UNC\server\share.\)") == LR"(\\?\UNC\server\share.)", R"(preserves \\?\UNC\ when component ends with dot)") &&
           Require(ShellFriendlyPath(LR"(\\?\UNC\server\share )") == LR"(\\?\UNC\server\share )",
                   R"(preserves \\?\UNC\ and trailing space on final component)") &&
           Require(ShellFriendlyPath(longDrive) == longDrive, R"(preserves \\?\ when stripped path >= MAX_PATH)") &&
           Require(ShellFriendlyPath(longUnc) == longUnc, R"(preserves \\?\UNC\ when stripped path >= MAX_PATH)") &&
           Require(ShellFriendlyPath(L"C:\\Users\\My Docs\\") == L"C:\\Users\\My Docs", "trims trailing slash on My Docs") &&
           Require(ShellFriendlyPath(L"D:\\Foo, Bar") == L"D:\\Foo, Bar", "preserves comma path") &&
           Require(ShellFriendlyPath(L"\\\\server\\share\\") == L"\\\\server\\share", "trims trailing slash on UNC share");
}

bool CheckExplorerArg()
{
    return Require(FormatExplorerFolderArg(L"").empty(), "empty path produces empty arg") &&
           Require(FormatExplorerFolderArg(L"C:\\") == L"C:\\", "#249: drive root C:\\ stays unquoted without doubled slash") &&
           Require(FormatExplorerFolderArg(L"D:/") == L"D:\\", "#249: forward-slash drive root normalizes to D:\\") &&
           Require(FormatExplorerFolderArg(LR"(\\?\E:\)") == L"E:\\", R"(#249: extended drive root strips \\?\ and stays unquoted)") &&
           Require(FormatExplorerFolderArg(LR"(\\?\UNC\server\share\)") == LR"("\\server\share")",
                   R"(#249: extended UNC path strips \\?\UNC\ and stays quoted)") &&
           Require(FormatExplorerFolderArg(LR"(\\?\C:\dir.\)") == LR"("\\?\C:\dir.")", R"(#249: trailing-dot extended path keeps \\?\ and stays quoted)") &&
           Require(FormatExplorerFolderArg(LR"(\\?\C:\dir )") == LR"("\\?\C:\dir ")", R"(trailing-space extended path keeps \\?\ and trailing space quoted)") &&
           Require(FormatExplorerFolderArg(L"C:\\Users\\My Docs\\") == LR"("C:\Users\My Docs")", "quoted folder trims trailing slash") &&
           Require(FormatExplorerFolderArg(L"D:\\Foo, Bar") == LR"("D:\Foo, Bar")", "comma path stays quoted") &&
           Require(FormatExplorerFolderArg(L"\\\\server\\share\\") == LR"("\\server\share")", "UNC share stays quoted");
}

} // namespace

int main()
{
    if (!CheckNormalize() || !CheckDedupe() || !CheckModelRemoteAndMissing() || !CheckModelTrailingSpace() || !CheckShellFriendlyPath() || !CheckExplorerArg())
        return 1;
    std::cout << "folder stacks: all checks passed\n";
    return 0;
}
