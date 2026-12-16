#include "actions/reconcile.h"

#include "actions/notify.h"
#include "analysis.h"
#include "desktoplut_ipc_server.h"
#include "dwm_inject.h"
#include "globals.h"
#include "gui.h"
#include "mhc_fallback.h"
#include "processing.h"
#include "windows_tonemap.h"
#include <iostream>

namespace act {

ReconcileDecision DecideReconcile(const ReconcileInputs& in) {
    if (in.shuttingDown) return ReconcileDecision::None;
    if (in.busy) return ReconcileDecision::Defer;
    if (in.suspended || !in.needed) return in.running ? ReconcileDecision::Stop : ReconcileDecision::None;
    if (!in.running) return ReconcileDecision::Start;
    return in.hookStale ? ReconcileDecision::Restart : ReconcileDecision::None;
}

ReconcileDecision DecideTopologyTick(const TopologyInputs& in) {
    if (in.busy) return ReconcileDecision::Defer;
    if (!in.running) return (!in.suspended && in.needed) ? ReconcileDecision::Start : ReconcileDecision::None;
    if (!in.lutsChanged && !in.hookStale) return ReconcileDecision::None;
    return in.fullscreenExclusive ? ReconcileDecision::Defer : ReconcileDecision::Restart;
}

GammaHotkey DecideGammaHotkey(bool configured, bool configuredDisplayInHdr) {
    if (!configured) return GammaHotkey::NotSetUp;
    return configuredDisplayInHdr ? GammaHotkey::Toggle : GammaHotkey::NoHdrDisplay;
}

AnalysisSwitch DecideAnalysisSwitch(bool want, bool on, bool suspended, bool shuttingDown) {
    if (shuttingDown || want == on) return AnalysisSwitch::Unchanged;
    if (!want) return AnalysisSwitch::Hide;
    return suspended ? AnalysisSwitch::RefusedSuspended : AnalysisSwitch::Show;
}

bool AnalysisNeedsOverlayRestart(bool hookMode, bool overlayRunning, bool monitorsDiffer, bool stillNeeded) {
    return !hookMode && overlayRunning && monitorsDiffer && stillNeeded;
}

WatchdogAction DecideHookWatchdog(bool hookActive, int reinjects, int maxReinjects, bool nothingToInject) {
    if (hookActive) return WatchdogAction::Healthy;
    if (reinjects >= maxReinjects) return WatchdogAction::GiveUp;   // the flap cap wins over standing down
    return nothingToInject ? WatchdogAction::StandDown : WatchdogAction::Reinject;
}

namespace {

const DwmHookMonitorLUT* EntryAt(const std::vector<DwmHookMonitorLUT>& set, int left, int top) {
    for (const DwmHookMonitorLUT& e : set)
        if (e.left == left && e.top == top) return &e;
    return nullptr;
}

// One live position: what the configuration stages there (`want`) against what the hook staged (`had`).
bool PositionStale(const DwmHookMonitorLUT& want, const DwmHookMonitorLUT& had, bool restartInjects) {
    // A staged cube applies to whatever display sits there: one it does not want must go, even if the
    // restart injects nothing again.
    if ((!had.sdrLutPath.empty() && had.sdrLutPath != want.sdrLutPath) ||
        (!had.hdrLutPath.empty() && had.hdrLutPath != want.hdrLutPath))
        return true;
    if (!restartInjects) return false;
    // A file the hook lacks there. A panel file it has that is not wanted is inert (the layer's switch needs
    // the display's own file); tone mapping stages no file.
    auto lacks = [](const std::wstring& w, const std::wstring& h) { return !w.empty() && w != h; };
    return lacks(want.sdrLutPath, had.sdrLutPath) || lacks(want.hdrLutPath, had.hdrLutPath) ||
           lacks(want.sdrFaldPath, had.sdrFaldPath) || lacks(want.hdrFaldPath, had.hdrFaldPath);
}

// HookStaging::hookLacksCompositionPatches for the live state. GUI thread (plain statics).
// The resident hook reported that it attached without its composition patches (DwmHookCompositionPatchState() == 0:
// it had nothing to draw, only per-surface SDR gamma), and a display has something for it to draw now: a staged file
// (a cube, a panel file) or render work that travels in the shared config (tone mapping, a preview or standing MHC
// stage, an in-DWM module). `desired` being non-empty does not say so: it also lists position-only entries for the
// per-surface SDR gamma alone.
// At most two injections in a row are sent back for it. One that still comes up without the patches (a diagnostic
// hook level below 2, a dwmcore whose DirectFlip anchor did not resolve) would otherwise be re-injected for ever,
// a screen blink each time. Counted per injection (DwmHookInjectSerial): a restart that has to wait (busy, an
// exclusive-fullscreen game) is asked for again without using up a try. The count is forgotten when a hook reports
// the patches in, and when hook mode is off; "not reported" (an older DLL, no status yet) concludes nothing and
// forgets nothing.
uint32_t s_patchRestartSerial = 0;
int s_patchRestarts = 0;

bool HookLacksCompositionPatchesForWork(const std::vector<DwmHookMonitorLUT>& desired) {
    const int state = DwmHookCompositionPatchState();
    if (state == 1) {
        s_patchRestarts = 0;
        s_patchRestartSerial = 0;
        return false;
    }
    if (state != 0) return false;
    bool work = false;
    for (const DwmHookMonitorLUT& e : desired) {
        if (!e.sdrLutPath.empty() || !e.hdrLutPath.empty() || !e.sdrFaldPath.empty() || !e.hdrFaldPath.empty()) {
            work = true;
            break;
        }
    }
    if (!work) work = DwmHookPublishedConfigHasRenderWork();
    if (!work) return false;
    const uint32_t serial = DwmHookInjectSerial();
    if (serial != s_patchRestartSerial) {
        if (s_patchRestarts >= 2) return false;   // two fresh injections came up without them: a third would too
        s_patchRestartSerial = serial;
        s_patchRestarts++;
    }
    return true;
}

}  // namespace

bool DecideHookStale(const HookStaging& s) {
    // Idle (no display had hook work when the hook was last due): any hook work now needs it resident.
    if (!s.hookActive) return s.restartInjects && s.hookIdle && !s.desired.empty();
    // Resident, but attached with nothing to draw and so without its composition patches, and there is something to
    // draw now: only a new injection installs them (whatever the staging set says, known or not).
    if (s.restartInjects && s.hookLacksCompositionPatches) return true;
    if (!s.injectedKnown) return false;
    const DwmHookMonitorLUT none;
    for (const DwmHookMonitorLUT& want : s.desired) {   // the displays with hook work (live)
        const DwmHookMonitorLUT* had = EntryAt(s.injected, want.left, want.top);
        if (PositionStale(want, had ? *had : none, s.restartInjects)) return true;
    }
    for (const DisplayPosition& p : s.identified) {     // the others: files staged for a display gone from there
        if (EntryAt(s.desired, p.left, p.top)) continue;
        const DwmHookMonitorLUT* had = EntryAt(s.injected, p.left, p.top);
        if (had && PositionStale(none, *had, s.restartInjects)) return true;
    }
    return false;   // entries at positions no live display has: a display that left (they are right again
                    // if it comes back there)
}

bool HookStale() {
    if (!g_dwmHookMode.load()) {
        s_patchRestarts = 0;          // (HookLacksCompositionPatchesForWork: a new start of hook mode counts afresh)
        s_patchRestartSerial = 0;
        return false;
    }
    if (!g_gui.isRunning) return false;
    HookStaging s;
    s.desired = DesiredDwmHookStagingSet();
    s.hookActive = IsDwmHookActive();
    s.hookIdle = DwmHookIdle();
    s.restartInjects = LiveLayersNeeded();   // a start runs exactly then, and injects `desired`
    s.injected = DwmHookInjectedSet(&s.injectedKnown);
    s.hookLacksCompositionPatches = s.hookActive && s.restartInjects && HookLacksCompositionPatchesForWork(s.desired);
    for (size_t i = 0; i < g_gui.monitors.size() && i < g_gui.monitorSettings.size(); i++) {
        if (g_gui.monitorSettings[i].identity.empty()) continue;   // unknown: may be the display the files are for
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfo(g_gui.monitors[i], &mi)) s.identified.push_back({ mi.rcMonitor.left, mi.rcMonitor.top });
    }
    return DecideHookStale(s);
}

