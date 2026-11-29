// Desktop virtual system icon metadata, Shell data extraction, and per-user visibility toggling.
#pragma once

#include "icon_image.h"

#include <objidl.h>
#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

enum class DesktopSystemIcon { ThisPc, RecycleBin, ControlPanel, Network, UserFiles };

struct BoxSystemIconEntry {
    DesktopSystemIcon icon = DesktopSystemIcon::ThisPc;
    bool hidDesktop = false;
};

const std::vector<DesktopSystemIcon>& AllDesktopSystemIcons();
const wchar_t* DesktopSystemIconId(DesktopSystemIcon icon);
std::optional<DesktopSystemIcon> ParseDesktopSystemIconId(std::wstring_view id);
const wchar_t* DesktopSystemIconClsid(DesktopSystemIcon icon);
std::wstring DesktopSystemIconParsingName(DesktopSystemIcon icon);
std::wstring DesktopSystemIconShellUri(DesktopSystemIcon icon);

std::optional<DesktopSystemIcon> ParseDesktopSystemIconFromParsingName(std::wstring_view parsingName, std::wstring_view userProfileDir = {});

std::wstring UserProfileDir();
std::wstring DesktopSystemIconDisplayName(DesktopSystemIcon icon);
bool LoadDesktopSystemIconImage(DesktopSystemIcon icon, int sizePx, IconImage& out);
uint64_t RecycleBinIconStamp();
bool IsRecycleBinEmpty();

bool IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon icon, std::wstring_view regSubKeyOverride = {});
bool SetDesktopSystemIconHidden(DesktopSystemIcon icon, bool hidden, std::wstring_view regSubKeyOverride = {});
void RefreshDesktopShellView();

std::vector<DesktopSystemIcon> ExtractDesktopSystemIconsFromDataObject(IDataObject* data);
void LaunchDesktopSystemIcon(DesktopSystemIcon icon);

} // namespace atrium
