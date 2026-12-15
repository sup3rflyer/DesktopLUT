// A display Windows cannot send a calibration to: see mhc_fallback.h.
#include "mhc_fallback.h"

#include "actions/notify.h"
#include "actions/reconcile.h"
#include "displayconfig.h"
#include "dwm_inject.h"
#include "globals.h"
#include "gui.h"
#include "gui_mhc.h"
#include "mhc.h"
#include "mhc_store.h"
#include "processing.h"
#include "uninstall_win.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>

namespace {

constexpr DWORD kAckPollMs = 400;        // the hook acknowledges at its next present of that display
constexpr ULONGLONG kAckWaitMs = 6000;   // ...and one that has not by then is an older DLL (it never will)

struct Entry {
    MhcFallbackReport report;
    bool haveDisplay = false;
    LUID adapterId = {};
    UINT32 sourceId = 0;
    std::wstring ownDevice;           // DisplayConfig target path (stable across sourceId renumbering)
    bool staged = false;              // a standing stage is in the wanted set for this display
    ULONGLONG stagedTick = 0;         // when it first was (the acknowledgement's deadline counts from here)
    bool quiet = false;               // the hook is still coming up for it: no notice yet
    bool held = false;                // a live edit / calibration preview owns the display's picture: no stage meanwhile
};

std::mutex s_mutex;                       // the state below (never held across a call into another module)
std::vector<Entry> s_state;               // per live monitor index
std::map<int, std::wstring> s_posted;     // monitor -> title + detail of its standing notice
// A calibration seen in a display's hardware while its store was not its own: device path (lower case) -> the adapter
// session it was seen in + the profile's name (MhcHardwareHolds `everHeld`).
struct Held { LUID adapterId; std::wstring name; };
std::map<std::wstring, Held> s_held;
// The stages last computed, per monitor: recomputed only when the profile's name moves.
struct Cached { std::wstring name; MhcScanout scan; };
std::map<int, Cached> s_scans;

std::atomic<uint32_t> s_wantsMask{ 0 };
std::atomic<bool> s_softwareShown{ false };
std::atomic<bool> s_requested{ false };
std::atomic<bool> s_engaged{ false };
// Incremented whenever MhcFallbackBeforeAssociate withdraws a stage off-thread so an in-flight
// ReconcileMhcFallback never re-publishes a stale snapshot on top of hardware MHC.
std::atomic<uint64_t> s_withdrawGen{ 0 };

bool SameLuid(const LUID& a, const LUID& b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)std::towlower(c);
    return s;
}

std::wstring ColorDir() {
    wchar_t sysDir[MAX_PATH];
    GetSystemDirectoryW(sysDir, MAX_PATH);
    return std::wstring(sysDir) + L"\\spool\\drivers\\color\\";
}

// "\\?\DISPLAY#GSM84CD#5&...#{guid}" -> "GSM84CD" (the monitor's hardware id), else the path.
std::wstring HardwareIdOf(const std::wstring& path) {
    const size_t a = path.find(L'#');
    const size_t b = a == std::wstring::npos ? std::wstring::npos : path.find(L'#', a + 1);
    return b == std::wstring::npos ? path : path.substr(a + 1, b - a - 1);
}

std::wstring NameOf(const MonitorSettings& ms) {
    if (!ms.label.empty()) return ms.label;
    if (!ms.identity.friendlyName.empty()) return ms.identity.friendlyName;
    return HardwareIdOf(ms.identity.devicePath);
}

