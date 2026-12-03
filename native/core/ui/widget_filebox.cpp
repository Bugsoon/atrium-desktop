// FileBox runtime: OLE drop target, background folder/icon worker, rollup & screen-edge drawer state machine, drag-snap, and inline interactions.

#include "ui/widget_internal.h"

#include "localization.h"
#include "log.h"
#include "shell/file_box_sysicons.h"
#include "shell/shell_icon.h"
#include "win32_path.h"
#include "../posted.h"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace atrium {

using namespace widget_detail;

namespace {

bool IsImageFileExt(std::wstring_view ext)
{
    static constexpr const wchar_t* kImageExts[] = {L".png", L".jpg", L".jpeg", L".webp", L".bmp", L".gif", L".heic", L".tif", L".tiff", L".ico"};
    return std::ranges::any_of(kImageExts, [ext](const wchar_t* candidate) { return ext == candidate; });
}

struct CachedBoxIcon {
    uint64_t modified = 0;
    uint64_t size = 0;
    UINT iconPx = 0;
    std::shared_ptr<const IconImage> icon;
};

struct BoxFilesPayload {
    void* widget = nullptr;
    unsigned gen = 0;
    std::wstring folder;
    bool missing = false;
    bool folderMissing = false;
    std::vector<BoxVisualItem> items;
};

struct BoxOpDonePayload {
    void* widget = nullptr;
    unsigned epoch = 0;
    bool removeWidget = false;
    bool refreshRecycleBoxes = false;
    bool refreshAllBoxes = false;
    bool isReturnOp = false;
    BoxTransferResult transferRes;
    std::vector<void*> refreshWidgets;
};

struct BoxDropPayload {
    void* widget = nullptr;
    std::vector<std::wstring> paths;
    std::vector<DesktopSystemIcon> systemIcons;
    bool copy = false;
};

DWORD PickDropEffect(DWORD allowed, bool copy, bool hasFiles, bool hasSystemIcons)
{
    if (!hasFiles && !hasSystemIcons)
        return DROPEFFECT_NONE;
    if (hasSystemIcons) {
        if (!copy && (allowed & DROPEFFECT_MOVE))
            return DROPEFFECT_MOVE;
        if (allowed & DROPEFFECT_COPY)
            return DROPEFFECT_COPY;
        if (allowed & DROPEFFECT_LINK)
            return DROPEFFECT_LINK;
        return (allowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
    }
    const DWORD preferred = copy ? DROPEFFECT_COPY : DROPEFFECT_MOVE;
    if (allowed & preferred)
        return preferred;
    if (allowed & DROPEFFECT_COPY)
        return DROPEFFECT_COPY;
    if (allowed & DROPEFFECT_MOVE)
        return DROPEFFECT_MOVE;
    return (allowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : DROPEFFECT_NONE;
}

class BoxDropTarget : public winrt::implements<BoxDropTarget, IDropTarget> {
public:
    using DragCallback = std::function<void(bool, bool)>;
    BoxDropTarget(HWND host, void* widget, DragCallback onDrag) : host_(host), widget_(widget), onDrag_(std::move(onDrag)) {}
    void Detach()
    {
        host_ = nullptr;
        widget_ = nullptr;
        onDrag_ = nullptr;
    }

    HRESULT __stdcall DragEnter(IDataObject* data, DWORD keyState, POINTL, DWORD* effect) override
    {
        if (!effect)
            return E_INVALIDARG;
        FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        hasFiles_ = data && data->QueryGetData(&fe) == S_OK;
        hasSystemIcons_ = data && !ExtractDesktopSystemIconsFromDataObject(data).empty();
        const bool copy = (keyState & MK_CONTROL) != 0;
        const bool ok = hasFiles_ || hasSystemIcons_;
        *effect = PickDropEffect(*effect, copy, hasFiles_, hasSystemIcons_);
        if (ok && *effect != DROPEFFECT_NONE && onDrag_)
            onDrag_(true, copy);
        return S_OK;
    }

    HRESULT __stdcall DragOver(DWORD keyState, POINTL, DWORD* effect) override
    {
        if (!effect)
            return E_INVALIDARG;
        const bool copy = (keyState & MK_CONTROL) != 0;
        const bool ok = hasFiles_ || hasSystemIcons_;
        *effect = PickDropEffect(*effect, copy, hasFiles_, hasSystemIcons_);
        if (ok && *effect != DROPEFFECT_NONE && onDrag_)
            onDrag_(true, copy);
        return S_OK;
    }

    HRESULT __stdcall DragLeave() override
    {
        hasFiles_ = false;
        hasSystemIcons_ = false;
        if (onDrag_)
            onDrag_(false, false);
        return S_OK;
    }

    HRESULT __stdcall Drop(IDataObject* data, DWORD keyState, POINTL, DWORD* effect) override
    {
        if (!effect)
            return E_INVALIDARG;
        const bool okAny = hasFiles_ || hasSystemIcons_;
        const bool copy = (keyState & MK_CONTROL) != 0;
        hasFiles_ = false;
        hasSystemIcons_ = false;
        if (onDrag_)
            onDrag_(false, false);
        *effect = DROPEFFECT_NONE;
        if (!okAny || !data || !host_ || !widget_)
            return S_OK;

        std::vector<DesktopSystemIcon> sysIcons = ExtractDesktopSystemIconsFromDataObject(data);
        std::vector<std::wstring> paths;
        FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM sm{};
        if (SUCCEEDED(data->GetData(&fe, &sm))) {
            if (auto* drop = static_cast<HDROP>(GlobalLock(sm.hGlobal))) {
                const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < count && i < 4096; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    if (len == 0 || len > 4096)
                        continue;
                    std::wstring path(len, L'\0');
                    if (DragQueryFileW(drop, i, path.data(), len + 1) == len)
                        paths.push_back(std::move(path));
                }
                GlobalUnlock(sm.hGlobal);
            }
            ReleaseStgMedium(&sm);
        }

        // Dropping Desktop "User's Files" also includes the user profile directory in CF_HDROP; never move it on disk.
        if (std::ranges::find(sysIcons, DesktopSystemIcon::UserFiles) != sysIcons.end()) {
            const std::wstring profileDir = UserProfileDir();
            if (!profileDir.empty())
                std::erase_if(paths, [&](const std::wstring& p) { return IsSamePath(p, profileDir); });
        }

        if (!paths.empty() || !sysIcons.empty()) {
            const bool copyOnlyFiles = copy && !paths.empty() && sysIcons.empty();
            auto payload = std::make_unique<BoxDropPayload>();
            payload->widget = widget_;
            payload->paths = std::move(paths);
            payload->systemIcons = std::move(sysIcons);
            payload->copy = copy;
            PostOwned(host_, WM_WIDGET_DROP_FILES, 0, std::move(payload));
            *effect = copyOnlyFiles ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        }
        return S_OK;
    }

private:
    HWND host_ = nullptr;
    void* widget_ = nullptr;
    DragCallback onDrag_;
    bool hasFiles_ = false;
    bool hasSystemIcons_ = false;
};

void AppendSystemIconItems(const std::vector<DesktopSystemIcon>& systemIcons, UINT iconPx, const std::atomic<bool>& cancel,
                           std::unordered_map<std::wstring, CachedBoxIcon>& iconCache, std::vector<BoxVisualItem>& out)
{
    for (DesktopSystemIcon icon : systemIcons) {
        if (cancel.load(std::memory_order_relaxed))
            break;
        BoxVisualItem v;
        v.isSystemIcon = true;
        v.systemIcon = icon;
        v.name = DesktopSystemIconId(icon);
        v.displayName = DesktopSystemIconDisplayName(icon);
        const uint64_t stamp = (icon == DesktopSystemIcon::RecycleBin) ? RecycleBinIconStamp() : 0ULL;
        const std::wstring cacheKey = std::wstring(L"sysicon:") + v.name;
        const auto cached = iconCache.find(cacheKey);
        if (cached != iconCache.end() && cached->second.modified == stamp && cached->second.iconPx == iconPx) {
            v.icon = cached->second.icon;
        } else {
            IconImage loaded;
            if (LoadDesktopSystemIconImage(icon, int(iconPx), loaded) && !loaded.Empty())
                v.icon = std::make_shared<const IconImage>(std::move(loaded));
            if (iconCache.size() >= 512)
                iconCache.clear();
            iconCache[cacheKey] = CachedBoxIcon{stamp, 0, iconPx, v.icon};
        }
        if (v.icon)
            v.iconKey = L"sys:" + std::to_wstring(iconPx) + L":" + std::to_wstring(stamp) + L":" + v.name;
        out.push_back(std::move(v));
    }
}

void AppendFolderFileItems(const std::wstring& folder, BoxSortMode sort, UINT iconPx, const std::atomic<bool>& cancel,
                           std::unordered_map<std::wstring, CachedBoxIcon>& iconCache, std::vector<BoxVisualItem>& out)
{
    const std::vector<BoxFileEntry> entries = EnumerateBoxFolder(folder, sort);
    out.reserve(out.size() + entries.size());
    for (const BoxFileEntry& e : entries) {
        if (cancel.load(std::memory_order_relaxed))
            break;
        BoxVisualItem v;
        v.name = e.name;
        v.displayName = e.displayName;
        v.fullPath = e.fullPath;
        v.isDir = e.isDir;
        v.isShortcut = e.isShortcut;

        const std::wstring cacheKey = NormalizePathCompare(e.fullPath);
        const auto cached = iconCache.find(cacheKey);
        if (cached != iconCache.end() && cached->second.modified == e.modified && cached->second.size == e.size && cached->second.iconPx == iconPx) {
            v.icon = cached->second.icon;
        } else {
            IconImage loaded;
            if (LoadShellImage(e.fullPath, iconPx, loaded, !e.isDir && IsImageFileExt(e.extension)) && !loaded.Empty())
                v.icon = std::make_shared<const IconImage>(std::move(loaded));
            if (iconCache.size() >= 512)
                iconCache.clear();
            iconCache[cacheKey] = CachedBoxIcon{e.modified, e.size, iconPx, v.icon};
        }
        if (v.icon)
            v.iconKey = L"box:" + std::to_wstring(iconPx) + L":" + std::to_wstring(e.modified) + L":" + e.fullPath;
        out.push_back(std::move(v));
    }
}

std::unique_ptr<BoxFilesPayload> BuildBoxFilesPayload(void* widget, unsigned gen, const std::wstring& folder, const std::vector<DesktopSystemIcon>& systemIcons,
                                                      BoxSortMode sort, UINT iconPx, const std::atomic<bool>& cancel,
                                                      std::unordered_map<std::wstring, CachedBoxIcon>& iconCache)
{
    auto payload = std::make_unique<BoxFilesPayload>();
    payload->widget = widget;
    payload->gen = gen;
    payload->folder = folder;
    AppendSystemIconItems(systemIcons, iconPx, cancel, iconCache, payload->items);

    const DWORD attrs = folder.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(folder.c_str());
    const bool dirOk = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!dirOk) {
        payload->missing = payload->items.empty();
        payload->folderMissing = true;
    } else {
        AppendFolderFileItems(folder, sort, iconPx, cancel, iconCache, payload->items);
    }
    return payload;
}

} // namespace

