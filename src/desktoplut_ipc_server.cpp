// DesktopLUT - desktoplut_ipc_server.cpp
// See desktoplut_ipc_server.h for the security model.

#include "desktoplut_ipc_server.h"
#include "refresh_trim.h"

#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "types.h"
#include "globals.h"
#include "calib_snapshot.h"
#include "gui_mhc.h"
#include "mhc_preview.h"
#include "mhc.h"
#include "mhc_store.h"
#include "mhc_fallback.h"
#include "fald.h"
#include "fald_core_status.h"   // the core layer's rate-cap governor's report (state.get)
#include "hw_lut_sink.h"        // ResetAllActiveHwLutSinks on calibration.exit
#include "dwm_diagnostics.h"    // Mixed-Hz / HAGS / Compositor Clock advisor (state.get)
#include "../shared/fald_core_mode.h"   // the always-on core's mode name (state.get)
#include "displayconfig.h"
#include "ipc_json.h"
#include "ipc_grayscale.h"
#include "ipc_client_check.h"
#include "ipc_validate.h"
#include "lut.h"
#include "settings.h"
#include "processing.h"
#include "gui.h"
#include "actions/actions.h"            // the starfield's STAR TUNING (runtime.fald_starfield, state.get)
#include "actions/notify.h"
#include "actions/reconcile.h"
#include "actions/gs_live.h"
#include "actions/mhc_edit.h"
#include "dwm_inject.h"
#include "dwm_etw_monitor.h"
#include "dwm_hook_build.h"
#include "dwmcore_scan.h"
#include "windows_tonemap.h"

#pragma comment(lib, "Advapi32.lib")

namespace {

const wchar_t* const kPipeName = L"\\\\.\\pipe\\DesktopLUT.Calibration";
// The name the server is created under: kPipeName in the app; the tests serve their own
// (SetCalibrationPipeNameForTesting). Written only while no server thread exists, so the thread
// reads it unlocked.
std::wstring g_pipeName = kPipeName;
constexpr size_t kMaxRequestBytes = 256 * 1024;  // DoS guard
constexpr DWORD kGuiTimeoutMs = 60000;           // MHC install can be slow
// The calibration wire-contract version this server speaks, reported in state.get (fable
// audit Phase 9, T1). DLC checks it at preflight (desktoplut_client.CONTRACT_VERSION) so a
// mismatch reads "update DLC/DesktopLUT" instead of "unknown method" mid-run. A client that
// sees no field at all is talking to a pre-versioning build and assumes 1, so this must stay
// in lockstep with DLC's constant. Bump ONLY for a change a tolerant client cannot absorb;
// additive fields never require a bump.
constexpr int kCalibrationContractVersion = 1;

// ===========================================================================
// UTF-8 <-> wide
// ===========================================================================
std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(len, L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), out.data(), len) <= 0) return {};
    return out;
}

// ===========================================================================
// JSON (src/ipc_json.h: bounded depth / value count, strict numbers)
// ===========================================================================
using namespace ipc_json;

// Luminance for the wire: Windows' SDR white steps are 0.08 nit, so 2 decimals are exact (no float tail).
static double RoundNits(float v) { return std::round((double)v * 100.0) / 100.0; }

std::string OkResponse(const JsonValue& result) {
    JsonValue env = JObj();
    env.set("ok", JBool(true));
    env.set("result", result);
    std::string out;
    Serialize(env, out);
    return out;
}
std::string ErrResponse(const std::string& error) {
    JsonValue env = JObj();
    env.set("ok", JBool(false));
    env.set("error", JStr(error));
    std::string out;
    Serialize(env, out);
    return out;
}

std::vector<float> ReadFloatArray(const JsonValue* v) {
    std::vector<float> out;
    if (v && v->type == JsonValue::Arr)
        for (const auto& e : v->arr)
            if (e.type == JsonValue::Num) out.push_back((float)e.num);
    return out;
}

// ===========================================================================
// Calibration-mode bookkeeping (module-local; own mutex)
// ===========================================================================
struct CalibState {
    bool active = false;
    int monitor = -1;
    std::wstring mode;  // L"SDR" / L"HDR"
    std::wstring dummyIcc;
    std::wstring reason;
    bool correctionsReset = false;
    // Pre-session settings per DISPLAY (identity-keyed, with the set of modes entered). The
    // first capture of a display wins for the whole session; only calibration.exit drops them.
    // See calib_snapshot.h (fable audit Phase 9 T2 + the 2026-09-27 stale-snapshot bug).
    CalibSnapshotStore snapshots;
    // Global flags captured on first enter of a session so exit(restore_snapshot=true) puts them back.
    bool hasGlobalSnapshot = false;
    bool savedUserStopped = false;
    bool savedUserDesktopGamma = false;
};
std::mutex g_calibMutex;
CalibState g_calib;

// Marshaling envelope: pipe thread -> GUI thread. Heap-owned and shared, looked up by id:
// the pipe thread waits at most kGuiTimeoutMs, but a handler already running on the GUI
// thread keeps running after that and must write into memory it co-owns — never into the
// pipe thread's (by then unwound) stack. WM_CALIB_CMD carries only the id, so a stale or
// forged message finds nothing to run. The message is POSTED and the pipe thread waits on
// {doneEvent, g_stopEvent}: a disarm (StopCalibrationIpcServer, on the GUI thread) then ends the
// wait at once and un-registers the call, so the queued message runs nothing — a SendMessage
// could not be abandoned that way and would execute the command after the human disarmed.
struct CalibGuiCall {
    std::string method;
    JsonValue params;
    std::shared_ptr<void> clientToken;   // optional impersonation token from pipe client (e.g. runtime.fald_dump)
    JsonValue result = JObj();
    std::string error;
    std::atomic<bool> done{false};   // release-stored by the GUI thread after result/error
    HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // set after `done`
    CalibGuiCall() = default;
    CalibGuiCall(const CalibGuiCall&) = delete;
    CalibGuiCall& operator=(const CalibGuiCall&) = delete;
    ~CalibGuiCall() { if (doneEvent) CloseHandle(doneEvent); }
};

std::shared_ptr<void> DuplicatePipeClientToken(HANDLE pipe) {
    if (!pipe) return nullptr;
    if (!ImpersonateNamedPipeClient(pipe)) return nullptr;
    HANDLE tok = nullptr;
    HANDLE dup = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_DUPLICATE | TOKEN_IMPERSONATE | TOKEN_QUERY, TRUE, &tok)) {
        DuplicateTokenEx(tok, TOKEN_IMPERSONATE | TOKEN_QUERY, nullptr, SecurityImpersonation, TokenImpersonation, &dup);
        CloseHandle(tok);
    }
    RevertToSelf();
    if (!dup) return nullptr;
    return std::shared_ptr<void>(dup, [](void* h) { if (h) CloseHandle(static_cast<HANDLE>(h)); });
}
// Set by StopCalibrationIpcServer: ends every pipe wait and every pending GUI-call wait.
// Manual reset; process lifetime (never closed — the server thread may outlive a Stop).
HANDLE g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
// The connection whose request the server thread is dispatching (null elsewhere, e.g. in tests that
// call Dispatch directly): mutating verbs log the client's PID and image path (T2.2).
thread_local HANDLE t_clientPipe = nullptr;
std::mutex g_guiCallsMutex;
std::map<uint64_t, std::shared_ptr<CalibGuiCall>> g_guiCalls;   // under g_guiCallsMutex
uint64_t g_nextGuiCallId = 1;                                    // under g_guiCallsMutex

// ---- shared helpers --------------------------------------------------------
bool ParseMonitorMode(const JsonValue& p, int& mon, bool& isHDR, std::string& error) {
    if (!p.has("monitor")) { error = "missing parameter: monitor"; return false; }
    if (!p.tryGetInt("monitor", mon)) { error = "invalid parameter: monitor (expected integer)"; return false; }
    std::string mode = p.getStr("mode");
    if (mode != "SDR" && mode != "HDR") { error = "mode must be SDR or HDR"; return false; }
    isHDR = (mode == "HDR");
    std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
    if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return false; }
    return true;
}

std::string MonitorModeKey(int mon, bool isHDR) {
    return std::to_string(mon) + (isHDR ? ":HDR" : ":SDR");
}

// ===========================================================================
// Correction-grayscale live preview (mhc.grayscale_live_*)
// ===========================================================================
// Drives DesktopLUT's main-GUI correction-grayscale editor (the "Edit Points"
// live-edit) over the pipe so DLC can automate the end-of-run grayscale touch-up:
// engage a preview of MHCSettings::correctionGrayscale on top of the existing
// MHC + 3D-LUT stack (measurable by the meter), nudge it per patch, then bake it
// into the ICC ("OK") or revert ("Cancel"). It edits ONLY correctionGrayscale —
// never the matrix, baseGrayscale, primaries/white, or the 3D LUT — and is
// one-toggle revertible to the vanilla core ICM. This mirrors the interface's live edit
// (actions/gs_live), just split across begin/set/commit/cancel calls so
// a tiny per-(monitor,mode) record carries the preview session and the pre-begin
// correction across the calls. Guarded by g_monitorSettingsMutex.
// The preview is exact to the bake (mhc_preview.h): scanout runs an identity profile while
// the overlay applies the very profile the commit installs, curve included.
struct GsLiveState {
    bool active = false;
    bool startedForPreview = false;        // this preview started full processing
    bool startedOverlayForPreview = false; // this preview started the DWM-hook overlay
    GrayscaleSettings savedCorrectionGs;   // pre-begin correctionGrayscale, for cancel/abort restore
    MhcPreviewSession preview;             // the overlay applies the profile the commit installs
};
std::map<std::pair<int, bool>, GsLiveState> g_gsLive;  // keyed by (monitor, isHDR)

// Undoes the begin's processing start (a failed begin, or the teardown).
void StopGsLiveProcessing(bool startedForPreview, bool startedOverlayForPreview) {
    if (startedForPreview) StopProcessing();
    if (startedOverlayForPreview) {
        g_mhcEditDialogOpen.store(false);   // what kept the hook-mode overlay awake
        DwmHookReevaluateOverlay();
    }
}

// Tear down an active grayscale live preview. bake=true regenerates the MHC ICC
// with the previewed correctionGrayscale baked in (commit / "OK"); bake=false
// restores correctionGrayscale to its pre-begin value first, so the regen reverts
// to the vanilla core (cancel / abort). The overlay stops applying the profile, the
// regen associates the real one, and only then is the identity scanout profile dropped
// (never a frame with nothing associated). Must be called WITHOUT
// g_monitorSettingsMutex held (RegenerateMhcIfActive locks it internally).
// Returns false when the profile could not be rebuilt (the edit is in the settings, not on screen).
bool FinishGsLive(int mon, bool isHDR, const GsLiveState& st, bool bake) {
    if (!bake) {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon >= 0 && mon < (int)g_gui.monitorSettings.size()) {
            MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC
                                   : g_gui.monitorSettings[mon].sdrMHC;
            m.correctionGrayscale = st.savedCorrectionGs;
        }
    }
    MhcPreviewSession preview = st.preview;
    StopMhcPreviewDraw(preview);
    g_mhcEditDialogOpen.store(false);  // re-arm MHC profile monitoring (suppressed during preview)
    // Bake the (restored or final) correctionGrayscale into the ICC (the full permutation).
    // No-op if MHC isn't active (no profileName).
    const bool rebuilt = RegenerateMhcIfActive(mon, isHDR) != MhcRegenResult::Failed;
    if (!rebuilt) RestoreMhcScanout(preview);
    EndMhcPreview(preview);
    UpdateMhcFlagsLive(mon);
    StopGsLiveProcessing(st.startedForPreview, st.startedOverlayForPreview);
    if (!isHDR && MhcFallbackEngaged()) ReconcileMhcFallback("grayscale live finish");
    SaveSettings();
    // Desktop gamma waited for the live edit: catch up with the SDR white level (debounced re-check).
    if (g_gui.hwndMain) SetTimer(g_gui.hwndMain, SDR_WHITE_CHECK_TIMER_ID, SDR_WHITE_CHECK_DEBOUNCE_MS, nullptr);
    return rebuilt;
}

// Abort any active grayscale live preview (e.g. the client died between begin and
// commit, leaving the identity scanout + the overlay's copy of the profile). Reverts to vanilla.
// Called from calibration.exit / corrections.disable_all. Snapshots + clears g_gsLive
// under the lock, then runs teardown OUTSIDE it (FinishGsLive locks internally).
void CleanupActiveGsLive() {
    std::vector<std::pair<std::pair<int, bool>, GsLiveState>> pending;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        for (auto& kv : g_gsLive)
            if (kv.second.active) pending.push_back(kv);
        g_gsLive.clear();
    }
    for (auto& kv : pending)
        FinishGsLive(kv.first.first, kv.first.second, kv.second, /*bake=*/false);
}

bool AnyCorrectionActive() {
    std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
    for (const auto& s : g_gui.monitorSettings) {
        if (!s.sdrPath.empty() || !s.hdrPath.empty() ||
            s.sdrMHC.enabled || s.hdrMHC.enabled ||
            s.sdrColorCorrection.primariesEnabled || s.sdrColorCorrection.grayscale.enabled ||
            s.hdrColorCorrection.primariesEnabled || s.hdrColorCorrection.grayscale.enabled ||
            s.hdrColorCorrection.tonemap.enabled || s.hdrColorCorrection.fald.enabled ||
            s.sdrColorCorrection.fald.enabled)
            return true;
    }
    return false;
}

// Restart the overlay/hook processing so cleared/loaded LUTs and shader flags
// take effect, mirroring what the GUI's Apply path does.
void ReapplyProcessing() {
    StopProcessing();
    FaldTrace("ReapplyProcessing: AnyCorrectionActive?");
    // LiveLayersNeeded too: desktop gamma configured (even toggled off by its hotkey, even with no MHC profile
    // enabled) keeps the pipeline that hosts its hotkey.
    if (AnyCorrectionActive() || LiveLayersNeeded()) {
        act::ResumeLiveLayersForPipe();   // a user Suspend gives way to what DLC applies, visibly
        FaldTrace("ReapplyProcessing: StartProcessing");
        StartProcessing();
    }
    FaldTrace("ReapplyProcessing: end");
}

// Validates a grayscale payload and, only if it is entirely valid, stores it into `gs` (point count,
// points, per-channel gains, enabled = true). Rules: src/ipc_grayscale.h. False + error otherwise,
// with `gs` untouched — a malformed payload used to bake a square-root curve and report ok:true.
bool ApplyGrayscalePayload(GrayscaleSettings& gs, const JsonValue& p, bool isHDR, std::string& error) {
    return ipc_grayscale::GrayscaleFromPayload(p, isHDR, gs.pointCount, gs, error);
}

// ===========================================================================
// DWM hook twin-panel routing (25H2 first-present order-match)
// ===========================================================================
// WIRE CONTRACT (consumed by DLC's hook-routing self-check). On 25H2 the hook DLL cannot
// read a monitor position from a DWM overlay context; two identical panels are assigned by
// first-present ORDER, re-rolled on every injection (2026-09-03: a whole 3dlut-only run
// measured the wrong panel). The DLL now persists its assignment per dwm.exe lifetime; this
// reports it and lets a client swap / confirm / clear it.
//   hook: { active, needs_check, routing?: { session, stale, confirmed, entries: [
//           { ctx, left, top, method: unique|bpc|scan|pinned|order|legacy|provisional|replaced|beacon,
//             monitor|null } ] } }
// `beacon` = identified positively by the host's identity beacon (a colour the DLL read from
// the context's back-buffer corner): unambiguous, so it never sets needs_check. The host runs a
// beacon session after every injection; hook.set_routing {action:"identify"} runs one on demand.
// needs_check = an entry was assigned by order (or is a pin of one), or replaced a context DWM
// destroyed (`replaced`: inferred from which twin kept presenting), and no client confirmed it
// through a meter; or an entry is still `provisional` (a replacement guess the DLL has not yet
// settled — always unverified); or the recorded dwm.exe is gone. No routing file yet => no
// `routing` key (the client treats that as unknown).
JsonValue BuildHookStateJson() {
    JsonValue hook = JObj();
    hook.set("active", JBool(IsDwmHookActive()));
    DwmHookRouting r = ReadDwmHookRouting();
    bool needsCheck = false;
    if (r.present) {
        JsonValue routing = JObj();
        routing.set("session", JStr(r.session));
        routing.set("stale", JBool(r.stale));
        routing.set("confirmed", JBool(r.confirmed));
        // Monitor index by desktop origin — the same lookup UpdateDwmHookSharedConfig uses.
        std::vector<std::pair<int, int>> origins;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            for (size_t mi = 0; mi < g_gui.monitors.size(); ++mi) {
                MONITORINFO info = { sizeof(info) };
                if (GetMonitorInfo(g_gui.monitors[mi], &info))
                    origins.emplace_back((int)info.rcMonitor.left, (int)info.rcMonitor.top);
                else
                    origins.emplace_back(INT_MIN, INT_MIN);
            }
        }
        JsonValue entries = JArr();
        for (const auto& e : r.entries) {
            JsonValue j = JObj();
            j.set("ctx", JStr("0x" + e.ctx));
            j.set("left", JNum(e.left));
            j.set("top", JNum(e.top));
            j.set("method", JStr(e.method));
            int idx = -1;
            for (size_t i = 0; i < origins.size(); ++i)
                if (origins[i].first == e.left && origins[i].second == e.top) { idx = (int)i; break; }
            j.set("monitor", idx >= 0 ? JNum(idx) : JsonValue());
            entries.arr.push_back(j);
            if ((e.method == "order" || e.method == "pinned" || e.method == "replaced") && !r.confirmed) needsCheck = true;
            if (e.method == "provisional") needsCheck = true;
        }
        if (r.stale) needsCheck = true;
        routing.set("entries", entries);
        hook.set("routing", routing);
    }
    hook.set("needs_check", JBool(needsCheck));
    // dwmcore: { version: "10.0.26100.9168"|null, verified_up_to: str|null, tested: bool|null,
    //            verdict: "verified"|"newer"|"no_baseline"|"unknown" } — whether this release's hook was verified
    // against the running Windows' compositor (dwm_hook_build.h). tested true = at or below a verified version, false =
    // newer than the newest verified one (the UI notice), null = no verified version recorded for its pattern set, or
    // the version unreadable. The hook runs in every case.
    {
        const DwmHookBuildStatus& b = DwmHookBuildCheck();
        JsonValue core = JObj();
        core.set("version", b.running.valid ? JStr(WideToUtf8(FormatDwmcoreVersion(b.running))) : JsonValue());
        core.set("verified_up_to", b.verified.valid ? JStr(WideToUtf8(FormatDwmcoreVersion(b.verified))) : JsonValue());
        core.set("tested", b.verdict == DwmcoreVerdict::Verified ? JBool(true)
                         : b.verdict == DwmcoreVerdict::Newer ? JBool(false) : JsonValue());
        core.set("verdict", JStr(DwmcoreVerdictName(b.verdict)));
        // preflight: { ran, ok, missing: [pattern names] } — the host's scan of the on-disk dwmcore for the anchor
        // patterns of the path the DLL will take (dwmcore_scan.h). ok false = DesktopLUT does not inject (the
        // overlay takes over); ran false = the file could not be read (the DLL decides, as before).
        const DwmHookPreflight& pf = DwmHookPreflightCheck();
        JsonValue pre = JObj();
        pre.set("ran", JBool(pf.ran));
        pre.set("ok", JBool(pf.ok));
        JsonValue missing = JArr();
        for (DwmPattern m : pf.missing) missing.arr.push_back(JStr(DwmPatternName(m)));
        pre.set("missing", missing);
        core.set("preflight", pre);
        hook.set("dwmcore", core);
    }
    // FALD panel files of the hook, per display and mode (dwm_inject.h DwmHookFaldPanels): what it HOLDS (its verdicts
    // say so; held_gen 0 = staged at injection) apart from what was SENT last. A client that switches panel files (a
    // blind A/B) waits until sent_gen is the hook_gen runtime.set_fald_params returned and status is "applied".
    //   fald_panels: [{ left, top, mode:"HDR"|"SDR", held_path, held_gen, sent_path, sent_gen, want_path,
    //                   status: staged (nothing sent since the injection) | delivered (sent, no answer yet) | ingested
    //                           (held; the layer takes it at its next run in that mode) | applied | refused |
    //                           build_failed | no_ack (the last three: the hook keeps held_path; the host re-injects
    //                           once per failed file) }]
    JsonValue panels = JArr();
    for (const DwmHookFaldPanelState& p : DwmHookFaldPanels()) {
        JsonValue j = JObj();
        j.set("left", JNum(p.left));
        j.set("top", JNum(p.top));
        j.set("mode", JStr(p.hdr ? "HDR" : "SDR"));
        j.set("held_path", JStr(WideToUtf8(p.heldPath)));
        j.set("held_gen", JNum((double)p.heldGen));
        j.set("sent_path", JStr(WideToUtf8(p.sentPath)));
        j.set("sent_gen", JNum((double)p.sentGen));
        j.set("want_path", JStr(WideToUtf8(p.wantPath)));
        j.set("status", JStr(p.status));
        panels.arr.push_back(j);
    }
    hook.set("fald_panels", panels);
    // Host-side CP4 live state machine (available even before the hook writes its first telemetry block).
    hook.set("sdr_gamma_host_state", JStr(Cp4LiveStateName(Cp4LiveStateNow())));
    // Positive per-monitor telemetry from DwmHook.dll (DwmHookTelemetryBlock) + opt-in ETW summary.
    {
        const DwmEtwSnapshot etw = SnapshotDwmEtwStats();
        const uint32_t nowMs = GetTickCount();
        const bool hookLive = IsDwmHookActive();
        auto presentModeName = [](DwmPresentMode m) -> const char* {
            switch (m) {
            case DwmPresentMode::Composed:          return "composed";
            case DwmPresentMode::IndependentFlip:   return "independent_flip";
            case DwmPresentMode::MpoDirect:         return "mpo_direct";
            case DwmPresentMode::HardwareProtected: return "hardware_protected";
            default:                                return "unknown";
            }
        };
        DwmHookTelemetryBlock tb = {};
        std::vector<std::pair<int, int>> bypassPositions;
        if (ReadDwmHookTelemetry(tb)) {
            JsonValue tObj = JObj();
            tObj.set("dwm_pid", JNum((double)tb.dwmPid));
            // sdrGammaHookArmed is a DWM_HOOK_SDR_GAMMA_FLAG_* bitmask since CP4 (an older DLL wrote 0 / 1): "armed"
            // stays the CreatePixelShader detour bit; the mask and the live-eviction status are additive fields.
            tObj.set("sdr_gamma_hook_armed", JBool((tb.sdrGammaHookArmed & DWM_HOOK_SDR_GAMMA_FLAG_ARMED) != 0u));
            tObj.set("sdr_gamma_splice_count", JNum((double)tb.sdrGammaSpliceCount));
            tObj.set("sdr_gamma_spliced_this_dwm", JBool(IsDwmSdrGammaSplicedForCurrentDwm()));
            tObj.set("sdr_gamma_armed_flags", JNum((double)tb.sdrGammaHookArmed));
            {
                // The DLL's own account of its live eviction (DwmHookSdrGammaStatus, the telemetry block's V2 tail);
                // absent (and live_capable false) when the DLL wrote none: an older DLL, or none attached.
                DwmHookSdrGammaStatus gs = {};
                const bool haveStatus = ReadDwmHookSdrGammaStatus(gs);
                tObj.set("sdr_gamma_live_capable", JBool(haveStatus && gs.capability >= 2u));
                if (haveStatus) {
                    JsonValue g = JObj();
                    g.set("capability", JNum((double)gs.capability));
                    g.set("latched", JNum((double)gs.latched));
                    g.set("acm_guarded", JNum((double)gs.acmGuarded));
                    g.set("serial", JNum((double)gs.serial));
                    g.set("last_result", JNum((double)gs.lastResult));
                    g.set("devices", JNum((double)gs.devices));
                    g.set("ps_total", JNum((double)gs.psTotal));
                    g.set("boost_class", JNum((double)gs.boostClass));
                    g.set("spliced", JNum((double)gs.spliced));
                    g.set("stock", JNum((double)gs.stock));
                    g.set("untagged", JNum((double)gs.untagged));
                    g.set("evicted", JNum((double)gs.evicted));
                    g.set("rewrite_failures", JNum((double)gs.rewriteFailures));
                    g.set("sweep_us", JNum((double)gs.sweepUs));
                    tObj.set("sdr_gamma_status", g);
                }
            }
            // Where the host's live switch stands: off | arming | engaging | active | disengaging | restoring | stranded.
            tObj.set("sdr_gamma_host_state", JStr(Cp4LiveStateName(Cp4LiveStateNow())));
            JsonValue slots = JArr();
            uint32_t n = tb.activeSlots <= MAX_DWM_HOOK_MONITORS ? tb.activeSlots : MAX_DWM_HOOK_MONITORS;
            for (uint32_t i = 0; i < n; i++) {
                const auto& s = tb.slots[i];
                const EtwSourceFlipStats* matchedEtw = nullptr;
                for (const auto& es : etw.sources) {
                    if (es.vidPnSourceId == s.vidPnSourceId) { matchedEtw = &es; break; }
                }
                const bool monHasWork = ((s.bypassFlags & DWM_HOOK_BYPASS_NO_WORK) == 0);
                const DwmBypassVerdict verdict = ClassifyDwmBypass(
                    matchedEtw, &s, /*hookPresentsDelta=*/0u, monHasWork, hookLive, nowMs, 1500u);
                if (verdict.bypassSuspected)
                    bypassPositions.emplace_back(s.left, s.top);
                JsonValue sj = JObj();
                sj.set("left", JNum(s.left));
                sj.set("top", JNum(s.top));
                sj.set("adapter_luid_low", JNum((double)s.adapterLuidLow));
                sj.set("adapter_luid_high", JNum((double)s.adapterLuidHigh));
                sj.set("vidpn_source_id", JNum((double)s.vidPnSourceId));
                sj.set("vidpn_target_id", JNum((double)s.vidPnTargetId));
                sj.set("dxgi_format", JNum((double)s.dxgiFormat));
                sj.set("color_mode", JNum((double)s.colorMode));
                sj.set("routing_method", JNum((double)s.routingMethod));
                sj.set("bypass_flags", JNum((double)s.bypassFlags));
                sj.set("present_count", JNum((double)s.presentCount));
                sj.set("lut_drawn_count", JNum((double)s.lutDrawnCount));
                sj.set("fald_drawn_count", JNum((double)s.faldDrawnCount));
                sj.set("last_tick_ms", JNum((double)s.lastTickMs));
                sj.set("applied_lut_gen_sdr", JNum((double)s.appliedLutGen[0]));
                sj.set("applied_lut_gen_hdr", JNum((double)s.appliedLutGen[1]));
                sj.set("present_mode", JStr(presentModeName(verdict.mode)));
                sj.set("bypass_suspected", JBool(verdict.bypassSuspected));
                slots.arr.push_back(std::move(sj));
            }
            tObj.set("monitors", std::move(slots));
            hook.set("telemetry", std::move(tObj));
        }
        JsonValue eObj = JObj();
        eObj.set("available", JBool(etw.available));
        eObj.set("running", JBool(etw.running));
        eObj.set("total_events", JNum((double)etw.totalEvents));
        eObj.set("present_history_events", JNum((double)etw.presentHistoryEvents));
        JsonValue srcs = JArr();
        for (const auto& src : etw.sources) {
            JsonValue sj = JObj();
            sj.set("vidpn_source_id", JNum((double)src.vidPnSourceId));
            sj.set("composed_flips", JNum((double)src.composedFlips));
            sj.set("direct_flips", JNum((double)src.directFlips));
            sj.set("mpo_flips", JNum((double)src.mpoFlips));
            sj.set("mmio_flips", JNum((double)src.mmioFlips));
            srcs.arr.push_back(std::move(sj));
        }
        eObj.set("sources", std::move(srcs));
        hook.set("etw", std::move(eObj));
        // Read-only Mixed-Hz / HAGS / Compositor Clock diagnostic advisor (CP5).
        const DwmDiagnosticReport diag = CollectDwmDiagnostics(&bypassPositions);
        JsonValue dObj = JObj();
        dObj.set("hw_sch_mode", JNum(diag.input.hwSchMode));
        dObj.set("compositor_clock_policy", JNum(diag.input.compositorClockPolicy));
        dObj.set("parallel_mode_policy", JNum(diag.input.parallelModePolicy));
        dObj.set("mixed_refresh_rates", JBool(diag.mixedRefreshRates));
        dObj.set("non_integer_refresh_ratio", JBool(diag.nonIntegerRefreshRatio));
        dObj.set("min_refresh_hz", JNum(diag.minRefreshHz));
        dObj.set("max_refresh_hz", JNum(diag.maxRefreshHz));
        dObj.set("hw_lut_sink_enabled", JBool(diag.input.hwLutSinkEnabled));
        JsonValue dItems = JArr();
        for (const auto& it : diag.items) {
            JsonValue ij = JObj();
            ij.set("severity", JStr(it.severity));
            ij.set("code", JStr(it.code));
            ij.set("summary", JStr(it.summary));
            ij.set("recommendation", JStr(it.recommendation));
            dItems.arr.push_back(std::move(ij));
        }
        dObj.set("items", std::move(dItems));
        hook.set("diagnostics", std::move(dObj));
        // Report CP5 in-DWM viewing/diagnostic modules so DLC can verify neutrality / calibration suppression.
        {
            JsonValue xm = JObj();
            xm.set("deband_strength", JNum((double)g_dwmHookDebandStrength.load()));
            xm.set("warmth_kelvin", JNum((double)g_dwmHookWarmthKelvin.load()));
            xm.set("analysis_mode", JNum(g_dwmHookAnalysisMode.load()));
            xm.set("suppressed_for_calibration", JBool(IsCalibrationSessionActive()));
            hook.set("extra_modules", std::move(xm));
        }
    }
    return hook;
}

