// DesktopLUT - shared/fald_d3d.h
// The FALD layer's D3D11 boilerplate that BOTH hosts run: the overlay (src/fald.cpp, FaldResources) and the DWM hook
// (dwm_hook/hook_fald.cpp, FaldMonitor). Header-only (inline helpers, like shared/fald_clock_rest.h and
// shared/fald_shader_set.h), so neither project file lists it.
//
// What lives here, one copy for both hosts:
//   - the resource factories (FaldMakeRWTexture ... FaldMakeCurveTexture, FaldMakeConvVariantTables): the descs, formats,
//     bind / misc flags and view descs the two hosts used to spell out twice, word for word;
//   - the constant buffer: FaldCBParams (every input of a FillCB) -> FaldFillCBWords (the 88 words) ->
//     FaldUploadCBIfChanged (the shadow compare + Map(WRITE_DISCARD));
//   - the change-driven path's settings key (FaldComputeSettingsKey, 64-bit FNV-1a);
//   - the adapter key text of the conv auto-tune's cache (FaldAdapterKeyFromAdapter / FaldAdapterKeyFromDevice).
//
// RUNS INSIDE dwm.exe (dwm_hook/CLAUDE.md, AGENTS.md section 7): nothing here throws (the one allocation that can fail,
// FaldConvTableLayout's, is caught), compiles a shader, opens a file or touches the CRT heap on a steady-state present
// (the factories run at a build; FillCB / the upload / the key are stack-only). Every Create* is checked; a factory
// returns false on the first failure and the CALLER releases whatever it made (each host's ReleaseAll / ReleaseMonitor /
// Release* already does, and the hook additionally logs the failing resource). No D3D state is set here except the CB's
// Map / Unmap.
//
// BIT-EXACTNESS: every desc below is the one both hosts created before the extraction; every CB word is the one both
// FillCBs wrote; each host's settings key is the one it hashed (see FaldComputeSettingsKey for why the two keys differ).
#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <new>
#include <string>
#include <vector>

#include "fald_panel.h"      // FaldPanelParams, FALD_CB_BYTES, FaldConvTableLayout
#include "fald_starfield.h"  // FaldStarSpan (CB word 87)
#include "fald_shader.h"     // FALD_ZONE_PART_BYTES
#include "fald_change.h"     // FALD_ARGS_BYTES
#include "fald_temporal.h"   // FaldTemporalSettings

// ---------------------------------------------------------------------------------------------
// Resource factories
// ---------------------------------------------------------------------------------------------
template <typename T> inline void FaldSafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// A w x h texture the passes write (UAV) and read (SRV). Default R32F.
inline bool FaldMakeRWTexture(ID3D11Device* dev, UINT w, UINT h, ID3D11Texture2D** tex, ID3D11UnorderedAccessView** uav,
                              ID3D11ShaderResourceView** srv, DXGI_FORMAT format = DXGI_FORMAT_R32_FLOAT) {
    if (!dev) return false;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = format;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, tex))) return false;
    if (FAILED(dev->CreateUnorderedAccessView(*tex, nullptr, uav))) return false;
    if (FAILED(dev->CreateShaderResourceView(*tex, nullptr, srv))) return false;
    return true;
}

