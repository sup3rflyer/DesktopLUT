// FALD context-dependence correction — resources, passes, debug dump. See fald.h / shared/fald_shader.h.
#include "fald.h"
#include "../shared/fald_shader.h"
#include "../shared/fald_shader_set.h"   // the layer's shaders as one list + their shipped bytecode
#include "../shared/fald_d3d.h"          // the resource factories, the CB packer + upload, the settings key (both hosts)
#include "fald_core_status.h"
#include "types.h"
#include "globals.h"
#include "settings.h"                 // GetIniPath: the conv auto-tune's cache file lives next to the INI
#include "../shared/dwm_hook_config.h"   // DwmHookFaldCoreExtra: the status word (conv variant / tune state / core mode) the overlay publishes too
#include <d3dcompiler.h>
#include <fstream>
#include <iostream>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>

static ID3D11ComputeShader* g_faldStatCS = nullptr;
static ID3D11ComputeShader* g_faldConvCS[FALD_CONV_SO_VARIANTS] = {};   // pass 2, one per sub-offsets-per-thread variant
static ID3D11ComputeShader* g_faldGainCS = nullptr;
static ID3D11ComputeShader* g_faldBlurCS = nullptr;
static ID3D11ComputeShader* g_faldGainBlurCS = nullptr;   // passes 2b + 2c fused (fald_shader.h g_faldGainBlurSource)
static ID3D11ComputeShader* g_faldDecideCS = nullptr;     // the change-driven path's decide pass (g_faldDecideSource)
static ID3D11ComputeShader* g_faldPanelClockCS = nullptr; // pass 1c: the two parity clocks' LED states (temporal mode 3 only)
static ID3D11ComputeShader* g_faldPanelClockWatchCS = nullptr; // pass 1c-0: the clock at rest (shared/fald_temporal.h); null = never rests
static ID3D11ComputeShader* g_faldStarStatCS = nullptr;   // starfield balancing S0: star statistic of the source frame
static ID3D11ComputeShader* g_faldStarWeightCS = nullptr; // S1: tapered protection field + zone weights
static ID3D11ComputeShader* g_faldStarPlanCS = nullptr;   // S2: target + the plan the pixels sample
// The zone sweeps' combine variants (work guide C14; fald_shader.h above ZoneSlices): run only for a lattice whose zones
// hold more than FALD_ZONE_SLICE_PX pixels, after the sliced pass, to fold its partials and finish each zone. Optional:
// a compile failure costs only the lattices that need them (Build / EnsureStar refuse those).
static ID3D11ComputeShader* g_faldStatCombineCS = nullptr;
static ID3D11ComputeShader* g_faldStarStatCombineCS = nullptr;
// The fused star graph (the rules above g_faldStarFuseSource in fald_shader.h), all optional: S0F (lattices of one slice per
// zone: the first; of more: the slice + combine variants) and S3. A missing one = the starfield runs unfused
// (StarFuseShadersReady; FaldResources::starFuse 0).
static ID3D11ComputeShader* g_faldStarFuseCS = nullptr;
static ID3D11ComputeShader* g_faldStarFuseSliceCS = nullptr;
static ID3D11ComputeShader* g_faldStarFuseCombineCS = nullptr;
static ID3D11ComputeShader* g_faldStarListCS = nullptr;
static ID3D11PixelShader* g_faldPS = nullptr;
static ID3D11SamplerState* g_faldSampler = nullptr;
// DesktopLUT's own windows while a view is on (shared/fald_exempt.h): the pixel pass again, scissored, the view off.
// Optional: without it a view covers the whole screen, as before.
static ID3D11RasterizerState* g_faldExemptRS = nullptr;
static std::mutex g_faldExemptMutex;
static std::vector<FaldExemptRect> g_faldExemptDesktop;   // the host's list, desktop pixels (empty = no view on)
std::atomic<bool> g_faldCoreForce{ false };   // INI [General] FaldCoreForce (fald.h)

// The core passes' test seam (fald.h FaldCorePassHook): null in production.
FaldCorePassHook* g_faldCorePassHook = nullptr;
static const char* const kFaldCorePassNames[FALD_PASS_COUNT] = {
    "star_s0", "star_s1", "star_s2", "clock",
    "stat0", "conv0", "gain0", "blur_h0", "blur_v0", "copy0",
    "stat1", "conv1", "gain1", "blur_h1", "blur_v1", "copy1",
    "commit", "pixel", "decide_s", "decide0", "decide1", "star_s3" };
const char* FaldCorePassName(unsigned int pass) { return pass < FALD_PASS_COUNT ? kFaldCorePassNames[pass] : "?"; }
struct FaldPassScope {
    unsigned int p;
    explicit FaldPassScope(unsigned int pass) : p(pass) { if (g_faldCorePassHook) g_faldCorePassHook->Before(g_context, p); }
    ~FaldPassScope() { if (g_faldCorePassHook) g_faldCorePassHook->After(g_context, p); }
};

static const unsigned int FALD_FILE_POLL_FRAMES = 120;   // ~2 s at 60 Hz between params-file stamp checks
// (FALD_RESUME_GAP_MS and the temporal helpers — the panel clock, the settle accounting and the per-run orchestration —
// live in shared/fald_temporal.cpp, shared with the DWM hook.)

// Starfield balancing settings: every field into its documented range (DLC StarfieldParams; the mock's validation
// uses the same limits). NaN -> the default. The smoothstep pairs stay ordered (hi >= lo).
void FaldStarfieldClamp(FaldStarfieldSettings& s) {
    // The one clamp both paths run (the hook applies it to the tuning tail: shared/fald_starfield.h).
    FaldSanitizeStarfieldFields(s.even, s.targetGain, s.targetSigma, s.keepNits, s.capNits, s.strength,
                                s.areaLo, s.areaHi, s.peakHi, s.nbLo, s.nbHi, s.reach, s.evenReach);
}

static void ComputeFlatResponse(FaldResources* r);   // defined with the passes below
static bool SelectConvVariant(FaldResources* r, unsigned int v);   // the conv pass's variant in use (with the passes below)
static bool EnsureConvVariantBuffers(FaldResources* r, unsigned int v);   // a variant's tables, on demand (with the passes below)
static void StartConvTune(FaldResources* r);                       // the auto-tune at build: the cache, or tuning
#include "../shared/fald_core2.h"

// The trace file is a development instrument: only with DLUT_FALD_TRACE=1 in the environment (read once per process).
// Without it a normal run never opens, creates or appends fald_trace.log.
int g_faldTraceOverride = -1;
static bool FaldTraceEnabled() {
    const int o = g_faldTraceOverride;
    if (o >= 0) return o != 0;
    static const bool on = [] {
        char v[8] = {};
        const DWORD n = GetEnvironmentVariableA("DLUT_FALD_TRACE", v, (DWORD)sizeof(v));
        return n == 1 && v[0] == '1';
    }();
    return on;
}

void FaldTrace(const char* msg) {
    if (!FaldTraceEnabled()) return;
    static std::mutex m;
    static std::wstring path;
    std::lock_guard<std::mutex> lk(m);
    if (path.empty()) {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring s(exe); size_t k = s.find_last_of(L"\\/");
        path = (k == std::wstring::npos ? L"" : s.substr(0, k + 1)) + L"fald_trace.log";
    }
    // Bounded: past 1 MB the file becomes fald_trace.old.log (replacing the previous one) and a new one
    // starts, so the two together never hold more than ~2 MB however long the app runs. (The size comes
    // from the file system: an append stream's tellp() is 0 until its first write.)
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) &&
        (fa.nFileSizeHigh != 0 || fa.nFileSizeLow > (1u << 20))) {
        std::wstring old = path;
        old.replace(old.size() - 4, 4, L".old.log");
        if (!MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING))
            std::ofstream(path, std::ios::trunc);   // the old copy is held open elsewhere: start over in place
    }
    std::ofstream f(path, std::ios::app);
    f << GetTickCount64() << " [" << GetCurrentThreadId() << "] " << msg << "\n";
}

// ---------------------------------------------------------------------------------------------
// Shaders
// ---------------------------------------------------------------------------------------------
static bool CompileOne(const std::string& src, const char* name, const char* target, ID3DBlob** blob) {
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(src.c_str(), src.size(), name, nullptr, nullptr, "main", target, 0, 0, blob, &err);
    if (FAILED(hr)) {
        std::cerr << "[FALD] " << name << " compile error: " << (err ? (const char*)err->GetBufferPointer() : "?") << std::endl;
        if (err) err->Release();
        return false;
    }
    if (err) err->Release();
    return true;
}

FaldShaderSources FaldDefaultShaderSources() {
    FaldShaderSources s;
    s.common = g_faldCommonSource; s.stat = g_faldStatSource; s.conv = g_faldConvSource; s.gain = g_faldGainSource;
    s.blur = g_faldBlurSource; s.gainBlur = g_faldGainBlurSource; s.panelClock = g_faldPanelClockSource;
    s.starStat = g_faldStarStatSource; s.starWeight = g_faldStarWeightSource;
    s.starPlan = g_faldStarPlanSource; s.zoneCombineDefine = g_faldZoneCombineDefine; s.pixel = g_faldPixelSource;
    s.decide = g_faldDecideSource;
    s.starFuse = g_faldStarFuseSource; s.starFuseSliceDefine = g_faldStarFuseSliceDefine;
    s.starFuseCombineDefine = g_faldStarFuseCombineDefine; s.starList = g_faldStarListSource;
    return s;
}

// The layer's shaders from the SHIPPED BYTECODE (shared/fald_bytecode.h through fald_shader_set.h: D3DCompile of the same
// text, held to it by tests/test_fald_core2.cpp): creating them takes a few ms where compiling them took ~1.1 s of every
// start, FALD in use or not. False = a blob is missing or the device refused one (the caller then compiles from source).
static bool InitFaldShadersFromBytecode() {
    struct { unsigned int id; ID3D11ComputeShader** cs; bool required; } list[] = {
        { FALD_SH_STAT, &g_faldStatCS, true }, { FALD_SH_STAT_COMBINE, &g_faldStatCombineCS, false },
        { FALD_SH_CONV1, &g_faldConvCS[0], true }, { FALD_SH_CONV2, &g_faldConvCS[1], true },
        { FALD_SH_CONV4, &g_faldConvCS[2], true }, { FALD_SH_CONV8, &g_faldConvCS[3], true },
        { FALD_SH_GAIN, &g_faldGainCS, true }, { FALD_SH_BLUR, &g_faldBlurCS, true }, { FALD_SH_GAIN_BLUR, &g_faldGainBlurCS, true },
        { FALD_SH_DECIDE, &g_faldDecideCS, true }, { FALD_SH_PANEL_CLOCK, &g_faldPanelClockCS, true },
        { FALD_SH_PANEL_CLOCK_WATCH, &g_faldPanelClockWatchCS, false },
        { FALD_SH_STAR_STAT, &g_faldStarStatCS, true }, { FALD_SH_STAR_STAT_COMBINE, &g_faldStarStatCombineCS, false },
        { FALD_SH_STAR_WEIGHT, &g_faldStarWeightCS, true }, { FALD_SH_STAR_PLAN, &g_faldStarPlanCS, true },
        { FALD_SH_STAR_FUSE, &g_faldStarFuseCS, false }, { FALD_SH_STAR_FUSE_SLICE, &g_faldStarFuseSliceCS, false },   // the fused
        { FALD_SH_STAR_FUSE_COMBINE, &g_faldStarFuseCombineCS, false }, { FALD_SH_STAR_LIST, &g_faldStarListCS, false },   // star graph
    };
    for (const auto& e : list) {
        const FaldShaderBlobRef b = FaldShaderBytecode(e.id);
        if (b.size == 0 || FAILED(g_device->CreateComputeShader(b.data, b.size, nullptr, e.cs))) {
            *e.cs = nullptr;
            if (e.required) return false;
        }
    }
    const FaldShaderBlobRef ps = FaldShaderBytecode(FALD_SH_PIXEL);
    if (ps.size == 0 || FAILED(g_device->CreatePixelShader(ps.data, ps.size, nullptr, &g_faldPS))) { g_faldPS = nullptr; return false; }
    bool core = true;                                         // the always-on core (shared/fald_core2.h): optional
    for (unsigned int k = 0; k < FALD_CORE2_SHADERS; k++) {
        const FaldShaderBlobRef b = FaldShaderBytecode(FALD_SH_CORE_Z1 + k);
        core = FaldCore2CreateShader(g_device, k, b.data, b.size) && core;
    }
    if (!core) { FaldCore2ReleaseShaders(); std::cerr << "[FALD] always-on core shaders unavailable (the setting runs as off)" << std::endl; }
    return true;
}

static bool InitFaldStates() {
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(g_device->CreateSamplerState(&sd, &g_faldSampler))) { std::cerr << "[FALD] sampler failed" << std::endl; return false; }
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; rd.ScissorEnable = TRUE;
    if (FAILED(g_device->CreateRasterizerState(&rd, &g_faldExemptRS))) {
        g_faldExemptRS = nullptr;
        std::cerr << "[FALD] rasterizer state for the views' window exemption failed: a view covers DesktopLUT's windows too" << std::endl;
    }
    return true;
}

bool InitFaldShaders() {
    if (!g_device) return false;
    if (InitFaldShadersFromBytecode() && InitFaldStates()) {
        std::cout << "FALD correction shaders: created from the shipped bytecode" << std::endl;
        return true;
    }
    // no usable bytecode (a placeholder header, a device that refuses a blob): this process may compile — the text is the same
    ReleaseFaldShaders();
    std::cerr << "[FALD] the shipped shader bytecode could not be used - compiling from source" << std::endl;
    return InitFaldShadersFrom(FaldDefaultShaderSources());
}

