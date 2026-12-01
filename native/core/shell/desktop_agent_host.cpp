#include "shell/desktop_agent_host.h"

#include "log.h"
#include "settings.h"
#include "shell/desktop_agent_drop.h"
#include "shell/desktop_agent_ipc.h"
#include "shell/pipe_io.h"
#include "shell/process_integrity.h"
#include "shell/tray_host.h"
#include "win32_path.h"

#include <ole2.h>
#include <shellapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace atrium {

namespace {

constexpr wchar_t kHostWindowClass[] = L"AtriumDesktopAgentHost";
constexpr wchar_t kOverlayWindowClass[] = L"AtriumDesktopAgentDropOverlay";
constexpr UINT kMsgTrayNotify = WM_APP + 1;
constexpr UINT kMsgTraySnapshot = WM_APP + 2;
constexpr UINT kMsgTrayYield = WM_APP + 3;
constexpr UINT kMsgRunTasks = WM_APP + 4;
constexpr UINT_PTR kDropPollTimerId = 1;
constexpr UINT kDropPollMs = 25;
constexpr UINT_PTR kWatchdogTimerId = 2;
constexpr UINT kWatchdogMs = 1000;
constexpr DWORD kDragOverTimeoutMs = 300;
constexpr DWORD kDropEventTimeoutMs = 500;
constexpr DWORD kTrayEventTimeoutMs = 1500;
constexpr size_t kSnapshotRawPixelBudget = 1300 * 1024;

struct DropOverlay {
    uint64_t id = 0;
    RECT rect{};
    HWND hwnd = nullptr;
    winrt::com_ptr<AgentDropTarget> target;
    bool transparent = true;
};

struct StaTaskState {
    enum class Status { Queued, Running, Completed, Cancelled };
    std::mutex mu;
    Status status = Status::Queued;
    AgentCommandMessage cmd;
    AgentCommandReply reply;
    winrt::handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
};

class DesktopAgentHostApp final : public IAgentDropHost {
public:
    DesktopAgentHostApp(DWORD corePid, uint64_t generation, HINSTANCE instance, DesktopAgentHostOptions options)
        : corePid_(corePid),
          generation_(generation),
          instance_(instance),
          options_(std::move(options)),
          quitEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          remainingFailSnapshotPostsForTest_(options_.failSnapshotPostCountForTest)
    {
    }
    ~DesktopAgentHostApp() override { Cleanup(); }
    DesktopAgentHostApp(const DesktopAgentHostApp&) = delete;
    DesktopAgentHostApp& operator=(const DesktopAgentHostApp&) = delete;

