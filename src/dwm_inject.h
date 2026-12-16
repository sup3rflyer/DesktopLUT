// DesktopLUT - dwm_inject.h
// DWM Hook DLL injection/uninjection

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include "../shared/dwm_hook_config.h"

struct DwmHookMonitorLUT {
    int left = 0, top = 0;           // Desktop position from MONITORINFO
    std::wstring sdrLutPath;          // SDR .cube path (empty = no SDR LUT)
    std::wstring hdrLutPath;          // HDR .cube path (empty = no HDR LUT)
    // FALD panel parameter files (*.bin). Staged beside the LUTs and read at attach; a later change
    // is delivered to the resident hook live (DeliverDwmHookFaldPanel), which also updates these in
    // the injected set. The layer's live switches travel over the shared config
    // (DwmHookSharedConfig::faldFlags). Empty = no FALD file for that mode.
    std::wstring sdrFaldPath;
    std::wstring hdrFaldPath;

    bool operator==(const DwmHookMonitorLUT& o) const {
        return left == o.left && top == o.top && sdrLutPath == o.sdrLutPath && hdrLutPath == o.hdrLutPath &&
               sdrFaldPath == o.sdrFaldPath && hdrFaldPath == o.hdrFaldPath;
    }
};

// The hook is resident AND was injected by this process with exactly this staging set (positions +
// cube / FALD paths). A start that finds this — e.g. the auto-restart after the overlay thread died in
// hook mode, where nothing ejected the hook — need not eject and re-inject a healthy hook: each cycle
// stalls dwm.exe on the detach, re-patches, and re-rolls twin routing (T2.10). Cubes are read at attach
// only, so a changed cube at the same path still needs a Stop (eject) + Start; a FALD panel file is
// delivered live instead (DeliverDwmHookFaldPanel), and the set then names the file the hook holds.
bool DwmHookResidentWith(const std::vector<DwmHookMonitorLUT>& monitors);
// The same entries in any order (one entry per display position): a live panel delivery appends the entry of a display
// the injection did not stage, where DesiredDwmHookStagingSet lists it in display order. Pure (tested).
bool DwmHookStagingSetsEqual(const std::vector<DwmHookMonitorLUT>& a, const std::vector<DwmHookMonitorLUT>& b);
// The staging set of the last successful injection (empty, `*valid` false, when none describes the hook).
std::vector<DwmHookMonitorLUT> DwmHookInjectedSet(bool* valid);

// Check if the DWM hook is active via named event (lightweight, no elevation needed).
// The injected DLL creates Global\DesktopLUT_DwmHook_Active on attach. It is the ONE thing that says a hook works:
// the DLL closes it when it unloads, when its host is gone, and when it cannot render (a failed initialisation is
// final for an injection: it reverts its patches and hooks and stays loaded, inert; shared/dwm_hook_host_alive.h).
// The watchdog then re-injects (bounded) and falls back to the overlay.
bool IsDwmHookActive();
// A DLL of ours may still be loaded in dwm.exe: active, or loaded by this process and not ejected since (inert after
// it reverted itself). For a Stop, which leaves nothing behind; "is the hook working" is IsDwmHookActive.
bool DwmHookMayBeResident();
// The last ejection left a DLL of ours loaded in a dwm.exe: it would not unload while a thread of dwm.exe was inside
// it (shared/dwm_hook_unload.h). It is inert and its heartbeat is closed, so IsDwmHookActive() is false for it.
bool DwmHookLeftLoaded();

// The last InjectDwmHook failed because the hook folder could not be secured (it exists and is not as DesktopLUT
// makes it): a retry would refuse again — the start falls back to the overlay at once.
bool DwmHookStagingRefused();
// The last InjectDwmHook failed because another elevated DesktopLUT session currently holds machine-wide ownership.
bool DwmHookOwnedByOtherSession();
// The last InjectDwmHook refused to inject because the live dwmcore.dll inside dwm.exe failed pre-flight.
bool DwmHookLivePreflightFailed();

// Host liveness for the DLL (shared/dwm_hook_host_alive.h): this process owns a named mutex, on a thread parked for
// the life of the process, and the DLL blocks on it instead of polling the process list for the host's pid. Started
// by the first injection (which then says so in host.pid). True when the mutex is held; false = it could not be
// taken (the DLL then polls as before; the next injection tries again). Any thread.
bool EnsureDwmHookHostAlive();

