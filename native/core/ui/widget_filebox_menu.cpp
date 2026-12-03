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

enum ItemMenuCmd : int {
    ItemOpen = 1,
    ItemLocation = 2,
    ItemReturnDesktop = 3,
    ItemRunAs = 4,
    ItemProperties = 5,
    ItemRecycle = 6,
    ItemEmptyBin = 7,
    ItemMoveBase = 100,
};

enum BoxMenuCmd : int {
    ModeNone = 1,
    ModeRollup,
    ModeEdgeLeft,
    ModeEdgeRight,
    ModeEdgeTop,
    ModeEdgeBottom,
    RestoreDesktop,
    AutoAlign,
    SizeSmall,
    SizeMedium,
    SizeLarge,
    ChooseFolder,
    SystemIcons,
    OpenFolder,
    OpenStorageRoot,
    ReturnBoxFiles,
    ReturnAllManaged,
    Refresh,
    SortName,
    SortModified,
    SortKind,
    Rename,
    NewBox,
    RemoveBox,
};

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

void DesktopWidgets::QueueBoxReturnToDesktop(Widget& w, std::wstring path) { QueueBoxSingleOp(w, FileJob::Op::ReturnSingle, std::move(path)); }

void DesktopWidgets::QueueBoxReturnFolder(Widget& w)
{
    if (w.removing)
        return;
    const bool clearedSysIcons = !w.content.systemIcons.empty();
    if (clearedSysIcons) {
        w.content.systemIcons.clear();
        Save();
        RequestBoxLoad(w);
    }
    if (!w.content.folder.empty()) {
        ++w.transferring;
        EnsureBoxHoverWatch();
        FileJob job;
        job.op = FileJob::Op::ReturnFolder;
        job.widget = &w;
        job.folder = w.content.folder;
        job.removeEmptyFolder = false;
        EnqueueFileJob(std::move(job));
    }
    if (clearedSysIcons)
        RequestDesktopSysIconSync();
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

    bool clearedSysIcons = false;
    for (const auto& w : widgets_) {
        if (!w->removing && w->kind == WidgetKind::FileBox && w->content.managed) {
            if (!w->content.folder.empty())
                addUniqueFolder(w->content.folder);
            if (!w->content.systemIcons.empty()) {
                w->content.systemIcons.clear();
                clearedSysIcons = true;
                RequestBoxLoad(*w);
            }
        }
    }
    if (clearedSysIcons)
        Save();
    const std::wstring root = AtriumBoxesRootDir();
    if (!root.empty()) {
        for (const BoxFileEntry& e : EnumerateBoxFolder(root, BoxSortMode::Name)) {
            if (e.isDir)
                addUniqueFolder(e.fullPath);
        }
    }
    if (!folders.empty()) {
        FileJob job;
        job.op = FileJob::Op::ReturnAllManaged;
        job.folders = std::move(folders);
        EnqueueFileJob(std::move(job));
    }
    if (clearedSysIcons)
        RequestDesktopSysIconSync();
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

void DesktopWidgets::RequestDesktopSysIconSync()
{
    if (sysIconSyncGate_.RequestSync())
        SyncDesktopSystemIcons();
}

void DesktopWidgets::SyncDesktopSystemIcons() const
{
    if (!onSyncDesktopSystemIcons)
        return;
    std::vector<DesktopSystemIcon> desired;
    if (enabled_) {
        for (const auto& w : widgets_) {
            if (w->removing || w->kind != WidgetKind::FileBox)
                continue;
            desired.insert(desired.end(), w->content.systemIcons.begin(), w->content.systemIcons.end());
        }
        CanonicalizeDesktopSystemIcons(desired);
    }
    onSyncDesktopSystemIcons(desired);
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
        RequestDesktopSysIconSync();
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
    RequestDesktopSysIconSync();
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
    RequestDesktopSysIconSync();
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

void DesktopWidgets::ShowSystemIconItemMenu(Widget& w, const BoxVisualItem& it, const std::vector<Widget*>& otherBoxes, POINT screenPt)
{
    std::vector<MenuEntry> entries;
    entries.push_back({it.displayName, 0, false, false, true});
    entries.push_back({});
    entries.push_back({Tr(L"Open"), ItemOpen});
    if (it.systemIcon == DesktopSystemIcon::RecycleBin)
        entries.push_back({Tr(L"Empty Recycle Bin"), ItemEmptyBin, false, IsRecycleBinEmpty()});
    entries.push_back({});
    entries.push_back({Tr(L"Remove from Box"), ItemReturnDesktop});
    for (size_t i = 0; i < otherBoxes.size() && i < 16; ++i) {
        const std::wstring& t = otherBoxes[i]->content.title.empty() ? Tr(L"File Box") : otherBoxes[i]->content.title;
        entries.push_back({TrFormat(L"Move to \"%s\"", t.c_str()), ItemMoveBase + int(i)});
    }

    Widget* target = &w;
    const DesktopSystemIcon sysIcon = it.systemIcon;
    menu->Open(std::move(entries), screenPt, MenuPlace::Below, [this, target, sysIcon, otherBoxes](int cmd) {
        if (!Has(target) || target->removing)
            return;
        if (cmd == ItemOpen) {
            LaunchDesktopSystemIcon(sysIcon);
        } else if (cmd == ItemEmptyBin) {
            QueueEmptyRecycleBin(*target);
        } else if (cmd == ItemReturnDesktop) {
            RemoveSystemIconFromBox(*target, sysIcon);
        } else if (cmd >= ItemMoveBase) {
            const size_t idx = size_t(cmd - ItemMoveBase);
            if (idx < otherBoxes.size() && Has(otherBoxes[idx]) && !otherBoxes[idx]->removing)
                MoveSystemIconToBox(*target, *otherBoxes[idx], sysIcon);
        }
    });
}

void DesktopWidgets::ExecuteFileBoxItemCommand(Widget& target, int cmd, const std::wstring& fullPath, bool isDir, bool isShortcut,
                                               const std::vector<Widget*>& otherBoxes)
{
    if (cmd == ItemOpen) {
        LaunchRequest req;
        req.target = fullPath;
        req.verb = L"open";
        req.kind = isDir ? LaunchTargetKind::Folder : isShortcut ? LaunchTargetKind::Shortcut : LaunchTargetKind::Document;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
    } else if (cmd == ItemLocation) {
        LaunchRequest req;
        req.target = L"explorer.exe";
        req.parameters = L"/select,\"" + fullPath + L"\"";
        req.verb = L"open";
        req.kind = LaunchTargetKind::Executable;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
    } else if (cmd == ItemRunAs) {
        LaunchRequest req;
        req.target = fullPath;
        req.verb = L"runas";
        req.kind = isShortcut ? LaunchTargetKind::Shortcut : LaunchTargetKind::Executable;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
    } else if (cmd == ItemProperties) {
        if (target.surface)
            ShowShellProperties(target.surface->Hwnd(), fullPath);
    } else if (cmd == ItemReturnDesktop) {
        QueueBoxReturnToDesktop(target, fullPath);
    } else if (cmd == ItemRecycle) {
        QueueBoxRecycle(target, fullPath);
    } else if (cmd >= ItemMoveBase) {
        const size_t idx = size_t(cmd - ItemMoveBase);
        if (idx < otherBoxes.size() && Has(otherBoxes[idx]) && !otherBoxes[idx]->removing)
            QueueBoxTransfer(*otherBoxes[idx], {fullPath}, false, &target);
    }
}

void DesktopWidgets::ShowFileBoxItemMenu(Widget& w, size_t itemIndex, POINT screenPt)
{
    if (!menu || itemIndex >= w.content.boxItems.size())
        return;

    const BoxVisualItem it = w.content.boxItems[itemIndex];
    std::vector<Widget*> otherBoxes;
    for (auto& candidate : widgets_) {
        if (candidate.get() != &w && !candidate->removing && candidate->kind == WidgetKind::FileBox && (it.isSystemIcon || !candidate->content.folder.empty()))
            otherBoxes.push_back(candidate.get());
    }

    if (it.isSystemIcon) {
        ShowSystemIconItemMenu(w, it, otherBoxes, screenPt);
        return;
    }

    std::vector<MenuEntry> entries;
    entries.push_back({it.displayName, 0, false, false, true});
    entries.push_back({});
    entries.push_back({Tr(L"Open"), ItemOpen});
    entries.push_back({Tr(L"Open File Location"), ItemLocation});
    if (IsExecutableExtension(it.fullPath))
        entries.push_back({Tr(L"Run as administrator"), ItemRunAs});
    entries.push_back({});
    entries.push_back({Tr(L"Return to Desktop"), ItemReturnDesktop});
    for (size_t i = 0; i < otherBoxes.size() && i < 16; ++i) {
        const std::wstring& t = otherBoxes[i]->content.title.empty() ? Tr(L"File Box") : otherBoxes[i]->content.title;
        entries.push_back({TrFormat(L"Move to \"%s\"", t.c_str()), ItemMoveBase + int(i)});
    }
    entries.push_back({});
    entries.push_back({Tr(L"Properties"), ItemProperties});
    entries.push_back({Tr(L"Move to Recycle Bin"), ItemRecycle});

    Widget* target = &w;
    std::wstring fullPath = it.fullPath;
    const bool isDir = it.isDir;
    const bool isShortcut = it.isShortcut;
    menu->Open(std::move(entries), screenPt, MenuPlace::Below, [this, target, fullPath, isDir, isShortcut, otherBoxes](int cmd) {
        if (!Has(target) || target->removing)
            return;
        ExecuteFileBoxItemCommand(*target, cmd, fullPath, isDir, isShortcut, otherBoxes);
    });
}

std::vector<MenuEntry> DesktopWidgets::BuildFileBoxMenuEntries(const Widget& w) const
{
    const BoxCollapseMode cm = w.content.collapseMode;
    std::vector<MenuEntry> entries;
    if (IsEdgeDrawer(w)) {
        entries.push_back({Tr(L"Restore to Desktop"), RestoreDesktop});
        entries.push_back({Tr(L"Auto-align edge boxes"), AutoAlign, drawerAutoAlign_});
    } else {
        entries.push_back({Tr(L"Always expanded"), ModeNone, cm == BoxCollapseMode::None});
        entries.push_back({Tr(L"Auto-collapse header"), ModeRollup, cm == BoxCollapseMode::Rollup});
        const bool bottomAllowed = CanDockAtBottomEdge(DrawerWorkArea(), Scale(), CurrentBottomDockAvoidance());
        const BlockedEdges blocked = CurrentBlockedDrawerEdges();
        const AdjacentEdges adj = DetectAdjacentEdges(VisualCol(w.col, w.size), w.row, WidgetCols(w.size), WidgetRows(w.size), Cols(), Rows(), barEdge_,
                                                      barVisible_, bottomAllowed, blocked);
        if (adj.top)
            entries.push_back({Tr(L"Hide at Top Edge"), ModeEdgeTop});
        if (adj.bottom)
            entries.push_back({Tr(L"Hide at Bottom Edge"), ModeEdgeBottom});
        if (adj.left)
            entries.push_back({Tr(L"Hide at Left Edge"), ModeEdgeLeft});
        if (adj.right)
            entries.push_back({Tr(L"Hide at Right Edge"), ModeEdgeRight});
        if (!adj.Any())
            entries.push_back({Tr(L"Move to screen edge to hide at edge"), 0, false, true});
    }
    entries.push_back({});

    entries.push_back({Tr(L"Small"), SizeSmall, w.size == WidgetSize::Small});
    entries.push_back({Tr(L"Medium"), SizeMedium, w.size == WidgetSize::Medium});
    entries.push_back({Tr(L"Large"), SizeLarge, w.size == WidgetSize::Large});
    entries.push_back({});

    entries.push_back({Tr(L"Choose folder…"), ChooseFolder});
    entries.push_back({Tr(L"System icons…"), SystemIcons});
    entries.push_back({Tr(L"Open Folder"), OpenFolder, false, !w.content.managed && w.content.folder.empty()});
    if (w.content.managed) {
        entries.push_back({Tr(L"Open Storage Folder"), OpenStorageRoot});
        entries.push_back({Tr(L"Return Box Files to Desktop"), ReturnBoxFiles});
        entries.push_back({Tr(L"Return All Boxes to Desktop"), ReturnAllManaged});
    }
    entries.push_back({Tr(L"Refresh"), Refresh});
    entries.push_back({Tr(L"Sort by Name"), SortName, w.content.sortMode == BoxSortMode::Name});
    entries.push_back({Tr(L"Sort by Date Modified"), SortModified, w.content.sortMode == BoxSortMode::Modified});
    entries.push_back({Tr(L"Sort by Type"), SortKind, w.content.sortMode == BoxSortMode::Kind});
    entries.push_back({});

    entries.push_back({Tr(L"Rename"), Rename});
    entries.push_back({Tr(L"New File Box"), NewBox});
    entries.push_back({});
    entries.push_back({w.content.managed ? Tr(L"Return to Desktop & Remove") : Tr(L"Remove widget"), RemoveBox});
    return entries;
}

void DesktopWidgets::ExecuteFileBoxMenuCommand(Widget& wd, int cmd, POINT screenPt)
{
    switch (cmd) {
    case ModeNone: SetBoxCollapseMode(wd, BoxCollapseMode::None); break;
    case ModeRollup:
    case RestoreDesktop: SetBoxCollapseMode(wd, BoxCollapseMode::Rollup); break;
    case ModeEdgeLeft: SetBoxCollapseMode(wd, BoxCollapseMode::EdgeLeft); break;
    case ModeEdgeRight: SetBoxCollapseMode(wd, BoxCollapseMode::EdgeRight); break;
    case ModeEdgeTop: SetBoxCollapseMode(wd, BoxCollapseMode::EdgeTop); break;
    case ModeEdgeBottom: {
        const RECT wa = DrawerWorkArea();
        const RECT r = wd.surface ? wd.surface->Rect() : RECT{};
        const LONG cx = (r.left + r.right) / 2;
        float ratio = std::clamp(float(cx - wa.left) / float(std::max<long>(1, wa.right - wa.left)), 0.f, 1.f);
        const BottomDockAvoidance dock = CurrentBottomDockAvoidance();
        if (dock.hasBottomBar) {
            const long dockCenter = (dock.barRectPx.right > dock.barRectPx.left) ? (dock.barRectPx.left + dock.barRectPx.right) / 2 : (wa.left + wa.right) / 2;
            ratio = (cx < dockCenter) ? std::min(ratio, 0.49f) : std::max(ratio, 0.51f);
        }
        SetBoxCollapseMode(wd, BoxCollapseMode::EdgeBottom, ratio);
        break;
    }
    case SizeSmall:
    case SizeMedium:
    case SizeLarge:
        Resize(wd, cmd == SizeSmall ? WidgetSize::Small : cmd == SizeMedium ? WidgetSize::Medium : WidgetSize::Large);
        if (IsEdgeDrawer(wd))
            LayoutEdgeDrawers(true);
        else
            ApplyFileBoxGeometry(wd, false);
        break;
    case ChooseFolder: PickBoxFolder(wd); break;
    case SystemIcons: ShowSystemIconPicker(wd, screenPt); break;
    case OpenFolder: {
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
    case OpenStorageRoot: OpenManagedBoxesFolder(); break;
    case ReturnBoxFiles: QueueBoxReturnFolder(wd); break;
    case ReturnAllManaged: ReturnAllManagedBoxesToDesktop(); break;
    case Refresh: RequestBoxLoad(wd); break;
    case SortName:
    case SortModified:
    case SortKind:
        wd.content.sortMode = cmd == SortName ? BoxSortMode::Name : cmd == SortModified ? BoxSortMode::Modified : BoxSortMode::Kind;
        RequestBoxLoad(wd);
        Save();
        break;
    case Rename: StartEdit(wd, -2); break;
    case RemoveBox:
        if (wd.content.managed)
            QueueBoxRemoveManaged(wd);
        else
            Remove(wd);
        break;
    default: break;
    }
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

    std::vector<MenuEntry> entries = BuildFileBoxMenuEntries(w);
    Widget* target = &w;
    menu->Open(std::move(entries), screenPt, MenuPlace::Below, [this, target, screenPt](int cmd) {
        if (cmd == NewBox) {
            AddFileBox();
            return;
        }
        if (cmd == AutoAlign) {
            SetDrawerAutoAlign(!drawerAutoAlign_);
            return;
        }
        if (!Has(target) || target->removing)
            return;
        ExecuteFileBoxMenuCommand(*target, cmd, screenPt);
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
            return p.get() != &w && !p->removing && p->kind == WidgetKind::FileBox && !p->content.folder.empty() && IsSamePath(p->content.folder, oldFolder);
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