    int Run();
    AgentDragOverResult QueryDragOver(POINT pt) override
    {
        AgentEventReply reply;
        return SendEvent({.type = AgentEventType::DragOver, .pt = pt}, reply, kDragOverTimeoutMs) ? AgentDragOverResult{reply.allow, std::move(reply.key)} :
                                                                                                    AgentDragOverResult{};
    }
    void NotifyDragLeave(uint64_t barId) override
    {
        SetOverlayTransparentById(barId, true);
        AgentEventReply reply;
        SendEvent(AgentEventMessage{AgentEventType::DragLeave}, reply, kDropEventTimeoutMs);
    }
    bool NotifyDropFiles(uint64_t barId, const std::wstring& key, const std::vector<std::wstring>& paths) override
    {
        SetOverlayTransparentById(barId, true);
        if (!IsValidAgentDropPayload(key, paths))
            return false;
        AgentEventReply reply;
        return SendEvent({.type = AgentEventType::Drop, .opId = nextOpId_.fetch_add(1), .key = key, .paths = paths}, reply, kDropEventTimeoutMs) && reply.ok &&
               reply.allow;
    }

private:
    bool IsCorePeer(HANDLE pipe, bool isServerSide, const wchar_t* channel) const
    {
        AgentPeerIdentity peer;
        if (!VerifyNamedPipePeerProcess(pipe, isServerSide, expectedImagePath_, false, peer) || peer.pid != corePid_ ||
            CompareFileTime(&peer.creationTime, &coreCreationTime_) != 0)
            return Log(L"desktop agent: rejected %s peer pid=%lu (expected core=%lu)", channel, peer.pid, corePid_), false;
        return true;
    }
    bool VerifyCoreProcessIdentity()
    {
        expectedImagePath_ = ModulePath();
        coreProc_.attach(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, corePid_));
        FILETIME ex{}, k{}, u{};
        if (expectedImagePath_.empty() || !coreProc_ || !GetProcessTimes(coreProc_.get(), &coreCreationTime_, &ex, &k, &u))
            return false;
        const std::wstring coreExe = ProcessImagePath(coreProc_.get());
        const auto& self = SelfSecurityContext();
        if (coreExe.empty() || FoldCase(coreExe) != FoldCase(expectedImagePath_) || !self.valid)
            return false;
        DWORD secErr = 0, coreSession = 0;
        const ProcessSecurityContext coreSec = QueryProcessSecurityContext(coreProc_.get(), &secErr);
        if (coreSec.valid)
            return _wcsicmp(coreSec.userSid.c_str(), self.userSid.c_str()) == 0 && coreSec.sessionId == self.sessionId;
        return secErr == ERROR_ACCESS_DENIED && ProcessIdToSessionId(corePid_, &coreSession) && coreSession == self.sessionId;
    }
    bool InitWindows()
    {
        WNDCLASSEXW hc{sizeof(hc)}, oc{sizeof(oc)};
        hc.lpfnWndProc = HostWndProc, hc.hInstance = instance_, hc.lpszClassName = kHostWindowClass, RegisterClassExW(&hc);
        oc.lpfnWndProc = OverlayWndProc, oc.hInstance = instance_, oc.lpszClassName = kOverlayWindowClass, RegisterClassExW(&oc);
        hostHwnd_ = CreateWindowExW(0, kHostWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance_, this);
        return hostHwnd_ ? (SetTimer(hostHwnd_, kWatchdogTimerId, kWatchdogMs, nullptr), true) :
                           (Log(L"desktop agent: CreateWindowExW host failed (%lu)", GetLastError()), false);
    }
    void SetQuitFlagAndNotify()
    {
        {
            std::lock_guard lock(evtPushMutex_);
            quitRequested_ = true;
        }
        evtPushCv_.notify_all();
        if (quitEvent_)
            SetEvent(quitEvent_.get());
    }
    void Cleanup()
    {
        SetQuitFlagAndNotify();
        cmdThread_.joinable() ? cmdThread_.join() : void(), evtPushThread_.joinable() ? evtPushThread_.join() : void();
        DestroyAllOverlays(), trayHost_.reset();
        if (hostHwnd_)
            KillTimer(hostHwnd_, kWatchdogTimerId), DestroyWindow(hostHwnd_), hostHwnd_ = nullptr;
        std::lock_guard lock(evtPipeMutex_);
        CloseEvtPipeLocked();
    }
    void CmdServerLoop();
    bool ServeCmdPipe(HANDLE pipe);
    AgentCommandReply HandleCommand(const AgentCommandMessage& cmd)
    {
        AgentCommandReply reply;
        if (cmd.type == AgentCommandType::Ping)
            return reply.ok = true, reply.pid = GetCurrentProcessId(), reply.generation = generation_, reply.nonce = options_.nonce, reply;
        return (cmd.type == AgentCommandType::Quit) ? (reply.ok = true, reply) : PostStaCommand(cmd);
    }
    AgentCommandReply PostStaCommand(const AgentCommandMessage& cmd);
    AgentCommandReply ExecuteStaCommand(const AgentCommandMessage& cmd);
    void DrainStaTasks();
    bool WaitAndDequeueEvtPush(DWORD resyncBackoffMs, AgentEventMessage& msg, bool& deferred, uint64_t& cacheEpochUsed, std::string& preSerializedPayload,
                               bool& tryIdleReconnect);
    void EvtPushLoop();
    void HandleIdleEvtReconnect(DWORD& resyncBackoffMs);
    void RecordSentSnapshotAck(uint64_t cacheEpochUsed, const AgentEventMessage& msg, bool deferred);
    void ClearPendingSnapshotLocked()
    {
        if (pendingSnapshot_)
            snapshotBusy_ = false;
        pendingSnapshot_ = false, pendingSnapshotDeferred_ = false, queuedSnapshot_ = {}, queuedSnapshotCacheEpoch_ = 0, snapshotQueueSeq_ = 0;
        queuedSnapshotPayload_.clear();
    }
    void QueueEvtPush(AgentEventMessage msg, bool isSnapshot, bool deferred = false, uint64_t cacheEpoch = 0, std::string payload = {})
    {
        {
            std::lock_guard lock(evtPushMutex_);
            if (isSnapshot) {
                if (snapshotRetryAfterMs_ != 0 && GetTickCount64() < snapshotRetryAfterMs_) {
                    snapshotBusy_ = false, resyncNeeded_ = true;
                    return;
                }
                queuedSnapshot_ = std::move(msg), pendingSnapshot_ = true, pendingSnapshotDeferred_ = deferred;
                queuedSnapshotCacheEpoch_ = cacheEpoch, queuedSnapshotPayload_ = std::move(payload), snapshotQueueSeq_ = ++evtQueueSeq_;
            } else {
                queuedYield_ = std::move(msg), pendingYield_ = true, yieldQueueSeq_ = ++evtQueueSeq_;
            }
        }
        evtPushCv_.notify_one();
    }
    bool RequestTraySnapshotResync()
    {
        for (int n = remainingFailSnapshotPostsForTest_.load(); n > 0;)
            if (remainingFailSnapshotPostsForTest_.compare_exchange_weak(n, n - 1))
                return false;
        return hostHwnd_ != nullptr && PostMessageW(hostHwnd_, kMsgTraySnapshot, 0, 0) != FALSE;
    }
    bool EnsureEvtConnectedLocked(DWORD timeoutMs)
    {
        if (evtPipe_ != INVALID_HANDLE_VALUE)
            return true;
        HANDLE pipe = ConnectSameUserPipeClient(options_.evtPipeOverride, timeoutMs, quitEvent_.get());
        if (pipe == INVALID_HANDLE_VALUE) {
            uint64_t sup = 0;
            if (!quitRequested_.load() && evtLogGate_.Allow(GetTickCount64(), sup))
                Log(L"desktop agent: Evt connect failed err=%lu (suppressed=%llu)", GetLastError(), static_cast<unsigned long long>(sup));
            return false;
        }
        if (!IsCorePeer(pipe, false, L"Evt"))
            return CloseHandle(pipe), false;
        return evtPipe_ = pipe, evtSession_.fetch_add(1), true;
    }
    bool SendSerializedEvent(AgentEventType type, const std::string& payload, AgentEventReply& replyOut, DWORD timeoutMs);
    bool SendEvent(const AgentEventMessage& msg, AgentEventReply& replyOut, DWORD timeoutMs)
    {
        return SendSerializedEvent(msg.type, SerializeAgentEvent(msg), replyOut, timeoutMs);
    }
    void CloseEvtPipeLocked() { evtPipe_ != INVALID_HANDLE_VALUE ? (CloseHandle(evtPipe_), evtPipe_ = INVALID_HANDLE_VALUE) : INVALID_HANDLE_VALUE; }
    bool SetTrayHosting(bool on);
    void ApplyAnchorIfHosted()
    {
        if (hasTrayAnchor_ && trayHost_) {
            trayHost_->SetPlaces(trayAnchor_);
            if (options_.onAnchorAppliedForTest)
                options_.onAnchorAppliedForTest(trayAnchor_);
        }
    }
    void PushTraySnapshot();
    void PushTrayYield()
    {
        AgentEventMessage msg{AgentEventType::TrayYield};
        if (options_.snapshotSourceForTest) {
            std::vector<HostIcon> unused;
            options_.snapshotSourceForTest(unused, msg.yielded, msg.yieldReason);
        } else if (trayHost_)
            msg.yielded = trayHost_->Yielded(), msg.yieldReason = trayHost_->YieldReason();
        QueueEvtPush(std::move(msg), false);
    }
    bool SyncDropBars(const std::vector<AgentBarRect>& bars);
    void DestroyAllOverlays()
    {
        if (dropTimerActive_ && hostHwnd_)
            KillTimer(hostHwnd_, kDropPollTimerId), dropTimerActive_ = false;
        prevButtonDown_ = buttonPressedInsideOverlay_ = false;
        for (auto& [id, ov] : overlays_)
            DestroyOverlay(ov);
        overlays_.clear();
    }
    void SetOverlayTransparent(DropOverlay& ov, bool transparent)
    {
        if (!ov.hwnd || ov.transparent == transparent)
            return;
        const LONG_PTR ex = GetWindowLongPtrW(ov.hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(ov.hwnd, GWL_EXSTYLE, transparent ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT));
        SetWindowPos(ov.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED), ov.transparent = transparent;
    }
    void SetOverlayTransparentById(uint64_t barId, bool transparent)
    {
        if (const auto it = overlays_.find(barId); it != overlays_.end())
            SetOverlayTransparent(it->second, transparent);
    }
    void DestroyOverlay(DropOverlay& ov) { ov.hwnd ? (RevokeDragDrop(ov.hwnd), DestroyWindow(ov.hwnd), ov.hwnd = nullptr) : nullptr; }
    void RequestQuit() { SetQuitFlagAndNotify(), hostHwnd_ ? (void)PostMessageW(hostHwnd_, WM_CLOSE, 0, 0) : (void)0; }
    void OnDropPollTimer();
    void OnWatchdogTimer()
    {
        const std::wstring dir = (generation_ != 0) ? DataDirectory() : std::wstring{};
        const uint64_t active = !dir.empty() ? ParseInstanceGenerationText(TrimAsciiWhitespace(ReadTextFile(dir + L"\\instance.gen"))) : 0;
        if (active != 0 && active > generation_)
            Log(L"desktop agent: generation rotated (%llu -> %llu); exiting", static_cast<unsigned long long>(generation_),
                static_cast<unsigned long long>(active)),
                RequestQuit();
    }

    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_NCCREATE)
            return SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams)), TRUE;
        auto* self = reinterpret_cast<DesktopAgentHostApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, msg, wp, lp);
        switch (msg) {
        case kMsgRunTasks: return self->DrainStaTasks(), 0;
        case kMsgTraySnapshot: return self->PushTraySnapshot(), 0;
        case kMsgTrayYield: return self->PushTrayYield(), 0;
        case WM_TIMER: return (wp == kDropPollTimerId ? self->OnDropPollTimer() : (wp == kWatchdogTimerId ? self->OnWatchdogTimer() : void())), 0;
        case WM_CLOSE: return self->SetQuitFlagAndNotify(), PostQuitMessage(0), 0;
        default: return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }
    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_MOUSEACTIVATE || msg == WM_ERASEBKGND)
            return msg == WM_MOUSEACTIVATE ? MA_NOACTIVATE : 1;
        return (msg == WM_NCHITTEST) ? (((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0) ? HTTRANSPARENT : HTCLIENT) :
                                       DefWindowProcW(hwnd, msg, wp, lp);
    }

    DWORD corePid_ = 0;
    uint64_t generation_ = 0;
    HINSTANCE instance_ = nullptr;
    DesktopAgentHostOptions options_;
    std::wstring expectedImagePath_;
    FILETIME coreCreationTime_{};
    winrt::handle quitEvent_, coreProc_;
    HWND hostHwnd_ = nullptr;
    std::atomic_bool quitRequested_{false};
    std::unique_ptr<TrayHost> trayHost_;
    RECT trayAnchor_{};
    std::mutex imageVersionsMutex_, taskMutex_, evtPipeMutex_, evtPushMutex_;
    TraySnapshotAckState snapshotAckState_;
    RecentOpTracker seenTraySendOps_;
    std::atomic<uint64_t> nextOpId_{1}, trayCacheEpoch_{1}, evtSession_{0};
    std::map<uint64_t, DropOverlay> overlays_;
    bool hasTrayAnchor_ = false, dropTimerActive_ = false, prevButtonDown_ = false, buttonPressedInsideOverlay_ = false, snapshotBusy_ = false;
    std::deque<std::shared_ptr<StaTaskState>> taskQueue_;
    HANDLE evtPipe_ = INVALID_HANDLE_VALUE;
    RateLimitedLogGate evtLogGate_{5000};
    std::condition_variable evtPushCv_;
    bool pendingSnapshot_ = false, pendingSnapshotDeferred_ = false, pendingYield_ = false, resyncNeeded_ = false, resyncInFlight_ = false;
    ULONGLONG snapshotRetryAfterMs_ = 0;
    std::atomic<int> remainingFailSnapshotPostsForTest_{0};
    AgentEventMessage queuedSnapshot_, queuedYield_;
    uint64_t queuedSnapshotCacheEpoch_ = 0, evtQueueSeq_ = 0, snapshotQueueSeq_ = 0, yieldQueueSeq_ = 0;
    std::string queuedSnapshotPayload_;
    std::thread cmdThread_, evtPushThread_;
};

