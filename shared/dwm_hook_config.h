// DesktopLUT - dwm_hook_config.h
// Shared memory IPC structure between host (DesktopLUT.exe) and DWM hook (DwmHook.dll)
// Standalone header — no dependencies on either project's internals.

#pragma once
#include <stdint.h>
#include <stddef.h>  // offsetof
#include <wchar.h>   // swprintf_s

#define DWM_HOOK_CONFIG_NAME  L"Global\\DesktopLUT_DwmHook_Config"
#define MAX_DWM_HOOK_MONITORS 8

enum DwmHookTonemapCurve : uint32_t {
    DWMHOOK_TONEMAP_BT2390   = 0,
    DWMHOOK_TONEMAP_SOFTCLIP = 1,
    DWMHOOK_TONEMAP_REINHARD = 2,
    DWMHOOK_TONEMAP_BT2446A  = 3,
    DWMHOOK_TONEMAP_HARDCLIP = 4,
};

#pragma pack(push, 4)
struct DwmHookMonitorConfig {
    int32_t  left, top;              // Desktop position (match key)
    uint32_t width, height;
    uint32_t bpc;
    uint32_t isHdr;                  // 1=HDR, 0=SDR/ACM

    // Tonemap (HDR only)
    uint32_t tonemapEnabled;
    DwmHookTonemapCurve tonemapCurve;
    float    sourcePeakNits;         // Tonemap INPUT peak (static source). WIRE CONTRACT: offset-checked
    float    targetPeakNits;         // Tonemap OUTPUT peak (display). in test_displayconfig.cpp. docs/NAMING.md §1.
    uint32_t dynamicPeak;            // 0=static, 1=dynamic

    // Identity beacon (25H2 twin routing): while DwmHookSharedConfig::beaconActive, the host
    // shows a beaconSize x beaconSize solid window at this monitor's top-left corner painted
    // DwmHookBeaconRGB(beaconColorId); the DLL reads that corner of each overlay context's
    // back buffer and assigns the context to the monitor whose colour it sees. 0 = no beacon.
    uint32_t beaconColorId;
};
static_assert(sizeof(DwmHookMonitorConfig) == 48, "DwmHookMonitorConfig must be 48 bytes");

struct DwmHookSharedConfig {
    // Seqlock version: odd = write in progress, even = complete.
    // Accessed via volatile + explicit fences (not std::atomic) because:
    // (1) struct is memcpy'd across process boundary — std::atomic memcpy is UB
    // (2) MSVC /volatile:ms provides acquire/release on x86-64
    // (3) Interlocked ops add ~20 cycles per Present hook call for no benefit on x86-64
    volatile uint32_t version;
    uint32_t numMonitors;
    uint32_t hostPid;                // Replaces host.pid file
    uint32_t lutReloadFlag;          // Host sets 1, hook resets 0 after reload

    DwmHookMonitorConfig monitors[MAX_DWM_HOOK_MONITORS];

    // Identity beacon session (see DwmHookMonitorConfig::beaconColorId). The host raises
    // beaconActive with a new beaconGeneration for every session; the DLL probes each twin
    // context once per generation and drops the flag's effect when it clears.
    uint32_t beaconActive;           // 1 while the beacon windows are shown
    uint32_t beaconGeneration;       // increments per beacon session
    uint32_t beaconSize;             // beacon square edge in device pixels (host default 8)

    // FALD correction, one packed word per monitors[] entry (same index). Taken from _reserved
    // rather than added to DwmHookMonitorConfig ON PURPOSE: that struct is 48 bytes behind a
    // static_assert with an offset contract checked in test_displayconfig.cpp (docs/NAMING.md §1)
    // and has no spare room, and there is no format-version field anywhere in this struct. Every
    // existing offset therefore stays put, sizeof stays 464, and a DwmHook.dll from an older build
    // still resident in a running dwm.exe reads what these words used to be — zero, i.e. FALD off —
    // instead of misreading a moved layout. Pack/unpack with the helpers below.
    // The panel parameter file itself does NOT come through here: it is staged as a file beside the
    // .cube LUTs and read at attach (see DWM_HOOK_FALD_SUBDIR); a later change of it travels in its own
    // section (DwmHookFaldPanelBlob below), announced by DwmHookFaldTuning::panelGen.
    uint32_t faldFlags[MAX_DWM_HOOK_MONITORS];

    // HDR output dither kill switch (shared/hdr_dither.h), global. Taken from _reserved for the same reason as
    // faldFlags: every offset and sizeof stay put, and 0 = dither ON, so a host that predates the field (whose
    // reserved words read 0) leaves the dither on. 1 = off (INI [General] HdrDither=0 / the GUI checkbox).
    uint32_t hdrDitherOff;

    // 3D LUT stage bypass (the interface's stage switch): bit i = monitors[i]'s cube is skipped for the mode
    // it is in RIGHT NOW (the host picks the SDR or HDR flag by monitors[i].isHdr, as for faldFlags). The
    // cube stays staged and loaded, so switching back is instant. Taken from _reserved for the same reason
    // as faldFlags: 0 = applied, so a host that predates the field leaves every cube on.
    uint32_t lutOffMask;

    // Live edit preview (DwmHookMhcPreview below): the generation of the preview block the host last wrote, 0 = no
    // preview. Taken from _reserved like the fields above: a host that predates it leaves 0 (no preview).
    uint32_t mhcPreviewGen;

    // Authenticated host-triggered FALD dump request (replaces Release Temp file polling).
    // Low 4 bits = monitors[] index (0..7), upper 24 bits (>> 8) = monotonic generation (0 = none).
    // The DLL writes dumps strictly into its own hook\fald_dump\ folder, never an arbitrary path.
    uint32_t faldDumpRequest;

    // Standing MHC stages (DwmHookMhcStanding below): the generation of the block the host last wrote, 0 = none. The
    // last word of what was _reserved: a host that predates it leaves 0 (no stage), and a resident DLL that predates
    // it never reads it (the host then sees no acknowledgement). Nothing is left to take: the next field needs the tail.
    // (The struct's _reserved words are ALL ASSIGNED now, last to first: mhcStandingGen, faldDumpRequest, mhcPreviewGen,
    // lutOffMask, hdrDitherOff, faldFlags[]; the static_asserts below pin each where its reserved word was. Per-monitor
    // FALD settings that do not fit faldFlags go in the tail's DwmHookFaldTuning, which is full too: 32 words.)
    uint32_t mhcStandingGen;
};
static_assert(sizeof(DwmHookSharedConfig) == 464, "DwmHookSharedConfig must be 464 bytes");
static_assert(offsetof(DwmHookSharedConfig, mhcStandingGen) == 464 - 1 * sizeof(uint32_t),
              "mhcStandingGen must sit where _reserved[0] was");
static_assert(offsetof(DwmHookSharedConfig, faldDumpRequest) == 464 - 2 * sizeof(uint32_t),
              "faldDumpRequest must sit where _reserved[0] was");
static_assert(offsetof(DwmHookSharedConfig, mhcPreviewGen) == 464 - 3 * sizeof(uint32_t),
              "mhcPreviewGen must sit where _reserved[0] was");
static_assert(offsetof(DwmHookSharedConfig, hdrDitherOff) == 464 - 5 * sizeof(uint32_t),
              "hdrDitherOff must sit where _reserved[0] was");
static_assert(offsetof(DwmHookSharedConfig, lutOffMask) == 464 - 4 * sizeof(uint32_t),
              "lutOffMask must sit where _reserved[1] was");
static_assert(MAX_DWM_HOOK_MONITORS <= 32, "lutOffMask holds one bit per monitor");
#pragma pack(pop)