bool InitFaldShadersFrom(const FaldShaderSources& src) {
    if (!g_device) return false;
    struct ShaderFailGuard {
        bool ok = false;
        ~ShaderFailGuard() { if (!ok) ReleaseFaldShaders(); }
    } guard;
    ID3DBlob* b = nullptr;
    std::string common = src.common;
    if (!CompileOne(common + src.stat, "FaldStatCS", "cs_5_0", &b)) return false;
    HRESULT hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldStatCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(stat) failed" << std::endl; return false; }
    for (unsigned int v = 0; v < FALD_CONV_SO_VARIANTS; v++) {   // the conv pass per variant (fald_shader.h FALD_CONV_SO)
        if (!CompileOne(std::string(g_faldConvSoDefine[v]) + common + src.conv, "FaldConvCS", "cs_5_0", &b)) return false;
        hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldConvCS[v]);
        b->Release(); b = nullptr;
        if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(conv " << FaldConvSoOf(v) << ") failed" << std::endl; return false; }
    }
    if (!CompileOne(common + src.gain, "FaldGainCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldGainCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(gain) failed" << std::endl; return false; }
    if (!CompileOne(common + src.blur, "FaldBlurCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldBlurCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(blur) failed" << std::endl; return false; }
    if (!CompileOne(common + src.gainBlur, "FaldGainBlurCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldGainBlurCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(gain+blur) failed" << std::endl; return false; }
    if (!CompileOne(common + src.decide, "FaldDecideCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldDecideCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(decide) failed" << std::endl; return false; }
    if (!CompileOne(common + src.panelClock, "FaldPanelClockCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldPanelClockCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(panel clock) failed" << std::endl; return false; }
    if (CompileOne(common + g_faldPanelClockWatchSource, "FaldPanelClockWatchCS", "cs_5_0", &b)) {   // optional: without it the clock never rests
        hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldPanelClockWatchCS);
        b->Release(); b = nullptr;
        if (FAILED(hr)) g_faldPanelClockWatchCS = nullptr;
    }
    if (!CompileOne(common + src.starStat, "FaldStarStatCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldStarStatCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(star stat) failed" << std::endl; return false; }
    if (!CompileOne(common + src.starWeight, "FaldStarWeightCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldStarWeightCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(star weight) failed" << std::endl; return false; }
    if (!CompileOne(common + src.starPlan, "FaldStarPlanCS", "cs_5_0", &b)) return false;
    hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldStarPlanCS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(star plan) failed" << std::endl; return false; }
    {
        const std::string combine = std::string(src.zoneCombineDefine) + common;   // the same sources, FALD_ZONE_COMBINE
        struct { const char* src; const char* name; ID3D11ComputeShader** cs; } zc[2] = {
            { src.stat, "FaldStatCombineCS", &g_faldStatCombineCS },
            { src.starStat, "FaldStarStatCombineCS", &g_faldStarStatCombineCS } };
        for (auto& z : zc) {
            if (!CompileOne(combine + z.src, z.name, "cs_5_0", &b)) continue;   // logged; lattices of one-slice zones don't need it
            hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, z.cs);
            b->Release(); b = nullptr;
            if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(" << z.name << ") failed" << std::endl; *z.cs = nullptr; }
        }
    }
    if (src.starFuse && src.starList) {                       // the fused star graph, optional: without it the starfield runs unfused
        struct { const char* define; const char* src; const char* name; ID3D11ComputeShader** cs; } fuse[4] = {
            { "", src.starFuse, "FaldStarFuseCS", &g_faldStarFuseCS },
            { src.starFuseSliceDefine, src.starFuse, "FaldStarFuseSliceCS", &g_faldStarFuseSliceCS },
            { src.starFuseCombineDefine, src.starFuse, "FaldStarFuseCombineCS", &g_faldStarFuseCombineCS },
            { "", src.starList, "FaldStarListCS", &g_faldStarListCS } };
        for (auto& f : fuse) {
            if (!f.define || !CompileOne(std::string(f.define) + common + f.src, f.name, "cs_5_0", &b)) continue;   // logged
            hr = g_device->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, f.cs);
            b->Release(); b = nullptr;
            if (FAILED(hr)) { std::cerr << "[FALD] CreateComputeShader(" << f.name << ") failed" << std::endl; *f.cs = nullptr; }
        }
    }
    if (!CompileOne(common + src.pixel, "FaldPS", "ps_5_0", &b)) return false;
    hr = g_device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_faldPS);
    b->Release(); b = nullptr;
    if (FAILED(hr)) { std::cerr << "[FALD] CreatePixelShader failed" << std::endl; return false; }
    {                                                         // the always-on core (shared/fald_core2.h): optional
        std::string cerr2;
        if (!FaldCore2InitShaders(g_device, src.common, &cerr2))
            std::cerr << "[FALD] core round 2 shaders unavailable (the setting runs as off): " << cerr2 << std::endl;
    }
    if (!InitFaldStates()) return false;
    guard.ok = true;
    std::cout << "FALD correction shaders: compiled" << std::endl;
    return true;
}

void ReleaseFaldShaders() {
    FaldCore2ReleaseShaders();
    if (g_faldExemptRS) { g_faldExemptRS->Release(); g_faldExemptRS = nullptr; }
    if (g_faldSampler) { g_faldSampler->Release(); g_faldSampler = nullptr; }
    if (g_faldPS) { g_faldPS->Release(); g_faldPS = nullptr; }
    if (g_faldStarListCS) { g_faldStarListCS->Release(); g_faldStarListCS = nullptr; }
    if (g_faldStarFuseCombineCS) { g_faldStarFuseCombineCS->Release(); g_faldStarFuseCombineCS = nullptr; }
    if (g_faldStarFuseSliceCS) { g_faldStarFuseSliceCS->Release(); g_faldStarFuseSliceCS = nullptr; }
    if (g_faldStarFuseCS) { g_faldStarFuseCS->Release(); g_faldStarFuseCS = nullptr; }
    if (g_faldStarStatCombineCS) { g_faldStarStatCombineCS->Release(); g_faldStarStatCombineCS = nullptr; }
    if (g_faldStatCombineCS) { g_faldStatCombineCS->Release(); g_faldStatCombineCS = nullptr; }
    if (g_faldStarPlanCS) { g_faldStarPlanCS->Release(); g_faldStarPlanCS = nullptr; }
    if (g_faldStarWeightCS) { g_faldStarWeightCS->Release(); g_faldStarWeightCS = nullptr; }
    if (g_faldStarStatCS) { g_faldStarStatCS->Release(); g_faldStarStatCS = nullptr; }
    if (g_faldPanelClockWatchCS) { g_faldPanelClockWatchCS->Release(); g_faldPanelClockWatchCS = nullptr; }
    if (g_faldPanelClockCS) { g_faldPanelClockCS->Release(); g_faldPanelClockCS = nullptr; }
    if (g_faldDecideCS) { g_faldDecideCS->Release(); g_faldDecideCS = nullptr; }
    if (g_faldGainBlurCS) { g_faldGainBlurCS->Release(); g_faldGainBlurCS = nullptr; }
    if (g_faldBlurCS) { g_faldBlurCS->Release(); g_faldBlurCS = nullptr; }
    if (g_faldGainCS) { g_faldGainCS->Release(); g_faldGainCS = nullptr; }
    for (unsigned int v = 0; v < FALD_CONV_SO_VARIANTS; v++) if (g_faldConvCS[v]) { g_faldConvCS[v]->Release(); g_faldConvCS[v] = nullptr; }
    if (g_faldStatCS) { g_faldStatCS->Release(); g_faldStatCS = nullptr; }
}

bool FaldShadersReady() {
    return g_faldStatCS && g_faldConvCS[0] && g_faldConvCS[1] && g_faldConvCS[2] && g_faldConvCS[3] && g_faldGainCS && g_faldBlurCS && g_faldGainBlurCS && g_faldDecideCS && g_faldPanelClockCS &&
           g_faldStarStatCS && g_faldStarWeightCS && g_faldStarPlanCS &&
           g_faldPS && g_faldSampler;
}

// The fused star graph's passes exist for a lattice of this many slices per zone (S0F has no 8-UAV one-pass form for more
// than one).
static bool StarFuseShadersReady(unsigned int zoneSlices) {
    return g_faldStarListCS && (zoneSlices <= 1u ? (g_faldStarFuseCS != nullptr)
                                                 : (g_faldStarFuseSliceCS != nullptr && g_faldStarFuseCombineCS != nullptr));
}

// ---------------------------------------------------------------------------------------------
// Resources
// ---------------------------------------------------------------------------------------------

// The fused star graph's buffers (fald.h FaldResources::starGateBuf): they go with the starfield's textures; none of them
// left = the next run is unfused (FaldRunPasses' fuseReady).
static void ReleaseStarFuse(FaldResources* r) {
    FaldSafeRelease(r->starGateSRV); FaldSafeRelease(r->starGateUAV); FaldSafeRelease(r->starGateBuf);
    FaldSafeRelease(r->starListSRV); FaldSafeRelease(r->starListUAV); FaldSafeRelease(r->starListBuf);
    FaldSafeRelease(r->starPartSRV); FaldSafeRelease(r->starPartUAV); FaldSafeRelease(r->starPartBuf);
    // (stamps of earlier runs may stay in the change flags: one that happens to carry a new run's number orders extra work,
    // never less — fald_change.h)
    r->starRunSeq = 0; r->starFuse = 0;
}

// Starfield balancing textures: they exist only while the option is on (EnsureStar / FaldRunPasses).
static void ReleaseStar(FaldResources* r) {
    ReleaseStarFuse(r);
    FaldSafeRelease(r->starStatSRV); FaldSafeRelease(r->starStatUAV); FaldSafeRelease(r->starStatTex);
    FaldSafeRelease(r->starWSRV); FaldSafeRelease(r->starWUAV); FaldSafeRelease(r->starWTex);
    FaldSafeRelease(r->starPlanSRV); FaldSafeRelease(r->starPlanUAV); FaldSafeRelease(r->starPlanTex);
    FaldSafeRelease(r->starBgSRV); FaldSafeRelease(r->starBgUAV); FaldSafeRelease(r->starBgTex);
    FaldSafeRelease(r->starPlan2SRV); FaldSafeRelease(r->starPlan2UAV); FaldSafeRelease(r->starPlan2Tex);
    r->starOn = false;
    r->stateComplete = false; r->fieldsStand = false;                // the star textures are gone: the next run is a full one
    r->starRetryCounter = 0;                 // option off / resources rebuilt: the next enable tries at once
}

// Panel clock textures (temporal mode 3): they exist only while the mode is on (EnsureClock / FaldRunPasses).
static void ReleaseClock(FaldResources* r) {
    for (unsigned int i = 0; i < 2; i++) { FaldSafeRelease(r->clkStateSRV[i]); FaldSafeRelease(r->clkStateUAV[i]); FaldSafeRelease(r->clkStateTex[i]); }
    FaldSafeRelease(r->clkPrevSRV); FaldSafeRelease(r->clkPrevUAV); FaldSafeRelease(r->clkPrevTex);
    FaldSafeRelease(r->clkEstSRV); FaldSafeRelease(r->clkEstUAV); FaldSafeRelease(r->clkEstTex);
    FaldClockRestRelease(&r->clkRest);
    r->clkLevelsValid = false; r->clkRestKnown = false;              // (the watch pass's levels went with the buffers)
    r->stateComplete = false; r->fieldsStand = false;                // the clock textures are gone: the next run is a full one
    r->clkRetryCounter = 0;                  // mode off / resources rebuilt: the next enable tries at once
    r->clkElapsed = 0; r->clkIndex = 0; r->clkSeeded = false;
}

static void ReleaseAll(FaldResources* r) {
    FaldSafeRelease(r->interSRV); FaldSafeRelease(r->interRTV); FaldSafeRelease(r->inter);
    FaldSafeRelease(r->curveSRV); FaldSafeRelease(r->curveTex);
    r->kTrue4SRV = nullptr; r->kTrueSRV = nullptr; r->kTrueBuf = nullptr;   // aliases of the variant in use (the arrays own them)
    r->kEst4SRV = nullptr; r->kEstSRV = nullptr; r->kEstBuf = nullptr;
    for (unsigned int v = 0; v < FALD_CONV_TUNE_VARIANTS; v++) {
        FaldSafeRelease(r->kTrue4SRVV[v]); FaldSafeRelease(r->kTrueSRVV[v]); FaldSafeRelease(r->kTrueBufV[v]);
        FaldSafeRelease(r->kEst4SRVV[v]); FaldSafeRelease(r->kEstSRVV[v]); FaldSafeRelease(r->kEstBufV[v]);
    }
    FaldSafeRelease(r->tuneTrueSRV); FaldSafeRelease(r->tuneTrueUAV); FaldSafeRelease(r->tuneTrueTex);
    FaldSafeRelease(r->tuneEstSRV); FaldSafeRelease(r->tuneEstUAV); FaldSafeRelease(r->tuneEstTex);
    FaldSafeRelease(r->tuneFieldsSRV); FaldSafeRelease(r->tuneFieldsUAV); FaldSafeRelease(r->tuneFieldsTex);
    FaldCoreTimingRelease(&r->tuneTiming);
    r->convTune = FaldConvTuner(); r->convTuneKey.clear(); r->convTuneStored = false;
    FaldSafeRelease(r->driveSRV); FaldSafeRelease(r->driveUAV); FaldSafeRelease(r->driveTex);
    FaldSafeRelease(r->driveFiltSRV); FaldSafeRelease(r->driveFiltUAV); FaldSafeRelease(r->driveFiltTex);
    r->stateValid = false; r->settleLeft = 0;
    FaldSafeRelease(r->bTrueSRV); FaldSafeRelease(r->bTrueUAV); FaldSafeRelease(r->bTrueTex);
    FaldSafeRelease(r->bEstSRV); FaldSafeRelease(r->bEstUAV); FaldSafeRelease(r->bEstTex);
    FaldSafeRelease(r->fieldsSRV); FaldSafeRelease(r->fieldsUAV); FaldSafeRelease(r->fieldsTex);
    FaldSafeRelease(r->gainASRV); FaldSafeRelease(r->gainAUAV); FaldSafeRelease(r->gainATex);
    FaldSafeRelease(r->gainBSRV); FaldSafeRelease(r->gainBUAV); FaldSafeRelease(r->gainBTex);
    FaldSafeRelease(r->flatTrueSRV); FaldSafeRelease(r->flatTrueUAV); FaldSafeRelease(r->flatTrueTex);
    FaldSafeRelease(r->flatEstSRV); FaldSafeRelease(r->flatEstUAV); FaldSafeRelease(r->flatEstTex);
    for (unsigned int i = 0; i < 2; i++) {
        FaldSafeRelease(r->activeSRV[i]); FaldSafeRelease(r->activeUAV[i]); FaldSafeRelease(r->activeTex[i]);
        FaldSafeRelease(r->boostSRV[i]); FaldSafeRelease(r->boostUAV[i]); FaldSafeRelease(r->boostTex[i]);
    }
    FaldSafeRelease(r->boostLutSRV); FaldSafeRelease(r->boostLutBuf);
    FaldSafeRelease(r->boostCountUAV); FaldSafeRelease(r->boostCountBuf);
    FaldSafeRelease(r->drive0SRV); FaldSafeRelease(r->drive0UAV); FaldSafeRelease(r->drive0Tex);
    FaldSafeRelease(r->bTrue0SRV); FaldSafeRelease(r->bTrue0UAV); FaldSafeRelease(r->bTrue0Tex);
    FaldSafeRelease(r->bEst0SRV); FaldSafeRelease(r->bEst0UAV); FaldSafeRelease(r->bEst0Tex);
    FaldSafeRelease(r->fields0SRV); FaldSafeRelease(r->fields0UAV); FaldSafeRelease(r->fields0Tex);
    FaldSafeRelease(r->gain0SRV); FaldSafeRelease(r->gain0UAV); FaldSafeRelease(r->gain0Tex);
    FaldSafeRelease(r->zoneListSRV); FaldSafeRelease(r->zoneListBuf);
    FaldSafeRelease(r->changeFlagsUAV); FaldSafeRelease(r->changeFlagsBuf);
    FaldSafeRelease(r->argsUAV); FaldSafeRelease(r->argsBuf);
    FaldSafeRelease(r->argsLateUAV); FaldSafeRelease(r->argsLateBuf);
    r->stateComplete = false; r->fieldsStand = false; r->lastSettingsKey = 0; r->lastFrameKey = 0; r->lastPartial = false; r->runMode = 0;
    FaldCoreTimingRelease(&r->coreTiming);
    FaldSafeRelease(r->zonePartUAV); FaldSafeRelease(r->zonePartBuf); r->zoneSlices = 1;
    ReleaseStar(r);
    ReleaseClock(r);
    FaldCore2Destroy(r->core2); r->core2 = nullptr; r->core2On = false;
    FaldSafeRelease(r->cb);
    r->cbShadowValid = false; r->convVariantFailed = 0; r->tuneScratchFailed = false; r->lastPassKey = 0;
    r->starFacts = {};                       // (they belong to the panel file the next Build loads)
    r->valid = false;
}

void FaldReleaseResources(MonitorContext* ctx) {
    if (!ctx || !ctx->fald) return;
    FaldTrace("ReleaseResources");
    ReleaseAll(ctx->fald);
    delete ctx->fald;
    ctx->fald = nullptr;
}

// The fused star graph's buffers, made right after the textures. OPTIONAL: a failure leaves none of them and the starfield
// runs unfused until its textures are made again (the option off and on, a rebuild). Above FALD_STAR_FUSE_ZONES_MAX zones
// the graph never runs: nothing is made.
static void MakeStarFuse(FaldResources* r) {
    const unsigned int zones = r->params.cols * r->params.rows;
    if (zones > FALD_STAR_FUSE_ZONES_MAX) return;
    if (FaldMakeTypedUintBuffer(g_device, FaldStarGateWords(zones), &r->starGateBuf, &r->starGateUAV, &r->starGateSRV) &&
        FaldMakeTypedUintBuffer(g_device, zones, &r->starListBuf, &r->starListUAV, &r->starListSRV) &&
        (r->zoneSlices <= 1u || FaldMakeZonePartBufferSRV(g_device, FaldStarPartRecords(zones, r->zoneSlices),
                                                          &r->starPartBuf, &r->starPartUAV, &r->starPartSRV))) {
        // Clear old zone stamps so a restarted starRunSeq (after toggling starfield off -> on) cannot match stale stamps.
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        if (r->changeFlagsUAV && g_context) g_context->ClearUnorderedAccessViewUint(r->changeFlagsUAV, zero);
        return;
    }
    ReleaseStarFuse(r);
    std::cerr << "[FALD] the fused starfield's buffers could not be created: the starfield runs its separate sweeps" << std::endl;
}

// The five cols x rows RGBA32F textures of the starfield balancing (created on the first frame the option is on), and the
// fused star graph's buffers when they can be had.
static bool EnsureStar(FaldResources* r) {
    if (r->zoneSlices > 1 && !g_faldStarStatCombineCS) return false;   // zones of several slices: S0 needs its combine
    if (r->starStatTex && r->starWTex && r->starPlanTex && r->starBgTex && r->starPlan2Tex) return true;
    // a failed creation is retried on the cadence the Build retry uses (every 300 frames), not every frame
    if (r->starRetryCounter != 0 && (r->starRetryCounter++ % 300) != 0) return false;
    ReleaseStar(r);
    const FaldPanelParams& p = r->params;
    const DXGI_FORMAT f = DXGI_FORMAT_R32G32B32A32_FLOAT;
    if (FaldMakeRWTexture(g_device, p.cols, p.rows, &r->starStatTex, &r->starStatUAV, &r->starStatSRV, f) &&
        FaldMakeRWTexture(g_device, p.cols, p.rows, &r->starWTex, &r->starWUAV, &r->starWSRV, f) &&
        FaldMakeRWTexture(g_device, p.cols, p.rows, &r->starPlanTex, &r->starPlanUAV, &r->starPlanSRV, f) &&
        FaldMakeRWTexture(g_device, p.cols, p.rows, &r->starBgTex, &r->starBgUAV, &r->starBgSRV, f) &&
        FaldMakeRWTexture(g_device, p.cols, p.rows, &r->starPlan2Tex, &r->starPlan2UAV, &r->starPlan2SRV, f)) {
        MakeStarFuse(r);
        r->starFailLogged = false;
        r->stateComplete = false; r->fieldsStand = false;            // fresh (uninitialised) star textures: the next run is a full one
        return true;
    }
    ReleaseStar(r);
    r->starRetryCounter = 1;
    if (!r->starFailLogged) {
        std::cerr << "[FALD] starfield balancing textures could not be created: the option stays off" << std::endl;
        r->starFailLogged = true;
    }
    return false;
}

// The four cols x rows R32F textures of the panel clock (created on the first frame temporal mode 3 is on).
static bool EnsureClock(FaldResources* r) {
    if (r->clkStateTex[0] && r->clkStateTex[1] && r->clkPrevTex && r->clkEstTex) return true;
    // a failed creation is retried on the cadence the Build retry uses (every 300 frames), not every frame
    if (r->clkRetryCounter != 0 && (r->clkRetryCounter++ % 300) != 0) return false;
    ReleaseClock(r);
    const FaldPanelParams& p = r->params;
    if (FaldMakeRWTexture(g_device, p.cols, p.rows, &r->clkStateTex[0], &r->clkStateUAV[0], &r->clkStateSRV[0]) &&
        FaldMakeRWTexture(g_device, p.cols, p.rows, &r->clkStateTex[1], &r->clkStateUAV[1], &r->clkStateSRV[1]) &&
        FaldMakeRWTexture(g_device, p.cols, p.rows, &r->clkPrevTex, &r->clkPrevUAV, &r->clkPrevSRV) &&
        FaldMakeRWTexture(g_device, p.cols, p.rows, &r->clkEstTex, &r->clkEstUAV, &r->clkEstSRV)) {
        // the clock at rest: its two buffers (a failure only means the clock never rests: the layer as it was)
        r->clkLevelsValid = false;
        if (!FaldClockRestCreate(&r->clkRest, g_device, p.cols * p.rows))
            std::cerr << "[FALD] the panel clock's rest buffers could not be created: it never rests" << std::endl;
        r->clkFailLogged = false;
        r->stateComplete = false; r->fieldsStand = false;            // fresh clock textures: the next run is a full one
        return true;
    }
    ReleaseClock(r);
    r->clkRetryCounter = 1;
    if (!r->clkFailLogged) {
        std::cerr << "[FALD] panel clock textures could not be created: temporal mode 3 runs as off" << std::endl;
        r->clkFailLogged = true;
    }
    return false;
}

static bool Build(MonitorContext* ctx, FaldResources* r, const std::wstring& path) {
    ReleaseAll(r);
    struct BuildFailGuard {
        FaldResources* res;
        bool ok = false;
        ~BuildFailGuard() { if (!ok) ReleaseAll(res); }
    } buildGuard{ r };
    r->paramsPath = path;
    r->width = ctx->width; r->height = ctx->height;
    r->builtForHdr = ctx->isHDREnabled;
    r->refusedByFile = false;
    r->refusal = DWM_HOOK_FALD_REFUSAL_BUILD_FAILED;   // until it is built (a refusal by the file names itself below)
    r->fileSize = r->fileMtime = 0;
    FaldPanelFileStamp(path, r->fileSize, r->fileMtime);   // taken before the read: a write racing the load re-triggers a rebuild
    r->fileCheckCounter = 0;
    std::string err;
    if (!LoadFaldPanelParams(path, r->params, err)) {
        r->lastError = "params: " + err; r->refusedByFile = true;
        r->refusal = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES ? DWM_HOOK_FALD_REFUSAL_NO_FILE
                                                                                : DWM_HOOK_FALD_REFUSAL_BAD_FILE;
        return false;
    }
    r->starFacts = FaldStarPanelFactsFrom(r->params);   // the starfield's AUTO: one walk of kTrue per file, not per run
    const FaldPanelParams& p = r->params;
    if (!FaldTransferMatchesMode(p.transfer, ctx->isHDREnabled)) {
        // The fit's code domain is the panel's: a PQ (HDR) file cannot serve an ACM SDR desktop and vice versa.
        r->lastError = std::string("panel file transfer is ") + (p.transfer == FALD_TRANSFER_GAMMA ? "gamma (SDR fit)" : "PQ (HDR fit)") +
                       " but the monitor is in " + (ctx->isHDREnabled ? "HDR" : "SDR (ACM)") + " - use a file profiled in this mode";
        r->refusedByFile = true;
        r->refusal = DWM_HOOK_FALD_REFUSAL_BAD_FILE;
        return false;
    }
    if (!FaldLatticeFits(p, ctx->width, ctx->height)) {
        r->lastError = "panel lattice (" + std::to_string(p.latW) + "x" + std::to_string(p.latH) +
                       ") does not fit the monitor (" + std::to_string(ctx->width) + "x" + std::to_string(ctx->height) + ")";
        r->refusedByFile = true;
        r->refusal = DWM_HOOK_FALD_REFUSAL_LATTICE;
        return false;
    }
    // intermediate (swapchain format so the main shader writes it unchanged)
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = ctx->width; d.Height = ctx->height; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = ctx->swapchainFormat; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_device->CreateTexture2D(&d, nullptr, &r->inter)) ||
        FAILED(g_device->CreateRenderTargetView(r->inter, nullptr, &r->interRTV)) ||
        FAILED(g_device->CreateShaderResourceView(r->inter, nullptr, &r->interSRV))) {
        r->lastError = "intermediate texture"; return false;
    }
    // curve LUT (curveN x 1, R32F)
    if (!FaldMakeCurveTexture(g_device, p.curve.data(), p.curveN, &r->curveTex, &r->curveSRV)) { r->lastError = "curve texture"; return false; }
    // the conv pass's kernel tables (shared/fald_panel.h FaldConvTableLayout), built for the variant in use only; the others
    // — the auto-tune times them all and switches exactly (shared/fald_conv_tune.h) — on demand (EnsureConvVariantBuffers).
    // The variants' outputs are byte-identical: which tables exist changes nothing on screen.
    r->convVariantFailed = 0; r->tuneScratchFailed = false;
    if (!SelectConvVariant(r, FaldConvVariant(p.cols, p.rows, p.sub))) { r->lastError = "kernel tables"; return false; }   // the measured policy (or the test override) until the tuner decides
    if (!FaldMakeRWTexture(g_device, p.cols, p.rows, &r->driveTex, &r->driveUAV, &r->driveSRV)) { r->lastError = "drive texture"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols, p.rows, &r->driveFiltTex, &r->driveFiltUAV, &r->driveFiltSRV)) { r->lastError = "panel clock map texture"; return false; }
    // round 0's own maps (the change-driven path compares them run to run; round 1's are the textures above)
    if (!FaldMakeRWTexture(g_device, p.cols, p.rows, &r->drive0Tex, &r->drive0UAV, &r->drive0SRV)) { r->lastError = "drive texture (round 0)"; return false; }
    r->stateValid = false; r->settleLeft = 0; r->temporalMode = FALD_TEMPORAL_OFF;
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->bTrue0Tex, &r->bTrue0UAV, &r->bTrue0SRV)) { r->lastError = "B_true texture (round 0)"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->bEst0Tex, &r->bEst0UAV, &r->bEst0SRV)) { r->lastError = "B_est texture (round 0)"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->fields0Tex, &r->fields0UAV, &r->fields0SRV, DXGI_FORMAT_R32G32B32A32_FLOAT)) { r->lastError = "packed fields texture (round 0)"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->gain0Tex, &r->gain0UAV, &r->gain0SRV, DXGI_FORMAT_R32G32_FLOAT)) { r->lastError = "gain texture (round 0)"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->bTrueTex, &r->bTrueUAV, &r->bTrueSRV)) { r->lastError = "B_true texture"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->bEstTex, &r->bEstUAV, &r->bEstSRV)) { r->lastError = "B_est texture"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->fieldsTex, &r->fieldsUAV, &r->fieldsSRV, DXGI_FORMAT_R32G32B32A32_FLOAT)) { r->lastError = "packed fields texture"; return false; }
    // R32G32F: (gain, the flat-normalised B_est of the soft knee's ceiling), low-passed together (C15)
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->gainATex, &r->gainAUAV, &r->gainASRV, DXGI_FORMAT_R32G32_FLOAT)) { r->lastError = "gain texture A"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->gainBTex, &r->gainBUAV, &r->gainBSRV, DXGI_FORMAT_R32G32_FLOAT)) { r->lastError = "gain texture B"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->flatTrueTex, &r->flatTrueUAV, &r->flatTrueSRV)) { r->lastError = "flat B_true texture"; return false; }
    if (!FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->flatEstTex, &r->flatEstUAV, &r->flatEstSRV)) { r->lastError = "flat B_est texture"; return false; }
    r->gainFused = FaldGainBlurFused(p.gainSmoothCells, p.sub) && g_faldGainFusedOverride != 0;   // passes 2b + 2c in one dispatch
    r->zoneSlices = FaldZoneSlices(p.cellW, p.cellH);            // zones larger than one slice: the sweeps' partials
    if (r->zoneSlices > FALD_ZONE_SLICES_MAX) {
        r->lastError = "zones too large to sweep (slices > 65535)"; r->refusedByFile = true;
        r->refusal = DWM_HOOK_FALD_REFUSAL_LATTICE;
        return false;
    }
    if (r->zoneSlices > 1 && !g_faldStatCombineCS) { r->lastError = "zone combine shader unavailable"; return false; }
    if (r->zoneSlices > 1 && !FaldMakeZonePartBuffer(g_device, FaldZonePartRecords(p.cols * p.rows, r->zoneSlices, p.statKind == FALD_STAT_CTXPOW),
                                                 &r->zonePartBuf, &r->zonePartUAV)) {
        r->lastError = "zone partials buffer"; return false;
    }
    if (p.hasBoost) {
        // black-frame LED boost: per-round zone flags + 2x1 result, and the LUT as (first zone COUNT, boost) pairs
        for (unsigned int i = 0; i < 2; i++) {
            if (!FaldMakeRWTexture(g_device, p.cols, p.rows, &r->activeTex[i], &r->activeUAV[i], &r->activeSRV[i])) { r->lastError = "active-zone texture"; return false; }
            if (!FaldMakeRWTexture(g_device, 2, 1, &r->boostTex[i], &r->boostUAV[i], &r->boostSRV[i])) { r->lastError = "boost texture"; return false; }
        }
        std::vector<float> lut;
        for (uint32_t i = 0; i < p.boostN; i++) {
            lut.push_back((float)FaldBoostZoneThreshold(p.boostLo[i], p.cols * p.rows));
            lut.push_back(p.boostVal[i]);
        }
        if (!FaldMakeFloatBuffer(g_device, lut, &r->boostLutBuf, &r->boostLutSRV)) { r->lastError = "boost LUT buffer"; return false; }
        if (!FaldMakeCounterBuffer(g_device, 2, &r->boostCountBuf, &r->boostCountUAV)) { r->lastError = "boost counters"; return false; }
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };   // the flag maps start all zero: the counters follow them by deltas
        g_context->ClearUnorderedAccessViewFloat(r->activeUAV[0], zero);
        g_context->ClearUnorderedAccessViewFloat(r->activeUAV[1], zero);
    }
    // the change-driven path: the touched-zone list, the change flags, the decide pass's indirect arguments
    if (!FaldMakeZoneList(g_device, p.cols * p.rows, &r->zoneListBuf, &r->zoneListSRV)) { r->lastError = "zone list"; return false; }
    // (the flags, then one stamp per zone: the fused star graph's, fald_change.h)
    if (!FaldMakeCounterBuffer(g_device, FALD_CHANGE_FLAGS + p.cols * p.rows, &r->changeFlagsBuf, &r->changeFlagsUAV)) { r->lastError = "change flags"; return false; }
    if (!FaldMakeArgsBuffer(g_device, &r->argsLateBuf, &r->argsLateUAV)) { r->lastError = "late indirect arguments buffer failed"; return false; }
    if (!FaldMakeArgsBuffer(g_device, &r->argsBuf, &r->argsUAV)) { r->lastError = "indirect arguments"; return false; }
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = FALD_CB_BYTES;   // 88 words, see FaldCB
    cbd.Usage = D3D11_USAGE_DYNAMIC; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_device->CreateBuffer(&cbd, nullptr, &r->cb))) { r->lastError = "constant buffer"; return false; }
    r->cbShadowValid = false;   // a new buffer: its first FillCB writes it
    // the conv auto-tune (shared/fald_conv_tune.h): its timing ring, then the cache or tuning; its scratch outputs are made
    // by the first timed dispatch (EnsureConvTuneScratch) and released once it decided
    ComputeFlatResponse(r);
    FaldCoreTimingCreate(&r->coreTiming, g_device);   // the rate-cap governor's GPU timing (without it the layer is never capped)
    FaldCoreTimingCreate(&r->tuneTiming, g_device);
    StartConvTune(r);
    r->valid = true;
    r->lastError.clear();
    buildGuard.ok = true;
    std::cout << "[FALD] Monitor " << ctx->index << " resources ready: " << p.cols << "x" << p.rows << " cells on a "
              << p.latW << "x" << p.latH << "-px lattice (" << (FaldLatticeFractional(p) ? "fractional pitch, " : "")
              << "zones up to " << p.cellW << "x" << p.cellH << " px), sub " << p.sub << ", white " << p.white << " nits, transfer "
              << (p.transfer == FALD_TRANSFER_GAMMA ? "gamma " + std::to_string(p.sdrGamma) : std::string("PQ"))
              << " (" << (ctx->isHDREnabled ? "HDR" : "ACM SDR") << "), kernels "
              << (2 * p.reachTrueC + 1) << "x" << (2 * p.reachTrueR + 1) << " / " << (2 * p.reachEstC + 1) << "x" << (2 * p.reachEstR + 1)
              << ", black-frame boost " << (p.hasBoost ? std::to_string(p.boostN) + " steps" +
                     (p.boostRule == FALD_BOOST_RULE_MEAN ? " (zone rule LIT-or-MEAN)" : " (zone rule LIT-or-DIM)") : std::string("none"))
              << (p.statKind == FALD_STAT_CTXPOW ? ", stat=ctxpow" : "") << std::endl;
    return true;
}