int DesktopAgentHostApp::Run()
{
    if (!corePid_ || !quitEvent_ || FAILED(OleInitialize(nullptr)))
        return 1;
    if (!VerifyCoreProcessIdentity() || !InitWindows())
        return Cleanup(), OleUninitialize(), 1;
    evtPushThread_ = std::thread([this] { EvtPushLoop(); });
    cmdThread_ = std::thread([this] { CmdServerLoop(); });
    if (options_.onReadyForTest)
        options_.onReadyForTest([h = hostHwnd_] { PostMessageW(h, kMsgTraySnapshot, 0, 0); }, [h = hostHwnd_] { PostMessageW(h, kMsgTrayYield, 0, 0); });

    HANDLE waitHandles[3] = {coreProc_.get(), quitEvent_.get(), options_.stopEvent};
    const DWORD handleCount = options_.stopEvent ? 3U : 2U;
    for (;;) {
        const DWORD wait = MsgWaitForMultipleObjects(handleCount, waitHandles, FALSE, INFINITE, QS_ALLINPUT);
        if (wait != WAIT_OBJECT_0 + handleCount) {
            RequestQuit();
            break;
        }
        for (MSG msg{}; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);) {
            if (msg.message == WM_QUIT)
                return Cleanup(), OleUninitialize(), 0;
            TranslateMessage(&msg), DispatchMessageW(&msg);
        }
    }
    return Cleanup(), OleUninitialize(), 0;
}

