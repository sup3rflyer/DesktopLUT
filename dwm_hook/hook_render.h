#pragma once

#include <atomic>
#include "dwm_hook_config.h"
#include "dwm_hook_selective_policy.h"

// Forward declarations
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct IDXGISwapChain;
struct lutData;

// Local tonemap params per monitor (updated from shared memory)
struct LocalTonemapParams {
    int left, top;
    bool enabled;
    DwmHookTonemapCurve curve;
    float sourcePeakNits;
    float targetPeakNits;
    bool dynamicPeak;
    float pqSourcePeak;
    float pqTargetPeak;
    bool lutOff;                // the host bypasses this monitor's 3D LUT (DwmHookSharedConfig::lutOffMask)
};

// Per-monitor HDR state detected via DXGI output enumeration + DisplayConfig VidPn identity & V2 ext.
struct MonitorHdrState {
    int left, top;
    bool isHdr;
    unsigned int bpc;
    unsigned int width, height;
    // CP2 deterministic identity (DisplayConfig source/target LUID + IDs) & live V2 per-monitor settings:
    uint32_t adapterLuidLow;
    int32_t  adapterLuidHigh;
    uint32_t vidPnSourceId;
    uint32_t vidPnTargetId;
    bool     identityValid;
    uint32_t linkBpc;
    uint32_t lutGen[2];
    uint32_t policyFlags;
    float    sdrWhiteNits;
    float    debandStrength;
    float    warmthMatrix[9];
    uint32_t hostPid;
};

// Deterministic VidPn identity read from IOverlaySwapChain::vt[27]/vt[28]/vt[29] on 25H2.
struct MonitorVidPnIdentity {
    uint32_t adapterLuidLow;
    int32_t  adapterLuidHigh;
    uint32_t vidPnSourceId;
    uint32_t vidPnTargetId;
    bool     valid;
    bool     targetValid;
};

// PQ OETF (CPU-side, for precomputing PQ values)
inline float LinearToPQ(float L) {
    const float m1_ = 0.1593017578125f;
    const float m2_ = 78.84375f;
    const float c1_ = 0.8359375f;
    const float c2_ = 18.8515625f;
    const float c3_ = 18.6875f;
    float Ym = powf(fmaxf(L, 1e-12f), m1_);
    return powf((c1_ + c2_ * Ym) / (1.0f + c3_ * Ym), m2_);
}

// D3D11 device (extern — defined in hook_render.cpp)
extern ID3D11Device* device;
extern ID3D11DeviceContext* deviceContext;

// Monitor HDR state (extern — defined in hook_render.cpp, written by dllmain.cpp)
extern MonitorHdrState g_monitorHdrStates[16];
extern int g_numMonitorHdrStates;
extern bool g_hdrStatesDetected;
// Protects g_monitorHdrStates, g_localTonemap, g_localFald across Present and DirectFlip threads.
extern SRWLOCK g_hookStateLock;

// How a context's monitor position was resolved (persisted in the routing file for the host)
enum CtxPosMethod : int {
    CTXPOS_UNKNOWN = 0,
    CTXPOS_UNIQUE  = 1,   // only one monitors.dat entry has this back-buffer size
    CTXPOS_BPC     = 2,   // same-size candidates told apart by bit depth
    CTXPOS_SCAN    = 3,   // monitor rect found inside the DWM context object (reserved; scan is diagnostic-only today)
    CTXPOS_PINNED  = 4,   // taken from the persisted routing file (same dwm.exe, same topology)
    CTXPOS_ORDER   = 5,   // first-present order among indistinguishable twins — a coin toss
    CTXPOS_LEGACY  = 6,   // pre-25H2 path (swapchain GetContainingOutput / struct offset)
    CTXPOS_PROVISIONAL = 7, // a never-seen twin context arrived while every candidate position was
                            // already held by a live context: it REPLACES one DWM destroyed (mode
                            // change / HDR toggle recreate the overlay context). Placed on the
                            // position whose holder presented least recently; settled by liveness
                            // evidence (ResolveProvisionalContexts). Never a pin.
    CTXPOS_REPLACED = 8,  // a provisional context settled: the old holder of its position stayed
                          // silent while every other candidate position kept presenting. Deterministic
                          // (not a coin toss) — persisted as a pin and does not lower `confirmed`.
    CTXPOS_BEACON  = 9,   // identified positively: the host's identity-beacon colour was read from the
                          // context's back-buffer corner (ProbeBeacon). Authoritative; overrides pins.
    CTXPOS_IDENTITY = 10, // deterministic 25H2 hardware identity: IOverlaySwapChain::vt[27]/vt[28]
                          // (DisplayAdapterLuid + VidPnSourceId) matched DisplayConfig 1-to-1. Authoritative.
};
const char* CtxPosMethodName(int method);
// The pure selective policy (shared/dwm_hook_selective_policy.h) names the same methods by value.
static_assert((int)DWM_HOOK_ROUTING_UNKNOWN == CTXPOS_UNKNOWN && (int)DWM_HOOK_ROUTING_UNIQUE == CTXPOS_UNIQUE &&
              (int)DWM_HOOK_ROUTING_BPC == CTXPOS_BPC && (int)DWM_HOOK_ROUTING_SCAN == CTXPOS_SCAN &&
              (int)DWM_HOOK_ROUTING_PINNED == CTXPOS_PINNED && (int)DWM_HOOK_ROUTING_ORDER == CTXPOS_ORDER &&
              (int)DWM_HOOK_ROUTING_LEGACY == CTXPOS_LEGACY && (int)DWM_HOOK_ROUTING_PROVISIONAL == CTXPOS_PROVISIONAL &&
              (int)DWM_HOOK_ROUTING_REPLACED == CTXPOS_REPLACED && (int)DWM_HOOK_ROUTING_BEACON == CTXPOS_BEACON &&
              (int)DWM_HOOK_ROUTING_IDENTITY == CTXPOS_IDENTITY,
              "DwmHookRoutingMethod (dwm_hook_selective_policy.h) must mirror CtxPosMethod value for value");