// ---------------------------------------------------------------------------
// FALD correction (mini-LED local dimming context-dependence) — host <-> hook
// ---------------------------------------------------------------------------
// Three channels, deliberately split by how often each changes:
//
//   * the per-panel parameter file (*.bin, `python -m dlc.fald.export`) is STAGED AS A FILE, in
//     this subdirectory of the LUT staging dir, and read once during DllMain like the .cube files.
//     Its own subdirectory because AddLUTs feeds every non-directory file whose name starts
//     "<int>_<int>" to the .cube parser, and a panel file is named the same way. That is the FIRST
//     load of an injection (and of every re-injection: it always stages the current file).
//
//   * a CHANGE of the panel file while the hook is resident (another path, the same path re-exported,
//     an explicit reload) is delivered live through shared memory — see "FALD panel file live
//     delivery" below — so the layer never blinks off for a re-injection: a blind A/B of two panel
//     files must show the files, not the blink. No file I/O inside dwm.exe either way.
//
//   * the three live settings below travel in faldFlags[] over the seqlock, so toggling the layer
//     or a debug view does NOT re-inject (a re-injection re-rolls twin-panel routing).
//
// Staged names mirror the LUTs: "<left>_<top>.bin" (SDR/ACM) and "<left>_<top>_hdr.bin" (HDR).
#define DWM_HOOK_FALD_SUBDIR_A  "fald"
#define DWM_HOOK_FALD_SUBDIR_W  L"fald"

// faldFlags[i] layout. debugMode is the same 0..9 scale as the overlay path (shared/fald_shader.h):
// 0 = normal output, 4 = identity passthrough (the H4 bit-for-bit check), others are debug views.
// The whole word, bit by bit (a new switch takes a FREE bit with 0 = the old behaviour: an older host sends 0 there,
// an older resident DLL ignores it):
//   bit  0      ASSIGNED  DWM_HOOK_FALD_ENABLED_BIT     the layer on for the mode the monitor is in now
//   bits 1-4    ASSIGNED  DWM_HOOK_FALD_DEBUG_MASK      the debug view (0..15; 0 = normal output)
//   bit  5      ASSIGNED  DWM_HOOK_FALD_PEDMODE_BIT     per-channel pedestal
//   bit  6      ASSIGNED  DWM_HOOK_FALD_STAR_BIT        starfield balancing
//   bit  7      RETIRED   the glow fill (S2, removed 2026-10-07): never set, ignored
//   bits 8-10   RETIRED   the flank fade (removed 2026-11-12): never set, ignored
//   bit  11     ASSIGNED  DWM_HOOK_FALD_CORE_FORCE_BIT  the rate-cap governor forced off
//   bits 12-15  FREE      (never set by this host, never read by this DLL)
//   bits 16-19  ASSIGNED  DWM_HOOK_FALD_CORE_MASK       the always-on core's mode
//   bits 20-23  ASSIGNED  DWM_HOOK_FALD_CONV_HINT_MASK  the host-cached conv variant + 1 (0 = none)
//   bits 24-31  FREE      (never set by this host, never read by this DLL)
// A retired bit is not reused while a DLL that still reads it can be resident (it would read the old meaning).
#define DWM_HOOK_FALD_ENABLED_BIT   0x00000001u
#define DWM_HOOK_FALD_DEBUG_SHIFT   1
#define DWM_HOOK_FALD_DEBUG_MASK    0x0000001Eu   // bits 1-4
#define DWM_HOOK_FALD_PEDMODE_BIT   0x00000020u   // bit 5 (per-channel pedestal)
#define DWM_HOOK_FALD_DEBUG_MAX     15u

// Starfield (work guide S1). Bit 7 was the glow fill's (S2, removed 2026-10-07): never set, ignored.
#define DWM_HOOK_FALD_STAR_BIT      0x00000040u   // bit 6: starfield balancing
// Bits 8-10 were the flank fade's (bit 8 the fade, 9 its reserved item L, 10 its governor forced; removed 2026-11-12, tag
// archive/fald-flank-fade): never set by this host, ignored by this DLL. A resident DLL that predates the removal reads
// them 0 = the fade off.

static inline uint32_t DwmHookFaldPack(int enabled, uint32_t debugMode, int pedMode, int star = 0, int coreForce = 0) {
    if (debugMode > DWM_HOOK_FALD_DEBUG_MAX) debugMode = 0;
    return (enabled ? DWM_HOOK_FALD_ENABLED_BIT : 0u)
         | ((debugMode << DWM_HOOK_FALD_DEBUG_SHIFT) & DWM_HOOK_FALD_DEBUG_MASK)
         | (pedMode ? DWM_HOOK_FALD_PEDMODE_BIT : 0u)
         | (star ? DWM_HOOK_FALD_STAR_BIT : 0u)
         | (coreForce ? 0x00000800u : 0u);   // DWM_HOOK_FALD_CORE_FORCE_BIT (below)
}
static inline int      DwmHookFaldEnabled(uint32_t w)  { return (w & DWM_HOOK_FALD_ENABLED_BIT) != 0; }
static inline uint32_t DwmHookFaldDebugMode(uint32_t w) { return (w & DWM_HOOK_FALD_DEBUG_MASK) >> DWM_HOOK_FALD_DEBUG_SHIFT; }
static inline int      DwmHookFaldPedMode(uint32_t w)  { return (w & DWM_HOOK_FALD_PEDMODE_BIT) != 0; }
static inline int      DwmHookFaldStar(uint32_t w)     { return (w & DWM_HOOK_FALD_STAR_BIT) != 0; }
// The core layer's rate-cap governor (shared/fald_core_governor.h) forced off: INI [General] FaldCoreForce=1 — the full
// path on every present whatever it costs. Bit 11; a host that predates it sends 0 (the governor decides).
#define DWM_HOOK_FALD_CORE_FORCE_BIT 0x00000800u
static inline int      DwmHookFaldCoreForce(uint32_t w) { return (w & DWM_HOOK_FALD_CORE_FORCE_BIT) != 0; }
// The always-on core's mode (shared/fald_core_mode.h; FaldSettings::coreMode): bits 16-19, set by DwmHookFaldPackCore2 on
// top of DwmHookFaldPack. 0 = C (the core off), 4 = KC5 (the default; 1 / 2 / 3 were the removed test modes KC2c / KC3 /
// KC4); a host that predates it sends 0 = C; a mode the DLL does not run runs as C.
#define DWM_HOOK_FALD_CORE_SHIFT 16
#define DWM_HOOK_FALD_CORE_MASK  0x000F0000u
static inline uint32_t DwmHookFaldPackCore2(uint32_t w, uint32_t coreMode) {
    return (w & ~DWM_HOOK_FALD_CORE_MASK) | ((coreMode << DWM_HOOK_FALD_CORE_SHIFT) & DWM_HOOK_FALD_CORE_MASK);
}
static inline uint32_t DwmHookFaldCoreMode(uint32_t w) { return (w & DWM_HOOK_FALD_CORE_MASK) >> DWM_HOOK_FALD_CORE_SHIFT; }
// Host-cached conv-tune variant hint (bits 20-23, never used by older DLLs: 0 = no hint / auto-tune, 1..15 = variantIndex + 1).
#define DWM_HOOK_FALD_CONV_HINT_SHIFT 20
#define DWM_HOOK_FALD_CONV_HINT_MASK  0x00F00000u
static inline uint32_t DwmHookFaldPackConvHint(uint32_t w, uint32_t variantPlusOne) {
    return (w & ~DWM_HOOK_FALD_CONV_HINT_MASK) | ((variantPlusOne << DWM_HOOK_FALD_CONV_HINT_SHIFT) & DWM_HOOK_FALD_CONV_HINT_MASK);
}
static inline uint32_t DwmHookFaldConvHint(uint32_t w) { return (w & DWM_HOOK_FALD_CONV_HINT_MASK) >> DWM_HOOK_FALD_CONV_HINT_SHIFT; }

