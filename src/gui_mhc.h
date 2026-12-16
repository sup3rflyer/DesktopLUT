// DesktopLUT - gui_mhc.h
// MHC profile helpers: generation, the permutation cache, desktop-gamma SDR-white following, identity profiles

#pragma once

#include <windows.h>
#include <chrono>
#include <map>
#include <string>
#include <vector>

struct MHCSettings;
struct MHC2ProfileParams;
struct GrayscaleSettings;

// Outcome of the live-preview mode gate (see EvaluatePreviewModeGate).
enum class PreviewModeGate {
    Ready,     // context mode matches the requested mode — preview can engage
    Mismatch,  // monitor genuinely is not in the requested mode — fail the gate
    StaleCtx,  // OS is in the requested mode but the cached context mode predates
               // a runtime HDR toggle — force a duplication reinit, then re-check
};

// Pure decision for the live-preview mode gate (defined in gui.cpp, exposed for
// tests). requestedHDR = the mode the caller wants to preview in; ctxHDR = the
// processing thread's cached MonitorContext::isHDREnabled; freshQueryOk/freshHDR =
// result of a fresh-factory DXGI query of the monitor's actual color space (the
// same source windows.query_monitors uses). The cached context mode goes stale
// when the overlay sleeps through a runtime HDR toggle: an auto-slept render loop
// never pumps AcquireNextFrame, so it never sees the ACCESS_LOST/format change
// that re-derives the mode. Trusting the cache alone therefore both false-fails
// the monitor's actual mode and false-passes the stale one; the fresh query is
// authoritative when available, with the cache as fallback.
PreviewModeGate EvaluatePreviewModeGate(bool requestedHDR, bool ctxHDR,
                                        bool freshQueryOk, bool freshHDR);

// Start overlay/processing for MHC live preview if not already running (defined
// in gui.cpp). Sets livePreview=true only when the monitor's actual mode matches
// isHDR (verified against a fresh DXGI query, resyncing a stale running context
// if needed); startedForPreview / startedOverlayForPreview report what this call
// spun up so the caller can tear it back down. Drives the correction-grayscale
// live editor from both the GUI and the calibration IPC server.
void EnsureProcessingForPreview(int monIdx, bool isHDR,
                                bool& livePreview,
                                bool& startedForPreview,
                                bool& startedOverlayForPreview);

// Update MHC flags on the running MonitorContext
void UpdateMhcFlagsLive(int monitorIndex);

// Compute metadata strings for display in MHC section labels
void ComputeMhcMetadata(MHCSettings& mhc, bool isHDR);

// SDR GAMMA 2.4 is on: the switch (correctionGrayscale.use24Gamma, saved as MHCCorrGS24) or the base curve's older
// flag (MHCGrayscale24). Independent of the fine-tune curve being on. Read for the SDR profile only.
bool MhcSdrGamma24(const MHCSettings& mhc);

// True when this MHCSettings carries any 1D LUT / gamma / grayscale stage that suppresses shader grayscale equivalents.
bool MhcHasGrayscale(const MHCSettings& mhc, bool isHDR);

// MHC2ProfileParams for an MHCSettings (every correction it has on), shared by Generate / Regenerate and the
// permutation variants. Exposed for testing.
// False = the imported source file is set but unreadable (callers keep the installed profile).
bool BuildMHC2Params(const MHCSettings& mhc, bool isHDR, int monitorIndex, MHC2ProfileParams& params);
// The params of one permutation variant: the full settings minus the corrections its bits leave out. A
// bypassed stage gets the identity profile's fields (and needs none of its inputs, e.g. an imported file);
// the luminance metadata stays the full profile's. Exposed for testing.
bool BuildMHC2ParamsForPerm(const MHCSettings& mhc, bool isHDR, int monitorIndex, uint8_t perm, MHC2ProfileParams& params);
// Only the matrix inputs of BuildMHC2Params (primaries + white-balance gains): no files read.
void BuildMHC2MatrixParams(const MHCSettings& mhc, bool isHDR, MHC2ProfileParams& params);