// Context position cache
struct ContextPositionCache {
    void* context;
    int left, top;
    int method;           // CtxPosMethod
    // Liveness bookkeeping (25H2 twin routing). Serials are ApplyLUTDirect call counts — a
    // context is "alive since S" when it presented after serial S. Ticks (GetTickCount64) bound
    // how long a silent holder must stay silent before a provisional context may evict it.
    unsigned long long firstSeenSerial;
    unsigned long long lastPresentSerial;
    unsigned long long placedTick;      // when this entry was (last) placed on its position
    bool provisional;                   // method == CTXPOS_PROVISIONAL and not yet settled
    unsigned int candW, candH, candBpc; // the twin class this context was matched against (0 = not a twin)
    unsigned int beaconGen;             // beacon generation this context was identified in (0 = never)
};
extern ContextPositionCache g_contextPosCache[16];
extern int g_numContextPosCache;

// Twin-panel routing persistence (DWM_HOOK_ROUTING_FILE_A in dwm_hook_config.h)
struct RoutingPin {
    void* context;
    int left, top;
};
extern RoutingPin g_routingPins[16];
extern int g_numRoutingPins;
extern bool g_routingPinsValid;     // pins were written by THIS dwm.exe for THIS monitors.dat topology
extern bool g_routingConfirmed;     // host-set; the DLL clears it whenever it has to order-match
void LoadRoutingPins();             // once at attach, after monitors.dat is loaded
void SetRoutingSaveEvent(HANDLE h); // monitor-thread wakeup for async routing-file saves off the present thread
void FlushPendingRoutingSave();     // called by HostMonitorThreadBody: executes queued routing file I/O
void ResetContextRouting();         // topology change: forget every context (they re-resolve on next present)

// Loaded dwmcore.dll bounds (set by dllmain.cpp at attach) for validating indirect vtable calls under SEH.
extern uintptr_t g_dwmcoreBase;
extern uintptr_t g_dwmcoreEnd;

// Identity beacon (host-painted corner colour per monitor; palette + classifier in dwm_hook_config.h).
// Written by dllmain.cpp from every shared-config read (NOT debounced — a beacon session is short).
struct BeaconColor { int left, top; unsigned int colorId; };
extern BeaconColor g_beaconColors[16];
extern int g_numBeaconColors;
extern unsigned int g_beaconActive;      // host is showing the beacon windows
extern unsigned int g_beaconGeneration;  // increments per beacon session
extern unsigned int g_beaconSize;        // beacon square edge, device pixels
extern unsigned int g_hdrDitherOff;      // 1 = host turned the HDR output dither off
// Live edit preview (DwmHookMhcPreview): the generation the host published (0 = none). Written by dllmain.cpp from
// every shared-config read, NOT debounced (the host drives it; the block itself carries its monitor and mode).
// Atomic: also read from DirectFlip hooks (HasActiveHookProcessing) on non-Present threads.
extern std::atomic<unsigned int> g_mhcPreviewWantGen;
// Standing MHC stages (DwmHookMhcStanding): the generation the host published (0 = none). Same rules.
extern std::atomic<unsigned int> g_mhcStandingWantGen;
// Global feature flags from DwmHookSharedConfigV2::ext.globalFlags (atomic for non-Present callers).
extern std::atomic<uint32_t> g_sharedGlobalFlags;
void ReleaseMhcPreviewMapping();         // the preview and standing blocks' views + handles (DLL_PROCESS_DETACH, after the hooks are off)
void ReleaseTelemetryMapping();          // the telemetry view + handle (UninitializeStuff / detach)
// Publish this injection's DwmHookSdrGammaStatus (with hookCaps, hook_sdr_gamma.h SetDwmHookAttachCaps) now, without
// waiting for a monitor's first present. The attach worker only: it may wait for the telemetry lock.
void PublishHookAttachStatus();
void ReleaseBeaconProbes();              // staging textures (UninitializeStuff)

