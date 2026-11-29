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
    for (const wchar_t* candidate : kImageExts) {
        if (ext == candidate)
            return true;
    }
    return false;
}

struct BoxFilesPayload {
    void* widget = nullptr;
    unsigned gen = 0;
    std::wstring folder;
    bool missing = false;
    bool folderMissing = false;
    std::vector<std::wstring> presentNames;
    std::vector<BoxVisualItem> items;
};

struct BoxOpDonePayload {
    void* widget = nullptr;
    bool removeWidget = false;
    bool refreshRecycleBoxes = false;
    std::vector<void*> refreshWidgets;
    std::vector<std::wstring> addedNames;
    std::vector<std::wstring> removedFromSourceNames;
    bool singleRemoved = false;
    std::wstring singleRemovedName;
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
                for (UINT i = 0; i < count && i < 256; ++i) {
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

    if (w.content.folder.empty() && w.content.managed)
        w.content.folder = AtriumBoxesRootDir();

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
    if (job.managed)
        job.filterNames = w.content.managedItems;
    job.systemIcons = w.content.systemIcons;
    job.sort = w.content.sortMode;
    job.iconPx = UINT(std::clamp(int(std::lround(kBoxIconDip * Scale())), 24, 96));
    EnqueueFileJob(std::move(job), &w);
}

void DesktopWidgets::FileWorker()
{
    struct CachedBoxIcon {
        uint64_t modified = 0;
        uint64_t size = 0;
        UINT iconPx = 0;
        std::shared_ptr<const IconImage> icon;
    };
    std::unordered_map<std::wstring, CachedBoxIcon> iconCache;

    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        FileJob job;
        {
            std::unique_lock lock(fileMu_);
            fileCv_.wait(lock, [&] { return fileStop_ || !fileJobs_.empty(); });
            if (fileStop_)
                break;
            job = std::move(fileJobs_.front());
            fileJobs_.pop_front();
        }

        if (job.op == FileJob::Op::Load) {
            auto payload = std::make_unique<BoxFilesPayload>();
            payload->widget = job.widget;
            payload->gen = job.gen;
            payload->folder = job.folder;

            for (const BoxSystemIconEntry& se : job.systemIcons) {
                if (fileCancel_.load(std::memory_order_relaxed))
                    break;
                BoxVisualItem v;
                v.isSystemIcon = true;
                v.systemIcon = se.icon;
                v.name = DesktopSystemIconId(se.icon);
                v.displayName = DesktopSystemIconDisplayName(se.icon);
                const uint64_t stamp = (se.icon == DesktopSystemIcon::RecycleBin) ? RecycleBinIconStamp() : 0ULL;
                const std::wstring cacheKey = std::wstring(L"sysicon:") + v.name;
                const auto cached = iconCache.find(cacheKey);
                if (cached != iconCache.end() && cached->second.modified == stamp && cached->second.iconPx == job.iconPx) {
                    v.icon = cached->second.icon;
                } else {
                    IconImage loaded;
                    if (LoadDesktopSystemIconImage(se.icon, int(job.iconPx), loaded) && !loaded.Empty())
                        v.icon = std::make_shared<const IconImage>(std::move(loaded));
                    if (iconCache.size() >= 512)
                        iconCache.clear();
                    iconCache[cacheKey] = CachedBoxIcon{stamp, 0, job.iconPx, v.icon};
                }
                if (v.icon)
                    v.iconKey = L"sys:" + std::to_wstring(job.iconPx) + L":" + std::to_wstring(stamp) + L":" + v.name;
                payload->items.push_back(std::move(v));
            }

            const DWORD attrs = job.folder.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(job.folder.c_str());
            const bool dirOk = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (!dirOk) {
                payload->missing = !job.managed && payload->items.empty();
                payload->folderMissing = true;
            } else if (!job.managed || !job.filterNames.empty()) {
                std::unordered_set<std::wstring> allowed;
                if (job.managed) {
                    allowed.reserve(job.filterNames.size());
                    for (const std::wstring& n : job.filterNames)
                        allowed.insert(FoldCase(n));
                }
                const std::vector<BoxFileEntry> entries = EnumerateBoxFolder(job.folder, job.sort);
                payload->items.reserve(entries.size());
                for (const BoxFileEntry& e : entries) {
                    if (fileCancel_.load(std::memory_order_relaxed))
                        break;
                    if (job.managed) {
                        const std::wstring folded = FoldCase(e.name);
                        if (!allowed.contains(folded))
                            continue;
                        payload->presentNames.push_back(folded);
                    }
                    BoxVisualItem v;
                    v.name = e.name;
                    v.displayName = e.displayName;
                    v.fullPath = e.fullPath;
                    v.isDir = e.isDir;
                    v.isShortcut = e.isShortcut;

                    const std::wstring cacheKey = NormalizePathCompare(e.fullPath);
                    const auto cached = iconCache.find(cacheKey);
                    if (cached != iconCache.end() && cached->second.modified == e.modified && cached->second.size == e.size &&
                        cached->second.iconPx == job.iconPx) {
                        v.icon = cached->second.icon;
                    } else {
                        IconImage loaded;
                        if (LoadShellImage(e.fullPath, job.iconPx, loaded, !e.isDir && IsImageFileExt(e.extension)) && !loaded.Empty()) {
                            ApplySquircleMaskIfFullBleed(loaded);
                            v.icon = std::make_shared<const IconImage>(std::move(loaded));
                        }
                        if (iconCache.size() >= 512)
                            iconCache.clear();
                        iconCache[cacheKey] = CachedBoxIcon{e.modified, e.size, job.iconPx, v.icon};
                    }
                    if (v.icon)
                        v.iconKey = L"box:" + std::to_wstring(job.iconPx) + L":" + std::to_wstring(e.modified) + L":" + e.fullPath;
                    payload->items.push_back(std::move(v));
                }
            }
            if (!fileCancel_.load(std::memory_order_relaxed))
                PostOwned(host_, WM_WIDGET_FILES, 0, std::move(payload));
            continue;
        }

        if (job.op == FileJob::Op::RefreshDesktop) {
            RefreshDesktopShellView();
            continue;
        }

        auto done = std::make_unique<BoxOpDonePayload>();
        done->widget = job.widget;
        if (job.widget)
            done->refreshWidgets.push_back(job.widget);
        if (job.refreshSource && job.refreshSource != job.widget)
            done->refreshWidgets.push_back(job.refreshSource);

        if (job.op == FileJob::Op::Transfer) {
            const BoxTransferResult res = TransferFilesToFolder(job.paths, job.folder, job.copy, &fileCancel_);
            done->addedNames.reserve(res.destPaths.size());
            for (const std::wstring& dp : res.destPaths) {
                const std::wstring name = FileNameOfPath(dp);
                if (IsSafeFileNameSegment(name))
                    done->addedNames.push_back(name);
            }
            if (!job.copy && job.refreshSource) {
                for (const std::wstring& rawSrc : job.paths) {
                    const std::wstring src = NormalizeBoxFolderPath(rawSrc);
                    if (!src.empty() && GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) {
                        const std::wstring name = FileNameOfPath(src);
                        if (IsSafeFileNameSegment(name))
                            done->removedFromSourceNames.push_back(name);
                    }
                }
            }
            Log(L"filebox: %s %d/%zu item(s) (failed %d) -> %s", job.copy ? L"copy" : L"move", res.succeeded, job.paths.size(), res.failed,
                job.folder.c_str());
        } else if (job.op == FileJob::Op::Recycle) {
            if (RecycleFile(job.singlePath, &fileCancel_)) {
                done->singleRemoved = true;
                done->singleRemovedName = job.removeName;
            }
        } else if (job.op == FileJob::Op::ReturnSingle) {
            const std::wstring desktop = UserDesktopDir();
            if (!desktop.empty() && TransferFilesToFolder({job.singlePath}, desktop, false, &fileCancel_).succeeded > 0) {
                done->singleRemoved = true;
                done->singleRemovedName = job.removeName;
            }
        } else if (job.op == FileJob::Op::ReturnNamed) {
            ReturnNamedFilesToDesktop(job.folder, job.filterNames, {}, job.removeEmptyFolder, &fileCancel_);
        } else if (job.op == FileJob::Op::ReturnAndRemove) {
            if (job.returnToDesktop) {
                if (job.managed)
                    ReturnNamedFilesToDesktop(job.folder, job.filterNames, {}, job.removeEmptyFolder, &fileCancel_);
                else
                    ReturnFolderFilesToDesktop(job.folder, {}, job.removeEmptyFolder, &fileCancel_);
            }
            done->removeWidget = true;
        } else if (job.op == FileJob::Op::EmptyRecycleBin) {
            SHEmptyRecycleBinW(nullptr, nullptr, 0);
            RefreshDesktopShellView();
            done->refreshRecycleBoxes = true;
        }
        if (!fileCancel_.load(std::memory_order_relaxed))
            PostOwned(host_, WM_WIDGET_FILEOP_DONE, 0, std::move(done));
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
    const FileBoxGridMetrics m = ComputeFileBoxGrid(WidgetWidth(wd->size), WidgetHeight(wd->size), wd->content.boxItems.size(),
                                                      !IsEdgeDrawer(*wd), wd->content.boxDragOver);
    wd->content.scroll = std::clamp(wd->content.scroll, 0.f, m.scrollMax);

    if (wd->content.managed && wd->transferring == 0) {
        bool pruned = false;
        if (payload->folderMissing) {
            if (!wd->content.managedItems.empty()) {
                wd->content.managedItems.clear();
                pruned = true;
            }
        } else {
            std::unordered_set<std::wstring> present(payload->presentNames.begin(), payload->presentNames.end());
            const size_t before = wd->content.managedItems.size();
            std::erase_if(wd->content.managedItems, [&](const std::wstring& n) { return !present.contains(FoldCase(n)); });
            pruned = wd->content.managedItems.size() != before;
        }
        if (pruned)
            Save();
    }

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

void DesktopWidgets::OnBoxFileOpDone(LPARAM lp)
{
    auto done = TakePosted<BoxOpDonePayload>(lp);
    if (done->removeWidget) {
        auto* wd = static_cast<Widget*>(done->widget);
        if (Has(wd))
            RemoveNow(*wd);
        EnsureBoxHoverWatch();
        return;
    }

    bool savedAny = false;
    for (void* p : done->refreshWidgets) {
        auto* wd = static_cast<Widget*>(p);
        if (!Has(wd) || wd->kind != WidgetKind::FileBox)
            continue;
        wd->transferring = std::max(0, wd->transferring - 1);
        wd->watchDirty = false;
        if (wd->removing)
            continue;
        if (wd->content.managed) {
            if (wd == done->widget) {
                if (AppendUniqueManagedNames(wd->content.managedItems, done->addedNames))
                    savedAny = true;
                if (done->singleRemoved && !done->singleRemovedName.empty() &&
                    RemoveManagedNames(wd->content.managedItems, {done->singleRemovedName})) {
                    savedAny = true;
                }
            } else if (!done->removedFromSourceNames.empty()) {
                if (RemoveManagedNames(wd->content.managedItems, done->removedFromSourceNames))
                    savedAny = true;
            }
        }
        StartBoxWatch(*wd);
        RequestBoxLoad(*wd);
    }
    if (done->refreshRecycleBoxes) {
        for (auto& candidate : widgets_) {
            if (candidate->removing || candidate->kind != WidgetKind::FileBox)
                continue;
            const bool already = std::ranges::find(done->refreshWidgets, candidate.get()) != done->refreshWidgets.end();
            const bool hasBin =
                std::ranges::any_of(candidate->content.systemIcons, [](const BoxSystemIconEntry& se) { return se.icon == DesktopSystemIcon::RecycleBin; });
            if (!already && hasBin)
                RequestBoxLoad(*candidate);
        }
    }
    if (savedAny)
        Save();
    EnsureBoxHoverWatch();
}

void DesktopWidgets::OnBoxDropFiles(LPARAM lp)
{
    auto drop = TakePosted<BoxDropPayload>(lp);
    auto* wd = static_cast<Widget*>(drop->widget);
    if (!Has(wd) || wd->removing || wd->kind != WidgetKind::FileBox)
        return;
    if (!drop->systemIcons.empty())
        AddSystemIconsToBox(*wd, drop->systemIcons, !drop->copy);
    if (!drop->paths.empty())
        QueueBoxTransfer(*wd, std::move(drop->paths), drop->copy);
}

void DesktopWidgets::QueueBoxTransfer(Widget& w, std::vector<std::wstring> paths, bool copy, Widget* refreshSource)
{
    if (w.removing || paths.empty())
        return;
    if (w.content.managed && w.content.folder.empty())
        w.content.folder = AtriumBoxesRootDir();
    if (w.content.folder.empty())
        return;

    if (w.content.managed && !copy) {
        std::vector<std::wstring> samePoolNames;
        std::vector<std::wstring> externalPaths;
        for (const std::wstring& raw : paths) {
            const std::wstring np = NormalizeBoxFolderPath(raw);
            if (np.empty())
                continue;
            if (IsSamePath(ParentDirOfPath(np), w.content.folder) && GetFileAttributesW(np.c_str()) != INVALID_FILE_ATTRIBUTES) {
                const std::wstring name = FileNameOfPath(np);
                if (IsSafeFileNameSegment(name))
                    samePoolNames.push_back(name);
            } else {
                externalPaths.push_back(np);
            }
        }
        if (!samePoolNames.empty()) {
            std::vector<Widget*> changedSources;
            for (auto& other : widgets_) {
                if (other.get() == &w || other->removing || other->kind != WidgetKind::FileBox || !other->content.managed)
                    continue;
                if (IsSamePath(other->content.folder, w.content.folder) && RemoveManagedNames(other->content.managedItems, samePoolNames))
                    changedSources.push_back(other.get());
            }
            const bool added = AppendUniqueManagedNames(w.content.managedItems, samePoolNames);
            if (added || !changedSources.empty()) {
                Save();
                for (Widget* src : changedSources)
                    RequestBoxLoad(*src);
                if (externalPaths.empty())
                    RequestBoxLoad(w);
            }
        }
        if (externalPaths.empty())
            return;
        paths = std::move(externalPaths);
    }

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
    ReleaseBoxSystemIcons(w);
    if (w.surface)
        w.surface->Hide(false);
    if (wasEdge)
        LayoutEdgeDrawers(true);

    const std::wstring folder = w.content.folder;
    const bool anyOtherUsingFolder = !folder.empty() && std::ranges::any_of(widgets_, [&](const auto& p) {
        return p.get() != &w && !p->removing && p->kind == WidgetKind::FileBox && !p->content.folder.empty() &&
               IsSamePath(p->content.folder, folder);
    });

    FileJob job;
    job.op = FileJob::Op::ReturnAndRemove;
    job.widget = &w;
    job.folder = folder;
    job.managed = w.content.managed;
    job.filterNames = w.content.managedItems;
    job.returnToDesktop = true;
    job.removeEmptyFolder = !anyOtherUsingFolder;
    EnqueueFileJob(std::move(job), &w);
}

void DesktopWidgets::StopFileWorker()
{
    fileCancel_.store(true, std::memory_order_release);
    {
        std::lock_guard g(fileMu_);
        fileStop_ = true;
        fileJobs_.clear();
    }
    fileCv_.notify_all();
    if (fileWorker_.joinable())
        fileWorker_.join();
    fileStop_ = false;
    fileCancel_.store(false, std::memory_order_relaxed);
}

} // namespace atrium