// ---------------------------------------------------------------------------
// The FALD governors' status, DLL -> host
// ---------------------------------------------------------------------------
// Per FALD entry of the DLL (position + mode) the core governor's state and numbers, for the host's FALD panel note,
// Events line and state.get. The host creates the section (beside the config, NULL DACL) and only reads it; the DLL opens it
// (retried rarely, never per present) and writes an entry when it changes, under the block's seqlock: it takes the
// write by a compare-exchange of `version` from even v to v + 1 (busy or odd = another writer — a second present thread
// or a second session's dwm.exe — and this write waits for a later present: no spin, no wait), copies, then stores
// v + 2. The host copies the block and keeps it only when `version` was even and unchanged across the copy. An older
// DLL never writes it: magic 0 = no status known.
#define DWM_HOOK_FALD_STATUS_NAME   L"Global\\DesktopLUT_DwmHook_FaldStatus"
#define DWM_HOOK_FALD_STATUS_MAGIC  0x53444C46u   // 'FLDS'
#define DWM_HOOK_FALD_STATUS_SLOTS  16

#pragma pack(push, 4)
// The core layer's rate-cap governor (shared/fald_core_governor.h), per entry: after the 16 retired flank-fade entries
// (a DLL that predates it never writes them: used 0 = no status known).
struct DwmHookFaldCoreStatusEntry {
    int32_t  left, top;              // the monitor (DwmHookMonitorConfig match key)
    uint32_t isHdr;                  // the mode of the entry (1 HDR, 0 SDR under ACM)
    uint32_t state;                  // FaldCoreGovState: 0 off, 1 running, 2 capped, 3 forced
    float    p90Us, budgetUs;        // the window's p90 of the full path's GPU time / the budget (15 % of the refresh)
    float    refreshMs, spacingMs;   // the refresh interval; capped: the wall time between full runs
    float    contentMs;              // the content-frame interval (median; information)
    uint32_t generation;             // the governor's: bumps on every state change
    uint32_t used;                   // 1 = this slot holds an entry
    uint32_t extra;                  // DwmHookFaldCoreExtra below (a DLL that predates it wrote 0 = unknown)
};
// DwmHookFaldCoreStatusEntry::extra (the overlay publishes the same word):
//   bits 0-7   the conv pass's sub-offsets per thread / variant code (0 = unknown)
//   bits 8-15  its auto-tune's state (shared/fald_conv_tune.h FaldConvTuner::State: 0 policy, 1 cached, 2 tuning, 3 tuned)
//   bits 16-19 the always-on core's mode applied (shared/fald_core_mode.h: 0 C, 4 KC5)
//   bit 20     the core runs (its shaders compiled and its textures exist)
//   bits 24-27 why the layer is refusing to run (DwmHookFaldRefusal, 0 = no refusal / older DLL)
//   bits 28-30 saturated count (0..7) of twin-context concurrent borrow drops seen since last build
//   bits 21-23, bit 31: FREE (written 0 by DwmHookFaldCoreExtra; a reader must mask, not compare the whole word)
enum DwmHookFaldRefusal : uint32_t {
    DWM_HOOK_FALD_REFUSAL_NONE         = 0,
    DWM_HOOK_FALD_REFUSAL_NO_FILE      = 1,  // panel file missing or not staged
    DWM_HOOK_FALD_REFUSAL_BAD_FILE     = 2,  // file failed to parse or wrong transfer for mode
    DWM_HOOK_FALD_REFUSAL_LATTICE      = 3,  // panel lattice does not fit display resolution
    DWM_HOOK_FALD_REFUSAL_TWIN_ROUTING = 4,  // identical twin routing is unconfirmed / guessed
    DWM_HOOK_FALD_REFUSAL_BUILD_FAILED = 5,  // GPU resource / table creation failed
    DWM_HOOK_FALD_REFUSAL_LEGACY_SDR   = 6,  // non-FP16 back buffer (legacy SDR)
};
static inline uint32_t DwmHookFaldCoreExtra(uint32_t convSo, uint32_t tuneState, uint32_t coreMode, int coreOn,
                                            uint32_t refusal = 0u, uint32_t twinDrops = 0u) {
    if (twinDrops > 7u) twinDrops = 7u;
    return (convSo & 0xFFu) | ((tuneState & 0xFFu) << 8) | ((coreMode & 0xFu) << 16) | (coreOn ? (1u << 20) : 0u)
         | ((refusal & 0xFu) << 24) | ((twinDrops & 0x7u) << 28);
}
static inline uint32_t DwmHookFaldCoreExtraSo(uint32_t w)        { return w & 0xFFu; }
static inline uint32_t DwmHookFaldCoreExtraTune(uint32_t w)      { return (w >> 8) & 0xFFu; }
static inline uint32_t DwmHookFaldCoreExtraCoreMode(uint32_t w)  { return (w >> 16) & 0xFu; }
static inline int      DwmHookFaldCoreExtraCoreOn(uint32_t w)    { return (w & (1u << 20)) != 0u; }
static inline uint32_t DwmHookFaldCoreExtraRefusal(uint32_t w)   { return (w >> 24) & 0xFu; }
static inline uint32_t DwmHookFaldCoreExtraTwinDrops(uint32_t w) { return (w >> 28) & 0x7u; }
struct DwmHookFaldStatus {
    volatile uint32_t version;       // seqlock, written by the DLL (see above)
    uint32_t magic;                  // DWM_HOOK_FALD_STATUS_MAGIC once a DLL wrote
    uint32_t dwmPid;                 // the writer
    uint32_t _reserved;              // FREE: written 0 (the section is zeroed at creation), never read
    // the flank fade governor's entries (48 bytes each; removed 2026-11-12): never written by this DLL, never read by
    // this host. Kept so `core` stays where a resident DLL that predates the removal writes it (an older DLL with the
    // fade off never wrote them either).
    uint32_t _retiredFadeEntry[DWM_HOOK_FALD_STATUS_SLOTS][12];
    DwmHookFaldCoreStatusEntry core[DWM_HOOK_FALD_STATUS_SLOTS];
};
#pragma pack(pop)
static_assert(sizeof(DwmHookFaldCoreStatusEntry) == 48, "DwmHookFaldCoreStatusEntry layout");
static_assert(offsetof(DwmHookFaldStatus, core) == 16 + 48 * DWM_HOOK_FALD_STATUS_SLOTS, "core must stay after the retired fade entries");
static_assert(sizeof(DwmHookFaldStatus) == 16 + 96 * DWM_HOOK_FALD_STATUS_SLOTS, "DwmHookFaldStatus layout");

// ---------------------------------------------------------------------------
// Tuning tail — the starfield parameters (floats), appended AFTER DwmHookSharedConfig
// ---------------------------------------------------------------------------
// The head struct above is frozen at 464 bytes (an older DwmHook.dll still resident in dwm.exe maps
// exactly that much). The host creates the mapping sizeof(DwmHookSharedConfigEx) long; an old DLL
// maps the first 464 bytes and never sees the tail, a new DLL paired with an old host (464-byte
// mapping) fails to map the full size, falls back to the head and runs starfield on its
// defaults. The tail is written inside the SAME seqlock as the head (the head's `version`), so a
// reader copies head + tail in one consistent snapshot. `magic` + `layoutVersion` + `tuningBytes`
// let a reader reject a tail it does not understand instead of misreading it.
// Host <-> DLL signalling for the FALD layer in hook mode. Auto-reset events in the SESSION namespace (Local\: dwm.exe
// and the host share the user's session; another session's dwm.exe cannot cross-signal), created by the host, opened by
// the DLL (open retried rarely, never per frame), signalled with SetEvent only (no wait in the present path).
//
// LED-lag settle hold. DWM presents nothing on a static desktop, but the temporal state keeps moving for a few
// refreshes after the last content change. Per monitor (named by its desktop left/top):
//   SETTLE  — signalled on every run while that monitor still owes settle frames;
//   CONTENT — signalled on every run that carried new content (content is flowing: DWM is presenting anyway).
// The host kicks a monitor — re-paints a 1 x 1 px click-through window at its top-left pixel once per composition —
// only while it owes settle frames AND no content arrived since the last composition, and stops once SETTLE has been
// quiet for a while. The DLL does not count a present whose dirty rects all lie inside a KICK_ZONE box at any corner
// as new content (the kick must not re-arm the hold it exists to finish; any corner: a rotated back buffer).
#define DWM_HOOK_FALD_SETTLE_EVENT_FMT  L"Local\\DesktopLUT_DwmHook_FaldSettle_%d_%d"
#define DWM_HOOK_FALD_CONTENT_EVENT_FMT L"Local\\DesktopLUT_DwmHook_FaldContent_%d_%d"
// PRIME — the DLL asks for one full-screen recomposition: an enabled FALD monitor whose clean copy is not (or no
// longer) primed. Throttled on both sides (at most ~1 per second).
#define DWM_HOOK_FALD_PRIME_EVENT       L"Local\\DesktopLUT_DwmHook_FaldPrime"
#define DWM_HOOK_FALD_KICK_PX       1
#define DWM_HOOK_FALD_KICK_ZONE_PX  16