// Monitor state functions
bool IsMonitorHdr(int left, int top);
void CacheContextPosition(void* context, int left, int top);                    // method left as-is / unknown
void CacheContextPositionEx(void* context, int left, int top, int method);
// Non-blocking thread-safe context position lookup (TryAcquireSRWLockShared); false if contended, unknown, or sentinel.
bool TryLookupContextPosition(void* context, int& left, int& top);
void GetMonitorPositionFromContext(void* context, int& left, int& top);
// Non-blocking lookup that also says HOW the position was resolved (CtxPosMethod) and whether the host confirmed the
// routing file at that moment (both read under the cache lock): the selective DirectFlip / MPO decisions take only an
// authoritative position (DwmHookRoutingMethodIsAuthoritative). CTXLOOKUP_CONTENDED = the lock was busy (nothing read).
enum CtxLookupResult : int { CTXLOOKUP_FOUND = 0, CTXLOOKUP_UNKNOWN = 1, CTXLOOKUP_CONTENDED = 2 };
int TryLookupContextPositionEx(void* context, int& left, int& top, int& method, bool* routingConfirmed);
// Selective iFlip active state (set by dllmain.cpp when vt[36] swaps are installed, cleared on restore;
// RenderLUT honors DWM_HOOK_POLICY_VRR_PASSTHROUGH only while this is true).
bool HookSelectiveIFlipActive();
void HookSetSelectiveIFlipActive(bool on);

// CP3 S2: per-overlay-context state for the selective DirectFlip refusal (dllmain.cpp SelectiveContextRefusesDirectFlip).
// 16 lock-free slots (one atomic word each: context address + flags), so neither the present path nor a DirectFlip
// check ever waits on another thread. Only fed while HookSelectiveIFlipActive().
//   - Protected: the context's LAST present took DWM_HOOK_BYPASS_PROTECTED (hardware-protected / restricted content,
//     from the Present hook's vt[7] check or the back buffer's MiscFlags in RenderLUT / ApplyLUTDirect). Such a
//     context keeps its DirectFlip: protected content cannot be composed through the LUT anyway.
//     RecordContextBypassTelemetry marks the present; SelectiveCtxEndPresent (the Present hook, after the apply)
//     commits it, so "last present" means exactly one present.
//   - Decision: the last uncontended decision, for a check whose own state read was contended.
void SelectiveCtxEndPresent(void* context);
bool SelectiveCtxLastPresentProtected(void* context);
void SelectiveCtxStoreDecision(void* context, bool refuse);
bool SelectiveCtxCachedDecision(void* context, bool* refuse);   // false = nothing cached for this context

// CP3 S1: flip diagnostics of a 25H2 overlay context (change-gated log lines, never per present).
// Read ONLY on the audited dwmcore.dll 10.0.26100.9168 (RSDS GUID 245D8635-5256-8E69-CD9C-8C4FD23F23D8, age 1,
// SizeOfImage 0x42F000), confirmed from the LOADED module's own debug directory: these offsets were disassembled on
// that build and nothing else; any other build reads nothing.
struct DwmHookResolution;
enum OverlayOscClass : uint8_t {
    OSC_CLASS_NONE       = 0,   // no swap chain / vtable unreadable
    OSC_CLASS_DDISPLAY   = 1,   // CDDisplaySwapChain
    OSC_CLASS_LEGACY     = 2,   // CLegacySwapChain
    OSC_CLASS_CONVERSION = 3,   // a conversion swap chain (told by its RTTI name, on change only)
    OSC_CLASS_OTHER      = 4,   // any other vtable
};
struct OverlayCtxFlipState {
    uint32_t    planeCaps;        // ctx+0x28
    uint32_t    wddmVersion;      // ctx+0x4C30
    uint8_t     conversionFlag;   // ctx+0x4C69
    uint8_t     nativeIFlipCap;   // ctx+0x4C75
    uint8_t     oscClass;         // OverlayOscClass (DD / Legacy by the audited vtable RVAs; refined on change)
    uint8_t     dfInfoValid;      // ctx+0x4C28 held a readable DirectFlipInfo
    const void* oscVtable;        // the output swap chain's vtable pointer
    const void* directFlipInfo;   // ctx+0x4C28 (the raw pointer is logged, not compared: only its presence is)
    uint32_t    dfState;          // DirectFlipInfo+0x30
    uint32_t    dfKind;           // DirectFlipInfo+0x34
    uint8_t     dfIFlip;          // DirectFlipInfo+0x6A
    uint8_t     otmValid;         // OverlayTestMode / DisableIndependentFlip were readable
    uint8_t     difValid;
    int32_t     overlayTestMode;  // CCommonRegistryData::m_dwOverlayTestMode (live value)
    int32_t     disableIFlip;     // CCommonRegistryData::m_fDisableIndependentFlip (live value)
};
// SEH-guarded, no C++ objects. False (nothing read) unless `res` names the audited build and dwmcore is loaded at
// least that large. `res` carries the loaded module's own identity (dllmain.cpp fills it at attach).
bool ReadOverlayCtxFlipState_25H2(const void* ctx, const void* osc, const DwmHookResolution* res, OverlayCtxFlipState* out);
// Per-context last state (16 slots, LRU): logs ONE line when a compared field changed; rate-limited per context
// (a flapping field is summarised as "+N changes suppressed" in the next line, the settled state still logged).
void NoteOverlayCtxFlipState(const void* ctx, const OverlayCtxFlipState& st);
// The live OverlayTestMode / DisableIndependentFlip globals the diagnostics read (dllmain.cpp resolves them; NULL
// = not resolved / torn down).
void SetOverlayCtxFlipDiagGlobals(const int* overlayTestMode, const int* disableIndependentFlip);
// `res` names the audited build (and dwmcore is mapped at least that large): ReadOverlayCtxFlipState_25H2 would read.
// For the attach worker's one decision, so the Present hook does not even call the reader on any other build.
bool OverlayCtxFlipDiagSupported(const DwmHookResolution* res);