void DesktopWidgets::UpdateBoxDragVisual(Widget* wd, bool over, bool copy)
{
    if (!Has(wd) || wd->kind != WidgetKind::FileBox || !wd->surface)
        return;
    const bool changed = wd->content.boxDragOver != over || wd->content.boxDragCopy != copy;
    wd->content.boxDragOver = over;
    wd->content.boxDragCopy = copy;
    if (over) {
        wd->pendingCollapse = false;
        wd->pendingExpand = false;
        if (wd->content.collapseMode != BoxCollapseMode::None && wd->expandTarget < 0.5f) {
            if (IsEdgeDrawer(*wd))
                CollapseSiblingDrawers(*wd);
            SetBoxExpand(*wd, true);
        }
    } else if (wd->content.collapseMode != BoxCollapseMode::None) {
        wd->pendingCollapse = true;
        wd->hoverChangeAt = GetTickCount64();
        SetTimer(host_, kBoxHoverTimer, 40, nullptr);
    }
    if (changed)
        wd->surface->Invalidate();
}

void DesktopWidgets::InitFileBox(Widget& w, bool startExpanded)
{
    TeardownFileBox(w);
    if (w.kind != WidgetKind::FileBox)
        return;

    if (w.content.title.empty())
        w.content.title = w.content.folder.empty() ? Tr(L"File Box") : FileNameOfPath(w.content.folder);

    if (w.content.managed) {
        if (w.content.folder.empty())
            w.content.folder = EnsureManagedBoxDir(w.content.title);
        else
            EnsureDirectoryTree(w.content.folder);
    }

    const bool openNow = w.content.collapseMode == BoxCollapseMode::None || startExpanded;
    w.content.boxExpandT = openNow ? 1.f : 0.f;
    w.expandTarget = openNow ? 1.f : 0.f;
    w.expandFrom = w.content.boxExpandT;
    w.expandStartMs = 0.0;
    w.pendingExpand = false;
    w.pendingCollapse = false;
    w.drawerHiddenForGame = false;
    w.waitEdgeLeave = false;
    w.drawerHostMode = IsEdgeDrawer(w) && openNow;
    w.lastDrawerOpacity = w.drawerHostMode ? 1.f : (IsEdgeDrawer(w) ? 0.f : 1.f);

    if (w.surface && w.surface->Hwnd() && oleReady_) {
        Widget* wp = &w;
        auto drop = winrt::make_self<BoxDropTarget>(host_, wp, [this, wp](bool over, bool copy) { UpdateBoxDragVisual(wp, over, copy); });
        if (SUCCEEDED(RegisterDragDrop(w.surface->Hwnd(), drop.get())))
            w.dropTarget = drop.as<IDropTarget>();
    }

    StartBoxWatch(w);
    EnsureBoxHoverWatch();
    RequestBoxLoad(w);
}