// A build that failed: why, in the core status word (FaldCoreGovPublish; the governor's state reads off: nothing runs).
// On a change only (a refused file is not rebuilt per frame, but the retry path comes back here).
static void PublishRefusal(MonitorContext* ctx, FaldResources* r) {
    if (r->refusal == DWM_HOOK_FALD_REFUSAL_NONE || r->refusal == r->publishedRefusal) return;
    FaldCoreGovernorStatus off;   // state Off, no numbers
    off.generation = r->coreGov.Status().generation;   // no governor event for a refusal
    FaldCoreGovPublish(ctx->index, ctx->isHDREnabled, off, DwmHookFaldCoreExtra(0u, 0u, 0u, 0, r->refusal, 0u));
    r->publishedRefusal = r->refusal;
}

bool FaldEnsureResources(MonitorContext* ctx, const FaldSettings& settings) {
    const std::wstring& paramsPath = settings.paramsPath;
    if (!ctx || !FaldShadersReady() || paramsPath.empty()) return false;
    if (!ctx->fald) { ctx->fald = new FaldResources(); FaldTrace("EnsureResources: new FaldResources"); }
    FaldResources* r = ctx->fald;
    bool stale = r->paramsPath != paramsPath || r->width != ctx->width || r->height != ctx->height ||
                 r->reloadSeq != settings.reloadSeq || r->builtForHdr != ctx->isHDREnabled;
    if (r->valid && !stale && ++r->fileCheckCounter >= FALD_FILE_POLL_FRAMES) {
        // A panel file re-exported IN PLACE (same path) must not keep the old tables on the GPU
        // (HW 2026-09-13: neither a same-path set_fald_params nor an off/on toggle rebuilt).
        r->fileCheckCounter = 0;
        unsigned long long size = 0, mtime = 0;
        if (FaldPanelFileStamp(paramsPath, size, mtime) && (size != r->fileSize || mtime != r->fileMtime)) {
            FaldTrace("EnsureResources: params file changed on disk -> rebuild");
            stale = true;
        }
    }
    if (r->valid && !stale) return true;
    r->reloadSeq = settings.reloadSeq;
    // A failed build (bad/partially written params file, transient resource failure) is retried
    // every ~300 frames so a re-exported file or a recovered device picks the layer up again;
    // each distinct error is logged once. A refusal caused by the FILE is only retried when the
    // file's size/mtime changed (no periodic re-read of a file known to be wrong for this mode).
    if (!stale && !r->lastError.empty()) {
        if ((++r->retryCounter % 300) != 0) return false;
        if (r->refusedByFile) {
            unsigned long long size = 0, mtime = 0;
            bool readable = FaldPanelFileStamp(paramsPath, size, mtime);
            if (readable == (r->fileSize != 0 || r->fileMtime != 0) && size == r->fileSize && mtime == r->fileMtime) return false;
        }
    }
    FaldTrace("EnsureResources: Build begin");
    if (!Build(ctx, r, paramsPath)) {
        FaldTrace("EnsureResources: Build FAILED");
        if (r->lastError.empty()) r->lastError = "unknown";
        PublishRefusal(ctx, r);
        if (r->lastError != r->lastLoggedError) {
            std::cerr << "[FALD] Monitor " << ctx->index << " disabled: " << r->lastError << " (retrying periodically)" << std::endl;
            r->lastLoggedError = r->lastError;
        }
        return false;
    }
    r->lastLoggedError.clear();
    r->refusal = DWM_HOOK_FALD_REFUSAL_NONE;   // published by the first run's governor update (UpdateCoreGovernor)
    FaldTrace("EnsureResources: Build ok");
    return true;
}

bool FaldLayerRefused(const MonitorContext* ctx, const FaldSettings& settings) {
    const FaldResources* r = ctx ? ctx->fald : nullptr;
    if (!r || r->valid || !r->refusedByFile) return false;
    if (r->paramsPath != settings.paramsPath || r->reloadSeq != settings.reloadSeq || r->builtForHdr != ctx->isHDREnabled ||
        r->width != ctx->width || r->height != ctx->height) return false;   // something changed: let the next frame retry
    return true;
}

// ---------------------------------------------------------------------------------------------
// Passes
// ---------------------------------------------------------------------------------------------
// boostOn = false: the flat-lattice normalisation pass (a boost-free conv whatever the file says). view >= 0 replaces
// the debug view (word 24): the exempt draws (DrawExempt) write 0 there.
static_assert(FALD_CB_BYTES / 4u >= 88u, "FillCB writes words 0..87");
static void FillCB(FaldResources* r, uint32_t roundIdx, uint32_t blurDir = 0, bool boostOn = true, int view = -1) {
    // The words come from the one packer both hosts use (shared/fald_d3d.h FaldFillCBWords) and are compared with what
    // the buffer holds (r->cbShadow): an identical CB — most FillCBs of a run repeat the one before — costs no Map.
    FaldCBParams in;
    in.params = &r->params;
    in.width = (uint32_t)r->width; in.height = (uint32_t)r->height;
    in.roundIdx = roundIdx; in.blurDir = blurDir; in.boostOn = boostOn; in.view = view;
    in.debugMode = r->debugMode; in.pedMode = r->pedMode; in.starOn = r->starOn;
    const FaldResources::StarCB& sc = r->star;   // the clamped settings of this run (words 52-65)
    in.star.even = sc.even; in.star.targetGain = sc.targetGain; in.star.capNits = sc.capNits;
    in.star.strength = sc.strength; in.star.areaLo = sc.areaLo; in.star.areaHi = sc.areaHi; in.star.peakHi = sc.peakHi;
    in.star.nbLo = sc.nbLo; in.star.nbHi = sc.nbHi; in.star.reach = sc.reach; in.star.evenReach = sc.evenReach;
    in.star.targetSigma = sc.targetSigma; in.star.keepNits = sc.keepNits;
    in.clkRunSeq = r->clkRunSeq; in.clkRestFlags = r->clkRestFlags;
    in.clkW[0] = r->clkW[0]; in.clkW[1] = r->clkW[1];
    for (int k = 0; k < 4; k++) in.clkFactor[k] = r->clkFactor[k];
    in.runMode = r->runMode;
    in.starFuse = r->starFuse; in.starRunSeq = r->starRunSeq;   // words 85 / 86 (0 in the CB while the starfield is off)
    uint32_t words[FALD_CB_BYTES / 4u];
    FaldFillCBWords(in, words);
    FaldUploadCBIfChanged(g_context, r->cb, words, r->cbShadow, r->cbShadowValid);
}

static const UINT FALD_SRV_SLOTS = 24;   // t0..t23 (fald_shader.h; t20 the fused star graph's gate, t21 / t22 its combine's
                                         // partials, t23 free). BindCommon and UnbindCompute null all of them, the pixel pass
                                         // its own after the draw: starGate is never an SRV when a pass binds it as a UAV
static const UINT FALD_STAR_GATE_SLOT = 20, FALD_STAR_PART_SLOT = 21;   // (t22 = the core's node partials, beside t21)
static const UINT FALD_ZONE_LIST_SLOT = 38;
static const UINT FALD_SRV_SLOTS_ALL = 40;   // ... + t24..t35 (free), the conv pass's float4 kernel views t36 / t37, the
                                             // touched-zone list t38, the packed fields t39
static const UINT FALD_CORE_SRV_SLOTS = 13;  // t40..t52: the always-on core's (shared/fald_core2.h) — the seam's t40 / t41 / t48
                                             // and its own kernels' t44 / t45 / t49 / t51

static void BindCommon(FaldResources* r, bool compute) {
    ID3D11ShaderResourceView* srvs[FALD_SRV_SLOTS] = { r->interSRV, r->curveSRV, r->kTrueSRV, r->kEstSRV, nullptr, nullptr, nullptr,
                                                       r->flatTrueSRV, r->flatEstSRV, nullptr, nullptr, nullptr,
                                                       r->boostLutSRV, nullptr, nullptr,     // t12: nullptr without a boost LUT
                                                       r->starOn ? r->starPlanSRV : nullptr, // t15: the starfield plan (Balance)
                                                       nullptr, nullptr,                     // t16/t17: star passes only (RunStar)
                                                       r->starOn ? r->starPlan2SRV : nullptr, // t18: ln background, near, spk (Balance)
                                                       nullptr };                            // t19: star pass S1 only (RunStar); t20..t23:
                                                                                             // null here (RunStat / RunPixel add the gate)
    // The always-on core (shared/fald_core2.h): b3, its zone field (t41) and the cap of the ROUND the consumer reads —
    // CoreGain in the compute passes is the round-1 statistic's, which reads round 0's (t48); the pixel pass reads round
    // 1's. Off = b3 unbound (reads 0: CoreGain = identity).
    const unsigned int coreRound = compute ? 0u : 1u;
    ID3D11Buffer* coreCB = r->core2On ? FaldCore2CB(r->core2) : nullptr;
    ID3D11ShaderResourceView* coreZ = r->core2On ? FaldCore2ZoneSRV(r->core2) : nullptr;                    // t41 (alpha, k, ln P, rate)
    ID3D11ShaderResourceView* coreND = r->core2On ? FaldCore2NodeDSRV(r->core2, coreRound) : nullptr;       // t48 (the cap A)
    if (compute) {
        g_context->CSSetConstantBuffers(0, 1, &r->cb);
        g_context->CSSetShaderResources(0, FALD_SRV_SLOTS, srvs);
        g_context->CSSetShaderResources(38, 1, &r->zoneListSRV);   // t38: the touched-zone list (the partial path's sweeps)
        g_context->CSSetSamplers(0, 1, &g_faldSampler);
        g_context->CSSetConstantBuffers(3, 1, &coreCB);
        g_context->CSSetShaderResources(41, 1, &coreZ);
        g_context->CSSetShaderResources(48, 1, &coreND);
    } else {
        g_context->PSSetConstantBuffers(0, 1, &r->cb);
        g_context->PSSetShaderResources(0, FALD_SRV_SLOTS, srvs);
        g_context->PSSetSamplers(0, 1, &g_faldSampler);
        g_context->PSSetConstantBuffers(3, 1, &coreCB);
        g_context->PSSetShaderResources(41, 1, &coreZ);
        g_context->PSSetShaderResources(48, 1, &coreND);
    }
}