// Inject DwmHook.dll into dwm.exe with the given LUT configuration.
// Stages the DLL and the LUT files in the hook folder (%ProgramData%\DesktopLUT, made and checked by
// dwm_hook_staging.h: Administrators-owned, protected DACL; refused, not repaired, when it is not as we make it),
// elevates to SYSTEM via lsass token only to open dwm.exe, and injects via CreateRemoteThread.
// Returns empty string on success, error message on failure (DwmHookStagingRefused: the folder was refused).
// stagingWarning: LUT files that could not be read are skipped (the rest is injected) and listed here.
std::wstring InjectDwmHook(const std::vector<DwmHookMonitorLUT>& monitors, std::wstring* stagingWarning = nullptr);

// Uninject DwmHook.dll from all dwm.exe processes via FreeLibrary.
// Returns empty string on success, error message on failure.
// keepOwnSession: the session is ending (WM_ENDSESSION) — leave the hook in this session's dwm.exe,
// which ends with it, and eject only other sessions' copies.
std::wstring UninjectDwmHook(bool keepOwnSession = false);

// --- Shared memory IPC (live parameter updates to hook without re-injection) ---

// Create shared memory mapping. Called before injection so DLL can open it in DLL_PROCESS_ATTACH.
bool CreateDwmHookSharedMemory();

// Update shared memory with current tonemap params. Called on GUI changes and WM_DISPLAYCHANGE.
void UpdateDwmHookSharedConfig();
// Non-blocking variant for GUI timers: skips (returning false) if a background inject currently holds g_dwmInjectMutex.
// When `invalidateDxgi` is true, invalidates the DXGI monitor cache only AFTER try_to_lock succeeds (zero GUI stall).
bool TryUpdateDwmHookSharedConfig(bool invalidateDxgi = false);
// Lock-free query: true iff at least one connected display is currently FP16 (HDR or ACM SDR).
bool AnyDxgiMonitorFp16();
// Lock-free query: true iff at least one connected display is currently in HDR (PQ / Rec.2020 output). Same cache as
// AnyDxgiMonitorFp16 (filled by the DXGI enumeration; a fresh probe when nothing is cached yet). Safe to call while
// g_monitorSettingsMutex is held (it takes neither g_dwmInjectMutex nor the DXGI cache lock).
bool AnyDxgiMonitorHdr();

// Trigger a one-shot authenticated FALD field dump inside DwmHook.dll for monitor `monIdx` (in hook\fald_dump\)
// and copy the resulting files into `destDir` under `clientToken` impersonation.
bool RequestDwmHookFaldDump(int monIdx, bool isHDR, const std::wstring& destDir,
                            std::shared_ptr<void> clientToken, std::string& error);

// Close shared memory mapping. Called on uninject/stop.
void CloseDwmHookSharedMemory();

// The hook's FALD service thread (LED-lag settle kicks, recompose requests) keeps a monitor list (one kick window and
// two named events per monitor, refreshed every 2 s) only while some monitor's published flags have the layer on;
// otherwise it is parked: it blocks on stop / the recompose request / a wake, with no periodic work. Pure (tested).
// A monitor whose V2 policy says VRR passthrough (DWM_HOOK_POLICY_VRR_PASSTHROUGH: a whitelisted game owns it in
// independent flip under Selective iFlip) does not count: a kick window on it would be a topmost layered window over
// the game, which is exactly what breaks G-Sync. The thin DwmHookSharedConfig overload has no policy to read and
// counts every monitor with the layer on (the pre-V2 rule).
bool DwmHookConfigWantsFaldKicker(const DwmHookSharedConfigV2& v2);
bool DwmHookConfigWantsFaldKicker(const DwmHookSharedConfig& cfg);
// Parked: the layer is on nowhere, and either it never was in this thread's life or it has been off for `lingerMs`
// (the DLL debounces a mode flip and may run the layer a little longer than the config says).
bool FaldKickerShouldPark(bool wanted, bool everWanted, unsigned long long msSinceWanted, unsigned long long lingerMs);
// One monitor's kick-window decision for one tick of the service thread. Pure (tested).
//   settling       the DLL's settle event fired within the quiet window (FALD_KICK_QUIET_MS)
//   contentArrived a real content frame was presented since the last tick (the kick would be redundant)
//   vrrPassthrough the monitor is in VRR passthrough under Selective iFlip: never shown, never kicked
//   currentlyShown the 1x1 kick window is on screen now
// wantKick = repaint the window (dirty it) this tick; wantShow = it must be shown first; wantHide = take it off
// screen. wantShow implies wantKick; wantHide excludes both. A VRR-passthrough monitor only ever hides.
struct FaldKickDecision {
    bool wantShow = false;
    bool wantHide = false;
    bool wantKick = false;
};
FaldKickDecision FaldKickDecide(bool settling, bool contentArrived, bool vrrPassthrough, bool currentlyShown);

