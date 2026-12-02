// FileBox context menus, folder picker dialog, delete confirmation, and one-click desktop tidy.

#include "ui/widget_internal.h"

#include "localization.h"
#include "log.h"
#include "shell/file_box_sysicons.h"
#include "shell/shell_launch.h"
#include "shell/shell_verbs.h"

#include <shobjidl.h>

#include <algorithm>
#include <string>
#include <vector>

namespace atrium {

using namespace widget_detail;

namespace {

bool IsExecutableExtension(const std::wstring& path)
{
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos)
        return false;
    std::wstring ext = path.substr(dot);
    std::ranges::transform(ext, ext.begin(), ::towlower);
    return ext == L".exe" || ext == L".lnk" || ext == L".bat" || ext == L".cmd" || ext == L".msi";
}

} // namespace

void DesktopWidgets::QueueBoxSingleOp(Widget& w, FileJob::Op op, std::wstring path)
{
    if (w.removing || path.empty())
        return;
    ++w.transferring;
    EnsureBoxHoverWatch();
    FileJob job;
    job.op = op;
    job.widget = &w;
    job.singlePath = std::move(path);
    EnqueueFileJob(std::move(job));
}

void DesktopWidgets::QueueBoxRecycle(Widget& w, std::wstring path) { QueueBoxSingleOp(w, FileJob::Op::Recycle, std::move(path)); }

void DesktopWidgets::QueueBoxReturnToDesktop(Widget& w, std::wstring path)
{
    QueueBoxSingleOp(w, FileJob::Op::ReturnSingle, std::move(path));
}

void DesktopWidgets::QueueBoxReturnFolder(Widget& w)
{
    if (w.removing || w.content.folder.empty())
        return;
    ++w.transferring;
    EnsureBoxHoverWatch();
    FileJob job;
    job.op = FileJob::Op::ReturnFolder;
    job.widget = &w;
    job.folder = w.content.folder;
    job.removeEmptyFolder = false;
    EnqueueFileJob(std::move(job));
}

void DesktopWidgets::OpenManagedBoxesFolder()
{
    const std::wstring root = AtriumBoxesRootDir();
    if (root.empty())
        return;
    EnsureDirectoryTree(root);
    LaunchRequest req;
    req.target = root;
    req.verb = L"open";
    req.kind = LaunchTargetKind::Folder;
    req.privilege = LaunchPrivilege::ShellDefault;
    ShellLaunchAsync(std::move(req));
}

void DesktopWidgets::ReturnAllManagedBoxesToDesktop()
{
    std::vector<std::wstring> folders;
    auto addUniqueFolder = [&](const std::wstring& dir) {
        const std::wstring clean = NormalizeBoxFolderPath(dir);
        if (clean.empty())
            return;
        if (std::ranges::none_of(folders, [&](const std::wstring& cur) { return IsSamePath(cur, clean); }))
            folders.push_back(clean);
    };

    for (const auto& w : widgets_) {
        if (!w->removing && w->kind == WidgetKind::FileBox && w->content.managed && !w->content.folder.empty())
            addUniqueFolder(w->content.folder);
    }
    const std::wstring root = AtriumBoxesRootDir();
    if (!root.empty()) {
        for (const BoxFileEntry& e : EnumerateBoxFolder(root, BoxSortMode::Name)) {
            if (e.isDir)
                addUniqueFolder(e.fullPath);
        }
    }
    if (folders.empty())
        return;

    FileJob job;
    job.op = FileJob::Op::ReturnAllManaged;
    job.folders = std::move(folders);
    EnqueueFileJob(std::move(job));
}

void DesktopWidgets::QueueEmptyRecycleBin(Widget& w)
{
    if (w.removing)
        return;
    ++w.transferring;
    EnsureBoxHoverWatch();
    FileJob job;
    job.op = FileJob::Op::EmptyRecycleBin;
    job.widget = &w;
    EnqueueFileJob(std::move(job));
}

