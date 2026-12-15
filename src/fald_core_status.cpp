// The core layer's rate-cap governor status for the interface, Events and the pipe — see fald_core_status.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "fald_core_status.h"
#include "../shared/fald_core_mode.h"   // FaldCoreModeName (the tooltip)
#include "fald.h"
#include "dwm_inject.h"
#include "globals.h"
#include "types.h"
#include "actions/notify.h"

#include <windows.h>
#include <cstdio>
#include <map>
#include <mutex>
#include <tuple>

namespace {

std::mutex g_overlayMutex;
std::map<std::pair<int, bool>, FaldCoreGovReport> g_overlay;   // (monitor index, hdr) -> the render thread's last

void Extra(FaldCoreGovReport& r, uint32_t extra) {   // dwm_hook_config.h DwmHookFaldCoreExtra
    r.convSo = DwmHookFaldCoreExtraSo(extra); r.convTune = DwmHookFaldCoreExtraTune(extra);
    r.coreMode = DwmHookFaldCoreExtraCoreMode(extra); r.coreOn = DwmHookFaldCoreExtraCoreOn(extra) != 0;
    r.refusal = DwmHookFaldCoreExtraRefusal(extra); r.twinDrops = DwmHookFaldCoreExtraTwinDrops(extra);
}

std::wstring Widen(const std::string& s) {   // the parser's error texts are ASCII
    return std::wstring(s.begin(), s.end());
}

FaldCoreGovReport FromStatus(const FaldCoreGovernorStatus& st, uint32_t extra) {
    FaldCoreGovReport r;
    r.known = true;
    r.state = st.state;
    r.p90Ms = st.p90Us / 1000.0; r.budgetMs = st.budgetUs / 1000.0;
    r.refreshMs = st.refreshMs; r.spacingMs = st.spacingMs; r.contentMs = st.contentMs;
    r.generation = st.generation;
    Extra(r, extra);
    return r;
}

bool MonitorPosition(HMONITOR h, int& left, int& top) {
    MONITORINFO mi = { sizeof(mi) };
    if (!h || !GetMonitorInfo(h, &mi)) return false;
    left = mi.rcMonitor.left; top = mi.rcMonitor.top;
    return true;
}

bool FromHookBlock(const DwmHookFaldStatus& b, int left, int top, bool hdr, FaldCoreGovReport& out) {
    for (const DwmHookFaldCoreStatusEntry& e : b.core) {
        if (!e.used || e.left != left || e.top != top || e.isHdr != (hdr ? 1u : 0u)) continue;
        out = FaldCoreGovReport();
        out.known = true;
        out.state = (FaldCoreGovState)(e.state <= 3u ? e.state : 0u);
        out.p90Ms = e.p90Us / 1000.0; out.budgetMs = e.budgetUs / 1000.0;
        out.refreshMs = e.refreshMs; out.spacingMs = e.spacingMs; out.contentMs = e.contentMs;
        out.generation = e.generation;
        Extra(out, e.extra);
        return true;
    }
    return false;
}

std::wstring ModeName(int monitorIndex, bool hdr) {
    wchar_t b[48];
    if (monitorIndex < 0) swprintf_s(b, L"%s (unmatched display)", hdr ? L"HDR" : L"SDR");
    else swprintf_s(b, L"%s", hdr ? L"HDR" : L"SDR");
    return b;
}

}  // namespace

void FaldCoreGovPublish(int monitorIndex, bool hdr, const FaldCoreGovernorStatus& st, uint32_t extra) {
    std::lock_guard<std::mutex> lk(g_overlayMutex);
    g_overlay[{ monitorIndex, hdr }] = FromStatus(st, extra);
}

bool FaldCoreGovReportFor(int monitorIndex, HMONITOR hmon, bool hdr, FaldCoreGovReport& out) {
    out = FaldCoreGovReport();
    if (g_dwmHookMode.load()) {
        int left = 0, top = 0;   // the DLL keys its entries by the monitor's desktop position
        if (!IsDwmHookActive() || !MonitorPosition(hmon, left, top)) return false;
        DwmHookFaldStatus b;
        if (!ReadDwmHookFaldStatus(b)) return false;
        return FromHookBlock(b, left, top, hdr, out);
    }
    std::lock_guard<std::mutex> lk(g_overlayMutex);
    auto it = g_overlay.find({ monitorIndex, hdr });
    if (it == g_overlay.end()) return false;
    out = it->second;
    return true;
}