// ===========================================================================
// Read-only handlers (served on the pipe thread)
// ===========================================================================
// The correction grayscale as DLC reads it back (fable audit Phase 9, T3), in the SAME
// decomposition ApplyGrayscalePayload stores: `points` already carry the luminance (main-slider)
// scale and `deviations` the per-channel BALANCE. So the block handed back VERBATIM to
// mhc.set_correction_grayscale (no luminance / rgb keys) reproduces the curve exactly — never
// re-derive it through a signal-domain bridge, which would treat those points as the x-grid.
// `enabled` is reported for honesty (it is the same bool as layers[key].grayscale); a client
// restores it with layers.set {grayscale}, since ApplyGrayscalePayload forces it true.
JsonValue GrayscaleJson(const GrayscaleSettings& gs) {
    JsonValue out = JObj();
    out.set("enabled", JBool(gs.enabled));
    out.set("point_count", JNum((double)gs.pointCount));
    JsonValue pts = JArr();
    for (float v : gs.points) pts.arr.push_back(JNum((double)v));
    out.set("points", std::move(pts));
    static const char* kChannels[3] = { "r", "g", "b" };
    JsonValue devs = JObj();
    for (int c = 0; c < 3; ++c) {
        JsonValue chan = JArr();
        for (float v : gs.rgbDeviations[c]) chan.arr.push_back(JNum((double)v));
        devs.set(kChannels[c], std::move(chan));
    }
    out.set("deviations", std::move(devs));
    return out;
}

// state.get "refresh_trim": per "<monitor>:HDR", what the refresh-rate trim does now (refresh_trim.h): the display's live
// rate, the trim it wants (the DIP rate whose response it is) and whether the profile on screen carries it.
static JsonValue RefreshTrimJson() {
    JsonValue out = JObj();
    for (const RefreshTrimStatus& st : GetRefreshTrimStatus()) {
        JsonValue e = JObj();
        e.set("enabled", JBool(st.enabled));
        e.set("refresh_hz", st.liveHz > 0.0 ? JNum(std::round(st.liveHz * 1e6) / 1e6) : JsonValue());
        JsonValue rat = JArr();
        if (st.den) { rat.arr.push_back(JNum((double)st.num)); rat.arr.push_back(JNum((double)st.den)); }
        e.set("refresh_rational", st.den ? rat : JsonValue());
        e.set("state", JStr(st.state));
        e.set("detail", JStr(st.detail));
        e.set("rate", st.rateKey.empty() ? JsonValue() : JStr(st.rateKey));
        e.set("stamp", st.wantStamp.empty() ? JsonValue() : JStr(st.wantStamp));
        e.set("active_stamp", st.activeStamp.empty() ? JsonValue() : JStr(st.activeStamp));
        e.set("applied", JBool(st.applied));
        e.set("installed", JBool(st.installed));
        e.set("waiting", st.waiting.empty() ? JsonValue() : JStr(st.waiting));
        if (!st.wantStamp.empty()) {
            JsonValue g = JObj();
            g.set("0.5", JNum(st.gain[0]));
            g.set("100", JNum(st.gain[1]));
            g.set("1000", JNum(st.gain[2]));
            e.set("gain", g);
        }
        if (!st.recordKey.empty()) {
            JsonValue dip = JObj();
            dip.set("record", JStr(st.recordKey));
            dip.set("measured", JStr(st.measured));
            dip.set("run_id", JStr(st.runId));
            dip.set("age_days", st.ageDays >= 0 ? JNum(st.ageDays) : JsonValue());
            dip.set("stale", JBool(st.stale));
            JsonValue rates = JArr();
            for (const std::string& r : st.rates) rates.arr.push_back(JStr(r));
            dip.set("rates", rates);
            e.set("dip", dip);
        } else {
            e.set("dip", JsonValue());
        }
        out.set(MonitorModeKey(st.monitor, true), e);
    }
    return out;
}

void HandleStateGet(JsonValue& result) {
    result.set("contract_version", JNum((double)kCalibrationContractVersion));
    result.set("running", JBool(g_running.load() || g_gui.isRunning.load()));
    // The user suspended the live layers (tray / interface). Additive: `running` keeps its meaning. A
    // verb that starts the live layers clears it (act::ResumeLiveLayersForPipe).
    result.set("suspended", JBool(g_userStopped.load()));
    // WIRE CONTRACT (consumed by DLC). Mirrors the OVERLAY-active flag, NOT the DWM-hook state:
    // reads false in hook mode even while a cube is live. Judge hook-mode liveness by cube_path
    // + hook health, not this field. See docs/NAMING.md §4.
    result.set("corrections_enabled", JBool(g_shaderCorrectionsActive.load()));
    {
        std::lock_guard<std::mutex> lk(g_calibMutex);
        if (g_calib.active) {
            JsonValue cm = JObj();
            cm.set("active", JBool(true));
            cm.set("monitor", JNum(g_calib.monitor));
            cm.set("mode", JStr(WideToUtf8(g_calib.mode)));
            cm.set("dummy_icc_path", JStr(WideToUtf8(g_calib.dummyIcc)));
            cm.set("corrections_reset", JBool(g_calib.correctionsReset));
            result.set("calibration_mode", cm);
        } else {
            result.set("calibration_mode", JsonValue());
        }
    }
    JsonValue mhc = JObj();
    JsonValue runtime = JObj();
    JsonValue layers = JObj();
    struct StarRow { std::string key; std::wstring paramsPath; FaldStarfieldSettings star; };
    std::vector<StarRow> stars;   // per layers entry: what fald_star_effective needs, resolved after the lock
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        for (size_t idx = 0; idx < g_gui.monitorSettings.size(); ++idx) {
            const MonitorSettings& s = g_gui.monitorSettings[idx];
            for (int mode = 0; mode < 2; ++mode) {
                bool isHDR = (mode == 1);
                const MHCSettings& m = isHDR ? s.hdrMHC : s.sdrMHC;
                std::string key = MonitorModeKey((int)idx, isHDR);
                if (m.enabled && !m.profileName.empty()) {
                    JsonValue e = JObj();
                    e.set("applied", JBool(true));
                    e.set("profile_name", JStr(WideToUtf8(m.profileName)));
                    // The DLC-owned base artifact the profile was generated from (a 1D .cube
                    // handed over set_base_lut). Stable across the WB/DG/GS permutation
                    // re-bakes that churn profile_name — the identity a client keys on.
                    if (!m.sourceFilePath.empty())
                        e.set("source_file", JStr(WideToUtf8(m.sourceFilePath)));
                    e.set("active_perm", JNum(m.activePerm));
                    // The user's CORRECTION grayscale, so DLC can snapshot it before a grayscale
                    // touch-up and put THEIR curve back on revert (Design B) instead of clearing to
                    // identity (fable audit Phase 9, T3 / F9-10). Always emitted with the entry. The
                    // settings loader fills an identity curve (initLinear / initLinearPQ), so points
                    // are empty only for a display whose settings were never loaded or edited; a
                    // client that sees NO field is talking to a build that predates it.
                    e.set("correction_grayscale", GrayscaleJson(m.correctionGrayscale));
                    mhc.set(key, e);
                }
                const std::wstring& path = isHDR ? s.hdrPath : s.sdrPath;
                if (!path.empty()) {
                    JsonValue e = JObj();
                    e.set("cube_path", JStr(WideToUtf8(path)));
                    runtime.set(key, e);
                }
                // Viewing layers (the GUI toggles a calibration must measure WITHOUT): the
                // MHC's white balance / correction grayscale / Desktop Gamma (HDR) permutation
                // bits and the HDR tonemap shader flag. Reported for every pair so a client can
                // capture the user's state before a run and restore it after (layers.set).
                JsonValue l = JObj();
                l.set("white_balance", JBool(m.whiteBalanceEnabled));
                l.set("grayscale", JBool(m.correctionGrayscale.enabled));
                l.set("desktop_gamma", JBool(isHDR && m.desktopGammaEnabled && !m.dgHotkeyOff));   // as LayersJson
                l.set("tonemap", JBool(isHDR && s.hdrColorCorrection.tonemap.enabled));
                if (isHDR) {
                    // Desktop gamma's reference: the SDR white level (nits) recorded for this display — what
                    // any DG bake uses (it follows the live level in HDR, outside calibration sessions) ...
                    l.set("desktop_gamma_sdr_white_nits", JNum(RoundNits(m.dgSdrWhiteNits)));
                    // ... and the level the INSTALLED profile's DG was baked with; null when the active HDR
                    // profile carries no DG (DG off, swapped out, or no profile). Differs from the recorded
                    // level only while a re-bake is pending (calibration.status desktop_gamma_sdr_white_pending).
                    const float baked = (m.enabled && !m.profileName.empty() && (m.activePerm & MHCSettings::PERM_DG))
                        ? m.permDgWhiteNits[m.activePerm] : 0.0f;
                    l.set("desktop_gamma_baked_sdr_white_nits", baked > 0.0f ? JNum(RoundNits(baked)) : JsonValue());
                    // The refresh-rate trim's switch (refresh_trim.h; a measurement of the refresh response must run
                    // with it off — what it measures with it on is the trim's residual). What it does: refresh_trim.
                    l.set("refresh_trim", JBool(m.refreshTrimEnabled));
                    l.set("tonemap_dynamic", JBool(s.hdrColorCorrection.tonemap.dynamicPeak));
                    l.set("tonemap_target_peak", JNum(s.hdrColorCorrection.tonemap.targetPeakNits));
                }
                // FALD is per mode (HDR, and SDR under ACM — 2026-09-14, work guide P7)
                const FaldSettings& fs = isHDR ? s.hdrColorCorrection.fald : s.sdrColorCorrection.fald;
                l.set("fald", JBool(fs.enabled));
                l.set("fald_params_path", JStr(WideToUtf8(fs.paramsPath)));
                l.set("fald_debug_mode", JNum((double)fs.debugMode));
                l.set("fald_ped_mode", JNum((double)fs.pedMode));
                l.set("fald_temporal_mode", JNum((double)FaldTemporalModeOf(fs.temporalMode)));   // LED lag: 0 off / 3 panel clock (runtime.fald_temporal)
                // Stage bypasses (the interface's stage switches; layers.set takes them too)
                l.set("bypass_3dlut", JBool(isHDR ? s.hdrLutBypass : s.sdrLutBypass));
                l.set("bypass_primaries", JBool(m.bypassPrimaries));
                l.set("bypass_grayscale", JBool(m.bypassGrayscale));
                l.set("fald_temporal_closure", JNum((double)fs.clockClosure));   // temporal mode 3 "panel clock" (work guide C13)
                l.set("fald_temporal_parity", JNum((double)fs.clockParity));
                // starfield balancing (runtime.fald_starfield; work guide S1). fald_star_* = the STORED numbers; the ones in
                // effect (STAR TUNING: AUTO takes five of them from the panel file) are fald_star_effective, set below.
                l.set("fald_starfield", JBool(fs.star.enabled));
                l.set("fald_star_auto", JBool(fs.star.autoTune));
                stars.push_back({ key, fs.paramsPath, fs.star });
                l.set("fald_star_even", JNum((double)fs.star.even));
                l.set("fald_star_target_gain", JNum((double)fs.star.targetGain));
                l.set("fald_star_target_sigma", JNum((double)fs.star.targetSigma));
                l.set("fald_star_keep_nits", JNum((double)fs.star.keepNits));
                l.set("fald_star_even_reach", JNum((double)fs.star.evenReach));
                l.set("fald_star_cap_nits", JNum((double)fs.star.capNits));
                l.set("fald_star_strength", JNum((double)fs.star.strength));
                l.set("fald_star_area_lo", JNum((double)fs.star.areaLo));
                l.set("fald_star_area_hi", JNum((double)fs.star.areaHi));
                l.set("fald_star_peak_hi", JNum((double)fs.star.peakHi));
                l.set("fald_star_reach", JNum((double)fs.star.reach));
                l.set("fald_star_nb_lo", JNum((double)fs.star.nbLo));
                l.set("fald_star_nb_hi", JNum((double)fs.star.nbHi));
                l.set("fald_core_mode", JNum((double)fs.coreMode));   // the always-on core's rule: 4 = KC5 (shared/fald_core_mode.h)
                l.set("fald_core_mode_name", JStr(FaldCoreModeName(fs.coreMode)));   // "KC5"
                // Peek transfer header once under the lock; derive both fald_file_transfer and the quick refusal from it.
                uint32_t transfer = 0;
                const bool haveTransfer = !fs.paramsPath.empty() && FaldPanelFileTransfer(fs.paramsPath, transfer);
                {   // the core layer's rate-cap governor (shared/fald_core_governor.h; the overlay's or the hook's report)
                    JsonValue cj = JObj();
                    FaldCoreGovReport cg;
                    const HMONITOR hm2 = idx < g_gui.monitors.size() ? g_gui.monitors[idx] : nullptr;
                    const bool cgKnown = FaldCoreGovReportFor((int)idx, hm2, isHDR, cg);
                    // Why the layer refuses to run (additive, 2026-12-15): "none" unless it is switched on with a
                    // panel file and either the host's cheap check of that file (missing; not a panel file / the other
                    // mode's transfer) or the render path's report (a corrupt table, lattice does not fit, twin routing
                    // unconfirmed, GPU setup failed, legacy SDR) says it cannot. fald_twin_drops = the render path's
                    // twin-context borrow drops since its last build (0..7, saturated).
                    uint32_t refusal = 0;
                    if (fs.enabled) {
                        if (fs.paramsPath.empty()) {
                            refusal = DWM_HOOK_FALD_REFUSAL_NO_FILE;
                        } else if (!haveTransfer) {
                            const DWORD attr = GetFileAttributesW(fs.paramsPath.c_str());
                            refusal = (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
                                          ? DWM_HOOK_FALD_REFUSAL_NO_FILE : DWM_HOOK_FALD_REFUSAL_BAD_FILE;
                        } else if (!FaldTransferMatchesMode(transfer, isHDR)) {
                            refusal = DWM_HOOK_FALD_REFUSAL_BAD_FILE;
                        }
                        if (refusal == 0u && cgKnown) refusal = cg.refusal;
                    }
                    l.set("fald_refusal", JStr(FaldRefusalCode(refusal)));
                    l.set("fald_twin_drops", JNum((double)(cgKnown ? cg.twinDrops : 0u)));
                    if (cgKnown) {
                        cj.set("state", JStr(FaldCoreGovStateName(cg.state)));
                        cj.set("p90_ms", JNum(cg.p90Ms));
                        cj.set("budget_ms", JNum(cg.budgetMs));
                        cj.set("refresh_ms", JNum(cg.refreshMs));
                        cj.set("spacing_ms", JNum(cg.spacingMs));
                        cj.set("content_ms", JNum(cg.contentMs));
                        if (cg.convSo != 0u) {   // the layer's variant / rule in that path (dwm_hook_config.h DwmHookFaldCoreExtra)
                            static const char* kTune[4] = { "policy", "cached", "tuning", "tuned" };
                            cj.set("conv_so", JNum((double)cg.convSo));                               // the conv pass's sub-offsets per thread
                            cj.set("conv_tune", JStr(kTune[cg.convTune < 4u ? cg.convTune : 0u]));   // its auto-tune's state
                            cj.set("core_mode_applied", JNum((double)(cg.coreOn ? cg.coreMode : 0u)));   // the always-on core's rule that runs
                            cj.set("core_on", JBool(cg.coreOn));
                        }
                    } else {
                        cj.set("state", JStr("unknown"));                         // not run yet / no report
                    }
                    cj.set("forced", JBool(g_faldCoreForce.load()));            // INI [General] FaldCoreForce
                    l.set("fald_core_governor", cj);
                }
                l.set("fald_ped_colour_in_file", JBool(FaldPanelFileHasPedColour(fs.paramsPath)));
                l.set("fald_boost_in_file", JBool(FaldPanelFileHasBoost(fs.paramsPath)));   // FLD4: black-frame LED boost LUT (C12)
                if (haveTransfer)
                    l.set("fald_file_transfer", JStr(transfer == FALD_TRANSFER_GAMMA ? "gamma" : "pq"));
                layers.set(key, l);
            }
        }
    }
    // The starfield numbers in effect: outside the settings lock, AUTO reads a panel file that is new or changed.
    for (const StarRow& s : stars) {
        const act::FaldStarEffective eff = act::FaldStarEffectiveOf(
            s.star, s.star.autoTune ? act::FaldStarFactsForFile(s.paramsPath) : FaldStarPanelFacts{});
        JsonValue e = JObj();
        e.set("source", JStr(eff.source));   // "auto", "fallback" (AUTO without a usable panel file) or "custom"
        e.set("keep_nits", JNum((double)eff.v.keepNits));
        e.set("even_reach", JNum((double)eff.v.evenReach));
        e.set("area_lo", JNum((double)eff.v.areaLo));
        e.set("area_hi", JNum((double)eff.v.areaHi));
        e.set("reach", JNum((double)eff.v.reach));
        e.set("span", JNum((double)eff.v.span));
        for (auto& kv : layers.members)
            if (kv.first == s.key) kv.second.set("fald_star_effective", e);
    }
    result.set("mhc", mhc);
    result.set("runtime", runtime);
    result.set("layers", layers);
    result.set("refresh_trim", RefreshTrimJson());
    result.set("hook", BuildHookStateJson());
    // Which path renders what a meter sees (DLC readiness evidence, fald-lessons item 5): the
    // awake FP16 overlay reads 0.5-2.4 % below the sleeping one at low levels. In hook mode the hook
    // draws tone mapping, the 3D LUT and FALD (the overlay then wakes only for analysis or an editor
    // preview); otherwise the overlay draws them.
    JsonValue overlay = JObj();
    overlay.set("awake", JBool(g_gui.isRunning && !g_overlayAutoSleep.load()));
    overlay.set("dwm_hook_mode", JBool(g_dwmHookMode.load()));
    result.set("overlay", overlay);
}

JsonValue CalibModesJson(bool sdr, bool hdr) {
    JsonValue modes = JArr();
    if (sdr) modes.arr.push_back(JStr("SDR"));
    if (hdr) modes.arr.push_back(JStr("HDR"));
    return modes;
}

// The display a capture belongs to, for a client to recognise (friendly name + EDID id), and the
// index it had when it was captured.
void CalibDisplayJson(JsonValue& out, const CalibCaptureKey& key) {
    out.set("display", JStr(WideToUtf8(key.identity.friendlyName)));
    out.set("edid_id", JStr(WideToUtf8(key.identity.edidId)));
    out.set("captured_monitor", JNum(key.indexAtCapture));
}