void DesktopAgentHostApp::CmdServerLoop()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    while (!quitRequested_.load() && WaitForSingleObject(quitEvent_.get(), 0) == WAIT_TIMEOUT) {
        if (pipe == INVALID_HANDLE_VALUE) {
            pipe = CreateSameUserNamedPipeServer(options_.cmdPipeOverride);
            if (pipe == INVALID_HANDLE_VALUE) {
                Log(L"desktop agent: CreateSameUserNamedPipeServer failed (%lu)", GetLastError());
                if (WaitForSingleObject(quitEvent_.get(), 500) != WAIT_TIMEOUT)
                    break;
                continue;
            }
        }
        if (!ServeCmdPipe(pipe)) {
            CloseHandle(pipe), pipe = INVALID_HANDLE_VALUE;
            if (WaitForSingleObject(quitEvent_.get(), 100) != WAIT_TIMEOUT)
                break;
        }
    }
    if (pipe != INVALID_HANDLE_VALUE)
        CloseHandle(pipe);
    winrt::uninit_apartment();
}

bool DesktopAgentHostApp::ServeCmdPipe(HANDLE pipe)
{
    const winrt::handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event)
        return false;
    OVERLAPPED ov{.hEvent = event.get()};
    DWORD connErr = 0;
    const PipeConnectResult conn = ConnectPipeOverlapped(pipe, ov, quitEvent_.get(), &connErr);
    if (conn == PipeConnectResult::ClientClosedEarly || conn == PipeConnectResult::Cancelled)
        return true;
    if (conn == PipeConnectResult::Error)
        return Log(L"desktop agent: Cmd ConnectPipeOverlapped failed (%lu)", connErr), false;
    PipeDisconnectGuard disconnectGuard(pipe);
    bool verified = false;
    while (!quitRequested_.load() && WaitForSingleObject(quitEvent_.get(), 0) == WAIT_TIMEOUT) {
        std::string raw;
        bool disconnected = false;
        if (!ReadPipeMessageOverlapped(pipe, ov, quitEvent_.get(), raw, disconnected))
            break;
        if (!verified) {
            if (!IsCorePeer(pipe, true, L"Cmd"))
                break;
            verified = true;
        }
        AgentCommandMessage cmd;
        const AgentCommandReply reply = ValidateAndParseAgentCommand(raw, cmd) ? HandleCommand(cmd) : AgentCommandReply{.error = L"invalid_command"};
        const bool wrote = WritePipeMessageOverlapped(pipe, ov, quitEvent_.get(), SerializeAgentCommandReply(reply));
        if (cmd.type == AgentCommandType::Quit) {
            if (wrote)
                DrainPipeClientOverlapped(pipe, ov, quitEvent_.get(), 250);
            RequestQuit();
            break;
        }
        if (!wrote)
            break;
    }
    return true;
}