void DesktopWidgets::AddSystemIconsToBox(Widget& w, const std::vector<DesktopSystemIcon>& icons)
{
    if (w.removing || w.kind != WidgetKind::FileBox || icons.empty())
        return;
    bool changed = false;
    for (DesktopSystemIcon icon : icons) {
        if (std::ranges::find(w.content.systemIcons, icon) != w.content.systemIcons.end())
            continue;
        w.content.systemIcons.push_back(icon);
        changed = true;
    }
    if (changed) {
        Save();
        RequestBoxLoad(w);
    }
}

void DesktopWidgets::RemoveSystemIconFromBox(Widget& w, DesktopSystemIcon icon)
{
    if (w.removing || w.kind != WidgetKind::FileBox)
        return;
    const size_t before = w.content.systemIcons.size();
    std::erase(w.content.systemIcons, icon);
    if (w.content.systemIcons.size() == before)
        return;
    Save();
    RequestBoxLoad(w);
}

void DesktopWidgets::MoveSystemIconToBox(Widget& from, Widget& to, DesktopSystemIcon icon)
{
    if (&from == &to || from.removing || to.removing || from.kind != WidgetKind::FileBox || to.kind != WidgetKind::FileBox)
        return;
    const size_t before = from.content.systemIcons.size();
    std::erase(from.content.systemIcons, icon);
    if (from.content.systemIcons.size() == before)
        return;
    if (std::ranges::find(to.content.systemIcons, icon) == to.content.systemIcons.end())
        to.content.systemIcons.push_back(icon);
    Save();
    RequestBoxLoad(from);
    RequestBoxLoad(to);
}

void DesktopWidgets::ShowSystemIconPicker(Widget& w, POINT screenPt)
{
    if (!menu || w.removing || w.kind != WidgetKind::FileBox)
        return;
    const std::vector<DesktopSystemIcon>& all = AllDesktopSystemIcons();
    std::vector<MenuEntry> entries;
    entries.push_back({Tr(L"System icons…"), 0, false, false, true});
    entries.push_back({});
    for (size_t i = 0; i < all.size(); ++i) {
        const DesktopSystemIcon icon = all[i];
        const bool inBox = std::ranges::find(w.content.systemIcons, icon) != w.content.systemIcons.end();
        entries.push_back({DesktopSystemIconDisplayName(icon), int(i) + 1, inBox});
    }

    Widget* target = &w;
    menu->Open(std::move(entries), screenPt, MenuPlace::Below, [this, target](int cmd) {
        if (!Has(target) || target->removing)
            return;
        const std::vector<DesktopSystemIcon>& list = AllDesktopSystemIcons();
        const size_t idx = size_t(cmd - 1);
        if (idx >= list.size())
            return;
        const DesktopSystemIcon icon = list[idx];
        const bool inBox = std::ranges::find(target->content.systemIcons, icon) != target->content.systemIcons.end();
        if (inBox)
            RemoveSystemIconFromBox(*target, icon);
        else
            AddSystemIconsToBox(*target, {icon});
    });
}

