#include "shell/system_chrome.h"

#include "log.h"
#include "settings.h"

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <string>
#include <vector>

namespace json = winrt::Windows::Data::Json;

namespace atrium {

namespace {

void ApplyBannersEnable(BannerChromeState& state, const ChromeRecord& taskbarRecord, const BannerChromeOps& ops)
{
    const std::wstring now = ops.quietProfile();
    const QuietPlan plan = PlanQuiet(now, true, state.quietOurs, state.quietBefore);
    const bool needAutoPlay = !state.autoPlayBannerReady && ops.autoPlayBannerShown();
    ChromeRecord intended = taskbarRecord;
    intended.quiet = state.quietOurs || plan.action == QuietAction::Hide;
    intended.quietRestore = plan.action == QuietAction::Hide ? now : state.quietBefore;
    intended.autoPlayBanner = state.autoPlayBannerOurs || needAutoPlay;
    if ((plan.action == QuietAction::Hide || needAutoPlay) && !ops.saveRecord(intended)) {
        Log(L"chrome: could not save recovery record; system banners left as they are");
        return;
    }
    state.bannersHidden = true;
    if (plan.action == QuietAction::Hide) {
        if (ops.setQuietProfile(plan.profile.c_str())) {
            state.quietBefore = now;
            state.quietOurs = true;
            state.quietReady = true;
            // "Priority only" and "unrestricted" both let banners through; only
            // alarms-only hides the system's own toasts as well as apps'.
            Log(L"chrome: Do Not Disturb on (alarms only; was %s)", now.c_str());
        } else {
            state.quietReady = false;
            Log(L"chrome: Do Not Disturb could not be turned on (was %s)", now.c_str());
        }
    } else if (now.empty()) {
        state.quietReady = false;
        Log(L"chrome: Do Not Disturb is not available; banners stay");
    } else {
        state.quietReady = true;
        Log(L"chrome: Do Not Disturb already hides banners (alarms only); left as it is");
    }
    if (!state.autoPlayBannerReady) {
        if (!needAutoPlay) {
            state.autoPlayBannerReady = true;
            Log(L"chrome: AutoPlay banners already off; left as it is");
        } else if (ops.setAutoPlayBanner(false)) {
            state.autoPlayBannerOurs = true;
            state.autoPlayBannerReady = true;
            Log(L"chrome: AutoPlay banners off (the drive toast bypasses Do Not Disturb)");
        } else {
            Log(L"chrome: could not turn off AutoPlay banners");
        }
    }
    ChromeRecord actual = taskbarRecord;
    actual.quiet = state.quietOurs;
    actual.quietRestore = state.quietBefore;
    actual.autoPlayBanner = state.autoPlayBannerOurs;
    if (actual != intended && !ops.saveRecord(actual))
        Log(L"chrome: could not update recovery record");
}

void ApplyBannersDisable(BannerChromeState& state, const ChromeRecord& taskbarRecord, const BannerChromeOps& ops)
{
    state.bannersHidden = false;
    const std::wstring now = ops.quietProfile();
    const QuietPlan plan = PlanQuiet(now, false, state.quietOurs, state.quietBefore);
    state.quietReady = false;
    if (plan.action == QuietAction::Restore) {
        if (now == kQuietProfile) {
            if (ops.setQuietProfile(plan.profile.c_str())) {
                Log(L"chrome: Do Not Disturb restored (%s)", plan.profile.c_str());
                state.quietOurs = false;
                state.quietBefore.clear();
            } else {
                Log(L"chrome: Do Not Disturb could not be restored (%s)", plan.profile.c_str());
            }
        } else if (!now.empty()) {
            // The user chose another profile while it was Atrium's: leave theirs.
            Log(L"chrome: Do Not Disturb changed by the user (%s); left as it is", now.c_str());
            state.quietOurs = false;
            state.quietBefore.clear();
        } else {
            // Keep ownership so system.json / next retry restores Do Not Disturb when available.
            Log(L"chrome: Do Not Disturb is not available; keeping restore record (%s)", plan.profile.c_str());
        }
    } else {
        Log(L"chrome: Do Not Disturb off (banners shown)");
    }
    state.autoPlayBannerReady = false;
    if (state.autoPlayBannerOurs) {
        if (ops.setAutoPlayBanner(true)) {
            state.autoPlayBannerOurs = false;
            Log(L"chrome: AutoPlay banners restored");
        } else {
            // Keep the ownership so system.json (and the guard) retries it.
            Log(L"chrome: could not restore AutoPlay banners");
        }
    }
    ChromeRecord after = taskbarRecord;
    after.quiet = state.quietOurs;
    after.quietRestore = state.quietBefore;
    after.autoPlayBanner = state.autoPlayBannerOurs;
    if (!ops.saveRecord(after))
        Log(L"chrome: could not update recovery record after restoring banners");
}

void UndoQuietLeftover(const json::JsonObject& o, const UndoLeftoverOps& ops, ChromeRecord& remaining)
{
    std::wstring restore = kQuietProfileOff;
    if (o.HasKey(L"quietRestore") && o.GetNamedValue(L"quietRestore").ValueType() == json::JsonValueType::String)
        restore = std::wstring(o.GetNamedString(L"quietRestore"));
    if (restore.empty() || restore == kQuietProfile)
        restore = kQuietProfileOff;
    const std::wstring now = ops.quietProfile();
    if (now == kQuietProfile) {
        if (ops.setQuietProfile(restore.c_str())) {
            Log(L"chrome: Do Not Disturb restored (%s)", restore.c_str());
        } else {
            remaining.quiet = true;
            remaining.quietRestore = restore;
            Log(L"chrome: could not restore Do Not Disturb (%s)", restore.c_str());
        }
        return;
    }
    if (now.empty()) {
        remaining.quiet = true;
        remaining.quietRestore = restore;
        Log(L"chrome: Do Not Disturb service unavailable; keeping restore record (%s)", restore.c_str());
        return;
    }
    Log(L"chrome: Do Not Disturb changed by the user (%s); left as it is", now.c_str());
}

std::vector<DesktopSystemIcon> ParseHiddenDesktopSysIcons(const json::JsonObject& o)
{
    std::vector<DesktopSystemIcon> recorded;
    if (!o.HasKey(L"hiddenDesktopSysIcons") || o.GetNamedValue(L"hiddenDesktopSysIcons").ValueType() != json::JsonValueType::Array)
        return recorded;
    for (const auto& iv : o.GetNamedArray(L"hiddenDesktopSysIcons")) {
        if (iv.ValueType() != json::JsonValueType::String)
            continue;
        if (const auto icon = ParseDesktopSystemIconToken(std::wstring(iv.GetString())))
            recorded.push_back(*icon);
    }
    CanonicalizeDesktopSystemIcons(recorded);
    return recorded;
}

} // namespace

bool SaveChromeRecord(const std::wstring& path, const ChromeRecord& record)
{
    if (record.Empty()) {
        if (DeleteFileW(path.c_str()) != 0)
            return true;
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return true;
        Log(L"chrome: could not remove %s (%lu)", path.c_str(), err);
        return false;
    }
    json::JsonObject o;
    o.SetNamedValue(L"taskbarHidden", json::JsonValue::CreateBooleanValue(record.taskbarHidden));
    o.SetNamedValue(L"autoHide", json::JsonValue::CreateBooleanValue(record.autoHide));
    o.SetNamedValue(L"quiet", json::JsonValue::CreateBooleanValue(record.quiet));
    if (record.quiet && !record.quietRestore.empty())
        o.SetNamedValue(L"quietRestore", json::JsonValue::CreateStringValue(record.quietRestore));
    if (record.autoPlayBanner)
        o.SetNamedValue(L"autoPlayBanner", json::JsonValue::CreateBooleanValue(true));
    if (!record.hiddenDesktopSysIcons.empty()) {
        std::vector<DesktopSystemIcon> icons = record.hiddenDesktopSysIcons;
        CanonicalizeDesktopSystemIcons(icons);
        json::JsonArray arr;
        for (DesktopSystemIcon icon : icons)
            arr.Append(json::JsonValue::CreateStringValue(DesktopSystemIconId(icon)));
        o.SetNamedValue(L"hiddenDesktopSysIcons", arr);
    }
    if (!WriteTextFile(path, std::wstring(o.Stringify()))) {
        Log(L"chrome: could not write %s (%lu)", path.c_str(), GetLastError());
        return false;
    }
    return true;
}

void ApplyTaskbarHidden(bool hidden, TaskbarChromeState& state, const ChromeRecord& bannerRecord, const TaskbarChromeOps& ops)
{
    if (hidden == state.hidden && (hidden || !state.autoHideOurs))
        return;
    if (hidden) {
        const auto autoHide = ops.queryAutoHide();
        const bool needAutoHide = autoHide.has_value() && !*autoHide;
        ChromeRecord intended = bannerRecord;
        intended.taskbarHidden = true;
        intended.autoHide = state.autoHideOurs || needAutoHide;
        if (!ops.saveRecord(intended)) {
            Log(L"chrome: could not save recovery record; system taskbar left visible");
            return;
        }
        state.hidden = true;
        ops.setHidden(true);
        if (needAutoHide) {
            if (ops.setAutoHide(true)) {
                state.autoHideOurs = true;
                ops.scheduleRefit();
            } else {
                intended.autoHide = state.autoHideOurs;
                if (!ops.saveRecord(intended))
                    Log(L"chrome: could not update recovery record after SetAutoHide failed");
            }
        }
        ops.hideTaskbars();
        ops.watch();
    } else {
        state.hidden = false;
        ops.setHidden(false);
        ops.stopWatch();
        ops.showTaskbars();
        if (state.autoHideOurs && (ops.setAutoHide(false) || !ops.hasShellTaskbar()))
            state.autoHideOurs = false;
        ChromeRecord after = bannerRecord;
        after.taskbarHidden = false;
        after.autoHide = state.autoHideOurs;
        if (!ops.saveRecord(after))
            Log(L"chrome: could not update recovery record after restoring taskbar");
    }
    Log(L"chrome: system taskbar %s", hidden ? L"hidden" : L"shown");
}

void ApplyBannersHidden(bool hidden, BannerChromeState& state, const ChromeRecord& taskbarRecord, const BannerChromeOps& ops)
{
    if (hidden == state.bannersHidden) {
        if (hidden ? (state.quietReady && state.autoPlayBannerReady) : (!state.quietOurs && !state.autoPlayBannerOurs))
            return;
    }
    if (hidden)
        ApplyBannersEnable(state, taskbarRecord, ops);
    else
        ApplyBannersDisable(state, taskbarRecord, ops);
}

bool ApplyUndoLeftover(const std::wstring& statePath, const UndoLeftoverOps& ops, ChromeRecord* remainingOut)
{
    if (remainingOut)
        *remainingOut = {};
    const std::wstring left = ReadTextFile(statePath);
    if (left.empty())
        return false;
    Log(L"chrome: undoing the last run's changes: %s", left.c_str());
    ops.showTaskbars();
    json::JsonObject o{nullptr};
    if (!json::JsonObject::TryParse(left, o)) {
        if (!ops.saveRecord({}))
            Log(L"chrome: could not remove corrupt recovery record");
        return true;
    }
    auto flag = [&](const wchar_t* key) { return o.HasKey(key) && o.GetNamedValue(key).ValueType() == json::JsonValueType::Boolean && o.GetNamedBoolean(key); };
    ChromeRecord remaining{};
    if (flag(L"autoHide") && !ops.setAutoHide(false)) {
        remaining.autoHide = true;
        Log(L"chrome: could not restore taskbar auto-hide");
    }
    if (flag(L"quiet"))
        UndoQuietLeftover(o, ops, remaining);
    if (flag(L"autoPlayBanner")) {
        if (ops.setAutoPlayBanner(true))
            Log(L"chrome: AutoPlay banners restored");
        else {
            remaining.autoPlayBanner = true;
            Log(L"chrome: could not restore AutoPlay banners");
        }
    }
    const std::vector<DesktopSystemIcon> recordedSysIcons = ParseHiddenDesktopSysIcons(o);
    if (!recordedSysIcons.empty())
        remaining.hiddenDesktopSysIcons = ApplyDesktopSysIconsUndo(recordedSysIcons, ops.desktopSysIcons);
    if (!ops.saveRecord(remaining))
        Log(L"chrome: could not update recovery record after UndoLeftover");
    if (remainingOut)
        *remainingOut = remaining;
    return true;
}

} // namespace atrium