AgentCommandReply DesktopAgentHostApp::ExecuteStaCommand(const AgentCommandMessage& cmd)
{
    if (options_.onBeforeStaCommandForTest)
        options_.onBeforeStaCommandForTest(cmd);
    AgentCommandReply reply;
    switch (cmd.type) {
    case AgentCommandType::SetTrayHosting: return reply.ok = SetTrayHosting(cmd.hosting), reply.error = reply.ok ? L"" : L"tray_host_start_failed", reply;
    case AgentCommandType::SetTrayPlaces: return hasTrayAnchor_ = true, trayAnchor_ = cmd.anchor, ApplyAnchorIfHosted(), reply.ok = true, reply;
    case AgentCommandType::TraySend:
        if (!seenTraySendOps_.MarkSeenIfNew(cmd.opId))
            return reply.ok = true, reply.sendStatus = HostSendStatus::NotSent, reply;
        if (!trayHost_)
            return reply.error = L"tray_host_disabled", reply;
        reply.sendStatus = trayHost_->Send(cmd.key, cmd.action, cmd.at, cmd.cell);
        if (reply.sendStatus != HostSendStatus::Sent)
            reply.higherIntegrity =
                std::ranges::any_of(trayHost_->Icons(), [&](const auto& icon) { return icon.key == cmd.key && WindowHasHigherIntegrity(icon.hwnd); });
        return reply.ok = true, reply;
    case AgentCommandType::TrayHover: return trayHost_ ? trayHost_->Hover(cmd.key, cmd.at, cmd.cell) : (void)0, reply.ok = true, reply;
    case AgentCommandType::SyncDropBars: return reply.ok = SyncDropBars(cmd.bars), reply.error = reply.ok ? L"" : L"overlay_sync_failed", reply;
    case AgentCommandType::Ping:
    case AgentCommandType::Quit: break;
    }
    return reply;
}

AgentCommandReply DesktopAgentHostApp::PostStaCommand(const AgentCommandMessage& cmd)
{
    AgentCommandReply reply;
    if (!hostHwnd_ || quitRequested_.load())
        return reply.error = L"sta_unavailable", reply;
    auto state = std::make_shared<StaTaskState>();
    if (!state->done)
        return reply.error = L"sta_unavailable", reply;
    state->cmd = cmd;
    {
        std::lock_guard lock(taskMutex_);
        if (quitRequested_.load())
            return reply.error = L"sta_unavailable", reply;
        taskQueue_.push_back(state);
    }
    if (!PostMessageW(hostHwnd_, kMsgRunTasks, 0, 0)) {
        std::lock_guard lock(taskMutex_);
        std::erase(taskQueue_, state);
        return reply.error = L"sta_unavailable", reply;
    }
    HANDLE hs[2] = {state->done.get(), quitEvent_.get()};
    const DWORD wait = WaitForMultipleObjects(2, hs, FALSE, options_.staTaskTimeoutMs);
    std::lock_guard taskLock(state->mu);
    if (wait == WAIT_OBJECT_0 && state->status == StaTaskState::Status::Completed)
        return state->reply;
    if (state->status == StaTaskState::Status::Queued)
        state->status = StaTaskState::Status::Cancelled;
    return reply.error = (wait == WAIT_TIMEOUT) ? L"sta_timeout" : L"sta_unavailable", reply;
}

void DesktopAgentHostApp::DrainStaTasks()
{
    for (;;) {
        std::shared_ptr<StaTaskState> state;
        {
            std::lock_guard lock(taskMutex_);
            if (taskQueue_.empty())
                return;
            state = std::move(taskQueue_.front()), taskQueue_.pop_front();
        }
        {
            std::lock_guard taskLock(state->mu);
            if (state->status == StaTaskState::Status::Cancelled)
                continue;
            state->status = StaTaskState::Status::Running;
        }
        AgentCommandReply out = ExecuteStaCommand(state->cmd);
        std::lock_guard taskLock(state->mu);
        state->reply = std::move(out), state->status = StaTaskState::Status::Completed;
        if (state->done)
            SetEvent(state->done.get());
    }
}