static void UnbindCompute() {
    ID3D11ShaderResourceView* nullSrv[FALD_SRV_SLOTS_ALL] = {};
    ID3D11UnorderedAccessView* nullUav[8] = {};             // u0 / u1 + u2, the zone sweeps' partials, u3 / u4 the boost's
                                                            // counters + result (u4 in the sweeps: the core's zone statistics),
                                                            // u5 the change flags, u6 the indirect arguments (the sweeps: the
                                                            // core's node peaks), u7 the core's node partials
    g_context->CSSetShaderResources(0, FALD_SRV_SLOTS_ALL, nullSrv);
    g_context->CSSetUnorderedAccessViews(0, 8, nullUav, nullptr);
    ID3D11ShaderResourceView* nullCore[FALD_CORE_SRV_SLOTS] = {};   // the core's t40..t52 (BindCommon's t41 / t42 / t48, its kernels')
    g_context->CSSetShaderResources(40, FALD_CORE_SRV_SLOTS, nullCore);
    ID3D11Buffer* nullCB = nullptr;
    g_context->CSSetConstantBuffers(3, 1, &nullCB);
    g_context->CSSetShader(nullptr, nullptr, 0);
}

// How a statistic sweep is dispatched (the change-driven path, shared/fald_change.h): the full lattice by the host, the
// touched zones by the host, or either by the decide pass's indirect arguments (slot = the sweep's, combine = its
// combine's for lattices of more than one slice). starList: the zones are S3's (the fused star graph), not the rects' — on
// the full path too, where nothing is compared (runMode 3: nothing after it would clear the flags).
struct StatDispatch { bool partial; bool indirect; unsigned int slot, combine; bool starList; };
static const StatDispatch kStatFull = { false, false, 0, 0, false };
static const StatDispatch kStatPartial = { true, false, 0, 0, false };

static void RunStat(FaldResources* r, uint32_t roundIdx, StatDispatch d = kStatFull) {
    const FaldPanelParams& p = r->params;
    if (d.partial && !d.indirect && r->touched.empty()) return;   // no touched zone: nothing to sweep (no zero-group dispatch)
    // 1 = list, 2 = full-lattice compare inside partial run, 0 = full, 3 = the star list of a full run (no compare)
    r->runMode = (r->runMode & ~0xFFu) | (d.partial ? 1u : (d.starList ? 3u : (d.indirect ? 2u : 0u)));
    FillCB(r, roundIdx);
    g_context->CSSetShader(g_faldStatCS, nullptr, 0);
    BindCommon(r, true);
    if (d.starList) g_context->CSSetShaderResources(FALD_ZONE_LIST_SLOT, 1, &r->starListSRV);       // over the touched-zone list
    if (r->starFuse != 0u) g_context->CSSetShaderResources(FALD_STAR_GATE_SLOT, 1, &r->starGateSRV);   // Balance only above the zone's threshold
    if (roundIdx == 1) {                                          // round 0's fields and smoothed (gain, ceiling B_est) (C15)
        ID3D11ShaderResourceView* fields[2] = { r->bTrue0SRV, r->bEst0SRV };
        g_context->CSSetShaderResources(5, 2, fields);
        g_context->CSSetShaderResources(FALD_FIELDS_SLOT, 1, &r->fields0SRV);   // t39: the same packed (SampleFields)
        ID3D11ShaderResourceView* gain0 = r->gainFused ? r->gain0SRV : r->gainBSRV;   // (the three-pass path leaves it in gainB)
        g_context->CSSetShaderResources(9, 1, &gain0);
    }
    ID3D11UnorderedAccessView* uavs[8] = { roundIdx ? r->driveUAV : r->drive0UAV, r->activeUAV[roundIdx & 1u],   // u1: nullptr without a boost LUT
                                           r->zonePartUAV,                                // (the shader then never writes it)
                                           r->boostCountUAV, nullptr,                     // u3: the boost's counters (LUT only); u2: partials
                                           r->changeFlagsUAV, nullptr, nullptr };         // u5: the partial path's flags
    if (roundIdx == 0 && r->core2On)                 // the always-on core (fald_core2.h), round 0: the zones' P, M, lnG (u4) and,
        FaldCore2StatViews(r->core2, &uavs[4], &uavs[6], &uavs[7]);   // the fine grid's node peaks (u6; slice partials u7) — compared on the partial path
    g_context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
    {
        FaldPassScope ps(roundIdx ? FALD_PASS_STAT1 : FALD_PASS_STAT0);
        if (d.indirect) g_context->DispatchIndirect(r->argsLateBuf, d.slot);   // (the sweeps' arguments: the LATE buffer, fald_change.h)
        else if (d.partial) g_context->Dispatch((UINT)r->touched.size(), 1, r->zoneSlices);
        else g_context->Dispatch(p.cols, p.rows, r->zoneSlices);
        if (r->zoneSlices > 1) {                                                         // fold the slices, finish the zones
            g_context->CSSetShader(g_faldStatCombineCS, nullptr, 0);
            if (d.indirect) g_context->DispatchIndirect(r->argsLateBuf, d.combine);
            else if (d.partial) g_context->Dispatch((UINT)r->touched.size(), 1, 1);
            else g_context->Dispatch(p.cols, p.rows, 1);
        }
    }
    UnbindCompute();
}

// The fused star graph's round 0: the sweep of the BALANCED frame over the zones S3 listed (S0F wrote every other zone's
// values), by the arguments S3 counted up in the late buffer — zero groups when Balance changes nothing. Full and partial
// runs alike; a partial one compares (runMode 1), a full one does not (3).
static void RunStatStarList(FaldResources* r, bool partial) {
    const StatDispatch list = { partial, true, FALD_ARGS_STAT0_STAR, FALD_ARGS_STAT0_STAR_COMBINE, true };
    RunStat(r, 0, list);
}

// The decide pass (fald_shader.h g_faldDecideSource): after S0 (which = 2), after round 0's sweep (0) and after round 1's
// (1). It writes the passes' arguments and, into the LATE buffer, the two statistic sweeps' and the pixel pass's; the
// passes behind it that compare what they write — S1 / S2, the core's Z2 and each round's last cap pass — re-order
// those themselves when their output moved (shared/fald_change.h). It finishes the round's boost from the persistent count into boostTex[round] on every path; on the partial path
// it also writes the indirect arguments of what follows from the change flags.
// partial: the run's path (the CB's runMode bit: the sweeps set it per dispatch — a full indirect sweep clears it — and
// the decide pass writes the arguments only on the partial path).
static void RunDecide(FaldResources* r, uint32_t which, bool partial) {
    r->runMode = (r->runMode & ~0xFFu) | (partial ? 1u : 0u);
    FillCB(r, which);
    g_context->CSSetShader(g_faldDecideCS, nullptr, 0);
    BindCommon(r, true);
    // u2: the fused star graph's gate, after S0F only (its word "some zone acts" reset before S3; t20 is null: BindCommon)
    ID3D11UnorderedAccessView* gate = (which == 2 && r->starFuse != 0u) ? r->starGateUAV : nullptr;
    ID3D11UnorderedAccessView* uavs[8] = { nullptr, nullptr, gate, r->boostCountUAV, r->boostUAV[which & 1u], r->changeFlagsUAV, r->argsUAV,
                                           r->argsLateUAV };   // u6 / u7: the arguments and the late ones (fald_change.h)
    g_context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
    { FaldPassScope ps(which == 2 ? FALD_PASS_DECIDE_S : (which ? FALD_PASS_DECIDE1 : FALD_PASS_DECIDE0)); g_context->Dispatch(1, 1, 1); }
    UnbindCompute();
}

// Starfield balancing (option on only): S0 star statistic of the SOURCE frame -> S1 tapered protection + zone weights
// -> S2 target + plan; every later pass samples plan (t15) and plan2 (t18). Recomputed on EVERY run of the layer — new
// frame, C2 re-process of the cached frame and temporal settle frame alike: the fields are a pure function of the
// source frame in r->inter, which all three paths leave valid before FaldRunPasses, so there is no state to keep in
// step with the content. The passes bind only what they read (never BindCommon: that would bind plan / plan2 as SRVs
// while S1 / S2 write them).
// S0 over the lattice (full) or the touched zones (partial: compared, a moved zone flags the starfield); indirectFull =
// the whole lattice by the decide pass's arguments (FALD_ARGS_STAR_S0_FULL: only when the frame changed everywhere).
// indirectPart = the touched zones by the decide pass's arguments too (FALD_ARGS_STAR_S0_PART: nothing when the
// whole-lattice sweep runs — a present with the "frame changed everywhere" word).
static void RunStarS0(FaldResources* r, bool partial, bool indirectFull = false, bool indirectPart = false) {
    const FaldPanelParams& p = r->params;
    if (partial && !indirectFull && r->touched.empty()) return;   // no touched zone: nothing to sweep (no zero-group dispatch)
    r->runMode = (r->runMode & ~0xFFu) | (partial ? 1u : (indirectFull ? 2u : 0u));
    FillCB(r, 0);
    ID3D11ShaderResourceView* in2[2] = { r->interSRV, r->curveSRV };
    g_context->CSSetConstantBuffers(0, 1, &r->cb);
    g_context->CSSetSamplers(0, 1, &g_faldSampler);
    g_context->CSSetShaderResources(38, 1, &r->zoneListSRV);
    // S0: per zone stat = (peak, gate, sparse, solid) + bg = (ln b, brightest pixel's index, lit sum, area)
    ID3D11UnorderedAccessView* out0[6] = { r->starStatUAV, r->starBgUAV, r->zonePartUAV, nullptr, nullptr, r->changeFlagsUAV };   // u2: zones > one slice
    g_context->CSSetShader(g_faldStarStatCS, nullptr, 0);
    g_context->CSSetShaderResources(0, 2, in2);
    g_context->CSSetUnorderedAccessViews(0, 6, out0, nullptr);
    {
        FaldPassScope ps(FALD_PASS_STAR_S0);
        if (indirectFull) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_FULL);
        else if (partial && indirectPart) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_PART);
        else if (partial) g_context->Dispatch((UINT)r->touched.size(), 1, r->zoneSlices);
        else g_context->Dispatch(p.cols, p.rows, r->zoneSlices);
        if (r->zoneSlices > 1) {
            // (t0, the frame, and t1 stay bound: the fold finishes the zone, and its cross-run probe reads the frame)
            g_context->CSSetShader(g_faldStarStatCombineCS, nullptr, 0);
            if (indirectFull) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_FULL_COMBINE);
            else if (partial && indirectPart) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_PART_COMBINE);
            else if (partial) g_context->Dispatch((UINT)r->touched.size(), 1, 1);
            else g_context->Dispatch(p.cols, p.rows, 1);
        }
    }
    UnbindCompute();
}

// The fused star graph's S0F (starFuse 1; the rules above g_faldStarFuseSource in fald_shader.h) in S0's place, dispatched
// exactly as RunStarS0 (the same arguments' slots): S0's two textures AND round 0's statistic of the unbalanced frame — its
// drives, zone flags + count, the core's zone statistics and node peaks — in one sweep of the frame. Its eight outputs leave
// no UAV slot for slice partials, so a lattice of several slices runs the SLICE variant (partials only: starPart, the core's
// node partials) and then the COMBINE one, which reads those as SRVs. The core's b3 must hold this run's constants
// (FaldCore2BeginRun before it). Views of what does not exist stay null (no core, no boost LUT): the shader never reaches them.
static void RunStarFuse(FaldResources* r, bool partial, bool indirectFull = false, bool indirectPart = false) {
    const FaldPanelParams& p = r->params;
    if (partial && !indirectFull && r->touched.empty()) return;   // no touched zone: nothing to sweep (no zero-group dispatch)
    r->runMode = (r->runMode & ~0xFFu) | (partial ? 1u : (indirectFull ? 2u : 0u));
    FillCB(r, 0);
    const bool sliced = r->zoneSlices > 1u;
    ID3D11UnorderedAccessView* coreStat = nullptr; ID3D11UnorderedAccessView* nodePeak = nullptr; ID3D11UnorderedAccessView* nodePart = nullptr;
    if (r->core2On) FaldCore2StatViews(r->core2, &coreStat, &nodePeak, &nodePart);
    ID3D11Buffer* coreCB = r->core2On ? FaldCore2CB(r->core2) : nullptr;
    ID3D11ShaderResourceView* in2[2] = { r->interSRV, r->curveSRV };
    ID3D11UnorderedAccessView* none[8] = {};
    ID3D11UnorderedAccessView* parts[8] = { nullptr, nullptr, r->starPartUAV, nullptr, nullptr, nullptr, nullptr, nodePart };   // the SLICE variant
    ID3D11UnorderedAccessView* finish[8] = { r->starStatUAV, r->starBgUAV, r->drive0UAV, r->boostCountUAV, coreStat, r->changeFlagsUAV,
                                             nodePeak, r->activeUAV[0] };
    g_context->CSSetConstantBuffers(0, 1, &r->cb);
    g_context->CSSetConstantBuffers(3, 1, &coreCB);
    g_context->CSSetSamplers(0, 1, &g_faldSampler);
    g_context->CSSetShaderResources(FALD_ZONE_LIST_SLOT, 1, &r->zoneListSRV);
    g_context->CSSetShader(sliced ? g_faldStarFuseSliceCS : g_faldStarFuseCS, nullptr, 0);
    g_context->CSSetShaderResources(0, 2, in2);
    g_context->CSSetUnorderedAccessViews(0, 8, sliced ? parts : finish, nullptr);
    {
        FaldPassScope ps(FALD_PASS_STAR_S0);
        if (indirectFull) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_FULL);
        else if (partial && indirectPart) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_PART);
        else if (partial) g_context->Dispatch((UINT)r->touched.size(), 1, r->zoneSlices);
        else g_context->Dispatch(p.cols, p.rows, r->zoneSlices);
        if (r->zoneSlices > 1) {
            g_context->CSSetUnorderedAccessViews(0, 8, none, nullptr);     // the partials stop being outputs ...
            ID3D11ShaderResourceView* partSRV[2] = { r->starPartSRV, r->core2On ? FaldCore2NodePartSRV(r->core2) : nullptr };
            g_context->CSSetShaderResources(FALD_STAR_PART_SLOT, 2, partSRV);   // ... before they are inputs (t21 / t22);
                                                                   // t0, the frame, stays bound: the finish's cross-run probe reads it
            g_context->CSSetUnorderedAccessViews(0, 8, finish, nullptr);
            g_context->CSSetShader(g_faldStarFuseCombineCS, nullptr, 0);
            if (indirectFull) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_FULL_COMBINE);
            else if (partial && indirectPart) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S0_PART_COMBINE);
            else if (partial) g_context->Dispatch((UINT)r->touched.size(), 1, 1);
            else g_context->Dispatch(p.cols, p.rows, 1);
        }
    }
    UnbindCompute();                                                       // (t21 / t22 with it: the next sweeps write both again)
}

// S1 + S2, the plan passes: by the host, or by the decide pass's arguments (the partial path: only when S0 moved).
static void RunStarPlan(FaldResources* r, bool indirect) {
    const FaldPanelParams& p = r->params;
    r->runMode = (r->runMode & ~0xFFu) | (indirect ? 1u : 0u);   // (indirect = the partial path: the passes compare their outputs)
    FillCB(r, 0);
    g_context->CSSetConstantBuffers(0, 1, &r->cb);
    g_context->CSSetSamplers(0, 1, &g_faldSampler);
    // S1: the tapered protection field + flank test + zone weights -> (wt, wt ln peak, flank, spk) and (ln background, near, spk, w)
    ID3D11UnorderedAccessView* out1[7] = { r->starWUAV, r->starPlan2UAV, nullptr, nullptr, nullptr, r->changeFlagsUAV,   // u5 / u6, the partial path: the
                                           r->argsLateUAV };   // plan compared, round 0's sweep re-ordered in full if it moved
    g_context->CSSetShader(g_faldStarWeightCS, nullptr, 0);
    g_context->CSSetShaderResources(16, 1, &r->starStatSRV);
    g_context->CSSetShaderResources(19, 1, &r->starBgSRV);
    g_context->CSSetUnorderedAccessViews(0, 7, out1, nullptr);
    {
        FaldPassScope ps(FALD_PASS_STAR_S1);
        if (indirect) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S1);
        else g_context->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    UnbindCompute();
    // S2: (w0_field, ln target, 0, ln peak)
    ID3D11ShaderResourceView* in3[2] = { r->starStatSRV, r->starWSRV };
    g_context->CSSetShader(g_faldStarPlanCS, nullptr, 0);
    g_context->CSSetConstantBuffers(0, 1, &r->cb);
    g_context->CSSetShaderResources(16, 2, in3);
    // u1, the fused star graph: on a full run this pass empties the star list's arguments (u6) and the gate's word for S3
    ID3D11UnorderedAccessView* out2[7] = { r->starPlanUAV, r->starFuse != 0u ? r->starGateUAV : nullptr, nullptr, nullptr, nullptr,
                                           r->changeFlagsUAV, r->argsLateUAV };
    g_context->CSSetUnorderedAccessViews(0, 7, out2, nullptr);
    {
        FaldPassScope ps(FALD_PASS_STAR_S2);
        if (indirect) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S2);
        else g_context->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    UnbindCompute();
}

// S3 of the fused star graph (fald_shader.h g_faldStarListSource), after S2: per zone the gate (t20 of both statistic rounds
// and the pixel pass) and the list of the zones round 0 sweeps balanced (RunStatStarList), whose arguments it counts up in
// the LATE buffer. By the host on a full run; partial = by the decide pass's arguments, from the first buffer (nothing moved
// and no zone pending = it does not run: the standing gate holds and the list stays empty).
static void RunStarList(FaldResources* r, bool partial) {
    const FaldPanelParams& p = r->params;
    r->runMode = (r->runMode & ~0xFFu) | (partial ? 1u : 0u);
    FillCB(r, 0);
    g_context->CSSetConstantBuffers(0, 1, &r->cb);
    g_context->CSSetShader(g_faldStarListCS, nullptr, 0);
    g_context->CSSetShaderResources(15, 1, &r->starPlanSRV);
    g_context->CSSetShaderResources(18, 1, &r->starPlan2SRV);
    ID3D11UnorderedAccessView* out3[7] = { r->starGateUAV, r->starListUAV, nullptr, nullptr, nullptr, r->changeFlagsUAV, r->argsLateUAV };
    g_context->CSSetUnorderedAccessViews(0, 7, out3, nullptr);
    {
        FaldPassScope ps(FALD_PASS_STAR_S3);
        if (partial) g_context->DispatchIndirect(r->argsBuf, FALD_ARGS_STAR_S3);
        else g_context->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    UnbindCompute();
}

static void RunStar(FaldResources* r) { RunStarS0(r, false); RunStarPlan(r, false); }

// Pass 1c (temporal mode 3, valid state only): the two parity clocks advance in place toward the previous frame's
// round-1 drives (t4 = clkPrev) by the CB's blend factors; u0 / u1 receive the maps the kernels see in both rounds.
// Binds only what it reads (like RunStar); the states' UAV slots are cleared here (UnbindCompute clears three).
static void RunPanelClock(FaldResources* r, bool partial) {
    const FaldPanelParams& p = r->params;
    r->runMode = (r->runMode & ~0xFFu) | (partial ? 1u : 0u);   // (the pass compares on the partial path: its own bit)
    // The clock at rest (shared/fald_temporal.h; dwm_hook/hook_fald.cpp has the same): the run's number and flags (CB
    // words 44 / 45), the watch pass before the clock pass — same CB, same bindings + u6 / u7 — and the words' snapshot
    // for a later run's readback.
    const bool watch = g_faldPanelClockWatchCS && r->clkRest.wordsUAV && r->clkRest.levelsUAV;
    FaldClockRestBegin(r);
    if (!watch) r->clkRestFlags &= ~FALD_CLOCK_REST_ALLOWED;
    FillCB(r, 0);
    g_context->CSSetConstantBuffers(0, 1, &r->cb);
    g_context->CSSetShaderResources(4, 1, &r->clkPrevSRV);
    // u0 = the ONE B_true map both rounds' real-spread kernel reads this run (mapSrv's clockMaps): the round-1 filtered
    // slot, as on main — the dump's fald_drive_filt.f32, the DLC twin's map. The clock pass runs ONCE per run. (2026-10-22:
    // a branch wrote a round-0 slot while round 1's convolution read round 1's — a map nothing writes in mode 3 — so the
    // final B_true field came from a stale map: the owner's over-brightened / shadowed areas in panel-clock mode.)
    ID3D11UnorderedAccessView* uavs[6] = { r->driveFiltUAV, r->clkEstUAV, r->clkStateUAV[0], r->clkStateUAV[1], nullptr, r->changeFlagsUAV };
    g_context->CSSetUnorderedAccessViews(0, 6, uavs, nullptr);
    ID3D11UnorderedAccessView* rest[2] = { r->clkRest.wordsUAV, r->clkRest.levelsUAV };
    g_context->CSSetUnorderedAccessViews(6, 2, rest, nullptr);
    if (watch) {
        g_context->CSSetShader(g_faldPanelClockWatchCS, nullptr, 0);
        FaldPassScope ps(FALD_PASS_COUNT);                               // (the harness's per-pass profile hook ignores it)
        g_context->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1);
    }
    g_context->CSSetShader(g_faldPanelClockCS, nullptr, 0);   // unknown parity: the robust combination
    { FaldPassScope ps(FALD_PASS_CLOCK); g_context->Dispatch((p.cols + 15) / 16, (p.rows + 15) / 16, 1); }
    UnbindCompute();
    if (watch) FaldClockRestSnapshot(&r->clkRest, g_context);
}