// The FALD governors' status the resident DLL reports (dwm_hook_config.h DwmHookFaldStatus): a consistent copy of
// the block (false = none: no section, no DLL wrote, or a write kept overlapping the copy). Any thread, no lock.
bool ReadDwmHookFaldStatus(DwmHookFaldStatus& out);

// Positive per-monitor telemetry written by DwmHook.dll (dwm_hook_config.h DwmHookTelemetryBlock). Any thread, no lock.
bool ReadDwmHookTelemetry(DwmHookTelemetryBlock& out);
void ResetDwmHookTelemetry();
// True iff THIS session's running dwm.exe has BoostSDRLuminance spliced. Evidence, in order: the telemetry block when
// it is this dwm.exe's (dwmPid matches and sdrGammaSpliceCount > 0); else the DLL's manual-reset event
// Global\DesktopLUT_DwmHook_SdrGammaSpliced_<pid> (trusted owner only): SIGNALED = spliced, RESET = cleanly reverted
// on a fresh device (the latch is cleared); else (no event: no DLL, or it is gone) the latch, which is kept only for
// the pid it was set for — a latch left by a dwm.exe that has since restarted is dropped (it used to stay set for
// ever). Used to enforce strict double-gamma mutual exclusion with MHC / overlay Desktop Gamma. No lock; cheap (the
// dwm.exe pid is cached for 2 s, one OpenEvent + a zero-timeout wait otherwise).
bool IsDwmSdrGammaSplicedForCurrentDwm();
// Lock-free, syscall-free cached verdict for the overlay render thread (M3): refreshed by
// IsDwmSdrGammaSplicedForCurrentDwm() on GUI watchdog/verify ticks and SetDwmSdrGammaSplicedLatchForTest().
bool IsDwmSdrGammaSplicedCached();
// Tests only: a nonzero value makes IsDwmSdrGammaSplicedForCurrentDwm() return true whatever dwm.exe runs (a separate
// override, not the pid-scoped latch); 0 removes the override and clears the latch.
void SetDwmSdrGammaSplicedLatchForTest(uint32_t dwmPid);

// --- CP4: live activation and live revert of the per-surface SDR gamma 2.2 (BoostSDRLuminance) ---
// The V2 tail of the telemetry block (dwm_hook_config.h DwmHookSdrGammaStatus): a consistent copy under its odd/even
// `seq` (3 tries). False = no block, no DLL wrote it (magic / version), or a write kept overlapping. Any thread, no lock.
bool ReadDwmHookSdrGammaStatus(DwmHookSdrGammaStatus& out);

// The host's side of a live switch. The order is what keeps a window from ever being darkened twice (the HDR MHC
// profile's desktop gamma AND the spliced shaders) and from being left without either for longer than the hand-over:
//   on:  Off -> Arming (the MHC desktop-gamma variants step aside first) -> Engaging (the hook flag is published, DWM is
//        asked for a composition, the DLL sweeps) -> Active (the DLL reports the latch)
//   off: -> Disengaging (the flag is withdrawn, a composition, the DLL evicts) -> Restoring (the MHC variants come
//        back) -> Off; a DLL that is gone or silent while the splice marker is still set -> Stranded (the MHC variants
//        stay aside until the marker clears or a new DLL attaches).
// A DLL that reports capability < 2 (an older DLL, an unverified dwmcore) is passive: the flag is published whenever
// the switch asks, as before, and the splice marker alone moves the MHC variants.
// Whatever the machine does, the config carries DWM_HOOK_GLOBAL_SDR_GAMMA22_ARM_ONLY while the switch is on (also
// through a calibration, a live edit, a pause, Arming): a DLL that attaches then installs its CreatePixelShader detour
// and live eviction without latching, so the switch can engage later with no re-injection.
enum class Cp4LiveState : uint8_t { Off, Arming, Engaging, Active, Disengaging, Restoring, Stranded };
const char* Cp4LiveStateName(Cp4LiveState s);   // "off" | "arming" | "engaging" | "active" | "disengaging" | "restoring" | "stranded"

constexpr uint64_t kCp4ArmSettleMs = 100;           // after the MHC swap, before the flag is published
constexpr uint64_t kCp4EngageTimeoutMs = 2000;      // no latch within this (hook attached): rolled back
constexpr uint64_t kCp4EngageStableMs = 300;        // a latch that needed no new sweep counts after this
constexpr uint64_t kCp4DisengageTimeoutMs = 3000;   // no clean answer within this: Stranded (marker set) or Restoring
constexpr uint64_t kCp4ArmFastWindowMs = 3000;      // Arming is ticked fast only this long (then the watchdog's pace)
constexpr unsigned kCp4FastTickMs = 150;
// The hub window's one-shot tick while a hand-over is in flight (a GUI timer like those in types.h; listed in
// gui.cpp KillAllGuiTimers). RequestCp4LiveTick posts it as a WM_TIMER.
const int CP4_LIVE_TIMER_ID = 141;