// The profile file's head (its tag table): exists + carries a calibration.
void ProbeProfileFile(const std::wstring& name, bool& exists, bool& hasCalibrationTags) {
    exists = hasCalibrationTags = false;
    // Windows lists a profile of the colour directory by its file name; another tool may have written a full path.
    // Prefixing that gave an invalid name, read as "present, carries a calibration" even for a deleted or tagless file.
    // A drive path is opened as it is. A UNC / device path is never opened by this elevated process (it could make
    // it authenticate to a remote host): it fails closed, as present with a calibration.
    auto isSep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    if (name.size() >= 2 && isSep(name[0]) && isSep(name[1])) {
        exists = hasCalibrationTags = true;
        return;
    }
    const bool drivePath = name.size() >= 3 && name[1] == L':' && isSep(name[2]);
    const std::wstring path = drivePath ? name : ColorDir() + name;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        // Present but unreadable right now counts as present (never "nothing in the hardware" on a guess).
        const DWORD err = GetLastError();
        exists = err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND;
        hasCalibrationTags = exists;
        return;
    }
    exists = true;
    std::vector<uint8_t> head(16 * 1024);   // header (128) + count (4) + up to 1024 tags of 12 bytes
    DWORD got = 0;
    if (ReadFile(f, head.data(), (DWORD)head.size(), &got, nullptr)) {
        // A profile whose tag table cannot be read (truncated or >1024 tags) fails closed as carrying a calibration.
        hasCalibrationTags = !IccTagTableReadable(head.data(), got) || IccHasCalibrationTags(head.data(), got);
    } else {
        hasCalibrationTags = true;
    }
    CloseHandle(f);
}

struct NoticeText { std::wstring title, detail; };

// The notice for one display. `store` = the monitor Windows files it under, `self` = the display.
bool NoticeFor(const MhcFallbackReport& r, bool wanted, const std::wstring& self, NoticeText& out) {
    const std::wstring cause = L"Windows cannot send " + self + L" a calibration while " + r.storeName +
                               L" is connected but in standby";
    const std::wstring fix = L" To fix it, turn " + r.storeName + L" on and back to standby once, or unplug it.";
    switch (r.state) {
    case MhcFallbackState::Software:
        if (!r.shown) return false;   // nothing to say until the hook has drawn it (or did not: HookSilent)
        out.title = L"Calibration applied in software";
        out.detail = cause + L", so the DWM hook applies it instead." + fix;
        return true;
    case MhcFallbackState::NotApplied: {
        out.title = L"Calibration not applied";
        const wchar_t* why = L".";
        switch (r.why) {
        case MhcFallbackWhy::HookOff:        why = L", and the DWM HOOK engine, which could apply it instead, is off."; break;
        case MhcFallbackWhy::HookDown:       why = L", and the DWM hook, which could apply it instead, is not running."; break;
        case MhcFallbackWhy::HookSilent:     why = L", and the DWM hook did not take it over (turn LIVE LAYERS off and on)."; break;
        case MhcFallbackWhy::Fald:           why = L", and the DWM hook does not apply it while FALD is on."; break;
        case MhcFallbackWhy::NoProfileData:  why = L", and the profile's source file could not be read."; break;
        case MhcFallbackWhy::HardwareUnknown: why = L", and what the display holds now could not be read."; break;
        default: break;
        }
        out.detail = cause + why + fix;
        return true;
    }
    case MhcFallbackState::Stale:
        out.title = wanted ? L"Calibration not updated" : L"Calibration not removed";
        out.detail = self + L" still shows the calibration it started with: " + cause + L"." + fix;
        return true;
    default:
        return false;
    }
}

}  // namespace

const char* MhcFallbackStateName(MhcFallbackState s) {
    switch (s) {
    case MhcFallbackState::Hardware:   return "hardware";
    case MhcFallbackState::Software:   return "software";
    case MhcFallbackState::NotApplied: return "not_applied";
    case MhcFallbackState::Stale:      return "stale";
    default:                           return "off";
    }
}

const char* MhcFallbackWhyName(MhcFallbackWhy w) {
    switch (w) {
    case MhcFallbackWhy::HardwareUnknown: return "hardware_unknown";
    case MhcFallbackWhy::Fald:            return "fald";
    case MhcFallbackWhy::HookOff:         return "hook_off";
    case MhcFallbackWhy::HookDown:        return "hook_down";
    case MhcFallbackWhy::HookSilent:      return "hook_silent";
    case MhcFallbackWhy::NoProfileData:   return "no_profile_data";
    default:                              return "";
    }
}