void HandleCalibStatus(JsonValue& result) {
    std::vector<CalibCaptureInfo> caps;
    {
        std::lock_guard<std::mutex> lk(g_calibMutex);
        result.set("active", JBool(g_calib.active));
        if (g_calib.active) {
            JsonValue st = JObj();
            st.set("monitor", JNum(g_calib.monitor));
            st.set("mode", JStr(WideToUtf8(g_calib.mode)));
            st.set("dummy_icc_path", JStr(WideToUtf8(g_calib.dummyIcc)));
            st.set("corrections_reset", JBool(g_calib.correctionsReset));
            result.set("state", st);
        } else {
            result.set("state", JsonValue());
        }
        caps = g_calib.snapshots.Infos();
    }
    // What exit(restore_snapshot=true) would put back: every display the session captured, the
    // modes it entered there, and how old the capture is. Present even while inactive (a thrown
    // enter keeps its capture). Resolved against the live enumeration only AFTER the calib lock is
    // released: the GUI-thread enter nests settings -> calib, so this pipe-thread reader must
    // never nest calib -> settings (sequential locks, as HandleStateGet does).
    std::vector<CalibLiveMonitor> live;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        live = CalibLiveMonitorsFrom(g_gui.monitorSettings);
    }
    std::vector<CalibCaptureKey> keys;
    for (const CalibCaptureInfo& c : caps) keys.push_back(c.key);
    const std::vector<CalibResolution> where = ResolveCalibCaptures(keys, live);
    const uint64_t now = GetTickCount64();
    JsonValue captures = JArr();
    for (size_t i = 0; i < caps.size(); ++i) {
        JsonValue e = JObj();
        e.set("monitor", where[i].liveIndex >= 0 ? JNum(where[i].liveIndex) : JsonValue());
        e.set("resolved_by", JStr(where[i].how));
        CalibDisplayJson(e, caps[i].key);
        e.set("modes", CalibModesJson(caps[i].sdrEntered, caps[i].hdrEntered));
        e.set("age_s", JNum(now >= caps[i].capturedAtMs ? (double)(now - caps[i].capturedAtMs) / 1000.0 : 0.0));
        captures.arr.push_back(std::move(e));
    }
    result.set("captures", captures);

    // Desktop gamma follows the Windows SDR white level, but never mid-session: monitors (in HDR) whose level
    // moved and whose follow-up is waiting, as of the last check. Applied once nothing holds it (reason).
    JsonValue pending = JArr();
    for (const DesktopGammaSdrWhitePending& w : GetDesktopGammaSdrWhitePending()) {
        JsonValue e = JObj();
        e.set("monitor", JNum(w.monitor));
        e.set("live_nits", JNum(RoundNits(w.liveNits)));
        e.set("recorded_nits", JNum(RoundNits(w.recordedNits)));
        e.set("baked_nits", w.bakedNits > 0.0f ? JNum(RoundNits(w.bakedNits)) : JsonValue());
        e.set("reason", JStr(w.reason));
        pending.arr.push_back(std::move(e));
    }
    result.set("desktop_gamma_sdr_white_pending", pending);
}

void HandleQueryProfiles(const JsonValue& p, JsonValue& result) {
    int mon = 0;
    bool hasMon = p.has("monitor");
    if (hasMon && !p.tryGetInt("monitor", mon)) {
        result.set("available", JBool(false));
        result.set("profiles", JArr());
        result.set("active_profile", JsonValue());
        result.set("monitor", JsonValue());
        result.set("note", JStr("invalid monitor parameter"));
        return;
    }
    result.set("monitor", hasMon ? JNum((double)mon) : JsonValue());
    DisplayInfo di;
    if (!GetDisplayInfoForMonitor(mon, di)) {
        result.set("available", JBool(false));
        result.set("profiles", JArr());
        result.set("active_profile", JsonValue());
        result.set("note", JStr("could not resolve display for monitor"));
        return;
    }
    bool hdrActive = false;
    GetDisplayHdrState(di, hdrActive);
    const std::wstring sdrDef = QueryDisplayDefaultProfile(di.adapterId, di.sourceId, false);
    const std::wstring hdrDef = QueryDisplayDefaultProfile(di.adapterId, di.sourceId, true);
    const std::wstring& active = hdrActive ? hdrDef : sdrDef;
    JsonValue profiles = JArr();
    if (!sdrDef.empty()) {
        JsonValue e = JObj();
        e.set("mode", JStr("SDR"));
        e.set("profile", JStr(WideToUtf8(sdrDef)));
        profiles.arr.push_back(std::move(e));
    }
    if (!hdrDef.empty()) {
        JsonValue e = JObj();
        e.set("mode", JStr("HDR"));
        e.set("profile", JStr(WideToUtf8(hdrDef)));
        profiles.arr.push_back(std::move(e));
    }
    result.set("available", JBool(true));
    result.set("profiles", std::move(profiles));
    result.set("active_profile", active.empty() ? JsonValue() : JStr(WideToUtf8(active)));
    result.set("sdr_profile", sdrDef.empty() ? JsonValue() : JStr(WideToUtf8(sdrDef)));
    result.set("hdr_profile", hdrDef.empty() ? JsonValue() : JStr(WideToUtf8(hdrDef)));
    result.set("hdr_active", JBool(hdrActive));
}

void HandleQueryGammaRamp(const JsonValue& p, JsonValue& result) {
    int mon = 0;
    if (p.has("monitor") && !p.tryGetInt("monitor", mon)) mon = -1;
    result.set("monitor", JNum(mon));
    HMONITOR hmon = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon >= 0 && mon < (int)g_gui.monitors.size()) hmon = g_gui.monitors[mon];
    }
    auto unavailable = [&]() {
        result.set("available", JBool(false));
        result.set("gamma_ramp_loaded", JsonValue());
        result.set("vcgt_present", JsonValue());
    };
    if (!hmon) { unavailable(); return; }
    MONITORINFOEXW mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) { unavailable(); return; }
    HDC hdc = CreateDCW(mi.szDevice, mi.szDevice, nullptr, nullptr);
    if (!hdc) { unavailable(); return; }
    WORD ramp[3][256];
    BOOL got = GetDeviceGammaRamp(hdc, ramp);
    DeleteDC(hdc);
    if (!got) { unavailable(); return; }
    bool identity = true;
    for (int c = 0; c < 3 && identity; ++c) {
        for (int k = 0; k < 256; ++k) {
            int expect = k * 257;
            if (expect > 65535) expect = 65535;
            int diff = (int)ramp[c][k] - expect;
            if (diff < 0) diff = -diff;
            if (diff > 384) { identity = false; break; }  // ~0.6% tolerance
        }
    }
    result.set("available", JBool(true));
    result.set("gamma_ramp_loaded", JBool(!identity));
    result.set("vcgt_present", JBool(!identity));
}

// Enumerate DesktopLUT monitors with enough identity for DLC to map a
// DesktopLUT monitor index -> an Argyll DISPLAY -> the physical panel
// deterministically (device name, position, primary flag, EDID hardware id,
// and the live color space SDR/ACM/HDR). Read-only: snapshot the HMONITOR +
// friendly name under g_monitorSettingsMutex, then run the (thread-safe)
// display query APIs OUTSIDE the lock — mirrors HandleQueryGammaRamp and keeps
// the slow DXGI work off the settings mutex.
void HandleQueryMonitors(const JsonValue& /*p*/, JsonValue& result) {
    struct MonSnap { HMONITOR hmon; std::wstring friendly; DisplayIdentity identity; int slot; };
    std::vector<MonSnap> snaps;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        snaps.reserve(g_gui.monitors.size());
        for (size_t i = 0; i < g_gui.monitors.size(); ++i) {
            MonSnap s;
            s.hmon = g_gui.monitors[i];
            s.friendly = (i < g_gui.monitorNames.size()) ? g_gui.monitorNames[i] : std::wstring();
            s.slot = -1;
            if (i < g_gui.monitorSettings.size()) {
                s.identity = g_gui.monitorSettings[i].identity;
                s.slot = g_gui.monitorSettings[i].slot;
            }
            snaps.push_back(std::move(s));
        }
    }

    JsonValue arr = JArr();
    for (size_t i = 0; i < snaps.size(); ++i) {
        JsonValue e = JObj();
        e.set("index", JNum((double)i));
        e.set("friendly_name", JStr(WideToUtf8(snaps[i].friendly)));
        // Identity the settings are keyed by (stable across enumeration reorders).
        if (!snaps[i].identity.empty()) {
            e.set("edid_id", JStr(WideToUtf8(snaps[i].identity.edidId)));
            e.set("identity_name", JStr(WideToUtf8(snaps[i].identity.friendlyName)));
        }
        e.set("settings_slot", JNum((double)snaps[i].slot));

        if (snaps[i].hmon) {
            MONITORINFOEXW mi;
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(snaps[i].hmon, &mi)) {
                // GDI device name (\\.\DISPLAYn) — the Argyll display enumeration order.
                e.set("device_name", JStr(WideToUtf8(mi.szDevice)));
                JsonValue rect = JObj();
                rect.set("x", JNum((double)mi.rcMonitor.left));
                rect.set("y", JNum((double)mi.rcMonitor.top));
                rect.set("width", JNum((double)(mi.rcMonitor.right - mi.rcMonitor.left)));
                rect.set("height", JNum((double)(mi.rcMonitor.bottom - mi.rcMonitor.top)));
                e.set("rect", rect);
                e.set("primary", JBool((mi.dwFlags & MONITORINFOF_PRIMARY) != 0));
            }
        }

        DisplayInfo di;
        const bool haveDi = GetDisplayInfoForMonitor((int)i, di);
        if (haveDi) {
            e.set("device_path", JStr(WideToUtf8(di.devicePath)));
            e.set("hardware_id", JStr(WideToUtf8(ExtractHardwareIdFromPath(di.devicePath))));
            e.set("source_id", JNum((double)di.sourceId));
            e.set("target_id", JNum((double)di.targetId));
            e.set("hdr_capable", JBool(di.isHdrCapable));
            JsonValue adapter = JObj();
            adapter.set("low", JNum((double)di.adapterId.LowPart));
            adapter.set("high", JNum((double)di.adapterId.HighPart));
            e.set("adapter_id", adapter);
            // Live LINK format (DLC 2026-09-26): the bpc/encoding on the cable, which DLC compares
            // against its --bit-depth and the profile's panel.bit_depth. Absent when the query fails
            // or the driver reports 0 bpc (DLC treats absent as "unmeasured", never as a mismatch).
            DisplayLinkFormat lf = QueryDisplayLinkFormat(di);
            if (lf.ok && lf.bitsPerColorChannel > 0) {
                e.set("link_bpc", JNum((double)lf.bitsPerColorChannel));
                e.set("link_color_encoding", JStr(DisplayColorEncodingName(lf.colorEncoding)));
                e.set("link_format_source", JStr(lf.source));
            }
            if (lf.haveOutputTechnology)
                e.set("link_connector", JStr(DisplayOutputTechnologyName(lf.outputTechnology)));
            // The refresh rate the display is driven at now (the target mode's vSyncFreq: what DLC's refresh probe
            // reads), so a run can record it and refuse a verification made at another rate (oled-plan O-F10).
            UINT32 rn = 0, rd = 0;
            if (QueryDisplayRefreshRate(di, rn, rd) && rn > 0 && rd > 0) {
                e.set("refresh_hz", JNum((double)rn / (double)rd));
                JsonValue rr = JObj();
                rr.set("numerator", JNum((double)rn));
                rr.set("denominator", JNum((double)rd));
                e.set("refresh_rational", rr);
            }
            // What the panel itself declares (EDID CTA-861.3 HDR static metadata; absent = not declared): unlike DXGI
            // below, never masked by an installed profile. The max / frame-average ratio is the cheapest tell of a
            // panel that dims large bright areas (OLED ABL) — DLC proposes a panel class from it (oled-plan F-B).
            std::vector<BYTE> edid;
            EdidHdrLuminance el;
            if (!di.devicePath.empty() && ReadEDIDForDisplay(di, edid) &&
                ParseEDIDHdrLuminance(edid.data(), edid.size(), el)) {
                JsonValue lum = JObj();
                lum.set("max_nits", JNum(el.maxNits));
                lum.set("max_frame_average_nits", el.maxFrameAvgNits > 0.0f ? JNum(el.maxFrameAvgNits) : JsonValue());
                lum.set("min_nits", el.minNits > 0.0f ? JNum(el.minNits) : JsonValue());
                e.set("edid_luminance", lum);
            }
        }

        // Live color space via a fresh DXGI query (the same check the capture
        // path uses) so DLC can confirm the monitor's current mode before a run.
        if (snaps[i].hmon) {
            DXGI_OUTPUT_DESC1 desc;
            if (QueryFreshOutputDesc(snaps[i].hmon, desc)) {
                bool hdrActive = (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                bool dxgiFp16Sdr = (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
                // ACM ("Automatically manage color for apps") is invisible to DXGI: the output colour
                // space stays G22_P709 with ACM on (HW 2026-09-14, work guide C8), so SDR vs ACM_SDR
                // comes from DisplayConfig (24H2 activeColorMode; older: advancedColorEnabled && !HDR).
                DisplayColorModeResult cm = haveDi ? QueryDisplayColorMode(di, hdrActive, dxgiFp16Sdr)
                                                   : ClassifyDisplayColorMode(hdrActive, dxgiFp16Sdr, false, 0, false, false);
                // hdr_active and color_space from ONE verdict (DisplayConfig can see HDR a moment before DXGI does)
                e.set("hdr_active", JBool(cm.mode == DisplayColorMode::HDR));
                e.set("color_space", JStr(DisplayColorModeName(cm.mode)));
                e.set("color_mode_source", JStr(cm.source));
                // What Windows tells apps now. An associated HDR MHC profile overrides the EDID here (its MHC2 tag is
                // the peak, its lumi the full-frame value; the Windows tone map's bypass reports 10000 for both).
                JsonValue dl = JObj();
                dl.set("max_nits", JNum(desc.MaxLuminance));
                dl.set("max_full_frame_nits", JNum(desc.MaxFullFrameLuminance));
                dl.set("min_nits", JNum(desc.MinLuminance));
                e.set("dxgi_luminance", dl);
            }
        }

        arr.arr.push_back(std::move(e));
    }
    result.set("available", JBool(true));
    result.set("count", JNum((double)snaps.size()));
    result.set("monitors", arr);
}

// Switch a monitor between SDR and HDR over the wire — the same OS advanced-color
// flip the HDR-toggle hotkey performs, but targeted at an explicit monitor and an
// explicit desired state (so DLC can drive the SDR<->HDR characterize/calibrate
// modes without the operator touching Windows Settings). Params: monitor (int,
// required) + enable (bool, optional — absent means toggle). Idempotent: a no-op
// when already in the requested state. Resolution/read/set are thread-agnostic
// DisplayConfig calls (the same ones HandleQueryMonitors uses off-thread), so this
// runs off the GUI thread; DesktopLUT's own mode-switch MHC reapply fires
// independently off the WM_DISPLAYCHANGE the flip generates.
void HandleSetHdr(const JsonValue& p, JsonValue& result, std::string& error) {
    if (t_clientPipe)
        std::cerr << "[Calibration IPC] windows.set_hdr from "
                  << ipc_client::PipeClientDescription(t_clientPipe) << std::endl;
    if (g_mhcEditDialogOpen.load() || MhcPreviewActive() || act::GsEditActive() || act::MhcEditActive()) {
        error = "an MHC or grayscale editor is open in the DesktopLUT interface — close it first";
        return;
    }
    if (!p.has("monitor")) { error = "missing parameter: monitor"; return; }
    int mon = -1;
    if (!p.tryGetInt("monitor", mon)) { error = "invalid parameter: monitor (expected integer)"; return; }
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) {
            error = "monitor index out of range"; return;
        }
    }

    DisplayInfo di;
    if (!GetDisplayInfoForMonitor(mon, di)) {
        error = "could not resolve display for monitor"; return;
    }
    result.set("monitor", JNum((double)mon));
    result.set("hdr_capable", JBool(di.isHdrCapable));

    bool current = false;
    if (!GetDisplayHdrState(di, current)) {
        error = "could not read current HDR state"; return;
    }
    result.set("was_active", JBool(current));

    // Target: explicit `enable` (strict bool, or integer 0/1); absent or null means toggle.
    const JsonValue* en = p.find("enable");
    bool target;
    if (!en || en->type == JsonValue::Null) {
        target = !current;  // toggle
    } else if (en->type == JsonValue::Bool) {
        target = en->b;
    } else if (en->type == JsonValue::Num && (en->num == 0.0 || en->num == 1.0)) {
        target = (en->num == 1.0);
    } else {
        error = "invalid parameter: enable (expected boolean)";
        return;
    }

    if (target && !di.isHdrCapable) { error = "monitor does not support HDR"; return; }

    bool changed = false;
    if (target != current) {
        if (!SetDisplayHdrState(di, target)) { error = "SetDisplayHdrState failed"; return; }
        changed = true;
    }

    // Re-read so the result reflects the authoritative resulting state, not intent.
    bool now = target;
    GetDisplayHdrState(di, now);
    result.set("now_active", JBool(now));
    result.set("changed", JBool(changed));
}

// ===========================================================================
// Mutating handlers (run on the GUI thread via WM_CALIB_CMD)
// ===========================================================================
void DoEnterNeutral(const JsonValue& p, JsonValue& result, std::string& error) {
    FaldTrace("EnterNeutral: begin");
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    // Refuse to claim neutral when Windows cannot reach this display's hardware and hardware holds (or may hold) a
    // calibration (mhc_fallback.h): otherwise DLC would measure "raw panel" patches on top of a stale LUT.
    {
        std::wstring scanoutWhy;
        if (!MhcCanEditOnScanout(mon, isHDR, &scanoutWhy)) {
            error = WideToUtf8(scanoutWhy);
            return;
        }
    }
    std::wstring dummy = Utf8ToWide(p.getStr("dummy_icc_path"));
    std::wstring reason = Utf8ToWide(p.getStr("reason"));

    std::wstring removeName;       // the active real MHC profile this enter takes out of scanout
    float identityPeak = 0.0f;
    MonitorSettingsPin pin;
    bool snapshotRetained = false; // true = this session already held a capture of this display
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
        MonitorSettings& ms = g_gui.monitorSettings[mon];
        {
            std::lock_guard<std::mutex> ck(g_calibMutex);
            // Capture BEFORE clearing, unless this session already captured this display. A
            // session still holding a capture here is one whose display is ALREADY cleared (a run
            // that died without calibration.exit, or an enter that threw part-way): capturing again
            // would overwrite the user's setup with the neutral slate and restore_snapshot would
            // hand back the slate. The store is deliberately NOT cleared on a "fresh" enter (only
            // exit clears it), so a thrown enter cannot lose a valid capture (calib_snapshot.h).
            snapshotRetained = g_calib.snapshots.Enter(g_gui.monitorSettings, mon, isHDR, GetTickCount64());
            if (!g_calib.hasGlobalSnapshot) {
                g_calib.hasGlobalSnapshot = true;
                g_calib.savedUserStopped = g_userStopped;
                g_calib.savedUserDesktopGamma = g_userDesktopGammaMode.load();
            }
        }
        MHCSettings& mhc = isHDR ? ms.hdrMHC : ms.sdrMHC;
        if (mhc.enabled && !mhc.profileName.empty()) {
            removeName = mhc.profileName;
            identityPeak = MhcIdentityPeakNits(ms, isHDR);  // before the clears below
        }
        mhc.enabled = false;
        // Clean MHC slate for a calibration build. A DLC run defines exactly what it
        // wants over the pipe (set_primaries / set_white / set_base_grayscale), so any
        // stale manual MHC correction left in the GUI must NOT bake into the new profile.
        // The pre-clear snapshot above preserves all of this for restore on revert/fail.
        //  * white balance: a leftover enabled WB silently shifts the matrix' white
        //    (this is exactly what contaminated an early DLC run).
        //  * base/correction grayscale: disabled so a stale curve can't ride along.
        //  * source ICC/1D-cube import: while set, primaries+TRC come from the FILE and
        //    the DLC's set_primaries is ignored — clear it so the manual path is used.
        mhc.whiteBalanceEnabled = false;
        mhc.baseGrayscale.enabled = false;
        mhc.correctionGrayscale.enabled = false;
        mhc.sourceFilePath.clear();
        mhc.hasPerChannelTRC = false;
        mhc.sourceIs1DCube = false;
        mhc.desktopGammaEnabled = false;
        // ...and the desktop gamma hotkey's per-display off with it (runtime state; captured above like the rest): a
        // session that switches desktop gamma on (layers.set) must get it on screen, not a setting that reads on
        // under a leftover "off by the hotkey".
        mhc.dgHotkeyOff = false;
        // The interface's stage bypasses: a build measures and installs whole layers (the capture
        // above keeps the user's switches for restore).
        mhc.bypassPrimaries = false;
        mhc.bypassGrayscale = false;
        (isHDR ? ms.hdrLutBypass : ms.sdrLutBypass) = false;
        // The refresh-rate trim (runtime; the switch is the user's and stays): a calibration builds the 60-Hz
        // calibration, so nothing it bakes carries a trim. The trim reconcile holds for the session and resolves the
        // display again after calibration.exit (refresh_trim.h).
        mhc.refreshTrimWant = MhcRefreshTrim{};
        // Clear the runtime 3D LUT + shader correction layers for the CALIBRATED mode
        // only. The other mode's layers are inert while the display is in the calibrated
        // mode, and clearing them here destroyed them on the apply path: exit with
        // restore_snapshot=false keeps the cleared state, so an HDR calibration
        // permanently dropped the user's SDR runtime cube (DLC field report 2026-08-14).
        if (isHDR) {
            ms.hdrPath.clear();
            ms.hdrColorCorrection.primariesEnabled = false;
            ms.hdrColorCorrection.grayscale.enabled = false;
            ms.hdrColorCorrection.tonemap.enabled = false;
            ms.hdrColorCorrection.fald.enabled = false;   // a meter must not read through the FALD layer
        } else {
            ms.sdrPath.clear();
            ms.sdrColorCorrection.primariesEnabled = false;
            ms.sdrColorCorrection.grayscale.enabled = false;
            ms.sdrColorCorrection.fald.enabled = false;   // the SDR (ACM) FALD layer likewise
        }
    }
    // Take the active MHC out of scanout: associate the identity MHC2 profile FIRST, then
    // disassociate the real one (Windows keeps applying the last associated MHC2 transform after a
    // bare removal — HW-proven 2026-09-03 / 2026-09-23). Outside the settings lock (file I/O +
    // MSCMS), after mhc.enabled=false so CheckMhcProfiles can't re-assert the old profile. DLC's
    // enter-neutral still associates ITS identity (set_primaries(P)+set_white(D65)+apply) right
    // after; that apply's GenerateAndInstallMhcProfile drops this stand-in again.
    std::wstring identityName;
    if (!removeName.empty()) {
        FaldTrace("EnterNeutral: identity MHC swap");
        identityName = ReplaceMhcProfileWithIdentity(mon, isHDR, identityPeak, removeName);
    }
    // If DesktopLUT applied any experimental vendor HW 3D LUT in this process, clear it before neutral measurement.
    ResetAllActiveHwLutSinks(false);
    FaldTrace("EnterNeutral: settings cleared, SaveSettings");
    SaveSettings();
    FaldTrace("EnterNeutral: UpdateMhcFlagsLive");
    UpdateMhcFlagsLive(mon);
    // Mark calibration active BEFORE ReapplyProcessing() so LiveLayersNeeded() and UpdateDwmHookSharedConfig()
    // suppress CP5 viewing/diagnostic modules and DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK on the very first transition
    // (zero BoostSDRLuminance splice race, zero double eject/reinject flash). Roll back if an exception unwinds.
    // The roll-back puts the session's own fields back as they were, not "inactive": this may be a RE-enter (another
    // display or mode of a session that is already active). An unconditional active = false there ended a session
    // whose displays were still neutral and whose captures were still held — nothing held the live layers off any
    // more (the SDR gamma switch, the in-DWM modules, a suspend), and the next enter read as a fresh session.
    bool calibCommitted = false;
    struct CalibSessionFields {
        bool active = false;
        int monitor = -1;
        std::wstring mode, dummyIcc, reason;
        bool correctionsReset = false;
    } calibBefore;
    {
        std::lock_guard<std::mutex> ck(g_calibMutex);
        calibBefore.active = g_calib.active;
        calibBefore.monitor = g_calib.monitor;
        calibBefore.mode = g_calib.mode;
        calibBefore.dummyIcc = g_calib.dummyIcc;
        calibBefore.reason = g_calib.reason;
        calibBefore.correctionsReset = g_calib.correctionsReset;
        g_calib.active = true;
        g_calib.monitor = mon;
        g_calib.mode = isHDR ? L"HDR" : L"SDR";
        g_calib.dummyIcc = dummy;
        g_calib.reason = reason;
        g_calib.correctionsReset = true;
    }
    struct CalibActiveRollback {
        bool& committed;
        const CalibSessionFields& before;
        ~CalibActiveRollback() {
            if (!committed) {
                std::lock_guard<std::mutex> ck(g_calibMutex);
                g_calib.active = before.active;
                g_calib.monitor = before.monitor;
                g_calib.mode = before.mode;
                g_calib.dummyIcc = before.dummyIcc;
                g_calib.reason = before.reason;
                g_calib.correctionsReset = before.correctionsReset;
            }
        }
    } calibRollback{ calibCommitted, calibBefore };

    // Synchronously clear any standing MHC stage and its live-layer need BEFORE ReapplyProcessing() evaluates
    // LiveLayersNeeded(), so calibration.enter never leaves or re-injects a standing stage for the neutral display.
    if (MhcFallbackEngaged()) ReconcileMhcFallback("calibration.enter");
    FaldTrace("EnterNeutral: ReapplyProcessing");
    ReapplyProcessing();
    FaldTrace("EnterNeutral: ReapplyProcessing done");
    if (g_dwmHookMode.load() && IsDwmHookActive())
        UpdateDwmHookSharedConfig();
    // SDR gamma 2.2 switched live through the hook: the session withdraws it (the publish above already carries no
    // flag), and the DLL's eviction of its spliced shaders is waited for here, so the first patch is measured through
    // stock DWM shaders — not whenever the next present happens to come. The machine is not told "stopped": the
    // session is what holds it off, and calibration.exit lets it engage again. (A passive DLL cannot revert live: the
    // warning below then says so, as before.)
    DisengageCp4LiveSync(g_gui.hwndMain, 400, /*stopping=*/false);
    GuiNotifySettingsChanged(mon);
    // NOTE: dummy-ICC association is deferred to live bring-up; neutrality here comes from the
    // identity-MHC swap above (when an MHC was active) + cleared layers, plus DLC's own `dispwin -c`.
    calibCommitted = true;

    result.set("active", JBool(true));
    result.set("snapshot_id", JStr("calib-snapshot"));
    result.set("monitor", JNum(mon));
    result.set("mode", JStr(isHDR ? "HDR" : "SDR"));
    result.set("dummy_icc_path", JStr(WideToUtf8(dummy)));
    result.set("corrections_reset", JBool(true));
    result.set("identity_profile", JStr(WideToUtf8(identityName)));
    if (isHDR && IsDwmSdrGammaSplicedForCurrentDwm()) {
        result.set("sdr_gamma_spliced_warning",
                   JStr("BoostSDRLuminance is already spliced in the active dwm.exe shader cache; restart dwm.exe or sign out/in to restore stock SDR-in-HDR gamma"));
    }
    // The session switched tone mapping off: the flags follow at once (a profile DLC installs bakes the panel's peak);
    // the swaps and overrides wait for calibration.exit.
    RequestWindowsToneMap(false);
    // Honest re-enter tell for DLC: true = this call KEPT the session's original capture of this
    // display instead of capturing the cleared state. A build predating the snapshot store omits
    // the field entirely, which is how DLC tells the two apart (additive: no contract bump).
    result.set("snapshot_retained", JBool(snapshotRetained));
}

