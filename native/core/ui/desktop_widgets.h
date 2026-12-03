// Desktop widgets after macOS's (Sonoma and later): pieces of the bar's glass
// on the desktop, in a grid on the selected desktop display whose halves hug its edges. They
// stand just above the desktop, below normal windows; during Show Desktop they
// sit at the bottom of the topmost band (above the raised desktop, below bars,
// menus, and popups), always clear glass with its ink and a few of macOS's
// colours (widget_faces). Drag one to move it (it snaps to the
// grid), or by its bottom corner to resize it; right-click for its sizes, to
// remove it or to add another. Notes and reminders take typing (the input
// method too) after a click. The layout and the widgets' content are saved in
// %LOCALAPPDATA%\Atrium\widgets.json.
#pragma once

#include "bar_edge.h"
#include "ui/glass_menu.h"
#include "ui/widget_faces.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace atrium {

struct WidgetStackPlan;

// Tracks active FileBox background file ops so Desktop system-icon refreshes
// (SHCNE_UPDATEDIR + IShellView::Refresh) never race with in-flight Desktop moves.
class DesktopSysIconSyncGate {
public:
    void OnFileOpQueued() { ++activeFileOps_; }

    bool RequestSync()
    {
        if (activeFileOps_ > 0) {
            pendingSync_ = true;
            return false;
        }
        pendingSync_ = false;
        return true;
    }

    bool OnFileOpFinished()
    {
        if (activeFileOps_ > 0)
            --activeFileOps_;
        if (activeFileOps_ == 0 && pendingSync_) {
            pendingSync_ = false;
            return true;
        }
        return false;
    }

    void Reset()
    {
        activeFileOps_ = 0;
        pendingSync_ = false;
    }

    int ActiveFileOps() const { return activeFileOps_; }
    bool PendingSync() const { return pendingSync_; }

private:
    int activeFileOps_ = 0;
    bool pendingSync_ = false;
};

class DesktopWidgets {
public:
    explicit DesktopWidgets(HINSTANCE instance);
    ~DesktopWidgets();
    DesktopWidgets(const DesktopWidgets&) = delete;
    DesktopWidgets& operator=(const DesktopWidgets&) = delete;

    void SetEnabled(bool on);
    void SetStatus(const SystemStatus& status);
    void SetOnRight(bool onRight);
    void SetBarEdge(BarEdge edge);
    void SetBarMetrics(bool visible, BarEdge edge, RECT barRectPx, int baseBarWidthPx);
    // Stage Manager's strip on that side (-1 left, +1 right, 0 none): the grid leaves it room (#255).
    void SetStageSide(int side);
    // The bar's monitor: the widgets live in its work area, where its capture gives them glass.
    void SetMonitor(HMONITOR monitor, bool refresh = false);
    void SetMaterial(WidgetMaterial material);
    // A language change: the weather's labels are fetched, so fetch them again and repaint.
    void ReloadLanguage();
    // Adds a widget in the first free place; false when there is no room.
    bool Add(WidgetKind kind, WidgetSize size);
    bool AddFileBox(WidgetSize size = WidgetSize::Medium, const std::wstring& title = {}, const std::wstring& folder = {}, bool managed = true,
                    BoxCollapseMode mode = BoxCollapseMode::Rollup);
    bool DrawerAutoAlign() const { return drawerAutoAlign_; }
    void SetDrawerAutoAlign(bool on);
    void SetSkipStashOnExit(bool skip) { skipStashOnExit_ = skip; }
    void OpenManagedBoxesFolder();
    void ReturnAllManagedBoxesToDesktop();
    void OnShellRestart();
    static bool ParseNames(const std::wstring& kind, const std::wstring& size, WidgetKind& outKind, WidgetSize& outSize);