struct Cp4LiveInputs {
    Cp4LiveState state = Cp4LiveState::Off;
    uint64_t stateAgeMs = 0;          // since the state was entered (or its clock restarted)
    uint32_t startSerial = 0;         // the status serial when Engaging began
    bool want = false;                // the switch is on, hook mode runs (or starts), an HDR display, no calibration,
                                      // no live edit, no gamma-whitelisted app
    bool hookActive = false;          // the DLL's heartbeat
    bool attachPending = false;       // an injection is under way (no heartbeat yet)
    int  capability = -1;             // DwmHookSdrGammaStatus::capability of the attached DLL; -1 = not reported (yet)
    bool predictedLive = false;       // while not reported: what the staged resolution.dat lets the DLL do
    bool mhcSyncPending = false;      // an HDR profile's active variant still disagrees with the plan
    bool retryBlocked = false;        // an engage failed a moment ago: not again yet
    bool newAttachSinceStranded = false;
    bool statusValid = false;         // the fields below are this dwm.exe's DLL's
    uint32_t serial = 0, latched = 0, spliced = 0, lastResult = 0, rewriteFailures = 0, evicted = 0;
    bool markerSignaled = false;      // this dwm.exe's splice marker (IsDwmSdrGammaSplicedForCurrentDwm)
    // Mixed HDR + ACM SDR: the guard the published config asks for (IsCp4AcmGuardActive) against the template the DLL
    // latched (DwmHookSdrGammaStatus::acmGuarded). The defaults agree, so a caller that fills neither plans as before.
    bool wantAcmGuard = false;
    uint32_t acmGuarded = 0;
};
struct Cp4LiveAction {
    Cp4LiveState next = Cp4LiveState::Off;
    bool liveGate = false;        // the hook flag follows `publishHook`; false = passive: it follows the switch alone
    bool publishHook = false;     // DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK belongs in the shared config (Engaging, Active)
    bool holdMhcDg = false;       // the HDR MHC variants keep desktop gamma out (Cp4HoldsMhcDesktopGamma)
    bool reconcileMhc = false;    // ReconcileMhcDesktopGammaPerm now
    bool publishConfig = false;   // UpdateDwmHookSharedConfig now (the flag moved)
    bool recompose = false;       // one full-screen composition now (the DLL sweeps inside a present)
    bool restartClock = false;    // same state, its clock and start serial start again (waiting for a hook to attach)
    bool engaged = false;         // Engaging -> Active
    bool engageFailed = false;    // rolled back: the next attempt waits (retryBlocked)
    bool concludePassive = false; // the attached DLL never reported a status: treat it as passive from now on
    bool fastTick = false;        // tick again in kCp4FastTickMs
};
// Pure (tested): one step of the machine. The caller applies the action and plans again while the state moved.
Cp4LiveAction PlanCp4LiveStep(const Cp4LiveInputs& in);