// ---------------------------------------------------------------------------
// Live edit preview (src/mhc_preview.h)
// ---------------------------------------------------------------------------
// While a display's MHC correction grayscale is edited, its scanout runs an identity profile and the hook applies the
// display's profile instead, as the last step of its pass (shared/mhc_scanout_hlsl.h): exactly the matrix and LUT
// entries the bake writes, so the preview is the bake. Its own mapping: the LUTs are 48 KB, and the config is copied
// onto the present thread's stack on every change. The host writes the block under its own seqlock, THEN publishes
// its `gen` in DwmHookSharedConfig::mhcPreviewGen (0 = no preview). The DLL copies the block when that generation
// moves (accepting it only when `gen` matches), uploads it, and writes the generation to `ackGen`: the host knows the
// resident DLL applies it (an older DLL never acks, and the host then does not start the edit).
#define DWM_HOOK_MHC_PREVIEW_NAME     L"Global\\DesktopLUT_DwmHook_MhcPreview"
#define DWM_HOOK_MHC_PREVIEW_MAGIC    0x56504D44u   // 'DMPV'
#define DWM_HOOK_MHC_PREVIEW_LUT_MAX  4096

#pragma pack(push, 4)
struct DwmHookMhcPreview {
    volatile uint32_t version;       // seqlock: odd = write in progress, even = complete
    uint32_t magic;                  // DWM_HOOK_MHC_PREVIEW_MAGIC
    uint32_t gen;                    // the generation this block is (DwmHookSharedConfig::mhcPreviewGen)
    int32_t  left, top;              // the monitor (DwmHookMonitorConfig match key)
    uint32_t isHdr;                  // the mode it is for: applied only while the monitor is in it
    uint32_t lutSize;                // entries per channel: 1024 SDR, 4096 HDR
    uint32_t _pad;
    float    matrix[9];              // as-applied linear RGB->RGB, row-major (MhcScanout::applied)
    uint32_t _pad2[3];
    float    lut[3][DWM_HOOK_MHC_PREVIEW_LUT_MAX];   // R, G, B: the profile's LUT entries (s15Fixed16 values)
    volatile uint32_t ackGen;        // written by the DLL (outside the seqlock): the generation it now applies
};
#pragma pack(pop)
static_assert(offsetof(DwmHookMhcPreview, matrix) == 32, "DwmHookMhcPreview layout");
static_assert(offsetof(DwmHookMhcPreview, lut) == 80, "DwmHookMhcPreview layout");
static_assert(sizeof(DwmHookMhcPreview) == 80 + 3 * 4 * DWM_HOOK_MHC_PREVIEW_LUT_MAX + 4, "DwmHookMhcPreview layout");

// ---------------------------------------------------------------------------
// Standing MHC stages (src/mhc_fallback.h)
// ---------------------------------------------------------------------------
// A display whose colour-profile store belongs to another monitor (a TV in standby listed first under its source) is
// one Windows cannot send a calibration to. While that lasts, and only when its hardware holds no calibration, the hook
// applies the display's MHC profile itself: the same last step of the pass as the live edit preview above, standing,
// one entry per display. The preview wins on the display it edits. The host writes the whole block under its seqlock,
// THEN publishes its `gen` in DwmHookSharedConfig::mhcStandingGen (0 = no stage). An entry carries its own
// `contentGen`: the DLL uploads only entries whose content moved, and writes the content generation it has DRAWN for a
// slot to ackGen[slot] (outside the seqlock), so the host knows the resident DLL shows it.
#define DWM_HOOK_MHC_STANDING_NAME    L"Global\\DesktopLUT_DwmHook_MhcStanding"
#define DWM_HOOK_MHC_STANDING_MAGIC   0x53484D44u   // 'DMHS'

#pragma pack(push, 4)
struct DwmHookMhcStandingEntry {
    uint32_t contentGen;             // 0 = empty slot; else moves whenever this entry's content does
    int32_t  left, top;              // the monitor (DwmHookMonitorConfig match key)
    uint32_t isHdr;                  // the mode it is for: applied only while the monitor is in it
    uint32_t lutSize;                // entries per channel: 1024 SDR, 4096 HDR
    uint32_t _pad[3];
    float    matrix[9];              // as-applied linear RGB->RGB, row-major (MhcScanout::applied)
    uint32_t _pad2[3];
    float    lut[3][DWM_HOOK_MHC_PREVIEW_LUT_MAX];   // R, G, B: the profile's LUT entries
};
struct DwmHookMhcStanding {
    volatile uint32_t version;       // seqlock: odd = write in progress, even = complete
    uint32_t magic;                  // DWM_HOOK_MHC_STANDING_MAGIC
    uint32_t gen;                    // the generation this block is (DwmHookSharedConfig::mhcStandingGen)
    uint32_t _pad;
    DwmHookMhcStandingEntry entry[MAX_DWM_HOOK_MONITORS];
    volatile uint32_t ackGen[MAX_DWM_HOOK_MONITORS];   // written by the DLL: the contentGen it has drawn per slot
};
#pragma pack(pop)
static_assert(offsetof(DwmHookMhcStandingEntry, matrix) == 32, "DwmHookMhcStandingEntry layout");
static_assert(offsetof(DwmHookMhcStandingEntry, lut) == 80, "DwmHookMhcStandingEntry layout");
static_assert(sizeof(DwmHookMhcStandingEntry) == 80 + 3 * 4 * DWM_HOOK_MHC_PREVIEW_LUT_MAX, "DwmHookMhcStandingEntry layout");
static_assert(offsetof(DwmHookMhcStanding, entry) == 16, "DwmHookMhcStanding layout");
static_assert(offsetof(DwmHookMhcStanding, ackGen) == 16 + MAX_DWM_HOOK_MONITORS * sizeof(DwmHookMhcStandingEntry),
              "DwmHookMhcStanding layout");

// Pure gate shared by dwm_hook's attach check and DirectFlip suppression: any staged LUT, active tonemapper,
// active FALD layer, live-edit MHC preview, or standing MHC fallback stage requires DWM composition and hooks.
inline bool DwmHookHasActiveWork(int lutCount, bool hasTonemap, bool hasFald,
                                 uint32_t mhcPreviewGen, uint32_t mhcStandingGen) {
    return lutCount > 0 || hasTonemap || hasFald || mhcPreviewGen != 0 || mhcStandingGen != 0;
}

#define DWM_HOOK_TAIL_MAGIC          0x444C4654u   // 'TFLD'
#define DWM_HOOK_TAIL_LAYOUT_VERSION 1u