void DesktopWidgets::ShowFileBoxItemMenu(Widget& w, size_t itemIndex, POINT screenPt)
{
    if (!menu || itemIndex >= w.content.boxItems.size())
        return;

    constexpr int kOpen = 1, kLocation = 2, kReturnDesktop = 3, kRunAs = 4, kProperties = 5, kRecycle = 6, kEmptyBin = 7, kMoveBase = 100;
    const BoxVisualItem it = w.content.boxItems[itemIndex];

    std::vector<Widget*> otherBoxes;
    for (auto& candidate : widgets_) {
        if (candidate.get() != &w && !candidate->removing && candidate->kind == WidgetKind::FileBox &&
            (it.isSystemIcon || !candidate->content.folder.empty()))
            otherBoxes.push_back(candidate.get());
    }

    if (it.isSystemIcon) {
        std::vector<MenuEntry> entries;
        entries.push_back({it.displayName, 0, false, false, true});
        entries.push_back({});
        entries.push_back({Tr(L"Open"), kOpen});
        if (it.systemIcon == DesktopSystemIcon::RecycleBin)
            entries.push_back({Tr(L"Empty Recycle Bin"), kEmptyBin, false, IsRecycleBinEmpty()});
        entries.push_back({});
        entries.push_back({Tr(L"Remove from Box"), kReturnDesktop});
        for (size_t i = 0; i < otherBoxes.size() && i < 16; ++i) {
            const std::wstring& t = otherBoxes[i]->content.title.empty() ? Tr(L"File Box") : otherBoxes[i]->content.title;
            entries.push_back({TrFormat(L"Move to \"%s\"", t.c_str()), kMoveBase + int(i)});
        }

        Widget* target = &w;
        const DesktopSystemIcon sysIcon = it.systemIcon;
        menu->Open(std::move(entries), screenPt, MenuPlace::Below, [this, target, sysIcon, otherBoxes](int cmd) {
            if (!Has(target) || target->removing)
                return;
            if (cmd == kOpen) {
                LaunchDesktopSystemIcon(sysIcon);
                return;
            }
            if (cmd == kEmptyBin) {
                QueueEmptyRecycleBin(*target);
                return;
            }
            if (cmd == kReturnDesktop) {
                RemoveSystemIconFromBox(*target, sysIcon);
                return;
            }
            if (cmd >= kMoveBase) {
                const size_t idx = size_t(cmd - kMoveBase);
                if (idx < otherBoxes.size() && Has(otherBoxes[idx]) && !otherBoxes[idx]->removing)
                    MoveSystemIconToBox(*target, *otherBoxes[idx], sysIcon);
            }
        });
        return;
    }

    std::vector<MenuEntry> entries;
    entries.push_back({it.displayName, 0, false, false, true});
    entries.push_back({});
    entries.push_back({Tr(L"Open"), kOpen});
    entries.push_back({Tr(L"Open File Location"), kLocation});
    if (IsExecutableExtension(it.fullPath))
        entries.push_back({Tr(L"Run as administrator"), kRunAs});
    entries.push_back({});
    entries.push_back({Tr(L"Return to Desktop"), kReturnDesktop});
    for (size_t i = 0; i < otherBoxes.size() && i < 16; ++i) {
        const std::wstring& t = otherBoxes[i]->content.title.empty() ? Tr(L"File Box") : otherBoxes[i]->content.title;
        entries.push_back({TrFormat(L"Move to \"%s\"", t.c_str()), kMoveBase + int(i)});
    }
    entries.push_back({});
    entries.push_back({Tr(L"Properties"), kProperties});
    entries.push_back({Tr(L"Move to Recycle Bin"), kRecycle});

    Widget* target = &w;
    std::wstring fullPath = it.fullPath;
    std::wstring itemName = it.name;
    bool isDir = it.isDir;
    bool isShortcut = it.isShortcut;
    menu->Open(std::move(entries), screenPt, MenuPlace::Below,
               [this, target, fullPath, itemName, isDir, isShortcut, otherBoxes](int cmd) {
        if (!Has(target) || target->removing)
            return;
        if (cmd == kOpen) {
            LaunchRequest req;
            req.target = fullPath;
            req.verb = L"open";
            req.kind = isDir ? LaunchTargetKind::Folder : isShortcut ? LaunchTargetKind::Shortcut : LaunchTargetKind::Document;
            req.privilege = LaunchPrivilege::ShellDefault;
            ShellLaunchAsync(std::move(req));
            return;
        }
        if (cmd == kLocation) {
            LaunchRequest req;
            req.target = L"explorer.exe";
            req.parameters = L"/select,\"" + fullPath + L"\"";
            req.verb = L"open";
            req.kind = LaunchTargetKind::Executable;
            req.privilege = LaunchPrivilege::ShellDefault;
            ShellLaunchAsync(std::move(req));
            return;
        }
        if (cmd == kRunAs) {
            LaunchRequest req;
            req.target = fullPath;
            req.verb = L"runas";
            req.kind = isShortcut ? LaunchTargetKind::Shortcut : LaunchTargetKind::Executable;
            req.privilege = LaunchPrivilege::ShellDefault;
            ShellLaunchAsync(std::move(req));
            return;
        }
        if (cmd == kProperties) {
            if (target->surface)
                ShowShellProperties(target->surface->Hwnd(), fullPath);
            return;
        }
        if (cmd == kReturnDesktop) {
            QueueBoxReturnToDesktop(*target, fullPath);
            return;
        }
        if (cmd == kRecycle) {
            QueueBoxRecycle(*target, fullPath);
            return;
        }
        if (cmd >= kMoveBase) {
            const size_t idx = size_t(cmd - kMoveBase);
            if (idx < otherBoxes.size() && Has(otherBoxes[idx]) && !otherBoxes[idx]->removing)
                QueueBoxTransfer(*otherBoxes[idx], {fullPath}, false, target);
        }
    });
}

