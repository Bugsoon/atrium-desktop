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

bool DesktopWidgets::HasOtherBoxHoldingHiddenSysIcon(const Widget* skip, DesktopSystemIcon icon) const
{
    for (const auto& candidate : widgets_) {
        if (candidate.get() == skip || candidate->removing || candidate->kind != WidgetKind::FileBox)
            continue;
        for (const BoxSystemIconEntry& se : candidate->content.systemIcons) {
            if (se.icon == icon && se.hidDesktop)
                return true;
        }
    }
    return false;
}

void DesktopWidgets::MoveManagedItemsInstant(Widget& from, Widget& to, const std::vector<std::wstring>& names)
{
    if (from.removing || to.removing || !from.content.managed || !to.content.managed || names.empty())
        return;
    bool changed = false;
    if (&from != &to && RemoveManagedNames(from.content.managedItems, names))
        changed = true;
    if (AppendUniqueManagedNames(to.content.managedItems, names))
        changed = true;
    if (!changed)
        return;
    Save();
    if (&from != &to)
        RequestBoxLoad(from);
    RequestBoxLoad(to);
}

void DesktopWidgets::QueueBoxSingleOp(Widget& w, FileJob::Op op, std::wstring path)
{
    if (w.removing || path.empty())
        return;
    ++w.transferring;
    EnsureBoxHoverWatch();
    FileJob job;
    job.op = op;
    job.widget = &w;
    job.removeName = FileNameOfPath(path);
    job.singlePath = std::move(path);
    EnqueueFileJob(std::move(job));
}

void DesktopWidgets::QueueBoxRecycle(Widget& w, std::wstring path) { QueueBoxSingleOp(w, FileJob::Op::Recycle, std::move(path)); }

void DesktopWidgets::QueueBoxReturnToDesktop(Widget& w, std::wstring path)
{
    QueueBoxSingleOp(w, FileJob::Op::ReturnSingle, std::move(path));
}