void DoExitCalibration(const JsonValue& p, JsonValue& result, std::string& error) {
    // Refuse a request it cannot read BEFORE anything changes: every exit drops the session's
    // captures, so a misspelt key (`restore` for `restore_snapshot`) or a non-boolean value would
    // otherwise exit without restoring and lose the user's pre-run setup for good.
    const std::string unknownKey = ipc_json::FirstUnknownKey(p, {"restore_snapshot"});
    if (!unknownKey.empty()) {
        error = "calibration.exit: unknown parameter '" + unknownKey +
                "' (the only parameter is restore_snapshot); nothing was changed";
        return;
    }
    const JsonValue* rv = p.find("restore_snapshot");
    if (rv && rv->type != JsonValue::Bool) {
        error = "calibration.exit: restore_snapshot must be true or false; nothing was changed";
        return;
    }
    const bool restore = rv && rv->b;
    // Tear down any grayscale live preview left engaged (client died mid-edit) so
    // the panel doesn't stay stuck in preview with PERM_GS stripped.
    CleanupActiveGsLive();
    bool restored = false;
    JsonValue restoredMonitors = JArr();
    JsonValue unrestored = JArr();
    if (restore) {
        MonitorSettingsPin pin;
        // One MHC action per ENTERED mode of every restored display (see PlanCalibModeRestore).
        // Plan and copy settings back under locks, then release g_calibMutex BEFORE SaveSettings,
        // MHC installs, and ReapplyProcessing (which pumps messages and would self-deadlock on
        // g_calibMutex via IsCalibrationOrLiveEditActive).
        struct ModeOp { size_t capture; size_t mode; int monitor; size_t entry; CalibModeRestore mr; };
        std::vector<ModeOp> ops;
        std::vector<int> touched;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            std::lock_guard<std::mutex> ck(g_calibMutex);
            // Resolve every capture to its display's CURRENT index (the enumeration may have
            // shifted since the enter) and plan against the live settings as they are now,
            // before anything is copied back.
            const CalibRestorePlan plan = PlanCalibRestore(g_calib.snapshots, g_gui.monitorSettings);
            for (const CalibRestoreStep& step : plan.steps) {
                CalibCapture& cap = g_calib.snapshots.captures[step.capture];
                MonitorSettings& live = g_gui.monitorSettings[(size_t)step.liveIndex];
                // The identity profile's peak comes from the settings the session left live, read
                // before the copy drops them (as DoEnterNeutral computes it).
                std::vector<CalibModeRestore> modes = step.modes;
                if (!step.resumed)
                    for (CalibModeRestore& mr : modes)
                        if (mr.action == CalibMhcRestore::IdentitySwap) mr.livePeak = MhcIdentityPeakNits(live, mr.isHdr);
                // The captured settings go back; the live identity / slot / legacyIndex stay.
                const size_t entryIdx = restoredMonitors.arr.size();
                for (size_t k : ApplyCalibRestoreStep(cap, live, step, modes))
                    ops.push_back(ModeOp{ step.capture, k, step.liveIndex, entryIdx, cap.pendingMhc[k] });
                touched.push_back(step.liveIndex);
                JsonValue e = JObj();
                e.set("monitor", JNum(step.liveIndex));
                e.set("resolved_by", JStr(step.how));
                if (step.resumed) e.set("resumed", JBool(true));
                CalibDisplayJson(e, cap.key);
                e.set("modes", CalibModesJson(cap.sdrEntered, cap.hdrEntered));
                restoredMonitors.arr.push_back(std::move(e));
            }
            for (const CalibUnrestored& u : plan.unrestored) {
                const CalibCapture& cap = g_calib.snapshots.captures[u.capture];
                JsonValue e = JObj();
                e.set("reason", JStr(u.reason));
                CalibDisplayJson(e, cap.key);
                e.set("modes", CalibModesJson(cap.sdrEntered, cap.hdrEntered));
                unrestored.arr.push_back(std::move(e));
            }
        }
        if (!touched.empty()) {
            SaveSettings();
            // Per entered mode: which MHC action ran and whether it landed. `restored` means the
            // SETTINGS went back; a failed reinstall / identity swap leaves the calibration's
            // transform in scanout, so DLC must be able to see it (restored_monitors[].mhc).
            std::vector<JsonValue> mhcResults(restoredMonitors.arr.size(), JArr());
            for (const ModeOp& op : ops) {
                // Reinstall the original MHC of every mode the session entered. Where there was
                // none but the calibration left one associated (DLC's identity or an interim
                // build), swap it for the identity profile rather than leaving it applied: it is no
                // longer referenced by settings, so the stale-association sweep would drop it →
                // nothing associated, while Windows keeps applying its transform (HW-proven
                // 2026-09-03 / 2026-09-23).
                bool ok = true;
                const char* action = "none";
                if (op.mr.action == CalibMhcRestore::Reinstall) {
                    action = "reinstall";
                    ok = GenerateAndInstallMhcProfile(op.monitor, op.mr.isHdr);
                } else if (op.mr.action == CalibMhcRestore::IdentitySwap) {
                    action = "identity_swap";
                    ok = !ReplaceMhcProfileWithIdentity(op.monitor, op.mr.isHdr, op.mr.livePeak, op.mr.liveProfileName).empty();
                }
                {
                    std::lock_guard<std::mutex> ck(g_calibMutex);
                    if (op.capture < g_calib.snapshots.captures.size() &&
                        op.mode < g_calib.snapshots.captures[op.capture].pendingMhc.size()) {
                        g_calib.snapshots.captures[op.capture].pendingMhc[op.mode].done = true;
                    }
                }
                JsonValue r = JObj();
                r.set("mode", JStr(op.mr.isHdr ? "HDR" : "SDR"));
                r.set("action", JStr(action));
                r.set("ok", JBool(ok));
                if (op.entry < mhcResults.size()) mhcResults[op.entry].arr.push_back(std::move(r));
            }
            for (size_t k = 0; k < mhcResults.size(); ++k)
                restoredMonitors.arr[k].set("mhc", std::move(mhcResults[k]));
            for (int mon : touched) UpdateMhcFlagsLive(mon);
            bool restoreGlobal = false, savedStopped = false, savedDg = false;
            {
                std::lock_guard<std::mutex> ck(g_calibMutex);
                if (g_calib.hasGlobalSnapshot) {
                    restoreGlobal = true;
                    savedStopped = g_calib.savedUserStopped;
                    savedDg = g_calib.savedUserDesktopGamma;
                }
                // Clear calibration state BEFORE ReapplyProcessing() so user-configured CP5 modules resume
                // in a single transition (zero double eject/reinject flash).
                g_calib.active = false;
                g_calib.correctionsReset = false;
                g_calib.hasGlobalSnapshot = false;
                g_calib.snapshots.Clear();
            }
            if (restoreGlobal) {
                g_userDesktopGammaMode.store(savedDg);
                if (!g_gammaWhitelistActive.load()) g_desktopGammaMode.store(savedDg);
                if (savedStopped) {
                    g_userStopped = true;
                    if (g_gui.isRunning) StopProcessing();
                } else {
                    g_userStopped = false;
                    if (MhcFallbackEngaged()) ReconcileMhcFallback("calibration.exit");
                    ReapplyProcessing();
                }
            } else {
                if (MhcFallbackEngaged()) ReconcileMhcFallback("calibration.exit");
                ReapplyProcessing();
            }
            GuiNotifySettingsChanged(-1);
            restored = true;
        }
    }
    // Safety cleanup: if any experimental vendor HW 3D LUT was applied during this run, restore it cleanly on exit.
    ResetAllActiveHwLutSinks(false);
    {
        std::lock_guard<std::mutex> ck(g_calibMutex);
        g_calib.active = false;
        g_calib.correctionsReset = false;
        g_calib.hasGlobalSnapshot = false;
        // The session is over either way. On the apply path (restore_snapshot=false) the
        // calibrated state is what the user now has, so the pre-session captures must not survive
        // into a later exit(restore) — the 2026-09-27 bug: `hasSnapshot` was never cleared, so a
        // `3dlut-only --abort` (a flow that never enters) restored a PREVIOUS run's pre-run
        // snapshot over the user's current setup.
        g_calib.snapshots.Clear();
    }
    // On the apply path (restored == false), resume any user-configured CP5 DWM modules / SDR-gamma-2.2 flag
    // that were suppressed during calibration (restore path already reconciled above after clearing g_calib.active).
    if (!restored && g_dwmHookMode.load()) {
        const float db = g_dwmHookDebandStrength.load();
        const float wk = g_dwmHookWarmthKelvin.load();
        const int am = g_dwmHookAnalysisMode.load();
        const bool extraConfigured =
            (std::isfinite(db) && db > 0.0f && AnyDxgiMonitorFp16()) ||
            (std::isfinite(wk) && wk > 0.0f && std::fabs(wk - 6500.0f) >= 1.0f) ||
            (am >= 1 && am <= 3);
        // M3: Match processing.cpp's live-layer rule (keep hook resident while SDR Gamma 2.2 is opted in or spliced on HDR).
        const bool sdrGammaNeeded =
            (g_dwmHookSdrGamma22.load() || IsDwmSdrGammaSplicedForCurrentDwm()) && AnyDxgiMonitorHdr();
        if (extraConfigured || sdrGammaNeeded) {
            // A hook that is resident takes the modules' switches from the shared config: the publish below is all
            // it needs. Only a hook that is NOT there (the session ran without it, or stopped it) is started — a
            // Stop + Start under a healthy hook ejected and re-injected it at every calibration exit (a blink, the
            // twin routing rolled again) for nothing.
            if (!g_userStopped.load() && (!g_gui.isRunning || !IsDwmHookActive())) ReapplyProcessing();
            UpdateDwmHookSharedConfig();
        } else if (g_dwmHookSdrGamma22.load() && IsDwmHookActive()) {
            UpdateDwmHookSharedConfig();
        }
    }
    // SDR gamma 2.2 through the hook, apply path: the resident DLL may have attached WITHOUT its CreatePixelShader
    // detour — injected during the session by a DLL that predates the arm-only flag (the session held the switch's
    // flag back, and that DLL arms only on the flag itself). The live switch cannot engage through such a DLL: the
    // machine would publish the flag, wait out its timeout and back off, the HDR MHC variants stepped aside meanwhile.
    // One re-injection gives it an armed DLL. (The restore path above restarted the live layers already; a hook that
    // is not resident was started above.)
    // At most once in a row: a DLL that comes up unarmed from our own re-injection cannot arm on this system (a
    // dwmcore it could not resolve, a diagnostic hook level) — another blink at every calibration.exit would not
    // change that. A hook found armed at a later exit clears it. GUI thread (the pipe's commands run there).
    bool cp4Reinjected = false;
    {
        static bool s_reinjectedForUnarmed = false;
        const bool hookResident = !restored && g_dwmHookMode.load() && IsDwmHookActive();
        const bool armed = hookResident && IsDwmHookSdrGammaArmed();
        if (hookResident && armed) s_reinjectedForUnarmed = false;
        if (hookResident && !armed && g_dwmHookSdrGamma22.load() && AnyDxgiMonitorHdr() &&
            !g_sdrGammaHotkeyPaused.load(std::memory_order_acquire) && !g_userStopped.load() &&
            !s_reinjectedForUnarmed) {
            s_reinjectedForUnarmed = true;
            std::cout << "[SDR gamma 2.2] calibration.exit: the resident DWM hook attached without its shader detour; "
                         "re-injecting so the switch can engage" << std::endl;
            ReapplyProcessing();
            cp4Reinjected = true;
        }
    }
    // Desktop gamma waited for the session: catch up with the SDR white level now (debounced re-check).
    if (g_gui.hwndMain) SetTimer(g_gui.hwndMain, SDR_WHITE_CHECK_TIMER_ID, SDR_WHITE_CHECK_DEBOUNCE_MS, nullptr);
    // ...and the Windows tone map + refresh trim + MHC software fallback (held/restored for the session).
    RequestWindowsToneMap(true);
    RequestRefreshTrim();
    RequestMhcFallback();
    // ...and SDR gamma 2.2 through the hook, withdrawn for the session: the live switch engages again (the HDR MHC
    // variants step aside first, then the flag) on a restored snapshot and on the apply path alike. (After the
    // re-injection above the start itself prepares the machine and its attach notice ticks it.)
    if (!cp4Reinjected) TickCp4LiveStateMachine("calibration.exit");
    if (!restored) GuiNotifySettingsChanged(-1);
    result.set("active", JBool(false));
    result.set("restored", JBool(restored));
    // Which displays went back (at their CURRENT index), and any the session captured but could
    // not put back (disconnected, or EDID twins it cannot tell apart). Always present.
    result.set("restored_monitors", restoredMonitors);
    result.set("unrestored", unrestored);
}

// layers.set — toggle the viewing layers of one monitor:mode over the pipe, exactly as the
// interface's switches do (DLC captures them before a run, measures with them OFF, restores after;
// the user should never have to manage corrections around a pipeline run). Params: monitor,
// mode, and any of white_balance / grayscale / desktop_gamma / tonemap (bool; omitted = keep).
//   * white_balance / grayscale / desktop_gamma live in the MHC layer: set the flags, then ONE
//     RegenerateMhcIfActive (BuildMHC2Params bakes all three), like act::MhcSetWhiteBalanceEnabled /
//     act::MhcSetCorrectionGsEnabled. Desktop Gamma also drives the live gamma atomics (act::MhcSetDesktopGamma).
//   * tonemap (HDR) is the shader flag: act::SetTonemap's live update path.
//   * fald is the shader flag of the addressed mode (HDR, or SDR under ACM): act::SetFaldEnabled's path, its checks
//     included — switching it ON needs the mode's panel file to be there, parse, match the mode's transfer and fit the
//     display (CheckFaldPanelFileForPipe); refused otherwise, and then nothing of the call is applied. FALD runs in both
//     engines (the hook in hook mode, else the overlay).
//   * hook mode, running: switching either ON then reconciles the live layers like the GUI's (re-injects the
//     hook when it lacks what the layer needs; waits out a calibration session). OFF only updates the config.
// Result: {monitor_mode, before:{...}, after:{...}, regenerated, profile_name}.
static void LayersJson(const MonitorSettings& s, bool isHDR, JsonValue& out) {
    const MHCSettings& m = isHDR ? s.hdrMHC : s.sdrMHC;
    out.set("white_balance", JBool(m.whiteBalanceEnabled));
    out.set("grayscale", JBool(m.correctionGrayscale.enabled));
    // What is applied, like the other layers: off while the desktop gamma hotkey holds this display off (dgHotkeyOff),
    // although the setting is kept. A client that captures the layers, measures and restores them then restores what
    // was on screen; desktop_gamma=true ends the hotkey's off (DoLayersSet).
    out.set("desktop_gamma", JBool(isHDR && m.desktopGammaEnabled && !m.dgHotkeyOff));
    out.set("tonemap", JBool(isHDR && s.hdrColorCorrection.tonemap.enabled));
    const FaldSettings& fs = isHDR ? s.hdrColorCorrection.fald : s.sdrColorCorrection.fald;   // per mode
    out.set("fald", JBool(fs.enabled));
    out.set("fald_params_path", JStr(WideToUtf8(fs.paramsPath)));
    // Stage bypasses (the interface's stage switches): the stage keeps its settings but is not applied.
    out.set("bypass_3dlut", JBool(isHDR ? s.hdrLutBypass : s.sdrLutBypass));
    out.set("bypass_primaries", JBool(m.bypassPrimaries));
    out.set("bypass_grayscale", JBool(m.bypassGrayscale));
    out.set("refresh_trim", JBool(isHDR && m.refreshTrimEnabled));   // the refresh-rate trim's switch (HDR)
}

static bool CheckFaldPanelFileForPipe(int mon, const std::wstring& path, bool isHDR, const char* what,
                                      uint32_t& transfer, std::string& error);   // below, with runtime.set_fald_params

void DoLayersSet(const JsonValue& p, JsonValue& result, std::string& error) {
    FaldTrace("LayersSet: begin");
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    auto want = [&](const char* name, bool& has, bool& val) -> bool {
        const JsonValue* v = p.find(name);
        if (!v || v->type == JsonValue::Null) { has = false; return true; }
        if (v->type != JsonValue::Bool) {
            error = std::string("invalid parameter: ") + name + " (expected boolean)";
            return false;
        }
        has = true;
        val = v->b;
        return true;
    };
    bool hasWb = false, wb = false, hasGs = false, gs = false, hasDg = false, dg = false,
         hasTm = false, tm = false, hasFd = false, fd = false;
    bool hasBl = false, bl = false, hasBp = false, bp = false, hasBg = false, bg = false;
    bool hasRt = false, rt = false;
    if (!want("refresh_trim", hasRt, rt) || !want("bypass_3dlut", hasBl, bl) ||
        !want("bypass_primaries", hasBp, bp) || !want("bypass_grayscale", hasBg, bg) ||
        !want("white_balance", hasWb, wb) || !want("grayscale", hasGs, gs) ||
        !want("desktop_gamma", hasDg, dg) || !want("tonemap", hasTm, tm) ||
        !want("fald", hasFd, fd)) return;
    if (!isHDR && (hasDg || hasTm || hasRt)) {
        // HDR-only layers; asking to change them in SDR is a client error, asking
        // for them OFF is a harmless no-op (a "disable everything" client). fald is per mode.
        if ((hasDg && dg) || (hasTm && tm) || (hasRt && rt)) {
            error = "desktop_gamma / tonemap / refresh_trim are HDR-only layers";
            return;
        }
        hasDg = hasTm = hasRt = false;
    }
    if (hasFd && fd) {
        // Switching FALD ON takes the interface's checks (act::SetFaldEnabled): a file for the mode, there, parsing,
        // the mode's transfer, a lattice that fits. Checked outside the settings lock (it reads the whole file and takes
        // the lock itself), before anything of this call is applied. A layer already on is left alone (a client
        // re-sending its captured layers must not fail on it).
        std::wstring faldPath;
        bool faldOn = false;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
            const MonitorSettings& ms = g_gui.monitorSettings[mon];
            const FaldSettings& fs = isHDR ? ms.hdrColorCorrection.fald : ms.sdrColorCorrection.fald;
            faldPath = fs.paramsPath;
            faldOn = fs.enabled;
        }
        if (!faldOn) {
            if (faldPath.empty()) {
                error = "fald needs a panel file for this mode (runtime.set_fald_params first)";   // DLC mock: identical text
                return;
            }
            uint32_t transfer = 0;
            if (!CheckFaldPanelFileForPipe(mon, faldPath, isHDR, "the mode's panel file", transfer, error)) return;
        }
    }
    JsonValue before = JObj(), after = JObj();
    bool mhcChanged = false, tmChanged = false, dgChanged = false, profileNamed = false;
    bool lutBypassChanged = false;
    bool refreshTrimChanged = false;
    bool switchedOn = false;       // this call switched the tone mapper or the FALD layer ON
    bool reconcileHook = false;
    MHCSettings prevMhc;           // saved for rollback if RegenerateMhcIfActive fails
    MonitorSettingsPin pin;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
        MonitorSettings& ms = g_gui.monitorSettings[mon];
        MHCSettings& m = isHDR ? ms.hdrMHC : ms.sdrMHC;
        prevMhc = m;
        LayersJson(ms, isHDR, before);
        if (hasWb && m.whiteBalanceEnabled != wb) { m.whiteBalanceEnabled = wb; mhcChanged = true; }
        if (hasGs && m.correctionGrayscale.enabled != gs) {
            m.correctionGrayscale.enabled = gs;
            if (gs && m.correctionGrayscale.points.empty()) {
                if (isHDR) m.correctionGrayscale.initLinearPQ(); else m.correctionGrayscale.initLinear();
            }
            mhcChanged = true;
        }
        // Compare against the effective on-screen state (desktopGammaEnabled && !dgHotkeyOff) so asking for false
        // while the hotkey already holds the display off is a clean no-op that preserves desktopGammaEnabled, while
        // asking for true clears dgHotkeyOff and rebuilds with desktop gamma.
        if (hasDg && ((m.desktopGammaEnabled && !m.dgHotkeyOff) != dg)) {
            m.desktopGammaEnabled = dg;
            m.dgHotkeyOff = false;
            mhcChanged = true;
            dgChanged = true;
        }
        if (hasTm && ms.hdrColorCorrection.tonemap.enabled != tm) {
            ms.hdrColorCorrection.tonemap.enabled = tm;
            tmChanged = true;
            switchedOn |= tm;
        }
        FaldSettings& fs = isHDR ? ms.hdrColorCorrection.fald : ms.sdrColorCorrection.fald;
        if (hasFd && fs.enabled != fd) {   // same propagation as tonemap, for the addressed mode
            fs.enabled = fd;
            tmChanged = true;
            switchedOn |= fd;
        }
        // Stage bypasses: an MHC one rebuilds the profile as its variant (same path as the bits above).
        if (hasBp && m.bypassPrimaries != bp) { m.bypassPrimaries = bp; mhcChanged = true; }
        if (hasBg && m.bypassGrayscale != bg) { m.bypassGrayscale = bg; mhcChanged = true; }
        bool& lutBypass = isHDR ? ms.hdrLutBypass : ms.sdrLutBypass;
        if (hasBl && lutBypass != bl) { lutBypass = bl; lutBypassChanged = true; }
        if (hasRt && m.refreshTrimEnabled != rt) { m.refreshTrimEnabled = rt; refreshTrimChanged = true; }
        profileNamed = !m.profileName.empty();
    }
    FaldTrace("LayersSet: settings updated");
    bool regenerated = false;
    if (mhcChanged && profileNamed) {
        // Without g_monitorSettingsMutex held (RegenerateMhcIfActive snapshots under it).
        const MhcRegenResult regen = RegenerateMhcIfActive(mon, isHDR);
        regenerated = (regen == MhcRegenResult::Installed);
        if (regen == MhcRegenResult::Failed) {
            // Roll back the MHC flags we modified so settings match the profile still on screen.
            {
                std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
                if (mon >= 0 && mon < (int)g_gui.monitorSettings.size()) {
                    MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
                    m.whiteBalanceEnabled = prevMhc.whiteBalanceEnabled;
                    m.correctionGrayscale.enabled = prevMhc.correctionGrayscale.enabled;
                    m.desktopGammaEnabled = prevMhc.desktopGammaEnabled;
                    m.dgHotkeyOff = prevMhc.dgHotkeyOff;
                    m.bypassPrimaries = prevMhc.bypassPrimaries;
                    m.bypassGrayscale = prevMhc.bypassGrayscale;
                }
            }
            error = "the MHC profile could not be rebuilt (imported source file unreadable or install failed); "
                    "the previous profile and MHC layer flags stay intact";
            return;
        }
    }
    if (dgChanged) {
        // Compute global desktop-gamma state across ALL monitors so turning DG off on one monitor
        // does not clobber another monitor that still has desktopGammaEnabled.
        bool anyDg = false;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            for (const auto& s : g_gui.monitorSettings) {
                // (a display the desktop gamma hotkey holds off does not count: act::ToggleDesktopGammaHotkey's rule)
                if (s.hdrMHC.enabled && s.hdrMHC.desktopGammaEnabled && !s.hdrMHC.dgHotkeyOff) { anyDg = true; break; }
            }
        }
        g_userDesktopGammaMode.store(anyDg);
        if (!g_gammaWhitelistActive.load()) g_desktopGammaMode.store(anyDg);
    }
    if (tmChanged) {
        FaldTrace(g_gui.isRunning ? "LayersSet: tm/fald changed, running -> UpdateColorCorrectionLive" : "LayersSet: tm/fald changed, not running");
        if (g_gui.isRunning) {
            UpdateColorCorrectionLive(mon, isHDR);   // tonemap is HDR-only; fald follows the addressed mode
            FaldTrace("LayersSet: after UpdateColorCorrectionLive");
            if (g_dwmHookMode.load()) {
                UpdateDwmHookSharedConfig();
                // Switched on: the hook may lack what it needs for it (no hook resident yet, or the display's
                // FALD panel file was never staged). Reconciled below, as the GUI's switches are. Switched off
                // needs nothing: the shared config carries it.
                reconcileHook = switchedOn;
            } else {
                DwmHookReevaluateOverlay();
            }
            FaldTrace("LayersSet: after reevaluate");
        } else if ((hasTm && tm) || (hasFd && fd)) {
            act::ResumeLiveLayersForPipe();
            FaldTrace("LayersSet: StartProcessing");
            StartProcessing();
        }
    }
    if (tmChanged) RequestWindowsToneMap(false);   // Auto follows the tone map (held while a calibration runs)
    if (mhcChanged || tmChanged) {
        FaldTrace("LayersSet: UpdateMhcFlagsLive");
        UpdateMhcFlagsLive(mon);
        FaldTrace("LayersSet: SaveSettings");
        SaveSettings();
        FaldTrace("LayersSet: UpdateGUIState");
        UpdateGUIState();
        FaldTrace("LayersSet: GuiNotifySettingsChanged");
        GuiNotifySettingsChanged(mon);   // the interface follows the pipe
        FaldTrace("LayersSet: interface notified");
    }
    bool restartForBypass = false;
    if (lutBypassChanged) {
        // As act::SetLutBypass: the hook skips the staged cube (shared config), the overlay restarts without it
        // (below, with the reconcile: both pump messages).
        SaveSettings();
        if (g_gui.isRunning) {
            if (g_dwmHookMode.load()) UpdateDwmHookSharedConfig();
            else restartForBypass = true;
        }
        GuiNotifySettingsChanged(mon);
    }
    if (refreshTrimChanged || (hasRt && rt)) {
        // The switch (persisted), and a fresh read of the DIP either way: a client switching it on after recording a
        // new measurement gets that one. The reconcile swaps the variant now (outside a calibration session; a
        // session holds it until calibration.exit).
        if (refreshTrimChanged) SaveSettings();
        RequestRefreshTrimDipScan();
        ReconcileRefreshTrim("layers.set");
    }
    std::string profileName;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon >= 0 && mon < (int)g_gui.monitorSettings.size()) {
            const MonitorSettings& ms = g_gui.monitorSettings[mon];
            LayersJson(ms, isHDR, after);
            profileName = WideToUtf8((isHDR ? ms.hdrMHC : ms.sdrMHC).profileName);
        }
    }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("before", before);
    result.set("after", after);
    result.set("regenerated", JBool(regenerated));
    result.set("profile_name", JStr(profileName));
    // Last, once nothing indexes `mon` any more: a restart pumps messages while it stops (a display change
    // pumped then may re-attach the settings vector). The reconcile re-injects the hook when it lacks what
    // the layer switched on needs (act::HookStale); during a calibration session it waits for
    // calibration.exit. The switch resumes a Suspend first, as the start above does: the reconcile would
    // stop otherwise.
    if (reconcileHook) {
        act::ResumeLiveLayersForPipe();
        FaldTrace("LayersSet: ReconcileLiveLayers");
        act::ReconcileLiveLayers("layers.set");
    }
    if (lutBypassChanged) {
        if (restartForBypass) RestartLiveLayers();
        act::ReconcileLiveLayers("pipe 3D LUT bypass");
    }
}

