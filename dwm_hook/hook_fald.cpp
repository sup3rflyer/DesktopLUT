// DesktopLUT DWM Hook - hook_fald.cpp
// The FALD correction inside dwm.exe: the whole layer the overlay path runs — the core, starfield, and LED lag (the
// temporal drive state, bookkeeping shared with the overlay in shared/fald_temporal.cpp).
//
// This file deliberately mirrors src/fald.cpp pass for pass and constant-buffer word for word, running the same HLSL
// (shared/fald_shader.h), so for the same input frame the two paths must produce the same output — the acceptance
// gate, checked with the one-shot field dump (FaldPollDumpRequest) against the overlay and dlc/fald/gpuemu.py.
#include "pch.h"
#include "hook_fald.h"
#include "../shared/fald_change.h"
#include "hook_log.h"
#include "fald_shader.h"
#include "fald_shader_set.h"   // the layer's shaders as one list + their shipped bytecode
#include "fald_d3d.h"          // the resource factories, the CB packer + upload, the settings key (both hosts; no throw)
#include "fald_temporal.h"
#include "fald_clock_rest.h"     // the clock at rest: its buffers and their readback
#include "fald_panel_live.h"
#include "fald_core_governor.h"
#include "fald_exempt.h"

#include <cmath>
#include <cstdarg>
#include <cstring>
#include <string>
#include <algorithm>
#include <atomic>
#include <new>
#include <vector>

// ---------------------------------------------------------------------------------------------
// Process-global shaders (compiled once per attach on DWM's device)
// ---------------------------------------------------------------------------------------------
static ID3D11Device* g_dev = nullptr;
static ID3D11DeviceContext* g_ctx = nullptr;

static ID3D11ComputeShader* g_statCS = nullptr;
static ID3D11ComputeShader* g_convCS[FALD_CONV_SO_VARIANTS] = {};   // pass 2, one per sub-offsets-per-thread variant
static ID3D11ComputeShader* g_gainCS = nullptr;
static ID3D11ComputeShader* g_blurCS = nullptr;
static ID3D11ComputeShader* g_gainBlurCS = nullptr;   // passes 2b + 2c fused (fald_shader.h g_faldGainBlurSource)
static ID3D11ComputeShader* g_decideCS = nullptr;     // the change-driven path's decide pass (g_faldDecideSource)
// The statistic pass's combine variant (work guide C14; fald_shader.h above ZoneSlices): folds the slice partials of a
// lattice whose zones hold more than FALD_ZONE_SLICE_PX pixels. Needed by such lattices only (BuildMonitor refuses one
// without it); a lattice of one-slice zones never dispatches it, so a compile failure here costs nothing there.
static ID3D11ComputeShader* g_statCombineCS = nullptr;
static ID3D11PixelShader* g_faldPS = nullptr;
static ID3D11VertexShader* g_faldVS = nullptr;
static ID3D11SamplerState* g_faldSampler = nullptr;
// DesktopLUT's own windows while a debug view is on (shared/fald_exempt.h): the pixel pass again, scissored, the view off.
// NOT part of FaldShadersReady: without it a view covers the whole screen, as before.
static ID3D11RasterizerState* g_exemptRS = nullptr;

// Starfield feature (starfield balancing S0-S2). Compiled beside the core
// but NOT part of FaldShadersReady: a compile failure here costs the feature, never the correction.
static ID3D11ComputeShader* g_starStatCS = nullptr;     // S0: star statistic of the source frame
static ID3D11ComputeShader* g_starWeightCS = nullptr;   // S1: tapered protection field + zone weights
static ID3D11ComputeShader* g_starPlanCS = nullptr;     // S2: target + the plan the pixels sample
static ID3D11ComputeShader* g_starStatCombineCS = nullptr;   // S0 combine variant (zones > one slice, C14)
// The fused star graph (fald_shader.h above g_faldStarFuseSource), OPTIONAL: without one of its shaders or buffers the
// starfield runs S0 + round 0's whole sweep (starFuse 0, the reference it equals bit for bit).
static ID3D11ComputeShader* g_starFuseCS = nullptr;          // S0F: S0 + round 0's unbalanced statistic (zones of one slice)
static ID3D11ComputeShader* g_starFuseSliceCS = nullptr;     // S0F, larger zones: one slice -> its partials
static ID3D11ComputeShader* g_starFuseCombineCS = nullptr;   // ... and the fold of them
static ID3D11ComputeShader* g_starListCS = nullptr;          // S3: the zone gate + the list round 0's balanced sweep runs over
static ID3D11ComputeShader* g_clockCS = nullptr;        // LED lag pass 1c: the two parity clocks (mode 3)
static ID3D11ComputeShader* g_clockWatchCS = nullptr;   // pass 1c-0: the clock at rest (shared/fald_temporal.h); null = never rests
static bool StarShadersReady() { return g_starStatCS && g_starWeightCS && g_starPlanCS; }
static bool StarFuseShadersReady(unsigned int zoneSlices) {
    return g_starListCS && (zoneSlices <= 1u ? (g_starFuseCS != nullptr) : (g_starFuseSliceCS != nullptr && g_starFuseCombineCS != nullptr));
}
// (the settle / content events are per monitor: FaldMonitor::settleEvt / contentEvt)
static void FaldUnbindAll();          // with FaldRun
#include "../shared/fald_core2.h"
#include "../shared/fald_conv_tune.h"     // the conv pass's variant auto-tune (FaldMonitor::convTune)
static void CoverReset(FaldMonitor* m);   // with FaldUpdateClean
static bool SelectConvVariant(FaldMonitor* m, unsigned int v);   // the conv pass's variant in use (with the passes)
static bool EnsureConvVariantBuffers(FaldMonitor* m, unsigned int v);   // a variant's tables, on demand (with the passes)
static void StartConvTune(FaldMonitor* m);                       // the auto-tune at build: the cache, or tuning
static void ReleaseConvTuneScratch(FaldMonitor* m);              // the auto-tune's scratch + the variants not in use

static const unsigned int HOOK_FALD_COVER_TILE = 32u;       // priming coverage granularity (px)
static const unsigned int HOOK_FALD_RELEASE_AFTER = 600u;   // presents off before an entry frees its GPU memory
static SRWLOCK g_primeEvtLock = SRWLOCK_INIT;
static HANDLE g_primeEvent = NULL;                          // DWM_HOOK_FALD_PRIME_EVENT (the host creates it)
// The host's named events (prime, settle, content). The hook's sources compiled into the test exe (DLUT_HOOK_TESTING) open
// none: a test must never signal a DesktopLUT host running on the same machine.
#ifdef DLUT_HOOK_TESTING
static HANDLE OpenHostEvent(const wchar_t*) { return NULL; }
#else
static HANDLE OpenHostEvent(const wchar_t* name) { return OpenEventW(EVENT_MODIFY_STATE, FALSE, name); }
#endif
static std::atomic<long long> g_primeLastQpc{ 0 };          // the last prime request (throttle)

// t0..t39 (HOOK_FALD_SRV_SLOTS): the layer's slots as the HLSL declares them (t20..t22 the fused star graph's, t23..t35
// free since the flank fade went).
// The pixel pass and every compute pass bind the whole range so a slot left over from a previous pass cannot be read by
// accident.
static const UINT FALD_SRV_SLOTS = HOOK_FALD_SRV_SLOTS;
// The deepest UAV range any pass binds: u0..u7 (S0F binds all eight; the core's sliced sweep also binds up to u7).
static const UINT FALD_UAV_SLOTS = HOOK_FALD_UAV_SLOTS;
static const UINT FALD_STAR_GATE_SLOT = 20;   // t20: the zone gate (round 0's star list, round 1's statistic, the pixel pass)
static const UINT FALD_STAR_PART_SLOT = 21;   // t21 / t22: S0F's slice partials and the core's node partials (its combine alone)
static_assert(FALD_STAR_PART_SLOT + 1u < HOOK_FALD_SRV_SLOTS, "t20..t22 must lie inside the range every unbind clears");
static const UINT FALD_CORE_SRV_SLOTS = 13;   // t40..t52: the always-on core's (shared/fald_core2.h; nullSrv has FALD_SRV_SLOTS >= 13 entries)

// The per-pass hook (hook_fald.h FaldHookPassHook; the test exe only): PassScope frames every GPU command the layer issues.
// In the DLL it is an empty object the optimiser removes.
#ifdef DLUT_HOOK_TESTING
FaldHookPassHook* g_faldHookPassHook = nullptr;
struct PassScope {
    unsigned int pass;
    explicit PassScope(unsigned int p, int slot = -1) : pass(p) { if (g_faldHookPassHook) g_faldHookPassHook->Before(g_ctx, pass, slot); }
    ~PassScope() { if (g_faldHookPassHook) g_faldHookPassHook->After(g_ctx, pass); }
};
#else
struct PassScope { explicit PassScope(unsigned int, int = -1) {} };
enum : unsigned int { FALD_HP_CLEAN_COPY, FALD_HP_PREDECIDE, FALD_HP_STAR_S0, FALD_HP_STAR_S0_FULL, FALD_HP_DECIDE_STAR, FALD_HP_STAR_S1,
                      FALD_HP_STAR_S2, FALD_HP_STAR_S3, FALD_HP_CLOCK_WATCH, FALD_HP_CLOCK, FALD_HP_STAT0, FALD_HP_STAT0_FULL, FALD_HP_DECIDE0, FALD_HP_CORE_ZONE, FALD_HP_CONV0,
                      FALD_HP_GAIN0, FALD_HP_CORE_CAP0, FALD_HP_STAT1, FALD_HP_STAT1_FULL, FALD_HP_DECIDE1, FALD_HP_CONV1,
                      FALD_HP_GAIN1, FALD_HP_CORE_CAP1, FALD_HP_COMMIT, FALD_HP_PIXEL_FULL, FALD_HP_PIXEL_RECTS, FALD_HP_TUNE };
#endif

int g_faldHeldRectsOverride = -1;   // (hook_fald.h: the held runs' rects test seam)

static void LogF(const char* fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    log_to_file(msg);
}

// The layer's shaders are created from SHIPPED BYTECODE (shared/fald_bytecode.h through fald_shader_set.h: D3DCompile of
// the same text, held to it by tests/test_fald_core2.cpp), never compiled here: D3DCompile of 22 shaders took 1.1 s
// inside one present of dwm.exe. Creation itself is ~0.1 ms a shader (3.4 ms for all, RTX 5090), so it is done in STEPS —
// FaldInitShadersStep creates objects until its budget of the calling present is spent — and the layer is simply not
// ready until the last step (the caller's present takes the path without the layer meanwhile, as for an unprimed copy).
// Steps: every shader of FaldShaderId, then the sampler + rasterizer state.
static SRWLOCK g_faldInitLock = SRWLOCK_INIT;
static unsigned int g_initStep = 0;       // the next step (0 = nothing created yet)
static std::atomic<bool> g_initDone{ false };   // every step ran
static std::atomic<bool> g_initFailed{ false }; // a required object could not be created: off for this attach (logged)
static const unsigned int FALD_INIT_STEPS = FALD_SH_COUNT + 1u;

bool FaldShadersReady() {
    return g_initDone.load(std::memory_order_acquire) && g_statCS && g_convCS[0] && g_convCS[1] && g_convCS[2] && g_convCS[3] && g_gainCS && g_blurCS && g_gainBlurCS &&
           g_decideCS && g_faldPS && g_faldVS && g_faldSampler;
}
bool FaldShadersFailed() { return g_initFailed.load(std::memory_order_acquire); }

// One shader from its blob. False = a shader the layer cannot run without failed (logged); a feature's shader (the
// combine variants, the starfield, the panel clock, the always-on core) only loses that feature, as when it failed to
// compile before.
static bool CreateShaderStep(unsigned int id) {
    const FaldShaderBlobRef b = FaldShaderBytecode(id);
    HRESULT hr = E_FAIL;
    bool required = true;
    switch (id) {
    case FALD_SH_STAT_COMBINE: case FALD_SH_STAR_STAT: case FALD_SH_STAR_STAT_COMBINE: case FALD_SH_STAR_WEIGHT: case FALD_SH_STAR_PLAN:
    case FALD_SH_PANEL_CLOCK: case FALD_SH_PANEL_CLOCK_WATCH: case FALD_SH_CORE_Z1: case FALD_SH_CORE_Z2: case FALD_SH_CORE_C1: case FALD_SH_CORE_CX: case FALD_SH_CORE_CY:
    case FALD_SH_STAR_FUSE: case FALD_SH_STAR_FUSE_SLICE: case FALD_SH_STAR_FUSE_COMBINE: case FALD_SH_STAR_LIST:   // (without: starFuse 0)
        required = false; break;
    default: break;
    }
    if (b.data && b.size) {
        switch (id) {
        case FALD_SH_STAT: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_statCS); break;
        case FALD_SH_STAT_COMBINE: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_statCombineCS); break;
        case FALD_SH_CONV1: case FALD_SH_CONV2: case FALD_SH_CONV4: case FALD_SH_CONV8:
            hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_convCS[id - FALD_SH_CONV1]); break;
        case FALD_SH_GAIN: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_gainCS); break;
        case FALD_SH_BLUR: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_blurCS); break;
        case FALD_SH_GAIN_BLUR: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_gainBlurCS); break;
        case FALD_SH_DECIDE: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_decideCS); break;
        case FALD_SH_PIXEL: hr = g_dev->CreatePixelShader(b.data, b.size, nullptr, &g_faldPS); break;
        case FALD_SH_FULLSCREEN_VS: hr = g_dev->CreateVertexShader(b.data, b.size, nullptr, &g_faldVS); break;
        case FALD_SH_STAR_STAT: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starStatCS); break;
        case FALD_SH_STAR_STAT_COMBINE: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starStatCombineCS); break;
        case FALD_SH_STAR_WEIGHT: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starWeightCS); break;
        case FALD_SH_STAR_PLAN: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starPlanCS); break;
        case FALD_SH_PANEL_CLOCK: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_clockCS); break;
        case FALD_SH_PANEL_CLOCK_WATCH: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_clockWatchCS); break;
        case FALD_SH_STAR_FUSE: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starFuseCS); break;
        case FALD_SH_STAR_FUSE_SLICE: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starFuseSliceCS); break;
        case FALD_SH_STAR_FUSE_COMBINE: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starFuseCombineCS); break;
        case FALD_SH_STAR_LIST: hr = g_dev->CreateComputeShader(b.data, b.size, nullptr, &g_starListCS); break;
        default:
            if (id >= FALD_SH_CORE_Z1 && id <= FALD_SH_CORE_CY) hr = FaldCore2CreateShader(g_dev, id - FALD_SH_CORE_Z1, b.data, b.size) ? S_OK : E_FAIL;
            break;
        }
    }
    if (SUCCEEDED(hr)) return true;
    LogF("FALD: %s could not be created from the shipped bytecode (hr=0x%08X)%s", FaldShaderName(id), (unsigned)hr,
         required ? " - the correction layer stays off" : " - that part stays off");
    return !required;
}

static bool CreateStatesStep() {
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(g_dev->CreateSamplerState(&sd, &g_faldSampler))) {
        log_to_file("FALD: sampler creation failed");
        return false;
    }
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; rd.ScissorEnable = TRUE;
    if (FAILED(g_dev->CreateRasterizerState(&rd, &g_exemptRS))) {
        g_exemptRS = nullptr;   // checked before every use: the views then cover DesktopLUT's windows too
        log_to_file("FALD: rasterizer state for the views' window exemption failed (views cover the whole screen)");
    }
    return true;
}

static void ReleaseShadersLocked();

bool FaldInitShadersStep(ID3D11Device* dev, ID3D11DeviceContext* ctx, double budgetUs) {
    if (!dev || !ctx) return false;
    if (g_initDone.load(std::memory_order_acquire)) return FaldShadersReady();
    if (g_initFailed.load(std::memory_order_acquire)) return false;
    if (budgetUs >= 0.0) {
        if (!TryAcquireSRWLockExclusive(&g_faldInitLock)) return false;   // never wait in present
    } else {
        AcquireSRWLockExclusive(&g_faldInitLock);
    }
    struct UnlockInit { ~UnlockInit() { ReleaseSRWLockExclusive(&g_faldInitLock); } } unlockInit;
    g_dev = dev;
    g_ctx = ctx;
    if (g_initDone.load(std::memory_order_acquire)) return FaldShadersReady();
    if (g_initFailed.load(std::memory_order_acquire)) return false;
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    for (;;) {
        bool ok = true;
        if (g_initStep < FALD_SH_COUNT) ok = CreateShaderStep(g_initStep);
        else ok = CreateStatesStep();
        if (!ok) {
            ReleaseShadersLocked();
            g_initFailed.store(true, std::memory_order_release);
            return false;
        }
        if (++g_initStep >= FALD_INIT_STEPS) break;
        if (budgetUs >= 0.0) {
            QueryPerformanceCounter(&t1);
            if (freq.QuadPart <= 0 || (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)freq.QuadPart >= budgetUs) return false;
        }
    }
    g_initDone.store(true, std::memory_order_release);
    LogF("FALD: correction shaders created from the shipped bytecode (compiler %s); starfield %s, LED lag %s, always-on core %s",
         FaldBytecodeCompiler(), StarShadersReady() ? "ready" : "UNAVAILABLE", g_clockCS ? "ready" : "UNAVAILABLE",
         FaldCore2ShadersReady() ? "ready" : "UNAVAILABLE");
    return FaldShadersReady();
}

bool FaldInitShaders(ID3D11Device* dev, ID3D11DeviceContext* ctx) { return FaldInitShadersStep(dev, ctx, -1.0); }


static void ReleaseFeatureShaders() {
    FaldSafeRelease(g_clockCS); FaldSafeRelease(g_clockWatchCS);
    AcquireSRWLockExclusive(&g_primeEvtLock);
    if (g_primeEvent) { CloseHandle(g_primeEvent); g_primeEvent = NULL; }
    ReleaseSRWLockExclusive(&g_primeEvtLock);
    FaldSafeRelease(g_starListCS); FaldSafeRelease(g_starFuseCombineCS); FaldSafeRelease(g_starFuseSliceCS); FaldSafeRelease(g_starFuseCS);
    FaldSafeRelease(g_starStatCombineCS);
    FaldSafeRelease(g_starPlanCS); FaldSafeRelease(g_starWeightCS); FaldSafeRelease(g_starStatCS);
}

// The governors' status section the host reads (dwm_hook_config.h DwmHookFaldStatus: host-created; opened from the
// present path rarely, never per present; written only when an entry changes, under the block's compare-exchange seqlock
// — a busy block skips the write to a later present, never a wait).
static SRWLOCK g_faldStatusLock = SRWLOCK_INIT;
static HANDLE g_faldStatusMap = NULL;
static DwmHookFaldStatus* g_faldStatusView = nullptr;
static unsigned int g_faldStatusOpenTick = 0;

#ifdef DLUT_HOOK_TESTING
static HANDLE OpenFaldStatusMap() { return NULL; }   // a test must never write a DesktopLUT host's section
#else
static HANDLE OpenFaldStatusMap() { return OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, DWM_HOOK_FALD_STATUS_NAME); }
#endif

static void CloseFaldStatus() {
    AcquireSRWLockExclusive(&g_faldStatusLock);
    if (g_faldStatusView) { UnmapViewOfFile(g_faldStatusView); g_faldStatusView = nullptr; }
    if (g_faldStatusMap) { CloseHandle(g_faldStatusMap); g_faldStatusMap = NULL; }
    g_faldStatusOpenTick = 0;
    ReleaseSRWLockExclusive(&g_faldStatusLock);
}

// The core governor's entry of the status block (dwm_hook_config.h DwmHookFaldStatus::core): true = written; false = no
// section yet, or another writer holds the block (the caller tries again on a later present).
static bool WriteCoreStatus(int left, int top, bool isHdr, const FaldCoreGovernorStatus& st, uint32_t extra) {
    if (!TryAcquireSRWLockExclusive(&g_faldStatusLock)) return false;   // never wait in present
    struct UnlockStatus { ~UnlockStatus() { ReleaseSRWLockExclusive(&g_faldStatusLock); } } unlockStatus;
    if (!g_faldStatusView) {
        if ((g_faldStatusOpenTick++ % 240u) != 0u) return false;   // the host creates it; asked rarely
        g_faldStatusMap = OpenFaldStatusMap();
        if (!g_faldStatusMap) return false;
        g_faldStatusView = (DwmHookFaldStatus*)MapViewOfFile(g_faldStatusMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                                            sizeof(DwmHookFaldStatus));
        if (!g_faldStatusView) { CloseHandle(g_faldStatusMap); g_faldStatusMap = NULL; return false; }
    }
    DwmHookFaldStatus* b = g_faldStatusView;
    const LONG v = (LONG)b->version;
    if (v & 1) return false;   // a write in progress (another present thread, another session's DWM)
    if (InterlockedCompareExchange((volatile LONG*)&b->version, v + 1, v) != v) return false;
    int slot = -1;
    for (int i = 0; i < DWM_HOOK_FALD_STATUS_SLOTS && slot < 0; i++) {
        const DwmHookFaldCoreStatusEntry& e = b->core[i];
        if (e.used && e.left == left && e.top == top && e.isHdr == (isHdr ? 1u : 0u)) slot = i;
    }
    for (int i = 0; i < DWM_HOOK_FALD_STATUS_SLOTS && slot < 0; i++)
        if (!b->core[i].used) slot = i;
    if (slot >= 0) {
        DwmHookFaldCoreStatusEntry& e = b->core[slot];
        e.left = left; e.top = top; e.isHdr = isHdr ? 1u : 0u;
        e.state = (uint32_t)st.state;
        e.p90Us = (float)st.p90Us; e.budgetUs = (float)st.budgetUs;
        e.refreshMs = (float)st.refreshMs; e.spacingMs = (float)st.spacingMs; e.contentMs = (float)st.contentMs;
        e.generation = st.generation;
        e.extra = extra;                      // the conv variant / auto-tune state / core mode (DwmHookFaldCoreExtra)
        e.used = 1u;
        b->magic = DWM_HOOK_FALD_STATUS_MAGIC;
        b->dwmPid = GetCurrentProcessId();
    }
    InterlockedExchange((volatile LONG*)&b->version, v + 2);
    return true;
}

// Only bits 24-31 of a core entry's `extra` (the refusal + the twin-drop count; DwmHookFaldCoreExtra): the governor's
// fields stay as its own writes left them. An entry that does not exist yet is made for a refusal (state off, numbers 0,
// generation 0 — no governor event); a NONE with no drops for an entry that does not exist is nothing to say (true).
// Under a refusal the entry's state reads off (the layer does not run); the generation is left alone. Same seqlock and
// try-lock rules as WriteCoreStatus: false = busy or no section yet, a later call writes it.
static bool WriteCoreRefusal(int left, int top, bool isHdr, uint32_t refusal, uint32_t twinDrops) {
    const uint32_t bits = DwmHookFaldCoreExtra(0u, 0u, 0u, 0, refusal, twinDrops);   // bits 24-31 only
    if (!TryAcquireSRWLockExclusive(&g_faldStatusLock)) return false;
    struct UnlockStatus { ~UnlockStatus() { ReleaseSRWLockExclusive(&g_faldStatusLock); } } unlockStatus;
    if (!g_faldStatusView) {
        if ((g_faldStatusOpenTick++ % 240u) != 0u) return false;
        g_faldStatusMap = OpenFaldStatusMap();
        if (!g_faldStatusMap) return false;
        g_faldStatusView = (DwmHookFaldStatus*)MapViewOfFile(g_faldStatusMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                                            sizeof(DwmHookFaldStatus));
        if (!g_faldStatusView) { CloseHandle(g_faldStatusMap); g_faldStatusMap = NULL; return false; }
    }
    DwmHookFaldStatus* b = g_faldStatusView;
    const LONG v = (LONG)b->version;
    if (v & 1) return false;
    if (InterlockedCompareExchange((volatile LONG*)&b->version, v + 1, v) != v) return false;
    int slot = -1;
    for (int i = 0; i < DWM_HOOK_FALD_STATUS_SLOTS && slot < 0; i++) {
        const DwmHookFaldCoreStatusEntry& e = b->core[i];
        if (e.used && e.left == left && e.top == top && e.isHdr == (isHdr ? 1u : 0u)) slot = i;
    }
    const bool nothing = refusal == DWM_HOOK_FALD_REFUSAL_NONE && twinDrops == 0u;
    if (slot < 0 && !nothing) {
        for (int i = 0; i < DWM_HOOK_FALD_STATUS_SLOTS && slot < 0; i++)
            if (!b->core[i].used) slot = i;
        if (slot >= 0) {
            DwmHookFaldCoreStatusEntry& e = b->core[slot];
            e = DwmHookFaldCoreStatusEntry{};
            e.left = left; e.top = top; e.isHdr = isHdr ? 1u : 0u;
            e.used = 1u;
        }
    }
    if (slot >= 0) {
        DwmHookFaldCoreStatusEntry& e = b->core[slot];
        e.extra = (e.extra & 0x00FFFFFFu) | bits;
        if (refusal != DWM_HOOK_FALD_REFUSAL_NONE) {
            e.state = 0u;                         // FaldCoreGovState off: nothing runs
            e.extra &= ~(1u << 20);               // the core does not run either
        }
        b->magic = DWM_HOOK_FALD_STATUS_MAGIC;
        b->dwmPid = GetCurrentProcessId();
    }
    InterlockedExchange((volatile LONG*)&b->version, v + 2);
    return true;
}

// The refusal report per (position, mode) (hook_fald.h FaldReportRefusal). Fixed-size, never allocated; guarded by a
// try-lock only (a busy table = this call's news waits for a later call: refusals repeat every present, and the
// twin-drop count is a saturating diagnostic). Never held while the status section's lock is taken.
struct FaldRefusalSlot {
    int left, top;
    bool isHdr, used;
    bool badFile;                 // the last staged / delivered file for it failed to parse or had the wrong transfer
    uint32_t refusal;             // DwmHookFaldRefusal now
    uint32_t twinDrops;           // twin presents that found the entry in use since its last build (saturates at 7)
    uint32_t pubRefusal, pubTwinDrops;   // what the status section holds
    bool published;               // pub* are valid (false = nothing written yet)
    ULONGLONG lastRunTick;        // GetTickCount64 of the last successful run (suppresses stray provisional twin refusals)
};
static const int FALD_REFUSAL_SLOTS = DWM_HOOK_FALD_STATUS_SLOTS;
static FaldRefusalSlot g_refusals[FALD_REFUSAL_SLOTS] = {};
static SRWLOCK g_refusalLock = SRWLOCK_INIT;
static const uint32_t FALD_REFUSAL_KEEP = 0xFFFFFFFFu;   // FaldRefusalUpdate: leave the refusal as it is

static FaldRefusalSlot* RefusalSlotLocked(int left, int top, bool isHdr, bool create) {   // g_refusalLock held
    FaldRefusalSlot* freeSlot = nullptr;
    for (int i = 0; i < FALD_REFUSAL_SLOTS; i++) {
        FaldRefusalSlot& s = g_refusals[i];
        if (s.used && s.left == left && s.top == top && s.isHdr == isHdr) return &s;
        if (!s.used && !freeSlot) freeSlot = &s;
    }
    if (!create || !freeSlot) return nullptr;
    *freeSlot = FaldRefusalSlot{};
    freeSlot->left = left; freeSlot->top = top; freeSlot->isHdr = isHdr; freeSlot->used = true;
    return freeSlot;
}

// Update the slot (refusal unless KEEP; twin drops: +1 when addDrop, reset when resetDrops; badFile as given unless < 0)
// and publish it when the section does not hold it yet. Never waits.
static void FaldRefusalUpdate(int left, int top, bool isHdr, uint32_t refusal, bool addDrop = false, bool resetDrops = false,
                              int badFile = -1) {
    uint32_t r = 0, d = 0;
    bool publish = false;
    {
        if (!TryAcquireSRWLockExclusive(&g_refusalLock)) return;
        const bool create = (refusal != DWM_HOOK_FALD_REFUSAL_NONE && refusal != FALD_REFUSAL_KEEP) || addDrop || badFile >= 0;
        FaldRefusalSlot* s = RefusalSlotLocked(left, top, isHdr, create);
        if (s) {
            // A stray provisional twin context must not flicker TWIN_ROUTING over a position whose trusted context is
            // actively running (last run within 1 s).
            if (refusal == DWM_HOOK_FALD_REFUSAL_TWIN_ROUTING && s->lastRunTick != 0 &&
                GetTickCount64() - s->lastRunTick < 1000ull) {
                ReleaseSRWLockExclusive(&g_refusalLock);
                return;
            }
            if (refusal != FALD_REFUSAL_KEEP) s->refusal = refusal;
            if (resetDrops) s->twinDrops = 0;
            if (addDrop && s->twinDrops < 7u) s->twinDrops++;
            if (badFile >= 0) s->badFile = badFile != 0;
            r = s->refusal; d = s->twinDrops;
            publish = !s->published ? (r != DWM_HOOK_FALD_REFUSAL_NONE || d != 0u)
                                    : (s->pubRefusal != r || s->pubTwinDrops != d);
        }
        ReleaseSRWLockExclusive(&g_refusalLock);
    }
    if (!publish) return;
    if (!WriteCoreRefusal(left, top, isHdr, r, d)) return;
    if (!TryAcquireSRWLockExclusive(&g_refusalLock)) return;   // (the next call publishes again: harmless)
    if (FaldRefusalSlot* s = RefusalSlotLocked(left, top, isHdr, false)) {
        s->pubRefusal = r; s->pubTwinDrops = d; s->published = true;
    }
    ReleaseSRWLockExclusive(&g_refusalLock);
}

void FaldReportRefusal(int left, int top, bool isHdr, uint32_t refusal) { FaldRefusalUpdate(left, top, isHdr, refusal); }

// FaldAcquire with no file in the slot: NO_FILE, or BAD_FILE when the last file seen for it was refused.
static uint32_t NoFileRefusal(int left, int top, bool isHdr) {
    uint32_t r = DWM_HOOK_FALD_REFUSAL_NO_FILE;
    if (TryAcquireSRWLockShared(&g_refusalLock)) {
        for (int i = 0; i < FALD_REFUSAL_SLOTS; i++) {
            const FaldRefusalSlot& s = g_refusals[i];
            if (s.used && s.left == left && s.top == top && s.isHdr == isHdr && s.badFile) { r = DWM_HOOK_FALD_REFUSAL_BAD_FILE; break; }
        }
        ReleaseSRWLockShared(&g_refusalLock);
    }
    return r;
}

// The run's side (WriteGovernorStatus): the refusal is NONE from here; returns the twin-drop count to publish and
// whether the section still holds something else (the governor write must then go out now). *known = false: the table
// was busy (nothing read; the caller writes on a later present).
static bool RefusalForRun(int left, int top, bool isHdr, uint32_t* twinDrops, bool* known) {
    *twinDrops = 0;
    *known = false;
    bool stale = false;
    if (!TryAcquireSRWLockExclusive(&g_refusalLock)) return false;
    *known = true;
    if (FaldRefusalSlot* s = RefusalSlotLocked(left, top, isHdr, true)) {
        s->refusal = DWM_HOOK_FALD_REFUSAL_NONE;
        s->lastRunTick = GetTickCount64();
        *twinDrops = s->twinDrops;
        stale = s->published ? (s->pubRefusal != DWM_HOOK_FALD_REFUSAL_NONE || s->pubTwinDrops != s->twinDrops)
                             : s->twinDrops != 0u;
    }
    ReleaseSRWLockExclusive(&g_refusalLock);
    return stale;
}

static void RefusalPublishedByRun(int left, int top, bool isHdr, uint32_t twinDrops) {
    if (!TryAcquireSRWLockExclusive(&g_refusalLock)) return;
    if (FaldRefusalSlot* s = RefusalSlotLocked(left, top, isHdr, false)) {
        s->pubRefusal = DWM_HOOK_FALD_REFUSAL_NONE; s->pubTwinDrops = twinDrops; s->published = true;
    }
    ReleaseSRWLockExclusive(&g_refusalLock);
}