// GUI thread (any other thread: posts the tick to the hub). Gathers the inputs, applies PlanCp4LiveStep until the state
// rests, and arms CP4_LIVE_TIMER_ID while a hand-over is in flight. Cheap at rest (a status copy, the marker read).
void TickCp4LiveStateMachine(const char* why);
void RequestCp4LiveTick();                 // any thread: one tick on the GUI thread, soon
Cp4LiveState Cp4LiveStateNow();            // any thread
// The MHC desktop-gamma plan treats BoostSDRLuminance as spliced (an HDR variant with desktop gamma must not be on
// scanout): from Arming until the splice is confirmed gone. Any thread.
bool Cp4HoldsMhcDesktopGamma();
// The last published config carries (or, while the flag is held back, would carry) DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD:
// SDR gamma 2.2 is asked for and a connected display is in ACM SDR. The DLL's template then applies 2.2 only where
// SDRBoost > 1.001. Any thread.
bool IsCp4AcmGuardActive();
// Under that guard, the HDR displays (bit = live monitor index) whose Windows SDR white level is <= 81 nits: the
// guarded template leaves them stock, so their MHC desktop gamma stays. 0 while the guard is off. Any thread.
uint32_t Cp4AcmGuardKeepDgMask();
// A live-capable DLL (capability 2) is attached to this dwm.exe and has the splice on, or was just told to put it on.
bool IsCp4LiveEvictActive();
// True while per-surface SDR Gamma 2.2 (DWM hook BoostSDRLuminance) is what decides the gamma of SDR content: the
// switch is on in hook mode AND the HDR MHC variants are held aside for it (the live machine's hold), the splice is in
// this dwm.exe (the cached verdict), or the user paused it (hotkey / UI: nothing applies gamma then, by their choice).
// Native HDR10 PQ is untouched by the per-surface shader, so the legacy global Desktop Gamma whitelist is ignored and
// the UI / hotkey drive per-surface 2.2 directly. False while MHC desktop gamma is what is on screen (the switch on
// but the hook detached, an engage that failed and waits out its backoff, a passive DLL that has not spliced): the
// whitelist and the legacy hotkey then act on the variant that is really there.
// Lock-free and free of system calls (atomics only): the whitelist thread and the UI snapshot call it on every tick.
bool Cp4SuppressesGammaWhitelist();
// True when the attached DwmHook.dll reports DWM_HOOK_SDR_GAMMA_FLAG_ARMED in its telemetry block (so toggling
// DwmHookSdrGamma22 on can engage live without re-injecting). Any thread.
bool IsDwmHookSdrGammaArmed();
// GUI thread. A hook-mode start is about to inject (or keep a resident hook): with the switch on, the MHC variants
// step aside NOW and the flag is in the config the DLL reads at its attach.
void Cp4LivePrepareForStart();
// GUI thread. A hook-mode start has finished (g_gui.isRunning is set; also the start that kept a resident hook, which
// never passes Cp4LivePrepareForStart): a stop's "off" ends here.
void Cp4LiveNoteStarted();
// GUI thread. `stopping`: the live layers stop / a start failed / the process exits — the machine wants "off" until the
// next start (Cp4LivePrepareForStart / Cp4LiveNoteStarted). Either way one tick runs now, which withdraws a published
// flag (state Disengaging). Returns whether the flag was published before.
bool Cp4LiveBeginStop(bool stopping = true);
// GUI thread, at exit after the hook is gone: the hold is released whatever the state (a splice still in dwm.exe keeps
// the variants aside through its marker), so the caller's ReconcileMhcDesktopGammaPerm leaves the right variant.
void Cp4LiveReleaseForExit();
// The DLL attached (WM_DWMHOOK_INJECTED): a Stranded machine may repair through it.
void Cp4LiveNoteHookAttached();
// GUI thread (from any other thread: one tick is posted, the 30 s timeout ends the rule). An injection the machine was
// prepared for (Cp4LivePrepareForStart) ended without a DLL: it failed, was skipped, or another session owns the
// hook. The "injection under way" rule ends now instead of at its timeout, so the HDR MHC variants are not kept
// aside for a DLL that is not coming; one tick runs.
void Cp4LiveNoteStartFailed();

// --- What the attached DLL installed at its attach (DwmHookSdrGammaStatus::hookCaps) ---
// 1 = it reports the composition patches (DirectFlip / OverlayTestMode / DisableIndependentFlip), 0 = it reports that
// it attached WITHOUT them (it had only per-surface SDR gamma to do then: dllmain skips them so VRR / independent flip
// stay native), -1 = not known (no DLL, an older DLL that reports no caps, or one that has not written its status yet).
// Any thread, no lock.
int DwmHookCompositionPatchState();
// False only when the attached DLL says it has none (state 0): anything the hook DRAWS (a 3D LUT, tone mapping, the
// FALD layer, an MHC stage) would then miss every window that flips or sits on an overlay plane, so that work needs a
// re-injection. An older DLL always installed them: true.
bool DwmHookHasCompositionPatches();
// Selective iFlip is in effect: hook mode, the switch, a live hook, and — where the DLL reports its caps — the DLL
// says its per-monitor vt[36] hooks went in. With the switch on but the hooks not installed (resolution.dat did not
// resolve, an older DLL build) the hook keeps every monitor composed and shades it: nothing may treat a "VRR
// passthrough" monitor as unshaded then. An older DLL (no caps) counts as before: the switch decides.
// Any thread; no lock (two atomics when the switch is off; an event open + a status copy when it is on).
bool IsDwmHookSelectiveIFlipEffective();
// The same, except that with NO hook resident (an injection or a restart of the live layers under way) the switch
// decides: true unless a resident DLL reported its selective-iFlip hooks missing. For everything that plans around
// a "VRR passthrough" monitor ahead of the attach or across a restart — the per-monitor policy in the config the DLL
// reads at its attach, the FALD kick window and the recompose window (neither may cover a game's monitor for one
// frame), what the Windows tone map reports. Same cost as the above.
bool IsDwmHookSelectiveIFlipExpected();
// Counts this process's successful injections (0 = none yet): tells one resident DLL from the next. Any thread.
uint32_t DwmHookInjectSerial();
// What the config published last asks the hook to DRAW besides its staged files: tone mapping on a display, a CP5
// module (deband / warmth / analysis), a live-edit preview or a standing MHC stage. The same words DwmHook.dll counts
// as render work at its attach (dllmain: hasRenderWork; cubes and FALD panel files are the staging set's). Per-surface
// SDR gamma is not render work: it draws nothing of its own. False as well when the config cannot be read right now
// (no shared memory, or an injection holds the lock: never waits).
bool DwmHookPublishedConfigHasRenderWork();
// Tests: the machine back to Off, nothing held, the passive rule.
void ResetCp4LiveForTest();