// trueDrive / estDrive: the drive maps the real-spread and the estimate kernels see (both the instantaneous drive
// unless the panel clock routes its maps). boost: this round's 2x1 boost texture (B_true only; nullptr =
// none — no LUT in the file, or the flat-lattice pass, where the CB's boostN is 0 and the shader never reads t14).
// indirect: the decide pass's arguments (the partial path) instead of the host's dispatch size.
static void RunConv(FaldResources* r, ID3D11ShaderResourceView* trueDrive, ID3D11ShaderResourceView* estDrive,
                    ID3D11ShaderResourceView* boost, int roundIdx = -1, bool indirect = false) {
    const FaldPanelParams& p = r->params;
    g_context->CSSetShader(g_faldConvCS[r->convVariant], nullptr, 0);
    BindCommon(r, true);
    g_context->CSSetShaderResources(4, 1, &trueDrive);
    g_context->CSSetShaderResources(10, 1, &estDrive);
    g_context->CSSetShaderResources(14, 1, &boost);
    ID3D11ShaderResourceView* k4[2] = { r->kTrue4SRV, r->kEst4SRV };   // the tables four floats wide (t36 / t37)
    g_context->CSSetShaderResources(36, 2, k4);
    // round 0 writes its own fields (the round-1 sweep and the change-driven path compare / read them later)
    ID3D11UnorderedAccessView* uavs[3] = { roundIdx == 0 ? r->bTrue0UAV : r->bTrueUAV, roundIdx == 0 ? r->bEst0UAV : r->bEstUAV,
                                           roundIdx == 0 ? r->fields0UAV : r->fieldsUAV };   // u2: the two packed with their flat response
    g_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
    {
        // roundIdx < 0 = the flat response at build (no pass of a run: the hook sees FALD_PASS_COUNT and ignores it)
        FaldPassScope ps(roundIdx < 0 ? FALD_PASS_COUNT : (roundIdx ? FALD_PASS_CONV1 : FALD_PASS_CONV0));
        // cells x sub-offset groups (fald_shader.h: FALD_CONV_SO sub-offsets per thread)
        if (indirect) g_context->DispatchIndirect(r->argsBuf, roundIdx ? FALD_ARGS_CONV1 : FALD_ARGS_CONV0);
        else g_context->Dispatch(FaldConvGroupsX(p.cols, p.rows), FaldConvGroups(p.sub, FaldConvSoOf(r->convVariant)), 1);
    }
    UnbindCompute();
}

// The conv pass's variant in use (shared/fald_conv_tune.h): the aliases every pass binds (non-owning: the V arrays own the
// tables) and convVariant, which the settings key carries — a switch takes the full path once (the fields are the same bytes
// from every variant; the key only says "settings changed") and the CB's runMode word follows it (the decide pass's group count).
// A variant's kernel tables, made when first needed (the variant in use at a build; the others only while the auto-tune
// times them). A failure is remembered for the build (convVariantFailed) and not retried.
static bool EnsureConvVariantBuffers(FaldResources* r, unsigned int v) {
    if (v >= FALD_CONV_TUNE_VARIANTS) return false;
    if (r->kTrueBufV[v] && r->kTrueSRVV[v] && r->kTrue4SRVV[v] && r->kEstBufV[v] && r->kEstSRVV[v] && r->kEst4SRVV[v]) return true;
    if (r->convVariantFailed & (1u << v)) return false;
    FaldSafeRelease(r->kTrue4SRVV[v]); FaldSafeRelease(r->kTrueSRVV[v]); FaldSafeRelease(r->kTrueBufV[v]);
    FaldSafeRelease(r->kEst4SRVV[v]); FaldSafeRelease(r->kEstSRVV[v]); FaldSafeRelease(r->kEstBufV[v]);
    const FaldPanelParams& p = r->params;
    const unsigned int S = FaldConvSoOf(v);
    if (FaldMakeConvVariantTables(g_device, p, S, &r->kTrueBufV[v], &r->kTrueSRVV[v], &r->kTrue4SRVV[v],
                                  &r->kEstBufV[v], &r->kEstSRVV[v], &r->kEst4SRVV[v]))
        return true;
    FaldSafeRelease(r->kTrue4SRVV[v]); FaldSafeRelease(r->kTrueSRVV[v]); FaldSafeRelease(r->kTrueBufV[v]);
    FaldSafeRelease(r->kEst4SRVV[v]); FaldSafeRelease(r->kEstSRVV[v]); FaldSafeRelease(r->kEstBufV[v]);
    r->convVariantFailed |= 1u << v;
    std::cout << "[FALD] conv kernel tables for S=" << S << " could not be built" << std::endl;
    return false;
}

// false = the variant's tables could not be made: the variant in use stays as it was (aliases untouched).
static bool SelectConvVariant(FaldResources* r, unsigned int v) {
    v = v < FALD_CONV_TUNE_VARIANTS ? v : 0u;
    if (!EnsureConvVariantBuffers(r, v)) return false;
    r->convVariant = v;
    r->kTrueBuf = r->kTrueBufV[v]; r->kTrueSRV = r->kTrueSRVV[v]; r->kTrue4SRV = r->kTrue4SRVV[v];
    r->kEstBuf = r->kEstBufV[v]; r->kEstSRV = r->kEstSRVV[v]; r->kEst4SRV = r->kEst4SRVV[v];
    return true;
}

// The tuner is not timing (any more): its scratch outputs and the tables of the variants not in use go.
static void ReleaseConvTuneScratch(FaldResources* r) {
    FaldSafeRelease(r->tuneTrueSRV); FaldSafeRelease(r->tuneTrueUAV); FaldSafeRelease(r->tuneTrueTex);
    FaldSafeRelease(r->tuneEstSRV); FaldSafeRelease(r->tuneEstUAV); FaldSafeRelease(r->tuneEstTex);
    FaldSafeRelease(r->tuneFieldsSRV); FaldSafeRelease(r->tuneFieldsUAV); FaldSafeRelease(r->tuneFieldsTex);
    if (!r->kTrueSRV) return;
    for (unsigned int v = 0; v < FALD_CONV_TUNE_VARIANTS; v++) {
        if (v == r->convVariant) continue;
        FaldSafeRelease(r->kTrue4SRVV[v]); FaldSafeRelease(r->kTrueSRVV[v]); FaldSafeRelease(r->kTrueBufV[v]);
        FaldSafeRelease(r->kEst4SRVV[v]); FaldSafeRelease(r->kEstSRVV[v]); FaldSafeRelease(r->kEstBufV[v]);
    }
}

// The auto-tune's scratch outputs (written by its timed dispatch, never read), made by the first one; a failure is
// latched for the build and the tuner settles on the variant in use.
static bool EnsureConvTuneScratch(FaldResources* r) {
    if (r->tuneTrueUAV && r->tuneEstUAV && r->tuneFieldsUAV) return true;
    if (r->tuneScratchFailed) return false;
    const FaldPanelParams& p = r->params;
    FaldSafeRelease(r->tuneTrueSRV); FaldSafeRelease(r->tuneTrueUAV); FaldSafeRelease(r->tuneTrueTex);
    FaldSafeRelease(r->tuneEstSRV); FaldSafeRelease(r->tuneEstUAV); FaldSafeRelease(r->tuneEstTex);
    FaldSafeRelease(r->tuneFieldsSRV); FaldSafeRelease(r->tuneFieldsUAV); FaldSafeRelease(r->tuneFieldsTex);
    if (FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->tuneTrueTex, &r->tuneTrueUAV, &r->tuneTrueSRV) &&
        FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->tuneEstTex, &r->tuneEstUAV, &r->tuneEstSRV) &&
        FaldMakeRWTexture(g_device, p.cols * p.sub, p.rows * p.sub, &r->tuneFieldsTex, &r->tuneFieldsUAV, &r->tuneFieldsSRV, DXGI_FORMAT_R32G32B32A32_FLOAT))
        return true;
    FaldSafeRelease(r->tuneTrueSRV); FaldSafeRelease(r->tuneTrueUAV); FaldSafeRelease(r->tuneTrueTex);
    FaldSafeRelease(r->tuneEstSRV); FaldSafeRelease(r->tuneEstUAV); FaldSafeRelease(r->tuneEstTex);
    FaldSafeRelease(r->tuneFieldsSRV); FaldSafeRelease(r->tuneFieldsUAV); FaldSafeRelease(r->tuneFieldsTex);
    r->tuneScratchFailed = true;
    std::cout << "[FALD] conv auto-tune scratch could not be created - the variant stays the policy's" << std::endl;
    return false;
}

// The auto-tune's cache file: the test seam's path ("-" = no cache), else DesktopLUT_fald_conv_tune.txt next to the INI.
static std::string ConvTuneCachePath();
std::string FaldConvTuneCacheFile() { return ConvTuneCachePath(); }
static std::atomic<uint32_t> g_faldConvTuneCacheGen{ 0 };
uint32_t FaldConvTuneCacheGeneration() { return g_faldConvTuneCacheGen.load(std::memory_order_acquire); }

static std::string ConvTuneCachePath() {
    if (!g_faldConvTuneCachePath.empty()) return g_faldConvTuneCachePath == "-" ? std::string() : g_faldConvTuneCachePath;
    std::wstring dir = GetIniPath();
    const size_t cut = dir.find_last_of(L"\\/");
    dir = cut == std::wstring::npos ? std::wstring() : dir.substr(0, cut + 1);
    const std::wstring w = dir + L"DesktopLUT_fald_conv_tune.txt";
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? (size_t)n - 1 : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

// At build (after the policy's variant is aliased): the key of this device + lattice; the test seam g_faldConvTuneOverride
// 0 = the policy only, 1 = tune even when cached, -1 (the app) = the cache if it has this key, else tune when the timing
// ring exists (no queries: the policy stands, as before 2026-10-23).
static void StartConvTune(FaldResources* r) {
    const FaldPanelParams& p = r->params;
    r->convTuneKey = FaldConvTuneKey(FaldConvTuneDeviceKey(g_device), p.cols, p.rows, p.sub, 2 * p.reachTrueC + 1, 2 * p.reachTrueR + 1,
                                     2 * p.reachEstC + 1, 2 * p.reachEstR + 1);
    r->convTuneStored = false;
    const unsigned int policy = r->convVariant;
    FaldConvTuneRecord rec;
    const std::string path = ConvTuneCachePath();
    if (g_faldConvTuneOverride == 0) { r->convTune.UsePolicy(policy); return; }
    if (g_faldConvTuneOverride != 1 && !path.empty() && FaldConvTuneCacheLookup(path, r->convTuneKey, rec) &&
        SelectConvVariant(r, rec.variant)) {
        r->convTune.UseCached(rec);
        ReleaseConvTuneScratch(r);
        return;
    }
    if (r->tuneTiming.ok) r->convTune.Start(policy);
    else r->convTune.UsePolicy(policy);
}

// Per full run while tuning (after the pixel pass): ONE extra dispatch of the variant under test into the scratch outputs,
// between the tune ring's stamps (stamps 1..6 back to back: total = the dispatch), with round 1's maps and boost as the
// real pass had them. At most one convolution's cost on top of a run, never a wait. The CB's runMode word carries the
// variant's S for the duration (the full path's word; restored after).
static void TuneConvDispatch(FaldResources* r, ID3D11ShaderResourceView* trueDrive, ID3D11ShaderResourceView* estDrive) {
    const unsigned int v = r->convTune.NextVariant();
    if (v >= FALD_CONV_TUNE_VARIANTS || !g_faldConvCS[v]) return;
    // the scratch and the variant's tables on demand; either missing for good = the tuner settles on the variant in use
    if (!EnsureConvTuneScratch(r) || !EnsureConvVariantBuffers(r, v)) {
        r->convTune.UsePolicy(r->convVariant);
        ReleaseConvTuneScratch(r);
        return;
    }
    const int slot = FaldCoreTimingBegin(&r->tuneTiming, g_context, (void*)(uintptr_t)(v + 1));
    if (slot < 0) return;                                            // the ring is full: not this run
    const FaldPanelParams& p = r->params;
    const uint32_t savedRunMode = r->runMode;
    r->runMode = FaldRunModeWord(false, FaldConvSoOf(v), 0);
    FillCB(r, 1);
    FaldPassScope ps(FALD_PASS_COUNT);                               // (the harness's per-pass profile hook ignores it)
    g_context->CSSetShader(g_faldConvCS[v], nullptr, 0);
    BindCommon(r, true);
    ID3D11ShaderResourceView* kv[2] = { r->kTrueSRVV[v], r->kEstSRVV[v] };   // t2 / t3: the variant's tables
    g_context->CSSetShaderResources(2, 2, kv);
    g_context->CSSetShaderResources(4, 1, &trueDrive);
    g_context->CSSetShaderResources(10, 1, &estDrive);
    g_context->CSSetShaderResources(14, 1, &r->boostSRV[1]);
    ID3D11ShaderResourceView* k4[2] = { r->kTrue4SRVV[v], r->kEst4SRVV[v] };   // t36 / t37
    g_context->CSSetShaderResources(36, 2, k4);
    ID3D11UnorderedAccessView* uavs[3] = { r->tuneTrueUAV, r->tuneEstUAV, r->tuneFieldsUAV };
    g_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
    for (int k = 1; k <= 6; k++) FaldCoreTimingStamp(&r->tuneTiming, g_context, slot, k);
    g_context->Dispatch(FaldConvGroupsX(p.cols, p.rows), FaldConvGroups(p.sub, FaldConvSoOf(v)), 1);
    FaldCoreTimingEnd(&r->tuneTiming, g_context, slot);
    UnbindCompute();
    r->runMode = savedRunMode;
}

// At the run's start: the finished timed dispatches into the tuner; a decision switches the variant (exact) and stores the
// cache record once.
static void UpdateConvTune(MonitorContext* ctx, FaldResources* r) {
    FaldCoreTimingSample smp[FaldCoreTiming::kSlots];
    const unsigned int n = FaldCoreTimingCollect(&r->tuneTiming, g_context, smp, FaldCoreTiming::kSlots);
    for (unsigned int i = 0; i < n; i++) {
        const unsigned int v = (unsigned int)(uintptr_t)smp[i].owner;
        if (v >= 1u && v <= FALD_CONV_TUNE_VARIANTS) r->convTune.OnSample(v - 1u, smp[i].totalUs);
    }
    if (!r->convTune.Active() || !r->convTune.Decide()) return;
    const unsigned int chosen = r->convTune.Variant();
    const double* med = r->convTune.Medians();
    std::cout << "[FALD] Monitor " << ctx->index << " conv auto-tune: S=1 " << med[0] << " us, S=2 " << med[1] << " us, S=4 " << med[2]
              << " us, S=8 " << med[3] << " us -> S=" << FaldConvSoOf(chosen) << (chosen == r->convVariant ? " (the policy's)" : "") << std::endl;
    if (chosen != r->convVariant && !SelectConvVariant(r, chosen)) r->convTune.UsePolicy(r->convVariant);
    ReleaseConvTuneScratch(r);             // not timing any more: the scratch and the other variants' tables go
    if (!r->convTuneStored) {
        FaldConvTuneRecord rec;
        rec.key = r->convTuneKey; rec.variant = chosen;
        for (unsigned int v = 0; v < FALD_CONV_TUNE_VARIANTS; v++) rec.us[v] = med[v];
        const std::string path = ConvTuneCachePath();
        if (!path.empty()) {
            FaldConvTuneCacheStore(path, rec);
            g_faldConvTuneCacheGen.fetch_add(1, std::memory_order_acq_rel);
        }
        r->convTuneStored = true;
    }
}

// Pass 2b/2c: (gain, the knee's ceiling B_est) on the fine grid, then a separable Gaussian low-pass of both (A -> B -> A ... final in gainB).
static void RunGain(FaldResources* r, uint32_t roundIdx, bool indirect = false) {
    const FaldPanelParams& p = r->params;
    UINT gx = (p.cols * p.sub + 15) / 16, gy = (p.rows * p.sub + 15) / 16;
    ID3D11ShaderResourceView* fields[2] = { roundIdx ? r->bTrueSRV : r->bTrue0SRV, roundIdx ? r->bEstSRV : r->bEst0SRV };   // the round's own
    ID3D11ShaderResourceView* packed = roundIdx ? r->fieldsSRV : r->fields0SRV;                                             // t39: the same packed
    if (r->gainFused) {                    // one dispatch: gain + both blurs straight into the round's map (fald_shader.h)
        g_context->CSSetShader(g_faldGainBlurCS, nullptr, 0);
        BindCommon(r, true);
        g_context->CSSetShaderResources(5, 2, fields);
        g_context->CSSetShaderResources(FALD_FIELDS_SLOT, 1, &packed);
        ID3D11UnorderedAccessView* out = roundIdx ? r->gainBUAV : r->gain0UAV;
        g_context->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
        {
            FaldPassScope ps(roundIdx ? FALD_PASS_GAIN1 : FALD_PASS_GAIN0);
            if (indirect) g_context->DispatchIndirect(r->argsBuf, roundIdx ? FALD_ARGS_GAIN1 : FALD_ARGS_GAIN0);
            else g_context->Dispatch(gx, gy, 1);
        }
        UnbindCompute();
        return;
    }
    g_context->CSSetShader(g_faldGainCS, nullptr, 0);   // (the three-pass path is never indirect: the partial path needs the fused one)
    BindCommon(r, true);
    g_context->CSSetShaderResources(5, 2, fields);
    g_context->CSSetShaderResources(FALD_FIELDS_SLOT, 1, &packed);
    g_context->CSSetUnorderedAccessViews(0, 1, &r->gainAUAV, nullptr);
    { FaldPassScope ps(roundIdx ? FALD_PASS_GAIN1 : FALD_PASS_GAIN0); g_context->Dispatch(gx, gy, 1); }
    UnbindCompute();
    // horizontal: A -> B
    FillCB(r, roundIdx, 0);
    g_context->CSSetShader(g_faldBlurCS, nullptr, 0);
    BindCommon(r, true);
    g_context->CSSetShaderResources(9, 1, &r->gainASRV);
    g_context->CSSetUnorderedAccessViews(0, 1, &r->gainBUAV, nullptr);
    { FaldPassScope ps(roundIdx ? FALD_PASS_BLURH1 : FALD_PASS_BLURH0); g_context->Dispatch(gx, gy, 1); }
    UnbindCompute();
    // vertical: B -> A
    FillCB(r, roundIdx, 1);
    g_context->CSSetShader(g_faldBlurCS, nullptr, 0);
    BindCommon(r, true);
    g_context->CSSetShaderResources(9, 1, &r->gainBSRV);
    g_context->CSSetUnorderedAccessViews(0, 1, &r->gainAUAV, nullptr);
    { FaldPassScope ps(roundIdx ? FALD_PASS_BLURV1 : FALD_PASS_BLURV0); g_context->Dispatch(gx, gy, 1); }
    UnbindCompute();
    // final smoothed (gain, ceiling B_est) lives in A; copy to B so consumers always read gainB
    { FaldPassScope ps(roundIdx ? FALD_PASS_COPY1 : FALD_PASS_COPY0); g_context->CopyResource(r->gainBTex, r->gainATex); }
}

static std::string NarrowUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}