    std::function<void()> onCalendar;    // a calendar widget was clicked
    std::function<void()> onAddWidgets;  // "添加小组件…": the settings app's widget gallery
    std::function<void()> onStatusRequest;
    std::function<void(const std::wstring& title, const std::wstring& body)> onNotice;
    std::function<void(const std::vector<DesktopSystemIcon>&)> onSyncDesktopSystemIcons;
    GlassMenu* menu = nullptr;           // a widget's menu (main's)

private:
    struct Widget;
    static void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    static LRESULT CALLBACK HostProc(HWND, UINT, WPARAM, LPARAM);
    void OnHostTimer(WPARAM timerId);
    void BlinkCaret();
    void OnPhotoReady(LPARAM lp);
    void InvalidateKind(WidgetKind kind);
    void Build();
    void Clear();
    void Load();
    bool AddLoadedWidget(WidgetKind kind, WidgetSize size, int col, int row, const WidgetContent& content);
    bool LoadFromJson(const std::wstring& text);
    void LoadDefaults();
    void Save() const;
    void SaveSoon(); // while typing
    Widget& Create(WidgetKind kind, WidgetSize size, int col, int row);
    bool Has(const Widget* w) const;
    void Remove(Widget& w);
    void RemoveNow(Widget& w);
    void Resize(Widget& w, WidgetSize size);
    // The grid in the work area of the bar's monitor.
    float Scale() const;
    RECT DrawerWorkArea() const;
    RECT WorkArea() const;
    BottomDockAvoidance CurrentBottomDockAvoidance() const;
    int Cols() const;
    int Rows() const;
    int VisualCol(int col, WidgetSize size) const;
    bool FromRight(int col, WidgetSize size) const;        // placed from the right edge
    RECT CellRect(int col, int row, WidgetSize size) const; // screen px
    bool Fits(int col, int row, WidgetSize size, const Widget* except) const; // on the grid, over no widget but `except`
    bool FreeCellNear(float col, float row, WidgetSize size, const Widget* except, int& outCol, int& outRow) const;
    void Place(Widget& w, bool glide);
    void Glide();
    void PinSentinelBottom();
    void ParkTopmostFloor();
    void ScheduleRestackFollowup();
    void Restack();
    void OnDisplayChanged();
    void LogRestackAnomaly(const WidgetStackPlan& plan, HWND fg, DWORD swpErr, bool transition, bool restoredVisibility);
    void Tick();
    bool IsOurs(HWND h) const;
    // Bottom corner grips: -1 on the left, 1 on the right, 0 outside either grip.
    int GripAt(const Widget& w, POINT screen) const;
    void DragSize(Widget& w, POINT screen);
    LRESULT MouseActivate(const Widget& w, LPARAM lp) const;
    bool UpdateCursor(const Widget& w, LPARAM lp, LRESULT& r) const;
    bool Message(Widget& w, UINT m, WPARAM wp, LPARAM lp, LRESULT& r);
    bool OnWindowPosChanging(const Widget& w, WINDOWPOS* pos);
    bool OnMouseWheel(Widget& w, WPARAM wp) const;
    bool OnMouseLeave(Widget& w) const;
    bool OnLButtonDown(Widget& w);
    bool OnMouseMove(Widget& w);
    bool OnLButtonUpOrCapture(Widget& w, UINT m, LPARAM lp);
    void FinishResize(Widget& w);
    void FinishDrag(Widget& w);
    void Menu(Widget& w);
    void Activate(Widget& w);
    void Paint(Widget& w, Canvas& c);
    void PaintEdgeDrawer(Widget& w, Canvas& c, D2D1_RECT_F bounds);
    static void PaintShadow(Canvas& c, D2D1_RECT_F face, float radius = kWidgetRadius);
    // Notes and reminders: a click starts typing, keys edit, losing the focus ends it.
    void Click(Widget& w, POINT content);
    void StartEdit(Widget& w, int item);
    void EndEdit(Widget& w);
    bool Key(Widget& w, UINT m, WPARAM wp);
    bool HandleKeyDown(Widget& w, std::wstring& text, WPARAM wp, bool& changed);
    bool HandleKeyChar(Widget& w, std::wstring& text, wchar_t ch, bool& changed);
    bool HandleEnter(Widget& w, std::wstring& text, bool& changed);
    bool PasteClipboard(Widget& w);
    void Insert(Widget& w, const std::wstring& s);
    void PlaceImeWindow(Widget& w);
    // Photos: a picture from the folder, read and scaled on a worker thread.
    void PickFolder(Widget& w);
    void PickCity(Widget& w, POINT at);
    void LoadPhoto(Widget& w, bool another);
    void PhotoWorker();
    void SampleSystem();
    // File boxes and screen-edge drawers.
    static bool IsEdgeDrawer(const Widget& w);
    void UpdateBoxDragVisual(Widget* w, bool over, bool copy);
    void InitFileBox(Widget& w, bool startExpanded = false);
    void TeardownFileBox(Widget& w);
    void RebuildWidgetSurface(Widget& w);
    void LayoutEdgeDrawers(bool animate = false);
    void ApplyFileBoxGeometry(Widget& w, bool animating = false);
    void RequestBoxLoad(Widget& w);
    void OnBoxFilesReady(LPARAM lp);
    void OnBoxWatchNotify(Widget* w);
    void OnBoxFileOpDone(LPARAM lp);
    void OnBoxDropFiles(LPARAM lp);
    void FileWorker();
    void QueueBoxTransfer(Widget& w, std::vector<std::wstring> paths, bool copy, Widget* refreshSource = nullptr);
    void QueueBoxRecycle(Widget& w, std::wstring path);
    void QueueBoxReturnToDesktop(Widget& w, std::wstring path);
    void QueueBoxReturnFolder(Widget& w);
    void QueueBoxRemoveManaged(Widget& w);
    void MigrateLegacyManagedBoxes();
    void StashManagedBoxesToDesktop();
    void RestoreStashedBoxesFromDesktop();
    void StopFileWorker(bool cancelActive = false);
    void SetBoxCollapseMode(Widget& w, BoxCollapseMode mode, float initialEdgeRatio = -1.f);
    void SetBoxExpand(Widget& w, bool expanded, bool immediate = false);
    void CollapseSiblingDrawers(const Widget& active);
    void TickBoxAnimations();
    void TickBoxHoverTimers();
    void TickEdgeDrawerHover(Widget& w, ULONGLONG now, bool haveCursor, POINT cursor, const RECT& wa, const RECT& monitorRect, const BlockedEdges& blocked,
                             const std::vector<HWND>& widgetHwnds, bool busy);
    void TickRollupBoxHover(Widget& w, ULONGLONG now, bool haveCursor, POINT cursor, const RECT& monitorRect, const std::vector<HWND>& widgetHwnds, bool busy);
    void ReorderEdgeDrawers(Widget& w, float ratio);
    void EnsureBoxHoverWatch();
    void FlushBoxWatchDirty();
    void UpdateDrawerGameVisibility();
    void RestoreConflictingEdgeDrawers();
    BlockedEdges CurrentBlockedDrawerEdges() const;
    bool HandleFileBoxMouseMove(Widget& w, POINT screen);
    bool HandleFileBoxMouseLeave(Widget& w);
    bool HandleFileBoxWheel(Widget& w, WPARAM wp);
    bool HandleFileBoxClick(Widget& w, POINT content);
    bool HandleFileBoxDblClick(Widget& w, POINT content);
    bool HandleFileBoxFinishDrag(Widget& w);
    void ShowFileBoxMenu(Widget& w, POINT screenPt);
    void ShowFileBoxItemMenu(Widget& w, size_t itemIndex, POINT screenPt);
    void ShowSystemIconItemMenu(Widget& w, const BoxVisualItem& it, const std::vector<Widget*>& otherBoxes, POINT screenPt);
    void ExecuteFileBoxItemCommand(Widget& target, int cmd, const std::wstring& fullPath, bool isDir, bool isShortcut, const std::vector<Widget*>& otherBoxes);
    std::vector<MenuEntry> BuildFileBoxMenuEntries(const Widget& w) const;
    void ExecuteFileBoxMenuCommand(Widget& wd, int cmd, POINT screenPt);
    void PickBoxFolder(Widget& w);
    void AddSystemIconsToBox(Widget& w, const std::vector<DesktopSystemIcon>& icons);
    void RemoveSystemIconFromBox(Widget& w, DesktopSystemIcon icon);
    void MoveSystemIconToBox(Widget& from, Widget& to, DesktopSystemIcon icon);
    void RequestDesktopSysIconSync();
    void SyncDesktopSystemIcons() const;
    void ShowSystemIconPicker(Widget& w, POINT screenPt);
    void QueueEmptyRecycleBin(Widget& w);
    void NotifyTransferSummary(const BoxTransferResult& res, bool isReturnOp);