// Slice partials of a zone sweep (fald_shader.h ZonePart): `count` records, FALD_ZONE_PART_BYTES each. With `srv` the
// buffer can also be read as an SRV: the fused star sweep's partials (starPart: u2 of its SLICE variant, t21 of its COMBINE
// variant, whose eight UAV slots are taken), FaldStarPartRecords records.
inline bool FaldMakeZonePartBufferSRV(ID3D11Device* dev, UINT count, ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav,
                                      ID3D11ShaderResourceView** srv) {
    static_assert(FALD_ZONE_PART_BYTES == 32u, "the HLSL's ZonePart is float4 + uint4");
    if (!dev) return false;
    const UINT stride = FALD_ZONE_PART_BYTES;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = count * stride;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | (srv ? D3D11_BIND_SHADER_RESOURCE : 0u);
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = stride;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, buf))) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = count;
    if (FAILED(dev->CreateUnorderedAccessView(*buf, &ud, uav))) return false;
    if (!srv) return true;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = count;
    return SUCCEEDED(dev->CreateShaderResourceView(*buf, &sd, srv));
}
// The statistic pass's and S0's partials (the caller sizes it with FaldZonePartRecords): UAV only.
inline bool FaldMakeZonePartBuffer(ID3D11Device* dev, UINT count, ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav) {
    return FaldMakeZonePartBufferSRV(dev, count, buf, uav, nullptr);
}