// Flat-lattice response: run the convolution once on a drive map of ones and keep the two fields.
// Must run after the fine textures exist; the flat textures are bound as SRVs t7/t8 from then on
// (they are nullptr during this call: the conv pass's packed output (u2) gets zeros for them here, and every conv run of a
// round rewrites its packed texture before the round's readers run).
static void ComputeFlatResponse(FaldResources* r) {
    const float one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    g_context->ClearUnorderedAccessViewFloat(r->driveUAV, one);
    ID3D11ShaderResourceView* saveT = r->flatTrueSRV; ID3D11ShaderResourceView* saveE = r->flatEstSRV;
    r->flatTrueSRV = nullptr; r->flatEstSRV = nullptr;          // not inputs of this pass
    FillCB(r, 0, 0, false);                                     // boost 1: the normalisation is the un-boosted lattice
    RunConv(r, r->driveSRV, r->driveSRV, nullptr);
    r->flatTrueSRV = saveT; r->flatEstSRV = saveE;
    g_context->CopyResource(r->flatTrueTex, r->bTrueTex);
    g_context->CopyResource(r->flatEstTex, r->bEstTex);
}

static void DumpTexture(ID3D11Texture2D* tex, const std::wstring& file, UINT w, UINT h, UINT bytesPerPx) {
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_device->CreateTexture2D(&d, nullptr, &st))) return;
    g_context->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_context->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        std::ofstream f(file, std::ios::binary);
        for (UINT y = 0; y < h; y++) f.write((const char*)m.pData + (size_t)y * m.RowPitch, (std::streamsize)w * bytesPerPx);
        g_context->Unmap(st, 0);
    }
    st->Release();
}

// Read back the first n floats of a small R32F texture's top row (dump only; stalls the GPU).
static bool ReadBackFloats(ID3D11Texture2D* tex, float* out, UINT n) {
    if (!tex) return false;
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    if (d.Width < n) return false;
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_device->CreateTexture2D(&d, nullptr, &st))) return false;
    g_context->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = false;
    if (SUCCEEDED(g_context->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        memcpy(out, m.pData, n * sizeof(float));
        g_context->Unmap(st, 0);
        ok = true;
    }
    st->Release();
    return ok;
}

// A whole buffer (dump only; stalls the GPU): to `file` and into `out`. False = nothing read (no buffer, no staging copy).
static bool DumpBuffer(ID3D11Buffer* buf, const std::wstring& file, std::vector<unsigned char>& out) {
    out.clear();
    if (!buf) return false;
    D3D11_BUFFER_DESC d; buf->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; d.StructureByteStride = 0;
    ID3D11Buffer* st = nullptr;
    if (FAILED(g_device->CreateBuffer(&d, nullptr, &st))) return false;
    g_context->CopyResource(st, buf);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_context->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        out.assign((const unsigned char*)m.pData, (const unsigned char*)m.pData + d.ByteWidth);
        g_context->Unmap(st, 0);
        std::ofstream f(file, std::ios::binary);
        f.write((const char*)out.data(), (std::streamsize)out.size());
    }
    st->Release();
    return !out.empty();
}

struct FaldDumpRequest {
    std::wstring dir;
    std::shared_ptr<void> token;
    bool requireToken = false;
};

struct ClientTokenImpersonateScope {
    bool active = false;
    bool ok = true;
    ClientTokenImpersonateScope(HANDLE tok, bool required) {
        if (tok) {
            active = SetThreadToken(nullptr, tok) != FALSE;
            ok = active;
        } else {
            ok = !required;
        }
    }
    ~ClientTokenImpersonateScope() { if (active) RevertToSelf(); }
    ClientTokenImpersonateScope(const ClientTokenImpersonateScope&) = delete;
    ClientTokenImpersonateScope& operator=(const ClientTokenImpersonateScope&) = delete;
};

// Consume a pending dump request: the directory (with a trailing separator) + optional client token, or empty when none.
static FaldDumpRequest TakeDumpRequest(MonitorContext* ctx) {
    FaldDumpRequest req;
    if (!ctx->faldDumpRequested.load(std::memory_order_acquire)) return req;
    {
        // the IPC handler writes faldDumpDir/Token under g_monitorsMutex before publishing the flag
        std::lock_guard<std::mutex> lk(g_monitorsMutex);
        req.dir = std::move(ctx->faldDumpDir);
        req.token = std::move(ctx->faldDumpToken);
        req.requireToken = ctx->faldDumpRequireToken;
        ctx->faldDumpDir.clear();
        ctx->faldDumpRequireToken = false;
    }
    ctx->faldDumpRequested.store(false, std::memory_order_release);
    if (!req.dir.empty() && req.dir.back() != L'\\' && req.dir.back() != L'/') req.dir += L'\\';
    return req;
}

// Fields + the INPUT frame (the main pass output the layer reads), after the compute passes.
static void DumpFields(MonitorContext* ctx, FaldResources* r, const std::wstring& dir) {
    const FaldPanelParams& p = r->params;
    const FaldSettings& fs = ctx->isHDREnabled ? ctx->hdrColorCorrection.fald : ctx->sdrColorCorrection.fald;
    DumpTexture(r->driveTex, dir + L"fald_drive.f32", p.cols, p.rows, 4);
    uint32_t restWords[4] = { 0u, 0u, 0u, 0u };
    bool restDumped = false;
    if (r->temporalMode == FALD_TEMPORAL_PANEL) {
        // panel clock: not on a seeding run (that frame is the stateless layer and the textures hold nothing yet).
        // filt / est = the maps both rounds' kernels saw; s0 / s1 = the parity clocks' LED states OF THIS FRAME (already
        // advanced; k = 0: the previous run's, untouched); dprev = the target the pass read (the previous frame's round-1
        // drives; dumped before the commit): s_p(before) is not kept, but filt = w0 s0 + w1 s1 checks offline, and
        // consecutive dumps check a step (DLC tests/test_fald_paneltime_warp.py replays them against the reference)
        if (!r->clkSeeded) {
            DumpTexture(r->driveFiltTex, dir + L"fald_drive_filt.f32", p.cols, p.rows, 4);
            DumpTexture(r->clkEstTex, dir + L"fald_clock_est.f32", p.cols, p.rows, 4);
            DumpTexture(r->clkStateTex[0], dir + L"fald_clock_s0.f32", p.cols, p.rows, 4);
            DumpTexture(r->clkStateTex[1], dir + L"fald_clock_s1.f32", p.cols, p.rows, 4);
            DumpTexture(r->clkPrevTex, dir + L"fald_clock_dprev.f32", p.cols, p.rows, 4);
            // the clock at rest (shared/fald_clock_rest.h): the watch pass's words (4 uint32) and per-zone levels (zones x
            // (c, q, n, 0) float32) as the GPU holds them after this run (a k = 0 run: the last clock run's)
            if (r->clkRest.words && r->clkRest.levels) {
                std::vector<unsigned char> w, lv;
                if (DumpBuffer(r->clkRest.words, dir + L"fald_clock_rest.u32", w) && w.size() >= sizeof(restWords)) {
                    memcpy(restWords, w.data(), sizeof(restWords));
                    restDumped = true;
                }
                DumpBuffer(r->clkRest.levels, dir + L"fald_clock_levels.f32", lv);
            }
        }
    }
    DumpTexture(r->bTrueTex, dir + L"fald_btrue.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(r->bEstTex, dir + L"fald_best.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(r->flatTrueTex, dir + L"fald_flat_btrue.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(r->flatEstTex, dir + L"fald_flat_best.f32", p.cols * p.sub, p.rows * p.sub, 4);
    DumpTexture(r->gainBTex, dir + L"fald_gain_fine.rg32f", p.cols * p.sub, p.rows * p.sub, 8);   // (gain, ceiling B_est) pairs, C15
    // black-frame LED boost: the zone flags of both rounds (cols x rows float32, 1 = non-black; fald_active.f32 = round 1,
    // the corrected frame the panel receives) and the reduce pass's results. -1 / 1 when the file has no LUT.
    float boostR[2][2] = { { 1.0f, -1.0f }, { 1.0f, -1.0f } };   // [round][0 boost, 1 zone count]
    if (p.hasBoost) {
        DumpTexture(r->activeTex[0], dir + L"fald_active_r0.f32", p.cols, p.rows, 4);
        DumpTexture(r->activeTex[1], dir + L"fald_active.f32", p.cols, p.rows, 4);
        ReadBackFloats(r->boostTex[0], boostR[0], 2);
        ReadBackFloats(r->boostTex[1], boostR[1], 2);
    }
    // starfield balancing: the five zone textures (cols x rows x 4 float32 each). fald_frame.* stays the SOURCE frame;
    // the balanced frame is not dumped (it exists only inside the passes) — fald_out.* with the option on is
    // Correct(Balance(source)), and dlc/fald/gpuemu.py reproduces Balance from fald_frame + these fields.
    if (r->starOn) {
        DumpTexture(r->starStatTex, dir + L"fald_star_stat.f32", p.cols, p.rows, 16);   // peak, gate, sparse, solid
        DumpTexture(r->starWTex, dir + L"fald_star_w.f32", p.cols, p.rows, 16);         // target weight wt, wt ln peak, flank flag, gate
        DumpTexture(r->starPlanTex, dir + L"fald_star_plan.f32", p.cols, p.rows, 16);   // w0_field, ln target, 0 (unused), ln peak
        DumpTexture(r->starPlan2Tex, dir + L"fald_star_plan2.f32", p.cols, p.rows, 16); // ln background, near, gate, w
        DumpTexture(r->starBgTex, dir + L"fald_star_bg.f32", p.cols, p.rows, 16);       // ln background, brightest pixel's index ly * zw + lx, lit sum, area
    }
    if (r->core2On) {  // the always-on core KC5: zone textures, cols x rows
        const FaldCore2Debug cd = FaldCore2DebugViews(r->core2);
        DumpTexture(cd.stat, dir + L"fald_core2_stat.f32", cd.cols, cd.rows, 16);     // P, M, lnG, 0
        DumpTexture(cd.zone, dir + L"fald_core2_zone.f32", cd.cols, cd.rows, 16);     // alpha_z, k, ln P, rate
        DumpTexture(cd.alphaState, dir + L"fald_core2_alpha_state.f32", cd.cols, cd.rows, 4);   // a_raw
        if (cd.flags != 0u) {              // the fine grid (cols * sub x rows * sub): node peaks (uint bits), the cap A of round 1
            DumpTexture(cd.nodePeak, dir + L"fald_core3_node_peak.u32", cd.cols * cd.sub, cd.rows * cd.sub, 4);
            DumpTexture(cd.nodeD, dir + L"fald_core3_node_d.f32", cd.cols * cd.sub, cd.rows * cd.sub, 4);
            DumpTexture(cd.nodeD0, dir + L"fald_core3_node_d0.f32", cd.cols * cd.sub, cd.rows * cd.sub, 4);   // round 0's
        }
    }
    UINT bpp = (ctx->swapchainFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 : 4;
    DumpTexture(r->inter, dir + (bpp == 8 ? L"fald_frame.rgba16f" : L"fald_frame.rgb10a2"), r->width, r->height, bpp);
    char clockText[3][192];                  // full-precision clock numbers (the stream's 6 digits cannot check k offline)
    snprintf(clockText[0], sizeof(clockText[0]), "%.4f\nclock_grid_ms %.6f\nclock_lock_residual %.6f\nclock_lock_gain %.6f",
             r->clkTimeMs, r->clkGridMs, r->clkResidual, r->clkGain);
    snprintf(clockText[1], sizeof(clockText[1]), "%.9g", (double)r->clkRefreshMs);
    snprintf(clockText[2], sizeof(clockText[2]), "%.9g %.9g %.9g %.9g", (double)r->clkFactor[0], (double)r->clkFactor[1],
             (double)r->clkFactor[2], (double)r->clkFactor[3]);
    std::ofstream meta(dir + L"fald_dump.txt");
    meta << "width " << r->width << "\nheight " << r->height << "\ncols " << p.cols << "\nrows " << p.rows
         << "\nlattice_px " << p.latW << " " << p.latH << " (origin " << p.originX << " " << p.originY << "; pitch latW / cols x"
         << " latH / rows px" << (FaldLatticeFractional(p) ? ", FRACTIONAL" : "") << ", zones up to " << p.cellW << "x" << p.cellH
         << " px: docs/fald-fractional-pitch.md)"
         << "\nsub " << p.sub << "\nframe_format " << (bpp == 8 ? "R16G16B16A16_FLOAT scRGB linear (1.0 = 80 nits)" : "R10G10B10A2_UNORM")
         << "\nmode " << (r->builtForHdr ? "HDR" : "SDR_ACM")
         << "\ntransfer " << (p.transfer == FALD_TRANSFER_GAMMA ? "gamma" : "pq") << "\nsdr_gamma " << p.sdrGamma << "\nwhite_nits " << p.white
         << "\nout_file " << (bpp == 8 ? "fald_out.rgba16f" : "fald_out.rgb10a2") << " (same format; the layer's OUTPUT, debug mode " << r->debugMode << ")"
         << "\nped_mode " << (((r->pedMode == 1) && p.hasPedColour) ? "channel" : "white")
         << "\nped_rgb " << p.pedRGB[0] << " " << p.pedRGB[1] << " " << p.pedRGB[2] << (p.hasPedColour ? " (FLD2)" : " (FLD1, white)")
         << "\nped_chroma_gain " << p.chromaGain << " fade " << ((p.chromaLo < 0.0f) ? p.lumFadeLo : p.chromaLo) << " " << ((p.chromaHi < 0.0f) ? p.lumFadeHi : p.chromaHi)
         << "\ntemporal_mode " << r->temporalMode << " (0 off, 3 panel clock)"
         << "\ndt_ms " << r->dtMs
         << "\nstate_valid " << (r->stateValid ? 1 : 0)
         << "\nclock_closure " << r->clkClosure << "\nclock_parity " << r->clkParity << " (-1 unknown: both clocks, robust)"
         << "\nclock_seed " << (r->clkSeeded ? 1 : 0) << " (1 = this run (re-)seeded the clocks: the stateless layer, no clock files)"
         << "\nclock_time_ms " << clockText[0] << "\nclock_refresh_ms " << clockText[1]
         << " (time / grid: ms since the seeding run; grid = the centre of this run's refresh on the phase-locked grid AFTER the"
         << " update, residual in periods)\nclock_refresh_index " << r->clkIndex << "\nclock_elapsed_refreshes " << r->clkElapsed
         << " (k = round((time - the previous run's grid) / period); 0 = the same refresh: the previous run's maps were held; > " << FALD_CLOCK_MAX_REFRESHES
         << ": factors exactly 1)\nclock_factors " << clockText[2] << " (true0 est0 true1 est1)\nclock_weights " << r->clkW[0] << " " << r->clkW[1]
         << " (mode 3 files: fald_drive_filt.f32 / fald_clock_est.f32 = the maps the kernels saw, fald_clock_s0.f32 / _s1.f32 ="
         << " the clocks' LED states of this frame, fald_clock_dprev.f32 = the previous frame's round-1 drives)";
    if (restDumped)
        meta << "\nclock_run_seq " << restWords[1] << "\nclock_rest_flags " << restWords[2]
             << " (1 allowed, 2 reset, 4 still)\nclock_at_rest " << (((restWords[2] & FALD_CLOCK_REST_ALLOWED) != 0u && restWords[0] != restWords[1]) ? 1 : 0)
             << " (from fald_clock_rest.u32 [the last clock run with a zone not confined, the run, its flags, 0]; files"
             << " fald_clock_levels.f32 = zones x (c, q, n, 0) float32)";
    meta << "\nboost_in_file " << (p.hasBoost ? 1 : 0) << "\nboost_steps " << p.boostN << "\nzones_total " << (p.cols * p.rows)
         << "\nboost_lit_nits " << p.boostLitNits << "\nboost_lit_frac " << p.boostLitFrac
         << "\nboost_dim_nits " << p.boostDimNits << "\nboost_dim_frac " << p.boostDimFrac
         << "\nboost_rule " << p.boostRule << " (0 = LIT-or-DIM, 1 = LIT-or-MEAN)\nboost_mean_gamma " << p.boostMeanGamma
         << "\nboost_mean_thresh " << p.boostMeanThresh
         << "\nactive_zones_r0 " << (int)boostR[0][1] << "\nboost_r0 " << boostR[0][0]
         << " (round 0: the source frame)\nactive_zones_r1 " << (int)boostR[1][1] << "\nboost_r1 " << boostR[1][0]
         << " (round 1: the corrected frame; this boost is in fald_btrue.f32; files fald_active_r0.f32 / fald_active.f32)"
         << "\nstarfield " << (r->starOn ? 1 : 0) << " (setting " << (fs.star.enabled ? 1 : 0)
         << (fs.star.autoTune ? ", AUTO: keep_nits, even_reach, area_lo, area_hi, reach below follow the panel file" : ", CUSTOM")
         << ", span " << FaldStarSpan(r->star.areaHi) << " px"
         << "; 1 = every pass read Balance(fald_frame); files fald_star_stat.f32 [peak, gate, sparse, solid], fald_star_w.f32"
         << " [target weight wt, wt ln peak, flank flag, gate], fald_star_plan.f32 [w0_field, ln target, 0 (unused), ln peak],"
         << " fald_star_plan2.f32 [ln background, near, gate, w], fald_star_bg.f32 [ln background, brightest pixel's"
         << " index ly * zw + lx (zw = the zone's own width), lit sum, area]:"
         << " cols x rows x 4 float32)"
         << "\nstarfield even " << r->star.even << " target_gain " << r->star.targetGain
         << " target_sigma " << r->star.targetSigma << " keep_nits " << r->star.keepNits
         << " even_reach " << r->star.evenReach << " cap_nits " << r->star.capNits << " strength " << r->star.strength
         << "\nstarfield area_lo " << r->star.areaLo << " area_hi " << r->star.areaHi << " peak_hi " << r->star.peakHi
         << " reach " << r->star.reach << " nb_lo " << r->star.nbLo << " nb_hi " << r->star.nbHi
         << "\nrun_path " << (r->lastPartial ? "partial" : "full") << " (shared/fald_change.h: partial = the touched zones' statistics only,"
         << " the rest by the decide pass; the fields are the same bytes either way)"
         << "\ncore2 " << (r->core2On ? 1 : 0) << " (the always-on core, switch coreMode " << fs.coreMode << " = " << FaldCoreModeName(fs.coreMode)
         << "; shared/fald_core2.h: files fald_core2_stat.f32 [P, M, lnG, 0], fald_core2_zone.f32 [alpha_z, k, ln P, rate],"
         << " fald_core2_alpha_state.f32 [a_raw]; the fine grid: fald_core3_node_peak.u32, fald_core3_node_d.f32 [round 1's cap A]"
         << " / _d0 [round 0's])"
         << "\ncore2_flags " << (r->core2On ? FaldCore2DebugViews(r->core2).flags : 0u)
         << "\nparams " << NarrowUtf8(r->paramsPath) << "\nframes_run " << r->framesRun << "\n";
    std::cout << "[FALD] Monitor " << ctx->index << " dump written to " << NarrowUtf8(dir) << std::endl;
}

// The OUTPUT frame (what the pixel pass wrote into the real target), after the Draw. With debug
// mode 4 (identity) it must equal fald_frame.* bit for bit — the H4 check of the work guide.
static void DumpOutput(MonitorContext* ctx, FaldResources* r, ID3D11RenderTargetView* finalRT, const std::wstring& dir) {
    ID3D11Resource* res = nullptr;
    finalRT->GetResource(&res);
    if (!res) return;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex))) && tex) {
        UINT bpp = (ctx->swapchainFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 : 4;
        DumpTexture(tex, dir + (bpp == 8 ? L"fald_out.rgba16f" : L"fald_out.rgb10a2"), r->width, r->height, bpp);
        tex->Release();
    }
    res->Release();
}