// Attach / release: a new injection says nothing until it has something to say. Try-locked (FaldReleaseAll may run
// under the loader lock): a present thread inside the table keeps it as it is (bounded, harmless: stale reasons are
// rewritten by the next report or run).
static void ResetRefusals() {
    if (!TryAcquireSRWLockExclusive(&g_refusalLock)) return;
    for (int i = 0; i < FALD_REFUSAL_SLOTS; i++) g_refusals[i] = FaldRefusalSlot{};
    ReleaseSRWLockExclusive(&g_refusalLock);
}

static void ReleaseShadersLocked() {
    g_initStep = 0;
    g_initDone.store(false, std::memory_order_release);
    g_initFailed.store(false, std::memory_order_release);   // (a later attach starts over)
    FaldCore2ReleaseShaders();
    ReleaseFeatureShaders();
    FaldSafeRelease(g_exemptRS);
    FaldSafeRelease(g_faldSampler);
    FaldSafeRelease(g_faldVS);
    FaldSafeRelease(g_faldPS);
    FaldSafeRelease(g_statCombineCS);
    FaldSafeRelease(g_decideCS);
    FaldSafeRelease(g_gainBlurCS);
    FaldSafeRelease(g_blurCS);
    FaldSafeRelease(g_gainCS);
    for (unsigned int v = 0; v < FALD_CONV_SO_VARIANTS; v++) FaldSafeRelease(g_convCS[v]);
    FaldSafeRelease(g_statCS);
}

void FaldReleaseShaders() {
    AcquireSRWLockExclusive(&g_faldInitLock);
    ReleaseShadersLocked();
    ReleaseSRWLockExclusive(&g_faldInitLock);
}

// ---------------------------------------------------------------------------------------------
// Panel files: staged at attach, replaced by live deliveries (dwm_hook_config.h DwmHookFaldPanelBlob)
// ---------------------------------------------------------------------------------------------
// One slot per (position, mode): shared/fald_panel_live.h, the same table the unit tests drive. Fixed-size, like
// lutTargets in hook_lut.h and for the same reason: DWM may call the Present hooks on more than one thread, and a
// container that reallocates would hand a concurrent reader a freed pointer. Slot files are heap-owning and a delivery
// or a build changes them, so every use of the table — and of g_monitors below, which FaldAcquire appends to — is
// under g_panelsLock: TRIED on the present path (busy = skip this present's table work, never a wait inside DWM's
// present), waited for only at attach and in FaldReleaseAll.
static const int FALD_MAX_PANEL_FILES = FaldPanelTable::kCapacity;   // one SDR + one HDR per monitor
static FaldPanelTable g_panels;
static FaldPanelLock g_panelsLock;
// g_panels.AnyPresent() as of the last change under the lock, for readers that must not take it (the direct-flip hooks)
static std::atomic<bool> g_anyPanelPresent{ false };
static void RefreshAnyPanelPresent() { g_anyPanelPresent.store(g_panels.AnyPresent()); }   // g_panelsLock held
static void NoteSlotChanged(int left, int top, bool isHdr);   // with FaldAcquire: that entry owes a swap

bool FaldHasAnyPanelFile() { return g_anyPanelPresent.load(); }

int FaldLoadPanelFiles(const char* lutFolder) {
    FaldPanelLockGuard lock(g_panelsLock, true);   // attach: no present runs yet
    g_panels.Clear();
    g_anyPanelPresent.store(false);
    ResetRefusals();
    if (!lutFolder) return 0;

    char dirA[MAX_PATH];
    snprintf(dirA, sizeof(dirA), "%s\\%s", lutFolder, DWM_HOOK_FALD_SUBDIR_A);
    char patternA[MAX_PATH];
    snprintf(patternA, sizeof(patternA), "%s\\*.bin", dirA);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(patternA, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int loaded = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (g_panels.Count() >= FALD_MAX_PANEL_FILES) { log_to_file("FALD: too many panel files staged — ignoring the rest"); break; }
        int left = 0, top = 0;
        if (sscanf_s(fd.cFileName, "%d_%d", &left, &top) != 2) continue;
        const bool isHdr = strstr(fd.cFileName, "_hdr") != nullptr;

        char fullA[MAX_PATH];
        snprintf(fullA, sizeof(fullA), "%s\\%s", dirA, fd.cFileName);
        wchar_t fullW[MAX_PATH] = {};
        if (MultiByteToWideChar(CP_ACP, 0, fullA, -1, fullW, MAX_PATH) == 0) continue;

        FaldPanelParams params;
        std::string err;
        if (!LoadFaldPanelParams(fullW, params, err)) {
            LogF("FALD: skipping unparseable panel file %s: %s", fd.cFileName, err.c_str());
            FaldRefusalUpdate(left, top, isHdr, FALD_REFUSAL_KEEP, false, false, 1);   // reported as BAD_FILE
            continue;
        }
        // The fit's code domain is the panel's: a PQ (HDR) file cannot serve an ACM SDR desktop and
        // vice versa. Caught here so a mismatched file costs one log line at attach, not a wrong
        // correction on screen.
        if (!FaldTransferMatchesMode(params.transfer, isHdr)) {
            LogF("FALD: panel file %s is a %s fit but is staged for %s — ignored", fd.cFileName,
                 params.transfer == FALD_TRANSFER_GAMMA ? "gamma (SDR)" : "PQ (HDR)",
                 isHdr ? "HDR" : "SDR (ACM)");
            FaldRefusalUpdate(left, top, isHdr, FALD_REFUSAL_KEEP, false, false, 1);   // reported as BAD_FILE
            continue;
        }
        LogF("FALD: panel file %s loaded: pos(%d,%d) %s, %ux%u cells on a %ux%u-px lattice, sub %u, white %.1f nits, boost %s",
             fd.cFileName, left, top, isHdr ? "HDR" : "SDR(ACM)",
             params.cols, params.rows, params.latW, params.latH, params.sub,
             params.white, params.hasBoost ? "yes" : "none");
        if (g_panels.AddStaged(left, top, isHdr, std::move(params))) {
            loaded++;
            FaldRefusalUpdate(left, top, isHdr, FALD_REFUSAL_KEEP, false, false, 0);
        }
    } while (FindNextFileA(h, &fd) != 0);
    FindClose(h);
    RefreshAnyPanelPresent();

    LogF("FALD: %d panel file(s) loaded", loaded);
    return loaded;
}

// Live delivery (dwm_hook_config.h, "FALD panel file live delivery"). Per slot, the section of the last delivery taken
// into it stays mapped until the next one replaces it: the DLL writes its later verdicts (APPLIED / BUILD_FAILED) there.
struct FaldDeliveryView {
    HANDLE map = NULL;
    DwmHookFaldPanelBlob* view = nullptr;
    uint32_t gen = 0;
};
static FaldDeliveryView g_deliveryViews[FALD_MAX_PANEL_FILES];   // parallel to g_panels' slots

static void ReleaseDeliveryView(FaldDeliveryView& d) {
    if (d.view) { UnmapViewOfFile(d.view); d.view = nullptr; }
    if (d.map) { CloseHandle(d.map); d.map = NULL; }
    d.gen = 0;
}

// The section is another process's memory: every read and write of it is SEH-guarded (no C++ objects in these
// functions, as MSVC's __try requires). The header is copied out and checked before anything else is read. The filter
// takes only what reading mapped memory can raise — an access violation or a paging error — and lets everything else
// (a C++ exception, a stack overflow) go on to its own handler.
static int SectionFaultFilter(unsigned long code) {
    return (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) ? EXCEPTION_EXECUTE_HANDLER
                                                                                   : EXCEPTION_CONTINUE_SEARCH;
}

static bool SehCopy(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; }
    __except (SectionFaultFilter(GetExceptionCode())) { return false; }
}

// Deliver straight from the view — no copy of the file in DWM's present. Safe on memory another process could still
// write: the parser reads the header words once into its own array and bounds every table copy by `bytes`, which the
// header check proved lies inside the view (values could change under it, never what is read). A section fault
// (SehDeliver) or a C++ exception — bad_alloc (DeliverCaught, its own function: MSVC allows one form of exception
// handling per function) — refuses the delivery; neither ever leaves the present.
static const uint32_t FALD_DELIVERY_FAULT = 0xFFFFFFFFu;
static uint32_t DeliverCaught(int left, int top, bool isHdr, uint32_t gen, const void* payload, size_t bytes,
                              std::string* err) {
    try {
        return g_panels.Deliver(left, top, isHdr, gen, payload, bytes, *err);
    } catch (...) {
        return FALD_DELIVERY_FAULT;
    }
}
static uint32_t SehDeliver(int left, int top, bool isHdr, uint32_t gen, const void* payload, size_t bytes, std::string* err) {
    __try { return DeliverCaught(left, top, isHdr, gen, payload, bytes, err); }
    __except (SectionFaultFilter(GetExceptionCode())) { return FALD_DELIVERY_FAULT; }
}

static void SehWriteAck(DwmHookFaldPanelBlob* v, uint32_t gen, uint32_t status) {
    if (!v) return;
    __try {
        v->ackStatus = status;
        std::atomic_thread_fence(std::memory_order_release);
        v->ackGen = gen;
    }
    __except (SectionFaultFilter(GetExceptionCode())) {}
}

// The verdict on the file in slot `slot` (the delivered one only: a staged file has no section to answer in).
static void AckSlot(int slot, uint32_t status) {   // g_panelsLock held
    if (slot < 0 || slot >= g_panels.Count()) return;
    const FaldPanelSlot& s = g_panels.At(slot);
    const FaldDeliveryView& d = g_deliveryViews[slot];
    if (!FaldPanelAckApplies(s.gen, d.gen)) return;
    SehWriteAck(d.view, d.gen, status);
}

static void ReleaseDeliveryViews() {
    for (int i = 0; i < FALD_MAX_PANEL_FILES; i++) ReleaseDeliveryView(g_deliveryViews[i]);
}

// Take delivery `gen` for (left, top, isHdr) into the panel table. Runs in a present of that monitor, once per generation
// (FaldSyncPanelDeliveries). Cost: one section map + the staged file's parser reading the tables straight out of the
// view into memory reused from the previous delivery (< 1 MB) — once per delivery, never per frame. No wait, no file
// I/O; the log line (with the measured time) is the only write. g_panelsLock held.
static void IngestDelivery(int left, int top, bool isHdr, uint32_t gen, uint32_t hostPid) {
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceCounter(&t0);
    const char* modeName = isHdr ? "HDR" : "SDR(ACM)";
    wchar_t name[96];
    swprintf_s(name, DWM_HOOK_FALD_PANEL_NAME_FMT, (unsigned long)hostPid, (unsigned long)gen);
    HANDLE map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
    DwmHookFaldPanelBlob* view = map ? (DwmHookFaldPanelBlob*)MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0)
                                     : nullptr;
    if (!view) {
        const DWORD error = GetLastError();   // before CloseHandle overwrites it
        if (map) CloseHandle(map);
        // Superseded before it was opened (the config then carries a newer generation), or the host is gone.
        g_panels.MarkSeen(left, top, isHdr, gen, DWM_HOOK_FALD_PANEL_ACK_NONE);
        LogF("FALD: pos(%d,%d) %s panel delivery %u cannot be opened (error %lu) - the layer keeps its current file",
             left, top, modeName, gen, error);
        return;
    }
    MEMORY_BASIC_INFORMATION mbi = {};
    const size_t viewBytes = VirtualQuery(view, &mbi, sizeof(mbi)) ? (size_t)mbi.RegionSize : 0;

    // Nothing below allocates outside SehDeliver (which turns any exception into a refusal): an out-of-memory DWM
    // costs this delivery, never a throw through the present and never a retry per present.
    uint32_t ack = DWM_HOOK_FALD_PANEL_ACK_REFUSED;
    std::string parseWhy;                  // Deliver's reason (only ever written inside SehDeliver)
    const char* why = "header";
    DwmHookFaldPanelBlob h = {};
    if (viewBytes < sizeof(h) || !SehCopy(&h, view, sizeof(h))) {
        why = "header unreadable";
    } else if (!FaldPanelBlobCheck(h, viewBytes, gen, left, top, isHdr, &why)) {
        if (!why) why = "header";
    } else {
        ack = SehDeliver(left, top, isHdr, gen, (const unsigned char*)view + h.headerBytes, h.payloadBytes, &parseWhy);
        if (ack == FALD_DELIVERY_FAULT) {   // a fault, or bad_alloc: refused, never taken into DWM
            why = "section unreadable or out of memory";
            ack = DWM_HOOK_FALD_PANEL_ACK_REFUSED;
        } else {
            why = parseWhy.c_str();
        }
    }
    if (ack != DWM_HOOK_FALD_PANEL_ACK_INGESTED) g_panels.MarkSeen(left, top, isHdr, gen, ack);   // (Deliver marked it too)
    else NoteSlotChanged(left, top, isHdr);   // its entry owes a swap (asked for if it cannot be done this present)
    // The refusal report (FaldReportRefusal): a refused file is BAD_FILE while the slot has no file to run instead.
    if (ack == DWM_HOOK_FALD_PANEL_ACK_INGESTED) FaldRefusalUpdate(left, top, isHdr, FALD_REFUSAL_KEEP, false, false, 0);
    else if (ack == DWM_HOOK_FALD_PANEL_ACK_REFUSED) FaldRefusalUpdate(left, top, isHdr, FALD_REFUSAL_KEEP, false, false, 1);
    RefreshAnyPanelPresent();

    // An accepted delivery's section is kept for its later verdicts (applied / build failed) and replaces the slot's
    // previous one. A refused one is answered here and dropped: the slot still holds the file of the section it
    // already keeps, which must stay answerable (AckSlot).
    const int slot = g_panels.IndexOf(left, top, isHdr);
    SehWriteAck(view, gen, ack);
    if (slot >= 0 && FaldPanelKeepsView(ack)) {
        ReleaseDeliveryView(g_deliveryViews[slot]);
        g_deliveryViews[slot].map = map;
        g_deliveryViews[slot].view = view;
        g_deliveryViews[slot].gen = gen;
    } else {
        UnmapViewOfFile(view);
        CloseHandle(map);
    }

    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
    const double us = f.QuadPart > 0 ? (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)f.QuadPart : 0.0;
    if (ack == DWM_HOOK_FALD_PANEL_ACK_INGESTED) {
        const FaldPanelParams& p = g_panels.At(slot).params;
        LogF("FALD: pos(%d,%d) %s panel file delivered live (gen %u, %u bytes): %ux%u cells on a %ux%u-px lattice, sub %u, "
             "white %.1f nits, boost %s - taken in %.0f us; the layer switches at its next run",
             left, top, modeName, gen, h.payloadBytes, p.cols, p.rows, p.latW, p.latH, p.sub, p.white,
             p.hasBoost ? "yes" : "none", us);
    } else {
        LogF("FALD: pos(%d,%d) %s panel delivery %u REFUSED (%s) - the layer keeps its current file",
             left, top, modeName, gen, why ? why : "?");
    }
}

void FaldSyncPanelDeliveries(int left, int top, unsigned int hostPid, const unsigned int panelGen[2]) {
    if (!panelGen || (panelGen[0] == 0 && panelGen[1] == 0)) return;   // nothing delivered: no lock, no table walk
    FaldPanelLockGuard lock(g_panelsLock);
    if (!lock.owned()) return;   // another present thread is in the table: taken on a later present, never waited for
    for (int h = 0; h < 2; h++) {
        const bool isHdr = (h == 1);
        if (!g_panels.Wants(left, top, isHdr, panelGen[h])) continue;
        IngestDelivery(left, top, isHdr, panelGen[h], hostPid);
        return;   // at most one per present
    }
}

// ---------------------------------------------------------------------------------------------
// Per-monitor resources
// ---------------------------------------------------------------------------------------------
// The runtime fast paths' per-entry state (2026-12-15, all bit-exact: the output of every present is the one the code
// before them produced). One block at the END of FaldMonitor, so its size adds exactly to the audited size below.
//   heldRects / heldFullRequired: a held run on a complete state draws only this present's rects (FaldRun); the rects
//     of such runs are kept here (fixed capacity, reserved at build) and the next run that is not held re-sweeps the
//     zones they touch (FaldUpdateCleanImpl); more of them than the capacity = that run goes full.
//   cbShadow / cbShadowValid: the constant buffer's contents as last written (FillCB skips an identical Map).
//   convHint: the host's cached conv variant + 1 (faldFlags bits 20-23; 0 = none), a live setting.
//   convVariantFailed: the conv variants whose tables could not be built on demand (bit v; never retried for this build).
//   interFailed: the intermediate could not be created on demand (latched until the frame part is rebuilt).
//   srcIsClean: this run reads the clean copy as its source (no LUT / tone map / preview pass: the intermediate would
//     be a copy of it).
//   tuneScratchFailed: the auto-tune's scratch could not be created on demand (the tuner then settles on the policy).
static const unsigned int FALD_HELD_RECTS_MAX = 64;
struct FaldMonitorFast {
    std::vector<FaldChangeRect> heldRects;
    uint32_t cbShadow[FALD_CB_BYTES / 4u] = {};
    uint32_t convHint = 0;
    uint32_t convVariantFailed = 0;
    bool cbShadowValid = false;
    bool interFailed = false;
    bool srcIsClean = false;
    bool heldFullRequired = false;
    bool tuneScratchFailed = false;
};
static_assert(FALD_CB_BYTES % 4u == 0u, "the CB shadow is in words");
// 24 (the vector, x64 release) + 352 + 4 + 4 + 5 bools, padded to 8 (2026-12-15: the CB grew 320 -> 352, FLD5)
static_assert(sizeof(FaldMonitorFast) == 392, "FaldMonitorFast changed: classify the new field in the live-swap audit below, then update both sizes");

static const size_t FALD_MONITOR_AUDITED_BYTES = 3104 + 392 + sizeof(FaldCoreGovernor) + 2 * sizeof(FaldCoreTiming) + sizeof(FaldConvTuner);   // sizeof(FaldMonitor) the live-swap audit below covers (x64)
                                                         // (2026-12-15: + `buildStage` / `buildTargetSeq` (8 B: 3000->3008);
                                                         // CP4: + `hwRefreshValid` / `hwRefreshLast` on FaldTemporalState base
                                                         // (16 B: 3008->3024) — BUILT FRESH by the swap, reset in FaldTemporalIdle)
                                                         // (2026-12-16: + the fused star graph's starGate / starList /
                                                         // starPart, three pointers each (9 x 8 = 72 B), and starRunSeq /
                                                         // starFuse (2 x 4 = 8 B), 8-aligned behind the starfield textures,
                                                         // no padding: 3024->3104 — BUILT FRESH with those textures)
                                                         // (2026-12-15: + `fast`, FaldMonitorFast above, 392 bytes at the
                                                         // end of the struct (originally 360 bytes; grew to 392 with FLD5's
                                                         // 320 -> 352 byte CB shadow; no padding before it);
                                                         // (2026-12-15, FLD5: FaldPanelParams 472 -> 496 bytes (statKind + the
                                                         // four ctx words) in params and spareParams: 2952 -> 3000 — panel-file
                                                         // state, BUILT FRESH / KEPT as before; `fast` 360 -> 392: the CB
                                                         // shadow grew with FALD_CB_BYTES 320 -> 352);
                                                         // (2026-10-19: + FaldPanelParams::latW / latH in params and
                                                         // spareParams — panel-file state, BUILT FRESH / KEPT as before;
                                                         // 2026-10-20: + the fade stack's five fields; 2026-10-22: + the
                                                         // fade governor's five and cleanGen; 2026-10-23: + the always-on
                                                         // core's four: core2, coreModeWanted, core2Flags, core2On; + the conv
                                                         // auto-tune's: every variant's 24 table views, 9 scratch views, the
                                                         // tuner, its key and `stored`; 2026-11-12: - the flank fade's
                                                         // fields, its governor and cleanGen, - LED lag modes 1 / 2's state
                                                         // texture, delay ring and round-0 filtered map; + the late
                                                         // arguments buffer and its view, panel-part state BUILT FRESH;
                                                         // 2026-11-13: + clkRest, the clock-at-rest buffers and their
                                                         // readback slots — panel-clock resources, BUILT FRESH with the
                                                         // clock textures — and the base's eight rest words;
                                                         // 2026-12-05: + per-monitor coreTiming (MOVED with frame part)
                                                         // and tuneTiming (BUILT FRESH with panel part) to eliminate
                                                         // cross-monitor races and freed-monitor owner UAF;
                                                         // 2026-12-15: + changeRects / touchedSeen, the change-driven
                                                         // path's per-present scratch, BUILT FRESH with the panel part)
struct FaldMonitor : FaldTemporalState {   // LED-lag bookkeeping: shared/fald_temporal.h (the overlay's FaldResources too)
    int left = 0, top = 0;
    bool isHdr = false;
    unsigned int width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    FaldPanelParams params;
    bool valid = false;
    bool failed = false;          // latched: logged once, never retried for this (pos, mode, size) and this file
    uint32_t panelSeq = 0;        // the panel slot's seq `params` were built from (FaldPanelSlot::seq)
    uint32_t failedSeq = 0;       // the slot seq a latched failure was for: a newly delivered file retries
    uint32_t refusedSeq = 0;      // a live swap to this slot seq failed: the entry runs on, on its previous file

    uint32_t debugMode = 0;
    uint32_t pedMode = 0;
    unsigned long long framesRun = 0;
    double lastRunUs = 0.0;
    // The monitor's desktop size (the host's monitors[] entry; 0 = unknown = the frame's): DesktopLUT's own windows,
    // exempt from a debug view (tuning.exempt, shared/fald_exempt.h), are in monitor pixels and mapped onto the frame.
    unsigned int exemptMonW = 0, exemptMonH = 0;

    // Full-size intermediate: the hook's LUT/tonemap pass renders the whole frame here, the pixel
    // pass below reads it and writes the back buffer. Same role as FaldResources::inter in the
    // overlay path, and the reason the layer costs one extra full-size FP16 target per monitor.
    ID3D11Texture2D* interTex = nullptr;
    ID3D11RenderTargetView* interRTV = nullptr;
    ID3D11ShaderResourceView* interSRV = nullptr;

    // Clean source: the composed frame as DWM drew it, BEFORE any of our passes. DWM only re-composes
    // its dirty rects into the back buffer — everywhere else the back buffer still holds the previous
    // frame's FINISHED output (LUT + FALD). The layer needs the whole frame, so it cannot read the
    // back buffer wholesale (that re-corrects corrected pixels every present: stacking); it keeps
    // this copy up to date from the dirty rects alone and reads the full frame from here.
    // `primed` = every pixel has been written from a composed rect since the copy last went stale
    // (creation, or a present of this monitor the layer did not see) — until then the layer is off.
    ID3D11Texture2D* cleanTex = nullptr;
    ID3D11ShaderResourceView* cleanSRV = nullptr;
    bool primed = false;
    // Priming by COVERAGE, not by one full-frame rect: the copy is valid once every pixel has been refreshed from a
    // composed rect since it went stale, whichever presents did it. Tracked on HOOK_FALD_COVER_TILE-px tiles (a tile
    // counts only when one rect covers it completely — conservative). Allocated at build, never per frame.
    std::vector<uint8_t> cover;
    unsigned int coverCols = 0, coverRows = 0, coverLeft = 0;
    unsigned int offPresents = 0;                         // consecutive presents this entry did not run (VRAM release)
    HANDLE settleEvt = NULL, contentEvt = NULL;           // DWM_HOOK_FALD_SETTLE / CONTENT events of this position
    unsigned int evtOpenTick = 0;                         // open retried every ~120 runs while the host has none

    // panel tables (the kernels re-laid out for the conv pass's variant, shared/fald_panel.h FaldConvTableLayout: a float
    // view at t2 / t3 and a float4 view of the same buffer at t36 / t37)
    ID3D11Texture2D* curveTex = nullptr;  ID3D11ShaderResourceView* curveSRV = nullptr;
    // every variant's tables (shared/fald_conv_tune.h: the auto-tune times them all); the three below ALIAS the variant in
    // use (SelectConvVariant; non-owning)
    ID3D11Buffer* kTrueBufV[FALD_CONV_TUNE_VARIANTS] = {}; ID3D11ShaderResourceView* kTrueSRVV[FALD_CONV_TUNE_VARIANTS] = {}; ID3D11ShaderResourceView* kTrue4SRVV[FALD_CONV_TUNE_VARIANTS] = {};
    ID3D11Buffer* kEstBufV[FALD_CONV_TUNE_VARIANTS] = {};  ID3D11ShaderResourceView* kEstSRVV[FALD_CONV_TUNE_VARIANTS] = {};  ID3D11ShaderResourceView* kEst4SRVV[FALD_CONV_TUNE_VARIANTS] = {};
    ID3D11Buffer* kTrueBuf = nullptr;     ID3D11ShaderResourceView* kTrueSRV = nullptr; ID3D11ShaderResourceView* kTrue4SRV = nullptr;   // (aliases)
    ID3D11Buffer* kEstBuf = nullptr;      ID3D11ShaderResourceView* kEstSRV = nullptr;  ID3D11ShaderResourceView* kEst4SRV = nullptr;    // (aliases)
    unsigned int convVariant = 0;         // the variant in use: 0..3 <-> 1 / 2 / 4 / 8 sub-offsets per thread (the policy's, the cache's or the tuned one)
    // the auto-tune's scratch outputs (written by its timed dispatch, never read), the tuner, the cache key, stored
    ID3D11Texture2D* tuneTrueTex = nullptr;   ID3D11UnorderedAccessView* tuneTrueUAV = nullptr;   ID3D11ShaderResourceView* tuneTrueSRV = nullptr;
    ID3D11Texture2D* tuneEstTex = nullptr;    ID3D11UnorderedAccessView* tuneEstUAV = nullptr;    ID3D11ShaderResourceView* tuneEstSRV = nullptr;
    ID3D11Texture2D* tuneFieldsTex = nullptr; ID3D11UnorderedAccessView* tuneFieldsUAV = nullptr; ID3D11ShaderResourceView* tuneFieldsSRV = nullptr;
    FaldConvTuner convTune;
    std::string convTuneKey;
    bool convTuneStored = false;
    bool gainFused = false;               // FaldGainBlurFused at build: passes 2b + 2c in one dispatch into gainB (gainA unused)
    // per-frame fields
    ID3D11Texture2D* driveTex = nullptr;  ID3D11UnorderedAccessView* driveUAV = nullptr; ID3D11ShaderResourceView* driveSRV = nullptr;
    ID3D11Texture2D* bTrueTex = nullptr;  ID3D11UnorderedAccessView* bTrueUAV = nullptr; ID3D11ShaderResourceView* bTrueSRV = nullptr;
    ID3D11Texture2D* bEstTex = nullptr;   ID3D11UnorderedAccessView* bEstUAV = nullptr;  ID3D11ShaderResourceView* bEstSRV = nullptr;
    // the same two PACKED with their flat response, (B_true, flat, B_est, flat) RGBA32F (fald_shader.h t39): what SampleFields
    // and the gain passes read, one sample / load for the four; the conv pass writes it next to the two above
    ID3D11Texture2D* fieldsTex = nullptr; ID3D11UnorderedAccessView* fieldsUAV = nullptr; ID3D11ShaderResourceView* fieldsSRV = nullptr;
    ID3D11Texture2D* gainATex = nullptr;  ID3D11UnorderedAccessView* gainAUAV = nullptr; ID3D11ShaderResourceView* gainASRV = nullptr;
    ID3D11Texture2D* gainBTex = nullptr;  ID3D11UnorderedAccessView* gainBUAV = nullptr; ID3D11ShaderResourceView* gainBSRV = nullptr;
    // flat-lattice response of both kernels (computed once at build): a flat field must give gain 1
    ID3D11Texture2D* flatTrueTex = nullptr; ID3D11UnorderedAccessView* flatTrueUAV = nullptr; ID3D11ShaderResourceView* flatTrueSRV = nullptr;
    ID3D11Texture2D* flatEstTex = nullptr;  ID3D11UnorderedAccessView* flatEstUAV = nullptr;  ID3D11ShaderResourceView* flatEstSRV = nullptr;
    // black-frame LED boost, one set per statistic round
    ID3D11Texture2D* activeTex[2] = {}; ID3D11UnorderedAccessView* activeUAV[2] = {}; ID3D11ShaderResourceView* activeSRV[2] = {};
    ID3D11Texture2D* boostTex[2] = {};  ID3D11UnorderedAccessView* boostUAV[2] = {};  ID3D11ShaderResourceView* boostSRV[2] = {};
    ID3D11Buffer* boostLutBuf = nullptr; ID3D11ShaderResourceView* boostLutSRV = nullptr;
    // the statistic pass's non-black zone counters, one per round (zeroed at creation; + (new - old) per finished zone)
    ID3D11Buffer* boostCountBuf = nullptr; ID3D11UnorderedAccessView* boostCountUAV = nullptr;
    // The change-driven path (shared/fald_change.h; src/fald.h has the same): round 0's own drive / fields, the
    // touched-zone list, the change flags, the decide pass's indirect arguments, what the previous run left.
    ID3D11Texture2D* drive0Tex = nullptr; ID3D11UnorderedAccessView* drive0UAV = nullptr; ID3D11ShaderResourceView* drive0SRV = nullptr;
    ID3D11Texture2D* bTrue0Tex = nullptr; ID3D11UnorderedAccessView* bTrue0UAV = nullptr; ID3D11ShaderResourceView* bTrue0SRV = nullptr;
    ID3D11Texture2D* bEst0Tex = nullptr;  ID3D11UnorderedAccessView* bEst0UAV = nullptr;  ID3D11ShaderResourceView* bEst0SRV = nullptr;
    ID3D11Texture2D* fields0Tex = nullptr; ID3D11UnorderedAccessView* fields0UAV = nullptr; ID3D11ShaderResourceView* fields0SRV = nullptr;
    ID3D11Texture2D* gain0Tex = nullptr;  ID3D11UnorderedAccessView* gain0UAV = nullptr;  ID3D11ShaderResourceView* gain0SRV = nullptr;
    ID3D11Buffer* zoneListBuf = nullptr; ID3D11ShaderResourceView* zoneListSRV = nullptr;
    ID3D11Buffer* changeFlagsBuf = nullptr; ID3D11UnorderedAccessView* changeFlagsUAV = nullptr;
    ID3D11Buffer* argsBuf = nullptr; ID3D11UnorderedAccessView* argsUAV = nullptr;
    ID3D11Buffer* argsLateBuf = nullptr; ID3D11UnorderedAccessView* argsLateUAV = nullptr;   // the LATE arguments (fald_change.h): the sweeps', the pixel pass's
    uint32_t runMode = 0;                  // CB word 79 of the next FillCB
    bool stateComplete = false;            // the previous run left every texture of a complete run (and the intermediate whole)
    bool planPartial = false;              // this present's plan (FaldPlanPartial), consumed by FaldRun
    bool lastPartial = false;              // the previous run took the partial path (the dump)
    uint8_t lastRunKind = 0;               // the last FaldRun: 0 full, 1 partial, 2 held, 3 idle (the cost log, the tests)
    unsigned long long lastSettingsKey = 0, lastLutPassKey = 0, planSettingsKey = 0;
    uint32_t lastTrueMap = 0xFFFFFFFFu, lastEstMap = 0xFFFFFFFFu;   // the maps (FaldDriveMap) the previous run's kernels
                                           // read: a run whose routing differs (a panel-clock seed, the clock run after it) is full
    std::vector<uint32_t> touched;         // this present's touched zones (FaldUpdateClean)
    bool touchedOk = false;                // ... within the cap
    std::vector<RECT> rects;               // this present's rects, clipped to the frame (the pixel pass over them)
    std::vector<FaldChangeRect> changeRects;   // the same rects as FaldTouchedZones takes them; like `rects` and `touched`
                                           // reserved at build and only cleared per present (no heap in the steady state)
    std::vector<uint8_t> touchedSeen;      // FaldTouchedZones' per-zone marks for a lattice larger than its stack buffer
    unsigned long long partialRuns = 0;    // runs that took the partial path (the cost log)
    // zone sweeps (work guide C14; fald_shader.h above ZoneSlices): slices per zone, and for a lattice of more than one
    // the slice partials the statistic / S0 passes write and their combine variants fold (u2); null for one slice
    unsigned int zoneSlices = 1;
    ID3D11Buffer* zonePartBuf = nullptr; ID3D11UnorderedAccessView* zonePartUAV = nullptr;