void DoDisableAll(const JsonValue& /*p*/, JsonValue& result, std::string& /*error*/) {
    CleanupActiveGsLive();  // revert any in-flight grayscale live preview first
    bool calibActive = false;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        std::lock_guard<std::mutex> ck(g_calibMutex);
        calibActive = g_calib.active;
        // If called inside a calibration session, snapshot any non-entered display before wiping
        // its runtime LUT/shader corrections so calibration.exit(restore_snapshot=true) restores it too.
        if (g_calib.active) {
            const uint64_t nowMs = GetTickCount64();
            for (int i = 0; i < (int)g_gui.monitorSettings.size(); ++i) {
                const std::vector<CalibResolution> res =
                    ResolveCalibCaptures(g_calib.snapshots.Keys(), CalibLiveMonitorsFrom(g_gui.monitorSettings));
                bool already = false;
                for (const auto& r : res) if (r.liveIndex == i) { already = true; break; }
                if (!already) {
                    CalibCapture cap;
                    cap.key.identity = g_gui.monitorSettings[(size_t)i].identity;
                    cap.key.slot = g_gui.monitorSettings[(size_t)i].slot;
                    cap.key.indexAtCapture = i;
                    cap.settings = g_gui.monitorSettings[(size_t)i];
                    cap.capturedAtMs = nowMs;
                    g_calib.snapshots.captures.push_back(std::move(cap));
                }
            }
        }
        for (auto& s : g_gui.monitorSettings) {
            s.sdrPath.clear();
            s.hdrPath.clear();
            s.sdrColorCorrection.primariesEnabled = false;
            s.sdrColorCorrection.grayscale.enabled = false;
            s.hdrColorCorrection.primariesEnabled = false;
            s.hdrColorCorrection.grayscale.enabled = false;
            s.hdrColorCorrection.tonemap.enabled = false;
            s.hdrColorCorrection.fald.enabled = false;
            s.sdrColorCorrection.fald.enabled = false;
        }
    }
    // "All corrections off" includes what the hook draws besides the per-display layers: deband, warmth and the
    // in-DWM analysis view each kept the hook resident and the picture altered after this answered
    // corrections_enabled=false. Outside a calibration only: inside one the session already holds them off
    // (IsCalibrationSessionActive), they are no part of its snapshot, and zeroing them here would lose the user's
    // values for good at calibration.exit.
    if (!calibActive) {
        g_dwmHookDebandStrength.store(0.0f);
        g_dwmHookWarmthKelvin.store(6500.0f);
        g_dwmHookAnalysisMode.store(0);
    }
    // ...and a vendor hardware 3D LUT this process uploaded (the experimental scanout sinks): back to neutral. A no-op
    // unless one was applied.
    ResetAllActiveHwLutSinks(false);
    SaveSettings();
    if (MhcFallbackEngaged()) ReconcileMhcFallback("disable_all");
    ReapplyProcessing();
    RequestWindowsToneMap(false);   // tone mapping went off everywhere: Auto reports the panel's peak
    GuiNotifySettingsChanged(-1);
    result.set("corrections_enabled", JBool(false));
}

void DoMhcSetPrimaries(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    const JsonValue* prim = p.find("primaries");
    if (!prim || prim->type != JsonValue::Obj) { error = "missing parameter: primaries"; return; }
    auto getCoord = [&](const char* k, double& out) -> bool {
        const JsonValue* v = prim->find(k);
        if (!v || v->type != JsonValue::Num || !std::isfinite(v->num)) {
            error = std::string("missing or invalid primaries.") + k;
            return false;
        }
        out = v->num;
        return true;
    };
    double rx, ry, gx, gy, bx, by;
    if (!getCoord("rx", rx) || !getCoord("ry", ry) || !getCoord("gx", gx) ||
        !getCoord("gy", gy) || !getCoord("bx", bx) || !getCoord("by", by)) return;
    auto validXY = [](double x, double y) {
        return x > 0.0 && x < 1.0 && y > 0.001 && y < 1.0 && (x + y) <= 1.0 + 1e-6;
    };
    if (!validXY(rx, ry) || !validXY(gx, gy) || !validXY(bx, by)) {
        error = "primaries chromaticity coordinates out of valid CIE xy bounds";
        return;
    }
    const double area2 = std::fabs((rx - bx) * (gy - by) - (gx - bx) * (ry - by));
    if (area2 < 1e-5) {
        error = "primaries are collinear / degenerate";
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        // Measured DISPLAY primaries; the MHC matrix maps the standard source to these.
        m.customPrimaries.Rx = (float)rx;
        m.customPrimaries.Ry = (float)ry;
        m.customPrimaries.Gx = (float)gx;
        m.customPrimaries.Gy = (float)gy;
        m.customPrimaries.Bx = (float)bx;
        m.customPrimaries.By = (float)by;
        m.primariesEnabled = true;
        // BuildMHC2Params resolves the display primaries through primariesPreset and only
        // reads customPrimaries for the "Custom" slot. Leaving the preset where the GUI last
        // put it (0 = sRGB on a fresh monitor) silently baked sRGB+D65 as the display
        // primaries — an IDENTITY matrix — and ignored both these values and set_white
        // (LG C6 HDR, 2026-09-04: measured primaries stored, profile still identity).
        m.primariesPreset = g_numPresetPrimaries - 1;
    }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("mhc", JObj());
}

void DoMhcSetWhite(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    const JsonValue* xv = p.find("x");
    const JsonValue* yv = p.find("y");
    if (!xv || xv->type != JsonValue::Num || !std::isfinite(xv->num) ||
        !yv || yv->type != JsonValue::Num || !std::isfinite(yv->num)) {
        error = "missing or invalid parameters: x, y";
        return;
    }
    const double x = xv->num, y = yv->num;
    if (!(x > 0.0 && x < 1.0 && y > 0.001 && y < 1.0 && (x + y) <= 1.0 + 1e-6)) {
        error = "white point chromaticity coordinates out of valid CIE xy bounds";
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        m.customPrimaries.Wx = (float)x;
        m.customPrimaries.Wy = (float)y;
        // Ensure white point changes are actually read by BuildMHC2Params (Custom preset + primariesEnabled).
        m.primariesEnabled = true;
        m.primariesPreset = g_numPresetPrimaries - 1;
    }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("mhc", JObj());
}

void DoMhcSetGrayscale(const JsonValue& p, JsonValue& result, std::string& error, bool correction) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        GrayscaleSettings& slot = correction ? m.correctionGrayscale : m.baseGrayscale;
        if (!ApplyGrayscalePayload(slot, p, isHDR, error)) return;
        if (!correction) {
            // Manual base grayscale supersedes any previously imported 1D cube / ICC TRC file.
            m.sourceFilePath.clear();
            m.sourceIs1DCube = false;
            m.hasPerChannelTRC = false;
        }
        result.set("point_count", JNum(slot.pointCount));   // what was stored
    }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("mhc", JObj());
}

// Import a full-resolution 1D .cube as the MHC base grayscale/EOTF correction — the
// path ColourSpace/DisplayCal use via the GUI file-import, now reachable over the pipe
// so DLC can carry a dense per-channel TRC instead of the coarse 10/20/32-point editable table
// (src/grayscale_validate.h), which is far too sparse for a PQ EOTF. Sets sourceFilePath/
// sourceIs1DCube so mhc.apply's BuildMHC2Params loads the cube (Load1DCubeLUT ->
// params.corrR/G/B) and bakes the 4096-entry (HDR) / 1024-entry (SDR) MHC2 LUT directly.
// The matrix is untouched: the cube carries ONLY per-channel tone; set_primaries/set_white
// still own primaries + white. peak_nits feeds the HDR MHC2 luminance metadata (MaxCLL).
void DoMhcSetBaseLut(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    std::wstring rawCube = Utf8ToWide(p.getStr("cube_path"));
    std::wstring cube;
    if (!ipc_val::ValidateLocalDiskPath(rawCube, /*expectDir=*/false, cube, error, "cube_path")) return;
    // Validate up-front so a malformed cube fails here with a clear error, rather than
    // silently falling back to identity at apply time.
    std::vector<float> r, g, b;
    if (!Load1DCubeLUT(cube, r, g, b)) {
        error = "cube_path is not a valid 1D .cube LUT";
        return;
    }
    double peakNits = 0.0;
    if (const JsonValue* pv = p.find("peak_nits"); pv && pv->type != JsonValue::Null) {
        if (pv->type != JsonValue::Num || !std::isfinite(pv->num) || pv->num < 0.0 || pv->num > 10000.0) {
            error = "invalid parameter: peak_nits (expected 0..10000)";
            return;
        }
        peakNits = pv->num;
    }
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        m.sourceFilePath = cube;
        m.sourceIs1DCube = true;
        m.hasPerChannelTRC = false;
        m.baseGrayscale.enabled = true;            // base grayscale now comes from the cube
        if (peakNits > 0.0) m.baseGrayscale.peakNits = (float)peakNits;
    }
    JsonValue mo = JObj();
    mo.set("source_is_1d_cube", JBool(true));
    mo.set("lut_size", JNum((int)r.size()));
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("mhc", mo);
}

// A calibration session holds the live-layer reconcile until calibration.exit (act::LiveLayersBusy), so a profile DLC
// applies to a display Windows cannot reach (mhc_fallback.h: the DWM hook stands in) waited there unseen, and the
// session measured the bare panel as the calibrated one. The pipe brings the hook up itself, as ReapplyProcessing does
// for every other layer it applies; a user Suspend gives way to it, visibly. Outside a session the reconcile does it.
// Running already is not enough: a pipeline that runs for another display's overlay work with no hook work anywhere
// started idle (no injection) or stood the watchdog down (DwmHookIdle), and nothing re-injects for this stage while
// the session holds the reconcile. act::HookStale is the reconcile's own test for exactly that (idle, and a restart
// would inject: DesiredDwmHookStagingSet lists this display); a hook that is resident serves the stage through the
// shared memory, and one lost while it had work is the watchdog's (both: not stale, nothing to do here).
static void BringUpMhcFallbackHookForPipe(int mon, const char* why) {
    if (!IsCalibrationOrLiveEditActive() || !g_dwmHookMode.load()) return;
    MhcFallbackReport r;
    if (!MhcFallbackReportFor(mon, r)) return;
    if (r.state != MhcFallbackState::NotApplied || r.why != MhcFallbackWhy::HookDown) return;
    if (act::LiveLayersSuspended()) {
        act::ResumeLiveLayersForPipe();
        ReconcileMhcFallback(why);   // not suspended any more: the display's stage is a live-layer need
    }
    if (!MhcFallbackWantsLiveLayers(mon)) return;
    if (g_gui.isRunning && !act::HookStale()) return;   // running with the hook resident, or the watchdog's to bring back
    ReapplyProcessing();             // (re)starts the live layers; the injection carries the stage
    ReconcileMhcFallback(why);
}

void DoMhcApply(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    MonitorSettingsPin pin;
    // No `enabled = true` pre-set here: GenerateAndInstallMhcProfile sets it on success, and retires a
    // named-but-disabled old profile (after mhc.remove / calibration.enter) by itself. Pre-setting it
    // opened a window in which the whitelist monitor saw enabled + the REMOVED profile's name + the
    // identity stand-in as default and re-asserted the removed profile; a failed apply also left the
    // removed profile marked active.
    // A pipe apply makes the whole profile live: the interface's stage bypasses for this mode go.
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
        MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        m.bypassPrimaries = m.bypassGrayscale = false;
    }
    // GenerateAndInstallMhcProfile snapshots settings under the mutex internally,
    // so it MUST be called without g_monitorSettingsMutex held.
    if (!GenerateAndInstallMhcProfile(mon, isHDR)) {
        error = "GenerateAndInstallMhcProfile failed";
        return;
    }
    {
        // The profile's "Primaries / Gamma / Peak" metadata labels, as act::MhcInstall computes them; a pipe apply
        // used to leave them describing the previous profile (e.g. "Rec.2020 / PQ / 10000" over a DLC install).
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon >= 0 && mon < (int)g_gui.monitorSettings.size()) {
            MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
            ComputeMhcMetadata(m, isHDR);
        }
    }
    // Pipe handlers run on the GUI thread (WM_CALIB_CMD marshalling): the interface redraws from the settings.
    GuiNotifySettingsChanged(mon);
    UpdateMhcFlagsLive(mon);
    if (!isHDR) {
        ReconcileMhcFallback("mhc.apply");   // keeps maintenance.verify_mhc's fallback field fresh immediately
        BringUpMhcFallbackHookForPipe(mon, "mhc.apply");
    }
    SaveSettings();
    JsonValue m = JObj();
    m.set("applied", JBool(true));
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon >= 0 && mon < (int)g_gui.monitorSettings.size()) {
            const MHCSettings& s = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
            m.set("profile_name", JStr(WideToUtf8(s.profileName)));
        }
    }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("mhc", m);
}

void DoMhcRemove(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    std::wstring oldName;
    float identityPeak = 0.0f;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        oldName = m.profileName;
        identityPeak = MhcIdentityPeakNits(g_gui.monitorSettings[mon], isHDR);
        m.enabled = false;
    }
    // Like the GUI Remove button: associate the identity MHC2 profile FIRST, then disassociate the
    // real one — Windows keeps applying the last associated MHC2 transform after a bare removal
    // (HW-proven 2026-09-03 / 2026-09-23). Done outside the settings lock (file I/O + MSCMS calls).
    std::wstring identityName;
    if (!oldName.empty())
        identityName = ReplaceMhcProfileWithIdentity(mon, isHDR, identityPeak, oldName);
    UpdateMhcFlagsLive(mon);
    if (!isHDR && MhcFallbackEngaged()) ReconcileMhcFallback("mhc.remove");
    SaveSettings();
    GuiNotifySettingsChanged(mon);
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("removed", JBool(true));
    result.set("identity_profile", JStr(WideToUtf8(identityName)));
}

void DoVerifyMhc(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    // Asks Windows (2026-11-17): it used to read only the settings, and said "verified" while Windows applied
    // another display's profile to this one (a shared colour-profile store, mhc_store.h).
    std::wstring expected;
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        // Re-check bounds after re-acquiring the mutex: DoVerifyMhc runs on the pipe thread concurrently with hotplugs.
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) {
            error = "monitor index out of range";
            return;
        }
        const MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        enabled = m.enabled && !m.profileName.empty();
        expected = MhcScanoutName(m);
    }
    DisplayInfo di;
    const bool haveDisplay = GetDisplayInfoForMonitor(mon, di);
    const std::wstring current = haveDisplay ? QueryDisplayDefaultProfile(di.adapterId, di.sourceId, isHDR) : L"";

    MhcStoreSnapshot stores;
    int slot = -1;
    if (haveDisplay && SnapshotMhcStores(stores)) slot = stores.Find(di.adapterId, di.sourceId);
    const bool yields = slot >= 0 && stores.plan[slot].Yields(isHDR);   // another display holds this mode's list
    // When Windows files this display under another monitor's store (e.g. a TV in standby listed first under its
    // source), associations there reach no hardware on this display (mhc_fallback.h): never report Windows verified.
    const bool foreign = slot >= 0 && stores.plan[slot].known && stores.plan[slot].foreign;

    const bool verified = enabled && haveDisplay && !expected.empty() && current == expected && !yields && !foreign;
    result.set("verified", JBool(verified));
    result.set("expected_profile", expected.empty() ? JsonValue() : JStr(WideToUtf8(expected)));
    result.set("windows_default", current.empty() ? JsonValue() : JStr(WideToUtf8(current)));
    JsonValue store = JObj();
    if (slot >= 0) {
        const MhcStoreSlot& s = stores.slots[slot];
        const MhcStoreVerdict& v = stores.plan[slot];
        store.set("key", s.storeKey.empty() ? JsonValue() : JStr(WideToUtf8(s.storeKey)));
        store.set("device", JStr(WideToUtf8(s.storeDevice)));
        store.set("own", JBool(!v.foreign));
        store.set("shared", JBool(!v.sharedWith.empty()));
        store.set("yields", JBool(yields));              // the list of the mode asked about
        store.set("yields_sdr", JBool(v.yieldsSdr));
        store.set("yields_hdr", JBool(v.yieldsHdr));
        store.set("mode", JStr(s.mode == MhcStoreMode::Hdr ? "HDR" : s.mode == MhcStoreMode::Sdr ? "SDR" : "UNKNOWN"));
        // The live monitors sharing it, by DesktopLUT monitor index (queried once).
        int monCount = 0;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            monCount = (int)g_gui.monitors.size();
        }
        std::vector<int> slotOfMonitor((size_t)monCount, -1);
        for (int m = 0; m < monCount; m++) {
            DisplayInfo dm;
            if (GetDisplayInfoForMonitor(m, dm)) slotOfMonitor[(size_t)m] = stores.Find(dm.adapterId, dm.sourceId);
        }
        JsonValue with = JArr();
        for (int j : v.sharedWith) {
            for (int m = 0; m < monCount; m++) {
                if (slotOfMonitor[(size_t)m] == j) {
                    with.arr.push_back(JNum(m));
                    break;
                }
            }
        }
        store.set("shared_with", with);
    }
    result.set("store", slot >= 0 ? store : JsonValue());
    // Software fallback state (mhc_fallback.h, SDR only): null when off or HDR.
    MhcFallbackReport fb;
    if (!isHDR && MhcFallbackReportFor(mon, fb) && fb.state != MhcFallbackState::Off) {
        // The decision reads the hook's acknowledgement when it runs: mhc.apply runs it before dwm.exe has presented
        // the new stage, and the next read is the acknowledgement poll (kAckPollMs) — a verify in between read a
        // stale "not shown" for a profile on screen. Ask the hook now. Only g_dwmInjectMutex is taken (this thread
        // holds no lock here); the decision's own state is left to the poll.
        if (fb.state == MhcFallbackState::Software && !fb.shown)
            fb.shown = MhcFallbackShownNow(fb.state, fb.shown, DwmHookMhcStandingShown(mon, false));
        JsonValue fbj = JObj();
        fbj.set("state", JStr(MhcFallbackStateName(fb.state)));
        fbj.set("why", JStr(MhcFallbackWhyName(fb.why)));
        fbj.set("shown", JBool(fb.shown));
        fbj.set("hardware_profile", fb.hardwareName.empty() ? JsonValue() : JStr(WideToUtf8(fb.hardwareName)));
        result.set("fallback", std::move(fbj));
    } else {
        result.set("fallback", JsonValue());
    }
}

// FALD correction layer, per mode (HDR, and SDR under Windows ACM — 2026-09-14, work guide P7). It runs in both engines:
// the DWM hook in hook mode, the overlay otherwise.
// runtime.set_fald_params {monitor, mode:"HDR"|"SDR", params_path}: the per-panel parameter file (DLC
// `python -m dlc.fald.export`) for that mode, checked as the interface's BROWSE checks it (CheckFaldPanelFileForPipe):
// a local file, a FALD panel file whose transfer matches the mode (PQ file <-> HDR, gamma file <-> SDR), that parses in
// full and whose lattice fits the display — refused otherwise, nothing stored. Re-setting the SAME path bumps reloadSeq
// so a file re-exported in place rebuilds. params_path "" clears the mode's file and switches its layer off
// (act::ClearFaldPanelFile). runtime.fald_debug {monitor, mode,
// debug_mode 0..9}: 0 correct, 1 gain map (white 0, red brighten, blue darken, +-25 %), 2 B_true, 3 B_est, 4 identity passthrough, 5 pedestal term
// x100, 6 per-channel-vs-white influence x100, 7 temporal settling, 8 the black-frame boost's non-black zone map (FLD4 files), 9 the starfield balancing zone map (not persisted); optional ped_mode 0|1 (persisted; the interface's
// FALD PEDESTAL row, COLOUR / WHITE, shared by both modes there: 1 = subtract the panel file's pedestal colour per channel
// (FLD2 and later; a no-op on an FLD1 file), 0 = white pedestal). runtime.fald_dump {monitor, mode, dir}: next frame writes drive/B_true/B_est/
// frame (input) + fald_out (output) dumps to dir (reference comparison against the Python model).
// Each of these also reaches the screen on a static desktop (render thread re-processes the last frame).
static void FaldPropagate(int mon, bool isHDR) {
    FaldTrace("FaldPropagate: begin");
    FaldExemptRefresh(false);   // a view set or ended over the pipe: DesktopLUT's own windows stay readable (fald_exempt.h)
    if (g_gui.isRunning) {
        UpdateColorCorrectionLive(mon, isHDR);
        if (g_dwmHookMode.load()) {
            UpdateDwmHookSharedConfig();
            RequestFaldFullRecompose();   // on: prime the hook's clean copy now; off: clear the corrected pixels
        }
        else DwmHookReevaluateOverlay();
    }
    FaldTrace("FaldPropagate: GuiNotifySettingsChanged");
    GuiNotifySettingsChanged(mon);   // the interface's VIEW / PANEL FILE rows follow the pipe
    FaldTrace("FaldPropagate: end");
}