const char* FaldRefusalCode(uint32_t refusal) {
    switch (refusal) {
    case DWM_HOOK_FALD_REFUSAL_NONE:         return "none";
    case DWM_HOOK_FALD_REFUSAL_NO_FILE:      return "no_file";
    case DWM_HOOK_FALD_REFUSAL_BAD_FILE:     return "bad_file";
    case DWM_HOOK_FALD_REFUSAL_LATTICE:      return "lattice_mismatch";
    case DWM_HOOK_FALD_REFUSAL_TWIN_ROUTING: return "twin_routing_unconfirmed";
    case DWM_HOOK_FALD_REFUSAL_BUILD_FAILED: return "build_failed";
    case DWM_HOOK_FALD_REFUSAL_LEGACY_SDR:   return "legacy_sdr";
    default:                                 return "unknown";
    }
}

std::wstring FaldRefusalSummary(uint32_t refusal) {
    switch (refusal) {
    case DWM_HOOK_FALD_REFUSAL_NONE:         return {};
    case DWM_HOOK_FALD_REFUSAL_NO_FILE:      return L"PANEL FILE MISSING";
    case DWM_HOOK_FALD_REFUSAL_BAD_FILE:     return L"PANEL FILE UNUSABLE";
    case DWM_HOOK_FALD_REFUSAL_LATTICE:      return L"LATTICE DOES NOT FIT DISPLAY";
    case DWM_HOOK_FALD_REFUSAL_TWIN_ROUTING: return L"TWIN ROUTING UNCONFIRMED (Settings > ENGINE)";
    case DWM_HOOK_FALD_REFUSAL_BUILD_FAILED: return L"GPU SETUP FAILED";
    case DWM_HOOK_FALD_REFUSAL_LEGACY_SDR:   return L"LEGACY SDR (ACM OR HDR ONLY)";
    default:                                 return L"NOT RUNNING";
    }
}

std::wstring FaldRefusalExplain(uint32_t refusal) {
    switch (refusal) {
    case DWM_HOOK_FALD_REFUSAL_NONE:
        return {};
    case DWM_HOOK_FALD_REFUSAL_NO_FILE:
        return L"FALD is not running: the panel file is not there (moved or deleted). BROWSE to it again.";
    case DWM_HOOK_FALD_REFUSAL_BAD_FILE:
        return L"FALD is not running: the panel file cannot be read, is not a FALD panel file, or was profiled in the other mode.\n"
               L"Export it again with DLC, or BROWSE to the file made for this mode.";
    case DWM_HOOK_FALD_REFUSAL_LATTICE:
        return L"FALD is not running: the panel file's zone lattice does not fit this display's resolution.\n"
               L"Run the display at the resolution it was profiled at, or profile it again.";
    case DWM_HOOK_FALD_REFUSAL_TWIN_ROUTING:
        return L"FALD is not running: this display has an identical twin and the hook's routing to it is not confirmed.\n"
               L"Confirm the routing in Settings > ENGINE.";
    case DWM_HOOK_FALD_REFUSAL_BUILD_FAILED:
        return L"FALD is not running: its GPU resources could not be created. Restart the live layers; the Events log has the detail.";
    case DWM_HOOK_FALD_REFUSAL_LEGACY_SDR:
        return L"FALD is not running: it needs an FP16 desktop (HDR, or SDR with Windows 'Automatically manage color for apps' "
               L"enabled in Settings > System > Display > Color management).";
    default:
        return L"FALD is not running (a refusal this build does not know).";
    }
}

std::wstring FaldPanelFileSummary(const FaldPanelParams& p) {
    const wchar_t* dot = L" \u00B7 ";   // the interface's fonts carry U+00B7 (the DLC tab's rows use it)
    wchar_t b[64] = {};
    swprintf_s(b, L"%ux%u zones", p.cols, p.rows);
    std::wstring s = b;
    if (p.transfer == FALD_TRANSFER_GAMMA) {
        if (p.sdrGamma > 0.0f) swprintf_s(b, L"SDR (gamma %.2f)", p.sdrGamma);
        else swprintf_s(b, L"SDR (gamma)");
        s += dot;
        s += b;
    } else {
        s += dot;
        s += L"HDR (PQ)";
    }
    s += dot;
    s += p.statKind == FALD_STAT_CTXPOW ? L"context" : L"area";
    if (p.hasBoost && p.boostN > 0u) { s += dot; s += L"boost"; }
    if (p.hasPedColour) { s += dot; s += L"colour pedestal"; }
    return s;
}