    ID3D11Buffer* cb = nullptr;

    // Starfield feature (created on the first frame it is on, released when it goes off).
    // Request from the live settings; starOn = requested AND the textures exist (CB word 35).
    bool starWanted = false;
    bool starOn = false;
    bool starFailed = false;                              // latched: logged once, no per-frame retry
    DwmHookFaldTuning tuning = {};                        // clamped; defaults until the host sends some
    ID3D11Texture2D* starStatTex = nullptr;  ID3D11UnorderedAccessView* starStatUAV = nullptr;  ID3D11ShaderResourceView* starStatSRV = nullptr;
    ID3D11Texture2D* starWTex = nullptr;     ID3D11UnorderedAccessView* starWUAV = nullptr;     ID3D11ShaderResourceView* starWSRV = nullptr;
    ID3D11Texture2D* starPlanTex = nullptr;  ID3D11UnorderedAccessView* starPlanUAV = nullptr;  ID3D11ShaderResourceView* starPlanSRV = nullptr;
    ID3D11Texture2D* starBgTex = nullptr;    ID3D11UnorderedAccessView* starBgUAV = nullptr;    ID3D11ShaderResourceView* starBgSRV = nullptr;
    ID3D11Texture2D* starPlan2Tex = nullptr; ID3D11UnorderedAccessView* starPlan2UAV = nullptr; ID3D11ShaderResourceView* starPlan2SRV = nullptr;
    // The fused star graph's buffers (fald_shader.h FaldStarGateWords / FaldStarPartRecords), made and released with the
    // textures above. Optional: none of them = the starfield runs unfused (CanFuseStar). starPart: zones of several slices only.
    ID3D11Buffer* starGateBuf = nullptr; ID3D11UnorderedAccessView* starGateUAV = nullptr; ID3D11ShaderResourceView* starGateSRV = nullptr;
    ID3D11Buffer* starListBuf = nullptr; ID3D11UnorderedAccessView* starListUAV = nullptr; ID3D11ShaderResourceView* starListSRV = nullptr;
    ID3D11Buffer* starPartBuf = nullptr; ID3D11UnorderedAccessView* starPartUAV = nullptr; ID3D11ShaderResourceView* starPartSRV = nullptr;
    uint32_t starRunSeq = 0;              // CB word 86: this run's number for the zone stamps (fald_change.h); + 1 per fused run, never 0 there
    uint32_t starFuse = 0;                // CB word 85 of THIS run: 0 unfused, 1 fused, 2 fused and held

    // LED lag (the panel clock). driveFilt (its B_true map) is built with the monitor (cols x rows R32F, as the overlay's
    // Build); the four panel-clock textures only while mode 3 is on (EnsureClock).
    FaldTemporalSettings tempSettings;                    // from the tuning tail (mode 0 until the host sends one)
    float refreshMs = 0.0f;                               // this monitor's nominal refresh period (mode 3's grid)
    bool clockFailed = false;                             // latched until the next rebuild
    ID3D11Texture2D* driveFiltTex = nullptr;  ID3D11UnorderedAccessView* driveFiltUAV = nullptr;  ID3D11ShaderResourceView* driveFiltSRV = nullptr;
    ID3D11Texture2D* clkStateTex[2] = {}; ID3D11UnorderedAccessView* clkStateUAV[2] = {}; ID3D11ShaderResourceView* clkStateSRV[2] = {};
    ID3D11Texture2D* clkPrevTex = nullptr; ID3D11UnorderedAccessView* clkPrevUAV = nullptr; ID3D11ShaderResourceView* clkPrevSRV = nullptr;
    ID3D11Texture2D* clkEstTex = nullptr;  ID3D11UnorderedAccessView* clkEstUAV = nullptr;  ID3D11ShaderResourceView* clkEstSRV = nullptr;
    FaldClockRestGpu clkRest;                             // the clock at rest (shared/fald_clock_rest.h): made with the clock textures

    // GPU cost accumulated between log lines (microseconds; from the per-monitor timestamp queries)
    double gpuSumUs = 0.0, gpuStarSumUs = 0.0, gpuMaxUs = 0.0, gpuCoreSumUs = 0.0;
    unsigned int gpuSamples = 0;
    FaldCoreTiming coreTiming;   // per-monitor core GPU timing ring (MOVED with frame part)
    FaldCoreTiming tuneTiming;   // per-monitor conv auto-tune GPU timing ring (BUILT FRESH with panel part)

    // The always-on core KC5 (shared/fald_core2.h; faldFlags bits 16-19 carry the mode): its zone / fine textures (panel
    // part: released with it, a swap rebuilds them); coreModeWanted = the live mode; core2On = this run applies it.
    FaldCore2* core2 = nullptr;
    uint32_t coreModeWanted = 0;             // the always-on core's mode (shared/fald_core_mode.h: 0 C = off, 4 KC5 = the default)
    uint32_t core2Flags = 0;
    bool core2On = false;
    // The core layer's rate-cap governor (shared/fald_core_governor.h): coreGov = its state (moved with the frame part);
    // coreForce = the live setting (faldFlags bit 11); coreGovWrittenGen / coreGovWriteRuns / coreGovLoggedGen
    // = what the status section and the log last got; fieldsStand = a full or partial run's textures stand for this entry
    // (a held run corrects the new frame with them); heldRuns = the runs that kept them.
    FaldCoreGovernor coreGov;
    bool coreForce = false;
    uint32_t coreGovWrittenGen = 0xFFFFFFFFu;
    // Stepped first/resize build progress (0 = idle, 1..5 = stages in flight; reset by ReleaseMonitor).
    uint8_t buildStage = 0;
    uint32_t buildTargetSeq = 0;
    uint32_t coreGovWriteRuns = 0;
    uint32_t coreGovLoggedGen = 0xFFFFFFFFu;
    bool fieldsStand = false;
    unsigned long long heldRuns = 0;

    // Memory of the params a live swap of THIS entry replaced: its next swap copies the new file into it (SwapPanel),
    // so an A/B allocates nothing in DWM's present after the first switches. Per entry, never shared: two monitors may
    // swap on two present threads. Freed with the entry's panel part (ReleaseMonitor).
    FaldPanelParams spareParams;

    // The runtime fast paths (FaldMonitorFast above): LAST, so the audited size is the old one plus its own.
    FaldMonitorFast fast;
};

// Live-swap audit (SwapPanel / MoveFramePart). Every field of FaldMonitor is exactly one of:
//   COPIED into the scratch entry before the build (identity + live settings): left, top, isHdr, width, height, format,
//     debugMode, pedMode, starWanted, tuning, tempSettings, refreshMs, exemptMonW, exemptMonH, coreModeWanted,
//     fast.convHint;
//   MOVED with the frame part (MoveFramePart): interTex / interRTV / interSRV (created on demand: may be null) and
//     fast.interFailed, cleanTex / cleanSRV, primed, cover,
//     coverCols, coverRows, coverLeft, offPresents, settleEvt, contentEvt, evtOpenTick, framesRun, lastRunUs, gpuSumUs,
//     gpuStarSumUs, gpuMaxUs, gpuCoreSumUs, gpuSamples, coreGov, coreGovWrittenGen, coreGovWriteRuns, coreGovLoggedGen,
//     heldRuns;
//   KEPT on the entry by SwapPanel itself: spareParams;
//   BUILT FRESH by the swap (BuildTables, defaults, or on demand later): params, valid, failed, panelSeq, failedSeq,
//     refusedSeq, every panel-table / per-frame field / flat / boost / zone-partials resource (every variant's kTrue / kEst
//     tables and the aliases of the one in use, convVariant, the conv auto-tune's scratch textures / convTune /
//     convTuneKey / convTuneStored — a swap re-keys the tuner: the cache if it knows the lattice, else tuning again —,
//     gainFused, the boost counters and the change-driven path's maps / list / flags / arguments and its
//     runMode, stateComplete, planPartial, lastPartial, lastRunKind, lastSettingsKey, lastLutPassKey, planSettingsKey, lastTrueMap,
//     lastEstMap, touched, touchedOk, rects, changeRects, touchedSeen among the panel tables), zoneSlices, cb, starOn,
//     starFailed, the five starfield textures and, with them, the fused star graph's starGate / starList / starPart
//     buffers, starRunSeq and starFuse (ReleaseStar resets all of it; EnsureStar makes it), clockFailed, the LED-lag and panel-clock textures, clkRest, core2 / core2On /
//     core2Flags (the core's textures, released with the old panel part by ReleaseMonitor, rebuilt by ResolveFeatures),
//     coreForce, fieldsStand, buildStage, buildTargetSeq, the whole FaldTemporalState base (the LED-lag bookkeeping), and of `fast`: heldRects /
//     heldFullRequired (they go with stateComplete), cbShadow / cbShadowValid (with cb), convVariantFailed,
//     tuneScratchFailed (with the tables and the scratch), srcIsClean (per run).
// A field added to FaldMonitor changes its size and stops this assert: put it in one of the lists above (and in
// MoveFramePart / SwapPanel unless it is panel-file state the swap must rebuild), then update the number.
// Ownership rule of the swap (TransferEntry): the scratch entry is left default-constructed — owning no COM object, no
// handle, no core — before it is deleted, so no destructor FaldMonitor or a member may ever get can release twice.
static_assert(sizeof(FaldMonitor) == FALD_MONITOR_AUDITED_BYTES,
              "FaldMonitor changed: classify the new field in the live-swap audit above, then update the size");

// The defaults src/types.h gives FaldStarfieldSettings (used until the host sends a
// tuning tail — an older host — and for the inert CB words while the feature is off).
static DwmHookFaldTuning DefaultTuning() {
    DwmHookFaldTuning t = {};
    t.starEven = 0.8f; t.starTargetGain = 1.0f; t.starTargetSigma = 0.0f;
    t.starKeepNits = 100.0f; t.starCapNits = 0.0f; t.starStrength = 1.0f; t.starAreaLo = 40.0f;
    t.starAreaHi = 160.0f; t.starPeakHi = 0.0f; t.starNbLo = 0.15f; t.starNbHi = 0.30f;
    t.starReach = 2u; t.starEvenReach = 8u;
    return t;
}

// Shared memory is the host's word, but the integers here size shader loops: bound them whatever
// arrives (the host already clamped with src FaldStarfieldClamp), and replace NaNs — with the SAME clamp the overlay
// runs (shared/fald_starfield.h FaldSanitizeStarfieldFields: its defaults are DefaultTuning's, its reach limits
// FALD_STAR_*_MAX), so the two paths can never bound one setting two ways.
static DwmHookFaldTuning SanitizeTuning(const DwmHookFaldTuning& in) {
    DwmHookFaldTuning t = in;
    unsigned int reach = t.starReach, evenReach = t.starEvenReach;
    FaldSanitizeStarfieldFields(t.starEven, t.starTargetGain, t.starTargetSigma, t.starKeepNits, t.starCapNits, t.starStrength,
                                t.starAreaLo, t.starAreaHi, t.starPeakHi, t.starNbLo, t.starNbHi, reach, evenReach);
    t.starReach = reach; t.starEvenReach = evenReach;
    return t;
}

static void ReleaseClock(FaldMonitor* m) {
    m->stateComplete = false; m->fieldsStand = false;              // (the change-driven path: the next run is a full one)
    for (unsigned int i = 0; i < 2; i++) { FaldSafeRelease(m->clkStateSRV[i]); FaldSafeRelease(m->clkStateUAV[i]); FaldSafeRelease(m->clkStateTex[i]); }
    FaldSafeRelease(m->clkPrevSRV); FaldSafeRelease(m->clkPrevUAV); FaldSafeRelease(m->clkPrevTex);
    FaldSafeRelease(m->clkEstSRV); FaldSafeRelease(m->clkEstUAV); FaldSafeRelease(m->clkEstTex);
    FaldClockRestRelease(&m->clkRest);
    m->clkElapsed = 0; m->clkIndex = 0; m->clkSeeded = false;   // as src/fald.cpp ReleaseClock
    m->clkLevelsValid = false; m->clkRestKnown = false;         // (the watch pass's levels went with the buffers)
}

static void ReleaseTemporal(FaldMonitor* m) {
    ReleaseClock(m);
    FaldSafeRelease(m->driveFiltSRV); FaldSafeRelease(m->driveFiltUAV); FaldSafeRelease(m->driveFiltTex);
    // the textures are gone: so is the state (src/fald.cpp ReleaseResources does the same on a rebuild)
    m->stateValid = false; m->settleLeft = 0; m->temporalMode = FALD_TEMPORAL_OFF;
}

// The fused star graph's buffers alone (a failed creation of one of them, or the starfield going): the runs are unfused.
static void ReleaseStarFuse(FaldMonitor* m) {
    FaldSafeRelease(m->starPartSRV); FaldSafeRelease(m->starPartUAV); FaldSafeRelease(m->starPartBuf);
    FaldSafeRelease(m->starListSRV); FaldSafeRelease(m->starListUAV); FaldSafeRelease(m->starListBuf);
    FaldSafeRelease(m->starGateSRV); FaldSafeRelease(m->starGateUAV); FaldSafeRelease(m->starGateBuf);
    m->starRunSeq = 0; m->starFuse = 0;
}

static void ReleaseStar(FaldMonitor* m) {
    m->stateComplete = false; m->fieldsStand = false;              // (the change-driven path: the next run is a full one)
    FaldSafeRelease(m->starPlan2SRV); FaldSafeRelease(m->starPlan2UAV); FaldSafeRelease(m->starPlan2Tex);
    FaldSafeRelease(m->starBgSRV);    FaldSafeRelease(m->starBgUAV);    FaldSafeRelease(m->starBgTex);
    FaldSafeRelease(m->starPlanSRV);  FaldSafeRelease(m->starPlanUAV);  FaldSafeRelease(m->starPlanTex);
    FaldSafeRelease(m->starWSRV);     FaldSafeRelease(m->starWUAV);     FaldSafeRelease(m->starWTex);
    FaldSafeRelease(m->starStatSRV);  FaldSafeRelease(m->starStatUAV);  FaldSafeRelease(m->starStatTex);
    ReleaseStarFuse(m);
    m->starOn = false;
}

// One entry per (position, mode) actually seen presenting; fixed-size for the same reason as above. Appended to only
// under g_panelsLock, but read lock-free by a present that finds the lock busy: the pointer is published (release)
// before the count, and both are read with acquire (MonitorAt / MonitorCount).
static std::atomic<FaldMonitor*> g_monitors[FALD_MAX_PANEL_FILES] = {};
static std::atomic<int> g_numMonitors{ 0 };
static int MonitorCount() { return g_numMonitors.load(std::memory_order_acquire); }
static FaldMonitor* MonitorAt(int i) { return g_monitors[i].load(std::memory_order_acquire); }
// Entry use vs entry rebuild — the protocol (one gate per g_monitors index: shared/fald_panel_live.h FaldEntryGate,
// whose state machine the unit tests drive):
//   * A present that gets an entry from FaldAcquire has BORROWED it, for the rest of that present: RenderLUT returns it
//     with FaldReturn on every path (FaldBorrowScope). Several presents may borrow one entry (25H2 twin contexts).
//   * Everything that changes an entry's resources or state outside its own use — a live swap, a build or resize, a
//     stale mark (and the release after 600 of them), the other-mode release, FaldReleaseAll — runs under g_panelsLock
//     AND claims the entry's gate first. A claim that finds a borrow is refused: the work stays pending (the slot's
//     newer file, the stale mark) and a later present redoes it; a deferred swap asks for that present (bounded).
//   * Nothing waits: a busy lock, a borrowed entry or a claimed one each mean "not this present".
static std::atomic<bool> g_stalePending[FALD_MAX_PANEL_FILES];   // a stale mark still to apply (by index)
static FaldEntryGate g_entryGate[FALD_MAX_PANEL_FILES];
static std::atomic<bool> g_entryInUse[FALD_MAX_PANEL_FILES];     // exclusive present guard (FaldMonitor has mutable vectors)
// A panel file delivered for this entry's (position, mode) is not built yet: a present that cannot do the swap now asks
// for a later present, at most kFaldSwapKicksMax times per delivered file (HookRequestFullRecompose: once a second).
static std::atomic<bool> g_entryNeedsSwap[FALD_MAX_PANEL_FILES];
static std::atomic<unsigned> g_entryKicks[FALD_MAX_PANEL_FILES];
static const unsigned kFaldSwapKicksMax = 5;
// FaldReleaseAll is running: an append refuses (its timeout path does not hold the lock).
static std::atomic<bool> g_faldReleasing{ false };
static void MarkEntryStale(FaldMonitor* e);   // with FaldMarkStale
static void ApplyPendingStale(int left, int top);   // with FaldMarkStale

static void RequestDeferredSwap(int i) {
    if (i < 0 || !g_entryNeedsSwap[i].load() || g_entryKicks[i].load() >= kFaldSwapKicksMax) return;
    if (HookRequestFullRecompose()) g_entryKicks[i].fetch_add(1);   // throttled inside; counted only when signalled
}

static void ReleaseMonitor(FaldMonitor* m) {
    FaldSafeRelease(m->cb);
    FaldSafeRelease(m->boostLutSRV); FaldSafeRelease(m->boostLutBuf);
    FaldSafeRelease(m->boostCountUAV); FaldSafeRelease(m->boostCountBuf);
    FaldSafeRelease(m->drive0SRV); FaldSafeRelease(m->drive0UAV); FaldSafeRelease(m->drive0Tex);
    FaldSafeRelease(m->bTrue0SRV); FaldSafeRelease(m->bTrue0UAV); FaldSafeRelease(m->bTrue0Tex);
    FaldSafeRelease(m->bEst0SRV); FaldSafeRelease(m->bEst0UAV); FaldSafeRelease(m->bEst0Tex);
    FaldSafeRelease(m->fields0SRV); FaldSafeRelease(m->fields0UAV); FaldSafeRelease(m->fields0Tex);
    FaldSafeRelease(m->gain0SRV); FaldSafeRelease(m->gain0UAV); FaldSafeRelease(m->gain0Tex);
    FaldSafeRelease(m->zoneListSRV); FaldSafeRelease(m->zoneListBuf);
    FaldSafeRelease(m->changeFlagsUAV); FaldSafeRelease(m->changeFlagsBuf);
    FaldSafeRelease(m->argsUAV); FaldSafeRelease(m->argsBuf);
    FaldSafeRelease(m->argsLateUAV); FaldSafeRelease(m->argsLateBuf);
    m->stateComplete = false; m->fieldsStand = false; m->planPartial = false; m->lastPartial = false; m->runMode = 0;
    m->lastSettingsKey = 0; m->lastLutPassKey = 0; m->planSettingsKey = 0; m->touched.clear(); m->touchedOk = false; m->rects.clear(); m->changeRects.clear();
    m->lastTrueMap = 0xFFFFFFFFu; m->lastEstMap = 0xFFFFFFFFu;
    FaldSafeRelease(m->zonePartUAV); FaldSafeRelease(m->zonePartBuf); m->zoneSlices = 1;
    for (int i = 0; i < 2; i++) {
        FaldSafeRelease(m->boostSRV[i]); FaldSafeRelease(m->boostUAV[i]); FaldSafeRelease(m->boostTex[i]);
        FaldSafeRelease(m->activeSRV[i]); FaldSafeRelease(m->activeUAV[i]); FaldSafeRelease(m->activeTex[i]);
    }
    FaldSafeRelease(m->flatEstSRV); FaldSafeRelease(m->flatEstUAV); FaldSafeRelease(m->flatEstTex);
    FaldSafeRelease(m->flatTrueSRV); FaldSafeRelease(m->flatTrueUAV); FaldSafeRelease(m->flatTrueTex);
    FaldSafeRelease(m->gainBSRV); FaldSafeRelease(m->gainBUAV); FaldSafeRelease(m->gainBTex);
    FaldSafeRelease(m->gainASRV); FaldSafeRelease(m->gainAUAV); FaldSafeRelease(m->gainATex);
    FaldSafeRelease(m->fieldsSRV); FaldSafeRelease(m->fieldsUAV); FaldSafeRelease(m->fieldsTex);
    FaldSafeRelease(m->bEstSRV); FaldSafeRelease(m->bEstUAV); FaldSafeRelease(m->bEstTex);
    FaldSafeRelease(m->bTrueSRV); FaldSafeRelease(m->bTrueUAV); FaldSafeRelease(m->bTrueTex);
    FaldSafeRelease(m->driveSRV); FaldSafeRelease(m->driveUAV); FaldSafeRelease(m->driveTex);
    m->kEst4SRV = nullptr; m->kEstSRV = nullptr; m->kEstBuf = nullptr;       // aliases of the variant in use (the arrays own them)
    m->kTrue4SRV = nullptr; m->kTrueSRV = nullptr; m->kTrueBuf = nullptr;
    for (unsigned int v = 0; v < FALD_CONV_TUNE_VARIANTS; v++) {
        FaldSafeRelease(m->kEst4SRVV[v]); FaldSafeRelease(m->kEstSRVV[v]); FaldSafeRelease(m->kEstBufV[v]);
        FaldSafeRelease(m->kTrue4SRVV[v]); FaldSafeRelease(m->kTrueSRVV[v]); FaldSafeRelease(m->kTrueBufV[v]);
    }
    FaldSafeRelease(m->tuneTrueSRV); FaldSafeRelease(m->tuneTrueUAV); FaldSafeRelease(m->tuneTrueTex);
    FaldSafeRelease(m->tuneEstSRV); FaldSafeRelease(m->tuneEstUAV); FaldSafeRelease(m->tuneEstTex);
    FaldSafeRelease(m->tuneFieldsSRV); FaldSafeRelease(m->tuneFieldsUAV); FaldSafeRelease(m->tuneFieldsTex);
    m->convTune = FaldConvTuner(); m->convTuneKey.clear(); m->convTuneStored = false;
    FaldCoreTimingRelease(&m->tuneTiming);
    FaldCoreTimingRelease(&m->coreTiming);
    FaldSafeRelease(m->curveSRV); FaldSafeRelease(m->curveTex);
    FaldSafeRelease(m->interSRV); FaldSafeRelease(m->interRTV); FaldSafeRelease(m->interTex);
    FaldSafeRelease(m->cleanSRV); FaldSafeRelease(m->cleanTex);
    m->fast.interFailed = false;           // (the frame part is gone: a rebuild may create the intermediate again)
    m->fast.heldRects.clear(); m->fast.heldFullRequired = false;
    m->fast.cbShadowValid = false;         // (the CB went with it)
    m->fast.convVariantFailed = 0; m->fast.tuneScratchFailed = false; m->fast.srcIsClean = false;
    m->fast.convHint = 0u;
    ReleaseTemporal(m);
    ReleaseStar(m);
    FaldCore2Destroy(m->core2); m->core2 = nullptr; m->core2On = false;
    m->spareParams = FaldPanelParams{};
    m->primed = false;
    m->valid = false;
    m->buildStage = 0;
    m->buildTargetSeq = 0;
}

void FaldReleaseAll() {
    // Detach (under the loader lock), or a failed InitializeStuff: give a present thread that is in the table or
    // building a bounded chance to leave (one ingest / one build; yields, no Sleep), and never wait unboundedly — a
    // thread still inside after that is the pre-existing in-flight-present hazard of any detach, not a reason to hang
    // dwm.exe.
    bool locked = g_panelsLock.TryLock();
    if (!locked) {
        LARGE_INTEGER now, freq, until;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        until.QuadPart = now.QuadPart + freq.QuadPart / 20;   // 50 ms at most
        while (!(locked = g_panelsLock.TryLock())) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= until.QuadPart) break;
            SwitchToThread();
        }
    }
    if (!locked) log_to_file("FALD: releasing without the panel table lock (a present thread kept it)");
    struct Unlock { bool on; ~Unlock() { if (on) g_panelsLock.Unlock(); } } unlock{ locked };
    g_faldReleasing.store(true);                          // an append refuses from here on
    const int count = g_numMonitors.exchange(0);          // a lookup finds no entry from here on (an append's CAS fails)
    int leaked = 0;
    for (int i = 0; i < count; i++) {
        // Claimed first, like any rebuild: an entry a present still uses (or a lock holder is rebuilding, on the timeout
        // path) is LEFT ALIVE — taken out of the list and leaked — rather than freed under it. The claim is kept, so a
        // borrower that found it before it left the list backs off; a new entry at this index resets the gate.
        if (!g_entryGate[i].TryBeginRebuild()) { g_monitors[i].store(nullptr); leaked++; continue; }
        FaldMonitor* e = g_monitors[i].exchange(nullptr);
        if (!e) continue;
        ReleaseMonitor(e);
        if (e->settleEvt) CloseHandle(e->settleEvt);
        if (e->contentEvt) CloseHandle(e->contentEvt);
        delete e;
    }
    if (leaked) LogF("FALD: %d layer entr%s still in use at release - left allocated", leaked, leaked == 1 ? "y" : "ies");
    for (int i = 0; i < FALD_MAX_PANEL_FILES; i++) {
        g_stalePending[i].store(false); g_entryNeedsSwap[i].store(false); g_entryKicks[i].store(0);
        g_entryInUse[i].store(false, std::memory_order_release);
    }
    // The panel files go with them, as before (staged ones are not re-read; a delivered one is taken again from its
    // section, which the host keeps open, at the next present: its generation is no longer marked processed). Not on
    // the timeout path: a lock holder may be inside the table — its memory is left as it is.
    if (locked) {
        g_panels.Clear();
        ReleaseDeliveryViews();
        g_anyPanelPresent.store(false);
    }
    // The governors' status section: unmapped only when no entry is still in use (a present inside FaldRun may be
    // writing it); otherwise left mapped, like a leaked entry.
    if (locked && leaked == 0) CloseFaldStatus();
    ResetRefusals();
    g_faldReleasing.store(false);
}

// The fused star graph's buffers, tried once per creation of the starfield textures (EnsureStar, its only caller: never
// per present). Optional: one that cannot be made takes the others with it and the starfield runs unfused.
static void EnsureStarFuse(FaldMonitor* m) {
    const unsigned int zones = m->params.cols * m->params.rows;
    if (!StarFuseShadersReady(m->zoneSlices) || zones == 0u || zones > FALD_STAR_FUSE_ZONES_MAX) return;
    if (FaldMakeTypedUintBuffer(g_dev, FaldStarGateWords(zones), &m->starGateBuf, &m->starGateUAV, &m->starGateSRV) &&
        FaldMakeTypedUintBuffer(g_dev, zones, &m->starListBuf, &m->starListUAV, &m->starListSRV) &&
        (m->zoneSlices <= 1u || FaldMakeZonePartBufferSRV(g_dev, FaldStarPartRecords(zones, m->zoneSlices),
                                                          &m->starPartBuf, &m->starPartUAV, &m->starPartSRV))) {
        // The run numbers start over (ReleaseStar) while the change flags live as long as the panel part: no stamp of an
        // earlier starfield session may carry a number this one will use (it could only cost extra sweeps, but for long).
        // The flags before the stamps are 0 between runs; the next run is a full one.
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        if (m->changeFlagsUAV) g_ctx->ClearUnorderedAccessViewUint(m->changeFlagsUAV, zero);
        return;
    }
    ReleaseStarFuse(m);
    LogF("FALD: pos(%d,%d) the fused starfield sweep's buffers could not be created - the starfield runs its separate sweeps", m->left, m->top);
}

// Does a run of this monitor take the fused star graph? A pure function of what ResolveFeatures left, so FaldPlanPartial
// and FaldRun — each right after its own ResolveFeatures — get the same answer; part of the settings key (SettingsKey), so
// a change of it starts with a full run and the standing gate always belongs to the standing fields.
static bool CanFuseStar(const FaldMonitor* m) {
    if (!m->starOn || g_faldStarFuseOverride == 0 || !StarFuseShadersReady(m->zoneSlices)) return false;
    if (m->params.cols * m->params.rows > FALD_STAR_FUSE_ZONES_MAX) return false;
    if (!m->changeFlagsUAV || !m->starGateUAV || !m->starGateSRV || !m->starListUAV || !m->starListSRV) return false;
    if (m->zoneSlices <= 1u) return true;
    return m->starPartUAV && m->starPartSRV && (!m->core2On || FaldCore2NodePartSRV(m->core2) != nullptr);
}

// The five cols x rows RGBA32F starfield textures (src/fald.cpp EnsureStar). A failure is latched per
// build: logged once, the feature stays off for this monitor until the next rebuild (resize / mode).
static bool EnsureStar(FaldMonitor* m) {
    if (m->starStatTex && m->starWTex && m->starPlanTex && m->starBgTex && m->starPlan2Tex) return true;
    if (m->starFailed || !StarShadersReady()) return false;
    if (m->zoneSlices > 1 && !g_starStatCombineCS) {                  // zones of several slices: S0 needs its combine
        m->starFailed = true;
        LogF("FALD: pos(%d,%d) starfield combine shader unavailable - starfield stays off", m->left, m->top);
        return false;
    }
    ReleaseStar(m);
    const FaldPanelParams& p = m->params;
    const DXGI_FORMAT f = DXGI_FORMAT_R32G32B32A32_FLOAT;
    if (FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->starStatTex, &m->starStatUAV, &m->starStatSRV, f) &&
        FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->starWTex, &m->starWUAV, &m->starWSRV, f) &&
        FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->starPlanTex, &m->starPlanUAV, &m->starPlanSRV, f) &&
        FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->starBgTex, &m->starBgUAV, &m->starBgSRV, f) &&
        FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->starPlan2Tex, &m->starPlan2UAV, &m->starPlan2SRV, f)) {
        EnsureStarFuse(m);   // (optional: without its buffers the starfield runs unfused)
        return true;
    }
    ReleaseStar(m);
    m->starFailed = true;
    LogF("FALD: pos(%d,%d) starfield textures could not be created - starfield stays off", m->left, m->top);
    return false;
}

// The four cols x rows R32F panel-clock textures (LED lag mode 3; src/fald.cpp EnsureClock). Latched on failure: the
// mode then runs as off until the next rebuild.
static bool EnsureClock(FaldMonitor* m) {
    if (m->clkStateTex[0] && m->clkStateTex[1] && m->clkPrevTex && m->clkEstTex) return true;
    if (m->clockFailed || !g_clockCS) return false;
    ReleaseClock(m);
    const FaldPanelParams& p = m->params;
    if (FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->clkStateTex[0], &m->clkStateUAV[0], &m->clkStateSRV[0]) &&
        FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->clkStateTex[1], &m->clkStateUAV[1], &m->clkStateSRV[1]) &&
        FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->clkPrevTex, &m->clkPrevUAV, &m->clkPrevSRV) &&
        FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->clkEstTex, &m->clkEstUAV, &m->clkEstSRV)) {
        // the clock at rest: its two buffers (a failure only means the clock never rests: the layer as it was)
        m->clkLevelsValid = false;
        if (!FaldClockRestCreate(&m->clkRest, g_dev, p.cols * p.rows))
            LogF("FALD: pos(%d,%d) the panel clock's rest buffers could not be created - it never rests", m->left, m->top);
        return true;
    }
    ReleaseClock(m);
    m->clockFailed = true;
    LogF("FALD: pos(%d,%d) panel clock textures could not be created - LED lag mode 3 runs as off", m->left, m->top);
    return false;
}