bool DesktopAgentHostApp::SendSerializedEvent(AgentEventType type, const std::string& payload, AgentEventReply& replyOut, DWORD timeoutMs)
{
    replyOut = {};
    if (payload.empty() || payload.size() > kMaxAgentMessageBytes)
        return false;
    const int maxAttempts = (type == AgentEventType::Drop) ? 1 : 2;
    std::lock_guard lock(evtPipeMutex_);
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        if (quitRequested_.load() || !EnsureEvtConnectedLocked(timeoutMs))
            return false;
        replyOut = {};
        std::string rawReply;
        DWORD reqErr = 0;
        if (SendPipeRequestOverlapped(evtPipe_, payload, rawReply, timeoutMs, quitEvent_.get(), nullptr, &reqErr) &&
            ValidateAndParseAgentEventReply(rawReply, replyOut) && replyOut.ok) {
            return true;
        }
        uint64_t sup = 0;
        if (!quitRequested_.load() && evtLogGate_.Allow(GetTickCount64(), sup))
            Log(L"desktop agent: Evt send failed attempt=%d bytes=%zu err=%lu replyErr=%ls (suppressed=%llu)", attempt + 1, payload.size(), reqErr,
                replyOut.error.c_str(), static_cast<unsigned long long>(sup));
        CloseEvtPipeLocked();
    }
    return false;
}

void DesktopAgentHostApp::HandleIdleEvtReconnect(DWORD& resyncBackoffMs)
{
    bool connected = false;
    {
        std::lock_guard pipeLock(evtPipeMutex_);
        connected = EnsureEvtConnectedLocked(500);
    }
    std::lock_guard lock(evtPushMutex_);
    if (connected && (!resyncNeeded_ || RequestTraySnapshotResync())) {
        resyncInFlight_ = resyncNeeded_;
        return;
    }
    ClearPendingSnapshotLocked(), resyncNeeded_ = true, resyncInFlight_ = false;
    resyncBackoffMs = (std::min)(DWORD(2000), resyncBackoffMs * 2);
    snapshotRetryAfterMs_ = GetTickCount64() + resyncBackoffMs;
}

void DesktopAgentHostApp::RecordSentSnapshotAck(uint64_t cacheEpochUsed, const AgentEventMessage& msg, bool deferred)
{
    bool needResend = deferred;
    {
        std::lock_guard lock(imageVersionsMutex_);
        if (cacheEpochUsed == trayCacheEpoch_.load()) {
            snapshotAckState_.RecordAck(cacheEpochUsed, msg.snapshot, true);
            needResend = needResend || snapshotAckState_.HasUnconfirmedWithEmptyPixels(cacheEpochUsed, msg.snapshot);
        } else {
            needResend = true;
        }
    }
    if (!needResend)
        return;
    std::lock_guard lock(evtPushMutex_);
    resyncNeeded_ = true;
    if (RequestTraySnapshotResync())
        resyncInFlight_ = true;
    else
        ClearPendingSnapshotLocked(), snapshotRetryAfterMs_ = GetTickCount64() + 250;
}

bool DesktopAgentHostApp::WaitAndDequeueEvtPush(DWORD resyncBackoffMs, AgentEventMessage& msg, bool& deferred, uint64_t& cacheEpochUsed,
                                                std::string& preSerializedPayload, bool& tryIdleReconnect)
{
    std::unique_lock lock(evtPushMutex_);
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const bool cooling = (snapshotRetryAfterMs_ != 0 && now < snapshotRetryAfterMs_);
        if (quitRequested_.load() || pendingYield_ || (pendingSnapshot_ && !cooling) || (resyncNeeded_ && !resyncInFlight_ && !cooling))
            break;
        if (cooling)
            evtPushCv_.wait_for(lock, std::chrono::milliseconds(snapshotRetryAfterMs_ - now), [&] { return quitRequested_.load() || pendingYield_; });
        else if (resyncInFlight_) {
            if (!evtPushCv_.wait_for(lock, std::chrono::milliseconds(resyncBackoffMs),
                                     [&] { return quitRequested_.load() || pendingYield_ || pendingSnapshot_; }))
                resyncInFlight_ = false;
        } else
            evtPushCv_.wait(lock, [&] { return quitRequested_.load() || pendingYield_ || pendingSnapshot_ || resyncNeeded_; });
    }
    if (quitRequested_.load())
        return false;
    const ULONGLONG now = GetTickCount64();
    const bool snapshotReady = pendingSnapshot_ && (snapshotRetryAfterMs_ == 0 || now >= snapshotRetryAfterMs_);
    if (pendingYield_ && (!snapshotReady || yieldQueueSeq_ < snapshotQueueSeq_)) {
        if (pendingSnapshot_ && snapshotQueueSeq_ < yieldQueueSeq_)
            ClearPendingSnapshotLocked(), snapshotBusy_ = false, resyncNeeded_ = true;
        return msg = std::move(queuedYield_), pendingYield_ = false, yieldQueueSeq_ = 0, true;
    }
    if (snapshotReady) {
        return msg = std::move(queuedSnapshot_), deferred = pendingSnapshotDeferred_, cacheEpochUsed = queuedSnapshotCacheEpoch_,
               preSerializedPayload = std::move(queuedSnapshotPayload_), pendingSnapshot_ = false, pendingSnapshotDeferred_ = false, snapshotQueueSeq_ = 0,
               true;
    }
    return tryIdleReconnect = resyncNeeded_, true;
}