bool LiveLayersBusy() {
    return IsProcessingTransitionActive() || g_monitorSettingsPins > 0 || g_mhcEditDialogOpen.load() ||
           IsCalibrationOrLiveEditActive();
}

ReconcileDecision ReconcileLiveLayers(const char* why) {
    if (!g_gui.hwndMain) return ReconcileDecision::None;
    // The engine, a suspend or a FALD switch moved: a display whose calibration the DWM hook applies follows.
    if (MhcFallbackEngaged()) RequestMhcFallback();
    ReconcileInputs in;
    in.shuttingDown = g_appShuttingDown.load();
    in.suspended = g_userStopped;
    in.busy = LiveLayersBusy();
    in.running = g_gui.isRunning.load();
    // Desktop gamma counts by its persisted setting (LiveLayersNeeded): its hotkey toggles the in-memory flag, and
    // the running pipeline hosts the whitelist that switches it per app. Analysis counts while it is on.
    in.needed = LiveLayersNeeded();
    in.hookStale = !in.busy && in.running && in.needed && HookStale();
    const char* reason = why ? why : "";
    const ReconcileDecision decision = DecideReconcile(in);
    switch (decision) {
    case ReconcileDecision::Start:
        std::cout << "[Live layers] start (" << reason << ")" << std::endl;
        StartProcessing();
        break;
    case ReconcileDecision::Stop:
        std::cout << "[Live layers] stop (" << reason << ")" << std::endl;
        StopProcessing();
        break;
    case ReconcileDecision::Restart:
        std::cout << "[Live layers] restart: the resident DWM hook does not match what the displays need (staged files, "
                     "or composition patches it attached without) (" << reason << ")" << std::endl;
        RestartLiveLayers();
        break;
    case ReconcileDecision::Defer:
        SetTimer(g_gui.hwndMain, RECONCILE_TIMER_ID, RECONCILE_RETRY_MS, nullptr);
        break;
    case ReconcileDecision::None:
        break;
    }
    return decision;
}

