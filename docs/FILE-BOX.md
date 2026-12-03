# 文件盒（File Box）：非入侵存储、安全边界与交互设计

File Box 是 Atrium Desktop 的桌面文件收纳小组件。受限于 Atrium 的核心底线（不向 Explorer / DWM 注入 DLL、不替换系统文件、不杀 Explorer），File Box 采用**纯公开 Windows API + 独立真实子目录托管 + Guard 守护的可逆系统图标隐藏**方案，在不入侵系统进程的前提下实现桌面收纳、边缘抽屉与系统图标收纳。

## 架构分层

遵循 [CONTRIBUTING.md](../CONTRIBUTING.md) 的单向依赖约束：

- **`native/core/shell/`**（零 `ui/`、`render/` 依赖）：
  - `file_box_fs.h/.cpp`：路径规范化、OneDrive 同步域对齐、防重名编号、同盘原子移动、跨盘临时文件校验移动、安全回收站删除、退出暂存与启动恢复、空目录清理。
  - `file_box_watch.cpp`：基于 `ReadDirectoryChangesW` 的目录变更监听。
  - `file_box_sysicons.h/.cpp`：通过公开 Shell CLSID / KnownFolder / CIDA 解析提供“此电脑、回收站、控制面板、网络、用户文件”元数据、图标加载与启动，并提供按单图标独立控制的 `HideDesktopIcons\NewStartPanel` 可逆同步与 `IShellView::Refresh()` 刷新。
  - `system_chrome.h/.cpp` & `system_chrome_state.cpp`：将 Atrium 实际隐藏的桌面系统图标列表持久化至 `system.json`（`hiddenDesktopSysIcons`），交由 `Atrium.exe --guard` 与启动恢复兜底还原。
- **`native/core/ui/`**：
  - `widget_filebox_layout.h`：纯几何布局（卷起标题栏、边缘抽屉两段式形变、底部 Dock 避让、台前调度侧边与多显示器拼接边阻挡判定）。
  - `widget_filebox_face.cpp`：D2D 卡片、图标网格、1 DIP 滚动条与拖放提示绘制。
  - `widget_filebox.cpp`：OLE `IDropTarget`、后台 `FileWorker` 队列与异常反馈通知。
  - `widget_filebox_drawer.cpp`：边缘抽屉状态机、全屏静默、台前调度/拼接边回落与空闲低频唤醒。
  - `widget_filebox_menu.cpp`：盒子/文件右键菜单、系统图标选择器与一键还原入口。
  - `widget_storage.cpp`：`widgets.json` 持久化、损坏自动备份、旧平铺结构迁移、退出暂存与启动恢复。

## 存储模型：一盒一真实子目录 + 退出还原

每个托管 File Box 在磁盘上拥有自己独立的真实文件夹（`Atrium Boxes\<盒子名>`），文件系统本身即为唯一事实来源：

1. **同盘且同同步域**：`ResolveManagedBoxesRoot` 在比较桌面与文档目录盘符的同时，检查 `OneDrive` / `OneDriveConsumer` / `OneDriveCommercial` 根目录。若桌面与文档不在同一磁盘或同一同步域，托管根目录自动建在桌面父目录下的 `Atrium Boxes`，避免跨盘大文件拷贝，也避免跨 OneDrive 同步根触发云端误删或占位符损坏。
2. **退出自动还原、下次自动收纳**：
   - 正常退出 Atrium 或关闭小组件时，先优雅等待正在进行的文件任务完成，再将所有托管盒（包括换小屏时暂存在 `unplaced_` 中的盒子）内的用户文件无覆盖移回桌面，将 `desktopName ↔ boxName` 映射原子写入 `widgets.json`（先写 `.tmp` + `FlushFileBuffers` + `MOVEFILE_WRITE_THROUGH`），并清理空子目录。
   - 系统关机或注销（`WM_ENDSESSION`）跳过退出暂存，防止阻塞关机；下次开机启动后文件仍在各自子目录中正常显示。
   - 再次启动 Atrium 时，按 `stashed` 映射将桌面文件安全收纳回对应盒子子目录；若某文件因被其他程序占用而恢复失败，条目保留在 `remainingItems` 中等待下次重试，不丢追踪。
3. **删除盒子与切换目录**：
   - 删除托管盒时，将盒内所有文件无覆盖还原回桌面，确认全部成功后再删除空盒子目录并移除配置；若有任何文件因被锁定未能归还，自动取消删除、恢复盒子显示并弹通知提醒，避免留下孤儿目录。
   - 托管盒通过“选择文件夹…”改绑外部目录时，拒绝选择自身托管目录及其内部子目录，防止自移破坏。

## 文件安全防护清单

- **零静默覆盖**：
  - 同盘移动一律使用 `MoveFileExW(..., 0)`，禁用 `MOVEFILE_REPLACE_EXISTING`。
  - 跨盘单文件移动走 `SafeAtomicCrossVolumeMoveFile`：复制到同目录 `.atrium-tmp-*`（`COPY_FILE_FAIL_IF_EXISTS`）→ 临时去只读位做大小校验与 `FlushFileBuffers` → 无覆盖 `MoveFileExW` 改名 → 恢复原只读属性 → 删除源文件（若删源失败自动回滚目标并清理临时文件）。
  - 走 `IFileOperation` 的复制/移动操作强制附加 `FOF_RENAMEONCOLLISION`，在 OS Shell 层兜底防竞态覆盖，并逐项校验落盘结果，避免批量部分失败时丢失其余已成功文件的状态。
  - 重名自动递增编号（大小写不敏感），编号耗尽后追加进程与时间戳/GUID 后缀，绝不回退返回已存在路径。