void DesktopWidgets::QueueBoxReturnNamed(const std::wstring& folder, std::vector<std::wstring> names)
{
    if (folder.empty() || names.empty())
        return;
    const bool anyOtherUsingFolder = std::ranges::any_of(widgets_, [&](const auto& p) {
        return !p->removing && p->kind == WidgetKind::FileBox && !p->content.folder.empty() && IsSamePath(p->content.folder, folder);
    });
    FileJob job;
    job.op = FileJob::Op::ReturnNamed;
    job.folder = folder;
    job.filterNames = std::move(names);
    job.removeEmptyFolder = !anyOtherUsingFolder;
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

void DesktopWidgets::QueueDesktopRefresh()
{
    FileJob job;
    job.op = FileJob::Op::RefreshDesktop;
    EnqueueFileJob(std::move(job));
}

void DesktopWidgets::AddSystemIconsToBox(Widget& w, const std::vector<DesktopSystemIcon>& icons, bool hideDesktop)
{
    if (w.removing || w.kind != WidgetKind::FileBox || icons.empty())
        return;
    bool changed = false;
    bool needRefresh = false;
    for (DesktopSystemIcon icon : icons) {
        auto it = std::ranges::find_if(w.content.systemIcons, [&](const BoxSystemIconEntry& se) { return se.icon == icon; });
        if (it != w.content.systemIcons.end()) {
            if (hideDesktop && !it->hidDesktop && IsDesktopSystemIconVisibleOnDesktop(icon) && SetDesktopSystemIconHidden(icon, true)) {
                it->hidDesktop = true;
                changed = true;
                needRefresh = true;
            }
            continue;
        }
        bool hid = false;
        if (hideDesktop && IsDesktopSystemIconVisibleOnDesktop(icon) && SetDesktopSystemIconHidden(icon, true)) {
            hid = true;
            needRefresh = true;
        }
        w.content.systemIcons.push_back(BoxSystemIconEntry{icon, hid});
        changed = true;
    }
    if (changed) {
        Save();
        RequestBoxLoad(w);
    }
    if (needRefresh)
        QueueDesktopRefresh();
}

void DesktopWidgets::RemoveSystemIconFromBox(Widget& w, DesktopSystemIcon icon)
{
    if (w.removing || w.kind != WidgetKind::FileBox)
        return;
    auto it = std::ranges::find_if(w.content.systemIcons, [&](const BoxSystemIconEntry& se) { return se.icon == icon; });
    if (it == w.content.systemIcons.end())
        return;
    const bool wasHid = it->hidDesktop;
    w.content.systemIcons.erase(it);
    Save();
    RequestBoxLoad(w);
    if (wasHid && !HasOtherBoxHoldingHiddenSysIcon(&w, icon) && SetDesktopSystemIconHidden(icon, false))
        QueueDesktopRefresh();
}

void DesktopWidgets::MoveSystemIconToBox(Widget& from, Widget& to, DesktopSystemIcon icon)
{
    if (&from == &to || from.removing || to.removing || from.kind != WidgetKind::FileBox || to.kind != WidgetKind::FileBox)
        return;
    auto it = std::ranges::find_if(from.content.systemIcons, [&](const BoxSystemIconEntry& se) { return se.icon == icon; });
    if (it == from.content.systemIcons.end())
        return;
    const bool carryHide = it->hidDesktop;
    from.content.systemIcons.erase(it);
    auto destIt = std::ranges::find_if(to.content.systemIcons, [&](const BoxSystemIconEntry& se) { return se.icon == icon; });
    if (destIt != to.content.systemIcons.end())
        destIt->hidDesktop = destIt->hidDesktop || carryHide;
    else
        to.content.systemIcons.push_back(BoxSystemIconEntry{icon, carryHide});
    Save();
    RequestBoxLoad(from);
    RequestBoxLoad(to);
}

void DesktopWidgets::ReleaseBoxSystemIcons(Widget& w)
{
    if (w.content.systemIcons.empty())
        return;
    const std::vector<BoxSystemIconEntry> released = std::move(w.content.systemIcons);
    w.content.systemIcons.clear();
    bool needRefresh = false;
    for (const BoxSystemIconEntry& se : released) {
        if (se.hidDesktop && !HasOtherBoxHoldingHiddenSysIcon(&w, se.icon) && SetDesktopSystemIconHidden(se.icon, false))
            needRefresh = true;
    }
    if (needRefresh)
        QueueDesktopRefresh();
}

void DesktopWidgets::CollectVisibleDesktopSystemIcons(Widget& w)
{
    std::vector<DesktopSystemIcon> visible;
    for (DesktopSystemIcon icon : AllDesktopSystemIcons()) {
        if (IsDesktopSystemIconVisibleOnDesktop(icon))
            visible.push_back(icon);
    }
    if (!visible.empty())
        AddSystemIconsToBox(w, visible, true);
}

void DesktopWidgets::ShowSystemIconPicker(Widget& w, POINT screenPt)
{
    if (!menu || w.removing || w.kind != WidgetKind::FileBox)
        return;
    constexpr int kCollectAll = 100;
    const std::vector<DesktopSystemIcon>& all = AllDesktopSystemIcons();
    std::vector<MenuEntry> entries;
    entries.push_back({Tr(L"System icons…"), 0, false, false, true});
    entries.push_back({});
    bool anyVisibleOnDesktop = false;
    for (size_t i = 0; i < all.size(); ++i) {
        const DesktopSystemIcon icon = all[i];
        if (IsDesktopSystemIconVisibleOnDesktop(icon))
            anyVisibleOnDesktop = true;
        const bool inBox = std::ranges::any_of(w.content.systemIcons, [&](const BoxSystemIconEntry& se) { return se.icon == icon; });
        entries.push_back({DesktopSystemIconDisplayName(icon), int(i) + 1, inBox});
    }
    entries.push_back({});
    entries.push_back({Tr(L"Collect desktop system icons"), kCollectAll, false, !anyVisibleOnDesktop});

    Widget* target = &w;
    menu->Open(std::move(entries), screenPt, MenuPlace::Below, [this, target](int cmd) {
        if (!Has(target) || target->removing)
            return;
        if (cmd == kCollectAll) {
            CollectVisibleDesktopSystemIcons(*target);
            return;
        }
        const std::vector<DesktopSystemIcon>& list = AllDesktopSystemIcons();
        const size_t idx = size_t(cmd - 1);
        if (idx >= list.size())
            return;
        const DesktopSystemIcon icon = list[idx];
        const bool inBox = std::ranges::any_of(target->content.systemIcons, [&](const BoxSystemIconEntry& se) { return se.icon == icon; });
        if (inBox)
            RemoveSystemIconFromBox(*target, icon);
        else
            AddSystemIconsToBox(*target, {icon}, true);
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
        bool hidDesktop = false;
        for (const BoxSystemIconEntry& se : w.content.systemIcons) {
            if (se.icon == it.systemIcon) {
                hidDesktop = se.hidDesktop;
                break;
            }
        }
        std::vector<MenuEntry> entries;
        entries.push_back({it.displayName, 0, false, false, true});
        entries.push_back({});
        entries.push_back({Tr(L"Open"), kOpen});
        if (it.systemIcon == DesktopSystemIcon::RecycleBin)
            entries.push_back({Tr(L"Empty Recycle Bin"), kEmptyBin, false, IsRecycleBinEmpty()});
        entries.push_back({});
        entries.push_back({hidDesktop ? Tr(L"Return to Desktop") : Tr(L"Remove from Box"), kReturnDesktop});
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
            if (idx < otherBoxes.size() && Has(otherBoxes[idx]) && !otherBoxes[idx]->removing) {
                if (target->content.managed && otherBoxes[idx]->content.managed &&
                    IsSamePath(target->content.folder, otherBoxes[idx]->content.folder)) {
                    MoveManagedItemsInstant(*target, *otherBoxes[idx], {itemName});
                } else {
                    QueueBoxTransfer(*otherBoxes[idx], {fullPath}, false, target);
                }
            }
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
        const AdjacentEdges adj = DetectAdjacentEdges(VisualCol(w.col, w.size), w.row, WidgetCols(w.size), WidgetRows(w.size), Cols(), Rows(),
                                                      barEdge_, barVisible_, bottomAllowed);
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
    entries.push_back({w.content.managed ? Tr(L"Open Shared Storage Folder") : Tr(L"Open Folder"), kOpenFolder, false,
                       !w.content.managed && w.content.folder.empty()});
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
                const std::wstring root = AtriumBoxesRootDir();
                if (!root.empty() && !IsSamePath(wd.content.folder, root))
                    wd.content.folder = root;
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
    std::vector<std::wstring> oldManaged = std::move(w.content.managedItems);
    w.content.managedItems.clear();
    w.content.folder = picked;
    w.content.managed = false;
    if (w.content.title.empty() || w.content.title == Tr(L"File Box"))
        w.content.title = FileNameOfPath(picked);
    w.content.scroll = 0.f;
    InitFileBox(w, true);
    if (wasManaged && !oldManaged.empty())
        QueueBoxReturnNamed(oldFolder, std::move(oldManaged));
    if (IsEdgeDrawer(w))
        LayoutEdgeDrawers(false);
    Save();
}

} // namespace atrium