// Live hot 3D LUT delivery (zero DLL re-injection, dwm_hook_config.h DwmHookLutBlob):
// Delivers a new .cube/.txt 3D LUT (or clears the LUT when `path` is empty) to the resident DwmHook.dll over a
// named section, then tracks the DLL's ack (CheckDwmHookLutVerdicts) and falls back to full re-injection on
// refusal or timeout.
struct DwmHookLutNotice {
    enum class Kind { Confirmed, Failed } kind = Kind::Confirmed;
    int left = 0, top = 0;
    bool hdr = false;
    bool cleared = false;
    uint32_t gen = 0;
    std::wstring path;       // Confirmed: the file the hook now applies ("" = cleared). Failed: the file that was sent
    std::wstring prevPath;   // Failed: what the hook still holds there (the injected set was put back to it)
    std::wstring text;
};
bool DwmHookLutLiveSupported();
bool DeliverDwmHookLutLive(int left, int top, bool hdr, const std::wstring& path,
                           std::wstring* why = nullptr, uint32_t* genOut = nullptr);
// GUI thread: fold the hook's answers on outstanding LUT deliveries in. No answer is counted (towards the timeout)
// only on a watchdog tick while the hook can be expected to present there: display on and not occluded, the monitor
// in the delivery's mode (an HDR cube sent to a display now in SDR is simply not drawn yet) and not in VRR
// passthrough (the game owns that monitor in independent flip; the hook presents nothing on it). A timeout withdraws
// the generation from the shared config (republished), so a late DLL cannot apply a delivery the host already gave up.
void CheckDwmHookLutVerdicts(bool watchdogTick, std::vector<DwmHookLutNotice>* notices, bool* wantRecompose);
bool DwmHookLutVerdictPending();   // a delivery is still unanswered (true as well when the state cannot be read now)
bool DwmHookLutFallbackOwed();
bool TakeDwmHookLutFallback();
// Where live delivery `gen` for the display at (left, top), mode `hdr`, stands: DWM_HOOK_LUT_ACK_NONE (no answer yet,
// or the state cannot be read right now), _APPLIED, _CLEARED, or _REFUSED (the DLL refused it, the host timed out on
// it, or the hook's shared memory was torn down under it). A delivery whose verdict was already folded in and whose
// section is closed still answers with that verdict (APPLIED / CLEARED / REFUSED). Any thread; try-locks
// g_dwmInjectMutex and never waits (NONE on contention), so a pipe worker may poll it while the GUI thread works.
uint32_t DwmHookLutAckStatus(int left, int top, bool hdr, uint32_t gen);
// GUI thread: the caller gives up on live delivery `gen` (the pipe's bounded wait for its answer ran out, or the hook
// refused it) and is about to re-inject. A delivery still pending is closed as failed without a notice: its
// generation is withdrawn and the injected set names the previous cube again, so the hook no longer reads as
// "resident with the wanted set". Its own owed fallback is taken (the caller's re-injection is that fallback).
// True = the delivery was still tracked as pending or failed (re-inject). False = nothing to give up: it was applied,
// a later delivery replaced it, or it went with a hook that has been torn down since.
bool AbandonDwmHookLutDelivery(int left, int top, bool hdr, uint32_t gen);
// Empties the block (the injection does it before a DLL attaches). GUI thread.
void ResetDwmHookFaldStatus();

// --- Live edit preview through the hook (DwmHookMhcPreview; src/mhc_preview.h) ---
// Writes the preview block for monitor `monitorIndex` (its desktop position is the key) and publishes its generation in
// the config; the DLL applies it from its next present. Returns the generation (0 = not written: no shared memory, or
// no such monitor). `lut` = three channels of `lutSize` entries.
uint32_t PublishDwmHookMhcPreview(int monitorIndex, bool isHdr, const float applied[9], int lutSize,
                                  const std::vector<float> lut[3]);