struct DwmHookFaldTuning {           // per monitors[] index: the settings of the mode it is in NOW
    // starfield (CB words 52-65; same fields and clamps as src FaldStarfieldSettings)
    // _retiredStarLift held the starfield's lift (retired 2026-10-26): written 0, never read. Kept so the fields stay
    // where an already-resident DLL (layoutVersion 1) reads them — and that DLL reads lift 0 from it.
    float    starEven, _retiredStarLift, starTargetGain, starTargetSigma;
    float    starKeepNits, starCapNits, starStrength, starAreaLo;
    float    starAreaHi, starPeakHi, starNbLo, starNbHi;
    uint32_t starReach, starEvenReach;
    // three words that held the glow fill's settings (S2, removed 2026-10-07): written 0, never read. Kept so the
    // fields below stay where an already-resident DLL (layoutVersion 1) reads them.
    uint32_t _retiredGlow[3];
    // LED lag = the temporal drive state (shared/fald_temporal.h FaldTemporalSettings) + the monitor's refresh period
    // (mode 3's grid). Taken from _reserved: a tail from a host that predates them reads 0 = LED lag off.
    uint32_t tempMode;               // 0 off, 3 panel clock (1 / 2, the removed first-order modes, run as off)
    // the removed modes 1 / 2's time constants and delay (2026-11-12): written 0, never read. Kept so the fields below stay
    // where an already-resident DLL (layoutVersion 1) reads them.
    float    _retiredTauRiseMs, _retiredTauFallMs;
    uint32_t _retiredDelayFrames;
    float    tempClockClosure;
    int32_t  tempClockParity;        // -1 unknown, 0, 1
    float    refreshMs;              // exact nominal refresh period of this monitor (DisplayConfig vSyncFreq); 0 = unknown
    // FALD panel file live delivery (DwmHookFaldPanelBlob below): the generation of the file this monitor's layer is
    // to hold, per mode — index 0 = SDR (ACM), 1 = HDR. BOTH modes, unlike the fields above (a file delivered for the
    // other mode waits there). 0 = the file staged at injection. Taken from _reserved: a host that predates it writes
    // 0, and a DLL that predates it never reads it (the host then re-injects: DWM_HOOK_FALD_PANEL_LIVE_EVENT).
    uint32_t panelGen[2];
    // DesktopLUT's own windows on this monitor while a FALD view is on (shared/fald_exempt.h): up to three rects in
    // monitor pixels, packed by FaldExemptPack (0 = none). The pixel pass draws them again with the view off, so the
    // interface stays readable. Taken from _reserved: a host that predates it writes 0 (no rect: the view everywhere, as
    // before), a DLL that predates it never reads it. Written only for a monitor whose view is on (else all 0).
    uint32_t exempt[6];              // FALD_EXEMPT_WIRE_WORDS (26 + 6 = 32 words, no room left without a layout bump)
};
static_assert(sizeof(DwmHookFaldTuning) == 128, "DwmHookFaldTuning must be 128 bytes");
static_assert(offsetof(DwmHookFaldTuning, panelGen) == 96, "panelGen must sit where _reserved[0] was");
static_assert(offsetof(DwmHookFaldTuning, exempt) == 104, "exempt must sit where _reserved[0] was");

struct DwmHookSharedConfigTail {
    uint32_t magic;                  // DWM_HOOK_TAIL_MAGIC
    uint32_t layoutVersion;          // DWM_HOOK_TAIL_LAYOUT_VERSION
    uint32_t tuningBytes;            // sizeof(DwmHookFaldTuning) as the writer knew it
    uint32_t _pad;
    DwmHookFaldTuning fald[MAX_DWM_HOOK_MONITORS];
};

struct DwmHookSharedConfigEx {
    DwmHookSharedConfig     head;    // offset 0: the frozen layout, seqlock `version` first
    DwmHookSharedConfigTail tail;    // offset 464
};
static_assert(sizeof(DwmHookSharedConfigTail) == 16 + 128 * MAX_DWM_HOOK_MONITORS, "tail layout");
static_assert(sizeof(DwmHookSharedConfigEx) == 464 + sizeof(DwmHookSharedConfigTail), "head must stay at 464");

// ---------------------------------------------------------------------------
// FALD panel file live delivery (no re-injection)
// ---------------------------------------------------------------------------
// The panel file is staged as a file and read at attach (DWM_HOOK_FALD_SUBDIR above). A CHANGE of it while the hook is
// resident reaches the DLL through shared memory instead (re-injecting blinked the layer off for ~1 s on every switch,
// which made a live A/B of two panel files impossible to judge). Per delivery the host
//   1. reads and validates the file with the parser the DLL uses (shared/fald_panel.h ParseFaldPanelParams), its
//      transfer against the mode, its lattice and zone sweep against the display — a file it refuses is never
//      delivered (the host re-injects instead, the old path);
//   2. creates a NEW named section DWM_HOOK_FALD_PANEL_NAME_FMT (its pid + a host-wide generation, never 0): a
//      DwmHookFaldPanelBlob header, then the file's bytes unchanged. Written completely, then never again;
//   3. publishes the generation in the shared config (DwmHookFaldTuning::panelGen[mode] of that monitor's entry,
//      inside the config's seqlock) — the DLL cannot know the name before the section is complete — and only then
//      closes the section it superseded.
// The DLL, on a present of that monitor whose config carries a generation it has not processed for that mode, opens
// the section, copies the header out (SEH-guarded), checks it (magic, size, generation, position, mode:
// shared/fald_panel_live.h FaldPanelBlobCheck) and parses the payload straight from the view with the staged file's
// parser (+ transfer vs mode), under the panel table's lock (TRIED: a present that finds it busy takes the delivery
// on a later present). Accepted: it replaces the file the DLL holds for that (position, mode), keeping the last BUILT
// one; the monitor's layer rebuilds its panel resources at its next run in that mode and switches over between two
// presents, keeping its clean source primed. A file whose resources cannot be built goes back to the last built one
// (the layer keeps running on it; a layer not running stays off). Refused: nothing changes. Either way the DLL writes
// its verdict into the section (ackGen / ackStatus), and a generation is processed once (even with a full table). The
// host follows the verdicts: its staging set and state.get name what the hook HOLDS, and a delivery refused, not
// buildable or unanswered falls back to the re-injection, once per failed file. One section per generation, so a
// reader can never see a half-rewritten block. A re-injection stages the CURRENT file again and starts every
// generation over at 0 (= the staged file). Two dwm.exe processes (a second session) read the same sections and share
// one verdict word per section: the last writer's verdict is what the host sees (status reporting only).
#define DWM_HOOK_FALD_PANEL_NAME_FMT    L"Global\\DesktopLUT_DwmHook_FaldPanel_%lu_%lu"   // host pid, generation
// Created by a DLL that takes live deliveries (beside the heartbeat event, closed with it). An older resident DLL has
// none: the host then changes a panel file by re-injecting, as before.
#define DWM_HOOK_FALD_PANEL_LIVE_EVENT  L"Global\\DesktopLUT_DwmHook_FaldPanelLive"
#define DWM_HOOK_FALD_PANEL_MAGIC       0x504C4446u   // 'FDLP'
// A payload above this is refused on both sides (real panel files are < 1 MB; the parser's own bounds allow ~34 MB).
#define DWM_HOOK_FALD_PANEL_MAX_BYTES   (64u << 20)

// DwmHookFaldPanelBlob::ackStatus (written by the DLL)
#define DWM_HOOK_FALD_PANEL_ACK_NONE         0u   // not processed yet
#define DWM_HOOK_FALD_PANEL_ACK_INGESTED     1u   // parsed and held for that (position, mode): the layer takes it at its next run there
#define DWM_HOOK_FALD_PANEL_ACK_APPLIED      2u   // the layer runs on it
#define DWM_HOOK_FALD_PANEL_ACK_REFUSED      3u   // the block or the file is invalid: the previous file stays
#define DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED 4u   // its GPU resources could not be built: the DLL went back to the last
                                                  // file it built (a layer not running stays off, as with a staged file)