// Resolve this frame's starfield state from the live request (FaldSetLiveSettings). Off =
// textures released and nothing downstream knows the feature exists (CB word 35 = 0,
// t15 / t18 unbound) — the bit-identical-when-off rule of src/fald.cpp.
static void ResolveFeatures(FaldMonitor* m) {
    const bool wasStar = m->starOn;
    if (m->starWanted) m->starOn = EnsureStar(m);
    else { if (m->starStatTex || m->starOn) ReleaseStar(m); m->starFailed = false; }   // off: the next enable retries
    if (m->starOn != wasStar)
        LogF("FALD: pos(%d,%d) %s starfield %s", m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", m->starOn ? "ON" : "off");
    // The core layer's rate-cap governor (shared/fald_core_governor.h): the force key, the refresh interval, the mode
    m->coreGov.Configure(m->coreForce);
    m->coreGov.SetRefreshMs(m->refreshMs);
    m->coreGov.SetMode(((unsigned long long)m->width << 40) ^ ((unsigned long long)m->height << 20) ^
                       (unsigned long long)(m->refreshMs * 1000.0f + 0.5f));
    m->coreGov.SetEnabled(true);
    const bool wasCore2 = m->core2On;                             // the always-on core (shared/fald_core2.h)
    const uint32_t wasCoreFlags = m->core2Flags;
    m->core2Flags = FaldCore2FlagsOfMode(m->coreModeWanted);
    const bool core2CapOk = !(m->core2Flags & FALD_CORE2_CAP) || FaldCore2CapFits(m->params.cols, m->params.rows, m->params.sub);
    if (m->core2Flags && core2CapOk && FaldCore2ShadersReady()) {
        if (!m->core2) m->core2 = FaldCore2Create();
        m->core2On = FaldCore2Ensure(m->core2, g_dev, m->params.cols, m->params.rows, m->params.sub, m->zoneSlices);
    } else if (m->core2 || m->core2On) {
        FaldCore2Destroy(m->core2); m->core2 = nullptr; m->core2On = false;
    }
    if (m->core2On != wasCore2 || (m->core2On && m->core2Flags != wasCoreFlags))
        LogF("FALD: pos(%d,%d) %s always-on core %s (mode %u = %s)", m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", m->core2On ? "ON" : "off",
             m->coreModeWanted, FaldCoreModeName(m->coreModeWanted));
}

static void ComputeFlatResponse(FaldMonitor* m);

// The panel file's lattice must lie inside the frame (checked before anything is created; logged).
static bool PanelFits(FaldMonitor* m) {
    const FaldPanelParams& p = m->params;
    if (FaldLatticeFits(p, (int)m->width, (int)m->height)) return true;
    LogF("FALD: panel lattice (%ux%u) does not fit monitor %ux%u at pos(%d,%d) — layer off",
         p.latW, p.latH, m->width, m->height, m->left, m->top);
    return false;
}

// The FRAME part of an entry: what depends on the back buffer (size, format) and on the composed frames seen, never on
// the panel file — the full-size intermediate, the clean source with its priming coverage. A live panel-file swap keeps
// it (MoveFramePart), so the layer switches files without a re-prime and without a gap.
static bool BuildFrame(FaldMonitor* m) {
    // The intermediate is NOT made here: only a present with a LUT / tone map / preview pass before the layer needs it
    // (EnsureIntermediate, on demand); without one the layer reads the clean source directly (FaldRun useCleanAsSource).
    {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = m->width; d.Height = m->height; d.MipLevels = 1; d.ArraySize = 1;
        d.Format = m->format; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
        // clean source: same format + size as the back buffer, the copy target of its dirty rects
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &m->cleanTex)) ||
            FAILED(g_dev->CreateShaderResourceView(m->cleanTex, nullptr, &m->cleanSRV))) {
            log_to_file("FALD: clean source texture creation failed"); return false;
        }
        m->coverCols = (m->width + HOOK_FALD_COVER_TILE - 1) / HOOK_FALD_COVER_TILE;
        m->coverRows = (m->height + HOOK_FALD_COVER_TILE - 1) / HOOK_FALD_COVER_TILE;
        m->cover.assign((size_t)m->coverCols * m->coverRows, (uint8_t)0);
        CoverReset(m);
    }
    FaldCoreTimingCreate(&m->coreTiming, g_dev);   // optional: per-monitor timestamp queries
    return true;
}

// Stepped build stages for BuildMonitor: each stage does a bounded slice of CPU + D3D11 resource creation so
// FaldAcquireStepped can spread the ~9 ms 4K build across multiple DWM presents without hitching.
static bool BuildTablesStage1_CurveAndConv(FaldMonitor* m) {
    const FaldPanelParams& p = m->params;
    if (!FaldMakeCurveTexture(g_dev, p.curve.data(), p.curveN, &m->curveTex, &m->curveSRV)) {
        log_to_file("FALD: curve texture creation failed"); return false;
    }
    m->convVariant = FaldConvVariant(p.cols, p.rows, p.sub);
    m->convVariant = m->convVariant < FALD_CONV_TUNE_VARIANTS ? m->convVariant : 0u;
    FaldCoreTimingCreate(&m->tuneTiming, g_dev);
    StartConvTune(m);
    if (!m->kTrueSRV && !SelectConvVariant(m, m->convVariant)) { log_to_file("FALD: conv kernel tables failed"); return false; }
    return true;
}

static bool BuildTablesStage2_FieldTextures(FaldMonitor* m) {
    const FaldPanelParams& p = m->params;
    if (!FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->driveTex, &m->driveUAV, &m->driveSRV)) { log_to_file("FALD: drive texture failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->drive0Tex, &m->drive0UAV, &m->drive0SRV)) { log_to_file("FALD: drive texture (round 0) failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->driveFiltTex, &m->driveFiltUAV, &m->driveFiltSRV)) { log_to_file("FALD: panel clock map texture failed"); return false; }
    m->clockFailed = false;
    const UINT fw = p.cols * p.sub, fh = p.rows * p.sub;
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->bTrue0Tex, &m->bTrue0UAV, &m->bTrue0SRV)) { log_to_file("FALD: B_true texture (round 0) failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->bEst0Tex, &m->bEst0UAV, &m->bEst0SRV)) { log_to_file("FALD: B_est texture (round 0) failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->fields0Tex, &m->fields0UAV, &m->fields0SRV, DXGI_FORMAT_R32G32B32A32_FLOAT)) { log_to_file("FALD: packed fields texture (round 0) failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->gain0Tex, &m->gain0UAV, &m->gain0SRV, DXGI_FORMAT_R32G32_FLOAT)) { log_to_file("FALD: gain texture (round 0) failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->bTrueTex, &m->bTrueUAV, &m->bTrueSRV)) { log_to_file("FALD: B_true texture failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->bEstTex, &m->bEstUAV, &m->bEstSRV)) { log_to_file("FALD: B_est texture failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->fieldsTex, &m->fieldsUAV, &m->fieldsSRV, DXGI_FORMAT_R32G32B32A32_FLOAT)) { log_to_file("FALD: packed fields texture failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->gainATex, &m->gainAUAV, &m->gainASRV, DXGI_FORMAT_R32G32_FLOAT)) { log_to_file("FALD: gain texture A failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->gainBTex, &m->gainBUAV, &m->gainBSRV, DXGI_FORMAT_R32G32_FLOAT)) { log_to_file("FALD: gain texture B failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->flatTrueTex, &m->flatTrueUAV, &m->flatTrueSRV)) { log_to_file("FALD: flat B_true texture failed"); return false; }
    if (!FaldMakeRWTexture(g_dev, fw, fh, &m->flatEstTex, &m->flatEstUAV, &m->flatEstSRV)) { log_to_file("FALD: flat B_est texture failed"); return false; }
    return true;
}

static bool BuildTablesStage3_AuxAndCB(FaldMonitor* m) {
    const FaldPanelParams& p = m->params;
    m->gainFused = FaldGainBlurFused(p.gainSmoothCells, p.sub) && g_faldGainFusedOverride != 0;
    m->zoneSlices = FaldZoneSlices(p.cellW, p.cellH);
    if (m->zoneSlices > FALD_ZONE_SLICES_MAX) {
        LogF("FALD: zones of %ux%u px need %u sweep slices (max %u) - layer off", p.cellW, p.cellH, m->zoneSlices, FALD_ZONE_SLICES_MAX);
        return false;
    }
    if (m->zoneSlices > 1 && !g_statCombineCS) { log_to_file("FALD: zone combine shader unavailable - layer off for this lattice"); return false; }
    if (m->zoneSlices > 1 && !FaldMakeZonePartBuffer(g_dev, FaldZonePartRecords(p.cols * p.rows, m->zoneSlices, p.statKind == FALD_STAT_CTXPOW),
                                                 &m->zonePartBuf, &m->zonePartUAV)) {
        log_to_file("FALD: zone partials buffer failed"); return false;
    }
    if (p.hasBoost) {
        for (unsigned int i = 0; i < 2; i++) {
            if (!FaldMakeRWTexture(g_dev, p.cols, p.rows, &m->activeTex[i], &m->activeUAV[i], &m->activeSRV[i])) { log_to_file("FALD: active-zone texture failed"); return false; }
            if (!FaldMakeRWTexture(g_dev, 2, 1, &m->boostTex[i], &m->boostUAV[i], &m->boostSRV[i])) { log_to_file("FALD: boost texture failed"); return false; }
        }
        std::vector<float> lut;
        for (uint32_t i = 0; i < p.boostN; i++) {
            lut.push_back((float)FaldBoostZoneThreshold(p.boostLo[i], p.cols * p.rows));
            lut.push_back(p.boostVal[i]);
        }
        if (!FaldMakeFloatBuffer(g_dev, lut, &m->boostLutBuf, &m->boostLutSRV)) { log_to_file("FALD: boost LUT buffer failed"); return false; }
        if (!FaldMakeCounterBuffer(g_dev, 2, &m->boostCountBuf, &m->boostCountUAV)) { log_to_file("FALD: boost counters failed"); return false; }
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        g_ctx->ClearUnorderedAccessViewFloat(m->activeUAV[0], zero);
        g_ctx->ClearUnorderedAccessViewFloat(m->activeUAV[1], zero);
    }
    if (!FaldMakeZoneList(g_dev, p.cols * p.rows, &m->zoneListBuf, &m->zoneListSRV)) { log_to_file("FALD: zone list failed"); return false; }
    m->touched.reserve((size_t)FaldChangeMaxZones(p.cols * p.rows) + 1u);
    m->rects.reserve(64); m->changeRects.reserve(64 + FALD_HELD_RECTS_MAX);
    m->fast.heldRects.reserve(FALD_HELD_RECTS_MAX);
    if ((size_t)p.cols * p.rows > (size_t)FALD_TOUCHED_STACK_ZONES) m->touchedSeen.reserve((size_t)p.cols * p.rows);
    // (+ one stamp per zone, the fused star graph's: fald_change.h FALD_CHANGE_FLAGS)
    if (!FaldMakeCounterBuffer(g_dev, FALD_CHANGE_FLAGS + p.cols * p.rows, &m->changeFlagsBuf, &m->changeFlagsUAV)) { log_to_file("FALD: change flags failed"); return false; }
    if (!FaldMakeArgsBuffer(g_dev, &m->argsBuf, &m->argsUAV)) { log_to_file("FALD: indirect arguments failed"); return false; }
    if (!FaldMakeArgsBuffer(g_dev, &m->argsLateBuf, &m->argsLateUAV)) { log_to_file("FALD: late indirect arguments failed"); return false; }
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = FALD_CB_BYTES;
    cbd.Usage = D3D11_USAGE_DYNAMIC; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dev->CreateBuffer(&cbd, nullptr, &m->cb))) { log_to_file("FALD: constant buffer failed"); return false; }
    m->fast.cbShadowValid = false;
    return true;
}

static bool BuildTablesStage4_FlatResponse(FaldMonitor* m) {
    const FaldPanelParams& p = m->params;
    m->valid = true;
    ComputeFlatResponse(m);
    FaldUnbindAll();   // the flat pass bound CS b0 / s0; a build can end the present without FaldRun (unprimed)
    LogF("FALD: monitor pos(%d,%d) %s ready: %ux%u cells on a %ux%u-px lattice%s, sub %u, white %.1f nits, transfer %s, boost %s%s",
         m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", p.cols, p.rows, p.latW, p.latH,
         FaldLatticeFractional(p) ? " (fractional pitch)" : "", p.sub, p.white,
         p.transfer == FALD_TRANSFER_GAMMA ? "gamma" : "PQ", p.hasBoost ? "yes" : "none",
         p.statKind == FALD_STAT_CTXPOW ? ", stat=ctxpow" : "");
    return true;
}

// The PANEL part: everything built from m->params (tables, per-frame fields, flat response, CB). Sets valid.
static bool BuildTables(FaldMonitor* m) {
    return BuildTablesStage1_CurveAndConv(m) &&
           BuildTablesStage2_FieldTextures(m) &&
           BuildTablesStage3_AuxAndCB(m) &&
           BuildTablesStage4_FlatResponse(m);
}

enum class FaldBuildStepResult { InProgress, Done, Failed };

// Advance a monitor's build by one or more stages within `stepBudgetUs` (0 = run all stages synchronously).
// BuildMonitorStep: never throws (AGENTS.md §7 — FALD layer catches allocation failures and fails cleanly).
static FaldBuildStepResult BuildMonitorStep(FaldMonitor* m, const FaldPanelParams& params, uint32_t targetSeq,
                                            unsigned int stepBudgetUs, uint32_t* refusal) {
    try {
        m->offPresents = 0;
        LARGE_INTEGER freq = {}, t0 = {}, now = {};
        if (stepBudgetUs > 0) {
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);
        }
        const long long budgetTicks = (stepBudgetUs > 0 && freq.QuadPart > 0)
            ? (long long)((double)stepBudgetUs * (double)freq.QuadPart / 1e6) : 0;

        if (m->buildStage == 0 || m->buildTargetSeq != targetSeq) {
            ReleaseMonitor(m);
            m->params = params;
            m->starFailed = false;
            m->buildTargetSeq = targetSeq;
            if (refusal) *refusal = DWM_HOOK_FALD_REFUSAL_LATTICE;
            if (!PanelFits(m)) return FaldBuildStepResult::Failed;
            const unsigned int slices = FaldZoneSlices(m->params.cellW, m->params.cellH);
            if (slices > FALD_ZONE_SLICES_MAX) {
                if (refusal) *refusal = DWM_HOOK_FALD_REFUSAL_LATTICE;
                return FaldBuildStepResult::Failed;
            }
            m->buildStage = 1;
        }

        if (refusal) *refusal = DWM_HOOK_FALD_REFUSAL_BUILD_FAILED;
        int stagesDone = 0;
        while (m->buildStage >= 1 && m->buildStage <= 5) {
            if (stepBudgetUs > 0 && stagesDone > 0) {
                QueryPerformanceCounter(&now);
                if ((now.QuadPart - t0.QuadPart) >= budgetTicks)
                    return FaldBuildStepResult::InProgress;
            }
            bool ok = false;
            switch (m->buildStage) {
            case 1: ok = BuildFrame(m); break;
            case 2: ok = BuildTablesStage1_CurveAndConv(m); break;
            case 3: ok = BuildTablesStage2_FieldTextures(m); break;
            case 4: ok = BuildTablesStage3_AuxAndCB(m); break;
            case 5: ok = BuildTablesStage4_FlatResponse(m); break;
            }
            if (!ok) return FaldBuildStepResult::Failed;
            m->buildStage++;
            stagesDone++;
        }
        m->buildStage = 0;
        if (refusal) *refusal = DWM_HOOK_FALD_REFUSAL_NONE;
        return FaldBuildStepResult::Done;
    } catch (...) {
        LOG_ONLY_ONCE("FALD: allocation exception in BuildMonitorStep — releasing partial resources")
        if (refusal) *refusal = DWM_HOOK_FALD_REFUSAL_BUILD_FAILED;
        return FaldBuildStepResult::Failed;
    }
}

// Hand the frame part (BuildFrame) and what belongs to the monitor rather than to a panel file — its settle / content
// events, its cost counters — from `from` to `to`, leaving `from` without them. Everything NOT moved here is the panel
// part, and a live swap builds it fresh: a field added to FaldMonitor is reset by a swap unless it is listed here.
static void MoveFramePart(FaldMonitor* to, FaldMonitor* from) {
    to->interTex = from->interTex; to->interRTV = from->interRTV; to->interSRV = from->interSRV;
    to->cleanTex = from->cleanTex; to->cleanSRV = from->cleanSRV;
    from->interTex = nullptr; from->interRTV = nullptr; from->interSRV = nullptr;
    from->cleanTex = nullptr; from->cleanSRV = nullptr;
    to->fast.interFailed = from->fast.interFailed; from->fast.interFailed = false;   // (the intermediate's latch goes with it)
    to->primed = from->primed;
    to->cover = std::move(from->cover); from->cover.clear();
    to->coverCols = from->coverCols; to->coverRows = from->coverRows; to->coverLeft = from->coverLeft;
    to->offPresents = from->offPresents;
    to->settleEvt = from->settleEvt; to->contentEvt = from->contentEvt; to->evtOpenTick = from->evtOpenTick;
    from->settleEvt = NULL; from->contentEvt = NULL;
    to->framesRun = from->framesRun; to->lastRunUs = from->lastRunUs;
    to->gpuSumUs = from->gpuSumUs; to->gpuStarSumUs = from->gpuStarSumUs; to->gpuMaxUs = from->gpuMaxUs;
    to->gpuCoreSumUs = from->gpuCoreSumUs;
    to->gpuSamples = from->gpuSamples;
    to->coreGov = from->coreGov;                          // the core governor too (its cost is the frame's, not the file's)
    to->coreGovWrittenGen = from->coreGovWrittenGen; to->coreGovWriteRuns = from->coreGovWriteRuns;
    to->coreGovLoggedGen = from->coreGovLoggedGen; to->heldRuns = from->heldRuns;
    to->coreTiming = from->coreTiming;
    from->coreTiming = FaldCoreTiming{};
}

// Live panel-file swap of a RUNNING entry (a delivery replaced its slot's file). The new panel part is built into a
// scratch entry that borrows m's frame part, so the flat-response pass binds exactly what a fresh build binds; m keeps
// its old panel part meanwhile. Built: the old panel part is released and the scratch's contents become m (same object:
// nothing that points at m — the GPU timing ring — goes stale). Not built (logged inside): the frame part goes back
// and m runs on as it was, on the previous file. Either way this happens between two presents of the monitor: the
// present that calls it runs on one file from its first pass to its last.
// What a swap resets: the panel tables + fields + flat response (new kernels), the LED-lag state (the drive maps and
// clocks it filters were computed under the old file's model: the first run after a swap starts from this frame's
// drive, as a first run after a build does), the starfield textures (rebuilt on demand for the new lattice). What it
// keeps: the clean source and its priming (they hold the composed frame, which no panel file touches), the events,
// the live settings, the cost counters.
// The scratch entry's contents become `to`'s, and `from` is left an EMPTY entry: default-constructed, so it owns no COM
// object, no event handle, no core, no memory — deleting it can release nothing `to` now owns, whatever destructor
// FaldMonitor or one of its members may ever be given (a plain `*to = std::move(*from)` leaves `from` holding copies of
// every raw pointer). `to` must own nothing when called (ReleaseMonitor'd, its frame part moved out).
static void TransferEntry(FaldMonitor* to, FaldMonitor* from) {
    *to = std::move(*from);
    *from = FaldMonitor();   // every raw pointer and handle back to null, every container empty
}

static bool SwapPanel(FaldMonitor* m, const FaldPanelParams& params, uint32_t seq) {
    FaldMonitor* n = new (std::nothrow) FaldMonitor();
    if (!n) return false;
    n->left = m->left; n->top = m->top; n->isHdr = m->isHdr;
    n->width = m->width; n->height = m->height; n->format = m->format;
    n->debugMode = m->debugMode; n->pedMode = m->pedMode; n->starWanted = m->starWanted;
    n->tuning = m->tuning; n->tempSettings = m->tempSettings; n->refreshMs = m->refreshMs;
    n->coreModeWanted = m->coreModeWanted;
    n->exemptMonW = m->exemptMonW; n->exemptMonH = m->exemptMonH;
    const bool sameConvGeom = params.cols == m->params.cols && params.rows == m->params.rows && params.sub == m->params.sub
                           && params.reachTrueC == m->params.reachTrueC && params.reachTrueR == m->params.reachTrueR
                           && params.reachEstC == m->params.reachEstC && params.reachEstR == m->params.reachEstR;
    n->fast.convHint = sameConvGeom ? m->fast.convHint : 0u;   // keep host hint only if the conv geometry matches
    bool built = false, moved = false;
    try {
        n->params = std::move(m->spareParams);      // this entry's spare memory ...
        n->params = params;                         // ... reused by the copy when large enough
        n->starFailed = false;
        MoveFramePart(n, m);
        moved = true;
        built = PanelFits(n) && BuildTables(n);   // (binds nothing unless it succeeds: the flat pass is its last step)
    } catch (...) {   // bad_alloc copying the tables: nothing of this file may escape into DWM's present
        log_to_file("FALD: live panel swap ran out of memory");
        built = false;
    }
    if (!built) {
        if (moved) MoveFramePart(m, n);
        ReleaseMonitor(n);     // the half-built panel part (no frame part, no events)
        m->spareParams = std::move(n->params);
        *n = FaldMonitor();    // (owns nothing now; emptied all the same, as TransferEntry leaves its source)
        delete n;
        return false;
    }
    n->panelSeq = seq;
    FaldPanelParams old = std::move(m->params);
    ReleaseMonitor(m);         // the old panel part (m holds no frame part now)
    TransferEntry(m, n);       // m: the new panel part + its own frame part, events and counters back; n: empty
    delete n;
    m->spareParams = std::move(old);
    FaldRefusalUpdate(m->left, m->top, m->isHdr, FALD_REFUSAL_KEEP, false, true);   // fresh build: reset twinDrops
    return true;
}

static FaldMonitor* FindMonitorEntry(int left, int top, bool isHdr, int* index) {
    const int n = MonitorCount();
    for (int i = 0; i < n; i++) {
        FaldMonitor* e = MonitorAt(i);
        if (e && e->left == left && e->top == top && e->isHdr == isHdr) { if (index) *index = i; return e; }
    }
    if (index) *index = -1;
    return nullptr;
}

// A claim on entry `index` for the scope (g_panelsLock held): refused (owned() false) while a present borrows it.
struct EntryClaim {
    int index;
    bool ok;
    explicit EntryClaim(int i) : index(i), ok(i >= 0 && g_entryGate[i].TryBeginRebuild()) {}
    ~EntryClaim() { if (ok) g_entryGate[index].EndRebuild(); }
    bool owned() const { return ok; }
};

// Borrow entry `i` (found as `e`) for this present: false when it is claimed, in use by another concurrent present,
// or no longer the entry at `i`.
static FaldMonitor* BorrowEntry(int i, FaldMonitor* e) {
    if (i < 0 || !e || !g_entryGate[i].TryBorrow()) return nullptr;
    if (MonitorAt(i) != e) { g_entryGate[i].Return(); return nullptr; }   // released between the lookup and the borrow
    if (g_entryInUse[i].exchange(true, std::memory_order_acq_rel)) {
        // Copy key fields BEFORE Return(): once the borrow is returned, FaldReleaseAll could reclaim `e`.
        const int eLeft = e->left, eTop = e->top;
        const bool eHdr = e->isHdr;
        g_entryGate[i].Return();
        // another present thread is currently using this FaldMonitor (mutable per-frame vectors): a twin context's
        // present on the same position, dropped for this present — counted for the host (FaldReportRefusal)
        FaldRefusalUpdate(eLeft, eTop, eHdr, FALD_REFUSAL_KEEP, true);
        return nullptr;
    }
    return e;
}

// BorrowEntry for this present's passes, never over a stale mark that is still to apply: ApplyPendingStale puts a mark
// back when another present holds the entry, and that present may return it before this one gets here. The clean copy
// then misses rects the mark stands for. Looked at again once the entry is ours: FaldMarkAllStale and a FaldMarkStale
// that did not get g_panelsLock mark from other threads at any time. nullptr = this present stays off; the next one of
// the position applies the mark first.
static FaldMonitor* BorrowFreshEntry(int i, FaldMonitor* e) {
    if (i < 0 || g_stalePending[i].load()) return nullptr;
    FaldMonitor* b = BorrowEntry(i, e);
    if (b && g_stalePending[i].load()) {
        g_entryInUse[i].store(false, std::memory_order_release);
        g_entryGate[i].Return();
        return nullptr;
    }
    return b;
}

void FaldReturn(FaldMonitor* m) {
    if (!m) return;
    for (int i = 0, n = MonitorCount(); i < n; i++)
        if (MonitorAt(i) == m) {
            g_entryInUse[i].store(false, std::memory_order_release);
            g_entryGate[i].Return();
            return;
        }
    // not in the list any more: FaldReleaseAll left it allocated (it was borrowed) and nothing will count it again
}

// A panel file for (left, top, isHdr) changed in the table (g_panelsLock held): its entry, if any, owes a swap.
static void NoteSlotChanged(int left, int top, bool isHdr) {
    int i = -1;
    if (FindMonitorEntry(left, top, isHdr, &i)) { g_entryKicks[i].store(0); g_entryNeedsSwap[i].store(true); }
}

static void SignalBuildStepWake(FaldMonitor* m) {
    // Signal this monitor's settle event so FaldSettleKickThread wakes DWM on the very next refresh (~8-16 ms)
    // without waiting for the 1 Hz prime throttle or flashing a full-screen recompose window.
    if (m) {
        if (!m->settleEvt && (m->evtOpenTick++ % 16u) == 0u) {
            wchar_t name[96];
            swprintf_s(name, DWM_HOOK_FALD_SETTLE_EVENT_FMT, m->left, m->top);
            m->settleEvt = OpenHostEvent(name);
        }
        if (m->settleEvt && SetEvent(m->settleEvt)) return;
    }
    HookRequestFullRecompose();
}

void FaldRequestInitStepWake(int left, int top) {
    wchar_t name[96];
    swprintf_s(name, DWM_HOOK_FALD_SETTLE_EVENT_FMT, left, top);
    HANDLE h = OpenHostEvent(name);
    if (h) {
        SetEvent(h);
        CloseHandle(h);
        return;
    }
    HookRequestFullRecompose();
}

static FaldMonitor* FaldAcquireImpl(int left, int top, bool isHdr, unsigned int width, unsigned int height,
                                    DXGI_FORMAT format, unsigned int stepBudgetUs, bool* outInProgress) {
    if (outInProgress) *outInProgress = false;
    if (!FaldShadersReady() || width == 0 || height == 0) return nullptr;

    FaldPanelLockGuard lock(g_panelsLock);
    if (!lock.owned()) {
        // Another present thread is in the table (a delivery, a build): this present BORROWS the entry as it is, if it
        // can — a swap it owes waits for a later present (asked for). It stays off once more (the caller marks it stale
        // again; nothing of the layer was on screen for it) when it is claimed by a rebuild, not running, or has a
        // stale mark still to apply.
        int i = -1;
        FaldMonitor* found = FindMonitorEntry(left, top, isHdr, &i);   // (sets i: a statement of its own)
        FaldMonitor* e = BorrowEntry(i, found);
        if (!e) return nullptr;
        if (g_stalePending[i].load() || !e->valid || e->width != width || e->height != height || e->format != format) {
            g_entryInUse[i].store(false, std::memory_order_release);
            g_entryGate[i].Return();
            return nullptr;
        }
        RequestDeferredSwap(i);
        return e;
    }
    ApplyPendingStale(left, top);
    int mIndex = -1;
    FaldMonitor* m = FindMonitorEntry(left, top, isHdr, &mIndex);
    // The same position's entry for the OTHER mode never sees this mode's presents: its copy and LED-lag state are
    // void, and holding its two full-size frame textures across an HDR <-> SDR switch only costs VRAM. Free it
    // (including any partially built stepped entry); a switch back rebuilds it fresh.
    for (int i = 0, n = MonitorCount(); i < n; i++) {
        FaldMonitor* e = MonitorAt(i);
        if (e && e != m && e->left == left && e->top == top && e->isHdr != isHdr && (e->valid || e->buildStage != 0)) {
            EntryClaim claim(i);
            if (!claim.owned()) continue;   // in use (a context of the other mode still presenting): a later present
            ReleaseMonitor(e);
            CoverReset(e);
        }
    }
    const int slot = g_panels.IndexOf(left, top, isHdr);
    const FaldPanelSlot* pf = slot >= 0 ? &g_panels.At(slot) : nullptr;
    FaldLayerBuildState state;   // shared/fald_panel_live.h FaldLayerDecide: the latch rules, unit-tested
    if (m) {
        state.valid = m->valid; state.failed = m->failed;
        state.panelSeq = m->panelSeq; state.failedSeq = m->failedSeq; state.refusedSeq = m->refusedSeq;
    }
    const bool sameFrame = m && m->width == width && m->height == height && m->format == format;
    switch (FaldLayerDecide(state, sameFrame, pf)) {
    case FaldLayerAction::Run:
        g_entryNeedsSwap[mIndex].store(false);   // built from the slot's file (or a failed swap of it: not retried)
        return BorrowFreshEntry(mIndex, m);
    case FaldLayerAction::Off:
        // If a stepped build was halfway through when the layer turned off / file was removed, release its partial VRAM now.
        if (m && m->buildStage != 0) {
            EntryClaim claim(mIndex);
            if (claim.owned()) { ReleaseMonitor(m); CoverReset(m); }
        }
        // No file for it (none staged / delivered, or the last one was refused: BAD_FILE), or a latched failure on the
        // slot's file (its reason was reported when it failed; KEEP republishes it if the section was busy then).
        if (!pf || !pf->present) FaldRefusalUpdate(left, top, isHdr, NoFileRefusal(left, top, isHdr));
        else FaldRefusalUpdate(left, top, isHdr, FALD_REFUSAL_KEEP);
        return nullptr;
    case FaldLayerAction::Build: break;   // below
    case FaldLayerAction::Swap: {
            // A file delivered live since this entry was built (dwm_hook_config.h DwmHookFaldPanelBlob): swap its panel
            // part now, before any pass of this present. A failed swap is not retried for the same file. Another
            // present still using the entry (a twin context on another thread) defers it: this one runs the entry as it
            // is, and a later present — asked for — swaps.
            g_entryNeedsSwap[mIndex].store(true);
            EntryClaim claim(mIndex);
            if (!claim.owned()) {
                RequestDeferredSwap(mIndex);
                return BorrowFreshEntry(mIndex, m);
            }
            LARGE_INTEGER t0, t1, f;
            QueryPerformanceCounter(&t0);
            if (SwapPanel(m, pf->params, pf->seq)) {
                QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
                LogF("FALD: pos(%d,%d) %s switched to the panel file delivered live (gen %u) between two presents "
                     "(clean source kept %s, LED-lag state reset), build %.0f us",
                     left, top, isHdr ? "HDR" : "SDR(ACM)", pf->gen, m->primed ? "primed" : "priming",
                     f.QuadPart > 0 ? (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)f.QuadPart : 0.0);
                AckSlot(slot, DWM_HOOK_FALD_PANEL_ACK_APPLIED);
                g_panels.Commit(left, top, isHdr);
            } else {
                const uint32_t failedGen = pf->gen;
                m->refusedSeq = pf->seq;
                AckSlot(slot, DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED);   // (before the revert: the slot still names it)
                // The slot goes back to the file this entry runs (the last one built), so nothing later — a resize, a
                // mode switch, a release after 600 presents off — rebuilds the file that just failed.
                uint32_t seq = 0;
                if (g_panels.RevertBuild(left, top, isHdr, &seq)) m->panelSeq = seq;
                LogF("FALD: pos(%d,%d) %s could not build the panel file delivered live (gen %u) - the layer stays on "
                     "the previous file", left, top, isHdr ? "HDR" : "SDR(ACM)", failedGen);
            }
            g_entryNeedsSwap[mIndex].store(false);
            RefreshAnyPanelPresent();
        }
        return BorrowFreshEntry(mIndex, m);   // (the claim has ended: the destructor ran with the block)
    }
    // Build: first sight, a resize, released (layer off for a while, or a mode switch), or failed on a file since
    // replaced. FaldLayerDecide returns Build only with a file in the slot. The entry is claimed for the build (a new one
    // before anyone can see it); the claim ends with the block, and only then is the entry borrowed for this present.
    {
        bool claimedNew = false;
        if (!m) {
            const int n = MonitorCount();
            if (n >= FALD_MAX_PANEL_FILES || g_faldReleasing.load()) return nullptr;
            m = new (std::nothrow) FaldMonitor();
            if (!m) return nullptr;
            m->left = left; m->top = top; m->isHdr = isHdr;
            m->tuning = DefaultTuning();
            // Claimed, then published (pointer first, count last): a concurrent reader either does not see the slot or
            // sees a complete, claimed entry. The count moves only from what it was: a FaldReleaseAll on its timeout
            // path that zeroed it meanwhile makes this append undo itself (nothing leaks, the count stays 0).
            g_entryGate[n].ClaimNew();
            g_stalePending[n].store(false); g_entryNeedsSwap[n].store(false); g_entryKicks[n].store(0);
            g_entryInUse[n].store(false, std::memory_order_release);
            g_monitors[n].store(m);
            int expected = n;
            if (!g_numMonitors.compare_exchange_strong(expected, n + 1)) {
                g_monitors[n].store(nullptr);
                g_entryGate[n].EndRebuild();
                delete m;
                return nullptr;
            }
            mIndex = n;
            claimedNew = true;
        }
        // A build of an existing entry claims it like a swap: one still in use (a twin context on another thread, at its
        // old size) is rebuilt by a later present — asked for.
        EntryClaim claim(claimedNew ? -1 : mIndex);
        struct NewClaim { int i; ~NewClaim() { if (i >= 0) g_entryGate[i].EndRebuild(); } } newClaim{ claimedNew ? mIndex : -1 };
        if (!claimedNew && !claim.owned()) {
            g_entryNeedsSwap[mIndex].store(true);
            RequestDeferredSwap(mIndex);
            return nullptr;
        }
        // A resize (or the first sight of this monitor) rebuilds and clears the latch: the lattice may
        // fit the new frame even though it did not fit the old one. If dimensions/format changed mid-stepped-build,
        // reset buildStage so BuildMonitorStep starts fresh for the new size.
        if (m->buildStage != 0 && (m->width != width || m->height != height || m->format != format))
            ReleaseMonitor(m);
        m->width = width; m->height = height; m->format = format;
        m->failed = false;
        m->refusedSeq = 0;
        uint32_t buildRefusal = DWM_HOOK_FALD_REFUSAL_BUILD_FAILED;
        const FaldBuildStepResult stepRes = BuildMonitorStep(m, pf->params, pf->seq, stepBudgetUs, &buildRefusal);
        if (stepRes == FaldBuildStepResult::InProgress) {
            // Still building across presents: stay cleanly off this present and wake this monitor via its settle event
            // so a static desktop completes all 5 stages within a few refreshes (never waiting on the 1 Hz prime throttle).
            if (outInProgress) *outInProgress = true;
            SignalBuildStepWake(m);
            return nullptr;
        }
        if (stepRes == FaldBuildStepResult::Failed) {
            FaldRefusalUpdate(left, top, isHdr, buildRefusal);
            ReleaseMonitor(m);
            m->failed = true;     // logged once inside BuildMonitor; no per-frame retry inside DWM
            m->failedSeq = pf->seq;
            AckSlot(slot, DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED);
            // A delivered file goes back to the one it replaced (its seq moves on, so the next present builds that one,
            // once); a staged file has nothing to go back to and stays latched off, as before.
            g_panels.RevertBuild(left, top, isHdr, nullptr);
            g_entryNeedsSwap[mIndex].store(false);
            RefreshAnyPanelPresent();
            return nullptr;
        }
        m->panelSeq = pf->seq;
        AckSlot(slot, DWM_HOOK_FALD_PANEL_ACK_APPLIED);
        g_panels.Commit(left, top, isHdr);
        g_entryNeedsSwap[mIndex].store(false);
        // built: no refusal from here (published by the first run's governor write), the twin-drop count restarts
        FaldRefusalUpdate(left, top, isHdr, DWM_HOOK_FALD_REFUSAL_NONE, false, true, 0);
    }
    return BorrowFreshEntry(mIndex, m);
}