// The panel-file checks the interface makes (act::SetFaldPanelFile / act::SetFaldEnabled), for the pipe: a FALD panel
// file (FLD1..FLD4) whose transfer matches the mode, that parses in full (tables included) and whose lattice fits the
// display's live frame (FaldPanelFileRefusal; an unknown frame size leaves the lattice to the render path). `what`
// names the file in the error. The first two texts are the DLC mock's, word for word; the mock checks the header only.
static bool CheckFaldPanelFileForPipe(int mon, const std::wstring& path, bool isHDR, const char* what,
                                      uint32_t& transfer, std::string& error) {
    if (path.empty() || !FaldPanelFileTransfer(path, transfer)) {
        error = std::string(what) + " is not a valid FALD panel file";
        return false;
    }
    if (!FaldTransferMatchesMode(transfer, isHDR)) {
        error = std::string("panel file transfer ") + (transfer == FALD_TRANSFER_GAMMA ? "gamma (SDR fit)" : "pq (HDR fit)") +
                " does not match mode " + (isHDR ? "HDR" : "SDR");   // DLC mock: identical text
        return false;
    }
    HMONITOR hm = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon >= 0 && mon < (int)g_gui.monitors.size()) hm = g_gui.monitors[(size_t)mon];
    }
    int w = 0, h = 0;
    if (!FaldMonitorFrameSize(hm, w, h)) w = h = 0;
    std::wstring why;
    const uint32_t refusal = FaldPanelFileRefusal(path, isHDR, w, h, &why);
    if (refusal == DWM_HOOK_FALD_REFUSAL_NONE) return true;
    if (why.rfind(L"FALD: ", 0) == 0) why.erase(0, 6);   // the interface's status prefix
    if (refusal == DWM_HOOK_FALD_REFUSAL_LATTICE) error = std::string(what) + " lattice does not fit the display: " + WideToUtf8(why);
    else error = std::string(what) + " is not a usable FALD panel file: " + WideToUtf8(why);
    return false;
}

void DoSetFaldParams(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    const JsonValue* pv = p.find("params_path");
    if (pv && pv->type == JsonValue::Str && pv->str.empty()) {
        // "" = take the mode's panel file away (act::ClearFaldPanelFile): the layer switches off with it, since a layer
        // left on without a file would come back on with the next one.
        uint32_t gen = 0;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
            FaldSettings& fs = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection.fald : g_gui.monitorSettings[mon].sdrColorCorrection.fald;
            changed = !fs.paramsPath.empty() || fs.enabled;
            fs.paramsPath.clear();
            fs.enabled = false;
        }
        bool live = false;
        if (changed) {
            SaveSettings();
            live = FaldPanelFileChangedLive(mon, isHDR, &gen);   // a resident hook forgets the file (inert with the layer off)
            FaldPropagate(mon, isHDR);
            UpdateMhcFlagsLive(mon);   // as layers.set after a fald flag change
        }
        result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
        result.set("hook_delivery", JStr(live ? "live" : "none"));
        result.set("hook_gen", JNum((double)gen));
        result.set("params_path", JStr(""));
        result.set("transfer", JStr("none"));
        result.set("cleared", JBool(true));
        return;
    }
    std::wstring rawPath = Utf8ToWide(p.getStr("params_path"));
    std::wstring path;
    if (!ipc_val::ValidateLocalDiskPath(rawPath, /*expectDir=*/false, path, error, "params_path")) return;
    // Require a valid FALD panel file (FLD1..FLD4) whose transfer matches the requested mode, which parses in full and
    // whose lattice fits the display (the interface's BROWSE checks).
    uint32_t transfer = 0;
    if (!CheckFaldPanelFileForPipe(mon, path, isHDR, "params_path", transfer, error)) return;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
        FaldSettings& fs = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection.fald : g_gui.monitorSettings[mon].sdrColorCorrection.fald;
        fs.paramsPath = path;
        fs.reloadSeq++;   // same path re-set = "reload the file" (HW 2026-09-13: it did not rebuild before)
    }
    SaveSettings();
    // Hook mode: a resident hook takes the file live (no re-injection: the layer switches between two presents);
    // otherwise the DLL reads it at injection.
    uint32_t gen = 0;
    const bool live = FaldPanelFileChangedLive(mon, isHDR, &gen);
    FaldPropagate(mon, isHDR);
    const bool reinjected = !live && FaldPanelFileChangedReinject();
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    // DWM hook mode: "live" = sent to the resident hook as generation hook_gen — wait for state.get hook.fald_panels
    // [this display + mode].sent_gen == hook_gen with status "applied" (or a failure status: the host then re-injects
    // by itself); "reinject" = the hook was re-injected with the file staged; "none" = no hook to tell.
    result.set("hook_delivery", JStr(live ? "live" : (reinjected ? "reinject" : "none")));
    result.set("hook_gen", JNum((double)gen));
    result.set("params_path", JStr(WideToUtf8(path)));
    result.set("transfer", JStr(transfer == FALD_TRANSFER_GAMMA ? "gamma" : "pq"));
}

void DoFaldDebug(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    const JsonValue* v = p.find("debug_mode");
    const JsonValue* pm = p.find("ped_mode");
    int dbgVal = 0, pedVal = 0;
    const bool hasDbg = v && v->type != JsonValue::Null;
    const bool hasPed = pm && pm->type != JsonValue::Null;
    if (!hasDbg && !hasPed) { error = "missing parameter: debug_mode (0..9) or ped_mode (0|1)"; return; }
    if (hasDbg && (!p.tryGetInt("debug_mode", dbgVal) || dbgVal < 0 || dbgVal > 9)) {
        error = "debug_mode must be an integer 0..9"; return;
    }
    if (hasPed && (!p.tryGetInt("ped_mode", pedVal) || (pedVal != 0 && pedVal != 1))) {
        error = "ped_mode must be 0 or 1"; return;
    }
    MonitorSettingsPin pin;
    unsigned int mode = 0, ped = 0;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
        FaldSettings& fs = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection.fald : g_gui.monitorSettings[mon].sdrColorCorrection.fald;
        if (hasDbg) fs.debugMode = (unsigned int)dbgVal;
        if (hasPed) fs.pedMode = (unsigned int)pedVal;
        mode = fs.debugMode; ped = fs.pedMode;
    }
    if (hasPed) SaveSettings();   // ped_mode is a persisted setting, the debug view is not
    FaldPropagate(mon, isHDR);
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("debug_mode", JNum((double)mode));
    result.set("ped_mode", JNum((double)ped));
    std::wstring pathNow;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon >= 0 && mon < (int)g_gui.monitorSettings.size())
            pathNow = (isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection.fald : g_gui.monitorSettings[mon].sdrColorCorrection.fald).paramsPath;
    }
    result.set("ped_colour_in_file", JBool(FaldPanelFileHasPedColour(pathNow)));   // false = an FLD1 file: ped_mode 1 is a no-op
}

// runtime.fald_temporal {monitor, mode, temporal_mode?, closure?, parity?}: LED lag (shared/fald_temporal.h): temporal_mode
// 0 = off, 3 = the measured panel clock (work guide C13, DLC dlc/fald/paneltime.py) with closure (share of the LED gap
// closed per tick) and parity (-1 unknown / 0 / 1). Persisted per mode like ped_mode (the GUI row sets both modes). The
// first-order modes 1 / 2 (with tau_rise_ms / tau_fall_ms / delay_frames) and the plain-mean parity -2 were removed
// 2026-11-12: a request that sends one is refused, not silently ignored. Error texts are mirrored by the DLC mock word for
// word.
void DoFaldTemporal(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    const JsonValue* tm = p.find("temporal_mode");
    const JsonValue* cl = p.find("closure");
    const JsonValue* pa = p.find("parity");
    for (const char* gone : { "tau_rise_ms", "tau_fall_ms", "delay_frames" })
        if (p.find(gone)) { error = std::string(gone) + " was removed with temporal modes 1 / 2 (only 0 off and 3 panel clock remain)"; return; }
    auto isNum = [](const JsonValue* v) { return v && v->type == JsonValue::Num; };
    if ((tm && tm->type != JsonValue::Null && tm->type != JsonValue::Num) ||
        (cl && cl->type != JsonValue::Null && cl->type != JsonValue::Num) ||
        (pa && pa->type != JsonValue::Null && pa->type != JsonValue::Num)) {
        error = "temporal_mode, closure, and parity must be numbers"; return;
    }
    if (!isNum(tm) && !isNum(cl) && !isNum(pa)) { error = "missing parameter: temporal_mode (0|3), closure (0.05..1) or parity (-1|0|1)"; return; }
    if (isNum(tm) && !(tm->num == 0 || tm->num == 3)) { error = "temporal_mode must be 0 (off) or 3 (panel clock)"; return; }
    if (isNum(cl) && !(cl->num >= FALD_CLOCK_CLOSURE_MIN && cl->num <= FALD_CLOCK_CLOSURE_MAX)) { error = "closure must be 0.05..1"; return; }
    if (isNum(pa) && !(pa->num == -1 || pa->num == 0 || pa->num == 1)) { error = "parity must be -1 (unknown), 0 or 1"; return; }
    unsigned int mode = 0; float closure = FALD_CLOCK_CLOSURE_DEFAULT; int parity = -1;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        FaldSettings& fs = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection.fald : g_gui.monitorSettings[mon].sdrColorCorrection.fald;
        if (isNum(tm)) fs.temporalMode = (unsigned int)tm->num;
        if (isNum(cl)) fs.clockClosure = (float)cl->num;
        if (isNum(pa)) fs.clockParity = (int)pa->num;
        mode = FaldTemporalModeOf(fs.temporalMode);
        closure = fs.clockClosure; parity = fs.clockParity;
    }
    SaveSettings();
    FaldPropagate(mon, isHDR);
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("temporal_mode", JNum((double)mode));
    result.set("closure", JNum((double)closure));
    result.set("parity", JNum((double)parity));
    // the panel clock settles in refreshes (independent of the rate); off = nothing to settle
    result.set("settle_frames_60hz", JNum((double)(mode == FALD_TEMPORAL_PANEL ? FaldPanelClockSettleFrames(closure) : 0u)));
}

// runtime.fald_starfield {monitor, mode, enabled?, auto?, even?, target_gain?, target_sigma?, keep_nits?, even_reach?, cap_nits?,
// strength?, area_lo?, area_hi?, peak_hi?, reach?, nb_lo?, nb_hi?}: starfield balancing (EXPERIMENT, default off; work guide S1,
// reference DLC dlc/fald/starfield.py). Partial updates; persisted per mode (the GUI row sets both modes). Every value
// is validated BEFORE anything is stored; error texts are mirrored by the DLC mock word for word. `lift` was retired
// 2026-10-26 (the starfield only pulls peaks down): a request that still sends it is refused, not silently ignored.
// auto = the interface's STAR TUNING (the numbers in the reply are the STORED ones; state.get fald_star_effective has the
// ones in effect). AUTO governs keep_nits, even_reach, area_lo, area_hi and reach: true with one of them is an error, one of
// them without `auto` switches to CUSTOM (clients older than AUTO keep their numbers), false alone starts CUSTOM from the
// AUTO numbers while the stored five are still the v1 defaults (act::SetFaldStarAuto, as the interface does).
void DoFaldStarfield(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    struct NumKey { const char* name; double lo, hi; bool integer; const char* text; bool governed; };   // governed: by AUTO
    static const NumKey keys[] = {
        { "even", 0.0, 1.0, false, "even must be 0..1", false },
        { "target_gain", 0.05, 2.0, false, "target_gain must be 0.05..2", false },
        { "even_reach", 0.0, (double)FALD_STAR_EVEN_REACH_MAX, true, "even_reach must be an integer 0..12", true },
        { "cap_nits", 0.0, 10000.0, false, "cap_nits must be 0..10000 (0 = none)", false },
        { "strength", 0.0, 1.0, false, "strength must be 0..1", false },
        { "area_lo", 0.0, 1.0e6, false, "area_lo must be 0..1000000 px^2", true },
        { "area_hi", 0.0, 1.0e6, false, "area_hi must be 0..1000000 px^2", true },
        { "peak_hi", 0.0, 10000.0, false, "peak_hi must be 0..10000 (0 = no limit)", false },
        { "reach", 0.0, (double)FALD_STAR_REACH_MAX, true, "reach must be an integer 0..4", true },
        { "nb_lo", 0.0, 1.0, false, "nb_lo must be 0..1", false },
        { "nb_hi", 0.0, 1.0, false, "nb_hi must be 0..1", false },
        { "target_sigma", 0.0, 4.0, false, "target_sigma must be 0..4", false },
        { "keep_nits", 0.0, 10000.0, false, "keep_nits must be 0..10000 (0 = no floor)", true },
    };
    const size_t nKeys = sizeof(keys) / sizeof(keys[0]);
    const JsonValue* en = p.find("enabled");
    if (en && en->type != JsonValue::Bool) { error = "enabled must be a boolean"; return; }
    const JsonValue* au = p.find("auto");
    if (au && au->type != JsonValue::Bool) { error = "auto must be a boolean"; return; }
    if (p.find("lift")) { error = "lift was retired: the starfield only pulls peaks down"; return; }
    const JsonValue* vals[sizeof(keys) / sizeof(keys[0])] = {};
    bool any = (en != nullptr || au != nullptr);
    bool governed = false;
    for (size_t i = 0; i < nKeys; i++) {
        const JsonValue* v = p.find(keys[i].name);
        if (!v || v->type == JsonValue::Null) continue;
        if (v->type != JsonValue::Num || !std::isfinite(v->num)) { error = keys[i].text; return; }
        if (!(v->num >= keys[i].lo && v->num <= keys[i].hi) || (keys[i].integer && v->num != (double)(long long)v->num)) {
            error = keys[i].text; return;
        }
        vals[i] = v; any = true;
        governed = governed || keys[i].governed;
    }
    if (!any) {
        error = "missing parameter: enabled, even, target_gain, target_sigma, keep_nits, even_reach, cap_nits, strength, area_lo, area_hi, peak_hi, reach, nb_lo, nb_hi or auto";
        return;
    }
    if (au && au->b && governed) { error = "auto cannot be combined with keep_nits, even_reach, area_lo, area_hi or reach"; return; }
    // `auto: false` alone may start from the AUTO numbers: this mode's panel file, read outside the settings lock.
    std::wstring factsPath;
    FaldStarPanelFacts facts;
    if (au && !au->b && !governed) {
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            const MonitorSettings& ms = g_gui.monitorSettings[mon];
            factsPath = isHDR ? ms.hdrColorCorrection.fald.paramsPath : ms.sdrColorCorrection.fald.paramsPath;
        }
        facts = act::FaldStarFactsForFile(factsPath);
    }
    FaldStarfieldSettings out;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        FaldSettings& fs = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection.fald : g_gui.monitorSettings[mon].sdrColorCorrection.fald;
        FaldSettings next = fs;
        FaldStarfieldSettings& st = next.star;
        if (en) st.enabled = en->b;
        if (governed) st.autoTune = false;
        else if (au) act::SetFaldStarAuto(next, au->b, fs.paramsPath == factsPath ? facts : FaldStarPanelFacts{});
        float* fdst[] = { &st.even, &st.targetGain, nullptr, &st.capNits, &st.strength, &st.areaLo, &st.areaHi,
                          &st.peakHi, nullptr, &st.nbLo, &st.nbHi, &st.targetSigma, &st.keepNits };
        for (size_t i = 0; i < nKeys; i++) {
            if (!vals[i]) continue;
            if (fdst[i]) *fdst[i] = (float)vals[i]->num;
            else if (i == 2) st.evenReach = (unsigned int)vals[i]->num;
            else st.reach = (unsigned int)vals[i]->num;
        }
        // the pairs must stay ordered after a partial update (the stored partner counts)
        if (st.areaHi < st.areaLo) { error = "area_hi must be >= area_lo"; return; }
        if (st.nbHi < st.nbLo) { error = "nb_hi must be >= nb_lo"; return; }
        FaldStarfieldClamp(st);
        fs.star = st;
        out = st;
    }
    SaveSettings();
    FaldPropagate(mon, isHDR);
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("enabled", JBool(out.enabled));
    result.set("auto", JBool(out.autoTune));
    result.set("even", JNum((double)out.even));
    result.set("target_gain", JNum((double)out.targetGain));
    result.set("target_sigma", JNum((double)out.targetSigma));
    result.set("keep_nits", JNum((double)out.keepNits));
    result.set("even_reach", JNum((double)out.evenReach));
    result.set("cap_nits", JNum((double)out.capNits));
    result.set("strength", JNum((double)out.strength));
    result.set("area_lo", JNum((double)out.areaLo));
    result.set("area_hi", JNum((double)out.areaHi));
    result.set("peak_hi", JNum((double)out.peakHi));
    result.set("reach", JNum((double)out.reach));
    result.set("nb_lo", JNum((double)out.nbLo));
    result.set("nb_hi", JNum((double)out.nbHi));
}

void DoFaldDump(const JsonValue& p, std::shared_ptr<void> clientToken, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    std::wstring rawDir = Utf8ToWide(p.getStr("dir"));
    std::wstring dir;
    if (!ipc_val::ValidateLocalDiskPath(rawDir, /*expectDir=*/true, dir, error, "dir")) return;
    if (!clientToken) { error = "client impersonation token unavailable"; return; }

    if (g_dwmHookMode.load()) {
        if (!RequestDwmHookFaldDump(mon, isHDR, dir, std::move(clientToken), error)) return;
        result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
        result.set("dir", JStr(WideToUtf8(dir)));
        result.set("note", JStr("written by the DWM hook on the next frame the FALD layer runs; look for fald_dump.txt"));
        return;
    }

    bool faldEnabled = false;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
        const FaldSettings& fs = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection.fald
                                       : g_gui.monitorSettings[mon].sdrColorCorrection.fald;
        faldEnabled = fs.enabled && !fs.paramsPath.empty();
    }
    if (!faldEnabled) { error = "FALD layer is not enabled on this monitor/mode"; return; }

    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_monitorsMutex);
        for (auto& ctx : g_monitors) {
            if (ctx.index == mon) {
                // the dump is of the layer that runs, i.e. the monitor's live mode: a request for the other mode would
                // silently dump the wrong settings/file
                if (ctx.isHDREnabled != isHDR) {
                    error = std::string("monitor is in ") + (ctx.isHDREnabled ? "HDR" : "SDR") + ", not " + (isHDR ? "HDR" : "SDR");
                    return;
                }
                if (ctx.faldDumpRequested.load()) { error = "a fald dump is still pending for this monitor"; return; }
                ctx.faldDumpDir = dir;                                            // written before the flag ...
                ctx.faldDumpToken = std::move(clientToken);
                ctx.faldDumpRequireToken = true;
                ctx.faldDumpRequested.store(true, std::memory_order_release);     // ... which publishes it
                ctx.redrawRequested.store(true);                                  // fire on a static desktop too
                found = true; break;
            }
        }
    }
    if (!found) { error = "monitor context not running"; return; }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("dir", JStr(WideToUtf8(dir)));
    result.set("note", JStr("written by the render thread on the next frame the FALD layer runs; look for fald_dump.txt"));
}

// --- Live 3D LUT delivery over the pipe: the bounded wait for the hook's answer ---
// runtime.set_3dlut / clear_3dlut answer "live" as soon as the delivery is SENT. A client (DLC) then measures — and
// during a calibration nothing else ever noticed a delivery the hook refused or never answered (the GUI's own
// fallback re-injection is held while the live layers are busy, which a calibration is): the run read patches through
// the old cube. So the handlers leave an internal marker in their result, and Dispatch — on the pipe's worker thread,
// never the GUI thread (the same shape as hook.set_routing's `_settle_written`) — waits for the hook's answer:
//   applied / cleared  -> "live", after the delivery's full-screen recompose has finished (no read mid-flash)
//   refused / no answer in kLutAckWaitMs -> the old path, a re-injection with the cube staged, marshalled to the GUI
//                         thread as the internal command kLutReinjectMethod; the answer says "reinject", generation 0
const char* const kLutAckMarker = "_lut_ack";
const char* const kLutReinjectMethod = "_internal.lut_reinject";   // never a client's: not a mutating method, so
                                                                   // Dispatch answers a client "unknown method"
const int kLutAckWaitMs = 600;        // the hook answers within a present or two of the recompose (about 150-250 ms)
const int kLutAckPollMs = 15;
const int kLutRecomposeWaitMs = 300;  // the recompose window is up for about 100 ms

void SetLutAckMarker(JsonValue& result, int mon, bool isHDR, uint32_t gen) {
    if (gen == 0 || mon < 0 || mon >= (int)g_gui.monitors.size()) return;
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfo(g_gui.monitors[mon], &mi)) return;   // (GUI thread: the delivery just resolved the same one)
    JsonValue m = JObj();
    m.set("left", JNum((double)mi.rcMonitor.left));
    m.set("top", JNum((double)mi.rcMonitor.top));
    m.set("hdr", JBool(isHDR));
    m.set("gen", JNum((double)gen));
    result.set(kLutAckMarker, m);
}

// Takes the marker out of `result` (it never reaches a client). False = there was none.
bool TakeLutAckMarker(JsonValue& result, int& left, int& top, bool& hdr, uint32_t& gen) {
    for (size_t i = 0; i < result.members.size(); i++) {
        if (result.members[i].first != kLutAckMarker) continue;
        const JsonValue m = result.members[i].second;
        result.members.erase(result.members.begin() + (ptrdiff_t)i);
        const JsonValue* h = m.find("hdr");
        const JsonValue* g = m.find("gen");
        if (!m.tryGetInt("left", left) || !m.tryGetInt("top", top) || !h || h->type != JsonValue::Bool ||
            !g || g->type != JsonValue::Num || !(g->num >= 1.0) || !(g->num <= 4294967295.0))
            return false;
        hdr = h->b;
        gen = (uint32_t)g->num;
        return true;
    }
    return false;
}

void ReplaceResultMember(JsonValue& result, const char* key, JsonValue v) {
    for (auto& kv : result.members)
        if (kv.first == key) { kv.second = std::move(v); return; }
    result.set(key, std::move(v));
}

// GUI thread (kLutReinjectMethod): a live 3D LUT delivery was refused or not answered in time. The re-injection that
// stages the cube, unless the hook's answer arrived meanwhile or a re-injection has already put the wanted set in.
// Allowed during a calibration (the session's own cube swap asked for it): ReapplyProcessing, not the live-layer
// reconcile, which holds while the live layers are busy.
void DoLutLiveReinject(const JsonValue& p, JsonValue& result, std::string& error) {
    int left = 0, top = 0;
    const JsonValue* h = p.find("hdr");
    const JsonValue* g = p.find("gen");
    if (!p.tryGetInt("left", left) || !p.tryGetInt("top", top) || !h || h->type != JsonValue::Bool ||
        !g || g->type != JsonValue::Num || !(g->num >= 1.0) || !(g->num <= 4294967295.0)) {
        error = "internal: malformed live 3D LUT fallback";
        return;
    }
    const uint32_t gen = (uint32_t)g->num;
    const uint32_t st = DwmHookLutAckStatus(left, top, h->b, gen);
    if (st == DWM_HOOK_LUT_ACK_APPLIED || st == DWM_HOOK_LUT_ACK_CLEARED) {
        result.set("reinjected", JBool(false));   // the answer came in while this command was queued
        return;
    }
    // Give the delivery up (a pending one is closed as failed: the injected set names the previous cube again). False
    // = nothing to give up: applied in this very moment, replaced by a later delivery, or gone with a hook that was
    // torn down since — then a hook that is resident with the wanted set already has the cube staged (a display
    // change or the watchdog re-injected meanwhile) and a second re-injection would only blink.
    const bool failedLive = AbandonDwmHookLutDelivery(left, top, h->b, gen);
    if (!failedLive) {
        const uint32_t now = DwmHookLutAckStatus(left, top, h->b, gen);
        if (now == DWM_HOOK_LUT_ACK_APPLIED || now == DWM_HOOK_LUT_ACK_CLEARED) {
            result.set("reinjected", JBool(false));
            return;
        }
    }
    const bool alreadyStaged = !failedLive && g_gui.isRunning && IsDwmHookActive() &&
                               DwmHookResidentWith(DesiredDwmHookStagingSet());
    if (!alreadyStaged) {
        std::cout << "[Calibration IPC] live 3D LUT delivery (gen " << gen << ") "
                  << (st == DWM_HOOK_LUT_ACK_REFUSED ? "refused" : "not acknowledged in time")
                  << ": re-injecting the DWM hook with the cube staged" << std::endl;
        TakeDwmHookLutFallback();   // the full re-injection below stages every display's cube: nothing stays owed
        ReapplyProcessing();
    }
    result.set("reinjected", JBool(true));
}