void DesktopWidgets::StartBoxWatch(Widget& w)
{
    if (w.watch || w.content.folder.empty() || GetFileAttributesW(w.content.folder.c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    Widget* wp = &w;
    HWND host = host_;
    w.watch = std::make_unique<FileBoxWatch>();
    w.watch->Start(w.content.folder, [host, wp]() { PostMessageW(host, WM_WIDGET_WATCH, 0, reinterpret_cast<LPARAM>(wp)); });
}

void DesktopWidgets::EnqueueFileJob(FileJob job, void* cancelLoadFor)
{
    job.epoch = fileOpEpoch_;
    if (job.op != FileJob::Op::Load)
        sysIconSyncGate_.OnFileOpQueued();
    if (!fileWorker_.joinable()) {
        fileStop_ = false;
        fileCancel_.store(false, std::memory_order_relaxed);
        fileWorker_ = std::thread([this]() { FileWorker(); });
    }
    {
        std::lock_guard g(fileMu_);
        if (cancelLoadFor)
            std::erase_if(fileJobs_, [&](const FileJob& j) { return j.op == FileJob::Op::Load && j.widget == cancelLoadFor; });
        fileJobs_.push_back(std::move(job));
    }
    fileCv_.notify_one();
}

void DesktopWidgets::TeardownFileBox(Widget& w)
{
    if (w.dropTarget) {
        if (w.surface && w.surface->Hwnd())
            RevokeDragDrop(w.surface->Hwnd());
        w.dropTarget = nullptr;
    }
    if (w.watch) {
        w.watch->Stop();
        w.watch.reset();
    }
}

void DesktopWidgets::RebuildWidgetSurface(Widget& w)
{
    TeardownFileBox(w);
    if (w.surface) {
        w.surface->Hide(false);
        w.surface.reset();
    }
    const bool drawer = IsEdgeDrawer(w);
    w.surface = std::make_unique<Surface>(instance_, L"Atrium Widget", Editable(w.kind), 14.f, true);
    w.surface->SetRadius(kWidgetRadius);
    w.surface->SetGlassless(drawer ? !w.drawerHostMode || material_ == WidgetMaterial::Color : material_ == WidgetMaterial::Color);
    w.surface->paint = [this, &w](Canvas& c) { Paint(w, c); };
    w.surface->message = [this, &w](UINT m, WPARAM wp2, LPARAM lp, LRESULT& r) { return Message(w, m, wp2, lp, r); };
    InitFileBox(w, w.expandTarget > 0.5f);
}

void DesktopWidgets::RequestBoxLoad(Widget& w)
{
    if (w.kind != WidgetKind::FileBox || w.removing)
        return;
    const unsigned gen = ++filesGen_;
    w.filesGen = gen;
    FileJob job;
    job.op = FileJob::Op::Load;
    job.widget = &w;
    job.gen = gen;
    job.folder = w.content.folder;
    job.managed = w.content.managed;
    job.systemIcons = w.content.systemIcons;
    job.sort = w.content.sortMode;
    job.iconPx = UINT(std::clamp(int(std::lround(kBoxIconDip * Scale())), 24, 96));
    EnqueueFileJob(std::move(job), &w);
}

void DesktopWidgets::RunBoxActionJob(const FileJob& job)
{
    auto done = std::make_unique<BoxOpDonePayload>();
    done->widget = job.widget;
    done->epoch = job.epoch;
    if (job.widget)
        done->refreshWidgets.push_back(job.widget);
    if (job.refreshSource && job.refreshSource != job.widget)
        done->refreshWidgets.push_back(job.refreshSource);

    switch (job.op) {
    case FileJob::Op::Transfer:
        done->transferRes = TransferFilesToFolder(job.paths, job.folder, job.copy, &fileCancel_);
        Log(L"filebox: %s %d/%zu item(s) (failed %d, locked %d, denied %d, pubCopy %d) -> %s", job.copy ? L"copy" : L"move", done->transferRes.succeeded,
            job.paths.size(), done->transferRes.failed, done->transferRes.lockedFailed, done->transferRes.accessDeniedFailed,
            done->transferRes.publicDesktopCopied, job.folder.c_str());
        break;
    case FileJob::Op::Recycle: RecycleFile(job.singlePath, &fileCancel_); break;
    case FileJob::Op::ReturnSingle: {
        done->isReturnOp = true;
        const std::wstring desktop = UserDesktopDir();
        if (!desktop.empty())
            done->transferRes = TransferFilesToFolder({job.singlePath}, desktop, false, &fileCancel_);
        break;
    }
    case FileJob::Op::ReturnFolder: {
        done->isReturnOp = true;
        done->transferRes = ReturnFolderFilesToDesktop(job.folder, {}, job.removeEmptyFolder, &fileCancel_);
        if (job.removeEmptyFolder) {
            const std::wstring root = AtriumBoxesRootDir();
            if (!root.empty())
                RemoveEmptyBoxDirectory(root);
        }
        break;
    }
    case FileJob::Op::ReturnAllManaged:
        done->isReturnOp = true;
        done->refreshAllBoxes = true;
        for (const std::wstring& dir : job.folders) {
            const BoxTransferResult part = ReturnFolderFilesToDesktop(dir, {}, false, &fileCancel_);
            done->transferRes.succeeded += part.succeeded;
            done->transferRes.failed += part.failed;
            done->transferRes.lockedFailed += part.lockedFailed;
            done->transferRes.accessDeniedFailed += part.accessDeniedFailed;
            done->transferRes.publicDesktopCopied += part.publicDesktopCopied;
        }
        break;
    case FileJob::Op::ReturnAndRemove: {
        done->isReturnOp = true;
        if (job.returnToDesktop) {
            done->transferRes = ReturnFolderFilesToDesktop(job.folder, {}, job.removeEmptyFolder, &fileCancel_);
            const std::wstring root = AtriumBoxesRootDir();
            if (!root.empty())
                RemoveEmptyBoxDirectory(root);
        }
        done->removeWidget = (done->transferRes.failed == 0);
        break;
    }
    case FileJob::Op::EmptyRecycleBin:
        SHEmptyRecycleBinW(nullptr, nullptr, 0);
        NotifyDesktopIconsUpdated();
        done->refreshRecycleBoxes = true;
        break;
    case FileJob::Op::Load:
    default: break;
    }
    if (!fileCancel_.load(std::memory_order_relaxed))
        PostOwned(host_, WM_WIDGET_FILEOP_DONE, 0, std::move(done));
}

void DesktopWidgets::FileWorker()
{
    std::unordered_map<std::wstring, CachedBoxIcon> iconCache;
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        FileJob job;
        {
            std::unique_lock lock(fileMu_);
            fileCv_.wait(lock, [&] { return fileStop_ || !fileJobs_.empty(); });
            if (fileStop_ && (fileCancel_.load(std::memory_order_relaxed) || fileJobs_.empty()))
                break;
            if (fileJobs_.empty())
                continue;
            job = std::move(fileJobs_.front());
            fileJobs_.pop_front();
        }

        if (job.op == FileJob::Op::Load) {
            auto payload = BuildBoxFilesPayload(job.widget, job.gen, job.folder, job.systemIcons, job.sort, job.iconPx, fileCancel_, iconCache);
            if (!fileCancel_.load(std::memory_order_relaxed))
                PostOwned(host_, WM_WIDGET_FILES, 0, std::move(payload));
        } else {
            RunBoxActionJob(job);
        }
    }
    if (SUCCEEDED(comHr))
        CoUninitialize();
}

void DesktopWidgets::OnBoxFilesReady(LPARAM lp)
{
    auto payload = TakePosted<BoxFilesPayload>(lp);
    auto* wd = static_cast<Widget*>(payload->widget);
    if (!Has(wd) || wd->removing || wd->kind != WidgetKind::FileBox || payload->gen != wd->filesGen)
        return;

    if (wd->surface) {
        std::unordered_set<std::wstring> keepKeys;
        keepKeys.reserve(payload->items.size());
        for (const auto& item : payload->items) {
            if (!item.iconKey.empty())
                keepKeys.insert(item.iconKey);
        }
        for (const auto& old : wd->content.boxItems) {
            if (!old.iconKey.empty() && !keepKeys.contains(old.iconKey))
                wd->surface->ForgetImage(old.iconKey);
        }
    }
    if (wd->transferring == 0)
        wd->watchDirty = false;
    wd->content.boxItems = std::move(payload->items);
    wd->content.boxMissing = payload->missing;
    wd->content.boxLoaded = true;
    wd->content.boxHoverItem = -1;
    const FileBoxGridMetrics m =
        ComputeFileBoxGrid(WidgetWidth(wd->size), WidgetHeight(wd->size), wd->content.boxItems.size(), !IsEdgeDrawer(*wd), wd->content.boxDragOver);
    wd->content.scroll = std::clamp(wd->content.scroll, 0.f, m.scrollMax);

    if (wd->surface)
        wd->surface->Invalidate();
}

void DesktopWidgets::OnBoxWatchNotify(Widget* w)
{
    if (!Has(w) || w->removing || w->kind != WidgetKind::FileBox)
        return;
    w->watchDirty = true;
    if (w->transferring == 0)
        SetTimer(host_, kBoxWatchTimer, 180, nullptr);
}

void DesktopWidgets::FlushBoxWatchDirty()
{
    KillTimer(host_, kBoxWatchTimer);
    for (auto& w : widgets_) {
        if (!w->removing && w->kind == WidgetKind::FileBox && w->watchDirty && w->transferring == 0) {
            w->watchDirty = false;
            RequestBoxLoad(*w);
        }
    }
}

void DesktopWidgets::NotifyTransferSummary(const BoxTransferResult& res, bool isReturnOp)
{
    if (!onNotice)
        return;
    if (res.lockedFailed > 0) {
        onNotice(Tr(L"File Box"), TrFormat(L"%d file(s) are in use by another app and were left untouched.", res.lockedFailed));
    } else if (res.accessDeniedFailed > 0) {
        onNotice(Tr(L"File Box"), TrFormat(L"%d item(s) could not be moved due to permissions and were left untouched.", res.accessDeniedFailed));
    } else if (res.publicDesktopCopied > 0) {
        onNotice(Tr(L"File Box"), TrFormat(L"Copied %d Public Desktop item(s) into the box (originals kept on Desktop).", res.publicDesktopCopied));
    } else if (isReturnOp && res.failed > 0) {
        onNotice(Tr(L"File Box"), TrFormat(L"%d file(s) could not be returned to Desktop and remain in Atrium Boxes.", res.failed));
    }
}

void DesktopWidgets::OnBoxFileOpDone(LPARAM lp)
{
    auto done = TakePosted<BoxOpDonePayload>(lp);
    const bool tracked = done->epoch == fileOpEpoch_;
    struct SyncScope {
        DesktopWidgets* self = nullptr;
        bool active = false;
        SyncScope(DesktopWidgets* s, bool on) : self(s), active(on) {}
        SyncScope(const SyncScope&) = delete;
        SyncScope& operator=(const SyncScope&) = delete;
        ~SyncScope()
        {
            if (active && self->sysIconSyncGate_.OnFileOpFinished())
                self->SyncDesktopSystemIcons();
        }
    } syncScope(this, tracked);
    NotifyTransferSummary(done->transferRes, done->isReturnOp);
    if (done->removeWidget) {
        auto* wd = static_cast<Widget*>(done->widget);
        if (Has(wd))
            RemoveNow(*wd);
        EnsureBoxHoverWatch();
        return;
    }
    // If ReturnAndRemove failed to return some files (e.g. locked), restore the box so files are never stranded.
    if (done->isReturnOp && done->transferRes.failed > 0) {
        auto* wd = static_cast<Widget*>(done->widget);
        if (Has(wd) && wd->removing && wd->kind == WidgetKind::FileBox) {
            wd->removing = false;
            InitFileBox(*wd, true);
            Place(*wd, false);
            if (IsEdgeDrawer(*wd))
                LayoutEdgeDrawers(false);
            Restack();
            EnsureBoxHoverWatch();
            return;
        }
    }

    for (void* p : done->refreshWidgets) {
        auto* wd = static_cast<Widget*>(p);
        if (!Has(wd) || wd->kind != WidgetKind::FileBox)
            continue;
        wd->transferring = std::max(0, wd->transferring - 1);
        wd->watchDirty = false;
        if (wd->removing)
            continue;
        StartBoxWatch(*wd);
        RequestBoxLoad(*wd);
    }
    if (done->refreshAllBoxes) {
        for (auto& candidate : widgets_) {
            if (!candidate->removing && candidate->kind == WidgetKind::FileBox)
                RequestBoxLoad(*candidate);
        }
    }
    if (done->refreshRecycleBoxes) {
        for (auto& candidate : widgets_) {
            if (candidate->removing || candidate->kind != WidgetKind::FileBox)
                continue;
            const bool already = std::ranges::find(done->refreshWidgets, candidate.get()) != done->refreshWidgets.end();
            const bool hasBin = std::ranges::find(candidate->content.systemIcons, DesktopSystemIcon::RecycleBin) != candidate->content.systemIcons.end();
            if (!already && hasBin)
                RequestBoxLoad(*candidate);
        }
    }
    EnsureBoxHoverWatch();
}

void DesktopWidgets::OnBoxDropFiles(LPARAM lp)
{
    auto drop = TakePosted<BoxDropPayload>(lp);
    auto* wd = static_cast<Widget*>(drop->widget);
    if (!Has(wd) || wd->removing || wd->kind != WidgetKind::FileBox)
        return;
    if (!drop->paths.empty())
        QueueBoxTransfer(*wd, std::move(drop->paths), drop->copy);
    if (!drop->systemIcons.empty())
        AddSystemIconsToBox(*wd, drop->systemIcons);
}

void DesktopWidgets::QueueBoxTransfer(Widget& w, std::vector<std::wstring> paths, bool copy, Widget* refreshSource)
{
    if (w.removing || paths.empty())
        return;
    if (w.content.managed) {
        if (w.content.folder.empty())
            w.content.folder = EnsureManagedBoxDir(w.content.title);
        else
            EnsureDirectoryTree(w.content.folder);
    }
    if (w.content.folder.empty())
        return;

    ++w.transferring;
    if (refreshSource && refreshSource != &w)
        ++refreshSource->transferring;
    EnsureBoxHoverWatch();
    FileJob job;
    job.op = FileJob::Op::Transfer;
    job.widget = &w;
    job.refreshSource = refreshSource;
    job.folder = w.content.folder;
    job.paths = std::move(paths);
    job.copy = copy;
    EnqueueFileJob(std::move(job));
}

void DesktopWidgets::QueueBoxRemoveManaged(Widget& w)
{
    if (w.kind != WidgetKind::FileBox) {
        Remove(w);
        return;
    }
    if (w.removing)
        return;
    w.removing = true;
    const bool wasEdge = IsEdgeDrawer(w);
    TeardownFileBox(w);
    if (w.surface)
        w.surface->Hide(false);
    if (wasEdge)
        LayoutEdgeDrawers(true);

    const std::wstring folder = w.content.folder;
    const bool anyOtherUsingFolder = !folder.empty() && std::ranges::any_of(widgets_, [&](const auto& p) {
        return p.get() != &w && !p->removing && p->kind == WidgetKind::FileBox && !p->content.folder.empty() && IsSamePath(p->content.folder, folder);
    });

    FileJob job;
    job.op = FileJob::Op::ReturnAndRemove;
    job.widget = &w;
    job.folder = folder;
    job.managed = w.content.managed;
    job.returnToDesktop = true;
    job.removeEmptyFolder = !anyOtherUsingFolder;
    EnqueueFileJob(std::move(job), &w);
}

void DesktopWidgets::StopFileWorker(bool cancelActive)
{
    if (cancelActive)
        fileCancel_.store(true, std::memory_order_release);
    {
        std::lock_guard g(fileMu_);
        fileStop_ = true;
        if (cancelActive)
            fileJobs_.clear();
        else
            std::erase_if(fileJobs_, [](const FileJob& j) { return j.op == FileJob::Op::Load; });
    }
    fileCv_.notify_all();
    if (fileWorker_.joinable())
        fileWorker_.join();
    fileStop_ = false;
    fileCancel_.store(false, std::memory_order_relaxed);
}

} // namespace atrium