// No preview: generation 0 in the config. True when a preview was published (a recomposition is then requested).
bool ClearDwmHookMhcPreview();
// The generation the resident DLL last acknowledged (0 = none: no block, or a DLL that predates the preview).
uint32_t DwmHookMhcPreviewAck();
// The generation the config carries now (0 = none). A re-created shared memory re-publishes the wanted block under a
// new one, so this can move without a publish.
uint32_t DwmHookMhcPreviewGen();

// --- Standing MHC stages through the hook (DwmHookMhcStanding; src/mhc_fallback.h) ---
// A display's MHC profile applied by the hook for as long as it is wanted (not an edit: no hold, no scanout change).
struct DwmHookMhcStandingStage {
    int monitorIndex = -1;           // its desktop position is the block's key, resolved at every write
    std::wstring devicePath;         // the display it was built for: an index that now names another display is
                                     // re-resolved by this (or the stage dropped) before a position is written
    bool isHdr = false;              // the mode it is for
    float applied[9] = {};           // MhcScanout::applied
    int lutSize = 0;
    std::vector<float> lut[3];       // `lutSize` entries each
};
// The whole wanted set (empty = none). Kept while the shared memory is down and published again when it returns (a
// re-injection). Writes and publishes only when a stage, or a monitor's position, differs from what is wanted already:
// calling it again with the same set costs a compare. True when something was (re)published or withdrawn. Any thread.
bool SetDwmHookMhcStanding(const std::vector<DwmHookMhcStandingStage>& stages);
// Drops one display's stage now (the caller is about to hand its calibration back to Windows). True when it had one.
bool ClearDwmHookMhcStandingFor(int monitorIndex, bool isHdr);
// The stage for this display and mode is in the block the config announces (the hook may not have drawn it yet).
bool DwmHookMhcStandingPublished(int monitorIndex, bool isHdr);
// ...and the resident DLL has drawn exactly that content on a present of that display (an older DLL never does).
bool DwmHookMhcStandingShown(int monitorIndex, bool isHdr);

// --- FALD panel file live delivery (dwm_hook_config.h DwmHookFaldPanelBlob) ---
// A panel file change reaches the resident hook without a re-injection: the layer keeps running on the old file until
// the new one is built and switches between two presents (re-injecting blinked it off for ~1 s per switch).
// Hand the file at `path` to the resident hook for the display at (left, top), mode `hdr`. The file is read and
// validated here with the DLL's parser (transfer vs mode; lattice and zone sweep vs the display, which must be in the
// DXGI list), copied into a new named section, and its generation (`*gen`) published in the shared config; the
// injected set names it at once (the live-layer reconcile must not re-inject for the path change) and is taken back
// if the hook's verdict says otherwise (CheckDwmHookFaldPanelVerdicts). True = sent. False (`why` says why): the hook
// cannot take it (not resident, an older DLL, no tuning tail, unknown staging set) or the file is refused — the
// caller then re-injects as before, which also gives a refused file exactly the old outcome.
// GUI thread; takes g_dwmInjectMutex, then g_monitorSettingsMutex (never call it holding the latter).
bool DeliverDwmHookFaldPanel(int left, int top, bool hdr, const std::wstring& path, std::wstring* why = nullptr,
                             uint32_t* gen = nullptr);
// The display's FALD path for `hdr` was cleared: the file the hook holds there is inert (the layer is off for want of
// a path, DwmHookSharedConfig::faldFlags) and is no longer watched for re-exports. True when a resident hook took
// note (no re-injection needed); false = no hook to tell.
bool ForgetDwmHookFaldPanel(int left, int top, bool hdr);
// The resident DLL takes live deliveries (DWM_HOOK_FALD_PANEL_LIVE_EVENT exists).
bool DwmHookFaldPanelLiveSupported();

