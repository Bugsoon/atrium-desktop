// Desktop virtual system icon metadata, Shell data extraction, and pure Shell CLSID shortcuts.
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
void NotifyDesktopIconsUpdated();

std::vector<DesktopSystemIcon> ExtractDesktopSystemIconsFromDataObject(IDataObject* data);
void LaunchDesktopSystemIcon(DesktopSystemIcon icon);

} // namespace atrium