FaldMonitor* FaldAcquire(int left, int top, bool isHdr, unsigned int width, unsigned int height,
                         DXGI_FORMAT format) {
    return FaldAcquireImpl(left, top, isHdr, width, height, format, 0u, nullptr);
}

FaldMonitor* FaldAcquireStepped(int left, int top, bool isHdr, unsigned int width, unsigned int height,
                                DXGI_FORMAT format, unsigned int stepBudgetUs, bool* outInProgress) {
    return FaldAcquireImpl(left, top, isHdr, width, height, format, stepBudgetUs, outInProgress);
}

// The full-size intermediate, made on the first present that has a pass before the layer (a LUT / tone map / preview):
// without one the layer reads the clean source and the intermediate is never made (one full-size target per monitor
// less). A failure is logged once and latched until the frame part is rebuilt (no per-present retry inside DWM).
static bool EnsureIntermediate(FaldMonitor* m) {
    if (m->interTex && m->interRTV && m->interSRV) return true;
    if (m->fast.interFailed || !m->valid || !g_dev || m->width == 0 || m->height == 0) return false;
    FaldSafeRelease(m->interSRV); FaldSafeRelease(m->interRTV); FaldSafeRelease(m->interTex);
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = m->width; d.Height = m->height; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = m->format; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;   // back-buffer format: the pass writes it unchanged
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &m->interTex)) ||
        FAILED(g_dev->CreateRenderTargetView(m->interTex, nullptr, &m->interRTV)) ||
        FAILED(g_dev->CreateShaderResourceView(m->interTex, nullptr, &m->interSRV))) {
        FaldSafeRelease(m->interSRV); FaldSafeRelease(m->interRTV); FaldSafeRelease(m->interTex);
        m->fast.interFailed = true;
        LogF("FALD: pos(%d,%d) %s intermediate render target creation failed - the layer is off while a LUT / tone map runs",
             m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)");
        return false;
    }
    // (a new intermediate holds no frame: the next run must not take the partial path over it. In the hook that run's
    // LUT pass key differs from the last run's anyway — the clean-source runs carry the no-pass key — so this changes
    // no decision there; fieldsStand is left alone: a held run reads the intermediate the pass just drew in full.)
    m->stateComplete = false;
    return true;
}

ID3D11RenderTargetView* FaldIntermediateRTV(FaldMonitor* m) { return (m && EnsureIntermediate(m)) ? m->interRTV : nullptr; }
ID3D11Texture2D* FaldIntermediateTexture(FaldMonitor* m) { return (m && EnsureIntermediate(m)) ? m->interTex : nullptr; }
ID3D11Texture2D* FaldCleanTexture(FaldMonitor* m) { return m ? m->cleanTex : nullptr; }
ID3D11ShaderResourceView* FaldCleanSRV(FaldMonitor* m) { return m ? m->cleanSRV : nullptr; }

// The clean copy went stale (created, or a present of this monitor the layer did not see): every tile owes a refresh.
static void CoverReset(FaldMonitor* m) {
    m->primed = false;
    m->stateComplete = false; m->fieldsStand = false;   // (the change-driven path: the intermediate / the maps stand for no frame the next run sees)
    m->fast.heldRects.clear(); m->fast.heldFullRequired = false;   // (they mean something only while stateComplete holds)
    if (!m->cover.empty()) std::fill(m->cover.begin(), m->cover.end(), (uint8_t)0);
    m->coverLeft = m->coverCols * m->coverRows;
}

// Ask the host for one full-screen recomposition (DWM_HOOK_FALD_PRIME_EVENT): a monitor is waiting for a clean copy
// (this layer's, or the dynamic-peak source in hook_render.cpp). At most once a second across all callers; the event is
// opened lazily. False = not signalled (throttled, or the host has no event yet): ask again on a later present.
bool HookRequestFullRecompose() {
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    long long prev = g_primeLastQpc.load(std::memory_order_relaxed);
    if (prev != 0 && f.QuadPart > 0 && (now.QuadPart - prev) < f.QuadPart) return false;
    if (!g_primeLastQpc.compare_exchange_strong(prev, now.QuadPart, std::memory_order_acq_rel)) return false;
    if (!TryAcquireSRWLockExclusive(&g_primeEvtLock)) return false;
    if (!g_primeEvent) g_primeEvent = OpenHostEvent(DWM_HOOK_FALD_PRIME_EVENT);
    const bool ok = g_primeEvent && SetEvent(g_primeEvent);
    ReleaseSRWLockExclusive(&g_primeEvtLock);
    return ok;
}

static void RequestPrime() { HookRequestFullRecompose(); }

static bool FaldUpdateCleanImpl(FaldMonitor* m, ID3D11Texture2D* backBuffer, const RECT* rects, int numRects,
                                int debandMargin) {
    if (!m || !m->valid || !m->cleanTex || !backBuffer || !g_ctx) return false;
    m->offPresents = 0;
    const LONG w = (LONG)m->width, h = (LONG)m->height;
    const LONG dm = debandMargin > 0 ? (LONG)debandMargin : 0;
    const LONG T = (LONG)HOOK_FALD_COVER_TILE;
    m->rects.clear();
    m->changeRects.clear();
    m->planPartial = false;
    PassScope cleanScope(FALD_HP_CLEAN_COPY);
    for (int i = 0; i < numRects; i++) {
        const LONG l = rects[i].left > 0 ? rects[i].left : 0;
        const LONG t = rects[i].top > 0 ? rects[i].top : 0;
        const LONG r = rects[i].right < w ? rects[i].right : w;
        const LONG b = rects[i].bottom < h ? rects[i].bottom : h;
        if (r <= l || b <= t) continue;
        // the change-driven path: the zones + the pixel pass over them. With the deband pass on, the pixels up to
        // `debandMargin` outside a rect change too (its taps reach into the rect; the LUT pass draws the same ring into
        // the intermediate): these two lists are the rects widened by it. The copy and the priming below are not: the
        // back buffer outside the rects holds the previous frame's finished output.
        const LONG cl = l > dm ? l - dm : 0, ct = t > dm ? t - dm : 0;
        const LONG cr = r < w - dm ? r + dm : w, cb = b < h - dm ? b + dm : h;
        { RECT c = { cl, ct, cr, cb }; m->rects.push_back(c); }
        { FaldChangeRect x = { (int)cl, (int)ct, (int)cr, (int)cb }; m->changeRects.push_back(x); }
        D3D11_BOX box = { (UINT)l, (UINT)t, 0, (UINT)r, (UINT)b, 1 };
        g_ctx->CopySubresourceRegion(m->cleanTex, 0, (UINT)l, (UINT)t, 0, backBuffer, 0, &box);
        if (m->primed || m->coverLeft == 0) continue;
        // tiles this rect covers COMPLETELY (a tile clipped by the frame edge counts up to the edge)
        const LONG tx0 = (l + T - 1) / T, ty0 = (t + T - 1) / T;
        const LONG tx1 = (r == w) ? (LONG)m->coverCols : r / T;
        const LONG ty1 = (b == h) ? (LONG)m->coverRows : b / T;
        for (LONG ty = ty0; ty < ty1; ty++)
            for (LONG tx = tx0; tx < tx1; tx++) {
                uint8_t& c = m->cover[(size_t)ty * m->coverCols + (size_t)tx];
                if (!c) { c = 1; m->coverLeft--; }
            }
    }
    if (!m->primed && m->coverLeft == 0) {
        m->primed = true;
        LogF("FALD: pos(%d,%d) %s clean source primed (every pixel refreshed since it went stale)",
             m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)");
    }
    // the zones this present's rects touch (shared/fald_change.h; a long list = the full path)
    {
        // (no heap per present: the rect list, the zone list and the marks keep their capacity — shared/fald_change.h)
        const FaldPanelParams& p = m->params;
        // + the rects of the held runs since the last run that was not held (FaldRun: they drew those rects with the
        // standing fields, which were made from the frame before them): the zones they touched are re-swept too. Appended
        // to this present's list for the call and taken off after (the capacity covers both: BuildTables).
        // + the zones around them, while the starfield runs: its S0 probe reads up to 2 x span px beyond a zone
        // (fald_change.h inflatePx). Only the zone list grows: the pixel pass keeps the present's own rects (m->rects).
        // starWanted / tuning are this present's (FaldSetLiveSettings ran); ResolveFeatures comes later, so starOn is the
        // previous run's: on either's word the list is grown (another starfield state or areaHi than that run's = a full run).
        const size_t own = m->changeRects.size();
        for (const FaldChangeRect& r : m->fast.heldRects) m->changeRects.push_back(r);
        const unsigned int inflatePx = (m->starWanted || m->starOn) ? 2u * FaldStarSpan(m->tuning.starAreaHi) : 0u;
        m->touchedOk = FaldTouchedZones(m->changeRects.data(), (int)m->changeRects.size(), p.originX, p.originY, p.latW, p.latH,
                                        p.cols, p.rows, FaldChangeMaxZones(p.cols * p.rows), m->touched, &m->touchedSeen, inflatePx);
        m->changeRects.resize(own);
        if (m->fast.heldFullRequired) m->touchedOk = false;   // more held rects than kept: the next run that is not held is full
    }
    if (!m->primed) {
        FaldTemporalIdle(m);   // the layer does not run this present (src FaldLayerIdle)
        RequestPrime();        // the host recomposes the screen; nothing else would on a static desktop
    }
    return m->primed;
}

bool FaldUpdateClean(FaldMonitor* m, ID3D11Texture2D* backBuffer, const RECT* rects, int numRects, int debandMargin) {
    try {
        return FaldUpdateCleanImpl(m, backBuffer, rects, numRects, debandMargin);
    } catch (...) {
        LOG_ONLY_ONCE("FALD: exception in FaldUpdateClean — skipping layer for this present")
        if (m) CoverReset(m);
        return false;
    }
}

// The layer did not run for this present of the monitor: its copy misses this present's rects, the LED-lag state is
// void (src FaldLayerIdle). After HOOK_FALD_RELEASE_AFTER such presents in a row the entry gives its GPU memory back
// (two full-size frame textures + fields); the next FaldAcquire rebuilds it.
static void MarkEntryStale(FaldMonitor* e) {
    CoverReset(e);
    FaldTemporalIdle(e);
    if ((e->valid || e->buildStage != 0) && ++e->offPresents > HOOK_FALD_RELEASE_AFTER) {
        ReleaseMonitor(e);   // valid = false, buildStage = 0, failed stays false: rebuilt on demand
        e->offPresents = 0;
        LogF("FALD: pos(%d,%d) %s layer off for a while - GPU memory released", e->left, e->top, e->isHdr ? "HDR" : "SDR(ACM)");
    }
}

// Stale marks kept per entry (g_monitors index): from FaldMarkAllStale (always), and from FaldMarkStale while another
// present thread held g_panelsLock. Applied only by a present of the entry's OWN position — FaldAcquire / FaldMarkStale,
// on the thread that uses the entry — so no thread ever changes (or, after 600 marks, releases) another monitor's entry
// while that monitor's thread is using it outside the lock (FaldUpdateClean / FaldRun).
// Each mark claims the entry first: one a present is using (a twin context of the same position on another thread,
// or a provisional 25H2 context resolved onto the other twin's position) keeps its mark pending for a later present.
static void MarkEntryStaleClaimed(int i, FaldMonitor* e) {   // g_panelsLock held
    EntryClaim claim(i);
    if (!claim.owned()) { g_stalePending[i].store(true); return; }
    MarkEntryStale(e);
}

static void ApplyPendingStale(int left, int top) {   // g_panelsLock held
    for (int i = 0, n = MonitorCount(); i < n; i++) {
        FaldMonitor* e = MonitorAt(i);
        if (!e || e->left != left || e->top != top) continue;
        if (g_stalePending[i].exchange(false)) MarkEntryStaleClaimed(i, e);
    }
}

void FaldMarkStale(int left, int top) {
    FaldPanelLockGuard lock(g_panelsLock);
    if (lock.owned()) ApplyPendingStale(left, top);
    for (int i = 0, n = MonitorCount(); i < n; i++) {
        FaldMonitor* e = MonitorAt(i);
        if (!e || e->left != left || e->top != top) continue;
        if (lock.owned()) MarkEntryStaleClaimed(i, e);
        else g_stalePending[i].store(true);   // never wait in the present: applied before the entry is used again
    }
}

// A present whose monitor could not be resolved (the conservative fallback): every entry's copy may have missed its
// rects. Only MARKED here — this thread is not the entries' own, and an entry is used lock-free by its own thread —
// and applied by each position's own next present (ApplyPendingStale). An entry whose monitor never presents again
// keeps its GPU memory from these marks (as an entry of a resolved context that stops presenting always did).
void FaldMarkAllStale() {
    for (int i = 0, n = MonitorCount(); i < n; i++)
        if (MonitorAt(i)) g_stalePending[i].store(true);
}

void FaldSetLiveSettings(FaldMonitor* m, unsigned int debugMode, int pedMode, bool star,
                         const DwmHookFaldTuning* tuning, unsigned int monW, unsigned int monH, bool coreForce,
                         unsigned int coreMode, unsigned int convHint) {
    if (!m) return;
    // The host's cached conv variant for this display (faldFlags bits 20-23: variant + 1, 0 = none): a tuner still timing
    // the variants takes it instead (the variants' outputs are byte-identical: only the speed differs). Read by
    // StartConvTune at a (re)build; here it ends a tuning that started before the hint arrived. The test seams decide
    // first, as for the cache (0 = the policy only, 1 = tune even when cached).
    const unsigned int prevHint = m->fast.convHint;
    m->fast.convHint = (convHint >= 1u && convHint <= FALD_CONV_TUNE_VARIANTS) ? convHint : 0u;
    const bool fromHostCache = m->convTune.GetState() == FaldConvTuner::State::Cached && m->convTuneStored && m->fast.convHint != prevHint;
    if (m->fast.convHint != 0u && g_faldConvTuneOverride < 0 && m->valid && (m->convTune.Active() || fromHostCache)) {
        const unsigned int v = m->fast.convHint - 1u;
        if (SelectConvVariant(m, v)) {
            FaldConvTuneRecord rec;
            rec.variant = v;                   // (the key is not read by UseCached: left empty, no heap in the present)
            for (unsigned int k = 0; k < FALD_CONV_TUNE_VARIANTS; k++) rec.us[k] = 0.0;
            m->convTune.UseCached(rec);
            m->convTuneStored = true;          // (the host's record: nothing to store)
            ReleaseConvTuneScratch(m);
            LogF("FALD: pos(%d,%d) %s conv variant S=%u from the host's cache (%s)", m->left, m->top,
                 m->isHdr ? "HDR" : "SDR(ACM)", FaldConvSoOf(v), fromHostCache ? "hint updated" : "auto-tune ended");
        }
    }
    m->debugMode = debugMode;
    m->exemptMonW = monW;
    m->exemptMonH = monH;
    m->pedMode = pedMode ? 1u : 0u;
    m->starWanted = star;
    m->coreForce = coreForce;
    m->coreModeWanted = FaldCoreModeKnown(coreMode) ? coreMode : FALD_CORE_MODE_C;   // the always-on core's mode (an unknown one runs as C)
    m->tuning = tuning ? SanitizeTuning(*tuning) : DefaultTuning();
    // LED lag: from the tail (none = off; a mode this build does not run, e.g. the removed 1 / 2 from an older host = off)
    FaldTemporalSettings ts;
    if (tuning) {
        const DwmHookFaldTuning& t = *tuning;
        ts.mode = FaldTemporalModeOf(t.tempMode);
        ts.clockClosure = FaldPanelClockClosure(t.tempClockClosure);
        ts.clockParity = FaldPanelClockParity(t.tempClockParity);
        m->refreshMs = (t.refreshMs == t.refreshMs && t.refreshMs > 1.0f && t.refreshMs < 1000.0f) ? t.refreshMs : 0.0f;
    }
    m->tempSettings = ts;
}

double FaldLastRunMicros(const FaldMonitor* m) { return m ? m->lastRunUs : 0.0; }

// ---------------------------------------------------------------------------------------------
// Passes — mirror of src/fald.cpp with the stateless core only
// ---------------------------------------------------------------------------------------------
// boostOn = false: the flat-lattice normalisation pass (a boost-free conv whatever the file says). view >= 0 replaces
// the debug view (word 24): the exempt draws (DrawExempt) write 0 there.
static_assert(FALD_CB_BYTES / 4u >= 88u, "FillCB writes words 0..87");
static void FillCB(FaldMonitor* m, uint32_t roundIdx, uint32_t blurDir = 0, bool boostOn = true, int view = -1) {
    // The words come from the one packer both hosts use (shared/fald_d3d.h FaldFillCBWords, on the stack) and are
    // compared with what the buffer holds (fast.cbShadow): an identical CB — most FillCBs of a run repeat the one
    // before — costs no Map. The GPU reads the same bytes either way.
    FaldCBParams in;
    in.params = &m->params;
    in.width = m->width; in.height = m->height;
    in.roundIdx = roundIdx; in.blurDir = blurDir; in.boostOn = boostOn; in.view = view;
    in.debugMode = m->debugMode; in.pedMode = m->pedMode; in.starOn = m->starOn;
    // Starfield words 52-65: the clamped settings, written even while the feature is off (the shader reads them only
    // when word 35 is set) — as the overlay does, so the two paths' CBs match.
    const DwmHookFaldTuning& t = m->tuning;
    in.star.even = t.starEven; in.star.targetGain = t.starTargetGain; in.star.capNits = t.starCapNits;
    in.star.strength = t.starStrength; in.star.areaLo = t.starAreaLo; in.star.areaHi = t.starAreaHi; in.star.peakHi = t.starPeakHi;
    in.star.nbLo = t.starNbLo; in.star.nbHi = t.starNbHi; in.star.reach = t.starReach; in.star.evenReach = t.starEvenReach;
    in.star.targetSigma = t.starTargetSigma; in.star.keepNits = t.starKeepNits;
    in.clkRunSeq = m->clkRunSeq; in.clkRestFlags = m->clkRestFlags;
    in.clkW[0] = m->clkW[0]; in.clkW[1] = m->clkW[1];
    for (int k = 0; k < 4; k++) in.clkFactor[k] = m->clkFactor[k];
    in.runMode = m->runMode;
    in.starFuse = m->starFuse; in.starRunSeq = m->starRunSeq;   // the fused star graph (words 85 / 86; the packer writes 0 while it is off)
    uint32_t words[FALD_CB_BYTES / 4u];
    FaldFillCBWords(in, words);
    FaldUploadCBIfChanged(g_ctx, m->cb, words, m->fast.cbShadow, m->fast.cbShadowValid);
}

// The run's source frame (t0): the intermediate — the composed frame through the caller's LUT / tone map / preview pass —
// or, when no such pass runs, the clean copy itself (FaldRun useCleanAsSource; the intermediate would only be a copy of
// it). Outside a run (the flat-response pass at a build, which reads no frame) whichever exists.
static ID3D11ShaderResourceView* SrcSRV(const FaldMonitor* m) {
    return (m->fast.srcIsClean || !m->interSRV) ? m->cleanSRV : m->interSRV;
}

// t0 is the run's source frame (SrcSRV): the composed, LUT/tonemapped frame the caller left in the intermediate, or the
// clean copy. Slots belonging to passes this path does not run stay null — binding the full range every time is
// what keeps a previous pass's view out.
static void BindCommon(FaldMonitor* m, bool compute) {
    ID3D11ShaderResourceView* srvs[FALD_SRV_SLOTS] = {
        SrcSRV(m), m->curveSRV, m->kTrueSRV, m->kEstSRV, nullptr, nullptr, nullptr,
        m->flatTrueSRV, m->flatEstSRV, nullptr, nullptr, nullptr,
        m->boostLutSRV, nullptr, nullptr,   // t12: null without a boost LUT
        m->starOn ? m->starPlanSRV : nullptr,          // t15: the starfield plan (Balance)
        nullptr, nullptr,                              // t16/t17: star passes only (RunStar)
        m->starOn ? m->starPlan2SRV : nullptr,         // t18: ln background, near, spk (Balance)
        nullptr                                        // t19: star pass S1 only (RunStar)
    };
    // The always-on core (shared/fald_core2.h): b3, its zone field (t41) and the cap of the ROUND the consumer reads —
    // CoreGain in the compute passes is the round-1 statistic's, which reads round 0's (t48); the pixel pass reads round
    // 1's. Off = b3 unbound (reads 0: CoreGain = identity). src/fald.cpp has the same.
    const unsigned int coreRound = compute ? 0u : 1u;
    ID3D11Buffer* coreCB = m->core2On ? FaldCore2CB(m->core2) : nullptr;
    ID3D11ShaderResourceView* coreZ = m->core2On ? FaldCore2ZoneSRV(m->core2) : nullptr;
    ID3D11ShaderResourceView* coreND = m->core2On ? FaldCore2NodeDSRV(m->core2, coreRound) : nullptr;
    if (compute) {
        g_ctx->CSSetConstantBuffers(0, 1, &m->cb);
        g_ctx->CSSetShaderResources(0, FALD_SRV_SLOTS, srvs);
        g_ctx->CSSetShaderResources(38, 1, &m->zoneListSRV);   // t38: the touched-zone list (the partial path's sweeps)
        g_ctx->CSSetSamplers(0, 1, &g_faldSampler);
        g_ctx->CSSetConstantBuffers(3, 1, &coreCB);
        g_ctx->CSSetShaderResources(41, 1, &coreZ);
        g_ctx->CSSetShaderResources(48, 1, &coreND);
    } else {
        g_ctx->PSSetConstantBuffers(0, 1, &m->cb);
        g_ctx->PSSetShaderResources(0, FALD_SRV_SLOTS, srvs);
        g_ctx->PSSetSamplers(0, 1, &g_faldSampler);
        g_ctx->PSSetConstantBuffers(3, 1, &coreCB);
        g_ctx->PSSetShaderResources(41, 1, &coreZ);
        g_ctx->PSSetShaderResources(48, 1, &coreND);
    }
}

static bool g_csStale = false;   // a light unbind (UnbindComputeLight) left SRVs / the shader / b3 bound (EnsureCsClean)

static void UnbindCompute() {
    ID3D11ShaderResourceView* nullSrv[FALD_SRV_SLOTS] = {};
    ID3D11UnorderedAccessView* nullUav[FALD_UAV_SLOTS] = {};
    g_ctx->CSSetShaderResources(0, FALD_SRV_SLOTS, nullSrv);
    g_ctx->CSSetShaderResources(40, FALD_CORE_SRV_SLOTS, nullSrv);   // the core's t40..t52 (BindCommon's t41 / t42 / t48, its kernels')
    g_ctx->CSSetUnorderedAccessViews(0, FALD_UAV_SLOTS, nullUav, nullptr);
    ID3D11Buffer* nullCB = nullptr;
    g_ctx->CSSetConstantBuffers(3, 1, &nullCB);
    g_ctx->CSSetShader(nullptr, nullptr, 0);
    g_csStale = false;
}

// Between two passes that both start with BindCommon only the UAVs need to go: BindCommon rebinds b0 / b3 / s0, the
// whole t0..t39 range, t38, t41 and t48, and every pass binds its own extra views inside that range and its shader —
// so the next pass starts from exactly the bindings it would have had after a full UnbindCompute, minus a few hundred
// null binds. The UAVs are cleared at once: a view the next pass reads must never still be bound for writing. Any
// pass that does NOT start with BindCommon (the starfield, the panel clock, the core's kernels, the pixel pass, the
// commit copies) first calls EnsureCsClean, which does the full unbind when a light one came before; FaldUnbindAll
// ends every run, every early return and the catch path as before.
static void UnbindComputeLight() {
    ID3D11UnorderedAccessView* nullUav[FALD_UAV_SLOTS] = {};
    g_ctx->CSSetUnorderedAccessViews(0, FALD_UAV_SLOTS, nullUav, nullptr);
    g_csStale = true;
}
static void EnsureCsClean() { if (g_csStale) UnbindCompute(); }

// t20..t22 off the compute stage. Called before EVERY bind of starGate / starPart / the core's node partials as a UAV: a
// view of one of them must never stand as an input meanwhile (the passes' own unbinds already see to it; this keeps the
// rule local to the bind, whatever pass ran before).
static void UnbindStarFuseViews() {
    ID3D11ShaderResourceView* nullSrv[3] = {};
    g_ctx->CSSetShaderResources(FALD_STAR_GATE_SLOT, 3, nullSrv);
}

// How a statistic sweep is dispatched (the change-driven path, shared/fald_change.h; src/fald.cpp has the same): the
// full lattice by the host, the touched zones by the host, or either by the decide pass's indirect arguments.
struct StatDispatch { bool partial; bool indirect; unsigned int slot, combine; };
static const StatDispatch kStatFull = { false, false, 0, 0 };
static const StatDispatch kStatPartial = { true, false, 0, 0 };

// d.slot FALD_ARGS_STAT0_STAR = round 0's BALANCED sweep of the fused star graph, over S3's zone list (RunStatStarList).
static void RunStat(FaldMonitor* m, uint32_t roundIdx, StatDispatch d = kStatFull) {
    const FaldPanelParams& p = m->params;
    if (d.partial && !d.indirect && m->touched.empty()) return;   // no touched zone: nothing to sweep (no zero-group dispatch)
    const bool starList = d.indirect && d.slot == (unsigned int)FALD_ARGS_STAT0_STAR;
    // 1 = list, 2 = full-lattice compare inside partial run, 0 = full, 3 = the star list of a full run (no compare)
    m->runMode = (m->runMode & ~0xFFu) | (d.partial ? 1u : (starList ? 3u : (d.indirect ? 2u : 0u)));
    FillCB(m, roundIdx);
    g_ctx->CSSetShader(g_statCS, nullptr, 0);
    BindCommon(m, true);
    if (m->starFuse != 0u) g_ctx->CSSetShaderResources(FALD_STAR_GATE_SLOT, 1, &m->starGateSRV);   // t20: what Balance can move
    if (starList) g_ctx->CSSetShaderResources(38, 1, &m->starListSRV);                             // t38: S3's list instead of the touched zones
    if (roundIdx == 1) {                                          // round 0's fields and smoothed (gain, ceiling B_est) (C15)
        ID3D11ShaderResourceView* fields[2] = { m->bTrue0SRV, m->bEst0SRV };
        g_ctx->CSSetShaderResources(5, 2, fields);
        g_ctx->CSSetShaderResources(FALD_FIELDS_SLOT, 1, &m->fields0SRV);   // t39: the same packed (SampleFields)
        ID3D11ShaderResourceView* gain0 = m->gainFused ? m->gain0SRV : m->gainBSRV;   // (the three-pass path leaves it in gainB)
        g_ctx->CSSetShaderResources(9, 1, &gain0);
    }
    ID3D11UnorderedAccessView* uavs[8] = { roundIdx ? m->driveUAV : m->drive0UAV, m->activeUAV[roundIdx & 1u],   // u1: null without a boost LUT
                                           m->zonePartUAV,                                // (the shader then never writes it)
                                           m->boostCountUAV, nullptr,                     // u3: the boost's counters (LUT only); u2: partials
                                           m->changeFlagsUAV, nullptr, nullptr };         // u5: the partial path's flags
    if (roundIdx == 0 && m->core2On)                 // the always-on core (fald_core2.h), round 0: the zones' P, M, lnG (u4) and,
        FaldCore2StatViews(m->core2, &uavs[4], &uavs[6], &uavs[7]);   // round 3, the node peaks (u6; slice partials u7) — compared on the partial path
    g_ctx->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
    PassScope scope(roundIdx ? (d.partial ? FALD_HP_STAT1 : FALD_HP_STAT1_FULL)
                             : ((d.partial || !d.indirect || starList) ? FALD_HP_STAT0 : FALD_HP_STAT0_FULL),
                    d.indirect ? (int)d.slot : -1);
    if (d.indirect) g_ctx->DispatchIndirect(m->argsLateBuf, d.slot);   // (the sweeps' arguments: the LATE buffer, fald_change.h)
    else if (d.partial) g_ctx->Dispatch((UINT)m->touched.size(), 1, m->zoneSlices);
    else g_ctx->Dispatch(p.cols, p.rows, m->zoneSlices);
    if (m->zoneSlices > 1) {                                                             // fold the slices, finish the zones
        g_ctx->CSSetShader(g_statCombineCS, nullptr, 0);
        if (d.indirect) g_ctx->DispatchIndirect(m->argsLateBuf, d.combine);
        else if (d.partial) g_ctx->Dispatch((UINT)m->touched.size(), 1, 1);
        else g_ctx->Dispatch(p.cols, p.rows, 1);
    }
    UnbindComputeLight();
}