    struct FileJob {
        enum class Op { Load, Transfer, Recycle, ReturnSingle, ReturnFolder, ReturnAllManaged, ReturnAndRemove, EmptyRecycleBin };
        Op op = Op::Load;
        void* widget = nullptr;
        void* refreshSource = nullptr;
        unsigned gen = 0;
        unsigned epoch = 0;
        std::wstring folder;
        std::vector<std::wstring> folders;
        BoxSortMode sort = BoxSortMode::Name;
        UINT iconPx = 48;
        std::vector<std::wstring> paths;
        std::vector<DesktopSystemIcon> systemIcons;
        std::wstring singlePath;
        bool managed = false;
        bool copy = false;
        bool returnToDesktop = false;
        bool removeEmptyFolder = false;
    };

    void EnqueueFileJob(FileJob job, void* cancelLoadFor = nullptr);
    void RunBoxActionJob(const FileJob& job);
    void StartBoxWatch(Widget& w);
    void QueueBoxSingleOp(Widget& w, FileJob::Op op, std::wstring path);

    struct PhotoJob {
        std::wstring current;
        bool another = false;
        std::wstring folder;
        void* widget = nullptr;
        unsigned gen = 0;
        UINT pw = 0, ph = 0;
        HWND host = nullptr;
    };

    HINSTANCE instance_;
    HWND host_ = nullptr; // timers, the menu's owner
    HWND zSentinel_ = nullptr; // dedicated invisible 0x0 bottom sentinel
    HWND topmostFloor_ = nullptr; // dedicated invisible 0x0 topmost-band anchor
    HWINEVENTHOOK hook_ = nullptr, minHook_ = nullptr, showHook_ = nullptr, uncloakHook_ = nullptr;
    bool enabled_ = false;
    bool onRight_ = false;
    bool barVisible_ = true;
    int stageSide_ = 0;
    BarEdge barEdge_ = BarEdge::Bottom;
    RECT barRectPx_{};
    int baseBarWidthPx_ = 0;
    HMONITOR monitor_ = nullptr;
    std::vector<std::unique_ptr<Widget>> widgets_;
    // Saved widgets this screen has no room for (JSON): kept in the layout
    // file, with their notes, until a larger screen shows them again.
    std::vector<std::wstring> unplaced_;
    WidgetWorld world_;
    WidgetMaterial material_ = WidgetMaterial::Glass;
    std::unique_ptr<WeatherSource> weather_;
    std::unique_ptr<BluetoothBatteries> bluetooth_;
    std::unique_ptr<NetworkMonitor> network_;
    ChineseCalendar lunar_;
    int lastMinute_ = -1;
    uint64_t cpuIdle_ = 0, cpuTotal_ = 0; // the last GetSystemTimes
    bool diskSampled_ = false;
    ULONGLONG lastDiskSampleMs_ = 0;
    unsigned photoGen_ = 0;
    std::mutex photoMu_;
    std::condition_variable photoCv_;
    std::deque<PhotoJob> photoJobs_;
    bool photoStop_ = false;
    std::thread photoWorker_;
    bool oleReady_ = false;
    bool drawerAutoAlign_ = true;
    unsigned filesGen_ = 0;
    unsigned fileOpEpoch_ = 0;
    DesktopSysIconSyncGate sysIconSyncGate_;
    std::mutex fileMu_;
    std::condition_variable fileCv_;
    std::deque<FileJob> fileJobs_;
    bool fileStop_ = false;
    std::atomic<bool> fileCancel_{false};
    std::thread fileWorker_;
    bool skipStashOnExit_ = false;
    UINT boxHoverIntervalMs_ = 0;
    bool restackPosted_ = false;
    bool wasShowDesktop_ = false;
    int restackFollowupStage_ = 0;
    ULONGLONG lastRestackLog_ = 0;
    std::wstring lastRestackSig_;
    // Only Restack may change a widget's place in the z-order: anything else
    // (showing the window, a click, the system) is held back in WM_WINDOWPOSCHANGING.
    bool zMoving_ = false;
};

} // namespace atrium