// Generate, write, and install MHC2 ICC profile from current MHCSettings. The first HDR profile of ours on a display
// whose profile carries no measured peak (HdrFirstInstallRecords) first records what Windows reports for its peak and
// its HDR default (panelPeakNits / priorDefaultProfile): every route that installs one passes here.
bool GenerateAndInstallMhcProfile(int monitorIndex, bool isHDR);
namespace act { struct NeutralPeak; }
// Pure (tested): an install of these settings records the display's state first — HDR, no profile of ours yet, no
// measured peak (no imported file, no base curve).
bool HdrFirstInstallRecords(const MHCSettings& m, bool isHDR);
// Pure (tested): the record — the peak decided (act::DecideNeutralProfilePeak), and the previous default when it was
// not ours (one of ours, e.g. an identity left by a Remove, leaves the recorded one as it was).
void ApplyHdrFirstInstallRecord(MHCSettings& m, const act::NeutralPeak& peak, const std::wstring& defaultProfile,
                                bool defaultIsOurs);

// Auto-regenerate and reinstall MHC profile when MHC settings change
// NoProfile = nothing installed for this mode (nothing to do); Failed = the profile could not be rebuilt
// (source file unreadable, MHC2 API missing, install failed) — the previous profile stays active.
enum class MhcRegenResult { NoProfile, Installed, Failed };
MhcRegenResult RegenerateMhcIfActive(int monitorIndex, bool isHDR);

// Profiles loaded with matrixRebakePending (baked by older matrix maths): any on a live
// display? / re-bake them now. GUI thread. False when the MHC maintenance lock was busy (retry later).
// The 15 s verify found the ACTIVE profile's .icm gone (T1.16): rebuild that profile — its active
// permutation — under a new name. Only while `missingName` is still the active profile and still missing
// (else NoProfile). busy = the processing thread's MHC maintenance holds the lock: ask again later. GUI thread.
MhcRegenResult RegenerateMissingMhcProfile(int monitorIndex, bool isHDR, const std::wstring& missingName,
                                           bool& busy);
bool AnyMhcMatrixRebakePending();
bool RebakePendingMhcProfiles();

// Desktop Gamma follows the Windows SDR white level ("SDR content brightness"), per live monitor, while it
// is in HDR: the overlay shader's reference (the monitor's render context) and the HDR MHC bake
// (hdrMHC.dgSdrWhiteNits; the active profile is re-baked when its DG stamp differs). Outside HDR the last
// HDR-mode level stays in force. Nothing changes while a calibration session or a live grayscale edit runs
// (IsCalibrationOrLiveEditActive); an MHC re-bake also waits while an MHC edit dialog is open, after a failed
// re-bake at the same level (SdrWhiteRebakeBackoff), and while the processing thread's startup MHC
// maintenance holds g_mhcMaintenanceMutex (re-armed on SDR_WHITE_CHECK_TIMER_ID). What waits, and why, is
// published for calibration.status (GetDesktopGammaSdrWhitePending). Persists the settings when they
// changed. GUI thread.
void RefreshDesktopGammaSdrWhite(const char* reason);

// Record sdrWhiteNits as monitor's HDR desktop-gamma reference. Re-bakes the active HDR profile when its DG
// was baked under another level (keeping its permutation) and forgets cached variants whose DG stamp
// differs. Returns true when the settings changed (persist them); false: nothing stale, invalid level, or
// no such monitor. *rebakeFailed reports a failed re-bake (the profile keeps its old stamp, so it stays
// stale). Takes g_monitorSettingsMutex.
bool RebakeHdrMhcForSdrWhite(int monitorIndex, float sdrWhiteNits, bool* rebakeFailed = nullptr);

// Two SDR white readings are the same level (Windows reports 0.08-nit steps; the tolerance only absorbs
// float rounding through the INI round trip). Exposed for testing.
bool SameSdrWhiteNits(float a, float b);

// Cached / active permutation `perm` is valid at sdrWhiteNits: it carries no DG, its bake carried none
// (stamp 0), or its DG stamp is that level. Exposed for testing.
bool MhcPermDgBakedAt(const MHCSettings& m, int perm, float sdrWhiteNits);

