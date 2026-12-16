#pragma once
// What the interface renders from: a copy of the shared state taken once per frame under the same
// mutex every other reader uses, so no frame holds a reference into g_gui.monitorSettings (a
// display change or the pipe may rebuild it between frames). GUI thread only.

#include "ui_model.h"
#include "dlc/dlc_join.h"
#include "dlc/dlc_live.h"
#include "actions/notify.h"
#include "../shared/fald_starfield.h"   // FaldStarPanelFacts
#include "fald_core_status.h"
#include "refresh_trim.h"
#include "dwm_hook_build.h"
#include "dwm_inject.h"   // Cp4LiveState
#include "gui.h"   // HookRoutingView
#include <windows.h>
#include <memory>
#include <string>
#include <vector>

namespace ui {

struct DisplayRow {
    int liveIndex = -1;          // index into g_gui.monitorSettings / g_gui.monitors; -1 = parked
    HMONITOR hmon = nullptr;
    MonitorSettings settings;    // copy
    std::wstring name;           // friendly name (identity, else the DisplayConfig name)
    Mode mode = Mode::Unknown;   // from the mode cache
    float reportedPeakNits = 0;  // the peak Windows reports to apps now (DXGI MaxLuminance) while in HDR; 0 = unknown
    float edidPeakNits = 0;      // the HDR peak the display's EDID declares (the panel's, without our profile); 0 = unknown
    bool primary = false;
    int widthPx = 0, heightPx = 0;
    // DLC records (empty match when there is no DLC folder or nothing names this display).
    dlc::LiveDisplay dlcLive;
    dlc::DisplayMatch dlcMatch;
    dlc::ModeRecord dlcRecord[2];   // 0 SDR, 1 HDR
    bool reminderDue = false;       // for the mode the display is in
    bool dlcRun = false;            // the DLC run (Snapshot::run) measures this display
    FaldCoreGovReport coreGov[2];   // the core layer's rate-cap governor's status, likewise (src/fald_core_status.h)
    // Why FALD refuses to run, per mode ([0] SDR, [1] HDR; DwmHookFaldRefusal, 0 = none), only while that mode has a
    // panel file and the layer is switched on: the host's own check of the file first (FaldPanelFileRefusal: missing,
    // unusable / wrong mode, lattice does not fit this display), else the render path's report (coreGov[].refusal) for
    // the mode the display is in. faldRefusalWhy = the host check's one line (empty for a render-path refusal).
    uint32_t faldRefusal[2] = { 0, 0 };
    std::wstring faldRefusalWhy[2];
    bool faldPedColourInFile[2] = { false, false };   // the mode's panel file carries a pedestal colour (FLD2+; FLD1 = no)
    // What the mode's panel file holds (FaldPanelFileSummary, from the same cached load as the refusal check; empty =
    // no file, a file that does not parse, or one on a drive the GUI thread does not poll), whether the layer is on or not.
    std::wstring faldFileSummary[2];
    // What the starfield's AUTO tuning reads of the mode's panel file ([0] SDR, [1] HDR), from the same cached check.
    // Invalid where the summary is empty: the inspector then shows the numbers AUTO falls back to.
    FaldStarPanelFacts faldStarFacts[2];
    RefreshTrimStatus refreshTrim;  // the refresh-rate trim (HDR) as of its last reconcile (monitor -1: none yet)
};

struct Snapshot {
    std::vector<DisplayRow> live;
    std::vector<DisplayRow> parked;
    bool running = false;
    bool suspended = false;   // the user's Suspend (act::LiveLayersSuspended)
    bool calibrating = false; // a DLC calibration session or live edit is open (IsCalibrationOrLiveEditActive)
    std::shared_ptr<const dlc::Data> dlc;   // the latest DLC scan (never null)
    std::shared_ptr<const dlc::Live> run;   // DLC's run in progress, or the last one (never null)
    bool hookMode = false;
    bool hookActive = false;
    bool hookIdle = false;    // hook mode, running: no hook resident because no display has hook work (DwmHookIdle)
    bool hookSelectiveIFlip = false;
    bool hookBt2390Chroma = false;
    bool hookAcmWideResidual = false;
    bool hookSdrGamma22 = false;       // [General] DwmHookSdrGamma22 setting
    bool hookSdrGammaLive = false;     // Cp4SuppressesGammaWhitelist() (hook mode + switch on + not passive)
    bool hookSdrGammaPaused = false;   // g_sdrGammaHotkeyPaused (live A/B pause via hotkey or UI)
    bool hookSdrGammaAcmGuard = false; // IsCp4AcmGuardActive() (mixed HDR + ACM SDR guard active)
    Cp4LiveState hookSdrGammaState = Cp4LiveState::Off;
    bool analysis = false;    // the analysis readout is on (g_analysisEnabled)
    DwmHookBuildStatus hookBuild;  // was the hook verified against this Windows' dwmcore.dll (dwm_hook_build.h)
    HookRoutingView routing;       // identical twin displays and how the hook routes them (gui.h; empty = no twins)
    std::wstring lastStatus;      // the footer's line: notify::PickHeadline (a standing, unseen warning / error, else
    notify::Sev lastStatusSev = notify::Sev::Info;   //   the newest status line)
    SYSTEMTIME lastStatusTime = {};                   // its local time (the footer shows it before a warning)
};

// Fills `out` from the live state. Cheap (a few KB copied per display); call once per frame.
void TakeSnapshot(Snapshot& out);

// Re-queries every live display's colour mode (fresh DXGI factory + DisplayConfig, ~2-20 ms in all).
// Call when the interface is shown and after display / colour-mode changes — never per frame.
void RefreshModeCache();

// Re-reads only the peak each display reports (one fresh DXGI factory, no DisplayConfig): what the tone map
// inspector's WINDOWS TONE MAP reading changes without any display-change message (a profile variant swap, the
// DisplayConfig override). Cheap enough to poll while that reading is on screen. True when a reading changed.
bool RefreshReportedPeaks();

// Whether the engine that draws tone mapping and the 3D LUT is up: in hook mode the injected hook (it stays resident
// while a dead overlay thread waits for its auto-restart, and a Stop or Suspend ejects it), else the overlay.
inline bool CubeEngineUp(const Snapshot& s) { return s.hookMode ? s.hookActive : s.running; }

// Whether a connected display's configured 3D LUT for one mode is off the screen: suspended live layers (both
// modes), or the engine down on the mode the display is in. The other mode shows what would run there, and an
// unknown mode faults nothing, as the pipeline's lights do (BuildPixelPath). The MEASURED panel and the DLC record
// read against it.
inline bool CubeOffScreen(const Snapshot& s, const DisplayRow& r, bool hdr) {
    if (r.liveIndex < 0) return false;
    if (s.suspended) return true;
    return r.mode != Mode::Unknown && PipelineIsHdr(r.mode) == hdr && !CubeEngineUp(s);
}

}  // namespace ui