uint32_t FaldPanelFileRefusal(const std::wstring& path, bool hdr, int width, int height, std::wstring* why,
                              std::wstring* summary) {
    auto say = [why](uint32_t code, std::wstring text) {
        if (why) *why = std::move(text);
        return code;
    };
    if (summary) summary->clear();
    if (path.empty()) return say(DWM_HOOK_FALD_REFUSAL_NO_FILE, L"FALD: no panel file");
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return say(DWM_HOOK_FALD_REFUSAL_NO_FILE, L"FALD: the panel file is not there - " + path);
    FaldPanelParams p;
    std::string err;
    if (!LoadFaldPanelParams(path, p, err))
        return say(DWM_HOOK_FALD_REFUSAL_BAD_FILE,
                   L"FALD: not a usable panel file" + (err.empty() ? std::wstring() : L" (" + Widen(err) + L")"));
    if (summary) *summary = FaldPanelFileSummary(p);
    if (!FaldTransferMatchesMode(p.transfer, hdr))
        return say(DWM_HOOK_FALD_REFUSAL_BAD_FILE,
                   hdr ? L"FALD: this panel file is an SDR (gamma) fit - the HDR row needs a PQ fit profiled in HDR"
                       : L"FALD: this panel file is an HDR (PQ) fit - the SDR (ACM) row needs a gamma fit profiled in SDR");
    if (width > 0 && height > 0 && !FaldLatticeFits(p, width, height)) {
        wchar_t b[200];
        swprintf_s(b, L"FALD: the panel file's lattice (%u x %u zones over %u x %u px from %u,%u) does not fit the display's %d x %d",
                   p.cols, p.rows, p.latW, p.latH, p.originX, p.originY, width, height);
        return say(DWM_HOOK_FALD_REFUSAL_LATTICE, b);
    }
    return say(DWM_HOOK_FALD_REFUSAL_NONE, std::wstring());
}

uint32_t FaldPanelFileRefusalQuick(const std::wstring& path, bool hdr) {
    if (path.empty()) return DWM_HOOK_FALD_REFUSAL_NO_FILE;
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return DWM_HOOK_FALD_REFUSAL_NO_FILE;
    uint32_t transfer = 0;
    if (!FaldPanelFileTransfer(path, transfer) || !FaldTransferMatchesMode(transfer, hdr)) return DWM_HOOK_FALD_REFUSAL_BAD_FILE;
    return DWM_HOOK_FALD_REFUSAL_NONE;
}

bool FaldMonitorFrameSize(HMONITOR hmon, int& width, int& height) {
    MONITORINFO mi = { sizeof(mi) };
    if (!hmon || !GetMonitorInfo(hmon, &mi)) return false;
    width = mi.rcMonitor.right - mi.rcMonitor.left;
    height = mi.rcMonitor.bottom - mi.rcMonitor.top;
    return width > 0 && height > 0;
}

std::wstring FaldCoreGovExplain(const FaldCoreGovReport& r) {
    // Plain language first (what the user sees and whether to act); the technical detail on its own "Details:" lines.
    wchar_t b[480] = {};
    switch (r.state) {
    case FaldCoreGovState::Capped:
        swprintf_s(b, L"The GPU is too slow to update the dimming model every frame, so it is updated every %.0f ms instead.\n"
                      L"The picture stays corrected; the correction follows moving content with that delay.\n"
                      L"Full rate resumes by itself once the GPU keeps up.\n"
                      L"Details: %.2f ms of GPU time per full run (p90) against a %.2f ms budget (15 %% of the %.2f ms refresh); "
                      L"released with 25 %% headroom.",
                   r.spacingMs, r.p90Ms, r.budgetMs, r.refreshMs);
        break;
    case FaldCoreGovState::Forced:
        swprintf_s(b, L"The GPU budget is switched off: the dimming model runs every frame, however long it takes.\n"
                      L"Details: FaldCoreForce=1; %.2f ms per full run (p90).", r.p90Ms);
        break;
    case FaldCoreGovState::Running:
        if (r.budgetMs > 0.0)
            swprintf_s(b, L"Runs at full rate within its GPU budget.\n"
                          L"Details: %.2f ms of GPU time per full run (p90), budget %.2f ms (15 %% of the refresh interval).",
                       r.p90Ms, r.budgetMs);
        break;
    default:
        break;
    }
    std::wstring s = b;
    if (r.convSo != 0u) {                      // the layer's variant / rule (dwm_hook_config.h DwmHookFaldCoreExtra)
        static const wchar_t* kTune[4] = { L"the measured policy", L"cached", L"tuning", L"tuned" };
        wchar_t v[220] = {};
        swprintf_s(v, L"%sDetails: convolution %u sub-offset%s per thread (%s); core rule %S%s.", s.empty() ? L"" : L"\n", r.convSo,
                   r.convSo == 1u ? L"" : L"s", kTune[r.convTune < 4u ? r.convTune : 0u],
                   r.coreOn ? FaldCoreModeName(r.coreMode) : "C", r.coreOn ? L"" : L" (the core off)");
        s += v;
    }
    if (r.twinDrops != 0u) {                   // dwm_hook_config.h DwmHookFaldCoreExtraTwinDrops (saturates at 7)
        wchar_t v[180] = {};
        swprintf_s(v, L"%sDetails: twin displays, %u%s concurrent borrow drop%s of the twin context since the last build.",
                   s.empty() ? L"" : L"\n", r.twinDrops, r.twinDrops >= 7u ? L" or more" : L"", r.twinDrops == 1u ? L"" : L"s");
        s += v;
    }
    return s;
}