bool FaldSetExemptRects(const std::vector<FaldExemptRect>& desktop) {
    std::lock_guard<std::mutex> lock(g_faldExemptMutex);
    const bool same = desktop.size() == g_faldExemptDesktop.size() &&
                      (desktop.empty() || memcmp(desktop.data(), g_faldExemptDesktop.data(), desktop.size() * sizeof(FaldExemptRect)) == 0);
    if (same) return false;
    g_faldExemptDesktop = desktop;
    return true;
}

std::vector<FaldExemptRect> FaldExemptRects() {
    std::lock_guard<std::mutex> lock(g_faldExemptMutex);
    return g_faldExemptDesktop;
}

// A debug view is on: the pixel pass again, the view off, inside DesktopLUT's own windows on this monitor
// (shared/fald_exempt.h), so the interface stays readable. The main draw's bindings are still in place; only the CB
// (word 24 = 0), the rasterizer state and the scissor change, and both are put back as they were.
static void DrawExempt(const MonitorContext* ctx, FaldResources* r) {
    if (!g_faldExemptRS) return;
    FaldExemptRect desk[FALD_EXEMPT_HOST_RECTS];
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_faldExemptMutex);
        for (const FaldExemptRect& d : g_faldExemptDesktop) {
            if (n == FALD_EXEMPT_HOST_RECTS) { desk[n - 1] = FaldExemptUnion(desk[n - 1], d); continue; }
            desk[n++] = d;
        }
    }
    if (n == 0) return;
    FaldExemptRect mon[FALD_EXEMPT_WIRE_RECTS], fr[FALD_EXEMPT_FRAME_RECTS];
    const int m = FaldExemptForMonitor(desk, n, ctx->x, ctx->y, ctx->width, ctx->height, false, mon, FALD_EXEMPT_WIRE_RECTS);
    const int k = FaldExemptToFrame(mon, m, ctx->width, ctx->height, r->width, r->height, fr);
    if (k == 0) return;
    FillCB(r, 1, 0, true, 0);
    ID3D11RasterizerState* prevRS = nullptr;
    g_context->RSGetState(&prevRS);
    D3D11_RECT prevScissor[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT prevCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    g_context->RSGetScissorRects(&prevCount, prevScissor);
    g_context->RSSetState(g_faldExemptRS);
    for (int i = 0; i < k; i++) {
        const D3D11_RECT rc = { fr[i].x0, fr[i].y0, fr[i].x1, fr[i].y1 };
        g_context->RSSetScissorRects(1, &rc);
        g_context->Draw(3, 0);
    }
    g_context->RSSetState(prevRS);
    if (prevRS) prevRS->Release();
    g_context->RSSetScissorRects(prevCount, prevCount ? prevScissor : nullptr);
}

// The always-on core's passes of a run (shared/fald_core2.h; the hook has the same two). On the partial path they
// dispatch by the decide pass's arguments and COMPARE what the correction reads of their output with the previous run's
// (the change flags at u5: alpha_z in Z2, the round's cap in its last pass), so the CB they read must carry the path bit
// and, for a cap, its round — written here, whatever pass filled the CB last. A full run binds no flags and leaves the CB
// as it is.
static void RunCoreZone(FaldResources* r, bool partial) {
    if (!r->core2On) return;
    if (partial) { r->runMode = (r->runMode & ~0xFFu) | 1u; FillCB(r, 0); }
    FaldCore2RunZone(r->core2, g_context, r->cb, partial ? r->argsBuf : nullptr, FALD_ARGS_CORE_LATTICE, partial ? r->changeFlagsUAV : nullptr,
                     partial ? r->argsLateUAV : nullptr);
}
static void RunCoreCap(FaldResources* r, uint32_t round, bool partial) {
    if (!r->core2On) return;
    if (partial) { r->runMode = (r->runMode & ~0xFFu) | 1u; FillCB(r, round); }
    ID3D11ShaderResourceView* gain = (round == 0 && r->gainFused) ? r->gain0SRV : r->gainBSRV;   // the round's (gain, ceiling) map
    FaldCore2RunCap(r->core2, g_context, r->cb, gain, round, partial ? r->argsBuf : nullptr, round ? FALD_ARGS_CORE_FINE1 : FALD_ARGS_CORE_FINE0,
                    partial ? r->argsLateUAV : nullptr);
}

// The settings a run's textures depend on besides the panel file and the frame: a change means the previous run's
// textures do not stand for this run (the change-driven path's settingsSame).
static_assert(sizeof(FaldResources::StarCB) == 52, "the key hashes StarCB as raw bytes: 13 four-byte fields, no padding");
// useFuse: the starfield's graph THIS run would take (FaldRunPasses' decision): another graph than the previous run's = a
// full run, so the zone gate and the standing textures always belong to one graph.
static unsigned long long SettingsKey(const FaldResources* r, const FaldTemporalSettings& ts, bool useFuse) {
    // shared/fald_d3d.h FaldComputeSettingsKey: the overlay's inputs — no panel generation (a panel-file change rebuilds
    // and zeroes lastSettingsKey), the starfield's settings in effect always (AUTO resolved, clamped: FaldRunPasses).
    FaldSettingsKeyIn in;
    in.debugMode = r->debugMode; in.pedMode = r->pedMode; in.starOn = r->starOn ? 1u : 0u; in.gainFused = r->gainFused ? 1u : 0u;
    in.convVariant = r->convVariant;
    in.core2Mode = r->core2On ? r->core2Flags : 0u;   // the always-on core's mode (its fields are part of the state)
    in.star = &r->star; in.starBytes = sizeof(r->star);
    in.starFuse = r->starOn && useFuse;
    in.temporal = &ts;
    return FaldComputeSettingsKey(in);
}

// The core layer's rate-cap governor (shared/fald_core_governor.h), once per run: the force key, the mode, the refresh
// interval; the GPU time of finished full runs (the timing ring); this run's content-frame clock. Publishes the status for
// the interface / the pipe and posts an Events line on a state change.
// coreMode: the always-on core's mode of this run (the status word carries it with the conv variant / tune state).
static void UpdateCoreGovernor(MonitorContext* ctx, FaldResources* r, bool newContent, double nowMs, uint32_t coreMode) {
    FaldCoreGovernor& gov = r->coreGov;
    gov.Configure(g_faldCoreForce.load());
    gov.SetRefreshMs(ctx->frameTimeExactMs);
    const unsigned long long refreshUs = (unsigned long long)(ctx->frameTimeExactMs * 1000.0f + 0.5f);
    gov.SetMode(((unsigned long long)(ctx->isHDREnabled ? 1u : 0u) << 63) ^ ((unsigned long long)r->width << 40) ^
                ((unsigned long long)r->height << 20) ^ refreshUs);
    gov.SetEnabled(true);
    FaldCoreTimingSample smp[FaldCoreTiming::kSlots];
    const unsigned int n = FaldCoreTimingCollect(&r->coreTiming, g_context, smp, FaldCoreTiming::kSlots);
    for (unsigned int i = 0; i < n; i++) gov.OnSample(smp[i].coreUs);
    if (newContent) gov.OnContentFrame(nowMs);
    const FaldCoreGovernorStatus st = gov.Status();
    const bool changed = st.generation != r->coreGovPublishedGen;
    const bool refusalStale = r->publishedRefusal != DWM_HOOK_FALD_REFUSAL_NONE;   // a refusal (or nothing) published: clear it now
    if (changed || refusalStale || (r->framesRun % 120ull) == 0ull) {
        FaldCoreGovPublish(ctx->index, ctx->isHDREnabled, st,
                           DwmHookFaldCoreExtra(FaldConvSoOf(r->convVariant), (uint32_t)r->convTune.GetState(), coreMode, r->core2On ? 1 : 0,
                                                DWM_HOOK_FALD_REFUSAL_NONE, 0u));
        r->publishedRefusal = DWM_HOOK_FALD_REFUSAL_NONE;
    }
    if (changed) {
        const bool first = r->coreGovPublishedGen == 0xFFFFFFFFu;
        r->coreGovPublishedGen = st.generation;
        if (!first || st.state == FaldCoreGovState::Capped) {   // the first Running is no news
            FaldCoreGovReport rep;
            FaldCoreGovReportFor(ctx->index, nullptr, ctx->isHDREnabled, rep);   // the overlay's own (no position needed)
            FaldCoreGovPostEvent(ctx->index, ctx->isHDREnabled, rep);
        }
        std::cout << "[FALD] Monitor " << ctx->index << " core governor: " << FaldCoreGovStateName(st.state)
                  << " (p90 " << st.p90Us / 1000.0 << " ms, budget " << st.budgetUs / 1000.0 << " ms, spacing "
                  << st.spacingMs << " ms)" << std::endl;
    }
}

// The pixel pass: the intermediate + the standing fields -> finalRT (the fullscreen triangle; g_vs bound by the caller).
// filt = debug view 7's "filtered" map (t10). Leaves the pixel stage's views null.
static void RunPixel(MonitorContext* ctx, FaldResources* r, ID3D11RenderTargetView* finalRT, ID3D11ShaderResourceView* filt) {
    FillCB(r, 1);
    g_context->OMSetRenderTargets(1, &finalRT, nullptr);
    g_context->PSSetShader(g_faldPS, nullptr, 0);
    BindCommon(r, false);
    ID3D11ShaderResourceView* fields[2] = { r->bTrueSRV, r->bEstSRV };
    g_context->PSSetShaderResources(5, 2, fields);
    g_context->PSSetShaderResources(FALD_FIELDS_SLOT, 1, &r->fieldsSRV);          // t39: the same packed (SampleFields)
    g_context->PSSetShaderResources(9, 1, &r->gainBSRV);
    // debug view 7: instantaneous vs filtered (mode 3: vs the clocks' mean LED state of this frame)
    g_context->PSSetShaderResources(4, 1, &r->driveSRV);
    g_context->PSSetShaderResources(10, 1, &filt);
    g_context->PSSetShaderResources(13, 1, &r->activeSRV[1]);                     // debug view 8 (nullptr without a boost LUT)
    if (r->starFuse != 0u) g_context->PSSetShaderResources(FALD_STAR_GATE_SLOT, 1, &r->starGateSRV);   // t20: where Balance can act
    { FaldPassScope ps(FALD_PASS_PIXEL); g_context->Draw(3, 0); }
    if (r->debugMode != 0) DrawExempt(ctx, r);   // a view: DesktopLUT's windows keep the corrected picture
    ID3D11ShaderResourceView* nullSrv[FALD_SRV_SLOTS] = {};
    g_context->PSSetShaderResources(0, FALD_SRV_SLOTS, nullSrv);
    g_context->PSSetShaderResources(FALD_FIELDS_SLOT, 1, nullSrv);                // t39 (the conv pass's u2 next run)
    ID3D11ShaderResourceView* nullCore[FALD_CORE_SRV_SLOTS] = {};                 // the core's t41 / t42 / t48 (its passes' UAVs next run)
    g_context->PSSetShaderResources(40, FALD_CORE_SRV_SLOTS, nullCore);
    ID3D11Buffer* nullCB = nullptr;
    g_context->PSSetConstantBuffers(3, 1, &nullCB);
}