void DesktopAgentHostApp::EvtPushLoop()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    DWORD resyncBackoffMs = 250;
    for (bool inSnapshotBackoff = false;;) {
        AgentEventMessage msg;
        bool deferred = false, tryIdleReconnect = false;
        uint64_t cacheEpochUsed = 0;
        std::string preSerializedPayload, fallbackPayload;
        if (!WaitAndDequeueEvtPush(resyncBackoffMs, msg, deferred, cacheEpochUsed, preSerializedPayload, tryIdleReconnect))
            break;
        if (tryIdleReconnect) {
            HandleIdleEvtReconnect(resyncBackoffMs);
            continue;
        }
        const std::string& payload = preSerializedPayload.empty() ? (fallbackPayload = SerializeAgentEvent(msg)) : preSerializedPayload;
        AgentEventReply reply;
        if (SendSerializedEvent(msg.type, payload, reply, kTrayEventTimeoutMs) && reply.ok) {
            if (msg.type == AgentEventType::TraySnapshot) {
                resyncBackoffMs = 250, inSnapshotBackoff = false;
                bool dirtyDuringSend = false;
                {
                    std::lock_guard lock(evtPushMutex_);
                    snapshotBusy_ = false, dirtyDuringSend = resyncNeeded_, resyncNeeded_ = false, resyncInFlight_ = false, snapshotRetryAfterMs_ = 0;
                }
                RecordSentSnapshotAck(cacheEpochUsed, msg, deferred || dirtyDuringSend);
            }
            continue;
        }
        std::lock_guard lock(evtPushMutex_);
        if (msg.type == AgentEventType::TraySnapshot)
            snapshotBusy_ = false;
        if (pendingSnapshot_)
            ClearPendingSnapshotLocked(), snapshotBusy_ = false;
        if (inSnapshotBackoff)
            resyncBackoffMs = (std::min)(DWORD(2000), resyncBackoffMs * 2);
        inSnapshotBackoff = true, resyncNeeded_ = true, resyncInFlight_ = false, snapshotRetryAfterMs_ = GetTickCount64() + resyncBackoffMs;
    }
    winrt::uninit_apartment();
}

bool DesktopAgentHostApp::SetTrayHosting(bool on)
{
    {
        std::lock_guard lock(imageVersionsMutex_);
        trayCacheEpoch_.fetch_add(1), snapshotAckState_.Reset();
    }
    if (on == (trayHost_ != nullptr))
        return on ? (PushTraySnapshot(), true) : true;
    if (!on)
        return trayHost_.reset(), PushTraySnapshot(), true;
    auto onYield = [this] { hostHwnd_ ? (void)PostMessageW(hostHwnd_, kMsgTrayYield, 0, 0) : (void)0; };
    auto onIcons = [this] { hostHwnd_ ? (void)PostMessageW(hostHwnd_, kMsgTraySnapshot, 0, 0) : (void)0; };
    trayHost_ =
        options_.failTrayHostStartForTest ? nullptr : std::make_unique<TrayHost>(hostHwnd_, kMsgTrayNotify, 3000, 0, std::move(onYield), std::move(onIcons));
    if (!trayHost_ || !trayHost_->Running())
        return Log(L"desktop agent: TrayHost failed to start"), trayHost_.reset(), false;
    ApplyAnchorIfHosted(), PushTraySnapshot();
    return true;
}

void DesktopAgentHostApp::PushTraySnapshot()
{
    const ULONGLONG nowMs = GetTickCount64();
    {
        std::lock_guard lock(evtPushMutex_);
        const bool cooling = (snapshotRetryAfterMs_ != 0 && nowMs < snapshotRetryAfterMs_);
        if (snapshotBusy_ || (!resyncInFlight_ && cooling)) {
            if (cooling)
                ClearPendingSnapshotLocked();
            resyncNeeded_ = true;
            return;
        }
        resyncInFlight_ = false, resyncNeeded_ = false, snapshotBusy_ = true;
    }
    std::vector<HostIcon> icons;
    bool hasSource = false, yielded = false;
    TrayHostYieldReason yieldReason = TrayHostYieldReason::None;
    if (options_.snapshotSourceForTest)
        options_.snapshotSourceForTest(icons, yielded, yieldReason), hasSource = true;
    else if (trayHost_)
        icons = trayHost_->Icons(), yielded = trayHost_->Yielded(), yieldReason = trayHost_->YieldReason(), hasSource = true;
    AgentEventMessage msg{AgentEventType::TraySnapshot};
    bool deferredBitmap = false;
    uint64_t cacheEpoch = trayCacheEpoch_.load();
    std::string serializedPayload;
    if (hasSource) {
        std::lock_guard imgLock(imageVersionsMutex_);
        cacheEpoch = trayCacheEpoch_.load();
        msg = BuildAgentTraySnapshotEvent(icons, yielded, yieldReason, nowMs, cacheEpoch, kSnapshotRawPixelBudget, snapshotAckState_, deferredBitmap,
                                          kMaxAgentMessageBytes, &serializedPayload);
    } else
        serializedPayload = SerializeAgentEvent(msg);
    QueueEvtPush(std::move(msg), true, deferredBitmap, cacheEpoch, std::move(serializedPayload));
}