#pragma pack(push, 4)
struct DwmHookFaldPanelBlob {
    uint32_t magic;                  // DWM_HOOK_FALD_PANEL_MAGIC
    uint32_t headerBytes;            // sizeof(DwmHookFaldPanelBlob): the payload starts here
    uint32_t gen;                    // the generation this section is (its name carries it too)
    int32_t  left, top;              // the monitor (DwmHookMonitorConfig match key)
    uint32_t isHdr;                  // the mode the file is for: 1 = HDR (a PQ fit), 0 = SDR under ACM (a gamma fit)
    uint32_t payloadBytes;           // the panel file's size; its bytes follow the header unchanged
    uint32_t _pad;
    volatile uint32_t ackGen;        // written by the DLL: the generation of its verdict (== gen once processed)
    volatile uint32_t ackStatus;     // written by the DLL: DWM_HOOK_FALD_PANEL_ACK_*
    uint32_t _reserved[2];           // FREE: the host writes 0, the DLL's header check does not read them
};
#pragma pack(pop)
static_assert(sizeof(DwmHookFaldPanelBlob) == 48, "DwmHookFaldPanelBlob layout");
static_assert(offsetof(DwmHookFaldPanelBlob, ackGen) == 32, "DwmHookFaldPanelBlob layout");

// ---------------------------------------------------------------------------
// Config V2 Extension — appended AFTER frozen DwmHookSharedConfigEx (offset 1504)
// ---------------------------------------------------------------------------
// Keeps DwmHookSharedConfig (464 B) and DwmHookSharedConfigEx (1504 B, layoutVersion 1)
// byte-identical so any older resident DLL continues reading head + FALD tuning tail safely.
// Written inside the SAME head seqlock (ex.head.version), so head + tail + ext are snapshotted atomically.
#define DWM_HOOK_EXT_MAGIC   0x32454D44u   // 'DME2'
#define DWM_HOOK_EXT_VERSION 1u

// Per-monitor policyFlags bits (0 = default/legacy behavior):
#define DWM_HOOK_POLICY_NEEDS_COMPOSITION    0x00000001u  // CP3: monitor requires DWM composition (selective iFlip/VRR)
#define DWM_HOOK_POLICY_VRR_PASSTHROUGH      0x00000002u  // CP3: dynamic per-window VRR passthrough active on this monitor
// 0x00000004u reserved (process-wide SDR Gamma 2.2 lives in DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK)
#define DWM_HOOK_POLICY_ACM_WIDE_RESIDUAL    0x00000008u  // CP4: ACM SDR wide-gamut residual preservation
#define DWM_HOOK_POLICY_BT2390_CHROMA_SCALE  0x00000010u  // CP4: BT.2390 Annex 5 ICtCp chroma scaling
#define DWM_HOOK_POLICY_DEBAND               0x00000020u  // CP5: dirty-rect-safe FP16 debanding
#define DWM_HOOK_POLICY_WARMTH               0x00000040u  // CP5: CAT16 perceptual circadian matrix
#define DWM_HOOK_POLICY_ANALYSIS_SHIFT       8u           // CP5: bits 8-11: 0=off, 1=heatmap, 2=gamut, 3=zebra
#define DWM_HOOK_POLICY_ANALYSIS_MASK        0x00000F00u

// Global feature flags (DwmHookSharedConfigExt::globalFlags, 0 = legacy behavior):
#define DWM_HOOK_GLOBAL_SELECTIVE_IFLIP      0x00000001u  // CP3: per-monitor vt[36] selective iFlip active
#define DWM_HOOK_GLOBAL_SELECTIVE_MPO        0x00000002u  // CP3: experimental selective MPO promotion
#define DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK     0x00000004u  // CP4: per-surface SDR 2.2 gamma (CreatePixelShader + live notifier eviction)
// 0x00000008u reserved for future software-cursor enforcement
#define DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD 0x00000010u // CP4: mixed HDR + ACM SDR guard (apply 2.2 only when SDRBoost > 1.001)
#define DWM_HOOK_GLOBAL_SDR_GAMMA22_ARM_ONLY  0x00000020u // CP4: arm CreatePixelShader + live eviction at attach without latching ON (calibration/pause/arming)

#pragma pack(push, 4)
struct DwmHookMonitorExt {
    uint32_t adapterLuidLow;         // DisplayConfig sourceInfo.adapterId.LowPart
    int32_t  adapterLuidHigh;        // DisplayConfig sourceInfo.adapterId.HighPart
    uint32_t vidPnSourceId;          // DisplayConfig sourceInfo.id (matches IOverlaySwapChain::vt[28])
    uint32_t vidPnTargetId;          // DisplayConfig targetInfo.id (matches IOverlaySwapChain::vt[29])
    uint32_t identityValid;          // 1 = LUID + VidPnSourceId valid (deterministic 25H2 matching)
    uint32_t linkBpc;                // Active wire bits-per-color (8, 10, 12; 0 = unknown/default 10)
    uint32_t lutGen[2];              // Hot 3D LUT delivery generation: [0]=SDR, [1]=HDR (0 = staged at attach)
    uint32_t policyFlags;            // DWM_HOOK_POLICY_*
    float    sdrWhiteNits;           // Windows SDR content white level on this display (default 80.0)
    float    debandStrength;         // FP16 deband strength (0..1)
    float    warmthMatrix[9];        // Row-major 3x3 linear CAT16 circadian matrix (identity when off)
    uint32_t _reserved[4];           // Zero-filled for future growth
};
static_assert(sizeof(DwmHookMonitorExt) == 96, "DwmHookMonitorExt must be 96 bytes");

struct DwmHookSharedConfigExt {
    uint32_t magic;                  // DWM_HOOK_EXT_MAGIC
    uint32_t version;                // DWM_HOOK_EXT_VERSION
    uint32_t entryBytes;             // sizeof(DwmHookMonitorExt)
    uint32_t globalFlags;            // DWM_HOOK_GLOBAL_*
    DwmHookMonitorExt mon[MAX_DWM_HOOK_MONITORS];
};
static_assert(sizeof(DwmHookSharedConfigExt) == 16 + 96 * MAX_DWM_HOOK_MONITORS, "DwmHookSharedConfigExt layout");

struct DwmHookSharedConfigV2 {
    DwmHookSharedConfigEx  ex;       // offset 0..1504: frozen v1 head + FALD tuning tail
    DwmHookSharedConfigExt ext;      // offset 1504..2288: deterministic identity, hot LUT gens, per-monitor policies
};
static_assert(offsetof(DwmHookSharedConfigV2, ext) == sizeof(DwmHookSharedConfigEx), "V2 ext must immediately follow Ex");
static_assert(sizeof(DwmHookSharedConfigV2) == sizeof(DwmHookSharedConfigEx) + sizeof(DwmHookSharedConfigExt), "V2 layout");
#pragma pack(pop)

// ---------------------------------------------------------------------------
// Hot 3D LUT live delivery (zero DLL re-injection, mirrors DwmHookFaldPanelBlob)
// ---------------------------------------------------------------------------
// Host writes a new immutable named section per generation, then publishes gen in ext.mon[i].lutGen[isHdr].
// DLL opens the section on the next Present of that monitor, validates all floats, creates a new ID3D11Texture3D
// + SRV (or clears the slot if lutSize == 0), atomically swaps it in, and writes ackStatus + ackGen.
#define DWM_HOOK_LUT_BLOB_NAME_FMT   L"Global\\DesktopLUT_DwmHook_LutBlob_%lu_%lu"  // host pid, generation
#define DWM_HOOK_LUT_LIVE_EVENT      L"Global\\DesktopLUT_DwmHook_LutLive"
#define DWM_HOOK_LUT_BLOB_MAGIC      0x4254554Cu   // 'LUTB'
#define DWM_HOOK_LUT_MAX_BYTES       ((32u << 20) + 64u)  // 128^3 * 16 B + header