void FaldRunPasses(MonitorContext* ctx, ID3D11RenderTargetView* finalRT, bool newContent, unsigned long long frameKey,
                   const FaldChangeRect* rects, int numRects, ID3D11Buffer* frameChanged, unsigned int frameChangedOffset,
                   unsigned long long passKey) {
    FaldResources* r = ctx ? ctx->fald : nullptr;
    if (!r || !r->valid || !finalRT) return;
    const FaldSettings& fs = ctx->isHDREnabled ? ctx->hdrColorCorrection.fald : ctx->sdrColorCorrection.fald;
    r->debugMode = fs.debugMode;
    r->pedMode = fs.pedMode;
    // Starfield balancing (work guide S1): on = the five zone textures exist; off = they are released and nothing
    // below knows the option exists (CB word 35 = 0, t15 / t18 unbound). The clamped settings always go into the CB words
    // 52-65 (read by the shaders only when word 35 is set) so a dump reports them either way.
    // AUTO: the five panel-dependent fields come from the panel file's facts (made once at Build: a few flops here). r->star
    // holds the values in effect and is hashed by SettingsKey, so switching AUTO, an edit and a new file each run in full.
    {
        FaldStarfieldSettings st = fs.star;
        if (st.autoTune) {
            const FaldStarResolved res = FaldStarfieldResolve(r->starFacts);
            st.areaLo = res.areaLo; st.areaHi = res.areaHi;
            st.reach = res.reach; st.evenReach = res.evenReach; st.keepNits = res.keepNits;
        }
        FaldStarfieldClamp(st);
        r->star.even = st.even; r->star.targetGain = st.targetGain; r->star.capNits = st.capNits;
        r->star.strength = st.strength; r->star.areaLo = st.areaLo; r->star.areaHi = st.areaHi; r->star.peakHi = st.peakHi;
        r->star.nbLo = st.nbLo; r->star.nbHi = st.nbHi; r->star.reach = st.reach; r->star.evenReach = st.evenReach;
        r->star.targetSigma = st.targetSigma; r->star.keepNits = st.keepNits;
        if (st.enabled) r->starOn = EnsureStar(r);
        else if (r->starStatTex || r->starWTex || r->starPlanTex || r->starBgTex || r->starPlan2Tex || r->starOn) ReleaseStar(r);
    }
    // The always-on core (FaldSettings::coreMode; shared/fald_core2.h): on = its zone / fine textures exist and its shaders
    // compiled; off = released, b3 / t41 / t42 / t48 unbound (CoreGain = identity) — today's layer bit for bit.
    r->core2Flags = FaldCore2FlagsOfMode(fs.coreMode);
    const bool core2CapOk = !(r->core2Flags & FALD_CORE2_CAP) || FaldCore2CapFits(r->params.cols, r->params.rows, r->params.sub);
    if (r->core2Flags && core2CapOk && FaldCore2ShadersReady()) {
        if (!r->core2) r->core2 = FaldCore2Create();
        r->core2On = FaldCore2Ensure(r->core2, g_device, r->params.cols, r->params.rows, r->params.sub, r->zoneSlices);
    } else if (r->core2 || r->core2On) {
        FaldCore2Destroy(r->core2); r->core2 = nullptr; r->core2On = false;
    }

    // Temporal drive state ("LED lag", the panel clock's pass 1c): the bookkeeping — dt, the mode / reset rules, the
    // clock's time law, which map each kernel reads — is shared/fald_temporal.cpp FaldTemporalBeginRun (the DWM hook runs
    // the same). Only the D3D side is here. The panel clock's period is the monitor's CURRENT nominal refresh
    // (capture.cpp re-reads it when the duplication is re-created, i.e. on every mode change).
    FaldTemporalSettings ts;
    ts.mode = FaldTemporalModeOf(fs.temporalMode); ts.clockClosure = fs.clockClosure; ts.clockParity = fs.clockParity;
    // panel clock (mode 3, work guide C13): its textures exist only while the mode is on; a failed creation runs as off
    bool clockOk = false;
    if (ts.mode == FALD_TEMPORAL_PANEL) clockOk = EnsureClock(r);
    else if (r->clkStateTex[0] || r->clkStateTex[1] || r->clkPrevTex || r->clkEstTex) ReleaseClock(r);
    LARGE_INTEGER qpcNow, qpcFreq;
    QueryPerformanceCounter(&qpcNow); QueryPerformanceFrequency(&qpcFreq);
    const double nowMs = (double)qpcNow.QuadPart * 1000.0 / (double)qpcFreq.QuadPart;
    UpdateCoreGovernor(ctx, r, newContent, nowMs, fs.coreMode);
    UpdateConvTune(ctx, r);                 // the conv auto-tune's finished timed dispatches; a decision switches the variant
    // the clock at rest: what the GPU decided some runs ago (no flush, no wait) — it ends a settle hold with nothing to settle
    FaldClockRestCollect(&r->clkRest, g_context, [r](const uint32_t* w) { FaldClockRestNote(r, w[0], w[1], w[2]); });
    // the drive maps the kernels of a round read: round 0 has its own instantaneous map; the panel clock's B_true map —
    // ONE pass per run, read by both rounds — is the round-1 filtered slot, as on main (RunPanelClock)
    auto mapSrv = [r](FaldDriveMap m, uint32_t round) {
        return m == FALD_MAP_FILTERED ? r->driveFiltSRV
             : (m == FALD_MAP_CLOCK_EST ? r->clkEstSRV : (round ? r->driveSRV : r->drive0SRV));
    };

    // ---- the path of this run (shared/fald_change.h): the zones the rects touched, the preconditions ----
    const FaldPanelParams& p = r->params;
    const unsigned int totalZones = p.cols * p.rows, maxZones = FaldChangeMaxZones(totalZones);
    r->touched.clear();
    bool listOk = false;
    // (the rects are a difference against the previous run's intermediate only when the same main pass made both: fald.h
    // passKey; the trusted default keeps the callers that vouch for them as before)
    const bool rectsOk = numRects >= 0 && (passKey == FALD_PASS_KEY_TRUSTED || (passKey != 0 && passKey == r->lastPassKey));
    r->lastPassKey = passKey;               // (this run's intermediate is the next run's reference, whatever path it takes)
    // The starfield's S0 probe reads up to 2 x span px beyond a zone (fald_change.h inflatePx): the zones that far around a
    // rect are swept too. r->star / r->starOn are THIS run's (above); another areaHi than the previous run's is a full run.
    const unsigned int inflatePx = r->starOn ? 2u * FaldStarSpan(r->star.areaHi) : 0u;
    if (rectsOk) listOk = FaldTouchedZones(rects, numRects, p.originX, p.originY, p.latW, p.latH, p.cols, p.rows, maxZones, r->touched,
                                           nullptr, inflatePx);
    else if (!newContent && frameKey != 0 && frameKey == r->lastFrameKey) listOk = true;   // the previous run's frame again
    // ---- the starfield's graph of this run (fald_shader.h above g_faldStarFuseSource): fused when its shaders, its buffers
    // and, for zones of several slices, the core's node partials are there; else the separate S0 and round-0 sweeps, the same
    // fields bit for bit (g_faldStarFuseOverride = 0 forces those). Part of the settings key: a switch runs in full.
    const bool fuseReady = r->starOn && totalZones <= FALD_STAR_FUSE_ZONES_MAX && StarFuseShadersReady(r->zoneSlices) &&
                           r->starGateBuf && r->starListBuf && (r->zoneSlices <= 1u || r->starPartBuf) &&
                           (!r->core2On || r->zoneSlices <= 1u || FaldCore2NodePartSRV(r->core2) != nullptr);
    const bool useFuse = g_faldStarFuseOverride != 0 && fuseReady;
    const unsigned long long settingsKey = SettingsKey(r, ts, useFuse);
    FaldChangeInputs in = {};
    in.stateComplete = r->stateComplete; in.settingsSame = settingsKey == r->lastSettingsKey;
    in.frameKnown = listOk && frameKey != 0; in.newContent = newContent; in.gainFused = r->gainFused;
    in.temporalMode = clockOk ? ts.mode : FALD_TEMPORAL_OFF;   // the mode that runs (FaldTemporalBeginRun)
    in.touchedZones = (unsigned int)r->touched.size(); in.totalZones = totalZones;
    bool partial = g_faldPartialOverride != 0 && FaldChangeDecide(in, maxZones) == FALD_CHANGE_PARTIAL;   // + the routing rule below

    // ---- the rate cap (shared/fald_core_governor.h): a full run the governor holds back keeps the standing fields and runs
    // only the pixel pass on the new frame — before the LED-lag bookkeeping, which a held run does not advance (the
    // layer's time stands still between full runs)
    bool held = false;
    if (!partial && r->fieldsStand && in.settingsSame)
        held = g_faldCoreHoldOverride >= 0 ? g_faldCoreHoldOverride == 1 : !r->coreGov.FullAllowed(nowMs);
    if (held) {
        r->runMode = FaldRunModeWord(false, FaldConvSoOf(r->convVariant), 0);
        r->starFuse = useFuse ? 2u : 0u;       // the standing gate's thresholds hold for new pixels too (they follow the plan alone)
        ID3D11RenderTargetView* nullRT0 = nullptr;
        g_context->OMSetRenderTargets(1, &nullRT0, nullptr);
        // debug view 7's "filtered" map as the last full run bound it (mode 3 without seeded clock textures runs as off)
        const FaldDriveMap filtMap = (ts.mode == FALD_TEMPORAL_PANEL && clockOk && !r->clkSeeded && r->stateValid)
            ? FALD_MAP_CLOCK_EST : FALD_MAP_DRIVE;
        RunPixel(ctx, r, finalRT, mapSrv(filtMap, 1));
        r->framesRun++; r->heldRuns++;
        r->lastPartial = false;
        r->stateComplete = false;              // the standing textures are not this frame's: the next run that is not held is full
        r->heldPending = true;                 // static desktop: schedule a deferred full run once the spacing passes
        return;
    }
    r->heldPending = false;
    const FaldTemporalRun trun = FaldTemporalBeginRun(r, ts, clockOk, qpcNow.QuadPart, qpcFreq.QuadPart, ctx->frameTimeExactMs);
    const bool panel = trun.panel;
    const FaldClockPlan plan = trun.clock;
    // The routing rule: the kernels must read the maps the previous run's fields were made from. A run that (re-)seeds
    // the panel clock reads the instantaneous drives where the clock runs before and after it read the clock's maps; the
    // GPU compares each map with its own previous value, not one map with another, so a changed routing takes the full
    // path (a seeding run follows a reset — idle, a mode / period change — and the first clock run follows the seed).
    if (partial && (trun.trueMap != r->lastTrueMap || trun.estMap != r->lastEstMap)) partial = false;
    if (!partial) r->coreGov.OnFullRun(nowMs);
    if (partial && !r->touched.empty()) {                             // the list for the sweeps (t38)
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_context->Map(r->zoneListBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, r->touched.data(), r->touched.size() * sizeof(uint32_t));
            g_context->Unmap(r->zoneListBuf, 0);
        }
    }
    r->runMode = FaldRunModeWord(partial, FaldConvSoOf(r->convVariant), (unsigned int)r->touched.size());
    r->starFuse = useFuse ? 1u : 0u;           // CB words 85 / 86 of every pass of this run
    if (useFuse && ++r->starRunSeq == 0u) r->starRunSeq = 1u;   // this run's number for the zone stamps (never 0)

    // the main pass rendered into r->inter with finalRT unbound; make sure the RTV is off before
    // the intermediate is read as an SRV
    ID3D11RenderTargetView* nullRT = nullptr;
    g_context->OMSetRenderTargets(1, &nullRT, nullptr);
    // Gate governor GPU timing strictly on full runs (!partial) so cheap partial runs never dilute the p90 window.
    const int tslot = !partial ? FaldCoreTimingBegin(&r->coreTiming, g_context, r) : -1;

    // black-frame LED boost (panel files with a LUT): each round's boost comes from the zone flags of the frame the
    // panel receives in that round (the decide pass after its sweep finishes it from the persistent count), and is NOT
    // routed through the panel clock (instant on the panel).
    // The starfield plan of THIS source frame; every pass below reads Balance(source). Partial: S0 on the touched
    // zones, then the plan and a full round-0 sweep only if a zone's star statistic moved (the decide pass's arguments).
    const StatDispatch stat0Full = { false, true, FALD_ARGS_STAT0_FULL, FALD_ARGS_STAT0_FULL_COMBINE };
    const StatDispatch stat0Part = { true, true, FALD_ARGS_STAT0_PART, FALD_ARGS_STAT0_PART_COMBINE };
    const StatDispatch stat1Full = { false, true, FALD_ARGS_STAT1_FULL, FALD_ARGS_STAT1_FULL_COMBINE };
    const StatDispatch stat1Part = { true, true, FALD_ARGS_STAT1_PART, FALD_ARGS_STAT1_PART_COMBINE };
    // The always-on core (shared/fald_core2.h): stateless, its CB per run. Only an upload (b3; nothing is bound), and before
    // the star passes: the fused S0F writes round 0's core statistics and node peaks.
    if (r->core2On) FaldCore2BeginRun(r->core2, g_context, r->core2Flags);
    // The caller's "the frame changed everywhere" (fald.h frameChanged: the dynamic tone map's peak moved, decided on the
    // GPU): copied into changeFlags[3], GPU to GPU, and the decide pass before any sweep orders S0 and round 0's sweep in
    // full when it is set; every later decide takes it as "moved" (fald_change.h). Without such a caller the flag is 0.
    const bool frameMayChange = partial && frameChanged != nullptr;
    if (frameMayChange) {
        const D3D11_BOX box = { frameChangedOffset, 0, 0, frameChangedOffset + 4u, 1, 1 };
        g_context->CopySubresourceRegion(r->changeFlagsBuf, 0, FALD_CHANGE_FLAG_FRAME_BYTES, 0, 0, frameChanged, 0, &box);
        RunDecide(r, 3, true);
    }
    if (useFuse) {   // S0F in S0's place; S3 after the plan: the zone gate and the zones round 0 still has to sweep balanced
        if (!partial) RunStarFuse(r, false);
        else {       // as S0 below; the decide pass empties the star list and orders S1 / S2 (a statistic moved) and S3 (+ a zone pending)
            RunStarFuse(r, true, false, frameMayChange); if (frameMayChange) RunStarFuse(r, false, true);
            RunDecide(r, 2, true);
        }
        RunStarPlan(r, partial);
        RunStarList(r, partial);
    } else if (r->starOn) {
        if (!partial) RunStar(r);
        else {   // S0 on the touched zones; the plan passes if a statistic moved — they re-order round 0's sweep in full if the PLAN moved
            RunStarS0(r, true, false, frameMayChange); if (frameMayChange) RunStarS0(r, false, true);
            RunDecide(r, 2, true); RunStarPlan(r, true);
        }
    }
    FaldCoreTimingStamp(&r->coreTiming, g_context, tslot, 1);
    FaldCoreTimingStamp(&r->coreTiming, g_context, tslot, 2);   // (stamps 2 - 1, 4 - 3, 6 - 5: the flank fade's slots, now empty)
    if (plan.runPass) RunPanelClock(r, partial);   // mode 3: the state of this frame comes from PAST frames only (PanelDriveState.fields)
    // round 0: the sweep (full; partial: the touched zones — or the whole lattice when the starfield moved; the fused star
    // graph: S0F did it, S3's zones follow balanced)
    if (useFuse) RunStatStarList(r, partial);
    else if (!partial) RunStat(r, 0);
    else if (!r->starOn && !frameMayChange) RunStat(r, 0, kStatPartial);   // (else the pre-decide's / decide(2)'s arguments)
    else { RunStat(r, 0, stat0Full); RunStat(r, 0, stat0Part); }
    RunDecide(r, 0, partial);              // round 0's boost; partial: what follows from the flags
    // the core's zone passes (the cut, alpha, the spread gate) after the decide: partial = by its arguments (only when a
    // zone's core statistics or a drive moved; else the previous run's zone field stands — the full path's bytes)
    RunCoreZone(r, partial);
    RunConv(r, mapSrv(trun.trueMap, 0), mapSrv(trun.estMap, 0), r->boostSRV[0], 0, partial);
    RunGain(r, 0, partial);
    RunCoreCap(r, 0, partial);             // round 0's cap from round 0's gain (the round-1 statistic reads it)
    FaldCoreTimingStamp(&r->coreTiming, g_context, tslot, 3);
    FaldCoreTimingStamp(&r->coreTiming, g_context, tslot, 4);
    // round 1: the sweep of the corrected frame (partial: the whole lattice if round 0 moved, else the touched zones)
    if (!partial) RunStat(r, 1);
    else { RunStat(r, 1, stat1Full); RunStat(r, 1, stat1Part); }
    RunDecide(r, 1, partial);              // round 1's boost; partial: the convolution, the gain and the pixel pass from the flags
    RunConv(r, mapSrv(trun.trueMap, 1), mapSrv(trun.estMap, 1), r->boostSRV[1], 1, partial);
    RunGain(r, 1, partial);
    RunCoreCap(r, 1, partial);             // round 1's cap from round 1's gain (the pixel pass reads it)
    FaldCoreTimingStamp(&r->coreTiming, g_context, tslot, 5);
    FaldCoreTimingStamp(&r->coreTiming, g_context, tslot, 6);
    r->framesRun++;
    r->lastPartial = partial;
    const FaldDumpRequest dumpReq = TakeDumpRequest(ctx);
    if (!dumpReq.dir.empty()) {
        ClientTokenImpersonateScope imp(dumpReq.token.get(), dumpReq.requireToken);
        if (imp.ok) DumpFields(ctx, r, dumpReq.dir);   // before the commit: the state file is the map the pass read
    }
    if (panel) {                           // PanelDriveState.commit: round 1's INSTANTANEOUS map is the next frame's target
        FaldPassScope ps(FALD_PASS_COMMIT);
        if (plan.seedStates) {             // (k = 0: it replaces the previous frame's — the later frame is the one shown);
            g_context->CopyResource(r->clkStateTex[0], r->driveTex);   // a seeding run takes the panel as settled on this
            g_context->CopyResource(r->clkStateTex[1], r->driveTex);   // frame (both clocks)
        }
        if (plan.commitPrev) g_context->CopyResource(r->clkPrevTex, r->driveTex);
    }

    // pixel pass: inter + fields -> finalRT (fullscreen triangle; g_vs already bound by the caller)
    RunPixel(ctx, r, finalRT, mapSrv(trun.debugFiltMap, 1));
    FaldCoreTimingEnd(&r->coreTiming, g_context, tslot);
    if (!partial && r->convTune.Active()) TuneConvDispatch(r, mapSrv(trun.trueMap, 1), mapSrv(trun.estMap, 1));   // one timed dispatch on full runs
    if (!dumpReq.dir.empty()) {
        ClientTokenImpersonateScope imp(dumpReq.token.get(), dumpReq.requireToken);
        if (imp.ok) DumpOutput(ctx, r, finalRT, dumpReq.dir);
    }

    // The commit's indices and the settle hold (render.cpp asks FaldSettlePending on an acquire timeout and re-runs the
    // layer on its own intermediate): shared/fald_temporal.cpp FaldTemporalEndRun.
    FaldTemporalEndRun(r, trun, newContent);
    // what this run leaves behind for the next one's path decision (shared/fald_change.h)
    r->stateComplete = true;
    r->fieldsStand = true;
    r->lastSettingsKey = settingsKey;
    r->lastFrameKey = frameKey;
    r->lastTrueMap = trun.trueMap; r->lastEstMap = trun.estMap;
}

bool FaldSettlePending(const MonitorContext* ctx) {
    const FaldResources* r = ctx ? ctx->fald : nullptr;
    return r && r->valid && (FaldTemporalSettlePending(r) || r->heldPending);
}

void FaldLayerIdle(MonitorContext* ctx) {
    FaldResources* r = ctx ? ctx->fald : nullptr;
    FaldTemporalIdle(r);
    if (r) {
        r->stateComplete = false; r->fieldsStand = false; r->heldPending = false;   // the previous run's textures stand for no frame the next run will see
        r->lastPassKey = 0;                  // (and its intermediate is no reference for the next run's rects)
    }
}

void FaldLayerMissedFrame(MonitorContext* ctx) {
    FaldResources* r = ctx ? ctx->fald : nullptr;
    if (!r) return;
    r->stateComplete = false;               // the next run is full: its rects miss the frame that went by
    r->lastPassKey = 0;
}

bool QueryCursorRectOnMonitor(int monLeft, int monTop, int monW, int monH, FaldCursorHint& out) {
    out = FaldCursorHint{};
    if (monW <= 0 || monH <= 0) return false;

    // Ensure physical screen pixel coordinates even when called from a non-PerMonitorV2 thread (e.g. tests).
    typedef DPI_AWARENESS_CONTEXT (WINAPI *PFN_SetThreadDpiAwarenessContext)(DPI_AWARENESS_CONTEXT);
    typedef UINT (WINAPI *PFN_GetDpiForSystem)();
    typedef HRESULT (WINAPI *PFN_GetDpiForMonitor)(HMONITOR, int, UINT*, UINT*);
    static PFN_SetThreadDpiAwarenessContext s_setDpi =
        reinterpret_cast<PFN_SetThreadDpiAwarenessContext>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"));
    static PFN_GetDpiForSystem s_getSysDpi =
        reinterpret_cast<PFN_GetDpiForSystem>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem"));
    static PFN_GetDpiForMonitor s_getMonDpi = []() -> PFN_GetDpiForMonitor {
        HMODULE sh = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return sh ? reinterpret_cast<PFN_GetDpiForMonitor>(GetProcAddress(sh, "GetDpiForMonitor")) : nullptr;
    }();
    struct ScopedDpiGuard {
        DPI_AWARENESS_CONTEXT prev = nullptr;
        ScopedDpiGuard() { if (s_setDpi) prev = s_setDpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); }
        ~ScopedDpiGuard() { if (s_setDpi && prev) s_setDpi(prev); }
    } dpiGuard;

    CURSORINFO ci = {};
    ci.cbSize = sizeof(ci);
#ifndef CURSOR_SUPPRESSED
    constexpr DWORD kCursorSuppressed = 0x00000002u;
#else
    constexpr DWORD kCursorSuppressed = CURSOR_SUPPRESSED;
#endif
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || (ci.flags & kCursorSuppressed) != 0)
        return false;

    // Cache cursor metrics by HCURSOR so GetIconInfo does not allocate/delete kernel GDI bitmaps every frame.
    static std::mutex s_cursorCacheMu;
    static HCURSOR s_cachedCursor = nullptr;
    static int s_cachedW = 32, s_cachedH = 32, s_cachedHotX = 0, s_cachedHotY = 0;

    int w = 32, h = 32;
    int hotX = 0, hotY = 0;
    if (ci.hCursor) {
        std::lock_guard<std::mutex> lk(s_cursorCacheMu);
        if (ci.hCursor == s_cachedCursor) {
            w = s_cachedW; h = s_cachedH; hotX = s_cachedHotX; hotY = s_cachedHotY;
        } else {
            ICONINFO ii = {};
            if (GetIconInfo(ci.hCursor, &ii)) {
                hotX = (int)ii.xHotspot;
                hotY = (int)ii.yHotspot;
                BITMAP bm = {};
                if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) > 0) {
                    w = std::abs(bm.bmWidth);
                    h = std::abs(bm.bmHeight);
                } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm) > 0) {
                    w = std::abs(bm.bmWidth);
                    h = std::abs(bm.bmHeight) / 2;   // monochrome cursor packs AND + XOR masks vertically
                }
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
                s_cachedCursor = ci.hCursor;
                s_cachedW = w; s_cachedH = h; s_cachedHotX = hotX; s_cachedHotY = hotY;
            }
        }
    }

    // Scale system-DPI cursor metrics to the target monitor's DPI on mixed-DPI multi-monitor setups.
    const RECT monRc = { monLeft, monTop, monLeft + monW, monTop + monH };
    HMONITOR hMon = MonitorFromRect(&monRc, MONITOR_DEFAULTTONULL);
    if (hMon && s_getMonDpi && s_getSysDpi) {
        UINT monDpiX = 96, monDpiY = 96;
        const UINT sysDpi = s_getSysDpi();
        if (sysDpi > 0 && SUCCEEDED(s_getMonDpi(hMon, 0 /* MDT_EFFECTIVE_DPI */, &monDpiX, &monDpiY)) && monDpiX > 0 && monDpiX != sysDpi) {
            w    = (int)std::lround((double)w    * (double)monDpiX / (double)sysDpi);
            h    = (int)std::lround((double)h    * (double)monDpiY / (double)sysDpi);
            hotX = (int)std::lround((double)hotX * (double)monDpiX / (double)sysDpi);
            hotY = (int)std::lround((double)hotY * (double)monDpiY / (double)sysDpi);
        }
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;

    const int relHotX = (int)ci.ptScreenPos.x - monLeft;
    const int relHotY = (int)ci.ptScreenPos.y - monTop;
    const int l = relHotX - hotX;
    const int t = relHotY - hotY;
    const int r = l + w;
    const int b = t + h;
    if (r <= 0 || b <= 0 || l >= monW || t >= monH) return false;

    out.visibleOnMonitor = true;
    out.left   = l < 0 ? 0 : l;
    out.top    = t < 0 ? 0 : t;
    out.right  = r > monW ? monW : r;
    out.bottom = b > monH ? monH : b;
    out.hotX   = relHotX;
    out.hotY   = relHotY;
    return true;
}