void DesktopWidgets::ShowFileBoxMenu(Widget& w, POINT screenPt)
{
    if (!menu || !w.surface)
        return;

    const POINT client = w.surface->ScreenToContent(screenPt);
    const float s = w.surface->Scale();
    const D2D1_POINT_2F p{float(client.x) / s, float(client.y) / s};
    for (const WidgetHit& h : w.hits) {
        if (h.id.starts_with(L"file:") && p.x >= h.rect.left && p.x < h.rect.right && p.y >= h.rect.top && p.y < h.rect.bottom) {
            ShowFileBoxItemMenu(w, size_t(_wtoi(h.id.c_str() + 5)), screenPt);
            return;
        }
    }

    enum Cmd {
        kModeNone = 1,
        kModeRollup,
        kModeEdgeLeft,
        kModeEdgeRight,
        kModeEdgeTop,
        kModeEdgeBottom,
        kRestoreDesktop,
        kAutoAlign,
        kSmall,
        kMedium,
        kLarge,
        kChooseFolder,
        kSystemIcons,
        kOpenFolder,
        kOpenStorageRoot,
        kReturnBoxFiles,
        kReturnAllManaged,
        kRefresh,
        kSortName,
        kSortModified,
        kSortKind,
        kRename,
        kNewBox,
        kRemove,
    };

    const BoxCollapseMode cm = w.content.collapseMode;
    std::vector<MenuEntry> entries;
    if (IsEdgeDrawer(w)) {
        entries.push_back({Tr(L"Restore to Desktop"), kRestoreDesktop});
        entries.push_back({Tr(L"Auto-align edge boxes"), kAutoAlign, drawerAutoAlign_});
    } else {
        entries.push_back({Tr(L"Always expanded"), kModeNone, cm == BoxCollapseMode::None});
        entries.push_back({Tr(L"Auto-collapse header"), kModeRollup, cm == BoxCollapseMode::Rollup});
        const bool bottomAllowed = CanDockAtBottomEdge(DrawerWorkArea(), Scale(), CurrentBottomDockAvoidance());
        const BlockedEdges blocked = CurrentBlockedDrawerEdges();
        const AdjacentEdges adj = DetectAdjacentEdges(VisualCol(w.col, w.size), w.row, WidgetCols(w.size), WidgetRows(w.size), Cols(), Rows(),
                                                      barEdge_, barVisible_, bottomAllowed, blocked);
        if (adj.top)
            entries.push_back({Tr(L"Hide at Top Edge"), kModeEdgeTop});
        if (adj.bottom)
            entries.push_back({Tr(L"Hide at Bottom Edge"), kModeEdgeBottom});
        if (adj.left)
            entries.push_back({Tr(L"Hide at Left Edge"), kModeEdgeLeft});
        if (adj.right)
            entries.push_back({Tr(L"Hide at Right Edge"), kModeEdgeRight});
        if (!adj.Any())
            entries.push_back({Tr(L"Move to screen edge to hide at edge"), 0, false, true});
    }
    entries.push_back({});

    entries.push_back({Tr(L"Small"), kSmall, w.size == WidgetSize::Small});
    entries.push_back({Tr(L"Medium"), kMedium, w.size == WidgetSize::Medium});
    entries.push_back({Tr(L"Large"), kLarge, w.size == WidgetSize::Large});
    entries.push_back({});

    entries.push_back({Tr(L"Choose folder…"), kChooseFolder});
    entries.push_back({Tr(L"System icons…"), kSystemIcons});
    entries.push_back({Tr(L"Open Folder"), kOpenFolder, false, !w.content.managed && w.content.folder.empty()});
    if (w.content.managed) {
        entries.push_back({Tr(L"Open Storage Folder"), kOpenStorageRoot});
        entries.push_back({Tr(L"Return Box Files to Desktop"), kReturnBoxFiles});
        entries.push_back({Tr(L"Return All Boxes to Desktop"), kReturnAllManaged});
    }
    entries.push_back({Tr(L"Refresh"), kRefresh});
    entries.push_back({Tr(L"Sort by Name"), kSortName, w.content.sortMode == BoxSortMode::Name});
    entries.push_back({Tr(L"Sort by Date Modified"), kSortModified, w.content.sortMode == BoxSortMode::Modified});
    entries.push_back({Tr(L"Sort by Type"), kSortKind, w.content.sortMode == BoxSortMode::Kind});
    entries.push_back({});

    entries.push_back({Tr(L"Rename"), kRename});
    entries.push_back({Tr(L"New File Box"), kNewBox});
    entries.push_back({});
    entries.push_back({w.content.managed ? Tr(L"Return to Desktop & Remove") : Tr(L"Remove widget"), kRemove});

    Widget* target = &w;
    menu->Open(std::move(entries), screenPt, MenuPlace::Below, [this, target, screenPt](int cmd) {
        if (cmd == kNewBox) {
            AddFileBox();
            return;
        }
        if (cmd == kAutoAlign) {
            SetDrawerAutoAlign(!drawerAutoAlign_);
            return;
        }
        if (!Has(target) || target->removing)
            return;
        Widget& wd = *target;
        switch (cmd) {
        case kModeNone: SetBoxCollapseMode(wd, BoxCollapseMode::None); break;
        case kModeRollup:
        case kRestoreDesktop: SetBoxCollapseMode(wd, BoxCollapseMode::Rollup); break;
        case kModeEdgeLeft: SetBoxCollapseMode(wd, BoxCollapseMode::EdgeLeft); break;
        case kModeEdgeRight: SetBoxCollapseMode(wd, BoxCollapseMode::EdgeRight); break;
        case kModeEdgeTop: SetBoxCollapseMode(wd, BoxCollapseMode::EdgeTop); break;
        case kModeEdgeBottom: {
            const RECT wa = DrawerWorkArea();
            const RECT r = wd.surface ? wd.surface->Rect() : RECT{};
            const LONG cx = (r.left + r.right) / 2;
            float ratio = std::clamp(float(cx - wa.left) / float(std::max<long>(1, wa.right - wa.left)), 0.f, 1.f);
            const BottomDockAvoidance dock = CurrentBottomDockAvoidance();
            if (dock.hasBottomBar) {
                const long dockCenter =
                    (dock.barRectPx.right > dock.barRectPx.left) ? (dock.barRectPx.left + dock.barRectPx.right) / 2 : (wa.left + wa.right) / 2;
                ratio = (cx < dockCenter) ? std::min(ratio, 0.49f) : std::max(ratio, 0.51f);
            }
            SetBoxCollapseMode(wd, BoxCollapseMode::EdgeBottom, ratio);
            break;
        }
        case kSmall:
        case kMedium:
        case kLarge:
            Resize(wd, cmd == kSmall ? WidgetSize::Small : cmd == kMedium ? WidgetSize::Medium : WidgetSize::Large);
            if (IsEdgeDrawer(wd))
                LayoutEdgeDrawers(true);
            else
                ApplyFileBoxGeometry(wd, false);
            break;
        case kChooseFolder: PickBoxFolder(wd); break;
        case kSystemIcons: ShowSystemIconPicker(wd, screenPt); break;
        case kOpenFolder: {
            if (wd.content.managed) {
                if (wd.content.folder.empty())
                    wd.content.folder = EnsureManagedBoxDir(wd.content.title);
                else
                    EnsureDirectoryTree(wd.content.folder);
                StartBoxWatch(wd);
            }
            if (wd.content.folder.empty())
                break;
            LaunchRequest req;
            req.target = wd.content.folder;
            req.verb = L"open";
            req.kind = LaunchTargetKind::Folder;
            req.privilege = LaunchPrivilege::ShellDefault;
            ShellLaunchAsync(std::move(req));
            break;
        }
        case kOpenStorageRoot: OpenManagedBoxesFolder(); break;
        case kReturnBoxFiles: QueueBoxReturnFolder(wd); break;
        case kReturnAllManaged: ReturnAllManagedBoxesToDesktop(); break;
        case kRefresh: RequestBoxLoad(wd); break;
        case kSortName:
        case kSortModified:
        case kSortKind:
            wd.content.sortMode = cmd == kSortName ? BoxSortMode::Name : cmd == kSortModified ? BoxSortMode::Modified : BoxSortMode::Kind;
            RequestBoxLoad(wd);
            Save();
            break;
        case kRename: StartEdit(wd, -2); break;
        case kRemove:
            if (wd.content.managed)
                QueueBoxRemoveManaged(wd);
            else
                Remove(wd);
            break;
        default: break;
        }
    });
}