// What the GUI is told about a delivery (status line / notification).
struct DwmHookFaldPanelNotice {
    enum class Kind { Loaded, LoadedIdle, Failed } kind = Kind::Loaded;   // LoadedIdle: held, the layer is not running
    int left = 0, top = 0;                                                //   there now (applies when it runs)
    bool hdr = false;
    uint32_t gen = 0;
    std::wstring text;                                                    // Failed: what to tell the user
};
// GUI thread: fold the hook's answers on outstanding deliveries in. Applied / held -> Loaded / LoadedIdle. Refused,
// could not be built, or no answer within a few hook-watchdog ticks (`watchdogTick`: one of them; counted only while
// the display is on and attached) -> Failed: the injected set and state.get name what the hook actually holds, and a
// fallback re-injection is owed — once per failed file stamp (DwmHookFaldPanelFallbackOwed / Take...).
// `wantRecompose`: a watchdog tick found a delivery still unanswered — ask DWM for a composition (a static desktop
// presents nothing, so the DLL never sees the new generation).
void CheckDwmHookFaldPanelVerdicts(bool watchdogTick, std::vector<DwmHookFaldPanelNotice>* notices, bool* wantRecompose);
bool DwmHookFaldPanelVerdictPending();   // a delivery is still unanswered
bool DwmHookFaldPanelFallbackOwed();     // a failed delivery owes the old path's re-injection
bool TakeDwmHookFaldPanelFallback();     // true (and cleared) when one is owed: the caller re-injects now
// Re-export poll (the overlay path's stamp poll): on the hook watchdog's healthy tick, the files the hook was given are
// stat'ed and read on a WORKER thread (never under g_dwmInjectMutex, never on the GUI thread: an unreachable share
// would stall both); the results come back as `doneMsg` (lParam) to `notifyHwnd`, and FinishDwmHookFaldPanelPoll
// (GUI thread) delivers what changed: a new content only (same bytes, touched: nothing), a file being written is
// retried (never recorded as bad), a refused one is not re-read until it changes again and is reported once if it
// stays. False = nothing to poll, or a poll still in flight.
bool StartDwmHookFaldPanelPoll(void* notifyHwnd, unsigned int doneMsg);
void FinishDwmHookFaldPanelPoll(intptr_t result, std::vector<DwmHookFaldPanelNotice>* notices, bool* delivered);
void DiscardDwmHookFaldPanelPoll(intptr_t result);   // frees a result without acting on it (shutdown)
// Per (position, mode), for state.get: what the hook HOLDS (its verdicts) and what was SENT last.
struct DwmHookFaldPanelState {
    int left = 0, top = 0;
    bool hdr = false;
    std::wstring heldPath;   // the file the hook holds there ("" = none)
    uint32_t heldGen = 0;    // its generation (0 = staged at injection)
    std::wstring sentPath;   // the last file delivered live ("" = none since the injection)
    uint32_t sentGen = 0;    // its generation: a client that sent one waits for status "applied" on it
    std::wstring wantPath;   // the file the host wants there ("" = path cleared)
    std::string status;      // staged | delivered | ingested | applied | refused | build_failed | no_ack
};
std::vector<DwmHookFaldPanelState> DwmHookFaldPanels();

// Invalidate cached DXGI monitor info (call on WM_DISPLAYCHANGE).
void InvalidateDxgiMonitorCache();

// True when at least two monitors are indistinguishable to the hook (same size + bit depth):
// the only rigs where the identity beacon has anything to tell apart.
bool DwmHookHasTwinMonitors();
// The same twins, grouped: one group per set of monitors that share size + bit depth, each monitor by its desktop
// position (rcMonitor left, top). Empty when there are none. Any thread (the cached DXGI enumeration).
struct DwmHookTwinPos { int left = 0, top = 0; };
std::vector<std::vector<DwmHookTwinPos>> DwmHookTwinGroups();

// --- Twin-panel routing (25H2 first-present order-match) ---------------------
// The hook DLL persists its overlay-context -> monitor assignment in
// DWM_HOOK_ROUTING_FILE_W (see dwm_hook_config.h). The host reads it for state.get
// and rewrites it for hook.set_routing; the DLL honours the rewritten pins on its
// next injection of the same dwm.exe.
struct DwmHookRoutingMon { int left = 0, top = 0, width = 0, height = 0, bpc = 0; };
struct DwmHookRoutingEntry {
    std::string ctx;      // hex pointer, lower-case, no 0x (as the DLL writes it)
    int left = 0, top = 0;
    std::string method;   // unique|bpc|scan|pinned|order|legacy|provisional|replaced|beacon|unknown
};
struct DwmHookRouting {
    bool present = false;          // a routing file exists and parsed
    std::string session;           // "<pid>-<createHigh>-<createLow>" of the dwm.exe that wrote it
    bool stale = false;            // that dwm.exe is no longer running (DWM restarted since)
    bool confirmed = false;        // a client verified the assignment through a meter
    std::vector<DwmHookRoutingMon> monitors;
    std::vector<DwmHookRoutingEntry> entries;
};
DwmHookRouting ReadDwmHookRouting();
bool WriteDwmHookRouting(const DwmHookRouting& r);   // rewrites the file (keeps the DLL's session key)
bool ClearDwmHookRouting();                          // deletes it — the next injection re-rolls
// Swap the assignment of the monitor at (left, top) with its single indistinguishable twin
// (same size + bpc): every context recorded at either position moves to the other one.
// Returns an error message (empty on success). The caller re-injects.
std::wstring SwapDwmHookRouting(DwmHookRouting& r, int left, int top);