- **防误永久删除**：右键“移至回收站”使用 `FOFX_RECYCLEONDELETE`；当文件超过回收站配额或分区禁用回收站时直接安全失败，绝不跳过确认永久删除。
- **公共桌面与锁定文件**：拖入 `C:\Users\Public\Desktop` 中无删除权限的快捷方式时自动降级为复制并保留原图标；拖入被 Word/Excel 等独占锁定的文件时保持原文件不动，通过通知中心向用户明确提示。
- **隐藏文件与符号链接**：退出暂存、一键还原和删除盒子均包含带 `FILE_ATTRIBUTE_HIDDEN` 的用户文件（仅排除 `desktop.ini`、`thumbs.db` 与 `.atrium-tmp-*`）；清理空目录与卸载检查均跳过 `ReparsePoint`（符号链接 / Junction），不递归穿透外部目录。
- **配置损坏与逃生通道**：
  - `widgets.json` 损坏时先通过 `BackupCorruptSettings` 备份再回退默认；目录暂时不可达不清空配置。
  - 右键菜单和设置中心“小组件”检查器均提供**打开收纳总目录**（Core 未运行时亦可直接打开）与**一键还原所有文件盒回桌面**。
  - `tools/Uninstall.ps1` 在卸载前检测托管目录是否留有用户文件，交互模式下提供无覆盖还原回桌面、保留目录继续卸载或取消卸载，静默模式下绝不删除托管目录中的用户文件。

## 边缘抽屉交互与系统图标边界

- **边缘抽屉避让**：自动避让 Atrium 任务栏（含底部 Dock 左右分割）、台前调度同侧（`stageSide_`）以及多显示器公共拼接边（`DetectInteriorMonitorEdges`）；全屏游戏或视频在前台时通过 `GameInFront` 保持静默；全部抽屉收起且光标远离边缘时采样间隔退避至 120 ms 并短路跳过顶层窗口遍历。
- **系统图标（Guard 守护按图标独立隐藏）**：
  - 通过公开 Shell CLSID 协议打开“此电脑”“回收站”“控制面板”“网络”“用户文件”，清空回收站保留系统确认对话框。
  - 将桌面系统图标加入文件盒（拖放或右键“系统图标…”）时，仅对**当前在桌面上可见**的该单个图标写入 `HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\HideDesktopIcons\NewStartPanel`（`1` = 隐藏），并立即调用 `IShellView::Refresh()` 刷新桌面，不影响其他桌面系统图标；若某图标原本已被用户在 Windows 中隐藏（例如默认隐藏的“用户文件”），Atrium 绝不记录该图标，也绝不会在移出、退出、崩溃恢复或卸载时误将其取消隐藏。
  - 写入注册表前先将目标图标 ID 持久化至 `system.json` 的 `hiddenDesktopSysIcons` 并拉起守护进程 `Atrium.exe --guard`；支持多盒子引用计数（仅当所有活动文件盒都不再引用该图标且由 Atrium 隐藏时才还原为 `0`）。
  - 正常退出 Atrium、关闭小组件模块、从盒子移出/归还/删除盒子、进程异常崩溃（由 `Atrium.exe --guard` 或下次启动 `SystemChrome::UndoLeftover()` 执行）以及运行 `tools/Uninstall.ps1` 时，均会将 `hiddenDesktopSysIcons` 中由 Atrium 隐藏的图标还原为可见（`0`）并刷新桌面。

## 已知物理边界

以下属于 Windows 用户态文件系统的物理边界，但不会导致数据丢失：

- **跨盘移动多文件大文件夹中途断电/强杀**：单文件跨盘移动具备临时文件原子性；多文件目录跨盘依赖 `IFileOperation::MoveItem`，若中途断电可能源与目标各留一部分文件，数据完整但需手动合并。
- **退出时文件被其他应用独占锁定**：无法搬回桌面的文件会安全留在 `Atrium Boxes\<盒子名>\` 且保留非空目录，下次启动 Atrium 后直接显示，退出期间可通过“打开收纳总目录”随时访问。

## 自动化验证

- `native/tests/widget_filebox.cpp`：网格与边缘抽屉几何、底部 Dock 避让、台前调度与多屏拼接边避让、同盘/跨盘原子移动（含只读文件与拒覆盖）、大小写撞名、锁定文件批量部分成功、隐藏文件还原、OneDrive 同步域对齐、退出暂存与失败项保留恢复、目录监听与窗口区域裁剪。
- `native/tests/file_box_sysicons.cpp`：CLSID / 解析名映射、Shell 图标加载、`Shell IDList Array`（CIDA）提取、隔离注册表测试键的单图标独立读写、预隐藏保护、多盒子引用计数与持久化失败回滚。
- `native/tests/persistence_recovery.cpp`：`system.json` 的 `hiddenDesktopSysIcons` 往返持久化、向后兼容、任务栏/横幅切换保活以及 `ApplyUndoLeftover` 分步失败重试恢复。
- `tools/tests/uninstall.tests.ps1`、`tests/SettingsChecks`、`tests/LocalizationChecks`、`tools/check-localization.ps1`。
