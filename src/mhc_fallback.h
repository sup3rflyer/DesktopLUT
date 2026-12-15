#pragma once
// A display Windows cannot send a calibration to (2026-12-06).
//
// Windows files a display's colour profiles under the FIRST monitor its GDI source lists (mhc_store.h), and that is
// also the monitor it sends the calibration to. A display that is connected but asleep (the owner's LG TV in standby)
// can be listed first under every source after a boot or a display-driver restart: the displays on the desk then get
// NOTHING from an association or a Calibration Loader run, whatever the stores say. Measured that day on the BenQ:
//   - every Windows-side route is closed (D3DKMT transform, the monitor's \color device, restarting the TV's devnode,
//     the legacy device-name API, the display's own registry key + a loader run);
//   - what the display's hardware holds is what the default of its OWN monitor's key named when the display was last
//     initialised (boot / driver restart): a profile that existed then stays on screen, stale, whatever is changed
//     later; a default that named a deleted file came up with no calibration at all;
//   - turning the TV on and back to standby once gives every display its own store again. That is the fix, and the
//     notice says so.
//
// Until the user does that, DesktopLUT can stand in ONLY where it knows what the hardware holds:
//   Hardware    the hardware holds exactly the profile that is wanted: nothing to do, nothing to say;
//   Software    the hardware holds nothing: the DWM hook applies the profile as the last step of its pass (the live
//               edit preview's stage, standing: dwm_hook_config.h DwmHookMhcStanding). Tray icon inverted, notice;
//   NotApplied  the hardware holds nothing and the hook cannot stand in (overlay engine, FALD on, hook down): notice;
//   Stale       the hardware holds another calibration. The hook cannot undo it, so nothing is applied on top
//               (that would be two calibrations): notice.
// Never in a normal setup (a display whose store is its own), never in HDR (not built), never on a guess: an own key
// that cannot be read is NotApplied. SDR and ACM SDR only. While a live edit / calibration preview runs on the display
// (mhc_preview.h) the stage is withdrawn: the preview is the display's picture.
//
// Nothing is written to Windows for this: the display's own key is left exactly as it is (its default is the only
// evidence of what the hardware holds; the orphan cleanup keeps that file for the same reason), and the associations
// DesktopLUT makes in the store Windows names stay what they were (they carry the profile's metadata, and reach no
// hardware). When the display's store is its own again, the stage is dropped right before the first association that
// can reach its hardware (MhcFallbackBeforeAssociate), so the calibration is never on screen twice.

#include <windows.h>
#include <cstdint>
#include <cwctype>
#include <set>
#include <string>
#include <vector>

// ---- Pure part (tests) ----

enum class MhcFallbackState { Off, Hardware, Software, NotApplied, Stale };
enum class MhcFallbackWhy {
    None,
    HardwareUnknown,   // the display's own key was not found or not readable
    Fald,              // the display's FALD layer is on: the stage is not combined with it
    HookOff,           // the engine is the overlay
    HookDown,          // DWM HOOK is the engine but the hook is not attached (suspended, starting, fell back)
    HookSilent,        // the hook did not acknowledge the stage (an older DLL still resident)
    NoProfileData,     // the profile's stages could not be rebuilt from the settings
};

struct MhcFallbackInput {
    bool storeKnown = false;       // the monitor Windows files the display under was found
    bool storeForeign = false;     // ...and it is not the display's own
    bool sdrList = false;          // the display is in SDR or ACM SDR (it reads the SDR list)
    bool wanted = false;           // an enabled DesktopLUT MHC profile for that mode
    std::wstring wantedName;
    bool hardwareKnown = false;    // the display's own key was read
    std::wstring hardwareName;     // the calibration its hardware holds ("" = none): MhcHardwareHolds
    bool faldOn = false;           // its FALD layer is switched on in that mode
    bool hookMode = false;         // DWM HOOK is the engine
    bool suspended = false;        // the live layers are suspended by the user
    bool hookUp = false;           // ...and the hook is attached
};

struct MhcFallbackVerdict {
    MhcFallbackState state = MhcFallbackState::Off;
    MhcFallbackWhy why = MhcFallbackWhy::None;
    bool wantsLiveLayers = false;  // the hook is needed for this display (a live-layer need of its own)
};

inline bool MhcFallbackNameEquals(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    return true;
}