// The HDR MHC lags the live level: the recorded level differs, or the active profile's DG was baked under
// another one. Exposed for testing.
bool HdrMhcSdrWhiteStale(const MHCSettings& mhc, float liveNits);

// Retry backoff for failed re-bakes, per monitor and level: a failed install flickers (remove, install,
// re-associate), so the same level is retried after 1, 2, 4 .. 32 minutes, a new level at once. Cleared by
// display transitions (ResetDesktopGammaSdrWhiteBackoff). Exposed for testing.
struct SdrWhiteRebakeBackoff {
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kFirstDelay{ 60 };
    static constexpr int kMaxDoublings = 5;
    struct Entry { float level = 0.0f; int failures = 0; Clock::time_point retryAt{}; };
    std::map<int, Entry> entries;
    bool Allowed(int monitor, float level, Clock::time_point now) const;
    void Failed(int monitor, float level, Clock::time_point now);
    void Succeeded(int monitor);
    void Clear();
};
void ResetDesktopGammaSdrWhiteBackoff();

// One monitor's follow-up for a level change (pure, exposed for testing): only in HDR, nothing during a
// session; the shader reference updates at once; the MHC re-bake runs unless a dialog or the backoff holds it.
struct SdrWhiteFollowPlan {
    bool updateShader = false;
    bool rebakeMhc = false;              // still subject to the g_mhcMaintenanceMutex try-lock
    const char* pendingReason = nullptr; // "calibration" | "mhc_dialog_open" | "retry_backoff", or null
};
SdrWhiteFollowPlan PlanSdrWhiteFollow(bool mhcStale, bool ctxStale, bool inHdr, bool sessionHold,
                                      bool dialogOpen, bool backoffAllows);

// A monitor in HDR whose level moved and whose follow-up waits, as of the last check (calibration.status).
struct DesktopGammaSdrWhitePending {
    int monitor = -1;
    float liveNits = 0.0f;      // what Windows reports now
    float recordedNits = 0.0f;  // hdrMHC.dgSdrWhiteNits
    float bakedNits = 0.0f;     // the active HDR profile's DG stamp; 0 = nothing on screen carries DG
    const char* reason = "";    // a SdrWhiteFollowPlan reason, or "mhc_maintenance"
};
std::vector<DesktopGammaSdrWhitePending> GetDesktopGammaSdrWhitePending();   // thread-safe

// ============================================================================
// Permutation Profile System
// ============================================================================
// MHC inline corrections (WB, DG, GS) are baked into ICC profiles. To toggle
// any correction at runtime (hotkey, whitelist) without regeneration delay, we
// cache profile variants keyed by a 5-bit permutation bitmask (see MHCSettings::PERM_*).
// Profiles are generated on-demand and cached until the base calibration data changes.

// Compute the permutation bitmask from current MHCSettings enable flags (`monitorIndex` >= 0 enables ACM-guard exemption).
uint8_t ComputeMhcPermutation(const MHCSettings& mhc, bool isHDR, int monitorIndex = -1);
// A bypassed stage never carries its own bits: NOPRIM clears WB, NOGRAY clears DG and GS. Applied by every
// swap, so callers that flip one bit on the active permutation stay correct.
uint8_t NormalizeMhcPerm(uint8_t perm);

// The refresh-rate trim (refresh_trim.h) in the cache: a variant is keyed by its permutation and STAMPED with the trim
// it was baked with (MHCSettings::permTrimStamp, like the DG stamp), never a bit. Whether a bake of `perm` carries the
// trim the display's live rate wants (HDR, the switch on, a trim wanted, the grayscale stage not bypassed), the stamp
// such a bake gets ("" = none), and whether slot `perm` holds a variant with that stamp. Pure, exposed for testing.
bool MhcBakesRefreshTrim(const MHCSettings& mhc, bool isHDR, uint8_t perm);
std::string MhcExpectedTrimStamp(const MHCSettings& mhc, bool isHDR, uint8_t perm);
bool MhcPermTrimBakedAt(const MHCSettings& mhc, bool isHDR, int perm);
// The refresh-trim stash (MHCSettings::trimStash), under g_monitorSettingsMutex. Stash: slot `perm`'s variant is kept
// for a switch back (forgotten instead when its DG stamp is stale; the stash is bounded and never forgets the
// associated profile), and the slot is emptied. Take: the stash's variant of `perm` for the trim wanted now goes into
// the slot (the slot's own into the stash); false when there is none, its DG stamp is stale, or (checkFile) its file
// is gone. Exposed for testing.
void StashMhcPermSlotLocked(MHCSettings& mhc, uint8_t perm);
bool TakeStashedMhcVariantLocked(MHCSettings& mhc, bool isHDR, uint8_t perm, bool checkFile);