// An immutable float buffer with an R32F view (the boost LUT, the conv kernel tables).
inline bool FaldMakeFloatBuffer(ID3D11Device* dev, const float* data, size_t floatCount, ID3D11Buffer** buf,
                                ID3D11ShaderResourceView** srv) {
    if (!dev) return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = (UINT)(floatCount * sizeof(float));
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = data;
    if (FAILED(dev->CreateBuffer(&bd, &init, buf))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = (UINT)floatCount;
    return SUCCEEDED(dev->CreateShaderResourceView(*buf, &sd, srv));
}
inline bool FaldMakeFloatBuffer(ID3D11Device* dev, const std::vector<float>& data, ID3D11Buffer** buf, ID3D11ShaderResourceView** srv) {
    return FaldMakeFloatBuffer(dev, data.data(), data.size(), buf, srv);
}

// The statistic pass's counters (fald_shader.h boostCount) and the change flags: `count` uints, zeroed at creation, UAV
// only. The zeros come from the stack for the sizes the layer uses (2, FALD_CHANGE_FLAGS); a larger count takes a
// nothrow array (no exception, a failed allocation = false).
inline bool FaldMakeCounterBuffer(ID3D11Device* dev, UINT count, ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav) {
    if (!dev) return false;
    uint32_t stackZero[64] = {};
    uint32_t* heapZero = nullptr;
    const uint32_t* zero = stackZero;
    if (count > 64u) {
        heapZero = new (std::nothrow) uint32_t[count]();
        if (!heapZero) return false;
        zero = heapZero;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = count * 4u;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4u;
    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = zero;
    const bool made = SUCCEEDED(dev->CreateBuffer(&bd, &init, buf));
    delete[] heapZero;
    if (!made) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = count;
    return SUCCEEDED(dev->CreateUnorderedAccessView(*buf, &ud, uav));
}

// A typed R32_UINT buffer the GPU writes (RWBuffer<uint>) and reads (Buffer<uint>), zeroed at creation: the fused star
// graph's zone gate (starGate, FaldStarGateWords uints: t20 / the UAV slots of S2, S3 and the decide pass) and its zone
// list (starList, one uint per zone: S3's u1, bound over t38 for round 0's star-list sweep). The zeros: as
// FaldMakeCounterBuffer (a nothrow array at the build, freed before returning).
inline bool FaldMakeTypedUintBuffer(ID3D11Device* dev, UINT count, ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav,
                                    ID3D11ShaderResourceView** srv) {
    if (!dev || count == 0u) return false;
    uint32_t* zero = new (std::nothrow) uint32_t[count]();
    if (!zero) return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = count * 4u;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = zero;
    const bool made = SUCCEEDED(dev->CreateBuffer(&bd, &init, buf));
    delete[] zero;
    if (!made) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.FirstElement = 0;
    ud.Buffer.NumElements = count;
    if (FAILED(dev->CreateUnorderedAccessView(*buf, &ud, uav))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = count;
    return SUCCEEDED(dev->CreateShaderResourceView(*buf, &sd, srv));
}

// The touched-zone list (fald_shader.h zoneList, t38): a dynamic buffer of `count` uints the host maps per run / present.
inline bool FaldMakeZoneList(ID3D11Device* dev, UINT count, ID3D11Buffer** buf, ID3D11ShaderResourceView** srv) {
    if (!dev) return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = count * 4u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, buf))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = count;
    return SUCCEEDED(dev->CreateShaderResourceView(*buf, &sd, srv));
}

// The decide pass's indirect arguments (fald_change.h FALD_ARGS_*): a raw buffer the GPU writes and DispatchIndirect /
// DrawInstancedIndirect read, zeroed at creation.
inline bool FaldMakeArgsBuffer(ID3D11Device* dev, ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav) {
    static_assert(FALD_ARGS_BYTES % 4u == 0u, "the arguments are uints");
    if (!dev) return false;
    const uint32_t zero[FALD_ARGS_BYTES / 4u] = {};
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = FALD_ARGS_BYTES;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = zero;
    if (FAILED(dev->CreateBuffer(&bd, &init, buf))) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = FALD_ARGS_BYTES / 4u;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    return SUCCEEDED(dev->CreateUnorderedAccessView(*buf, &ud, uav));
}

// A float4 view of a float buffer whose size is a multiple of 4 floats (the conv pass's kernel reads, t36 / t37).
inline bool FaldMakeFloat4View(ID3D11Device* dev, ID3D11Buffer* buf, size_t floats, ID3D11ShaderResourceView** srv) {
    if (!dev || !buf) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = (UINT)(floats / 4);
    return SUCCEEDED(dev->CreateShaderResourceView(buf, &sd, srv));
}

// The panel file's drive curve (t1): curveN x 1, R32F, immutable.
inline bool FaldMakeCurveTexture(ID3D11Device* dev, const float* curve, uint32_t curveN, ID3D11Texture2D** tex,
                                 ID3D11ShaderResourceView** srv) {
    if (!dev) return false;
    D3D11_TEXTURE2D_DESC c = {};
    c.Width = curveN; c.Height = 1; c.MipLevels = 1; c.ArraySize = 1; c.Format = DXGI_FORMAT_R32_FLOAT;
    c.SampleDesc.Count = 1; c.Usage = D3D11_USAGE_IMMUTABLE; c.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = curve; init.SysMemPitch = curveN * sizeof(float);
    if (FAILED(dev->CreateTexture2D(&c, &init, tex))) return false;
    return SUCCEEDED(dev->CreateShaderResourceView(*tex, nullptr, srv));
}

// One conv variant's kernel tables (shared/fald_panel.h FaldConvTableLayout at S sub-offsets per thread): per table the
// R32F buffer + view and the float4 view of the same buffer. The layout's allocation is the one that can fail: caught
// here (nothing escapes into DWM). false = something was not made; the caller releases the six slots (both hosts did).
inline bool FaldMakeConvVariantTables(ID3D11Device* dev, const FaldPanelParams& p, unsigned int S,
                                      ID3D11Buffer** kTrueBuf, ID3D11ShaderResourceView** kTrueSRV, ID3D11ShaderResourceView** kTrue4SRV,
                                      ID3D11Buffer** kEstBuf, ID3D11ShaderResourceView** kEstSRV, ID3D11ShaderResourceView** kEst4SRV) {
    try {
        const std::vector<float> kT = FaldConvTableLayout(p.kTrue, p.sub, 2 * p.reachTrueC + 1, 2 * p.reachTrueR + 1, S);
        const std::vector<float> kE = FaldConvTableLayout(p.kEst, p.sub, 2 * p.reachEstC + 1, 2 * p.reachEstR + 1, S);
        return FaldMakeFloatBuffer(dev, kT, kTrueBuf, kTrueSRV) && FaldMakeFloat4View(dev, *kTrueBuf, kT.size(), kTrue4SRV) &&
               FaldMakeFloatBuffer(dev, kE, kEstBuf, kEstSRV) && FaldMakeFloat4View(dev, *kEstBuf, kE.size(), kEst4SRV);
    } catch (...) {
        return false;   // bad_alloc laying the tables out: the variant is unavailable
    }
}

// ---------------------------------------------------------------------------------------------
// The conv auto-tune's adapter key (shared/fald_conv_tune.h): "description|vendor:device|UMD a.b.c.d". The text is the
// cache file's key (DesktopLUT_fald_conv_tune.txt): it must stay EXACTLY this format, or every cached record stops
// matching. Both FaldConvTuneDeviceKey (shared/fald_conv_tune.cpp) and the host's HookConvAdapterKeyAt
// (src/dwm_inject.cpp) call this single derivation. Build-time only (std::string).
// ---------------------------------------------------------------------------------------------
inline std::string FaldAdapterKeyFromAdapter(IDXGIAdapter* ad) {
    char name[160] = {};
    unsigned int vendor = 0, device = 0;
    unsigned long long umd = 0;
    if (ad) {
        DXGI_ADAPTER_DESC d = {};
        if (SUCCEEDED(ad->GetDesc(&d))) {
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, (int)sizeof(name) - 1, nullptr, nullptr);
            vendor = d.VendorId; device = d.DeviceId;
        }
        LARGE_INTEGER v = {};
        if (SUCCEEDED(ad->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v))) umd = (unsigned long long)v.QuadPart;
    }
    for (char* c = name; *c; c++) if (*c == '|' || *c == '\t' || *c == '\n' || *c == '\r') *c = ' ';
    char buf[320];
    snprintf(buf, sizeof(buf), "%s|%04x:%04x|%u.%u.%u.%u", name[0] ? name : "unknown adapter", vendor, device,
             (unsigned int)(umd >> 48), (unsigned int)((umd >> 32) & 0xFFFF), (unsigned int)((umd >> 16) & 0xFFFF), (unsigned int)(umd & 0xFFFF));
    return buf;
}
inline std::string FaldAdapterKeyFromDevice(ID3D11Device* dev) {
    if (!dev) return "no device";
    IDXGIAdapter* ad = nullptr;
    IDXGIDevice* dx = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dx)) && dx) {
        if (FAILED(dx->GetAdapter(&ad))) ad = nullptr;
        dx->Release();
    }
    const std::string key = FaldAdapterKeyFromAdapter(ad);   // (no adapter: the "unknown adapter" text, as before)
    if (ad) ad->Release();
    return key;
}