#define DWM_HOOK_LUT_ACK_NONE        0u
#define DWM_HOOK_LUT_ACK_APPLIED     1u
#define DWM_HOOK_LUT_ACK_REFUSED     2u
#define DWM_HOOK_LUT_ACK_CLEARED     3u

#pragma pack(push, 4)
struct DwmHookLutBlob {
    uint32_t magic;                  // DWM_HOOK_LUT_BLOB_MAGIC
    uint32_t headerBytes;            // sizeof(DwmHookLutBlob) == 48
    uint32_t gen;                    // host-wide generation (> 0)
    int32_t  left, top;              // monitor match key
    uint32_t isHdr;                  // 0 = SDR, 1 = HDR
    uint32_t lutSize;                // 0 = clear LUT; else 2..128
    uint32_t payloadBytes;           // 0 when lutSize == 0; else lutSize^3 * 16 (float32 RGBA)
    volatile uint32_t ackGen;        // written by DLL (InterlockedExchange) after ackStatus
    volatile uint32_t ackStatus;     // DWM_HOOK_LUT_ACK_*
    uint32_t _reserved[2];
};
#pragma pack(pop)
static_assert(sizeof(DwmHookLutBlob) == 48, "DwmHookLutBlob layout");
static_assert(offsetof(DwmHookLutBlob, ackGen) == 32, "DwmHookLutBlob ackGen offset");

// ---------------------------------------------------------------------------
// Positive per-monitor hook telemetry, DLL -> host (per-slot seqlock, zero-syscall steady state)
// ---------------------------------------------------------------------------
// Host creates the section beside FaldStatus (SectionShared). DLL opens once lazily and updates each
// monitor's slot under a per-slot odd/even seqlock inside Present so the host (and ETW bypass detector)
// has positive, tear-free proof of whether the hook is actively shading every configured display.
#define DWM_HOOK_TELEMETRY_NAME      L"Global\\DesktopLUT_DwmHook_Telemetry"
#define DWM_HOOK_TELEMETRY_MAGIC     0x4D4C5444u   // 'DTLM'
#define DWM_HOOK_TELEMETRY_VERSION   1u
// Persistent per-dwm.exe-PID kernel marker created by DwmHook.dll on the first BoostSDRLuminance splice
// and intentionally never closed inside dwm.exe so the host accurately detects a live splice across restarts.
#define DWM_HOOK_SDR_GAMMA_SPLICED_FMT L"Global\\DesktopLUT_DwmHook_SdrGammaSpliced_%lu"
static inline void DwmHookSdrGammaSplicedEventName(uint32_t dwmPid, wchar_t* out, size_t cap) {
    if (!out || cap == 0) return;
    swprintf_s(out, cap, DWM_HOOK_SDR_GAMMA_SPLICED_FMT, (unsigned long)dwmPid);
}

#define DWM_HOOK_BYPASS_NONE         0x00000000u
#define DWM_HOOK_BYPASS_PROTECTED    0x00000001u   // hardware-protected / DRM restricted surface
#define DWM_HOOK_BYPASS_FOREIGN_DEV  0x00000002u   // multi-GPU foreign ID3D11Device
#define DWM_HOOK_BYPASS_NO_WORK      0x00000004u   // no active LUT / TM / FALD / MHC stage
#define DWM_HOOK_BYPASS_UNSUP_FMT    0x00000008u   // unsupported back-buffer DXGI format
#define DWM_HOOK_BYPASS_VRR_SUSPEND  0x00000010u   // CP3: per-window VRR passthrough active

#pragma pack(push, 4)
struct DwmHookMonitorTelemetry {
    volatile uint32_t seq;           // Odd while DLL writes this slot; even when stable (host seqlock)
    int32_t  left, top;              // Monitor desktop origin
    uint32_t adapterLuidLow;         // Matched VidPn adapter LUID low
    int32_t  adapterLuidHigh;        // Matched VidPn adapter LUID high
    uint32_t vidPnSourceId;          // Matched VidPn source ID
    uint32_t vidPnTargetId;          // Matched VidPn target ID
    uint32_t dxgiFormat;             // Last observed back-buffer DXGI_FORMAT
    uint16_t colorMode;              // 0=SDR, 1=HDR, 2=ACM SDR
    uint16_t routingMethod;          // CtxPosMethod (10 = deterministic VidPn identity)
    uint32_t bypassFlags;            // DWM_HOOK_BYPASS_* bitmask on last Present
    uint32_t appliedLutGen[2];       // Last applied hot LUT generation [0]=SDR, [1]=HDR
    volatile uint32_t presentCount;  // Monotonic count of Presents seen by hook
    volatile uint32_t lutDrawnCount; // Monotonic count of Presents where LUT/TM/MHC pass drew
    volatile uint32_t faldDrawnCount;// Monotonic count of Presents where FALD ran
    volatile uint32_t lastTickMs;    // GetTickCount() of last Present (user-mode KUSER_SHARED_DATA, ~2 ns)
};
static_assert(sizeof(DwmHookMonitorTelemetry) == 64, "DwmHookMonitorTelemetry must be 64 bytes (cache-line sized)");

// Capability / state bits packed into DwmHookTelemetryBlock::sdrGammaHookArmed (nonzero == armed for legacy readers).
#define DWM_HOOK_SDR_GAMMA_FLAG_ARMED      0x00000001u   // ID3D11Device::CreatePixelShader detour installed
#define DWM_HOOK_SDR_GAMMA_FLAG_LIVE_AVAIL 0x00000002u   // RSDS-verified two-phase resource-list live eviction ready
#define DWM_HOOK_SDR_GAMMA_FLAG_LATCHED    0x00000004u   // render-thread splice latch is ON
#define DWM_HOOK_SDR_GAMMA_FLAG_ACM_GUARD  0x00000008u   // HDR-only (SDRBoost > 1.001) template latched for mixed ACM SDR

// CP4 live-eviction sweep result codes (DwmHookSdrGammaStatus::lastResult).
enum DwmHookSdrGammaSweepResult : uint32_t {
    DWM_HOOK_SDR_SWEEP_NONE         = 0,
    DWM_HOOK_SDR_SWEEP_OK           = 1,
    DWM_HOOK_SDR_SWEEP_BUSY         = 2,   // g_DeviceManager CS contended — retry next present
    DWM_HOOK_SDR_SWEEP_ABORT_PHASE1 = 3,   // read-only validation anomaly — zero mutations performed
    DWM_HOOK_SDR_SWEEP_FAULT_PHASE2 = 4,   // SEH fault in phase 2 — further sweeps halted
    DWM_HOOK_SDR_SWEEP_NO_CAP       = 5,   // live eviction unavailable (passive CreatePixelShader fallback)
};

#define DWM_HOOK_SDR_STATUS_MAGIC   0x34504344u   // 'DCP4'
#define DWM_HOOK_SDR_STATUS_VERSION 1u

// Attach-time DLL installation flags packed into DwmHookSdrGammaStatus::hookCaps (0 = older DLL / unknown).
#define DWM_HOOK_CAP_KNOWN               0x00000001u   // DLL populates hookCaps
#define DWM_HOOK_CAP_COMPOSITION_PATCHES 0x00000002u   // DirectFlip / OverlayTestMode / DisableIndependentFlip patches installed
#define DWM_HOOK_CAP_SELECTIVE_IFLIP     0x00000004u   // CP3 per-monitor vt[36] Selective iFlip installed
#define DWM_HOOK_CAP_SELECTIVE_MPO       0x00000008u   // CP3 experimental Selective MPO installed