void SetLiveLayersSuspended(bool suspended) {
    if (g_userStopped == suspended) {
        // Already suspended, yet something started the pipeline (a routing swap, a preview): Stop still stops.
        if (suspended && g_gui.isRunning && !IsCalibrationOrLiveEditActive()) StopProcessing();
        return;
    }
    if (suspended && IsCalibrationOrLiveEditActive()) {
        notify::Post(notify::Sev::Warning, -1, L"live", L"Calibration in progress: live layers stay on");
        GuiNotifySettingsChanged(-1);   // the interface shows the state it keeps
        return;
    }
    g_userStopped = suspended;
    notify::Post(notify::Sev::Info, -1, L"live", suspended ? L"Live layers suspended" : L"Live layers resumed");
    if (suspended) {
        // The readout measures through the live layers: it goes off with them (and stays off on resume).
        if (g_analysisEnabled.load()) HideAnalysisOverlay();
        KillTimer(g_gui.hwndMain, RECONCILE_TIMER_ID);
        StopProcessing();
    } else {
        ReconcileLiveLayers("resume");
    }
    ReconcileWindowsToneMap(suspended ? "suspend" : "resume", false);   // Auto: nothing tone maps while suspended
    GuiNotifySettingsChanged(-1);
}

bool LiveLayersSuspended() { return g_userStopped; }

void ResumeLiveLayersForPipe() {
    if (!g_userStopped) return;
    g_userStopped = false;
    notify::Post(notify::Sev::Info, -1, L"live", L"Live layers resumed by DLC");
    RequestWindowsToneMap(false);
    GuiNotifySettingsChanged(-1);
}

}  // namespace act