// ---------------------------------------------------------------------------------------------
// The constant buffer (fald_shader.h FaldCB, FALD_CB_BYTES = 88 words)
// ---------------------------------------------------------------------------------------------
// The starfield balancing's clamped settings (CB words 52-65; word 87 = FaldStarSpan(areaHi) is derived here, never passed).
// The overlay fills it from FaldResources::star, the hook from its sanitised DwmHookFaldTuning: the same values reach the CB
// in both.
struct FaldCBStar {
    float even = 0.0f, targetGain = 0.0f, capNits = 0.0f;
    float strength = 0.0f, areaLo = 0.0f, areaHi = 0.0f, peakHi = 0.0f;
    float nbLo = 0.0f, nbHi = 0.0f; uint32_t reach = 0, evenReach = 0;
    float targetSigma = 0.0f, keepNits = 0.0f;
};

// Every input of one FillCB. Per-call: roundIdx, blurDir, boostOn (false = the flat-lattice normalisation pass: a
// boost-free conv whatever the file says), view (>= 0 replaces the debug view, word 24: the exempt draws write 0).
struct FaldCBParams {
    const FaldPanelParams* params = nullptr;   // required
    uint32_t width = 0, height = 0;            // the frame (words 0 / 1)
    uint32_t roundIdx = 0;                     // word 7
    uint32_t blurDir = 0;                      // word 27
    bool boostOn = true;                       // word 34 = boostN only while on and the file has a boost
    int view = -1;                             // word 24: < 0 = debugMode
    uint32_t debugMode = 0;
    uint32_t pedMode = 0;                      // 1 = the file's leak colour (word 39 only when the file has one)
    bool starOn = false;                       // word 35
    FaldCBStar star;                           // words 52-65 (written whether the starfield runs or not)
    uint32_t clkRunSeq = 0, clkRestFlags = 0;  // words 44 / 45 (passes 1c-0 / 1c)
    float clkW[2] = { 0.0f, 0.0f };            // words 66 / 67
    float clkFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };   // words 68-71
    uint32_t runMode = 0;                      // word 79 (fald_change.h FaldRunModeWord)
    // words 85 / 86, written only while starOn: the starfield's graph (0 = S0 + round 0's whole sweep, 1 = the fused graph,
    // 2 = the fused graph on a HELD run) and the run's number for the zone stamps (+ 1 per run; fald_change.h)
    uint32_t starFuse = 0, starRunSeq = 0;
};