bool MhcFallbackWantsLiveLayers(int monitorIndex) {
    return monitorIndex >= 0 && monitorIndex < 32 && (s_wantsMask.load() & (1u << monitorIndex)) != 0;
}

bool MhcFallbackWantsLiveLayersAny() { return s_wantsMask.load() != 0; }

bool MhcFallbackEngaged() { return s_engaged.load(); }

bool MhcFallbackSoftwareShown() { return s_softwareShown.load() && IsDwmHookActive(); }

bool MhcFallbackReportFor(int monitorIndex, MhcFallbackReport& out) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (monitorIndex < 0 || monitorIndex >= (int)s_state.size()) return false;
    out = s_state[(size_t)monitorIndex].report;
    return true;
}

void RequestMhcFallback() {
    if (!g_gui.hwndMain) return;
    if (s_requested.exchange(true)) return;   // one posted message at a time
    if (!PostMessage(g_gui.hwndMain, WM_MHC_FALLBACK, 0, 0)) s_requested = false;
}

void OnMhcFallbackMessage() {
    s_requested = false;
    ReconcileMhcFallback("request");
}

void OnMhcFallbackTimer(HWND hwnd) {
    KillTimer(hwnd, MHC_FALLBACK_TIMER_ID);
    ReconcileMhcFallback("acknowledgement");
}

void MhcFallbackBeforeAssociate(LUID adapterId, UINT32 sourceId, bool isHDR) {
    if (isHDR) return;
    std::vector<MhcStagedTarget> targets;
    bool anyStaged = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        targets.reserve(s_state.size());
        for (const Entry& e : s_state) {
            if (e.staged) anyStaged = true;
            targets.push_back({ e.staged, e.haveDisplay, e.adapterId, e.sourceId, e.ownDevice });
        }
    }
    if (!anyStaged) return;
    MhcStoreSnapshot snap;
    std::wstring ownDevice;
    if (SnapshotMhcStores(snap)) {
        const int slot = snap.Find(adapterId, sourceId);
        // Only skip withdrawal when we positively know the store is still foreign (reaches no hardware).
        // If DisplayConfig/store lookup fails transiently, fail closed and withdraw the standing stage so
        // the association below can never stack hardware calibration on top of software calibration.
        if (slot >= 0 && snap.plan[slot].known && snap.plan[slot].foreign) return;
        if (slot >= 0) ownDevice = snap.slots[slot].ownDevice;
    }
    const int mon = FindStagedMhcFallbackTarget(targets, adapterId, sourceId, ownDevice);
    if (mon < 0) return;
    s_withdrawGen.fetch_add(1, std::memory_order_acq_rel);
    if (mon < 32) s_wantsMask.fetch_and(~(1u << mon), std::memory_order_acq_rel);
    if (ClearDwmHookMhcStandingFor(mon, false))
        std::wcout << L"MHC fallback: monitor " << mon << L" has its own colour profile store again: the hook's stage "
                   << L"is withdrawn before Windows gets the profile" << std::endl;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (mon < (int)s_state.size()) s_state[(size_t)mon].staged = false;
    }
    RequestMhcFallback();
}

void CollectMhcFallbackKeepNames(std::set<std::wstring>& lowerNames) {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        for (const auto& h : s_held) lowerNames.insert(Lower(h.second.name));
    }
    MhcStoreSnapshot snap;
    if (!SnapshotMhcStores(snap)) return;
    for (size_t i = 0; i < snap.slots.size(); i++) {
        if (!snap.plan[i].foreign || snap.slots[i].ownKey.empty()) continue;
        std::vector<std::wstring> sdr, hdr;
        if (!ReadMhcStoreLists(snap.slots[i].ownKey, sdr, hdr)) continue;
        if (!sdr.empty()) lowerNames.insert(Lower(sdr.back()));
        if (!hdr.empty()) lowerNames.insert(Lower(hdr.back()));
    }
}

bool MhcFallbackKeepsProfileFile(const std::wstring& fileName) {
    if (fileName.empty()) return false;
    std::set<std::wstring> keep;
    CollectMhcFallbackKeepNames(keep);
    return keep.count(Lower(fileName)) != 0;
}