inline MhcFallbackVerdict PlanMhcFallback(const MhcFallbackInput& in) {
    MhcFallbackVerdict v;
    if (!in.storeKnown || !in.storeForeign || !in.sdrList) return v;   // the normal case, or not this build's
    if (!in.hardwareKnown) {
        if (in.wanted) { v.state = MhcFallbackState::NotApplied; v.why = MhcFallbackWhy::HardwareUnknown; }
        return v;
    }
    if (!in.wanted) {
        // Nothing of ours is wanted. A profile of ours still in the hardware is one that was removed and stays.
        if (in.hardwareName.rfind(L"DesktopLUT_", 0) == 0) v.state = MhcFallbackState::Stale;
        return v;
    }
    if (!in.hardwareName.empty()) {
        v.state = MhcFallbackNameEquals(in.hardwareName, in.wantedName) ? MhcFallbackState::Hardware
                                                                       : MhcFallbackState::Stale;
        return v;
    }
    // The hardware holds nothing: the hook may stand in.
    v.state = MhcFallbackState::NotApplied;
    if (in.faldOn) { v.why = MhcFallbackWhy::Fald; return v; }
    if (!in.hookMode) { v.why = MhcFallbackWhy::HookOff; return v; }
    if (in.suspended) { v.why = MhcFallbackWhy::HookDown; return v; }
    v.wantsLiveLayers = true;
    if (!in.hookUp) { v.why = MhcFallbackWhy::HookDown; return v; }
    v.state = MhcFallbackState::Software;
    return v;
}

// True when `data[0..size)` holds a complete, bounded ICC tag table ('acsp', tag count <= 1024, all tag directory
// entries inside `size`). Callers treat false as "unreadable / unknown" (fail-closed) rather than "no calibration".
inline bool IccTagTableReadable(const uint8_t* data, size_t size) {
    if (!data || size < 132) return false;
    auto be32 = [&](size_t at) {
        return ((uint32_t)data[at] << 24) | ((uint32_t)data[at + 1] << 16) | ((uint32_t)data[at + 2] << 8) | data[at + 3];
    };
    if (be32(36) != 0x61637370u) return false;   // 'acsp'
    const uint32_t count = be32(128);
    return count <= 1024 && 132 + (size_t)count * 12 <= size;
}

// An ICC profile carries a calibration Windows loads into the display: an 'MHC2' tag (matrix + LUT) or a 'vcgt' tag
// (the legacy ramp). False for anything that is not a profile with a readable tag table.
inline bool IccHasCalibrationTags(const uint8_t* data, size_t size) {
    if (!IccTagTableReadable(data, size)) return false;
    auto be32 = [&](size_t at) {
        return ((uint32_t)data[at] << 24) | ((uint32_t)data[at + 1] << 16) | ((uint32_t)data[at + 2] << 8) | data[at + 3];
    };
    const uint32_t count = be32(128);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t sig = be32(132 + (size_t)i * 12);
        if (sig == 0x4D484332u || sig == 0x76636774u) return true;   // 'MHC2', 'vcgt'
    }
    return false;
}

// What the display's hardware holds, from the default (last entry) of its own key's list: "" when there is no entry,
// its file is gone, it is one of DesktopLUT's identity profiles, or the profile carries no calibration; else the name.
// `everHeld` = this process already saw a calibration there since the display's store stopped being its own: a file
// that disappeared since is still in the hardware (nothing can replace it), so the name stays.
inline std::wstring MhcHardwareHolds(const std::wstring& ownDefault, bool fileExists, bool isIdentity,
                                     bool hasCalibrationTags, const std::wstring& everHeld) {
    if (!ownDefault.empty() && fileExists && !isIdentity && hasCalibrationTags) return ownDefault;
    return everHeld;
}

// The live index of the display a standing stage was built for: `index` while livePaths[index] is still that display,
// else wherever the display is now, -1 when it is not connected. A stage built without a device path (identity
// unknown) keeps its index while it is in range. A re-enumeration between the fallback pass and a write to the hook
// (an injection) must never draw one display's calibration on another.
inline int ResolveMhcStandingDisplay(int index, const std::wstring& devicePath,
                                     const std::vector<std::wstring>& livePaths) {
    const int n = (int)livePaths.size();
    if (devicePath.empty()) return index >= 0 && index < n ? index : -1;
    auto same = [&](int i) { return MhcFallbackNameEquals(livePaths[(size_t)i], devicePath); };
    if (index >= 0 && index < n && same(index)) return index;
    for (int i = 0; i < n; i++)
        if (same(i)) return i;
    return -1;
}

struct MhcStagedTarget {
    bool staged = false;
    bool haveDisplay = false;
    LUID adapterId = {};
    UINT32 sourceId = 0;
    std::wstring ownDevice;
};

// Finds which staged monitor matches the target being associated: ownDevice (case-insensitive) first so a topology
// change that renumbered sourceIds still withdraws the standing stage; (adapterId, sourceId) fallback only when at
// least one side lacks ownDevice (never false-match two known-different physical displays after sourceId renumbering).
inline int FindStagedMhcFallbackTarget(const std::vector<MhcStagedTarget>& entries, LUID adapterId, UINT32 sourceId,
                                       const std::wstring& ownDevice) {
    if (!ownDevice.empty()) {
        for (size_t i = 0; i < entries.size(); i++)
            if (entries[i].staged && !entries[i].ownDevice.empty() &&
                MhcFallbackNameEquals(entries[i].ownDevice, ownDevice))
                return (int)i;
    }
    for (size_t i = 0; i < entries.size(); i++) {
        if (!entries[i].staged || !entries[i].haveDisplay) continue;
        if (!ownDevice.empty() && !entries[i].ownDevice.empty()) continue;
        if (entries[i].adapterId.LowPart == adapterId.LowPart &&
            entries[i].adapterId.HighPart == adapterId.HighPart && entries[i].sourceId == sourceId)
            return (int)i;
    }
    return -1;
}