void DesktopWidgets::PickBoxFolder(Widget& w)
{
    winrt::com_ptr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()))))
        return;
    FILEOPENDIALOGOPTIONS o = 0;
    dialog->GetOptions(&o);
    dialog->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(Tr(L"Choose folder for File Box"));
    Widget* wp = &w;
    winrt::com_ptr<IShellItem> item;
    PWSTR raw = nullptr;
    if (FAILED(dialog->Show(host_)) || FAILED(dialog->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw)
        return;
    const std::wstring picked = NormalizeBoxFolderPath(raw);
    CoTaskMemFree(raw);
    if (!Has(wp) || wp->removing || picked.empty())
        return;
    const bool wasManaged = w.content.managed;
    const std::wstring oldFolder = w.content.folder;
    if (wasManaged && !oldFolder.empty() && IsSubPathOrEqual(picked, oldFolder)) {
        if (onNotice)
            onNotice(Tr(L"File Box"), Tr(L"Cannot select a folder inside the box's own storage directory."));
        return;
    }
    w.content.folder = picked;
    w.content.managed = false;
    if (w.content.title.empty() || w.content.title == Tr(L"File Box"))
        w.content.title = FileNameOfPath(picked);
    w.content.scroll = 0.f;
    InitFileBox(w, true);
    if (wasManaged && !oldFolder.empty() && !IsSamePath(oldFolder, picked)) {
        const bool anyOtherUsingOld = std::ranges::any_of(widgets_, [&](const auto& p) {
            return p.get() != &w && !p->removing && p->kind == WidgetKind::FileBox && !p->content.folder.empty() &&
                   IsSamePath(p->content.folder, oldFolder);
        });
        FileJob job;
        job.op = FileJob::Op::ReturnFolder;
        job.folder = oldFolder;
        job.removeEmptyFolder = !anyOtherUsingOld;
        EnqueueFileJob(std::move(job));
    }
    if (IsEdgeDrawer(w))
        LayoutEdgeDrawers(false);
    Save();
}

} // namespace atrium