bool MhcCanEditOnScanout(int monitorIndex, bool isHDR, std::wstring* why) {
    DisplayInfo di;
    if (!GetDisplayInfoForMonitor(monitorIndex, di)) return true;
    MhcStoreSnapshot snap;
    if (!SnapshotMhcStores(snap)) return true;
    const int slot = snap.Find(di.adapterId, di.sourceId);
    if (slot < 0 || !snap.plan[slot].known || !snap.plan[slot].foreign) return true;

    const MhcStoreSlot& ss = snap.slots[(size_t)slot];
    std::wstring storeName = HardwareIdOf(ss.storeDevice);
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        auto matchKnown = [&](const MonitorSettings& ms) {
            if (!ms.identity.devicePath.empty() && _wcsicmp(ms.identity.devicePath.c_str(), ss.storeDevice.c_str()) == 0) {
                const std::wstring n = NameOf(ms);
                if (!n.empty()) { storeName = n; return true; }
            }
            return false;
        };
        bool found = false;
        for (const auto& ms : g_gui.monitorSettings) if (matchKnown(ms)) { found = true; break; }
        if (!found) for (const auto& ms : g_gui.parkedSettings) if (matchKnown(ms)) break;
    }
    auto blocked = [&]() {
        if (why)
            *why = L"Windows cannot change this display's calibration while " + storeName +
                   L" is connected in standby: turn " + storeName + L" on and back to standby once, or unplug it";
        return false;
    };
    if (isHDR) return blocked();

    // SDR on a foreign store: only safe to swap scanout to an identity / draw a preview when the display's own key is
    // readable AND its hardware is positively known to hold no calibration (neither DesktopLUT nor third-party).
    std::vector<std::wstring> sdr, hdr;
    if (ss.ownKey.empty() || !ReadMhcStoreLists(ss.ownKey, sdr, hdr)) return blocked();
    const std::wstring def = sdr.empty() ? std::wstring() : sdr.back();
    bool exists = false, tags = false;
    if (!def.empty()) ProbeProfileFile(def, exists, tags);
    std::wstring everHeld;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const auto h = s_held.find(Lower(ss.ownDevice));
        if (h != s_held.end() && SameLuid(h->second.adapterId, di.adapterId)) everHeld = h->second.name;
    }
    const std::wstring holds = MhcHardwareHolds(def, exists, !def.empty() && IsMhcIdentityProfileName(def), tags, everHeld);
    if (!holds.empty()) return blocked();
    return true;
}