void DoSet3dlut(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    std::wstring rawCube = Utf8ToWide(p.getStr("cube_path"));
    std::wstring cube;
    if (!ipc_val::ValidateLocalDiskPath(rawCube, /*expectDir=*/false, cube, error, "cube_path")) return;
    {
        std::vector<float> lutData;
        int lutSize = 0;
        if (!LoadLUT(cube, lutData, lutSize)) {
            error = "cube_path is not a valid 3D LUT (.cube or eeColor .txt)";
            return;
        }
    }
    uint32_t liveGen = 0;
    bool live = false;
    {
        MonitorSettingsPin pin;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
            MonitorSettings& ms = g_gui.monitorSettings[mon];
            if (isHDR) ms.hdrPath = cube; else ms.sdrPath = cube;
            (isHDR ? ms.hdrLutBypass : ms.sdrLutBypass) = false;   // a pipe apply makes its cube live
        }
        SaveSettings();
        // A pipe apply resumes suspended live layers, on BOTH paths and before either is chosen: the re-injection
        // path always did (ReapplyProcessing), the live path did not — a pipeline something started while the user
        // had it suspended (a routing swap, a preview) took the cube live and was then stopped by the reconcile below.
        act::ResumeLiveLayersForPipe();
        if (g_gui.isRunning && g_dwmHookMode.load() && IsDwmHookActive() &&
            LutFileChangedLive(mon, isHDR, &liveGen)) {
            live = true;
        } else {
            ReapplyProcessing();
        }
        // The interface shows the pipe-applied path (mutating methods run on the GUI thread, via WM_CALIB_CMD).
        GuiNotifySettingsChanged(mon);
    }
    if (live) act::ReconcileLiveLayers("pipe 3D LUT live");
    JsonValue rt = JObj();
    rt.set("cube_path", JStr(WideToUtf8(cube)));
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("hook_delivery", JStr(live ? "live" : (g_dwmHookMode.load() && g_gui.isRunning ? "reinject" : "none")));
    result.set("hook_gen", JNum((double)liveGen));
    result.set("runtime", rt);
    if (live) SetLutAckMarker(result, mon, isHDR, liveGen);   // Dispatch waits for the hook's answer off this thread
}

// hook.set_routing {action: swap|confirm|clear|assign|identify, monitor?, entries?} — see BuildHookStateJson.
// identify: run an identity-beacon session (blocking, <= DWM_HOOK_BEACON_MAX_MS) and report the
//       routing it produced; no re-injection.
// swap: the monitor's position and its single same-size/same-bpc twin's exchange every recorded
//       context, then re-inject (the DLL honours the pins). confirm: mark the current assignment
//       meter-verified (no re-inject). clear: delete the file and re-inject (a fresh roll).
//       assign: explicit {ctx,left,top} list for rigs with more than one twin.
void DoHookSetRouting(const JsonValue& p, JsonValue& result, std::string& error) {
    std::string action = p.getStr("action");
    bool reinject = false;
    if (action == "confirm") {
        DwmHookRouting r = ReadDwmHookRouting();
        if (!r.present) { error = "no hook routing state to confirm (the hook has not assigned any context yet)"; return; }
        if (r.stale) { error = "hook routing state is stale (dwm.exe restarted) - re-check before confirming"; return; }
        r.confirmed = true;
        if (!WriteDwmHookRouting(r)) { error = "failed to rewrite the hook routing file"; return; }
    } else if (action == "clear") {
        if (!ClearDwmHookRouting()) { error = "failed to delete the hook routing file"; return; }
        reinject = true;
    } else if (action == "identify") {
        if (!g_dwmHookMode.load() || !g_gui.isRunning) { error = "DWM hook mode is not running"; return; }
        if (!DwmHookHasTwinMonitors()) { error = "no indistinguishable twin monitors - nothing to identify"; return; }
        RunDwmHookBeaconBlocking(g_gui.hwndMain, "hook.set_routing identify");
    } else if (action == "swap") {
        int mon = -1;
        if (!p.tryGetInt("monitor", mon)) { error = "missing or invalid parameter: monitor"; return; }
        int left = 0, top = 0;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            if (mon < 0 || mon >= (int)g_gui.monitors.size()) { error = "monitor index out of range"; return; }
            MONITORINFO info = { sizeof(info) };
            if (!GetMonitorInfo(g_gui.monitors[mon], &info)) { error = "GetMonitorInfo failed"; return; }
            left = info.rcMonitor.left;
            top = info.rcMonitor.top;
        }
        DwmHookRouting r = ReadDwmHookRouting();
        if (!r.present) { error = "no hook routing state to swap (the hook has not assigned any context yet)"; return; }
        if (r.stale) { error = "hook routing state is stale (dwm.exe restarted) - re-inject first"; return; }
        std::wstring err = SwapDwmHookRouting(r, left, top);
        if (!err.empty()) { error = WideToUtf8(err); return; }
        r.confirmed = false;
        if (!WriteDwmHookRouting(r)) { error = "failed to rewrite the hook routing file"; return; }
        reinject = true;
    } else if (action == "assign") {
        const JsonValue* ev = p.find("entries");
        if (!ev || ev->type != JsonValue::Arr || ev->arr.empty()) { error = "missing parameter: entries"; return; }
        DwmHookRouting r = ReadDwmHookRouting();
        if (!r.present) { error = "no hook routing state to assign (the hook has not assigned any context yet)"; return; }
        if (r.stale) { error = "hook routing state is stale (dwm.exe restarted) - re-inject first"; return; }
        for (const auto& item : ev->arr) {
            std::string ctx = item.getStr("ctx");
            if (ctx.size() > 2 && ctx[0] == '0' && (ctx[1] == 'x' || ctx[1] == 'X')) ctx = ctx.substr(2);
            for (auto& ch : ctx) ch = (char)tolower((unsigned char)ch);
            int left = 0, top = 0;
            if (ctx.empty() || !item.tryGetInt("left", left) || !item.tryGetInt("top", top)) {
                error = "each entry needs ctx, left, top"; return;
            }
            bool onTopology = false;
            for (const auto& m : r.monitors)
                if (m.left == left && m.top == top) { onTopology = true; break; }
            if (!onTopology) { error = "position is not in the hook's recorded topology: " + ctx; return; }
            bool found = false;
            for (auto& e : r.entries) {
                if (e.ctx != ctx) continue;
                e.left = left;
                e.top = top;
                found = true;
            }
            if (!found) { error = "unknown context " + ctx; return; }
        }
        r.confirmed = false;
        if (!WriteDwmHookRouting(r)) { error = "failed to rewrite the hook routing file"; return; }
        reinject = true;
    } else {
        error = "unknown action (swap|confirm|clear|assign|identify)";
        return;
    }
    size_t written = 0;
    if (reinject) {
        // Eject + re-inject on the GUI thread; the bounded 3s settlement poll runs on the pipe
        // worker thread in Dispatch() so we never Sleep() on the GUI message loop.
        written = ReadDwmHookRouting().entries.size();
        ReapplyProcessing();
        reinject = g_gui.isRunning.load();   // nothing to re-inject when no correction is active
    }
    result.set("hook", BuildHookStateJson());
    result.set("reinjected", JBool(reinject));
    if (reinject) result.set("_settle_written", JNum((double)written));
}

void DoClear3dlut(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    uint32_t liveGen = 0;
    bool live = false;
    bool stopOnly = false;   // the cube was the last live-layer need: stop, deliver nothing
    {
        MonitorSettingsPin pin;
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            if (mon < 0 || mon >= (int)g_gui.monitorSettings.size()) { error = "monitor index out of range"; return; }
            MonitorSettings& ms = g_gui.monitorSettings[mon];
            if (isHDR) ms.hdrPath.clear(); else ms.sdrPath.clear();
        }
        SaveSettings();
        // The cube was the last live-layer need: nothing is delivered. The reconcile stops the live layers (the hook
        // is ejected), and the answer says so — "none", generation 0. It used to send a live clear first and answer
        // "live" with a generation the hook, ejected a moment later, never acknowledged, leaving the delivery's
        // 150 ms recompose to flash over a desktop nothing shades any more. (Never during a calibration or a live
        // edit — the live layers are busy then, the reconcile would only defer — so that case goes live as before.)
        // (act::LiveLayersBusy with this function's own settings pin left out: the pin is released before the
        // reconcile runs, below.)
        const bool busyElsewhere = IsProcessingTransitionActive() || g_monitorSettingsPins > 1 ||
                                   g_mhcEditDialogOpen.load() || IsCalibrationOrLiveEditActive();
        stopOnly = !LiveLayersNeeded() && !busyElsewhere;
        if (stopOnly) {
            // decided; the reconcile runs once the pin is gone
        } else if (g_gui.isRunning && g_dwmHookMode.load() && IsDwmHookActive() &&
                   LutFileChangedLive(mon, isHDR, &liveGen)) {
            live = true;
        } else {
            ReapplyProcessing();
        }
        GuiNotifySettingsChanged(mon);
    }
    if (stopOnly) {
        act::ReconcileLiveLayers("pipe 3D LUT clear");
        result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
        result.set("hook_delivery", JStr("none"));
        result.set("hook_gen", JNum(0.0));
        result.set("runtime", JObj());
        return;
    }
    if (live) act::ReconcileLiveLayers("pipe 3D LUT clear live");
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("hook_delivery", JStr(live ? "live" : (g_dwmHookMode.load() && g_gui.isRunning ? "reinject" : "none")));
    result.set("hook_gen", JNum((double)liveGen));
    result.set("runtime", JObj());
    if (live) SetLutAckMarker(result, mon, isHDR, liveGen);   // Dispatch waits for the hook's answer off this thread
}

// Runtime (shader) grayscale tweak = DesktopLUT's main-GUI grayscale-correction
// path (ColorCorrectionSettings.grayscale). This is the fast PROXY tier for the
// GS+WB final tweak: DLC iterates it without an ICC re-bake, then bakes the
// converged values into the editable MHC grayscale/WB controls. Payload mirrors
// the MHC grayscale shape (point_count / points / deviations{r,g,b}), wrapped in
// a "grayscale_tweak" object. The per-channel deviations carry both grayscale
// tracking (their shape) and white balance (their DC component).
void DoSetGrayscaleTweak(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    const JsonValue* tweak = p.find("grayscale_tweak");
    if (!tweak || tweak->type != JsonValue::Obj) { error = "missing parameter: grayscale_tweak"; return; }
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        ColorCorrectionSettings& cc = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection
                                            : g_gui.monitorSettings[mon].sdrColorCorrection;
        if (!ApplyGrayscalePayload(cc.grayscale, *tweak, isHDR, error)) return;  // sets enabled = true
    }
    SaveSettings();
    ReapplyProcessing();
    GuiNotifySettingsChanged(mon);
    JsonValue rt = JObj();
    rt.set("grayscale_tweak", JBool(true));  // enabled
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("runtime", rt);
}

void DoDisableGrayscaleTweak(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        ColorCorrectionSettings& cc = isHDR ? g_gui.monitorSettings[mon].hdrColorCorrection
                                            : g_gui.monitorSettings[mon].sdrColorCorrection;
        cc.grayscale.enabled = false;
    }
    SaveSettings();
    ReapplyProcessing();
    GuiNotifySettingsChanged(mon);
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("runtime", JObj());
}

// --- Correction-grayscale live preview handlers (see GsLiveState above) -------

// mhc.grayscale_live_begin {monitor, mode}: engage the live-edit preview. Spins up
// the overlay if needed, puts an identity profile on scanout and has the overlay apply
// the profile the commit will install (mhc_preview.h: the same matrix and LUT entries,
// the live curve composed in), so what the meter reads IS the bake. Caches the
// pre-begin correctionGrayscale for revert. Needs an installed profile for the mode.
void DoGrayscaleLiveBegin(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    // Don't double-drive the preview if a human has an editor open.
    if (g_mhcEditDialogOpen.load() || MhcPreviewActive() || act::GsEditActive() || act::MhcEditActive()) {
        error = "an MHC editor is already open in the GUI";
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        auto it = g_gsLive.find({mon, isHDR});
        if (it != g_gsLive.end() && it->second.active) {
            error = "grayscale live preview already active for this monitor/mode";
            return;
        }
    }

    // `mon` indexes monitorSettings after EnsureProcessingForPreview's message pumps: a display
    // change pumped meanwhile must not re-attach the vector underneath (deferred instead).
    MonitorSettingsPin pin;
    bool startedForPreview = false, startedOverlayForPreview = false;
    if (!ReadyMhcPreviewDisplay(mon, isHDR, startedForPreview, startedOverlayForPreview)) {
        StopGsLiveProcessing(startedForPreview, startedOverlayForPreview);
        error = "live preview not available (monitor mode does not match, or the overlay could not start)";
        return;
    }

    GsLiveState st;
    st.active = true;
    st.startedForPreview = startedForPreview;
    st.startedOverlayForPreview = startedOverlayForPreview;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        const MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        st.savedCorrectionGs = m.correctionGrayscale;  // for cancel/abort restore
    }
    std::wstring why;
    if (!BeginMhcPreview(mon, isHDR, st.preview, &why)) {
        StopGsLiveProcessing(startedForPreview, startedOverlayForPreview);
        error = "live preview unavailable: " + WideToUtf8(why);
        return;
    }
    // Suppress MHC profile monitoring, re-attach and the desktop gamma follow for the edit.
    g_mhcEditDialogOpen.store(true);
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        g_gsLive[{mon, isHDR}] = std::move(st);
    }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("preview", JBool(true));
}

// mhc.grayscale_set_live {monitor, mode, grayscale:{point_count,points,deviations}}:
// the per-patch nudge. Applies the payload to correctionGrayscale and recomposes the
// preview; returns once the profile the commit would install with it is on screen.
void DoGrayscaleSetLive(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    const JsonValue* gs = p.find("grayscale");
    if (!gs || gs->type != JsonValue::Obj) { error = "missing parameter: grayscale"; return; }
    MhcPreviewSession preview;
    GrayscaleSettings curve;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        auto it = g_gsLive.find({mon, isHDR});
        if (it == g_gsLive.end() || !it->second.active) {
            error = "no active grayscale live preview (call mhc.grayscale_live_begin first)";
            return;
        }
        MHCSettings& m = isHDR ? g_gui.monitorSettings[mon].hdrMHC : g_gui.monitorSettings[mon].sdrMHC;
        if (!ApplyGrayscalePayload(m.correctionGrayscale, *gs, isHDR, error)) return;  // sets enabled = true
        preview = it->second.preview;
        curve = m.correctionGrayscale;
    }
    // Outside the lock: the hook's wait pumps messages. With the hook the change shows at its next present and after
    // the recomposition it requested (a static patch included): the meter must not read before that.
    UpdateMhcPreview(preview, curve);
    if (!WaitMhcPreviewShown(preview, 1500)) {
        error = "the live preview did not reach the screen (the DWM hook stopped presenting)";
        return;
    }
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
}

// mhc.grayscale_commit {monitor, mode}: the editor's "OK" — bake correctionGrayscale
// into the ICC, leave it toggled on, tear down the preview. Tolerates a commit with no
// matching begin (no-op).
void DoGrayscaleCommit(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    GsLiveState st; bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        auto it = g_gsLive.find({mon, isHDR});
        if (it != g_gsLive.end()) { st = it->second; g_gsLive.erase(it); found = true; }
    }
    // baked = the edit is in the INSTALLED profile: false without a live session, and false when the
    // profile could not be rebuilt (e.g. its imported source file is unreadable) — DLC must not measure
    // a correction that is only in the settings.
    const bool baked = found && FinishGsLive(mon, isHDR, st, /*bake=*/true);
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("baked", JBool(baked));
}

// mhc.grayscale_cancel {monitor, mode}: abort without baking — restore the pre-begin
// correctionGrayscale and regenerate to the vanilla core ICM, tear down the preview.
// Tolerates a cancel with no matching begin (no-op).
void DoGrayscaleCancel(const JsonValue& p, JsonValue& result, std::string& error) {
    int mon; bool isHDR;
    if (!ParseMonitorMode(p, mon, isHDR, error)) return;
    GsLiveState st; bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        auto it = g_gsLive.find({mon, isHDR});
        if (it != g_gsLive.end()) { st = it->second; g_gsLive.erase(it); found = true; }
    }
    if (found) FinishGsLive(mon, isHDR, st, /*bake=*/false);
    result.set("monitor_mode", JStr(MonitorModeKey(mon, isHDR)));
    result.set("canceled", JBool(found));
}

bool IsMutatingMethod(const std::string& m) {
    return m == "calibration.enter" || m == "calibration.exit" ||
           m == "corrections.disable_all" || m == "layers.set" || m.rfind("mhc.", 0) == 0 ||
           m.rfind("runtime.", 0) == 0 ||  // set_3dlut / clear_3dlut / *_grayscale_tweak
           m.rfind("hook.", 0) == 0;       // set_routing (re-injects => GUI thread)
}

// Pipe worker thread: one bounded wait that the server's stop event cuts short. True = the server is stopping.
static bool PipeWaitOrStopped(int ms) {
    if (g_stopEvent) return WaitForSingleObject(g_stopEvent, (DWORD)ms) == WAIT_OBJECT_0;
    Sleep((DWORD)ms);
    return false;
}

// Pipe worker thread: runs one command on the GUI thread (WM_CALIB_CMD) and waits for it, exactly as Dispatch does
// for a client's mutating method. False = it did not complete (`error` says why; the outcome is then unknown).
static bool RunGuiCommandFromPipe(const std::string& method, const JsonValue& params, JsonValue& result, std::string& error) {
    if (!g_gui.hwndMain) { error = "GUI window not available"; return false; }
    auto call = std::make_shared<CalibGuiCall>();
    call->method = method;
    call->params = params;
    uint64_t id;
    {
        std::lock_guard<std::mutex> lk(g_guiCallsMutex);
        id = g_nextGuiCallId++;
        g_guiCalls[id] = call;
    }
    DWORD w = WAIT_FAILED;
    const bool posted = call->doneEvent && PostMessageW(g_gui.hwndMain, WM_CALIB_CMD, (WPARAM)id, 0);
    if (posted) {
        HANDLE waits[2] = { call->doneEvent, g_stopEvent };
        w = WaitForMultipleObjects(g_stopEvent ? 2 : 1, waits, FALSE, kGuiTimeoutMs);
    }
    {
        std::lock_guard<std::mutex> lk(g_guiCallsMutex);   // a still-queued WM_CALIB_CMD finds nothing and runs nothing
        g_guiCalls.erase(id);
    }
    if (call->done.load(std::memory_order_acquire)) {
        result = std::move(call->result);
        error = call->error;
        return error.empty();
    }
    if (!posted) error = "GUI thread did not accept the command";
    else if (w == WAIT_OBJECT_0 + 1) error = "calibration control was disarmed";
    else error = "GUI thread did not respond in time";
    return false;
}

// Pipe worker thread, after runtime.set_3dlut / clear_3dlut answered "live" (see kLutAckMarker): the hook's answer on
// delivery `gen`, waited for at most kLutAckWaitMs. Rewrites `hook_delivery` / `hook_gen` in `result` when the
// delivery did not go through live, and sets `error` only when the cube's state is left unknown.
static void SettleLiveLutDelivery(int left, int top, bool hdr, uint32_t gen, JsonValue& result, std::string& error) {
    uint32_t st = DWM_HOOK_LUT_ACK_NONE;
    for (int waited = 0; waited < kLutAckWaitMs; waited += kLutAckPollMs) {
        st = DwmHookLutAckStatus(left, top, hdr, gen);
        if (st != DWM_HOOK_LUT_ACK_NONE) break;
        if (PipeWaitOrStopped(kLutAckPollMs)) return;   // the server is stopping: answer what is known
    }
    if (st == DWM_HOOK_LUT_ACK_NONE) st = DwmHookLutAckStatus(left, top, hdr, gen);   // the last poll's sleep counts too

    bool appliedLive = (st == DWM_HOOK_LUT_ACK_APPLIED || st == DWM_HOOK_LUT_ACK_CLEARED);
    if (!appliedLive) {
        // Refused, or no answer in time (a display that presents nothing: off, occluded, a game's in VRR passthrough;
        // or a hook that is not well): the re-injection with the cube staged, on the GUI thread. Allowed during a
        // calibration: this is the session's own cube swap.
        JsonValue fp = JObj();
        fp.set("left", JNum((double)left));
        fp.set("top", JNum((double)top));
        fp.set("hdr", JBool(hdr));
        fp.set("gen", JNum((double)gen));
        JsonValue fr = JObj();
        std::string ferr;
        if (!RunGuiCommandFromPipe(kLutReinjectMethod, fp, fr, ferr)) {
            error = "the DWM hook did not acknowledge the live 3D LUT delivery and the fallback re-injection did not "
                    "complete (" + ferr + "); re-read state";
            return;
        }
        const JsonValue* re = fr.find("reinjected");
        if (re && re->type == JsonValue::Bool && re->b) {
            const bool hookRuns = g_dwmHookMode.load() && g_gui.isRunning.load();
            ReplaceResultMember(result, "hook_delivery", JStr(hookRuns ? "reinject" : "none"));
            ReplaceResultMember(result, "hook_gen", JNum(0.0));
            return;
        }
        appliedLive = true;   // the hook's answer arrived while the fallback was queued: live after all
    }
    // Applied: the delivery's one full-screen recompose (a 1/255-alpha topmost window for about 100 ms) may still be
    // up. Hand the answer back once it is down, so a meter read never starts inside the flash.
    for (int waited = 0; waited < kLutRecomposeWaitMs && DesktopRecomposePending(); waited += kLutAckPollMs)
        if (PipeWaitOrStopped(kLutAckPollMs)) return;
}