static_assert(FALD_CB_BYTES / 4u >= 88u, "FaldFillCBWords writes words 0..87");
// The 88 words of the CB, every other word zero. ONE packer for both hosts: the overlay and the hook produce the same
// bytes for the same inputs (tests/test_fald_live.cpp "FALD CB words*"; the FLD5 hook == overlay parity gates).
inline void FaldFillCBWords(const FaldCBParams& in, uint32_t out[FALD_CB_BYTES / 4u]) {
    const FaldPanelParams& p = *in.params;
    memset(out, 0, FALD_CB_BYTES);
    uint32_t* u = out; float* f = (float*)out;
    u[0] = in.width; u[1] = in.height; u[2] = p.cols; u[3] = p.rows;
    u[4] = p.sub; u[5] = p.cellW; u[6] = p.cellH; u[7] = in.roundIdx;
    u[8] = p.reachTrueC; u[9] = p.reachTrueR; u[10] = p.reachEstC; u[11] = p.reachEstR;
    u[12] = p.curveN; f[13] = p.white; f[14] = p.tmin; f[15] = p.area0;
    f[16] = p.w[0]; f[17] = p.w[1]; f[18] = p.w[2]; f[19] = p.gainMin;
    f[20] = p.gainMax; f[21] = p.driveFloor; f[22] = p.curveLogMin; f[23] = p.curveLogMax;
    u[24] = in.view < 0 ? in.debugMode : (uint32_t)in.view; u[25] = p.originX; u[26] = p.originY; u[27] = in.blurDir;
    f[28] = p.fadeLo; f[29] = p.fadeHi; f[30] = p.gainSmoothCells * (float)p.sub;   // sigma in fine samples
    u[31] = p.transfer;                                                             // 0 = PQ (HDR), 1 = gamma (ACM SDR)
    f[32] = p.lumFadeLo; f[33] = p.lumFadeHi;                                       // pixel-luminance fade (nits)
    u[34] = (in.boostOn && p.hasBoost) ? p.boostN : 0u;                             // black-frame LED boost steps (0 = no term)
    u[35] = in.starOn ? 1u : 0u;                                                    // starfield balancing (fields in t15 / t18)
    // the panel file's leak colour (tmin * m_c; = tmin for FLD1) is always in the CB so the debug views can show the
    // toggle's influence; pedMode selects it in Correct() (1 only when the file has a colour, else it is a no-op)
    const bool perChannel = (in.pedMode == 1) && p.hasPedColour;
    f[36] = p.tmin * p.pedRGB[0]; f[37] = p.tmin * p.pedRGB[1]; f[38] = p.tmin * p.pedRGB[2];
    u[39] = perChannel ? 1u : 0u;
    // colour-part strength + its own pixel-luminance fade (-1 = follow lumFade): words 40-42
    f[40] = p.chromaGain;
    f[41] = (p.chromaLo < 0.0f) ? p.lumFadeLo : p.chromaLo;
    f[42] = (p.chromaHi < 0.0f) ? p.lumFadeHi : p.chromaHi;
    f[43] = p.sdrGamma;                                                             // panel EOTF exponent (transfer 1)
    u[44] = in.clkRunSeq; u[45] = in.clkRestFlags;                                  // the panel clock's run number and rest flags
    u[46] = 0u; u[47] = 0u;                                                         // (passes 1c-0 / 1c only); 46 / 47 retired
    // black-frame LED boost: the zone activation rule (words 48-51; read only when word 34 != 0)
    f[48] = p.boostLitNits; f[49] = p.boostLitFrac; f[50] = p.boostDimNits; f[51] = p.boostDimFrac;
    // starfield balancing (words 52-65; read only when word 35 != 0, written either way so the two hosts' CBs match)
    const FaldCBStar& sc = in.star;
    f[52] = sc.even; f[53] = 0.0f; f[54] = sc.targetGain; f[55] = sc.capNits;
    f[56] = sc.strength; f[57] = sc.areaLo; f[58] = sc.areaHi; f[59] = sc.peakHi;
    f[60] = sc.nbLo; f[61] = sc.nbHi; u[62] = sc.reach; u[63] = sc.evenReach;
    f[64] = sc.targetSigma; f[65] = sc.keepNits;                                    // words 64-65
    // panel clock (temporal mode 3; read by pass 1c only): the clocks' weights, then per clock the blends (words 66-71)
    f[66] = in.clkW[0]; f[67] = in.clkW[1];
    f[68] = in.clkFactor[0]; f[69] = in.clkFactor[1]; f[70] = in.clkFactor[2]; f[71] = in.clkFactor[3];
    // black-frame LED boost: the zone rule (words 72-74; read only when word 34 != 0)
    u[72] = p.boostRule; f[73] = p.boostMeanGamma; f[74] = p.boostMeanThresh;
    u[75] = 0u;                                                                     // retired (the flank fade's flags)
    // the zone lattice's extent (words 76/77; cols * cellW / rows * cellH for an integer pitch): the zones' own spans
    // (docs/fald-fractional-pitch.md); word 79: the run's path (fald_change.h FaldRunModeWord)
    u[76] = p.latW; u[77] = p.latH; u[78] = 0u; u[79] = in.runMode;
    // the zone statistic (words 80-84; FLD5 = P10 ctxpow, every older file = the area law — ctxM0/ctxGLit/ctxFloor unread;
    // ctxEps is also read by starfield S0/S0F's blended background on every file, defaulting to 0.05)
    u[80] = p.statKind; f[81] = p.ctxM0; f[82] = p.ctxGLit; f[83] = p.ctxFloor;
    f[84] = p.ctxEps;
    // the fused star graph (words 85 / 86: fald_shader.h starFuse, starRunSeq) and the star passes' length scale in px
    // (word 87: starSpan, from the areaHi in effect); all three 0 with the starfield off
    u[85] = in.starOn ? in.starFuse : 0u; u[86] = in.starOn ? in.starRunSeq : 0u;
    u[87] = in.starOn ? FaldStarSpan(sc.areaHi) : 0u;
}