void ReconcileMhcFallback(const char* why) {
    if (!g_gui.hwndMain || g_appShuttingDown.load() || uninst::UninstallRan()) return;
    // A start / stop of the live layers pumps messages while it injects or ejects the hook: not underneath it.
    if (IsProcessingTransitionActive()) {
        SetTimer(g_gui.hwndMain, MHC_FALLBACK_TIMER_ID, kAckPollMs, nullptr);
        return;
    }

    struct Mon {
        bool wanted = false;
        std::wstring wantedName;
        MHCSettings mhc;            // copied only when wanted
        bool fald = false;
        bool previewing = false;    // a live edit preview runs on its SDR profile (mhc_preview.h)
        std::wstring name;
        std::wstring devicePath;    // the display this entry is (the hook's stage follows it, not the index)
    };
    std::vector<Mon> mons;
    std::vector<std::pair<std::wstring, std::wstring>> known;   // {devicePath, name} of every display we know
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        for (const auto& ms : g_gui.monitorSettings) {
            Mon m;
            m.wanted = ms.sdrMHC.enabled && !ms.sdrMHC.profileName.empty();
            if (m.wanted) {
                m.wantedName = ms.sdrMHC.profileName;
                m.mhc = ms.sdrMHC;
            }
            m.fald = ms.sdrColorCorrection.fald.enabled && !ms.sdrColorCorrection.fald.paramsPath.empty();
            m.previewing = !ms.sdrMHC.previewScanoutName.empty();
            m.name = NameOf(ms);
            m.devicePath = ms.identity.devicePath;
            mons.push_back(std::move(m));
            known.push_back({ ms.identity.devicePath, NameOf(ms) });
        }
        for (const auto& ms : g_gui.parkedSettings) known.push_back({ ms.identity.devicePath, NameOf(ms) });
    }
    if (mons.size() > 32) mons.resize(32);

    const uint64_t withdrawBefore = s_withdrawGen.load(std::memory_order_acquire);
    MhcStoreSnapshot snap;
    if (!SnapshotMhcStores(snap)) return;   // DisplayConfig unreadable: everything stays as it was
    bool anyForeign = false;
    for (const MhcStoreVerdict& v : snap.plan) anyForeign = anyForeign || (v.known && v.foreign);
    s_engaged = anyForeign;

    const bool hookMode = g_dwmHookMode.load();
    const bool suspended = g_userStopped.load();
    const bool hookUp = hookMode && !suspended && g_gui.isRunning && IsDwmHookActive();
    const ULONGLONG now = GetTickCount64();

    std::vector<Entry> next(mons.size());
    std::vector<DwmHookMhcStandingStage> stages;
    std::map<std::wstring, Held> heldNext;
    std::map<std::wstring, Held> heldPrev;
    std::vector<Entry> prev;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        heldPrev = s_held;
        prev = s_state;
    }
    // What was seen in a display's hardware stays known while its store is another monitor's (a display this pass
    // cannot resolve or whose store lookup failed keeps its entry; one confirmed to own its store again loses it).
    heldNext = heldPrev;
    for (size_t s = 0; s < snap.slots.size(); s++)
        if (snap.plan[s].known && !snap.plan[s].foreign) heldNext.erase(Lower(snap.slots[s].ownDevice));
    uint32_t wantsMask = 0;

    for (int i = 0; i < (int)mons.size() && anyForeign; i++) {
        Entry& e = next[(size_t)i];
        DisplayInfo di;
        e.haveDisplay = GetDisplayInfoForMonitor(i, di);
        if (!e.haveDisplay) continue;
        e.adapterId = di.adapterId;
        e.sourceId = di.sourceId;
        const int slot = snap.Find(di.adapterId, di.sourceId);
        if (slot < 0) continue;
        const MhcStoreSlot& ss = snap.slots[(size_t)slot];
        const MhcStoreVerdict& plan = snap.plan[(size_t)slot];
        e.ownDevice = ss.ownDevice;
        if (!plan.known || !plan.foreign) continue;

        MhcFallbackInput in;
        in.storeKnown = true;
        in.storeForeign = true;
        in.sdrList = ss.mode == MhcStoreMode::Sdr;
        in.wanted = mons[(size_t)i].wanted;
        in.wantedName = mons[(size_t)i].wantedName;
        in.faldOn = mons[(size_t)i].fald;
        in.hookMode = hookMode;
        in.suspended = suspended;
        in.hookUp = hookUp;

        std::vector<std::wstring> sdr, hdr;
        if (!ss.ownKey.empty() && ReadMhcStoreLists(ss.ownKey, sdr, hdr)) {
            in.hardwareKnown = true;
            const std::wstring def = sdr.empty() ? std::wstring() : sdr.back();
            bool exists = false, tags = false;
            if (!def.empty()) ProbeProfileFile(def, exists, tags);
            const std::wstring heldKey = Lower(ss.ownDevice);
            std::wstring everHeld;
            const auto h = heldPrev.find(heldKey);
            if (h != heldPrev.end() && SameLuid(h->second.adapterId, di.adapterId)) everHeld = h->second.name;
            in.hardwareName = MhcHardwareHolds(def, exists, !def.empty() && IsMhcIdentityProfileName(def), tags, everHeld);
            if (!in.hardwareName.empty()) heldNext[heldKey] = { di.adapterId, in.hardwareName };
            else heldNext.erase(heldKey);   // (an entry of another adapter session: the display was initialised since)
        }

        MhcFallbackVerdict v = PlanMhcFallback(in);
        // The stages the hook is to apply: the installed profile's, rebuilt from the settings like the bake.
        // While a live edit / calibration preview runs on the display, the preview is its picture (the hook draws the
        // profile being edited, or the session measures the display without one): no stage of ours under or after it.
        e.held = v.wantsLiveLayers && mons[(size_t)i].previewing;
        const bool stage = v.wantsLiveLayers && !e.held;   // Software, or NotApplied only because the hook is not up yet
        if (stage) {
            auto c = s_scans.find(i);
            if (c == s_scans.end() || c->second.name != in.wantedName) {
                MhcQuietLog quiet;
                MHC2ProfileParams params;
                Cached fresh;
                fresh.name = in.wantedName;
                const MHCSettings& mhc = mons[(size_t)i].mhc;
                if (BuildMHC2ParamsForPerm(mhc, /*isHDR=*/false, i, mhc.activePerm, params) &&
                    ComputeMhcScanout(params, fresh.scan) && fresh.scan.lutSize >= 2) {
                    s_scans[i] = std::move(fresh);
                    c = s_scans.find(i);
                } else {
                    s_scans.erase(i);
                    c = s_scans.end();
                }
            }
            if (c == s_scans.end()) {
                v.state = MhcFallbackState::NotApplied;
                v.why = MhcFallbackWhy::NoProfileData;
                v.wantsLiveLayers = false;
            } else {
                DwmHookMhcStandingStage st;
                st.monitorIndex = i;
                st.devicePath = mons[(size_t)i].devicePath;
                st.isHdr = false;
                memcpy(st.applied, c->second.scan.applied, sizeof(st.applied));
                st.lutSize = c->second.scan.lutSize;
                for (int ch = 0; ch < 3; ch++) st.lut[ch] = c->second.scan.lut[ch];
                stages.push_back(std::move(st));
                e.staged = true;
                const bool hasPrev = (size_t)i < prev.size();
                e.stagedTick = NextMhcFallbackStagedTick(
                    hasPrev && prev[(size_t)i].staged,
                    hasPrev ? prev[(size_t)i].report.state : MhcFallbackState::Off,
                    hasPrev ? prev[(size_t)i].report.why : MhcFallbackWhy::None,
                    hasPrev && prev[(size_t)i].held,
                    v.state,
                    hasPrev ? prev[(size_t)i].stagedTick : now,
                    now);
            }
        } else {
            s_scans.erase(i);
        }
        if (v.wantsLiveLayers && !e.held) wantsMask |= 1u << i;

        e.report.state = v.state;
        e.report.why = v.why;
        e.report.hardwareName = in.hardwareName;
        e.report.storeName = HardwareIdOf(ss.storeDevice);
        for (const auto& k : known)
            if (!k.first.empty() && _wcsicmp(k.first.c_str(), ss.storeDevice.c_str()) == 0 && !k.second.empty()) {
                e.report.storeName = k.second;
                break;
            }
    }
    if (!anyForeign) s_scans.clear();

    // If a background thread withdrew a stage while we were inspecting stores above (MhcFallbackBeforeAssociate), do
    // not publish our pre-withdrawal snapshot on top of the hardware association; re-run with the fresh state.
    if (s_withdrawGen.load(std::memory_order_acquire) != withdrawBefore) {
        RequestMhcFallback();
        return;
    }

    // The hook's stages: the whole set, every time (a compare when nothing moved; an empty set withdraws them).
    const bool republished = SetDwmHookMhcStanding(stages);

    bool pending = false;       // a stage the hook has not acknowledged yet, still within its time
    bool softwareShown = false;
    for (int i = 0; i < (int)next.size(); i++) {
        Entry& e = next[(size_t)i];
        if (e.report.state == MhcFallbackState::NotApplied && e.report.why == MhcFallbackWhy::HookDown && e.staged &&
            now - e.stagedTick < kAckWaitMs) {
            // The live layers are being started for it (the reconcile below, or a start already under way): say
            // nothing until the hook had its time to come up.
            e.quiet = true;
            pending = true;
            continue;
        }
        if (e.report.state != MhcFallbackState::Software) continue;
        if (e.held) {   // nothing published: what was said before the preview stands
            e.report.shown = (size_t)i < prev.size() && prev[(size_t)i].report.state == MhcFallbackState::Software &&
                             prev[(size_t)i].report.shown;
            continue;
        }
        e.report.shown = DwmHookMhcStandingShown(i, false);
        if (e.report.shown) {
            softwareShown = true;
        } else if (republished || now - e.stagedTick < kAckWaitMs) {
            if (republished) e.stagedTick = now;   // new content: its own time to be drawn
            pending = true;
        } else {
            e.report.state = MhcFallbackState::NotApplied;
            e.report.why = MhcFallbackWhy::HookSilent;
        }
    }

    // Notices: posted when one starts or its wording changes, resolved when it ends.
    std::map<int, NoticeText> notices;
    for (int i = 0; i < (int)next.size(); i++) {
        NoticeText t;
        if (!next[(size_t)i].quiet &&
            NoticeFor(next[(size_t)i].report, mons[(size_t)i].wanted, mons[(size_t)i].name, t))
            notices[i] = std::move(t);
    }

    bool changed = false;
    std::vector<std::wstring> logLines;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        for (size_t i = 0; i < next.size() || i < s_state.size(); i++) {
            const MhcFallbackReport a = i < s_state.size() ? s_state[i].report : MhcFallbackReport{};
            const MhcFallbackReport b = i < next.size() ? next[i].report : MhcFallbackReport{};
            if (a.state != b.state || a.why != b.why || a.shown != b.shown) {
                changed = true;
                std::wstring line = L"MHC fallback: monitor " + std::to_wstring(i) + L" ";
                const char* stName = MhcFallbackStateName(b.state);
                line.append(stName, stName + std::strlen(stName));
                if (b.why != MhcFallbackWhy::None) {
                    const char* whyName = MhcFallbackWhyName(b.why);
                    line += L" (";
                    line.append(whyName, whyName + std::strlen(whyName));
                    line += L")";
                }
                if (b.state == MhcFallbackState::Software)
                    line += b.shown ? L", drawn by the hook" : L", published";
                line += L" [store " + b.storeName + L", hardware holds '" + b.hardwareName + L"'] (";
                if (why) line.append(why, why + std::strlen(why));
                line += L")";
                logLines.push_back(std::move(line));
            }
        }
        s_state = std::move(next);
        s_held = std::move(heldNext);
    }
    // Outside s_mutex (never held across calls into other modules: notify, iostream/logcap). s_posted is GUI-thread-only.
    for (const std::wstring& line : logLines) std::wcout << line << std::endl;
    for (auto it = s_posted.begin(); it != s_posted.end();) {
        if (!notices.count(it->first)) {
            notify::Resolve(it->first, L"mhc", L"unreachable");
            it = s_posted.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& [mon, text] : notices) {
        const std::wstring sig = text.title + L"\n" + text.detail;
        auto it = s_posted.find(mon);
        if (it != s_posted.end() && it->second == sig) continue;
        notify::Resolve(mon, L"mhc", L"unreachable");
        notify::PostCondition(notify::Sev::Warning, mon, L"mhc", L"unreachable", text.title, text.detail);
        s_posted[mon] = sig;
    }

    const bool wantsChanged = s_wantsMask.exchange(wantsMask) != wantsMask;
    const bool iconChanged = s_softwareShown.exchange(softwareShown) != softwareShown;
    if (iconChanged || changed) UpdateTrayIcon(g_shaderCorrectionsActive.load(std::memory_order_relaxed));
    if (pending) SetTimer(g_gui.hwndMain, MHC_FALLBACK_TIMER_ID, kAckPollMs, nullptr);
    // The hook is a need of its own now (or no longer): start / stop the live layers accordingly.
    if (wantsChanged) act::ReconcileLiveLayers("MHC software fallback");
}