bool DesktopAgentHostApp::SyncDropBars(const std::vector<AgentBarRect>& bars)
{
    bool allOk = true;
    std::unordered_set<uint64_t> activeIds;
    const auto showOverlay = [&](HWND h, const RECT& r) {
        return !options_.failOverlayShowForTest &&
               SetWindowPos(h, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    };
    for (const auto& bar : bars) {
        if (!bar.visible || IsRectEmpty(&bar.rect) || activeIds.size() >= kMaxAgentDropBars)
            continue;
        activeIds.insert(bar.id);
        if (auto it = overlays_.find(bar.id); it != overlays_.end()) {
            it->second.rect = bar.rect, allOk = allOk && showOverlay(it->second.hwnd, bar.rect);
            continue;
        }
        const int w = bar.rect.right - bar.rect.left, h = bar.rect.bottom - bar.rect.top;
        HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_LAYERED,
                                    kOverlayWindowClass, L"", WS_POPUP, bar.rect.left, bar.rect.top, w, h, nullptr, nullptr, instance_, nullptr);
        if (hwnd && SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)) {
            auto target = winrt::make_self<AgentDropTarget>(this, bar.id);
            if (!options_.failOverlaySyncForTest && SUCCEEDED(RegisterDragDrop(hwnd, target.get()))) {
                if (showOverlay(hwnd, bar.rect)) {
                    overlays_.emplace(bar.id, DropOverlay{bar.id, bar.rect, hwnd, std::move(target), true});
                    continue;
                }
                RevokeDragDrop(hwnd);
            }
        }
        if (hwnd)
            DestroyWindow(hwnd);
        allOk = false;
    }
    std::erase_if(overlays_, [&](auto& kv) { return !activeIds.contains(kv.first) ? (DestroyOverlay(kv.second), true) : false; });
    if (hostHwnd_ && overlays_.empty() == dropTimerActive_)
        (dropTimerActive_ = !overlays_.empty()) ? (void)SetTimer(hostHwnd_, kDropPollTimerId, kDropPollMs, nullptr) :
                                                  (void)KillTimer(hostHwnd_, kDropPollTimerId);
    return allOk;
}

void DesktopAgentHostApp::OnDropPollTimer()
{
    POINT pt{};
    if (overlays_.empty() || !GetCursorPos(&pt))
        return;
    const bool buttonDown = (GetAsyncKeyState(VK_LBUTTON) < 0) || (GetAsyncKeyState(VK_RBUTTON) < 0);
    const bool cursorInAny = std::ranges::any_of(overlays_, [&](const auto& kv) { return PtInRect(&kv.second.rect, pt) != FALSE; });
    buttonPressedInsideOverlay_ = buttonDown && (prevButtonDown_ ? buttonPressedInsideOverlay_ : cursorInAny);
    prevButtonDown_ = buttonDown;
    GUITHREADINFO gui{sizeof(gui)};
    DWORD capturePid = 0;
    if (GetGUIThreadInfo(0, &gui) && gui.hwndCapture)
        GetWindowThreadProcessId(gui.hwndCapture, &capturePid);
    const bool externalDrag = buttonDown && !buttonPressedInsideOverlay_ && (capturePid != corePid_) && (GetCapture() == nullptr);
    for (auto& [id, ov] : overlays_) {
        const bool cursorIn = PtInRect(&ov.rect, pt) != FALSE;
        if (ov.target && ov.target->inDrag && (!buttonDown || !cursorIn))
            ov.target->ResetDrag(), !buttonDown ? NotifyDragLeave(id) : void();
        SetOverlayTransparent(ov, !(cursorIn && externalDrag));
    }
}

} // namespace

int RunDesktopAgentWithOptions(DWORD corePid, uint64_t generation, HINSTANCE instance, const DesktopAgentHostOptions& options)
{
    const DWORD sid = CurrentProcessSessionId();
    DesktopAgentHostOptions resolved = options;
    if (resolved.cmdPipeOverride.empty())
        resolved.cmdPipeOverride = DesktopAgentCommandPipeName(sid, corePid, generation);
    if (resolved.evtPipeOverride.empty())
        resolved.evtPipeOverride = DesktopAgentEventPipeName(sid, corePid, generation);
    return DesktopAgentHostApp(corePid, generation, instance, std::move(resolved)).Run();
}

int RunDesktopAgent(DWORD corePid, uint64_t generation, HINSTANCE instance, const wchar_t* cmdPipeOverride, const wchar_t* evtPipeOverride,
                    const wchar_t* nonceOverride)
{
    return RunDesktopAgentWithOptions(corePid, generation, instance,
                                      {.cmdPipeOverride = cmdPipeOverride ? cmdPipeOverride : L"",
                                       .evtPipeOverride = evtPipeOverride ? evtPipeOverride : L"",
                                       .nonce = nonceOverride ? nonceOverride : L""});
}

} // namespace atrium