// The fused star graph's round 0: the statistic of the BALANCED frame over the zones S3 listed (LATE arguments, zero groups
// when no zone pulls); every other zone's values are S0F's already. Partial = compared with the previous run's.
static void RunStatStarList(FaldMonitor* m, bool partial) {
    const StatDispatch star = { partial, true, FALD_ARGS_STAT0_STAR, FALD_ARGS_STAT0_STAR_COMBINE };
    RunStat(m, 0, star);
}

// The decide pass (fald_shader.h g_faldDecideSource), mirror of src/fald.cpp RunDecide: after S0 (which = 2), after round
// 0's sweep (0) and after round 1's (1). It writes the passes' arguments and, into the LATE buffer, the two statistic
// sweeps' and the pixel pass's; the passes behind it that compare what they write — S1 / S2, the core's Z2 and each
// round's last cap pass — re-order those themselves when their output moved (shared/fald_change.h). It finishes the round's boost from the persistent count on every path; on the
// partial path it also writes the indirect arguments of what follows from the change flags.
// partial: the run's path (the CB's runMode bit: the sweeps set it per dispatch — a full indirect sweep clears it — and
// the decide pass writes the arguments only on the partial path).
static void RunDecide(FaldMonitor* m, uint32_t which, bool partial) {
    m->runMode = (m->runMode & ~0xFFu) | (partial ? 1u : 0u);
    FillCB(m, which);
    g_ctx->CSSetShader(g_decideCS, nullptr, 0);
    BindCommon(m, true);
    ID3D11UnorderedAccessView* gate = nullptr;         // u2, after S0F only: the gate's word is reset when S3 is ordered
    if (which == 2u && m->starFuse != 0u) { UnbindStarFuseViews(); gate = m->starGateUAV; }
    ID3D11UnorderedAccessView* uavs[8] = { nullptr, nullptr, gate, m->boostCountUAV, m->boostUAV[which & 1u], m->changeFlagsUAV, m->argsUAV,
                                           m->argsLateUAV };   // u6 / u7: the arguments and the late ones (fald_change.h)
    g_ctx->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
    PassScope scope(which == 0 ? FALD_HP_DECIDE0 : which == 1 ? FALD_HP_DECIDE1 : which == 2 ? FALD_HP_DECIDE_STAR : FALD_HP_PREDECIDE);
    g_ctx->Dispatch(1, 1, 1);
    UnbindComputeLight();
}

// boost: this round's 2x1 boost texture (B_true only; null = none — no LUT in the file, or the
// flat-lattice pass, where the CB's boostN is 0 and the shader never reads t14).
// trueDrive / estDrive: the drive maps the real-spread and the estimate kernels see (both the instantaneous drive
// unless LED lag routes a filtered / clock map: FaldTemporalRun::trueMap / estMap).
static void RunConv(FaldMonitor* m, ID3D11ShaderResourceView* trueDrive, ID3D11ShaderResourceView* estDrive,
                    ID3D11ShaderResourceView* boost, int roundIdx = -1, bool indirect = false) {
    const FaldPanelParams& p = m->params;
    g_ctx->CSSetShader(g_convCS[m->convVariant], nullptr, 0);
    BindCommon(m, true);
    g_ctx->CSSetShaderResources(4, 1, &trueDrive);
    g_ctx->CSSetShaderResources(10, 1, &estDrive);
    g_ctx->CSSetShaderResources(14, 1, &boost);
    ID3D11ShaderResourceView* k4[2] = { m->kTrue4SRV, m->kEst4SRV };   // the tables four floats wide (t36 / t37)
    g_ctx->CSSetShaderResources(36, 2, k4);
    // round 0 writes its own fields (the round-1 sweep and the change-driven path compare / read them later)
    ID3D11UnorderedAccessView* uavs[3] = { roundIdx == 0 ? m->bTrue0UAV : m->bTrueUAV, roundIdx == 0 ? m->bEst0UAV : m->bEstUAV,
                                           roundIdx == 0 ? m->fields0UAV : m->fieldsUAV };   // u2: the two packed with their flat response
    g_ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
    // cells x sub-offset groups (fald_shader.h: FALD_CONV_SO sub-offsets per thread); indirect: the decide pass's arguments
    {
        PassScope scope(roundIdx == 0 ? FALD_HP_CONV0 : FALD_HP_CONV1, indirect ? (int)(roundIdx ? FALD_ARGS_CONV1 : FALD_ARGS_CONV0) : -1);
        if (indirect) g_ctx->DispatchIndirect(m->argsBuf, roundIdx ? FALD_ARGS_CONV1 : FALD_ARGS_CONV0);
        else g_ctx->Dispatch(FaldConvGroupsX(p.cols, p.rows), FaldConvGroups(p.sub, FaldConvSoOf(m->convVariant)), 1);
    }
    UnbindComputeLight();
}

// The conv pass's variant in use (shared/fald_conv_tune.h), mirror of src/fald.cpp SelectConvVariant: the aliases every
// pass binds (non-owning) and convVariant (the settings key carries it: a switch takes the full path once).
// A variant's kernel tables (shared/fald_panel.h FaldConvTableLayout for its sub-offsets per thread), made when first
// needed: the variant in use at a build, the others only while the auto-tune times them. A failure is remembered for
// the build (convVariantFailed: never retried per present) and logged once.
static bool EnsureConvVariantBuffers(FaldMonitor* m, unsigned int v) {
    if (v >= FALD_CONV_TUNE_VARIANTS) return false;
    if (m->kTrueBufV[v] && m->kTrueSRVV[v] && m->kTrue4SRVV[v] && m->kEstBufV[v] && m->kEstSRVV[v] && m->kEst4SRVV[v]) return true;
    if (m->fast.convVariantFailed & (1u << v)) return false;
    FaldSafeRelease(m->kEst4SRVV[v]); FaldSafeRelease(m->kEstSRVV[v]); FaldSafeRelease(m->kEstBufV[v]);
    FaldSafeRelease(m->kTrue4SRVV[v]); FaldSafeRelease(m->kTrueSRVV[v]); FaldSafeRelease(m->kTrueBufV[v]);
    const FaldPanelParams& p = m->params;
    const unsigned int S = FaldConvSoOf(v);
    // (FaldMakeConvVariantTables catches the layout's bad_alloc: the variant is unavailable, nothing escapes into DWM)
    if (FaldMakeConvVariantTables(g_dev, p, S, &m->kTrueBufV[v], &m->kTrueSRVV[v], &m->kTrue4SRVV[v],
                                  &m->kEstBufV[v], &m->kEstSRVV[v], &m->kEst4SRVV[v]))
        return true;
    FaldSafeRelease(m->kEst4SRVV[v]); FaldSafeRelease(m->kEstSRVV[v]); FaldSafeRelease(m->kEstBufV[v]);
    FaldSafeRelease(m->kTrue4SRVV[v]); FaldSafeRelease(m->kTrueSRVV[v]); FaldSafeRelease(m->kTrueBufV[v]);
    m->fast.convVariantFailed |= 1u << v;
    LogF("FALD: pos(%d,%d) %s conv kernel tables for S=%u could not be built", m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", S);
    return false;
}

// false = the variant's tables could not be made: the variant in use stays as it was (aliases untouched).
static bool SelectConvVariant(FaldMonitor* m, unsigned int v) {
    v = v < FALD_CONV_TUNE_VARIANTS ? v : 0u;
    if (!EnsureConvVariantBuffers(m, v)) return false;
    m->convVariant = v;
    m->kTrueBuf = m->kTrueBufV[v]; m->kTrueSRV = m->kTrueSRVV[v]; m->kTrue4SRV = m->kTrue4SRVV[v];
    m->kEstBuf = m->kEstBufV[v]; m->kEstSRV = m->kEstSRVV[v]; m->kEst4SRV = m->kEst4SRVV[v];
    return true;
}

// The tuner is not timing (any more): its scratch outputs and the tables of the variants not in use go (the variant in
// use keeps its own: the aliases own nothing).
static void ReleaseConvTuneScratch(FaldMonitor* m) {
    FaldSafeRelease(m->tuneTrueSRV); FaldSafeRelease(m->tuneTrueUAV); FaldSafeRelease(m->tuneTrueTex);
    FaldSafeRelease(m->tuneEstSRV); FaldSafeRelease(m->tuneEstUAV); FaldSafeRelease(m->tuneEstTex);
    FaldSafeRelease(m->tuneFieldsSRV); FaldSafeRelease(m->tuneFieldsUAV); FaldSafeRelease(m->tuneFieldsTex);
    if (!m->kTrueSRV) return;   // nothing selected (a build that failed before): leave the arrays to ReleaseMonitor
    for (unsigned int v = 0; v < FALD_CONV_TUNE_VARIANTS; v++) {
        if (v == m->convVariant) continue;
        FaldSafeRelease(m->kEst4SRVV[v]); FaldSafeRelease(m->kEstSRVV[v]); FaldSafeRelease(m->kEstBufV[v]);
        FaldSafeRelease(m->kTrue4SRVV[v]); FaldSafeRelease(m->kTrueSRVV[v]); FaldSafeRelease(m->kTrueBufV[v]);
    }
}

// The auto-tune's scratch outputs (written by its timed dispatch, never read), made by the first one. A failure is
// latched for the build; the tuner then settles on the variant in use (TuneConvDispatch).
static bool EnsureConvTuneScratch(FaldMonitor* m) {
    if (m->tuneTrueUAV && m->tuneEstUAV && m->tuneFieldsUAV) return true;
    if (m->fast.tuneScratchFailed) return false;
    const FaldPanelParams& p = m->params;
    FaldSafeRelease(m->tuneTrueSRV); FaldSafeRelease(m->tuneTrueUAV); FaldSafeRelease(m->tuneTrueTex);
    FaldSafeRelease(m->tuneEstSRV); FaldSafeRelease(m->tuneEstUAV); FaldSafeRelease(m->tuneEstTex);
    FaldSafeRelease(m->tuneFieldsSRV); FaldSafeRelease(m->tuneFieldsUAV); FaldSafeRelease(m->tuneFieldsTex);
    if (FaldMakeRWTexture(g_dev, p.cols * p.sub, p.rows * p.sub, &m->tuneTrueTex, &m->tuneTrueUAV, &m->tuneTrueSRV) &&
        FaldMakeRWTexture(g_dev, p.cols * p.sub, p.rows * p.sub, &m->tuneEstTex, &m->tuneEstUAV, &m->tuneEstSRV) &&
        FaldMakeRWTexture(g_dev, p.cols * p.sub, p.rows * p.sub, &m->tuneFieldsTex, &m->tuneFieldsUAV, &m->tuneFieldsSRV, DXGI_FORMAT_R32G32B32A32_FLOAT))
        return true;
    FaldSafeRelease(m->tuneTrueSRV); FaldSafeRelease(m->tuneTrueUAV); FaldSafeRelease(m->tuneTrueTex);
    FaldSafeRelease(m->tuneEstSRV); FaldSafeRelease(m->tuneEstUAV); FaldSafeRelease(m->tuneEstTex);
    FaldSafeRelease(m->tuneFieldsSRV); FaldSafeRelease(m->tuneFieldsUAV); FaldSafeRelease(m->tuneFieldsTex);
    m->fast.tuneScratchFailed = true;
    log_to_file("FALD: tune scratch failed - the conv variant stays the policy's");
    return false;
}

// The auto-tune's cache file: the test seam's path ("-" = none), else hook\DesktopLUT_fald_conv_tune.txt in the hook folder (the
// hook's sources in the test exe: %TEMP%\DesktopLUT_fald_conv_tune_test.txt — never the real hook's file).
static std::string ConvTuneCachePath() {
    if (!g_faldConvTuneCachePath.empty()) return g_faldConvTuneCachePath == "-" ? std::string() : g_faldConvTuneCachePath;
#ifdef DLUT_HOOK_TESTING
    char path[MAX_PATH] = {};
    ExpandEnvironmentStringsA("%TEMP%\\DesktopLUT_fald_conv_tune_test.txt", path, sizeof(path));
    return path;
#else
    // Avoid synchronous file I/O inside dwm.exe's Present path: auto-tune runs purely in-memory on GPU.
    return std::string();
#endif
}

// At build, mirror of src/fald.cpp StartConvTune: the key of this device + lattice; the cache if it knows the key (the test
// seam 0 = the policy only, 1 = tune even when cached), else tuning when the timing ring exists, else the policy.
static void StartConvTune(FaldMonitor* m) {
    const FaldPanelParams& p = m->params;
    m->convTuneKey = FaldConvTuneKey(FaldConvTuneDeviceKey(g_dev), p.cols, p.rows, p.sub, 2 * p.reachTrueC + 1, 2 * p.reachTrueR + 1,
                                     2 * p.reachEstC + 1, 2 * p.reachEstR + 1);
    m->convTuneStored = false;
    const unsigned int policy = m->convVariant;
    FaldConvTuneRecord rec;
    if (g_faldConvTuneOverride == 0) { m->convTune.UsePolicy(policy); return; }
    // The host's record for this display (FaldSetLiveSettings convHint: the overlay's cache file, read by the host with
    // no file access here), then the hook's own cache (the test seam's file only: none inside dwm.exe).
    if (g_faldConvTuneOverride != 1 && m->fast.convHint >= 1u && m->fast.convHint <= FALD_CONV_TUNE_VARIANTS) {
        const unsigned int v = m->fast.convHint - 1u;
        if (SelectConvVariant(m, v)) {
            rec.variant = v;
            for (unsigned int k = 0; k < FALD_CONV_TUNE_VARIANTS; k++) rec.us[k] = 0.0;
            m->convTune.UseCached(rec);
            m->convTuneStored = true;
            LogF("FALD: pos(%d,%d) %s conv variant S=%u from the host's cache", m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", FaldConvSoOf(v));
            return;
        }
    }
    const std::string path = ConvTuneCachePath();
    if (g_faldConvTuneOverride != 1 && !path.empty() && FaldConvTuneCacheLookup(path, m->convTuneKey, rec) &&
        SelectConvVariant(m, rec.variant)) {
        m->convTune.UseCached(rec);
        LogF("FALD: pos(%d,%d) %s conv variant S=%u from the auto-tune cache", m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", FaldConvSoOf(rec.variant));
        return;
    }
    if (m->tuneTiming.ok) m->convTune.Start(policy);
    else m->convTune.UsePolicy(policy);
}

// Per full run while tuning (after the pixel pass), mirror of src/fald.cpp TuneConvDispatch: ONE extra dispatch of the
// variant under test into the scratch outputs between the tune ring's stamps (1..6 back to back: total = the dispatch),
// with round 1's maps and boost. At most one convolution's cost on top of a present, never a wait (dwm_hook/CLAUDE.md).
static void TuneConvDispatch(FaldMonitor* m, ID3D11ShaderResourceView* trueDrive, ID3D11ShaderResourceView* estDrive) {
    const unsigned int v = m->convTune.NextVariant();
    if (v >= FALD_CONV_TUNE_VARIANTS || !g_convCS[v]) return;
    // the scratch and the variant's tables, made on demand; either missing for good = the tuner settles on the variant
    // in use (the policy's): it could never time them all
    if (!EnsureConvTuneScratch(m) || !EnsureConvVariantBuffers(m, v)) {
        m->convTune.UsePolicy(m->convVariant);
        ReleaseConvTuneScratch(m);
        return;
    }
    const int slot = FaldCoreTimingBegin(&m->tuneTiming, g_ctx, (void*)(uintptr_t)v);
    if (slot < 0) return;                                            // the ring is full: not this present
    const FaldPanelParams& p = m->params;
    const uint32_t savedRunMode = m->runMode;
    m->runMode = FaldRunModeWord(false, FaldConvSoOf(v), 0) | FALD_RUN_SKIP_BFIELDS;
    FillCB(m, 1);
    g_ctx->CSSetShader(g_convCS[v], nullptr, 0);
    BindCommon(m, true);
    ID3D11ShaderResourceView* kv[2] = { m->kTrueSRVV[v], m->kEstSRVV[v] };   // t2 / t3: the variant's tables
    g_ctx->CSSetShaderResources(2, 2, kv);
    g_ctx->CSSetShaderResources(4, 1, &trueDrive);
    g_ctx->CSSetShaderResources(10, 1, &estDrive);
    g_ctx->CSSetShaderResources(14, 1, &m->boostSRV[1]);
    ID3D11ShaderResourceView* k4[2] = { m->kTrue4SRVV[v], m->kEst4SRVV[v] };   // t36 / t37
    g_ctx->CSSetShaderResources(36, 2, k4);
    ID3D11UnorderedAccessView* uavs[3] = { m->tuneTrueUAV, m->tuneEstUAV, m->tuneFieldsUAV };
    g_ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
    for (int k = 1; k <= 6; k++) FaldCoreTimingStamp(&m->tuneTiming, g_ctx, slot, k);
    { PassScope scope(FALD_HP_TUNE); g_ctx->Dispatch(FaldConvGroupsX(p.cols, p.rows), FaldConvGroups(p.sub, FaldConvSoOf(v)), 1); }
    FaldCoreTimingEnd(&m->tuneTiming, g_ctx, slot);
    UnbindComputeLight();
    m->runMode = savedRunMode;
}

// At a present's start, mirror of src/fald.cpp UpdateConvTune: the finished timed dispatches of this monitor into its
// tuner; a decision switches the entry's variant (exact) and stores the cache record once.
static void TuneCollect(FaldMonitor* m) {
    FaldCoreTimingSample smp[FaldCoreTiming::kSlots];
    const unsigned int n = FaldCoreTimingCollect(&m->tuneTiming, g_ctx, smp, FaldCoreTiming::kSlots);
    for (unsigned int i = 0; i < n; i++) {
        const unsigned int v = (unsigned int)(uintptr_t)smp[i].owner;
        if (v >= FALD_CONV_TUNE_VARIANTS) continue;
        m->convTune.OnSample(v, smp[i].totalUs);
        if (!m->convTune.Active() || !m->convTune.Decide()) continue;
        const unsigned int chosen = m->convTune.Variant();
        const double* med = m->convTune.Medians();
        LogF("FALD: pos(%d,%d) %s conv auto-tune: S=1 %.0f us, S=2 %.0f us, S=4 %.0f us, S=8 %.0f us -> S=%u%s", m->left, m->top,
             m->isHdr ? "HDR" : "SDR(ACM)", med[0], med[1], med[2], med[3], FaldConvSoOf(chosen), chosen == m->convVariant ? " (the policy's)" : "");
        if (chosen != m->convVariant && !SelectConvVariant(m, chosen))
            m->convTune.UsePolicy(m->convVariant);   // (its tables went: never, they were timed — but keep the tuner truthful)
        ReleaseConvTuneScratch(m);                   // not timing any more: the scratch and the other variants' tables go
        if (!m->convTuneStored) {
            FaldConvTuneRecord rec;
            rec.key = m->convTuneKey; rec.variant = chosen;
            for (unsigned int k = 0; k < FALD_CONV_TUNE_VARIANTS; k++) rec.us[k] = med[k];
            const std::string path = ConvTuneCachePath();
            if (!path.empty()) FaldConvTuneCacheStore(path, rec);   // (a file write, once per entry — not per present)
            m->convTuneStored = true;
        }
    }
}

// Pass 2b/2c: (gain, the knee's ceiling B_est) on the fine grid, then a separable Gaussian low-pass of both (A -> B -> A; final in gainB).
static void RunGain(FaldMonitor* m, uint32_t roundIdx, bool indirect = false) {
    const FaldPanelParams& p = m->params;
    PassScope scope(roundIdx ? FALD_HP_GAIN1 : FALD_HP_GAIN0, indirect ? (int)(roundIdx ? FALD_ARGS_GAIN1 : FALD_ARGS_GAIN0) : -1);
    const UINT gx = (p.cols * p.sub + 15) / 16, gy = (p.rows * p.sub + 15) / 16;
    ID3D11ShaderResourceView* fields[2] = { roundIdx ? m->bTrueSRV : m->bTrue0SRV, roundIdx ? m->bEstSRV : m->bEst0SRV };   // the round's own
    ID3D11ShaderResourceView* packed = roundIdx ? m->fieldsSRV : m->fields0SRV;                                             // t39: the same packed
    if (m->gainFused) {                    // one dispatch: gain + both blurs straight into the round's map (fald_shader.h)
        g_ctx->CSSetShader(g_gainBlurCS, nullptr, 0);
        BindCommon(m, true);
        g_ctx->CSSetShaderResources(5, 2, fields);
        g_ctx->CSSetShaderResources(FALD_FIELDS_SLOT, 1, &packed);
        ID3D11UnorderedAccessView* out = roundIdx ? m->gainBUAV : m->gain0UAV;
        g_ctx->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
        if (indirect) g_ctx->DispatchIndirect(m->argsBuf, roundIdx ? FALD_ARGS_GAIN1 : FALD_ARGS_GAIN0);
        else g_ctx->Dispatch(gx, gy, 1);
        UnbindComputeLight();
        return;
    }
    g_ctx->CSSetShader(g_gainCS, nullptr, 0);   // (the three-pass path is never indirect: the partial path needs the fused one)
    BindCommon(m, true);
    g_ctx->CSSetShaderResources(5, 2, fields);
    g_ctx->CSSetShaderResources(FALD_FIELDS_SLOT, 1, &packed);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &m->gainAUAV, nullptr);
    g_ctx->Dispatch(gx, gy, 1);
    UnbindComputeLight();
    // horizontal: A -> B
    FillCB(m, roundIdx, 0);
    g_ctx->CSSetShader(g_blurCS, nullptr, 0);
    BindCommon(m, true);
    g_ctx->CSSetShaderResources(9, 1, &m->gainASRV);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &m->gainBUAV, nullptr);
    g_ctx->Dispatch(gx, gy, 1);
    UnbindComputeLight();
    // vertical: B -> A
    FillCB(m, roundIdx, 1);
    g_ctx->CSSetShader(g_blurCS, nullptr, 0);
    BindCommon(m, true);
    g_ctx->CSSetShaderResources(9, 1, &m->gainBSRV);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &m->gainAUAV, nullptr);
    g_ctx->Dispatch(gx, gy, 1);
    UnbindCompute();
    // final smoothed (gain, ceiling B_est) lives in A; copy to B so consumers always read gainB
    g_ctx->CopyResource(m->gainBTex, m->gainATex);
}

// LED lag pass 1c (mode 3, valid state only), mirror of src/fald.cpp RunPanelClock: the two parity clocks advance in
// place toward the previous frame's round-1 drives (t4 = clkPrev) by the CB's blend factors; u0 / u1 receive the maps
// the kernels see in both rounds. Binds only what it reads; all four UAV slots are cleared here.
static void RunPanelClock(FaldMonitor* m, bool partial) {
    const FaldPanelParams& p = m->params;
    m->runMode = (m->runMode & ~0xFFu) | (partial ? 1u : 0u);   // (the pass compares on the partial path: its own bit)
    // The clock at rest (shared/fald_temporal.h): the run's number and flags (CB words 44 / 45), the watch pass before
    // the clock pass — same CB, same bindings + u6 / u7 — and the words' snapshot for a later run's readback.
    EnsureCsClean();   // (binds only what it reads: nothing of a light-unbound pass may be left)
    const bool watch = g_clockWatchCS && m->clkRest.wordsUAV && m->clkRest.levelsUAV;
    FaldClockRestBegin(m);
    if (!watch) m->clkRestFlags &= ~FALD_CLOCK_REST_ALLOWED;
    FillCB(m, 0);
    g_ctx->CSSetConstantBuffers(0, 1, &m->cb);
    g_ctx->CSSetShaderResources(4, 1, &m->clkPrevSRV);
    // u0 = the ONE B_true map both rounds' real-spread kernel reads this run (mapSrv's clockMaps): the round-1 filtered
    // slot, as on main and as src/fald.cpp — the dump's fald_drive_filt.f32. The clock pass runs ONCE per run.
    // (2026-10-22: a branch wrote a round-0 slot while round 1's convolution read round 1's — a map nothing writes in mode 3.)
    ID3D11UnorderedAccessView* uavs[6] = { m->driveFiltUAV, m->clkEstUAV, m->clkStateUAV[0], m->clkStateUAV[1], nullptr, m->changeFlagsUAV };
    g_ctx->CSSetUnorderedAccessViews(0, 6, uavs, nullptr);
    ID3D11UnorderedAccessView* rest[2] = { m->clkRest.wordsUAV, m->clkRest.levelsUAV };
    g_ctx->CSSetUnorderedAccessViews(6, 2, rest, nullptr);
    if (watch) {
        g_ctx->CSSetShader(g_clockWatchCS, nullptr, 0);
        PassScope scope(FALD_HP_CLOCK_WATCH);
        g_ctx->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    g_ctx->CSSetShader(g_clockCS, nullptr, 0);   // unknown parity: the robust combination
    { PassScope scope(FALD_HP_CLOCK); g_ctx->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1); }
    UnbindCompute();   // clears all FALD_UAV_SLOTS
    if (watch) FaldClockRestSnapshot(&m->clkRest, g_ctx);
}

// Starfield balancing, mirror of src/fald.cpp RunStar: S0 star statistic of the SOURCE frame -> S1
// tapered protection + zone weights -> S2 target + plan; every later pass samples plan (t15) and plan2
// (t18). A pure function of the source frame in the intermediate, recomputed every run. The passes
// bind only what they read (never BindCommon: that would bind plan / plan2 as SRVs while S1 / S2
// write them).
// S0 over the lattice (full) or the touched zones (partial: compared, a moved zone flags the starfield).
// indirectFull = the whole lattice by the decide pass's arguments (FALD_ARGS_STAR_S0_FULL: the frame changed everywhere).
// indirectPart = the touched zones by the decide pass's arguments too (FALD_ARGS_STAR_S0_PART: nothing when the
// whole-lattice sweep runs — a present with the "frame changed everywhere" word).
static void RunStarS0(FaldMonitor* m, bool partial, bool indirectFull = false, bool indirectPart = false) {
    const FaldPanelParams& p = m->params;
    if (partial && !indirectFull && m->touched.empty()) return;   // no touched zone: nothing to sweep (no zero-group dispatch)
    EnsureCsClean();   // (binds only what it reads)
    m->runMode = (m->runMode & ~0xFFu) | (partial ? 1u : (indirectFull ? 2u : 0u));
    FillCB(m, 0);
    ID3D11ShaderResourceView* in2[2] = { SrcSRV(m), m->curveSRV };
    g_ctx->CSSetConstantBuffers(0, 1, &m->cb);
    g_ctx->CSSetSamplers(0, 1, &g_faldSampler);
    g_ctx->CSSetShaderResources(38, 1, &m->zoneListSRV);
    // S0: per zone stat = (peak, gate, sparse, solid) + bg = (ln b, brightest pixel's index, lit sum, area)
    ID3D11UnorderedAccessView* out0[6] = { m->starStatUAV, m->starBgUAV, m->zonePartUAV, nullptr, nullptr, m->changeFlagsUAV };   // u2: zones > one slice
    g_ctx->CSSetShader(g_starStatCS, nullptr, 0);
    g_ctx->CSSetShaderResources(0, 2, in2);
    g_ctx->CSSetUnorderedAccessViews(0, 6, out0, nullptr);
    PassScope scope(indirectFull ? FALD_HP_STAR_S0_FULL : FALD_HP_STAR_S0,
                    indirectFull ? (int)FALD_ARGS_STAR_S0_FULL : (indirectPart ? (int)FALD_ARGS_STAR_S0_PART : -1));
    if (indirectFull) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_FULL);
    else if (partial && indirectPart) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_PART);
    else if (partial) g_ctx->Dispatch((UINT)m->touched.size(), 1, m->zoneSlices);
    else g_ctx->Dispatch(p.cols, p.rows, m->zoneSlices);
    if (m->zoneSlices > 1) {
        // (t0, the frame, and t1 stay bound: the fold finishes the zone, and its cross-run probe reads the frame)
        g_ctx->CSSetShader(g_starStatCombineCS, nullptr, 0);
        if (indirectFull) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_FULL_COMBINE);
        else if (partial && indirectPart) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_PART_COMBINE);
        else if (partial) g_ctx->Dispatch((UINT)m->touched.size(), 1, 1);
        else g_ctx->Dispatch(p.cols, p.rows, 1);
    }
    UnbindCompute();
}

// S1 + S2, the plan passes: by the host, or by the decide pass's arguments (the partial path: only when S0 moved).
static void RunStarPlan(FaldMonitor* m, bool indirect) {
    const FaldPanelParams& p = m->params;
    EnsureCsClean();   // (binds only what it reads: plan / plan2 must not still be bound as views while S1 / S2 write them)
    m->runMode = (m->runMode & ~0xFFu) | (indirect ? 1u : 0u);   // (indirect = the partial path: the passes compare their outputs)
    FillCB(m, 0);
    g_ctx->CSSetConstantBuffers(0, 1, &m->cb);
    g_ctx->CSSetSamplers(0, 1, &g_faldSampler);
    // S1: tapered protection field + flank test + zone weights
    ID3D11UnorderedAccessView* out1[7] = { m->starWUAV, m->starPlan2UAV, nullptr, nullptr, nullptr, m->changeFlagsUAV,   // u5 / u6, the partial path: the
                                           m->argsLateUAV };   // plan compared, round 0's sweep re-ordered in full if it moved
    g_ctx->CSSetShader(g_starWeightCS, nullptr, 0);
    g_ctx->CSSetShaderResources(16, 1, &m->starStatSRV);
    g_ctx->CSSetShaderResources(19, 1, &m->starBgSRV);
    g_ctx->CSSetUnorderedAccessViews(0, 7, out1, nullptr);
    {
        PassScope scope(FALD_HP_STAR_S1, indirect ? (int)FALD_ARGS_STAR_S1 : -1);
        if (indirect) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S1);
        else g_ctx->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    UnbindCompute();
    // S2: (w0_field, ln target, 0, ln peak); u1 = the fused graph's gate (a full run resets its word and the star list here)
    UnbindStarFuseViews();
    ID3D11ShaderResourceView* in3[2] = { m->starStatSRV, m->starWSRV };
    g_ctx->CSSetShader(g_starPlanCS, nullptr, 0);
    g_ctx->CSSetConstantBuffers(0, 1, &m->cb);
    g_ctx->CSSetShaderResources(16, 2, in3);
    ID3D11UnorderedAccessView* out2[7] = { m->starPlanUAV, m->starFuse != 0u ? m->starGateUAV : nullptr, nullptr, nullptr, nullptr, m->changeFlagsUAV, m->argsLateUAV };
    g_ctx->CSSetUnorderedAccessViews(0, 7, out2, nullptr);
    {
        PassScope scope(FALD_HP_STAR_S2, indirect ? (int)FALD_ARGS_STAR_S2 : -1);
        if (indirect) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S2);
        else g_ctx->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    UnbindCompute();
}

static void RunStar(FaldMonitor* m) { RunStarS0(m, false); RunStarPlan(m, false); }