// Write `words` into `cb` unless the buffer already holds them (shadow: what the last successful upload wrote). An
// identical CB — most FillCBs of a run repeat the one before — costs no Map; the GPU reads the same bytes either way. A
// failed Map invalidates the shadow (the next call writes whatever it holds). cb == null: nothing (a build that failed).
inline void FaldUploadCBIfChanged(ID3D11DeviceContext* ctx, ID3D11Buffer* cb, const uint32_t words[FALD_CB_BYTES / 4u],
                                  uint32_t shadow[FALD_CB_BYTES / 4u], bool& shadowValid) {
    if (!cb || !ctx) return;
    if (shadowValid && memcmp(shadow, words, FALD_CB_BYTES) == 0) return;
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) { shadowValid = false; return; }
    memcpy(map.pData, words, FALD_CB_BYTES);
    ctx->Unmap(cb, 0);
    memcpy(shadow, words, FALD_CB_BYTES);
    shadowValid = true;
}

// ---------------------------------------------------------------------------------------------
// The change-driven path's settings key (fald_change.h settingsSame)
// ---------------------------------------------------------------------------------------------
// The settings a run's textures depend on besides the panel file and the frame: a different key means the previous
// run's textures do not stand for this run. 64-bit FNV-1a over, in this order:
//   the words  debugMode, pedMode, starOn, gainFused, convVariant, core2Mode (core2On ? core2Flags : 0)
//              [, panelGen  — only when hasPanelGen],
//   the star block (starBytes bytes at `star`; none when null),
//   the temporal settings (FaldTemporalSettings, 12 bytes, no padding)
//   [, one word FALD_SETTINGS_KEY_FUSED — only while the starfield runs the fused graph (starFuse): switching graphs forces
//   a full run, which is what makes the zone gate and the standing textures belong to one graph].
// The key is compared only with the same host's previous key, never across hosts. The two hosts feed it differently,
// and each keeps exactly the key it hashed before the extraction (a different key set would change which runs take the
// full path):
//   - overlay: no panel generation (a panel-file change rebuilds and zeroes the key); the star block = FaldResources::star
//     (52 bytes) ALWAYS;
//   - hook: the live panel generation of the monitor's mode (DwmHookFaldTuning::panelGen); the star block = the 11 floats
//     + 2 uints of FaldSettingsKeyStarHook ONLY while the starfield runs.
struct FaldSettingsKeyIn {
    uint32_t debugMode = 0, pedMode = 0, starOn = 0, gainFused = 0, convVariant = 0, core2Mode = 0;
    bool hasPanelGen = false; uint32_t panelGen = 0;
    const void* star = nullptr; size_t starBytes = 0;
    const FaldTemporalSettings* temporal = nullptr;   // required
    bool starFuse = false;                            // the fused star graph runs (false = exactly the key without it)
};
static const uint32_t FALD_SETTINGS_KEY_FUSED = 0x46555345u;
// The hook's star block, in the order it always hashed (two mixes of 44 + 8 bytes = one mix of these 52).
struct FaldSettingsKeyStarHook {
    float f[11];   // even, targetGain, targetSigma, keepNits, capNits, strength, areaLo, areaHi, peakHi, nbLo, nbHi
    uint32_t u[2]; // reach, evenReach
};
static_assert(sizeof(FaldSettingsKeyStarHook) == 52, "the hook's star block is 52 bytes, no padding");
static_assert(sizeof(FaldTemporalSettings) == 12, "the temporal settings are hashed as raw bytes: no padding");

inline void FaldFnv1aMix(unsigned long long& h, const void* p, size_t n) {
    const unsigned char* b = (const unsigned char*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
}
inline unsigned long long FaldComputeSettingsKey(const FaldSettingsKeyIn& in) {
    unsigned long long h = 1469598103934665603ull;
    const uint32_t words[7] = { in.debugMode, in.pedMode, in.starOn, in.gainFused, in.convVariant, in.core2Mode, in.panelGen };
    FaldFnv1aMix(h, words, (in.hasPanelGen ? 7u : 6u) * sizeof(uint32_t));
    if (in.star && in.starBytes) FaldFnv1aMix(h, in.star, in.starBytes);
    if (in.temporal) FaldFnv1aMix(h, in.temporal, sizeof(*in.temporal));
    if (in.starFuse) FaldFnv1aMix(h, &FALD_SETTINGS_KEY_FUSED, sizeof(FALD_SETTINGS_KEY_FUSED));
    return h;
}