// Ensure a specific permutation profile exists in the system color directory.
// Generates on-demand if not cached. Thread-safe (takes g_monitorSettingsMutex internally). A cached variant is
// current when its DG stamp and its refresh-trim stamp are what a bake would carry now; a stale one is replaced from
// the refresh-trim stash when it holds the right variant, else regenerated.
bool EnsureMhcPermProfile(int monitorIndex, bool isHDR, uint8_t perm);

// Swap the active MHC ICC profile to a different permutation.
// Calls EnsureMhcPermProfile, then Remove+Reassociate. Updates profileName/profilePath.
bool SwapMhcToPermutation(int monitorIndex, bool isHDR, uint8_t newPerm);
// Sets / clears permutation bits on the variant active WHEN the swap runs (one swap at a time): what a caller flipping
// one bit uses, so a concurrent swap of another bit is kept.
bool SwapMhcPermBits(int monitorIndex, bool isHDR, uint8_t setBits, uint8_t clearBits);

// Toggle the DG bit in the active permutation for all HDR monitors.
// Called by hotkey handlers and whitelist when desktop gamma changes at runtime.
// False when a display's swap did not land: a retry toward g_desktopGammaMode is armed (RetryDgSwap).
bool SwapDgForAllMonitors(bool dgEnabled);

// GUI thread, the periodic MHC verify tick: replays a desktop gamma switch that did not land, toward the mode in
// force now, outside calibrations / live edits / an open MHC dialog; gives up with a warning after a few tries.
void RetryDgSwap();

// --- Desktop gamma: the active HDR variant against what should be on screen ---
// Whether an HDR profile's ACTIVE permutation carries PERM_DG is derived state. It is wanted exactly when the display's
// setting asks for it (`desktopGammaEnabled`), the user's mode is on (`userDesktopGammaMode`, the hotkey), no
// whitelisted app holds it off (`gammaWhitelistActive`) and DWM is not applying SDR gamma 2.2 itself
// (`sdrGammaSpliced`: BoostSDRLuminance spliced in this dwm.exe — the double-gamma interlock).
// Pure (tested). `*outTargetPerm` = the permutation that should be active (the active one with the bit set / cleared,
// normalized: a bypassed grayscale stage never has it); the active one itself when there is nothing to sync (no
// profile of ours on the HDR list: `enabled` false or `hasProfile` false). Returns true when it differs from
// `activePerm`, i.e. a swap is needed. Never touches the setting: `desktopGammaEnabled` stays what the user chose
// (startup with HDR_MHCDesktopGamma=false and a stale activePerm 38 -> 36; desktopGammaEnabled=true with the splice
// on -> 36, back to 38 when the splice is gone).
bool PlanMhcDesktopGammaPermSync(bool enabled, bool hasProfile, bool desktopGammaEnabled, int activePerm,
                                 bool sdrGammaSpliced, bool gammaWhitelistActive, bool userDesktopGammaMode,
                                 int* outTargetPerm);
// GUI thread only. Applies the plan to every display's HDR profile: SwapMhcPermBits for each one whose active
// permutation's desktop-gamma bit disagrees, then SaveSettings. Does nothing (and returns cleanly, for the caller's
// next tick) during a calibration or live edit, while an MHC dialog is open, and when g_mhcMaintenanceMutex is
// contended (try-lock: the start pass and re-bakes hold it). A swap that keeps failing is retried with a growing
// pause. Called at startup before the first StartProcessing (a stale saved permutation), on the MHC verify tick, when
// a hook injection completes, and from the hook watchdog while the splice state moved or a sync is pending.
void ReconcileMhcDesktopGammaPerm();
// Some HDR profile's active permutation disagrees with the plan right now (including one a live edit holds: it is
// synced when the edit ends). Any thread; takes g_monitorSettingsMutex.
bool MhcDesktopGammaPermSyncPending();