// The fused star graph (starFuse != 0; the rules above g_faldStarFuseSource in shared/fald_shader.h), mirror of
// src/fald.cpp: S0F -> [decide 2] -> S1 / S2 (RunStarPlan) -> S3 -> round 0's statistic over S3's list (RunStatStarList).
// S0F: S0's star statistic and round 0's statistic of the UNBALANCED frame in one sweep. The same zones, arguments and
// parameters as RunStarS0. The core's b3 must hold this run's constants (FaldCore2BeginRun before it).
static void RunStarFuse(FaldMonitor* m, bool partial, bool indirectFull = false, bool indirectPart = false) {
    const FaldPanelParams& p = m->params;
    if (partial && !indirectFull && m->touched.empty()) return;   // no touched zone: nothing to sweep (no zero-group dispatch)
    EnsureCsClean();   // (binds only what it reads)
    m->runMode = (m->runMode & ~0xFFu) | (partial ? 1u : (indirectFull ? 2u : 0u));
    FillCB(m, 0);
    ID3D11ShaderResourceView* in2[2] = { SrcSRV(m), m->curveSRV };
    ID3D11Buffer* coreCB = m->core2On ? FaldCore2CB(m->core2) : nullptr;
    g_ctx->CSSetConstantBuffers(0, 1, &m->cb);
    g_ctx->CSSetConstantBuffers(3, 1, &coreCB);                  // (unbound = the core off: its flags read 0)
    g_ctx->CSSetSamplers(0, 1, &g_faldSampler);                  // s0: DriveOf's curve lookup
    g_ctx->CSSetShaderResources(0, 2, in2);
    g_ctx->CSSetShaderResources(38, 1, &m->zoneListSRV);
    // what finishes a zone: S0's two textures (u0 / u1), round 0's drive, boost counter and flag (u2 / u3 / u7; null without
    // a boost LUT), the core's statistics and node peaks (u4 / u6; null with the core off), the change flags + stamps (u5)
    ID3D11UnorderedAccessView* finish[8] = { m->starStatUAV, m->starBgUAV, m->drive0UAV, m->boostCountUAV, nullptr, m->changeFlagsUAV, nullptr,
                                             m->activeUAV[0] };
    ID3D11UnorderedAccessView* slices[8] = {};                   // ... or one slice's partials: u2, the core's node partials u7
    slices[2] = m->starPartUAV;
    if (m->core2On) FaldCore2StatViews(m->core2, &finish[4], &finish[6], &slices[7]);
    const bool sliced = m->zoneSlices > 1u;
    UnbindStarFuseViews();
    g_ctx->CSSetShader(sliced ? g_starFuseSliceCS : g_starFuseCS, nullptr, 0);
    g_ctx->CSSetUnorderedAccessViews(0, 8, sliced ? slices : finish, nullptr);
    PassScope scope(indirectFull ? FALD_HP_STAR_S0_FULL : FALD_HP_STAR_S0,
                    indirectFull ? (int)FALD_ARGS_STAR_S0_FULL : (indirectPart ? (int)FALD_ARGS_STAR_S0_PART : -1));
    if (indirectFull) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_FULL);
    else if (partial && indirectPart) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_PART);
    else if (partial) g_ctx->Dispatch((UINT)m->touched.size(), 1, m->zoneSlices);
    else g_ctx->Dispatch(p.cols, p.rows, m->zoneSlices);
    if (m->zoneSlices > 1) {
        // the partials change sides: every UAV off first, then t21 / t22, then the eight outputs. t0, the frame, stays
        // bound: the fold finishes the zone, and its cross-run probe reads the frame
        ID3D11UnorderedAccessView* nullUav[FALD_UAV_SLOTS] = {};
        g_ctx->CSSetUnorderedAccessViews(0, FALD_UAV_SLOTS, nullUav, nullptr);
        ID3D11ShaderResourceView* parts[2] = { m->starPartSRV, m->core2On ? FaldCore2NodePartSRV(m->core2) : nullptr };
        g_ctx->CSSetShaderResources(FALD_STAR_PART_SLOT, 2, parts);
        g_ctx->CSSetShader(g_starFuseCombineCS, nullptr, 0);
        g_ctx->CSSetUnorderedAccessViews(0, 8, finish, nullptr);
        if (indirectFull) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_FULL_COMBINE);
        else if (partial && indirectPart) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S0_PART_COMBINE);
        else if (partial) g_ctx->Dispatch((UINT)m->touched.size(), 1, 1);
        else g_ctx->Dispatch(p.cols, p.rows, 1);
    }
    UnbindCompute();   // (t21 / t22 included: the next SLICE writes both buffers)
}

// S3: per zone the gate (the brightness below which Balance is the identity, "some zone acts", act) and the list round 0's
// balanced sweep runs over, whose LATE arguments it counts up. Partial: by the decide pass's arguments (the first buffer).
static void RunStarList(FaldMonitor* m, bool partial) {
    const FaldPanelParams& p = m->params;
    EnsureCsClean();   // (binds only what it reads)
    m->runMode = (m->runMode & ~0xFFu) | (partial ? 1u : 0u);
    FillCB(m, 0);
    UnbindStarFuseViews();
    g_ctx->CSSetShader(g_starListCS, nullptr, 0);
    g_ctx->CSSetConstantBuffers(0, 1, &m->cb);
    g_ctx->CSSetShaderResources(15, 1, &m->starPlanSRV);
    g_ctx->CSSetShaderResources(18, 1, &m->starPlan2SRV);
    ID3D11UnorderedAccessView* out3[7] = { m->starGateUAV, m->starListUAV, nullptr, nullptr, nullptr, m->changeFlagsUAV, m->argsLateUAV };
    g_ctx->CSSetUnorderedAccessViews(0, 7, out3, nullptr);
    {
        PassScope scope(FALD_HP_STAR_S3, partial ? (int)FALD_ARGS_STAR_S3 : -1);
        if (partial) g_ctx->DispatchIndirect(m->argsBuf, FALD_ARGS_STAR_S3);
        else g_ctx->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    UnbindCompute();
}

// Flat-lattice response: run the convolution once on a drive map of ones and keep the two fields.
// Must run after the fine textures exist; the flat textures are bound as SRVs t7/t8 from then on
// (they are null during this call: the conv pass's packed output (u2) gets zeros for them here, and every conv run of a
// round rewrites its packed texture before the round's readers run).
static void ComputeFlatResponse(FaldMonitor* m) {
    const float one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    g_ctx->ClearUnorderedAccessViewFloat(m->driveUAV, one);
    ID3D11ShaderResourceView* saveT = m->flatTrueSRV; ID3D11ShaderResourceView* saveE = m->flatEstSRV;
    m->flatTrueSRV = nullptr; m->flatEstSRV = nullptr;          // not inputs of this pass
    FillCB(m, 0, 0, false);                                     // boost 1: the normalisation is the un-boosted lattice
    RunConv(m, m->driveSRV, m->driveSRV, nullptr);
    m->flatTrueSRV = saveT; m->flatEstSRV = saveE;
    g_ctx->CopyResource(m->flatTrueTex, m->bTrueTex);
    g_ctx->CopyResource(m->flatEstTex, m->bEstTex);
}

// ---------------------------------------------------------------------------------------------
// One-shot dump (development instrument for the acceptance gate)
// ---------------------------------------------------------------------------------------------
// A dump costs a staging copy, a Map (which stalls the GPU) and a file write. Per frame in DWM's
// present path that is the stall recorded in HANDOFF_HAGS_FLIPQUEUE_2026-09-06.md, so it is armed
// once by a trigger file, consumed by the next run, and disarmed immediately.
static SRWLOCK g_dumpLock = SRWLOCK_INIT;
static std::wstring g_dumpDir;        // non-empty = the next run dumps, then clears it
static bool g_dumpFilterPos = false;  // true when armed for a specific monitor (left, top)
static int g_dumpLeft = 0, g_dumpTop = 0;
static bool g_dumpHostArmed = false;  // the host's request (FaldArmHookDump): its directory is made when the dump runs

// Only RECORDS the request (no I/O, no log line, no heap here); the run that takes it (FaldRun) makes the DLL's own
// hook\fald_dump\ directory and logs, with no lock held (dllmain.cpp also calls this only after g_hookStateLock is
// released).
void FaldArmHookDump(int left, int top) {
    AcquireSRWLockExclusive(&g_dumpLock);
    g_dumpDir.clear();                // a trigger-file dump armed before is replaced (clear keeps the buffer: no heap)
    g_dumpHostArmed = true;
    g_dumpFilterPos = true;
    g_dumpLeft = left;
    g_dumpTop = top;
    ReleaseSRWLockExclusive(&g_dumpLock);
}

// The host dump's directory (the DLL's own hook\fald_dump\, never an arbitrary path), created now: called by the run
// that executes the dump, with no lock held. Empty = no usable directory (the dump is dropped).
static std::wstring HostDumpDirectory(int left, int top) {
    char baseA[MAX_PATH] = {};
    if (!DwmHookWritePathA("fald_dump", baseA, sizeof(baseA)) || baseA[0] == '\0') {
        LogF("FALD: host dump for mon(%d,%d) dropped - no dump directory", left, top);
        return std::wstring();
    }
    CreateDirectoryA(baseA, nullptr);
    wchar_t dirW[MAX_PATH] = {};
    if (MultiByteToWideChar(CP_ACP, 0, baseA, -1, dirW, MAX_PATH) == 0) return std::wstring();
    std::wstring dir = dirW;
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    LogF("FALD: authenticated host dump running for mon(%d,%d) -> %s", left, top, baseA);
    return dir;
}

#if defined(_DEBUG) || defined(DLUT_HOOK_TESTING)
static const char* FaldDumpTriggerPath() {
    static char path[MAX_PATH] = {};
    if (path[0] == '\0')
        DwmHookWritePathA(DWM_HOOK_FALD_DUMP_TRIGGER_A, path, sizeof(path));
    return path;
}
#endif

void FaldPollDumpRequest() {
#if defined(_DEBUG) || defined(DLUT_HOOK_TESTING)
    {
        AcquireSRWLockExclusive(&g_dumpLock);
        const bool alreadyArmed = !g_dumpDir.empty() || g_dumpHostArmed;
        ReleaseSRWLockExclusive(&g_dumpLock);
        if (alreadyArmed) return;                   // one already armed
    }
    // Throttled hard: this is a file-system probe, and doing one per Present is precisely the
    // synchronous-IO-in-the-present-path mistake recorded in HANDOFF_HAGS_FLIPQUEUE_2026-09-06.md.
    // ~5 s between probes at 60 Hz, which is fast enough for a human arming a dump by hand.
    static unsigned int tick = 0;
    static bool disabled = false;                   // a trigger DWM cannot consume: stop probing for this attach
    if (disabled || (tick++ % 300u) != 0u) return;
    const char* trigger = FaldDumpTriggerPath();
    if (!trigger || trigger[0] == '\0') return;
    if (GetFileAttributesA(trigger) == INVALID_FILE_ATTRIBUTES) return;
    char line[MAX_PATH] = {};
    FILE* f = NULL;
    if (fopen_s(&f, trigger, "r") == 0 && f) {
        if (!fgets(line, sizeof(line), f)) line[0] = '\0';
        fclose(f);
    }
    if (!DeleteFileA(trigger)) {                    // consume it whatever happens next — or never look again: an
        disabled = true;                            // unreadable / undeletable file would be re-probed forever
        LogF("FALD: dump trigger %s cannot be consumed by DWM - dump polling off", trigger);
        return;
    }
    for (char* q = line; *q; q++) if (*q == '\r' || *q == '\n') { *q = '\0'; break; }
    if (line[0] == '\0') return;
    wchar_t dirW[MAX_PATH] = {};
    if (MultiByteToWideChar(CP_ACP, 0, line, -1, dirW, MAX_PATH) == 0) return;
    std::wstring dir = dirW;
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    AcquireSRWLockExclusive(&g_dumpLock);
    g_dumpDir = std::move(dir);
    g_dumpFilterPos = false;
    g_dumpHostArmed = false;
    ReleaseSRWLockExclusive(&g_dumpLock);
    LogF("FALD: field dump armed for the next frame -> %s", line);
#endif
}

static void DumpTexture(ID3D11Texture2D* tex, const std::wstring& file, UINT w, UINT h, UINT bytesPerPx) {
    if (!tex) return;
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return;
    g_ctx->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &map))) {
        FILE* f = NULL;
        if (_wfopen_s(&f, file.c_str(), L"wb") == 0 && f) {
            for (UINT y = 0; y < h; y++)
                fwrite((const char*)map.pData + (size_t)y * map.RowPitch, 1, (size_t)w * bytesPerPx, f);
            fclose(f);
        }
        g_ctx->Unmap(st, 0);
    }
    st->Release();
}

// A whole buffer (dump only; stalls the GPU, like DumpTexture): to `file`, and its first `outBytes` bytes into `out`
// (nullptr / 0 = the file only). False = nothing read.
static bool DumpBuffer(ID3D11Buffer* buf, const std::wstring& file, void* out, size_t outBytes) {
    if (!buf) return false;
    D3D11_BUFFER_DESC d; buf->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; d.StructureByteStride = 0;
    ID3D11Buffer* st = nullptr;
    if (FAILED(g_dev->CreateBuffer(&d, nullptr, &st))) return false;
    g_ctx->CopyResource(st, buf);
    D3D11_MAPPED_SUBRESOURCE map;
    bool ok = false;
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &map))) {
        FILE* f = NULL;
        if (_wfopen_s(&f, file.c_str(), L"wb") == 0 && f) { fwrite(map.pData, 1, d.ByteWidth, f); fclose(f); }
        if (out && outBytes <= d.ByteWidth) { memcpy(out, map.pData, outBytes); ok = true; }
        else if (!out) ok = true;
        g_ctx->Unmap(st, 0);
    }
    st->Release();
    return ok;
}

// The overlay's runtime.fald_dump field files, same names and layouts so the two are diffed directly (and both
// against dlc/fald/gpuemu.py). The run's LED-lag bookkeeping goes to fald_hook_temporal.txt with the overlay's key
// names (the hook writes no fald_dump.txt: the rest of that text is host-side state).
static void DumpFields(FaldMonitor* m, const std::wstring& dir) {
    const FaldPanelParams& p = m->params;
    DumpTexture(m->driveTex, dir + L"fald_drive.f32", p.cols, p.rows, 4);
    DumpTexture(m->bTrueTex, dir + L"fald_btrue.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(m->bEstTex, dir + L"fald_best.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(m->flatTrueTex, dir + L"fald_flat_btrue.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(m->flatEstTex, dir + L"fald_flat_best.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(m->gainBTex, dir + L"fald_gain_fine.rg32f", p.cols * p.sub, p.rows * p.sub, 8);   // (gain, ceiling B_est) pairs, C15
    if (p.hasBoost) {
        DumpTexture(m->activeTex[0], dir + L"fald_active_r0.f32", p.cols, p.rows, 4);
        DumpTexture(m->activeTex[1], dir + L"fald_active.f32", p.cols, p.rows, 4);
        DumpTexture(m->boostTex[0], dir + L"fald_boost_r0.f32", 2, 1, 4);
        DumpTexture(m->boostTex[1], dir + L"fald_boost_r1.f32", 2, 1, 4);
    }
    // LED lag: the same files as the overlay's dump (src/fald.cpp DumpFields), dumped before the commit
    uint32_t restWords[4] = { 0u, 0u, 0u, 0u };
    bool restDumped = false;
    if (m->temporalMode == FALD_TEMPORAL_PANEL) {
        if (!m->clkSeeded) {
            DumpTexture(m->driveFiltTex, dir + L"fald_drive_filt.f32", p.cols, p.rows, 4);
            DumpTexture(m->clkEstTex, dir + L"fald_clock_est.f32", p.cols, p.rows, 4);
            DumpTexture(m->clkStateTex[0], dir + L"fald_clock_s0.f32", p.cols, p.rows, 4);
            DumpTexture(m->clkStateTex[1], dir + L"fald_clock_s1.f32", p.cols, p.rows, 4);
            DumpTexture(m->clkPrevTex, dir + L"fald_clock_dprev.f32", p.cols, p.rows, 4);
            // the clock at rest: the watch pass's words + per-zone levels (the overlay's files, src/fald.cpp DumpFields)
            if (m->clkRest.words && m->clkRest.levels) {
                restDumped = DumpBuffer(m->clkRest.words, dir + L"fald_clock_rest.u32", restWords, sizeof(restWords));
                DumpBuffer(m->clkRest.levels, dir + L"fald_clock_levels.f32", nullptr, 0);
            }
        }
    }
    // the run's LED-lag bookkeeping, for replaying it offline (the overlay writes these in fald_dump.txt)
    {
        FILE* f = NULL;
        if (_wfopen_s(&f, (dir + L"fald_hook_temporal.txt").c_str(), L"w") == 0 && f) {
            // key names = the overlay's fald_dump.txt temporal / clock lines (DLC test_fald_paneltime_warp.py _meta)
            fprintf(f, "temporal_mode %u\n"
                       "state_valid %d\n"
                       "dt_ms %.9g\n"
                       "settle_left %u (before this run's accounting)\n"
                       "clock_seed %d\n"
                       "clock_time_ms %.4f\n"
                       "clock_grid_ms %.6f\n"
                       "clock_lock_residual %.6f\n"
                       "clock_lock_gain %.6f\n"
                       "clock_refresh_ms %.6f\n"
                       "clock_refresh_index %llu\n"
                       "clock_elapsed_refreshes %llu\n"
                       "clock_factors %.9g %.9g %.9g %.9g\n"
                       "clock_weights %.9g %.9g\n"
                       "clock_closure %.9g\n"
                       "clock_parity %d\n",
                    m->temporalMode, m->stateValid ? 1 : 0, m->dtMs, m->settleLeft,
                    m->clkSeeded ? 1 : 0, m->clkTimeMs, m->clkGridMs, m->clkResidual, m->clkGain, m->refreshMs,
                    m->clkIndex, m->clkElapsed, m->clkFactor[0], m->clkFactor[1], m->clkFactor[2], m->clkFactor[3],
                    m->clkW[0], m->clkW[1], m->clkClosure, m->clkParity);
            if (restDumped)   // from fald_clock_rest.u32 (the watch pass's words: [last run with a zone not confined, run, flags, 0])
                fprintf(f, "clock_run_seq %u\n"
                           "clock_rest_flags %u (1 allowed, 2 reset, 4 still)\n"
                           "clock_at_rest %d\n",
                        restWords[1], restWords[2],
                        ((restWords[2] & FALD_CLOCK_REST_ALLOWED) != 0u && restWords[0] != restWords[1]) ? 1 : 0);
            fclose(f);
        }
    }
    if (m->starOn) {   // same files as the overlay's dump (src/fald.cpp DumpFields)
        DumpTexture(m->starStatTex, dir + L"fald_star_stat.f32", p.cols, p.rows, 16);
        DumpTexture(m->starWTex, dir + L"fald_star_w.f32", p.cols, p.rows, 16);
        DumpTexture(m->starPlanTex, dir + L"fald_star_plan.f32", p.cols, p.rows, 16);
        DumpTexture(m->starPlan2Tex, dir + L"fald_star_plan2.f32", p.cols, p.rows, 16);
        DumpTexture(m->starBgTex, dir + L"fald_star_bg.f32", p.cols, p.rows, 16);
    }
    if (m->core2On) {   // always-on core KC5 (same files as src/fald.cpp DumpFields)
        const FaldCore2Debug cd = FaldCore2DebugViews(m->core2);
        DumpTexture(cd.stat, dir + L"fald_core2_stat.f32", cd.cols, cd.rows, 16);
        DumpTexture(cd.zone, dir + L"fald_core2_zone.f32", cd.cols, cd.rows, 16);
        DumpTexture(cd.alphaState, dir + L"fald_core2_alpha_state.f32", cd.cols, cd.rows, 4);
        if (cd.flags != 0u) {
            DumpTexture(cd.nodePeak, dir + L"fald_core3_node_peak.u32", cd.cols * cd.sub, cd.rows * cd.sub, 4);
            DumpTexture(cd.nodeD, dir + L"fald_core3_node_d.f32", cd.cols * cd.sub, cd.rows * cd.sub, 4);
            DumpTexture(cd.nodeD0, dir + L"fald_core3_node_d0.f32", cd.cols * cd.sub, cd.rows * cd.sub, 4);
        }
    }
}

static void DumpFrame(ID3D11ShaderResourceView* srv, const std::wstring& file, UINT w, UINT h) {
    if (!srv) return;
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (!res) return;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex))) && tex) {
        DumpTexture(tex, file, w, h, 8);   // FP16 scRGB only: the layer never runs on another format
        tex->Release();
    }
    res->Release();
}

static void DumpOutput(ID3D11RenderTargetView* rtv, const std::wstring& file, UINT w, UINT h) {
    if (!rtv) return;
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    if (!res) return;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex))) && tex) {
        DumpTexture(tex, file, w, h, 8);
        tex->Release();
    }
    res->Release();
}

// ---------------------------------------------------------------------------------------------
// The run
// ---------------------------------------------------------------------------------------------
// Everything this binds is cleared before returning: a stale SRV hands DWM's own shaders a wrong
// texture and a stale UAV hands them a GPU fault, and DWM reuses this immediate context for its
// own rendering the moment we return.
static void FaldUnbindAll() {
    ID3D11ShaderResourceView* nullSrv[FALD_SRV_SLOTS] = {};
    ID3D11UnorderedAccessView* nullUav[FALD_UAV_SLOTS] = {};
    ID3D11SamplerState* nullSamp[3] = {};
    ID3D11Buffer* nullCBs[4] = {};
    g_ctx->CSSetShaderResources(0, FALD_SRV_SLOTS, nullSrv);
    g_ctx->CSSetUnorderedAccessViews(0, FALD_UAV_SLOTS, nullUav, nullptr);
    g_ctx->CSSetSamplers(0, 1, nullSamp);
    g_ctx->CSSetConstantBuffers(0, 4, nullCBs);                   // b0 FaldCB .. b3 always-on core (shared/fald_core2.h)
    g_ctx->CSSetShaderResources(40, FALD_CORE_SRV_SLOTS, nullSrv);
    g_ctx->CSSetShader(nullptr, nullptr, 0);
    g_ctx->PSSetShaderResources(0, FALD_SRV_SLOTS, nullSrv);
    g_ctx->PSSetShaderResources(40, FALD_CORE_SRV_SLOTS, nullSrv);
    g_ctx->PSSetSamplers(0, 3, nullSamp);                         // s0..s2 (covers RenderLUT's noise/linear samplers too)
    g_ctx->PSSetConstantBuffers(0, 4, nullCBs);                   // b0..b3 (covers RenderLUT's MHC CB at b1 too)
    g_ctx->PSSetShader(nullptr, nullptr, 0);
    g_ctx->VSSetShader(nullptr, nullptr, 0);
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    g_csStale = false;
}

// ---------------------------------------------------------------------------------------------
// GPU timing — a ring of 4 query sets, read back with DONOTFLUSH only once the GPU is done with them,
// so measuring never waits inside DWM's present path. A slot still in flight when its turn comes
// round simply skips timing that frame.
// ---------------------------------------------------------------------------------------------
static void GpuTimingCollect(FaldMonitor* m) {
    FaldCoreTimingSample smp[FaldCoreTiming::kSlots];
    const unsigned int n = FaldCoreTimingCollect(&m->coreTiming, g_ctx, smp, FaldCoreTiming::kSlots);
    for (unsigned int i = 0; i < n; i++) {
        m->gpuSumUs += smp[i].totalUs;
        m->gpuCoreSumUs += smp[i].coreUs;
        m->gpuStarSumUs += smp[i].starUs;
        if (smp[i].totalUs > m->gpuMaxUs) m->gpuMaxUs = smp[i].totalUs;
        m->gpuSamples++;
        m->coreGov.OnSample(smp[i].coreUs);   // the rate-cap governor: the core's time of a finished full run
    }
}

// Returns the slot started for this run, or -1 (no queries, or the slot is still in flight).
static int GpuTimingBegin(FaldMonitor* m) { return FaldCoreTimingBegin(&m->coreTiming, g_ctx, m); }
static void GpuTimingStamp(FaldMonitor* m, int slot, int k) { FaldCoreTimingStamp(&m->coreTiming, g_ctx, slot, k); }
static void GpuTimingEnd(FaldMonitor* m, int slot) { FaldCoreTimingEnd(&m->coreTiming, g_ctx, slot); }

// A debug view is on: the pixel pass again, the view off, inside DesktopLUT's own windows on this monitor (tuning.exempt,
// monitor pixels; shared/fald_exempt.h), so the interface stays readable. The main draw's bindings are still in place;
// only the CB (word 24 = 0), the rasterizer state and the scissor change, and DWM's own rasterizer state and scissor
// rects are put back exactly as they were. No pointer read, no wait: D3D calls on the context the main draw used.
static void DrawExempt(FaldMonitor* m) {
    if (!g_exemptRS) return;
    FaldExemptRect wire[FALD_EXEMPT_WIRE_RECTS], fr[FALD_EXEMPT_FRAME_RECTS];
    const int n = FaldExemptUnpack(m->tuning.exempt, wire);
    if (n == 0) return;
    const int k = FaldExemptToFrame(wire, n, (int)m->exemptMonW, (int)m->exemptMonH, (int)m->width, (int)m->height, fr);
    if (k == 0) return;
    FillCB(m, 1, 0, true, 0);
    ID3D11RasterizerState* prevRS = nullptr;
    g_ctx->RSGetState(&prevRS);
    D3D11_RECT prevScissor[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT prevCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    g_ctx->RSGetScissorRects(&prevCount, prevScissor);
    g_ctx->RSSetState(g_exemptRS);
    for (int i = 0; i < k; i++) {
        const D3D11_RECT rc = { fr[i].x0, fr[i].y0, fr[i].x1, fr[i].y1 };
        g_ctx->RSSetScissorRects(1, &rc);
        g_ctx->Draw(3, 0);
    }
    g_ctx->RSSetState(prevRS);
    if (prevRS) prevRS->Release();
    g_ctx->RSSetScissorRects(prevCount, prevCount ? prevScissor : nullptr);
}

// The always-on core's passes of a run (shared/fald_core2.h), mirror of src/fald.cpp RunCoreZone / RunCoreCap. On the
// partial path they dispatch by the decide pass's arguments and COMPARE what the correction reads of their output with
// the previous run's (the change flags at u5: alpha_z in Z2, the round's cap in its last pass), so the CB they read must
// carry the path bit and, for a cap, its round — written here, whatever pass filled the CB last. A full run binds no
// flags and leaves the CB as it is (the passes read nothing of it that a full run varies).
static void RunCoreZone(FaldMonitor* m, bool partial) {
    if (!m->core2On) return;
    EnsureCsClean();   // (the core's kernels bind only what they read)
    if (partial) { m->runMode = (m->runMode & ~0xFFu) | 1u; FillCB(m, 0); }
    PassScope scope(FALD_HP_CORE_ZONE, partial ? (int)FALD_ARGS_CORE_LATTICE : -1);
    FaldCore2RunZone(m->core2, g_ctx, m->cb, partial ? m->argsBuf : nullptr, FALD_ARGS_CORE_LATTICE, partial ? m->changeFlagsUAV : nullptr,
                     partial ? m->argsLateUAV : nullptr);
}
static void RunCoreCap(FaldMonitor* m, uint32_t round, bool partial) {
    if (!m->core2On) return;
    EnsureCsClean();   // (the core's kernels bind only what they read)
    if (partial) { m->runMode = (m->runMode & ~0xFFu) | 1u; FillCB(m, round); }
    ID3D11ShaderResourceView* gain = (round == 0 && m->gainFused) ? m->gain0SRV : m->gainBSRV;   // the round's (gain, ceiling) map
    const unsigned int slot = round ? FALD_ARGS_CORE_FINE1 : FALD_ARGS_CORE_FINE0;
    PassScope scope(round ? FALD_HP_CORE_CAP1 : FALD_HP_CORE_CAP0, partial ? (int)slot : -1);
    FaldCore2RunCap(m->core2, g_ctx, m->cb, gain, round, partial ? m->argsBuf : nullptr, slot, partial ? m->argsLateUAV : nullptr);
}

// The settings a run's textures depend on besides the panel file and the frame (the change-driven path's settingsSame).
// Hash only fields that affect this monitor's computed textures (excluding exempt rects and the other mode's panelGen).
static unsigned long long SettingsKey(const FaldMonitor* m) {
    // shared/fald_d3d.h FaldComputeSettingsKey: the hook's inputs — the live panel generation of this monitor's mode, the
    // starfield's settings only while it runs (a live swap moves the generation without a rebuild).
    FaldSettingsKeyIn in;
    in.debugMode = m->debugMode; in.pedMode = m->pedMode; in.starOn = m->starOn ? 1u : 0u; in.gainFused = m->gainFused ? 1u : 0u;
    in.convVariant = m->convVariant;
    in.core2Mode = m->core2On ? m->core2Flags : 0u;
    in.hasPanelGen = true; in.panelGen = m->tuning.panelGen[m->isHdr ? 1 : 0];
    FaldSettingsKeyStarHook star;
    if (m->starOn) {
        const DwmHookFaldTuning& t = m->tuning;
        const float sf[11] = { t.starEven, t.starTargetGain, t.starTargetSigma, t.starKeepNits, t.starCapNits, t.starStrength,
                               t.starAreaLo, t.starAreaHi, t.starPeakHi, t.starNbLo, t.starNbHi };
        memcpy(star.f, sf, sizeof(sf));
        star.u[0] = t.starReach; star.u[1] = t.starEvenReach;
        in.star = &star; in.starBytes = sizeof(star);
    }
    in.temporal = &m->tempSettings;
    in.starFuse = CanFuseStar(m);   // the graph the starfield runs: switching it forces a full run
    return FaldComputeSettingsKey(in);
}

// The pixel pass: the intermediate + the standing fields -> the back buffer (the fullscreen triangle, no vertex buffer).
// filt = debug view 7's "filtered" map (t10); partial = the change-driven path's draws (the decide pass's arguments and
// the rects) instead of the whole frame.
static void PixelPassBind(FaldMonitor* m, ID3D11RenderTargetView* dstRTV, ID3D11ShaderResourceView* filt) {
    EnsureCsClean();   // the full compute unbind before the draw: no compute view of the fields may stay bound
    FillCB(m, 1);
    const D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)m->width, (float)m->height, 0.0f, 1.0f };
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->OMSetRenderTargets(1, &dstRTV, nullptr);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_faldVS, nullptr, 0);
    g_ctx->PSSetShader(g_faldPS, nullptr, 0);
    BindCommon(m, false);
    if (m->starFuse != 0u) g_ctx->PSSetShaderResources(FALD_STAR_GATE_SLOT, 1, &m->starGateSRV);   // t20: where Balance can act
    ID3D11ShaderResourceView* fields[2] = { m->bTrueSRV, m->bEstSRV };
    g_ctx->PSSetShaderResources(5, 2, fields);
    g_ctx->PSSetShaderResources(FALD_FIELDS_SLOT, 1, &m->fieldsSRV);   // t39: the same packed (SampleFields)
    g_ctx->PSSetShaderResources(9, 1, &m->gainBSRV);
    // t4 / t10 = debug view 7: instantaneous vs filtered (mode 3: vs the clocks' mean LED state of this frame)
    g_ctx->PSSetShaderResources(4, 1, &m->driveSRV);
    g_ctx->PSSetShaderResources(10, 1, &filt);
    g_ctx->PSSetShaderResources(13, 1, &m->activeSRV[1]);   // debug view 8 (null without a boost LUT)
}