// FALD live settings per monitor, mirrored out of DwmHookSharedConfig::faldFlags. Keyed by position
// like the tonemap entries and refreshed in the same debounced pass, so a monitor that is briefly
// re-brokered cannot lose its entry mid-Present. The panel parameter FILE does not come through
// here — it is staged and read at attach (hook_fald.h); a later change of it only announces itself
// here (tuning.panelGen, the section named by hostPid + generation: FaldSyncPanelDeliveries).
struct LocalFaldParams {
	int left, top;
	unsigned int flags;
	bool hasTuning;             // tuning came from the host's tail; false = run starfield on defaults
	DwmHookFaldTuning tuning;
	unsigned int hostPid;       // DwmHookSharedConfig::hostPid of the same snapshot (live panel-file section names)
};
extern LocalFaldParams g_localFald[MAX_DWM_HOOK_MONITORS];
extern int g_numLocalFald;

// Tonemap lookup (defined in dllmain.cpp)
LocalTonemapParams* FindTonemapForMonitor(int left, int top);
// FALD live-settings lookup (defined in dllmain.cpp); NULL when the host sent none for this position.
LocalFaldParams* FindFaldForMonitor(int left, int top);

// D3D11 rendering functions
void InitializeStuff(ID3D11Device* inputDevice);
// The apply paths' one initialisation attempt failed: the pass is off until the next injection (hook_render.cpp
// HookEnsureInitialized has the reasons). For dllmain.cpp: a hook in this state does nothing a host should count as alive.
bool HookRenderInitFailed();
#ifdef DLUT_HOOK_TESTING
int HookTestInitAttempts();        // InitializeStuff calls made by the apply paths since the last reset
void HookTestResetInitState();     // a test's own "next injection"
struct DwmHookMhcStanding;
void HookTestSetMhcStandingBlock(DwmHookMhcStanding* block);   // the standing MHC stages read from the test's block
#endif
void UninitializeStuff();
bool RenderLUT(void* cOverlayContext, ID3D11Texture2D* backBuffer, struct tagRECT* rects, int numRects);
// A present of this context skipped RenderLUT: the clean copies of its monitor fed from dirty rects (the FALD layer's,
// the dynamic-peak source) are stale (hook_render.cpp).
void MarkContextCopiesStale(void* context);
// Record a bypass telemetry sample for a context whose Present skipped RenderLUT (e.g. hardware-protected DRM).
void RecordContextBypassTelemetry(void* context, uint32_t dxgiFmt, uint32_t bypassFlags);
bool ApplyLUT(void* cOverlayContext, IDXGISwapChain* swapChain, struct tagRECT* rects, int numRects);
bool ApplyLUTDirect(void* cOverlayContext, ID3D11Texture2D* backBuffer, struct tagRECT* rects, int numRects,
                    const MonitorVidPnIdentity* scId = NULL);
bool ReadSwapChainIdentity_25H2(void* overlaySwapChain, MonitorVidPnIdentity& out);
bool IsHardwareProtected_25H2(void* overlaySwapChain);
ID3D11Texture2D* GetBackBuffer_25H2(void* overlaySwapChain);