// When `stagedTick` starts counting for the acknowledgement timeout: kept across polls in the same phase (including
// once HookSilent has latched, so it never flaps), and reset to `now` when first staged or when entering Software from
// HookDown or a preview hold (so an attach retry or live edit cannot eat the acknowledgement window).
inline ULONGLONG NextMhcFallbackStagedTick(bool prevStaged, MhcFallbackState prevState, MhcFallbackWhy prevWhy,
                                           bool prevHeld, MhcFallbackState nextState, ULONGLONG prevTick,
                                           ULONGLONG now) {
    if (!prevStaged) return now;
    if (nextState == MhcFallbackState::Software &&
        (prevHeld || (prevState == MhcFallbackState::NotApplied && prevWhy == MhcFallbackWhy::HookDown)))
        return now;
    return prevTick;
}

// maintenance.verify_mhc's `shown`: the last decision's, or, for a display the hook stands in for, what the hook has
// acknowledged by now (the decision reads the acknowledgement only when it runs: mhc.apply runs it before dwm.exe
// has presented the new stage). Never makes a display that is not in Software read as drawn.
inline bool MhcFallbackShownNow(MhcFallbackState state, bool decidedShown, bool hookAcknowledged) {
    return state == MhcFallbackState::Software && (decidedShown || hookAcknowledged);
}

// ---- Windows part ----

struct MhcFallbackReport {
    MhcFallbackState state = MhcFallbackState::Off;
    MhcFallbackWhy why = MhcFallbackWhy::None;
    bool shown = false;            // Software: the hook has drawn it
    std::wstring storeName;        // the monitor Windows files the display under (a display's name or a hardware id)
    std::wstring hardwareName;     // what its hardware holds ("" = none)
};

// Decides every live display again and makes it so: publishes / withdraws the hook's standing stages, the notices,
// the tray icon, the live-layer need. GUI thread. Cheap on a PC whose displays own their stores (one store snapshot).
void ReconcileMhcFallback(const char* why);
// The same from any thread (one posted message, coalesced). Called wherever the inputs move: the 15 s verify, a
// profile install / swap / removal, a live-layer reconcile, an injection.
void RequestMhcFallback();
// The hub window's handlers for the request and for the follow-up that reads the hook's acknowledgement.
void OnMhcFallbackMessage();
void OnMhcFallbackTimer(HWND hwnd);

// A display needs the hook for its calibration (processing.cpp: a live-layer need). Any thread.
bool MhcFallbackWantsLiveLayers(int monitorIndex);
bool MhcFallbackWantsLiveLayersAny();
// The hook applies some display's calibration now: the tray icon's "software shader" state. Any thread.
bool MhcFallbackSoftwareShown();
// The last decision for a display (false = none yet / no such display). Any thread.
bool MhcFallbackReportFor(int monitorIndex, MhcFallbackReport& out);
// The last decision found a display whose store is another monitor's (false before the first one): the callers that
// request a new decision on every profile change / reconcile ask only then. Any thread.
bool MhcFallbackEngaged();

// About to associate a profile for the display on (adapter, source): when its store is its own again, its standing
// stage is withdrawn first (the association reaches the hardware; the hook must not apply it too). Any thread.
void MhcFallbackBeforeAssociate(LUID adapterId, UINT32 sourceId, bool isHDR);

// Lower-cased profile file names the orphan cleanup and direct profile deletions must keep: the default of the own key
// of every display whose store is another monitor's (the only persistent evidence of what its hardware holds).
void CollectMhcFallbackKeepNames(std::set<std::wstring>& lowerNames);
bool MhcFallbackKeepsProfileFile(const std::wstring& fileName);

// Live check for operations that rely on Windows swapping the display's scanout to an identity profile (live edit
// preview, calibration.enter): true when the display's store is its own, or (in SDR) when its hardware is positively
// known to hold no calibration. False (with a user-facing reason in `why`) when a foreign store blocks replacing a
// hardware calibration (HDR, unknown own key, or any DesktopLUT / third-party calibration present in hardware).
bool MhcCanEditOnScanout(int monitorIndex, bool isHDR, std::wstring* why = nullptr);

const char* MhcFallbackStateName(MhcFallbackState s);   // "off" | "hardware" | "software" | "not_applied" | "stale"
const char* MhcFallbackWhyName(MhcFallbackWhy w);