// A held run on a complete state (FaldRun): the pixel pass over this present's rects only — the same triangle, CB and
// bindings as the whole-frame draw, scissored, so every pixel drawn gets the bytes the whole-frame draw gives it.
static void PixelPassRects(FaldMonitor* m, ID3D11RenderTargetView* dstRTV, ID3D11ShaderResourceView* filt) {
    PixelPassBind(m, dstRTV, filt);
    {
        PassScope scope(FALD_HP_PIXEL_RECTS);
        ID3D11RasterizerState* prevRS = nullptr;
        g_ctx->RSGetState(&prevRS);
        D3D11_RECT prevScissor[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT prevCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        g_ctx->RSGetScissorRects(&prevCount, prevScissor);
        g_ctx->RSSetState(g_exemptRS);
        for (const RECT& rc : m->rects) {
            const D3D11_RECT sc = { rc.left, rc.top, rc.right, rc.bottom };
            g_ctx->RSSetScissorRects(1, &sc);
            g_ctx->Draw(3, 0);
        }
        g_ctx->RSSetState(prevRS);
        if (prevRS) prevRS->Release();
        g_ctx->RSSetScissorRects(prevCount, prevCount ? prevScissor : nullptr);
    }
    if (m->debugMode != 0) DrawExempt(m);   // (redraws DesktopLUT's windows whole: the same bytes as they hold outside the rects)
}

static void PixelPass(FaldMonitor* m, ID3D11RenderTargetView* dstRTV, ID3D11ShaderResourceView* filt, bool partial) {
    PixelPassBind(m, dstRTV, filt);
    if (!partial) { PassScope scope(FALD_HP_PIXEL_FULL); g_ctx->Draw(3, 0); }
    else {
        // the whole frame only if anything moved (the decide pass's draw arguments), else the rects DWM re-composed plus
        // any held rects from earlier held runs (the back buffer holds the previous output everywhere else): scissored draws
        // of the same triangle, by the complementary arguments — every changed or previously held pixel is drawn
        { PassScope scope(FALD_HP_PIXEL_FULL, (int)FALD_ARGS_PIXEL); g_ctx->DrawInstancedIndirect(m->argsLateBuf, FALD_ARGS_PIXEL); }
        if (g_exemptRS && (!m->rects.empty() || !m->fast.heldRects.empty())) {
            PassScope scope(FALD_HP_PIXEL_RECTS, (int)FALD_ARGS_PIXEL_RECTS);
            ID3D11RasterizerState* prevRS = nullptr;
            g_ctx->RSGetState(&prevRS);
            D3D11_RECT prevScissor[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
            UINT prevCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            g_ctx->RSGetScissorRects(&prevCount, prevScissor);
            g_ctx->RSSetState(g_exemptRS);
            for (const RECT& rc : m->rects) {       // (1 instance exactly when the whole-frame draw above had none)
                const D3D11_RECT sc = { rc.left, rc.top, rc.right, rc.bottom };
                g_ctx->RSSetScissorRects(1, &sc);
                g_ctx->DrawInstancedIndirect(m->argsLateBuf, FALD_ARGS_PIXEL_RECTS);
            }
            for (const FaldChangeRect& rc : m->fast.heldRects) {   // rects drawn with the standing plan/fields during held runs
                const D3D11_RECT sc = { rc.left, rc.top, rc.right, rc.bottom };
                g_ctx->RSSetScissorRects(1, &sc);
                g_ctx->DrawInstancedIndirect(m->argsLateBuf, FALD_ARGS_PIXEL_RECTS);
            }
            g_ctx->RSSetState(prevRS);
            if (prevRS) prevRS->Release();
            g_ctx->RSSetScissorRects(prevCount, prevCount ? prevScissor : nullptr);
        }
    }
    if (m->debugMode != 0) DrawExempt(m);   // a view: DesktopLUT's windows keep the corrected picture
}

// The governors' status for the host (its FALD panel, Events, state.get): on a state change, and every ~240 runs (the
// numbers). A busy or missing section leaves it for a later present. The core governor's state changes are logged.
static void WriteGovernorStatus(FaldMonitor* m) {
    {
        const FaldCoreGovernorStatus cs = m->coreGov.Status();
        if (cs.generation != m->coreGovLoggedGen) {
            m->coreGovLoggedGen = cs.generation;
            LogF("FALD: pos(%d,%d) %s core governor %s (p90 %.2f ms, budget %.2f ms, a full run every %.0f ms)", m->left, m->top,
                 m->isHdr ? "HDR" : "SDR(ACM)", FaldCoreGovStateName(cs.state), cs.p90Us / 1000.0, cs.budgetUs / 1000.0, cs.spacingMs);
        }
        // a run: no refusal (cleared here; a refusal the section still holds makes this write due now), the twin drops
        uint32_t twinDrops = 0;
        bool refusalKnown = true;
        const bool refusalStale = RefusalForRun(m->left, m->top, m->isHdr, &twinDrops, &refusalKnown);
        const bool due = refusalStale || cs.generation != m->coreGovWrittenGen || ++m->coreGovWriteRuns >= 240u;
        const uint32_t extra = DwmHookFaldCoreExtra(FaldConvSoOf(m->convVariant), (uint32_t)m->convTune.GetState(), m->coreModeWanted,
                                                    m->core2On ? 1 : 0, DWM_HOOK_FALD_REFUSAL_NONE, twinDrops);
        // (refusal table busy: the drop count is unknown this present — the write waits for a later one, never sends 0)
        if (due && refusalKnown && WriteCoreStatus(m->left, m->top, m->isHdr, cs, extra)) {
            m->coreGovWrittenGen = cs.generation; m->coreGovWriteRuns = 0;
            RefusalPublishedByRun(m->left, m->top, m->isHdr, twinDrops);
        }
    }
}

bool FaldPlanPartial(FaldMonitor* m, unsigned long long lutPassKey) {
    if (!m || !m->valid || !m->primed) return false;
    ResolveFeatures(m);                      // the starfield / the core of THIS present (FaldRun resolves again: idempotent)
    const FaldPanelParams& p = m->params;
    m->planSettingsKey = SettingsKey(m);
    FaldChangeInputs in = {};
    in.stateComplete = m->stateComplete; in.settingsSame = m->planSettingsKey == m->lastSettingsKey;
    in.frameKnown = m->touchedOk && lutPassKey != 0 && lutPassKey == m->lastLutPassKey;
    in.newContent = true; in.gainFused = m->gainFused; in.temporalMode = m->tempSettings.mode;
    in.touchedZones = (unsigned int)m->touched.size(); in.totalZones = p.cols * p.rows;
    // (the rects' draws of a partial present are scissored: without that rasterizer state the path is not taken)
    m->planPartial = g_faldPartialOverride != 0 && g_exemptRS != nullptr &&
                     FaldChangeDecide(in, FaldChangeMaxZones(in.totalZones)) == FALD_CHANGE_PARTIAL;
    return m->planPartial;
}

bool FaldRun(FaldMonitor* m, ID3D11RenderTargetView* dstRTV, bool newContent, unsigned long long lutPassKey,
             ID3D11Buffer* frameChanged, unsigned int frameChangedOffset, bool useCleanAsSource) {
    try {
    if (!m || !m->valid || !dstRTV) return false;
    if (useCleanAsSource ? !m->cleanSRV : !m->interSRV) return false;
    m->fast.srcIsClean = useCleanAsSource;   // t0 of every pass of this run (SrcSRV)

    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    ResolveFeatures(m);                      // starfield and the core on or off for THIS frame

    // GPU timing: collect finished slots (no flush, no wait; the rate-cap governor gets each full run's core time).
    GpuTimingCollect(m);
    TuneCollect(m);                          // this monitor's finished conv auto-tune dispatches
    // the clock at rest: what the GPU decided some runs ago (no flush, no wait) — it ends a settle hold with nothing to settle
    FaldClockRestCollect(&m->clkRest, g_ctx, [m](const uint32_t* w) { FaldClockRestNote(m, w[0], w[1], w[2]); });
    const double nowMs = freq.QuadPart > 0 ? (double)t0.QuadPart * 1000.0 / (double)freq.QuadPart : 0.0;
    if (newContent) m->coreGov.OnContentFrame(nowMs);
    // the drive maps the kernels of a round read: round 0 has its own instantaneous map; the panel clock's B_true map —
    // ONE pass per run, read by both rounds — is the round-1 filtered slot, as on main (RunPanelClock; src/fald.cpp has
    // the same)
    auto mapSrv = [m](FaldDriveMap k, uint32_t round) {
        return k == FALD_MAP_FILTERED ? m->driveFiltSRV
             : (k == FALD_MAP_CLOCK_EST ? m->clkEstSRV : (round ? m->driveSRV : m->drive0SRV));
    };

    // The path of this present (FaldPlanPartial, decided before the LUT pass drew the rects or the whole frame into the
    // intermediate; shared/fald_change.h). The settings the plan was made with must still hold (ResolveFeatures above
    // is idempotent between the two); otherwise the full path — the intermediate is whole either way.
    bool partial = m->planPartial && SettingsKey(m) == m->planSettingsKey && m->touchedOk;   // + the routing rule below
    m->planPartial = false;
    const unsigned long long settingsKey = SettingsKey(m);
    const bool useFuse = CanFuseStar(m);     // the starfield's graph of this run (in both keys above)

    // The rate cap (shared/fald_core_governor.h): a full run the governor holds back keeps the standing fields and runs only
    // the pixel pass on the new frame (the intermediate is whole: the plan was not partial) — before the LED-lag
    // bookkeeping, which a held run does not advance (the layer's time stands still between full runs).
    bool held = false;
    if (!partial && m->fieldsStand && settingsKey == m->lastSettingsKey)
        held = g_faldCoreHoldOverride >= 0 ? g_faldCoreHoldOverride == 1 : !m->coreGov.FullAllowed(nowMs);
    if (held) {
        m->runMode = FaldRunModeWord(false, FaldConvSoOf(m->convVariant), 0);
        // 2 = the pixels are newer than the plan: the standing gate's thresholds (a function of the plan) decide, not its
        // "some zone acts" word (the old frame's peaks). Same key as the run that made the gate (held, above).
        m->starFuse = useFuse ? 2u : 0u;
        g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
        // debug view 7's "filtered" map as the last full run bound it (mode 3 without seeded clock textures runs as off)
        const FaldDriveMap filtMap = (m->tempSettings.mode == FALD_TEMPORAL_PANEL && m->clkEstTex && !m->clkSeeded && m->stateValid)
            ? FALD_MAP_CLOCK_EST : FALD_MAP_DRIVE;
        // Only this present's rects, when the state is complete: the last run that was not held drew EVERY pixel with
        // the standing fields (a full run, or a partial one whose undrawn pixels already were), and every held run since
        // drew its rects with them too — so outside this present's rects the back buffer already holds the pixel pass of
        // the standing fields over the source as it is now (the same LUT pass made it: equal keys; the dynamic peak's
        // "changed everywhere" word, which may move every pixel, takes the whole frame). The rects are kept
        // (fast.heldRects) for the next run that is not held: it re-sweeps the zones they touch. Otherwise the whole
        // frame, and the next run plans full.
        const bool heldRects = m->stateComplete && !m->rects.empty() && frameChanged == nullptr && lutPassKey != 0 &&
                               lutPassKey == m->lastLutPassKey && g_exemptRS != nullptr && g_faldHeldRectsOverride != 0;
        if (heldRects) {
            PixelPassRects(m, dstRTV, mapSrv(filtMap, 1));
            for (const RECT& rc : m->rects) {
                if (m->fast.heldRects.size() >= FALD_HELD_RECTS_MAX) { m->fast.heldFullRequired = true; break; }
                const FaldChangeRect x = { (int)rc.left, (int)rc.top, (int)rc.right, (int)rc.bottom };
                m->fast.heldRects.push_back(x);   // (within the capacity reserved at build: no heap)
            }
        } else {
            PixelPass(m, dstRTV, mapSrv(filtMap, 1), false);
            m->stateComplete = false;         // the standing textures are not this frame's: the next present that is not held plans full
        }
        m->framesRun++; m->heldRuns++;
        m->lastPartial = false; m->lastRunKind = 2;
        FaldUnbindAll();
        // Ask the host to kick DWM once more so a static desktop whose last frame was held gets a deferred full run.
        if (m->settleEvt) SetEvent(m->settleEvt);
        WriteGovernorStatus(m);
        QueryPerformanceCounter(&t1);
        if (freq.QuadPart > 0) m->lastRunUs = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)freq.QuadPart;
        return true;
    }

    // Pop any armed dump request only after the held early-return so a held run never discards it.
    std::wstring dumpDir;
    {
        bool hostDump = false;
        AcquireSRWLockExclusive(&g_dumpLock);
        const bool armed = g_dumpHostArmed || !g_dumpDir.empty();
        if (armed && (!g_dumpFilterPos || (m->left == g_dumpLeft && m->top == g_dumpTop))) {
            hostDump = g_dumpHostArmed;
            if (!hostDump) dumpDir = std::move(g_dumpDir);
            g_dumpDir.clear();
            g_dumpHostArmed = false;
            g_dumpFilterPos = false;
        }
        ReleaseSRWLockExclusive(&g_dumpLock);
        if (hostDump) dumpDir = HostDumpDirectory(m->left, m->top);   // the directory + its log line, no lock held
    }

    // LED lag (temporal drive state): the bookkeeping is shared/fald_temporal.cpp, the SAME code the overlay runs
    // (FaldTemporalBeginRun / EndRun); only the D3D side is here. The panel clock's textures exist only in mode 3.
    bool clockOk = false;
    if (m->tempSettings.mode == FALD_TEMPORAL_PANEL) clockOk = EnsureClock(m);
    else if (m->clkStateTex[0] || m->clkStateTex[1] || m->clkPrevTex || m->clkEstTex) ReleaseClock(m);
    LARGE_INTEGER qpcNow;
    QueryPerformanceCounter(&qpcNow);
    const FaldTemporalRun trun = FaldTemporalBeginRun(m, m->tempSettings, clockOk, qpcNow.QuadPart, freq.QuadPart, m->refreshMs);
    // The routing rule (src/fald.cpp has the same): the kernels must read the maps the previous run's fields were made
    // from. A run that (re-)seeds the panel clock reads the instantaneous drives where the clock runs before and after it
    // read the clock's maps; the GPU compares each map with its own previous value, not one map with another, so a
    // changed routing takes the full path (the intermediate is whole either way: the rects were drawn into the previous
    // frame through the same pass).
    // A diagnostic field dump must compute fresh bTrue / bEst even on a quiet desktop (normal runs skip writing them).
    if (!dumpDir.empty()) partial = false;
    if (partial && (trun.trueMap != m->lastTrueMap || trun.estMap != m->lastEstMap)) partial = false;
    if (!partial) m->coreGov.OnFullRun(nowMs);
    // Gate governor GPU timing strictly on full runs (!partial) after the routing rule settles.
    const int ts = !partial ? GpuTimingBegin(m) : -1;

    if (partial && !m->touched.empty()) {                             // the list for the sweeps (t38)
        D3D11_MAPPED_SUBRESOURCE map;
        if (SUCCEEDED(g_ctx->Map(m->zoneListBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
            memcpy(map.pData, m->touched.data(), m->touched.size() * sizeof(uint32_t));
            g_ctx->Unmap(m->zoneListBuf, 0);
        }
    }
    m->starFuse = useFuse ? 1u : 0u;                                  // before any FillCB of this run
    if (useFuse && ++m->starRunSeq == 0u) m->starRunSeq = 1u;         // this run's zone stamps (a stamp of another run counts as none)
    m->runMode = FaldRunModeWord(partial, FaldConvSoOf(m->convVariant), (unsigned int)m->touched.size())
               | (dumpDir.empty() ? FALD_RUN_SKIP_BFIELDS : 0u);

    // No render target may be bound while the passes write their UAVs.
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);

    // The always-on core (shared/fald_core2.h): stateless, its CB per run — before the starfield: S0F, the fused graph's
    // first sweep, already forms round 0's core statistics (b3)
    if (m->core2On) { EnsureCsClean(); FaldCore2BeginRun(m->core2, g_ctx, m->core2Flags); }

    // Starfield first: every pass below reads Balance(source) from its plan. Partial: S0 on the touched zones, then the
    // plan and a full round-0 sweep only if a zone's star statistic moved (the decide pass's arguments).
    const StatDispatch stat0Full = { false, true, FALD_ARGS_STAT0_FULL, FALD_ARGS_STAT0_FULL_COMBINE };
    const StatDispatch stat0Part = { true, true, FALD_ARGS_STAT0_PART, FALD_ARGS_STAT0_PART_COMBINE };
    const StatDispatch stat1Full = { false, true, FALD_ARGS_STAT1_FULL, FALD_ARGS_STAT1_FULL_COMBINE };
    const StatDispatch stat1Part = { true, true, FALD_ARGS_STAT1_PART, FALD_ARGS_STAT1_PART_COMBINE };
    // The caller's "the frame changed everywhere" (hook_fald.h frameChanged: the dynamic tone map's peak moved, decided on
    // the GPU): copied into changeFlags[3], GPU to GPU, and the decide pass before any sweep orders S0 and round 0's sweep
    // in full when it is set; every later decide takes it as "moved" (fald_change.h). Without such a caller the flag is 0.
    const bool frameMayChange = partial && frameChanged != nullptr;
    if (frameMayChange) {
        const D3D11_BOX box = { frameChangedOffset, 0, 0, frameChangedOffset + 4u, 1, 1 };
        { PassScope scope(FALD_HP_PREDECIDE); g_ctx->CopySubresourceRegion(m->changeFlagsBuf, 0, FALD_CHANGE_FLAG_FRAME_BYTES, 0, 0, frameChanged, 0, &box); }
        RunDecide(m, 3, true);
    }
    if (m->starFuse != 0u) {   // the fused graph: S0F is round 0's sweep too; S3 then lists the zones Balance can change
        RunStarFuse(m, partial, false, frameMayChange); if (frameMayChange) RunStarFuse(m, false, true);
        if (partial) RunDecide(m, 2, true);    // empties the star list, orders S1 / S2 and S3 (a full run: S2 empties it)
        RunStarPlan(m, partial);
        RunStarList(m, partial);
    } else if (m->starOn) {
        if (!partial) RunStar(m);
        else {   // S0 on the touched zones; the plan passes if a statistic moved — they re-order round 0's sweep in full if the PLAN moved
            RunStarS0(m, true, false, frameMayChange); if (frameMayChange) RunStarS0(m, false, true);
            RunDecide(m, 2, true); RunStarPlan(m, true);
        }
    }
    GpuTimingStamp(m, ts, 1);                    // the starfield's share
    GpuTimingStamp(m, ts, 2);                    // (stamps 2 - 1, 4 - 3, 6 - 5: the flank fade's slots, now empty)
    if (trun.clock.runPass) RunPanelClock(m, partial);   // mode 3: this frame's LED state comes from PAST frames only

    // Two inverse rounds. Round 0's output is what round 1's statistic and boost count see, so the
    // panel's own response is accounted for in the frame it actually receives.
    // Partial: the sweeps on the touched zones (the whole lattice when the starfield / round 0 moved), the rest by the
    // decide pass's arguments — the core's passes included (src/fald.cpp has the same order).
    if (m->starFuse != 0u) RunStatStarList(m, partial);   // S0F swept round 0: only the zones Balance can change are left
    else if (!partial) RunStat(m, 0);
    else if (!m->starOn && !frameMayChange) RunStat(m, 0, kStatPartial);   // (else the pre-decide's / decide(2)'s arguments)
    else { RunStat(m, 0, stat0Full); RunStat(m, 0, stat0Part); }
    RunDecide(m, 0, partial);                 // round 0's boost (boostTex[0]); partial: what follows from the flags
    RunCoreZone(m, partial);                  // alpha, the gate (partial: only when a zone's statistics moved; alpha_z compared)
    RunConv(m, mapSrv(trun.trueMap, 0), mapSrv(trun.estMap, 0), m->boostSRV[0], 0, partial);
    RunGain(m, 0, partial);
    RunCoreCap(m, 0, partial);                // round 0's cap from round 0's gain (the round-1 statistic reads it)
    GpuTimingStamp(m, ts, 3);
    GpuTimingStamp(m, ts, 4);
    if (!partial) RunStat(m, 1);
    else { RunStat(m, 1, stat1Full); RunStat(m, 1, stat1Part); }
    RunDecide(m, 1, partial);                 // round 1's boost (boostTex[1]); partial: the convolution, the gain, the cap, the pixel pass
    RunConv(m, mapSrv(trun.trueMap, 1), mapSrv(trun.estMap, 1), m->boostSRV[1], 1, partial);
    RunGain(m, 1, partial);
    RunCoreCap(m, 1, partial);                // round 1's cap from round 1's gain (the pixel pass reads it)
    GpuTimingStamp(m, ts, 5);
    GpuTimingStamp(m, ts, 6);
    m->framesRun++;
    m->lastPartial = partial; m->lastRunKind = partial ? 1 : 0;

    EnsureCsClean();                          // (the copies below write textures the passes read: nothing left bound)
    if (!dumpDir.empty()) {                   // before the commit: the state files are the maps the passes read
        DumpFields(m, dumpDir);
        DumpFrame(SrcSRV(m), dumpDir + L"fald_frame.rgba16f", m->width, m->height);
    }

    // LED lag commit (the copies; FaldTemporalEndRun below does the settle accounting)
    if (trun.panel) {                         // round 1's instantaneous map is the next frame's target; a seeding run
        PassScope scope(FALD_HP_COMMIT);
        if (trun.clock.seedStates) {          // takes the panel as settled on this frame (both clocks)
            g_ctx->CopyResource(m->clkStateTex[0], m->driveTex);
            g_ctx->CopyResource(m->clkStateTex[1], m->driveTex);
        }
        if (trun.clock.commitPrev) g_ctx->CopyResource(m->clkPrevTex, m->driveTex);
    }
    FaldTemporalEndRun(m, trun, newContent);

    // pixel pass: source + fields -> the back buffer (fullscreen triangle, no vertex buffer)
    PixelPass(m, dstRTV, mapSrv(trun.debugFiltMap, 1), partial);
    GpuTimingEnd(m, ts);
    if (!partial && m->convTune.Active()) TuneConvDispatch(m, mapSrv(trun.trueMap, 1), mapSrv(trun.estMap, 1));   // one timed dispatch on full runs
    // what this run leaves behind for the next present's plan (shared/fald_change.h); the held runs' rects were re-swept
    // (FaldUpdateCleanImpl put their zones in this run's list) or this run was full
    m->fast.heldRects.clear(); m->fast.heldFullRequired = false;
    m->stateComplete = true;
    m->fieldsStand = true;
    m->lastSettingsKey = settingsKey;
    m->lastLutPassKey = lutPassKey;
    m->lastTrueMap = trun.trueMap; m->lastEstMap = trun.estMap;

    if (!dumpDir.empty()) {
        DumpOutput(dstRTV, dumpDir + L"fald_out.rgba16f", m->width, m->height);
        // Completion sentinel written strictly AFTER fald_out.rgba16f is closed so the host copy thread
        // in RequestDwmHookFaldDump never reads a half-written output dump.
        FILE* sf = nullptr;
        if (_wfopen_s(&sf, (dumpDir + L"fald_dump.txt").c_str(), L"w") == 0 && sf) {
            fprintf(sf, "pos=%d,%d mode=%s size=%ux%u\n", m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", m->width, m->height);
            fclose(sf);
        }
        LogF("FALD: field dump written (pos %d,%d, %s)", m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)");
    }

    FaldUnbindAll();

    // LED-lag settle hold: DWM presents nothing on a static desktop, so while this monitor still owes settle frames ask
    // the host to keep DWM composing it (dwm_hook_config.h DWM_HOOK_FALD_SETTLE_EVENT). One SetEvent per run while
    // pending — no wait, no I/O. The host creates the event; opening it is retried rarely, never per frame.
    // LED-lag settle hold (dwm_hook_config.h DWM_HOOK_FALD_SETTLE_EVENT_FMT): while this monitor owes settle frames
    // ask the host to keep DWM composing it; CONTENT tells it content is flowing anyway (no kick needed then).
    // SetEvent only — no wait, no I/O. Events are opened rarely (the host creates them), never per frame.
    const bool pending = FaldTemporalSettlePending(m);
    if (pending || newContent) {
        if ((!m->settleEvt || !m->contentEvt) && (m->evtOpenTick++ % 120u) == 0u) {
            wchar_t name[96];
            if (!m->settleEvt) {
                swprintf_s(name, DWM_HOOK_FALD_SETTLE_EVENT_FMT, m->left, m->top);
                m->settleEvt = OpenHostEvent(name);
            }
            if (!m->contentEvt) {
                swprintf_s(name, DWM_HOOK_FALD_CONTENT_EVENT_FMT, m->left, m->top);
                m->contentEvt = OpenHostEvent(name);
            }
        }
        if (newContent && m->contentEvt) SetEvent(m->contentEvt);
        if (pending && m->settleEvt) SetEvent(m->settleEvt);
    }

    // The governors' status for the host (its FALD panel, Events, state.get)
    WriteGovernorStatus(m);

    QueryPerformanceCounter(&t1);
    if (freq.QuadPart > 0)
        m->lastRunUs = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)freq.QuadPart;
    // The cost of the whole layer, logged rarely: overrunning DWM's present budget stutters the whole
    // desktop, and a number beats a guess. ~every 10 s at 60 Hz. CPU = submission time in the present
    // path; GPU = the timestamp queries' average / max over the interval, and the starfield share.
    if (partial) m->partialRuns++;
    if ((m->framesRun % 600ull) == 1ull) {
        if (m->gpuSamples > 0)
            LogF("FALD: pos(%d,%d) %s frame %llu, CPU %.0f us | GPU avg %.0f us (core %.0f), max %.0f us, starfield %.0f us (%u samples) [star %s, core mode %u %s, partial runs %llu, held runs %llu, governor %s, clock runs %u (at rest %llu)]",
                 m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", m->framesRun, m->lastRunUs,
                 m->gpuSumUs / m->gpuSamples, m->gpuCoreSumUs / m->gpuSamples, m->gpuMaxUs, m->gpuStarSumUs / m->gpuSamples, m->gpuSamples,
                 m->starOn ? (m->starFuse ? "on (fused)" : "on (separate)") : "off", m->coreModeWanted, m->core2On ? FaldCoreModeName(m->coreModeWanted) : "C",
                 m->partialRuns, m->heldRuns, FaldCoreGovStateName(m->coreGov.State()), m->clkRunSeq, m->clkRestRuns);
        else
            LogF("FALD: pos(%d,%d) %s frame %llu, CPU %.0f us/frame in the present path (no GPU timing yet) [star %s]",
                 m->left, m->top, m->isHdr ? "HDR" : "SDR(ACM)", m->framesRun, m->lastRunUs,
                 m->starOn ? (m->starFuse ? "on (fused)" : "on (separate)") : "off");
        m->gpuSumUs = m->gpuStarSumUs = m->gpuMaxUs = m->gpuCoreSumUs = 0.0;
        m->gpuSamples = 0;
    }
    return true;
    } catch (...) {
        LOG_ONLY_ONCE("FALD: exception in FaldRun — unbinding and falling back to intermediate copy")
        if (g_ctx) FaldUnbindAll();
        if (m) { m->stateComplete = false; m->fieldsStand = false; }
        return false;
    }
}

#ifdef DLUT_HOOK_TESTING
// ---------------------------------------------------------------------------------------------
// Test seams (tests/test_fald_hook.cpp): compiled into the test exe only, never into the DLL
// ---------------------------------------------------------------------------------------------
// A live panel delivery without the named section (the section path is IngestDelivery's; this is the rest of it).
bool FaldTestDeliver(int left, int top, bool isHdr, unsigned int gen, const void* payload, size_t bytes) {
    FaldPanelLockGuard lock(g_panelsLock, true);
    if (!g_panels.Wants(left, top, isHdr, gen)) return false;
    std::string err;
    const uint32_t ack = g_panels.Deliver(left, top, isHdr, gen, payload, bytes, err);
    if (ack == DWM_HOOK_FALD_PANEL_ACK_INGESTED) NoteSlotChanged(left, top, isHdr);
    RefreshAnyPanelPresent();
    return ack == DWM_HOOK_FALD_PANEL_ACK_INGESTED;
}
unsigned int FaldTestCoreGovState(const FaldMonitor* m) { return m ? (unsigned int)m->coreGov.State() : 0u; }
unsigned long long FaldTestHeldRuns(const FaldMonitor* m) { return m ? m->heldRuns : 0ull; }
ID3D11Buffer* FaldTestCB(FaldMonitor* m) { return m ? m->cb : nullptr; }
unsigned long long FaldTestClockElapsed(const FaldMonitor* m) { return m ? m->clkElapsed : 0ull; }
bool FaldTestClockSeeded(const FaldMonitor* m) { return m && m->clkSeeded; }
bool FaldTestLastPartial(const FaldMonitor* m) { return m && m->lastPartial; }
ID3D11Buffer* FaldTestArgs(FaldMonitor* m) { return m ? m->argsBuf : nullptr; }
ID3D11Buffer* FaldTestLateArgs(FaldMonitor* m) { return m ? m->argsLateBuf : nullptr; }
ID3D11Buffer* FaldTestStarGate(FaldMonitor* m) { return m ? m->starGateBuf : nullptr; }
unsigned int FaldTestLastRunKind(const FaldMonitor* m) { return m ? m->lastRunKind : 0u; }
unsigned int FaldTestConvTuneState(const FaldMonitor* m) { return m ? (unsigned int)m->convTune.GetState() : 0u; }
unsigned int FaldTestConvSo(const FaldMonitor* m) { return m ? FaldConvSoOf(m->convVariant) : 0u; }
ID3D11Buffer* FaldTestClockRestWords(FaldMonitor* m) { return m ? m->clkRest.words : nullptr; }
ID3D11Buffer* FaldTestClockLevels(FaldMonitor* m) { return m ? m->clkRest.levels : nullptr; }
unsigned long long FaldTestClockRestRuns(const FaldMonitor* m) { return m ? m->clkRestRuns : 0ull; }
unsigned int FaldTestClockRestSeq(const FaldMonitor* m) { return m ? m->clkRestSeq : 0u; }
bool FaldTestClockRestKnown(const FaldMonitor* m) { return m && m->clkRestKnown; }
unsigned int FaldTestClockRunSeq(const FaldMonitor* m) { return m ? m->clkRunSeq : 0u; }
unsigned int FaldTestSettleLeft(const FaldMonitor* m) { return m ? m->settleLeft : 0u; }
unsigned int FaldTestHeldRectCount(const FaldMonitor* m) { return m ? (unsigned int)m->fast.heldRects.size() : 0u; }
bool FaldTestHasIntermediate(const FaldMonitor* m) { return m && m->interTex != nullptr; }
unsigned int FaldTestConvVariantsBuilt(const FaldMonitor* m) {
    unsigned int bits = 0;
    if (m) for (unsigned int v = 0; v < FALD_CONV_TUNE_VARIANTS; v++) if (m->kTrueBufV[v] && m->kEstBufV[v]) bits |= 1u << v;
    return bits;
}
bool FaldTestHasTuneScratch(const FaldMonitor* m) { return m && m->tuneTrueTex && m->tuneEstTex && m->tuneFieldsTex; }
ID3D11Texture2D* FaldTestClockTex(FaldMonitor* m, unsigned int which) {
    if (!m) return nullptr;
    return which == 0u ? m->clkStateTex[0] : (which == 1u ? m->clkStateTex[1] : (which == 2u ? m->clkPrevTex : (which == 3u ? m->driveFiltTex : m->clkEstTex)));
}
const char* FaldHookPassName(unsigned int pass) {
    static const char* const names[FALD_HP_COUNT] = {
        "clean_copy", "predecide", "star_s0", "star_s0_full", "decide_star", "star_s1", "star_s2", "star_s3", "clock_watch", "clock",
        "stat0", "stat0_full", "decide0", "core_zone", "conv0", "gain0", "core_cap0",
        "stat1", "stat1_full", "decide1", "conv1", "gain1", "core_cap1",
        "commit", "pixel_full", "pixel_rects", "tune" };
    return pass < FALD_HP_COUNT ? names[pass] : "?";
}
#endif