// ============================================================================
// Live edit preview scanout (mhc_preview.h)
// ============================================================================

// The correction grayscale fields of a profile's params, exactly as BuildMHC2Params sets them (only when the
// curve is enabled and has points; otherwise the params are left as they are).
void SetMhcCorrectionParams(const GrayscaleSettings& correction, MHC2ProfileParams& params);
// The imported source files (1D cube / ICC), read once per version of the file (its identity, size, last write and
// change time) and shared by every BuildMHC2Params call. False: unreadable now (failures are not kept).
struct ICCProfileData;
bool LoadSourceCube(const std::wstring& path, std::vector<float>& r, std::vector<float>& g, std::vector<float>& b);
bool LoadSourceIcc(const std::wstring& path, ICCProfileData& icc);

// The base curve's fields, exactly as BuildMHC2Params sets them for a profile without an imported source file (an
// enabled curve; an enabled but empty one is identity; a disabled one leaves the params as they are).
void SetMhcBaseParams(const GrayscaleSettings& base, MHC2ProfileParams& params);

// Install + associate (as the mode's default) a transient identity profile carrying `mhc`'s luminance metadata
// (the PERM_NOPRIM | PERM_NOGRAY variant's fields), so scanout does nothing while the overlay applies the profile.
// Returns its name (empty on failure). The real profile stays named in the settings.
std::wstring EngagePassthroughScanout(int monitorIndex, bool isHDR, const MHCSettings& mhc);
// Disassociate + delete it. Safe with an empty name.
void DisengagePassthroughScanout(int monitorIndex, bool isHDR, const std::wstring& passthroughName);

// The profile scanout should run for this mode right now: the live edit's identity profile while one previews
// (previewScanoutName), else the profile itself. What the verify / reapply / mode-switch paths re-assert.
const std::wstring& MhcScanoutName(const MHCSettings& m);

// ============================================================================
// Identity (neutral) MHC2 profile on explicit Remove / disable (see mhc.h)
// ============================================================================
// Windows keeps applying the LAST associated MHC2 transform after a disassociation (HW-proven
// 2026-09-03 / 2026-09-23), so explicit Remove/disable paths associate the stable per display/mode
// identity profile (DesktopLUT_Display<slot>_<MODE>_Identity.icm; Mon<N> for an unidentified
// display) FIRST, then disassociate the old profile. Never on app exit. The Engage/Replace/Disengage
// helpers briefly take g_monitorSettingsMutex (settings slot lookup) — call them WITHOUT it held.

// The luminance-metadata peak (lumi tag / MHC2 MaxCLL) the mode's normal profile carries for these
// settings — single source of truth shared by BuildMHC2Params and the identity profile.
struct MonitorSettings;
float MhcProfileMetadataPeakNits(const MHCSettings& mhc, bool isHDR);

// Peak metadata the identity profile carries (HDR; SDR is pinned to 80 nits by the writer):
// the removed profile's
// MhcProfileMetadataPeakNits (its configured peak, or the params default of 1000). Pure.
float MhcIdentityPeakNits(const MonitorSettings& ms, bool isHDR);

// Install + associate (as the active default) the identity profile for monitor/mode.
// Returns the associated profile name (empty on failure).
std::wstring EngageIdentityMhcProfile(int monitorIndex, bool isHDR, float peakNits);

// Associate the identity profile, THEN disassociate oldProfileName (skipped when empty). The old
// profile is disassociated even if the identity install fails (the caller asked for removal).
// Returns the associated identity profile name (empty if the identity association failed).
std::wstring ReplaceMhcProfileWithIdentity(int monitorIndex, bool isHDR, float peakNits,
                                           const std::wstring& oldProfileName);

// Drop the identity association for monitor/mode (a real profile is the active default again).
// Quiet no-op when not associated. GenerateAndInstallMhcProfile / RegenerateMhcIfActive call this
// after every successful real install.
void DisengageIdentityMhcProfile(int monitorIndex, bool isHDR);