void FaldCoreGovPostEvent(int monitorIndex, bool hdr, const FaldCoreGovReport& r) {
    const std::wstring who = ModeName(monitorIndex, hdr);
    wchar_t num[128] = {};
    switch (r.state) {
    case FaldCoreGovState::Capped:   // terse: the numbers (the FALD panel's tooltip explains)
        swprintf_s(num, L": %.2f ms p90 / %.2f ms budget, a full run every %.0f ms", r.p90Ms, r.budgetMs, r.spacingMs);
        notify::PostCondition(notify::Sev::Warning, monitorIndex, L"fald", kFaldRateCapKey,
                              L"FALD rate-capped: GPU over budget", who + num);
        break;
    case FaldCoreGovState::Forced:
        notify::Resolve(monitorIndex, L"fald", kFaldRateCapKey);
        notify::Post(notify::Sev::Info, monitorIndex, L"fald", L"FALD GPU budget forced off", who);
        break;
    case FaldCoreGovState::Running:
        notify::Resolve(monitorIndex, L"fald", kFaldRateCapKey);
        notify::Post(notify::Sev::Info, monitorIndex, L"fald", L"FALD full rate resumed", who);
        break;
    default:
        break;
    }
}

namespace {
std::mutex g_govSeenMutex;
std::map<std::tuple<int, int, bool>, uint32_t> g_govSeen;   // (left, top, hdr) -> the generation last posted
}  // namespace

void FaldCoreGovLayersStopped() {
    notify::Resolve(notify::kAnyMonitor, L"fald", kFaldRateCapKey);
    std::lock_guard<std::mutex> lk(g_govSeenMutex);
    g_govSeen.clear();
}

void FaldCoreGovPollHookEvents() {
    std::lock_guard<std::mutex> seenLock(g_govSeenMutex);
    auto& seen = g_govSeen;
    DwmHookFaldStatus b;
    if (!IsDwmHookActive() || !ReadDwmHookFaldStatus(b)) return;
    std::vector<std::pair<int, HMONITOR>> mons;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        for (size_t i = 0; i < g_gui.monitors.size(); i++) mons.push_back({ (int)i, g_gui.monitors[i] });
    }
    for (const DwmHookFaldCoreStatusEntry& e : b.core) {
        if (!e.used) continue;
        const auto key = std::make_tuple((int)e.left, (int)e.top, e.isHdr != 0u);
        auto it = seen.find(key);
        const bool first = it == seen.end();
        if (!first && it->second == e.generation) continue;
        seen[key] = e.generation;
        FaldCoreGovReport r;
        if (!FromHookBlock(b, e.left, e.top, e.isHdr != 0u, r)) continue;
        if (first && r.state != FaldCoreGovState::Capped) continue;   // the first Running is no news
        int index = -1;
        for (const auto& m : mons) {
            int l = 0, t = 0;
            if (MonitorPosition(m.second, l, t) && l == e.left && t == e.top) { index = m.first; break; }
        }
        FaldCoreGovPostEvent(index, e.isHdr != 0u, r);
    }
}
