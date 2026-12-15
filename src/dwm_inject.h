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

// Trigger a one-shot authenticated FALD field dump inside DwmHook.dll for monitor `monIdx` (in hook\fald_dump\)
// and copy the resulting files into `destDir` under `clientToken` impersonation.
bool RequestDwmHookFaldDump(int monIdx, bool isHDR, const std::wstring& destDir,
                            std::shared_ptr<void> clientToken, std::string& error);

// Close shared memory mapping. Called on uninject/stop.
void CloseDwmHookSharedMemory();

// The hook's FALD service thread (LED-lag settle kicks, recompose requests) keeps a monitor list (one kick window and
// two named events per monitor, refreshed every 2 s) only while some monitor's published flags have the layer on;
// otherwise it is parked: it blocks on stop / the recompose request / a wake, with no periodic work. Pure (tested).
bool DwmHookConfigWantsFaldKicker(const DwmHookSharedConfig& cfg);
// Parked: the layer is on nowhere, and either it never was in this thread's life or it has been off for `lingerMs`
// (the DLL debounces a mode flip and may run the layer a little longer than the config says).
bool FaldKickerShouldPark(bool wanted, bool everWanted, unsigned long long msSinceWanted, unsigned long long lingerMs);

// The FALD governors' status the resident DLL reports (dwm_hook_config.h DwmHookFaldStatus): a consistent copy of
// the block (false = none: no section, no DLL wrote, or a write kept overlapping the copy). Any thread, no lock.
bool ReadDwmHookFaldStatus(DwmHookFaldStatus& out);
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