struct DwmHookTelemetryBlock {
    uint32_t magic;                  // DWM_HOOK_TELEMETRY_MAGIC
    uint32_t version;                // DWM_HOOK_TELEMETRY_VERSION
    volatile uint32_t dwmPid;        // Writer dwm.exe PID
    volatile uint32_t activeSlots;   // Number of populated slots (0..MAX_DWM_HOOK_MONITORS)
    DwmHookMonitorTelemetry slots[MAX_DWM_HOOK_MONITORS];
    volatile uint32_t sdrGammaSpliceCount; // CP4: >0 while rewritten BoostSDRLuminance pixel shaders are active
    volatile uint32_t sdrGammaHookArmed;   // CP4: DWM_HOOK_SDR_GAMMA_FLAG_* bitmask (bit 0 = CreatePixelShader detour armed)
};
static_assert(sizeof(DwmHookTelemetryBlock) == 16 + 64 * MAX_DWM_HOOK_MONITORS + 8, "DwmHookTelemetryBlock layout");

// Version-2 tail appended after DwmHookTelemetryBlock (read via odd/even `seq` seqlock; older readers mapping
// sizeof(DwmHookTelemetryBlock) see the exact unchanged 536-byte head).
struct DwmHookSdrGammaStatus {
    uint32_t magic;                  // DWM_HOOK_SDR_STATUS_MAGIC
    uint32_t version;                // DWM_HOOK_SDR_STATUS_VERSION
    volatile uint32_t seq;           // odd = write in progress, even = consistent snapshot
    uint32_t capability;             // 0 = passive/unavailable, 1 = census-only, 2 = full live two-phase eviction
    uint32_t latched;                // 1 = splice latched ON, 0 = latched OFF
    uint32_t acmGuarded;             // 1 = HDR-only (SDRBoost > 1.001) template active
    uint32_t serial;                 // increments on every completed census/sweep
    uint32_t lastResult;             // DwmHookSdrGammaSweepResult
    uint32_t devices;                // live CD3DDevice count observed
    uint32_t psTotal;                // total CD3DPixelShader count observed
    uint32_t boostClass;             // BoostSDRLuminance-matching CD3DPixelShader count
    uint32_t spliced;                // boost-class shaders tagged spliced (1)
    uint32_t stock;                  // boost-class shaders tagged stock (2) or failed (3)
    uint32_t untagged;               // boost-class shaders with no PS private-data tag yet
    uint32_t evicted;                // boost-class shaders evicted in the last sweep
    uint32_t rewriteFailures;        // count of BoostSDRLuminance shaders that failed rewrite while latched ON
    uint32_t sweepUs;                // duration of last sweep in microseconds
    uint32_t hookCaps;               // DWM_HOOK_CAP_* attach-time flags (0 = older DLL; keeps 72-byte 8-byte-aligned layout)
};
static_assert(sizeof(DwmHookSdrGammaStatus) == 72, "DwmHookSdrGammaStatus must be 72 bytes");

struct DwmHookTelemetryBlockV2 {
    DwmHookTelemetryBlock base;      // offset 0..536 (exact v1 head)
    DwmHookSdrGammaStatus sdrGamma;  // offset 536..608
};
static_assert(sizeof(DwmHookTelemetryBlockV2) == sizeof(DwmHookTelemetryBlock) + sizeof(DwmHookSdrGammaStatus),
              "DwmHookTelemetryBlockV2 layout");
#pragma pack(pop)

// ---------------------------------------------------------------------------
// Identity beacon palette — shared by the host (paints) and the DLL (classifies)
// ---------------------------------------------------------------------------
// Six saturated primaries/secondaries: any transfer function or white-level scaling DWM
// applies when composing the window into the back buffer (8-bit, 10-bit, or scRGB FP16 in
// HDR / ACM) keeps each channel either "on" or "off", so classification is by channel
// dominance, not absolute value. Id 0 = none. Monitor i gets id (i % 6) + 1.
#define DWM_HOOK_BEACON_COLORS  6
#define DWM_HOOK_BEACON_SIZE    8

static inline uint32_t DwmHookBeaconColorIdForMonitor(uint32_t monitorIndex) {
    return (monitorIndex % DWM_HOOK_BEACON_COLORS) + 1;
}

// 0/1 per channel for a colour id (1..6 = R, G, B, C, M, Y); all zero for id 0 / out of range.
static inline void DwmHookBeaconRGB(uint32_t id, int* r, int* g, int* b) {
    static const int tbl[7][3] = { {0,0,0}, {1,0,0}, {0,1,0}, {0,0,1}, {0,1,1}, {1,0,1}, {1,1,0} };
    if (id > DWM_HOOK_BEACON_COLORS) id = 0;
    *r = tbl[id][0]; *g = tbl[id][1]; *b = tbl[id][2];
}

// Classify a linear-or-encoded RGB sample (any positive scale) into a beacon id, 0 when it is
// not a beacon colour (black, white, grey, a pastel, or a dim sample below `minLevel`).
// "on" channels must be >= 60% of the brightest channel, "off" channels <= 25% of it.
static inline uint32_t DwmHookBeaconClassify(float r, float g, float b, float minLevel) {
    float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    if (!(mx >= minLevel)) return 0;   // also rejects NaN
    int on[3] = { r >= 0.6f * mx, g >= 0.6f * mx, b >= 0.6f * mx };
    int off[3] = { r <= 0.25f * mx, g <= 0.25f * mx, b <= 0.25f * mx };
    for (uint32_t id = 1; id <= DWM_HOOK_BEACON_COLORS; id++) {
        int er, eg, eb;
        DwmHookBeaconRGB(id, &er, &eg, &eb);
        int e[3] = { er, eg, eb };
        int ok = 1;
        for (int c = 0; c < 3; c++) {
            if (e[c] ? !on[c] : !off[c]) { ok = 0; break; }
        }
        if (ok) return id;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Twin-panel routing state (Windows 11 25H2)
// ---------------------------------------------------------------------------
// On 25H2 the hook cannot read a monitor position from a DWM overlay context; it matches a
// context to monitors.dat by back-buffer size, then bit depth, then FIRST-PRESENT ORDER. Two
// identical panels (3840x2160 10-bit FP16) are therefore a coin toss, re-rolled on every
// injection — and every LUT set/clear re-injects (2026-09-03: a whole calibration run measured
// the wrong panel). The DLL persists its context->position assignment in this file, keyed by
// the dwm.exe process identity, and honours it on the next injection of the SAME dwm.exe; the
// host reads it for state.get and rewrites it for hook.set_routing (swap / assign / confirm /
// clear). Text, one record per line:
//   DesktopLUT-hook-routing 1
//   session <dwmPid> <createTimeHigh> <createTimeLow>
//   mon <left> <top> <width> <height> <bpc>       one per monitors.dat entry (topology guard)
//   confirmed <0|1>                               a client verified the assignment through a meter;
//                                                 the DLL clears it on any fresh order-match
//   ctx <hex pointer> <left> <top> <method>       method: unique|bpc|scan|pinned|order|legacy|
//                                                 provisional|replaced. `provisional` = a context
//                                                 that arrived while every twin position was held
//                                                 (DWM recreated one): a replacement GUESS, never
//                                                 loaded as a pin; `replaced` = that guess settled
//                                                 by liveness (the twin kept presenting, the old
//                                                 holder went silent) - a pin, `confirmed` cleared.
//                                                 On load, pins sharing a position are all dropped.
//                                                 `beacon` = identified positively by the identity
//                                                 beacon (colour read from the back buffer corner):
//                                                 authoritative, overrides pins/order, never a coin
//                                                 toss; loaded as a pin by the next injection.
// Lives OUTSIDE the LUT staging dir (which is wiped on every injection): in the hook folder's
// hook\ subfolder, the one place dwm.exe may write (shared/dwm_hook_paths.h:
// DWM_HOOK_ROUTING_NAME_FMT_*; %ProgramData%\DesktopLUT\hook\, %SystemRoot%\Temp up to 3.0.0).
// One file PER dwm.exe (pid-suffixed): the host injects into every dwm.exe on the machine
// (fast-user-switch / RDP / lock-screen sessions each have one) and they must not overwrite each
// other's pins; the host reads the file of the dwm.exe in its own session.
#define DWM_HOOK_ROUTING_MAGIC   "DesktopLUT-hook-routing"
