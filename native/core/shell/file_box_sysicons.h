// Desktop virtual system icon metadata, Shell data extraction, and guarded per-user visibility sync.
#pragma once

#include "icon_image.h"

#include <objidl.h>
#include <windows.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

enum class DesktopSystemIcon { ThisPc, RecycleBin, ControlPanel, Network, UserFiles };

struct DesktopSysIconOps {
    std::function<bool(DesktopSystemIcon)> isVisibleOnDesktop;
    std::function<bool(DesktopSystemIcon, bool)> setHidden;
    std::function<void()> refreshDesktop;
};

const std::vector<DesktopSystemIcon>& AllDesktopSystemIcons();
const wchar_t* DesktopSystemIconId(DesktopSystemIcon icon);
std::optional<DesktopSystemIcon> ParseDesktopSystemIconId(std::wstring_view id);
std::optional<DesktopSystemIcon> ParseDesktopSystemIconToken(std::wstring_view token);
void CanonicalizeDesktopSystemIcons(std::vector<DesktopSystemIcon>& icons);
const wchar_t* DesktopSystemIconClsid(DesktopSystemIcon icon);
std::wstring DesktopSystemIconParsingName(DesktopSystemIcon icon);
std::wstring DesktopSystemIconShellUri(DesktopSystemIcon icon);

std::optional<DesktopSystemIcon> ParseDesktopSystemIconFromParsingName(std::wstring_view parsingName, std::wstring_view userProfileDir = {});

std::wstring UserProfileDir();
std::wstring DesktopSystemIconDisplayName(DesktopSystemIcon icon);
bool LoadDesktopSystemIconImage(DesktopSystemIcon icon, int sizePx, IconImage& out);
uint64_t RecycleBinIconStamp();
bool IsRecycleBinEmpty();
void NotifyDesktopIconsUpdated();

bool IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon icon, std::wstring_view regSubKeyOverride = {});
bool SetDesktopSystemIconHidden(DesktopSystemIcon icon, bool hidden, std::wstring_view regSubKeyOverride = {});
void RefreshDesktopShellView();
DesktopSysIconOps LiveDesktopSysIconOps(std::wstring_view regSubKeyOverride = {});
bool ApplyDesktopSysIconsSync(const std::vector<DesktopSystemIcon>& desired, std::vector<DesktopSystemIcon>& ownedHidden, const DesktopSysIconOps& ops,
                              const std::function<bool(const std::vector<DesktopSystemIcon>&)>& saveOwned);
std::vector<DesktopSystemIcon> ApplyDesktopSysIconsUndo(const std::vector<DesktopSystemIcon>& recorded, const DesktopSysIconOps& ops);

std::vector<DesktopSystemIcon> ExtractDesktopSystemIconsFromDataObject(IDataObject* data);
void LaunchDesktopSystemIcon(DesktopSystemIcon icon);

} // namespace atrium
