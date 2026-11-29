// Directory change watcher for FileBox real folders.

#include "shell/file_box_fs.h"

namespace atrium {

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