// ===========================================================================
// Dispatch
// ===========================================================================
std::string Dispatch(const std::string& request) {
    JsonValue root;
    try {
        JsonParser parser(request);
        root = parser.parse();
    } catch (const std::exception& e) {
        return ErrResponse(std::string("invalid JSON: ") + e.what());
    } catch (...) {
        return ErrResponse("invalid JSON request");
    }
    if (root.type != JsonValue::Obj) return ErrResponse("request must be a JSON object");

    std::string method = root.getStr("method");
    if (method.empty()) return ErrResponse("missing method");
    const JsonValue* paramsPtr = root.find("params");
    JsonValue emptyParams = JObj();
    const JsonValue& params = (paramsPtr && paramsPtr->type == JsonValue::Obj) ? *paramsPtr : emptyParams;

    JsonValue result = JObj();
    std::string error;

    try {
        if (method == "state.get") {
            HandleStateGet(result);
        } else if (method == "calibration.status") {
            HandleCalibStatus(result);
        } else if (method == "windows.query_profiles") {
            HandleQueryProfiles(params, result);
        } else if (method == "windows.query_gamma_ramp") {
            HandleQueryGammaRamp(params, result);
        } else if (method == "windows.query_monitors") {
            HandleQueryMonitors(params, result);
        } else if (method == "windows.set_hdr") {
            HandleSetHdr(params, result, error);  // off-thread DisplayConfig flip
        } else if (method == "maintenance.verify_mhc") {
            DoVerifyMhc(params, result, error);  // read-only, safe off the GUI thread
        } else if (IsMutatingMethod(method)) {
            if (t_clientPipe)
                std::cerr << "[Calibration IPC] " << method << " from "
                          << ipc_client::PipeClientDescription(t_clientPipe) << std::endl;
            if (!g_gui.hwndMain) {
                error = "GUI window not available";
            } else {
                auto call = std::make_shared<CalibGuiCall>();
                call->method = method;
                call->params = params;
                if (method == "runtime.fald_dump" && t_clientPipe)
                    call->clientToken = DuplicatePipeClientToken(t_clientPipe);
                uint64_t id;
                {
                    std::lock_guard<std::mutex> lk(g_guiCallsMutex);
                    id = g_nextGuiCallId++;
                    g_guiCalls[id] = call;
                }
                DWORD w = WAIT_FAILED;
                const bool posted = call->doneEvent &&
                                    PostMessageW(g_gui.hwndMain, WM_CALIB_CMD, (WPARAM)id, 0);
                if (posted) {
                    HANDLE waits[2] = { call->doneEvent, g_stopEvent };
                    w = WaitForMultipleObjects(g_stopEvent ? 2 : 1, waits, FALSE, kGuiTimeoutMs);
                }
                {
                    // From here on a still-queued WM_CALIB_CMD finds nothing and runs nothing.
                    std::lock_guard<std::mutex> lk(g_guiCallsMutex);
                    g_guiCalls.erase(id);
                }
                if (call->done.load(std::memory_order_acquire)) {
                    result = std::move(call->result);
                    error = call->error;
                    // For hook.set_routing after re-injection, poll the file-based routing settle
                    // off the GUI thread (up to 3s, abortable on g_stopEvent).
                    if (error.empty() && method == "hook.set_routing") {
                        const JsonValue* sw = result.find("_settle_written");
                        if (sw && sw->type == JsonValue::Num) {
                            const size_t written = (size_t)(std::max)(0.0, sw->num);
                            const std::string action = params.getStr("action");
                            for (int i = 0; i < 60; ++i) {
                                if (g_stopEvent && WaitForSingleObject(g_stopEvent, 50) == WAIT_OBJECT_0) break;
                                if (!g_stopEvent) Sleep(50);
                                DwmHookRouting now = ReadDwmHookRouting();
                                if (!now.present) continue;
                                bool settled = (action == "clear") ? !now.entries.empty() : now.entries.size() >= written;
                                for (const auto& e : now.entries) {
                                    if (e.method == "order" && action != "clear") settled = false;
                                    if (e.method == "provisional") settled = false;
                                }
                                if (settled) break;
                            }
                            // Rebuild response without internal _settle_written marker
                            JsonValue clean = JObj();
                            clean.set("hook", BuildHookStateJson());
                            clean.set("reinjected", JBool(true));
                            result = std::move(clean);
                        }
                    }
                    // runtime.set_3dlut / clear_3dlut sent a cube to the resident hook live: wait, bounded and off
                    // the GUI thread, for the hook's answer (see kLutAckMarker). The marker never reaches the client.
                    int ackLeft = 0, ackTop = 0;
                    bool ackHdr = false;
                    uint32_t ackGen = 0;
                    if (TakeLutAckMarker(result, ackLeft, ackTop, ackHdr, ackGen) && error.empty())
                        SettleLiveLutDelivery(ackLeft, ackTop, ackHdr, ackGen, result, error);
                } else if (!posted) {
                    error = "GUI thread did not accept the command";
                } else if (w == WAIT_OBJECT_0 + 1) {
                    // Disarmed. Not started = never runs; already running (nested in a pumping
                    // GUI handler) = finishes into the call it co-owns. Unknown either way.
                    error = "calibration control was disarmed (the command may not have run; re-read state)";
                } else {
                    // Still running on the GUI thread (it keeps its own reference) or never
                    // reached: the outcome is unknown, so say so rather than report success.
                    error = "GUI thread did not respond in time (the command may still complete; re-read state)";
                }
            }
        } else {
            error = "unknown method: " + method;
        }
    } catch (const std::exception& e) {
        error = std::string("exception: ") + e.what();
    } catch (...) {
        error = "unhandled exception";
    }

    return error.empty() ? OkResponse(result) : ErrResponse(error);
}

// ===========================================================================
// Pipe server
// ===========================================================================
HANDLE g_serverThread = nullptr;

bool FlagFileArmsCalibration() {
    wchar_t path[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    std::wstring p(path, len);
    const size_t slash = p.find_last_of(L"\\/");
    const std::wstring dir = (slash != std::wstring::npos) ? p.substr(0, slash + 1) : L"";
    const std::wstring flag = dir + L"DesktopLUT_Calibration.flag";
    const DWORD attrs = GetFileAttributesW(flag.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

bool ServerEnabled() {
    // In-app toggle (Settings / tray) — deliberate per-session consent (never persisted across restarts).
    if (g_calibrationControlEnabled.load()) return true;
#if defined(_DEBUG) || defined(DLUT_HOOK_TESTING)
    // Dev/test-only env var arming (disabled in Release so an unelevated process cannot arm the pipe
    // via HKCU\Environment for the next elevated launch).
    wchar_t env[8] = {0};
    DWORD n = GetEnvironmentVariableW(L"DESKTOPLUT_CALIBRATION", env, 8);
    if (n > 0 && n < 8) {
        if (wcscmp(env, L"1") == 0 || _wcsicmp(env, L"true") == 0 ||
            _wcsicmp(env, L"yes") == 0 || _wcsicmp(env, L"on") == 0) return true;
    }
#endif
    return FlagFileArmsCalibration();
}

// Build a protected DACL granting least-privilege pipe client access to the current user (no WRITE_DAC,
// WRITE_OWNER, or FILE_CREATE_PIPE_INSTANCE), full control to SYSTEM, and a Medium-integrity Mandatory Label
// so Low-integrity/AppContainer tokens are blocked at the kernel boundary before connecting.
PSECURITY_DESCRIPTOR BuildLocalUserSd() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return nullptr;
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    std::vector<BYTE> buf(len ? len : 1);
    LPWSTR sidStr = nullptr;
    if (len && GetTokenInformation(token, TokenUser, buf.data(), len, &len)) {
        PTOKEN_USER tu = (PTOKEN_USER)buf.data();
        ConvertSidToStringSidW(tu->User.Sid, &sidStr);
    }
    CloseHandle(token);
    if (!sidStr) return nullptr;
    // 0x0012019B = FILE_READ_DATA|FILE_WRITE_DATA|FILE_READ_ATTRIBUTES|FILE_WRITE_ATTRIBUTES|FILE_READ_EA|FILE_WRITE_EA|READ_CONTROL|SYNCHRONIZE
    // S:(ML;;NWNR;;;ME) blocks Low-integrity / AppContainer both from writing AND from holding read-only opens.
    std::wstring sddl = L"D:P(A;;0x0012019B;;;" + std::wstring(sidStr) + L")(A;;GA;;;SY)S:(ML;;NWNR;;;ME)";
    LocalFree(sidStr);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        return nullptr;
    return sd;
}

// ---- Overlapped pipe I/O with deadlines -------------------------------------
// The pipe is a single instance, so a client that connects and then stalls (never sends its line,
// never reads the reply — e.g. a DLC call that timed out and orphaned its connection) used to wedge
// the server for good: blocking ReadFile/WriteFile, FlushFileBuffers waiting for a reader, and a Stop
// whose self-connect failed with ERROR_PIPE_BUSY. Every wait below is bounded and also ends on the
// stop event.
constexpr DWORD kRequestReadDeadlineMs = 15000;   // the client writes its line right after connecting
constexpr DWORD kReplyWriteDeadlineMs  = 15000;
constexpr DWORD kClientCloseWaitMs     = 5000;    // the client closes after reading its reply line

enum class IoResult { Done, Failed, TimedOut, Stopped };

// Waits for an overlapped operation that was just started (`started` = its return value).
IoResult FinishOverlapped(HANDLE pipe, OVERLAPPED& ov, BOOL started, DWORD timeoutMs, DWORD& bytes) {
    bytes = 0;
    if (!started) {
        const DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) return IoResult::Failed;
    }
    HANDLE waits[2] = { ov.hEvent, g_stopEvent };
    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
    if (w != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, &bytes, TRUE);   // the cancelled op must finish before `ov` dies
        return (w == WAIT_OBJECT_0 + 1) ? IoResult::Stopped : IoResult::TimedOut;
    }
    return GetOverlappedResult(pipe, &ov, &bytes, FALSE) ? IoResult::Done : IoResult::Failed;
}

struct OverlappedEvent {
    OVERLAPPED ov{};
    OverlappedEvent() { ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~OverlappedEvent() { if (ov.hEvent) CloseHandle(ov.hEvent); }
    OVERLAPPED& Reset() { HANDLE e = ov.hEvent; ov = OVERLAPPED{}; ov.hEvent = e; ResetEvent(e); return ov; }
    OverlappedEvent(const OverlappedEvent&) = delete;
    OverlappedEvent& operator=(const OverlappedEvent&) = delete;
};

bool WriteAllOverlapped(HANDLE pipe, OverlappedEvent& io, const std::string& data, DWORD deadlineTick) {
    size_t off = 0;
    while (off < data.size()) {
        const DWORD now = GetTickCount();
        if ((LONG)(deadlineTick - now) <= 0) return false;
        OVERLAPPED& ov = io.Reset();
        DWORD n = 0;
        const BOOL ok = WriteFile(pipe, data.data() + off, (DWORD)(data.size() - off), nullptr, &ov);
        if (FinishOverlapped(pipe, ov, ok, deadlineTick - now, n) != IoResult::Done || n == 0) return false;
        off += n;
    }
    return true;
}

// Returns false when the server thread must stop serving (it could not drop a client's identity).
bool HandleConnection(HANDLE pipe, OverlappedEvent& io, const ipc_client::TokenIdentity& server) {
    std::string request;
    char buf[4096];
    bool gotLine = false;
    const DWORD readDeadline = GetTickCount() + kRequestReadDeadlineMs;
    while (request.size() < kMaxRequestBytes) {
        const DWORD now = GetTickCount();
        if ((LONG)(readDeadline - now) <= 0) return true;   // stalled client: drop it
        OVERLAPPED& ov = io.Reset();
        DWORD n = 0;
        const BOOL ok = ReadFile(pipe, buf, sizeof(buf), nullptr, &ov);
        if (FinishOverlapped(pipe, ov, ok, readDeadline - now, n) != IoResult::Done || n == 0) break;
        request.append(buf, n);
        size_t nl = request.find('\n');
        if (nl != std::string::npos) { request.resize(nl); gotLine = true; break; }
    }
    // A request is a complete line. Anything else — the client closed, stalled past the deadline, or the
    // server was disarmed mid-read — is dropped, never dispatched as a partial command (an oversized
    // request still gets its error reply below).
    if (!gotLine && request.size() < kMaxRequestBytes) return true;

    // Per-connection client check (T2.2). After the read: the client's context is captured by then.
    bool revertFailed = false;
    const ipc_client::TokenIdentity client = ipc_client::ReadPipeClientIdentity(pipe, revertFailed);
    if (revertFailed) {
        std::cerr << "[Calibration IPC] could not revert from a client's identity; server stopped" << std::endl;
        return false;
    }
    const ipc_client::Verdict verdict = ipc_client::Judge(client, server);

    std::string response;
    if (verdict != ipc_client::Verdict::Allowed) {
        std::cerr << "[Calibration IPC] rejected a client (" << ipc_client::PipeClientDescription(pipe)
                  << "): " << ipc_client::VerdictText(verdict) << std::endl;
        response = ErrResponse(std::string("client not permitted: ") + ipc_client::VerdictText(verdict)) + "\n";
    } else if (request.size() >= kMaxRequestBytes) {
        response = ErrResponse("request too large") + "\n";
    } else {
        t_clientPipe = pipe;   // Dispatch logs who sent each mutating verb
        response = Dispatch(request) + "\n";
        t_clientPipe = nullptr;
    }
    if (!WriteAllOverlapped(pipe, io, response, GetTickCount() + kReplyWriteDeadlineMs)) return true;
    // Instead of FlushFileBuffers (which blocks until the client has read everything — forever for a
    // client that never reads): wait, bounded, for the client to close its end after reading the reply,
    // so the disconnect does not discard data it is still reading.
    OVERLAPPED& ov = io.Reset();
    DWORD n = 0;
    const BOOL ok = ReadFile(pipe, buf, sizeof(buf), nullptr, &ov);
    FinishOverlapped(pipe, ov, ok, kClientCloseWaitMs, n);
    return true;
}

DWORD WINAPI ServerThreadProc(LPVOID) {
    PSECURITY_DESCRIPTOR sd = BuildLocalUserSd();
    if (!sd) {
        // Fail closed: without the user+SYSTEM DACL the pipe would get the default named-pipe
        // descriptor (read access for Everyone/anonymous) on an elevated host.
        std::cerr << "[Calibration IPC] could not build the pipe's security descriptor; server not started"
                  << std::endl;
        return 0;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    // Fail closed: without our own identity no client can be judged.
    const ipc_client::TokenIdentity serverIdentity = ipc_client::ReadProcessTokenIdentity();
    if (!serverIdentity.valid) {
        std::cerr << "[Calibration IPC] could not read the process token; server not started" << std::endl;
        LocalFree(sd);
        return 0;
    }
    OverlappedEvent io;
    if (!io.ov.hEvent) { LocalFree(sd); return 0; }
    DWORD lastCreateError = 0;
    bool keepServing = true;
    // Keep one pipe handle alive across connections (DisconnectNamedPipe instead of CloseHandle per request)
    // so there is never an inter-request gap where another process can squat the pipe name.
    HANDLE pipe = INVALID_HANDLE_VALUE;
    while (keepServing && WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        if (pipe == INVALID_HANDLE_VALUE) {
            // FILE_FLAG_FIRST_PIPE_INSTANCE: never serve under a name another process created first.
            pipe = CreateNamedPipeW(
                g_pipeName.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1,                       // single instance — one client at a time
                64 * 1024, 64 * 1024,
                0,
                &sa);
            if (pipe == INVALID_HANDLE_VALUE) {
                const DWORD e = GetLastError();
                if (e != lastCreateError) {   // once per distinct failure, not every 500 ms
                    std::cerr << "[Calibration IPC] CreateNamedPipe failed (error " << e
                              << (e == ERROR_ACCESS_DENIED ? ", name already in use" : "") << "); retrying"
                              << std::endl;
                    lastCreateError = e;
                }
                if (WaitForSingleObject(g_stopEvent, 500) == WAIT_OBJECT_0) break;
                continue;
            }
            lastCreateError = 0;
        }

        OVERLAPPED& ov = io.Reset();
        bool connected = false;
        bool fatalPipeErr = false;
        if (ConnectNamedPipe(pipe, &ov)) {
            connected = true;
        } else {
            const DWORD e = GetLastError();
            if (e == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (e == ERROR_IO_PENDING) {
                DWORD n = 0;
                const IoResult r = FinishOverlapped(pipe, ov, FALSE, INFINITE, n);
                connected = (r == IoResult::Done);
                fatalPipeErr = (r == IoResult::Failed);
            } else {
                fatalPipeErr = true;
            }
        }
        if (connected && WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0)
            keepServing = HandleConnection(pipe, io, serverIdentity);
        if (!DisconnectNamedPipe(pipe) || fatalPipeErr) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
    }
    if (pipe != INVALID_HANDLE_VALUE) {
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    LocalFree(sd);
    return 0;
}

}  // namespace

// ===========================================================================
// Public entry points
// ===========================================================================
void AbortLiveEditsForShutdown() {
    CleanupActiveGsLive();
    // The interface's editor: its edits stay (as on closing the window), the real profile goes back on.
    if (act::GsEditActive()) act::EndGsEdit(true);
    // The interface's profile editor: cancelled (as on closing the window), the profile that ran goes back on.
    if (act::MhcEditActive()) act::EndMhcEdit(false);
}

bool IsCalibrationSessionActive() {
    std::lock_guard<std::mutex> lk(g_calibMutex);
    return g_calib.active;
}

bool IsCalibrationArmedByFlag() {
    return FlagFileArmsCalibration();
}

// GUI-thread re-entrancy guard shared between HandleCalibrationGuiCommand and AbortCalibrationSession.
static bool g_inCalibGuiCmd = false;
static bool g_pendingAbortCalibration = false;

void AbortCalibrationSession() {
    // Disarm the opt-in pipe immediately so an active DLC process cannot re-mutate displays after user abort.
    g_calibrationControlEnabled.store(false);
    if (g_inCalibGuiCmd) {
        g_pendingAbortCalibration = true;
        return;
    }
    g_inCalibGuiCmd = true;
    struct AbortGuard { ~AbortGuard() { g_inCalibGuiCmd = false; } } guard;
    JsonValue p = JObj();
    p.set("restore_snapshot", JBool(true));
    JsonValue res = JObj();
    std::string err;
    DoExitCalibration(p, res, err);
    const JsonValue* restoredVal = res.find("restored");
    const JsonValue* unrestoredVal = res.find("unrestored");
    const bool fullyRestored = err.empty() && restoredVal && restoredVal->type == JsonValue::Bool &&
                               restoredVal->b && (!unrestoredVal || unrestoredVal->arr.empty());
    if (fullyRestored) {
        notify::Post(notify::Sev::Info, -1, L"calibration",
                     L"Calibration session aborted; previous display settings restored and pipe disarmed.");
    } else {
        notify::Post(notify::Sev::Warning, -1, L"calibration",
                     L"Calibration session aborted and pipe disarmed; some display settings may need manual restore.");
    }
    GuiNotifySettingsChanged(-1);
    StopCalibrationIpcServer();
    // This abort also serves any request that arrived while it ran: the exit above pumps messages, and an Abort
    // clicked then found g_inCalibGuiCmd set (by this very call) and only left the flag. Left standing, the flag ran
    // a second abort at the end of the NEXT pipe command — of a new session the user had armed since.
    g_pendingAbortCalibration = false;
}

bool IsCalibrationOrLiveEditActive() {
    if (act::GsEditActive()) return true;   // the interface's grayscale editor (GUI thread state)
    if (act::MhcEditActive()) return true;  // the interface's profile editor (with or without a preview)
    if (MhcPreviewActive()) return true;    // any live edit preview
    // Sequential, never nested: the GUI-thread enter nests settings -> calib.
    {
        std::lock_guard<std::mutex> lk(g_calibMutex);
        if (g_calib.active) return true;
    }
    std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
    for (const auto& kv : g_gsLive)
        if (kv.second.active) return true;
    return false;
}

void StartCalibrationIpcServer() {
    if (g_serverThread) {
        if (!g_stopEvent || WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0)
            return;   // the live server — already armed
        // A stopped server still finishing a slow request (its stop event is set, so it is on its way
        // out): start the new one only once it is gone — two would race for the single pipe instance.
        if (WaitForSingleObject(g_serverThread, 10000) != WAIT_OBJECT_0) {
            std::cerr << "[Calibration IPC] previous server still finishing a request; not re-armed "
                         "(toggle Calibration control again)" << std::endl;
            return;
        }
        CloseHandle(g_serverThread);
        g_serverThread = nullptr;
    }
    if (!ServerEnabled()) return;  // SECURITY: opt-in only
    if (!g_stopEvent) return;
    ResetEvent(g_stopEvent);
    g_serverThread = CreateThread(nullptr, 0, ServerThreadProc, nullptr, 0, nullptr);
}

void StopCalibrationIpcServer() {
    if (!g_serverThread) return;
    // Ends every pipe wait (cancelling a stalled client's I/O) and every pending GUI-call wait, so the
    // server never needs this (GUI) thread to exit: a plain wait, deliberately NOT pumping — Stop runs
    // from WM_DESTROY, where dispatching queued messages would run handlers mid-teardown.
    if (g_stopEvent) SetEvent(g_stopEvent);
    DWORD w = WaitForSingleObject(g_serverThread, 5000);
    if (w != WAIT_OBJECT_0) {
        CancelSynchronousIo(g_serverThread);
        w = WaitForSingleObject(g_serverThread, 2000);
    }
    if (w == WAIT_OBJECT_0) {
        CloseHandle(g_serverThread);
        g_serverThread = nullptr;
    }
    // else: still inside a slow read-only handler (e.g. a DisplayConfig flip); it exits on its own
    // (the stop event stays set), and a re-arm waits for it (StartCalibrationIpcServer).
}

bool SetCalibrationPipeNameForTesting(const wchar_t* name) {
    const std::wstring wanted = (name && *name) ? name : kPipeName;
    if (wanted == g_pipeName) return true;
    if (g_serverThread) return false;   // a server, running or finishing, still reads the current name
    g_pipeName = wanted;
    return true;
}

// An interface editor (the grayscale editor, the MHC profile editor) holds its display's profile until DONE / CANCEL:
// the verbs that change MHC settings or scanout wait for it. The pipe's own live-edit session verbs and
// calibration.exit (cleanup) are never held: neither can be in conflict (a session cannot begin while an editor is
// open, nor an editor while a calibration runs).
bool HeldByInterfaceEditor(const std::string& m) {
    if (!act::GsEditActive() && !act::MhcEditActive()) return false;
    if (m == "mhc.grayscale_set_live" || m == "mhc.grayscale_commit" || m == "mhc.grayscale_cancel") return false;
    return m == "calibration.enter" || m == "corrections.disable_all" || m == "layers.set" || m.rfind("mhc.", 0) == 0;
}

LRESULT HandleCalibrationGuiCommand(WPARAM wParam, LPARAM /*lParam*/) {
    std::shared_ptr<CalibGuiCall> call;
    {
        std::lock_guard<std::mutex> lk(g_guiCallsMutex);
        auto it = g_guiCalls.find((uint64_t)wParam);
        if (it == g_guiCalls.end()) return 0;   // stale (caller gave up) or not ours
        call = it->second;
    }
    // Prevent re-entrant dispatch if a handler pumps messages (e.g. StopProcessing / WaitForPreviewContext)
    // while another WM_CALIB_CMD is already queued on the GUI thread.
    if (g_inCalibGuiCmd) {
        call->error = "concurrent calibration command rejected (another GUI command is already running)";
        call->done.store(true, std::memory_order_release);
        if (call->doneEvent) SetEvent(call->doneEvent);
        return 0;
    }
    g_inCalibGuiCmd = true;
    {
        struct GuiCmdGuard { ~GuiCmdGuard() { g_inCalibGuiCmd = false; } } guiCmdGuard;

        const JsonValue& params = call->params;
        JsonValue& result = call->result;
        std::string& error = call->error;
        try {
            const std::string& m = call->method;
            if (HeldByInterfaceEditor(m)) error = "an MHC editor is open in the DesktopLUT window: finish it (DONE or CANCEL) first";
            else if (m == "calibration.enter") DoEnterNeutral(params, result, error);
            else if (m == "calibration.exit") DoExitCalibration(params, result, error);
            else if (m == "corrections.disable_all") DoDisableAll(params, result, error);
            else if (m == "layers.set") DoLayersSet(params, result, error);
            else if (m == "mhc.set_primaries") DoMhcSetPrimaries(params, result, error);
            else if (m == "mhc.set_white") DoMhcSetWhite(params, result, error);
            else if (m == "mhc.set_base_grayscale") DoMhcSetGrayscale(params, result, error, false);
            else if (m == "mhc.set_base_lut") DoMhcSetBaseLut(params, result, error);
            else if (m == "mhc.set_correction_grayscale") DoMhcSetGrayscale(params, result, error, true);
            else if (m == "mhc.grayscale_live_begin") DoGrayscaleLiveBegin(params, result, error);
            else if (m == "mhc.grayscale_set_live") DoGrayscaleSetLive(params, result, error);
            else if (m == "mhc.grayscale_commit") DoGrayscaleCommit(params, result, error);
            else if (m == "mhc.grayscale_cancel") DoGrayscaleCancel(params, result, error);
            else if (m == "mhc.apply") DoMhcApply(params, result, error);
            else if (m == "mhc.remove") DoMhcRemove(params, result, error);
            else if (m == "runtime.set_3dlut") DoSet3dlut(params, result, error);
            else if (m == "runtime.clear_3dlut") DoClear3dlut(params, result, error);
            else if (m == "runtime.set_fald_params") DoSetFaldParams(params, result, error);
            else if (m == "runtime.fald_debug") DoFaldDebug(params, result, error);
            else if (m == "runtime.fald_dump") DoFaldDump(params, call->clientToken, result, error);
            else if (m == "runtime.fald_temporal") DoFaldTemporal(params, result, error);
            else if (m == "runtime.fald_starfield") DoFaldStarfield(params, result, error);
            else if (m == "hook.set_routing") DoHookSetRouting(params, result, error);
            else if (m == kLutReinjectMethod) DoLutLiveReinject(params, result, error);   // internal (SettleLiveLutDelivery)
            else if (m == "runtime.set_grayscale_tweak") DoSetGrayscaleTweak(params, result, error);
            else if (m == "runtime.disable_grayscale_tweak") DoDisableGrayscaleTweak(params, result, error);
            else error = "unknown method: " + m;
        } catch (const std::exception& e) {
            error = std::string("exception: ") + e.what();
        } catch (...) {
            error = "unhandled exception";
        }
        call->done.store(true, std::memory_order_release);
        if (call->doneEvent) SetEvent(call->doneEvent);
    }
    // If the user clicked Abort while this command was pumping messages, run the deferred abort now
    // after signaling doneEvent (so ServerThreadProc unblocks before StopCalibrationIpcServer).
    if (g_pendingAbortCalibration) {
        g_pendingAbortCalibration = false;
        AbortCalibrationSession();
    }
    return 0;
}
