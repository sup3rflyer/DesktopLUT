// DesktopLUT - test_dwm_hook_cp5.cpp
// Checkpoint 5 verification tests:
//   - Tetrahedral 33^3 -> 17^3 resampler accuracy (R-fastest and B-fastest) + NaN rejection
//   - AMD ADLX hardware 3D LUT sink end-to-end synthetic C-ABI vtable tests (Probe, ABI major check,
//     GetUser3DLUTIndex permutation, SDR/HDR upload 0..65535, ClearUser3DLUT, refcount balance)
//   - Intel IGCL hardware 3D LUT sink end-to-end synthetic C-ABI tests (2-phase capability probe,
//     B-fastest double sample layout, non-persistent SET_CUSTOM, RESTORE_DEFAULT, ctlClose)
//   - CAT16 circadian warmth matrix accuracy & peak-clipping prevention
//   - Real WARP D3D11 rendering tests of all 3 in-DWM display modules (CAT16 warmth, Heatmap/Gamut/Zebra
//     analysis overlays, dirty-rect-safe FP16 debanding with 4px halo and edge preservation)
//   - Mixed-Hz / HAGS / Compositor Clock diagnostic advisor
#include <windows.h>
#include <d3d11.h>
#include <DirectXPackedVector.h>
#include "doctest.h"
#include "../shared/cat16_warmth.h"
#include "../shared/dwm_hook_config.h"
#include "../dwm_hook/hook_render.h"
#include "hw_lut_sink.h"
#include "hw_lut_adlx.h"
#include "hw_lut_igcl.h"
#include "dwm_diagnostics.h"
#include "dwm_inject.h"
#include "globals.h"
#include "processing.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

extern bool isWindows11_25h2;
LocalTonemapParams* FindTonemapForMonitor(int left, int top);

namespace {

bool ReadPixelFP16_CP5(ID3D11Device* dev, ID3D11DeviceContext* dc, ID3D11Texture2D* tex,
                       UINT px, UINT py, float out[4]) {
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    if (px >= d.Width || py >= d.Height) return false;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg))) return false;
    dc->CopyResource(stg, tex);
    D3D11_MAPPED_SUBRESOURCE m = {};
    bool ok = false;
    if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
        const auto* row = reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(m.pData) + py * m.RowPitch);
        for (int c = 0; c < 4; c++) out[c] = DirectX::PackedVector::XMConvertHalfToFloat(row[px * 4u + c]);
        dc->Unmap(stg, 0);
        ok = true;
    }
    stg->Release();
    return ok;
}

bool ReadPixelBGRA8_CP5(ID3D11Device* dev, ID3D11DeviceContext* dc, ID3D11Texture2D* tex,
                        UINT px, UINT py, uint8_t out[4]) {
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    if (px >= d.Width || py >= d.Height) return false;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg))) return false;
    dc->CopyResource(stg, tex);
    D3D11_MAPPED_SUBRESOURCE m = {};
    bool ok = false;
    if (SUCCEEDED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
        const auto* row = reinterpret_cast<const uint8_t*>(m.pData) + py * m.RowPitch;
        // BGRA8 -> return RGBA byte order for convenience
        out[0] = row[px * 4u + 2u];
        out[1] = row[px * 4u + 1u];
        out[2] = row[px * 4u + 0u];
        out[3] = row[px * 4u + 3u];
        dc->Unmap(stg, 0);
        ok = true;
    }
    stg->Release();
    return ok;
}

// ===========================================================================
// Synthetic AMD ADLX C-ABI mock harness (exercises real src/hw_lut_adlx.cpp!)
// ===========================================================================
struct MockAdlxState {
    uint64_t reportedVersion = (1ull << 48) | (4ull << 32);
    dlut_adlx::AdlxResult initReturn = dlut_adlx::ADLX_OK;
    int initCalls = 0;
    int termCalls = 0;
    int refBalance = 0;
    bool supports3DLut = true;
    bool failGetIndex = false;
    bool duplicateIndex = false;
    bool sdrSetCalled = false;
    bool hdrSetCalled = false;
    bool clearCalled = false;
    dlut_adlx::Adlx3DLutTransferFunction lastTf = dlut_adlx::TF_SRGB;
    dlut_adlx::Adlx3DLutColorSpace lastCs = dlut_adlx::CS_SRGB;
    int32_t lastPoints = 0;
    dlut_adlx::Adlx3DLutData lastData = {};

    static inline MockAdlxState* g = nullptr;

    static dlut_adlx::AdlxResult __cdecl QueryFullVer(uint64_t* v) { *v = g->reportedVersion; return dlut_adlx::ADLX_OK; }
    static dlut_adlx::AdlxResult __cdecl QueryVer(const char** s) { *s = "1.4"; return dlut_adlx::ADLX_OK; }
    static dlut_adlx::AdlxResult __cdecl Terminate() { g->termCalls++; return dlut_adlx::ADLX_OK; }

    static long __stdcall ObjAcquire(void*) { g->refBalance++; return 1; }
    static long __stdcall ObjRelease(void*) { g->refBalance--; return 0; }
    static dlut_adlx::AdlxResult __stdcall ObjQI(void*, const wchar_t*, void**) { return dlut_adlx::ADLX_NOT_SUPPORTED; }

    static dlut_adlx::AdlxResult __stdcall LutSupported(dlut_adlx::IAdlxDisplay3DLut*, uint8_t* sup) {
        *sup = g->supports3DLut ? 1u : 0u; return dlut_adlx::ADLX_OK;
    }
    static dlut_adlx::AdlxResult __stdcall LutClear(dlut_adlx::IAdlxDisplay3DLut*) {
        g->clearCalled = true; return dlut_adlx::ADLX_OK;
    }
    static dlut_adlx::AdlxResult __stdcall LutSetSdr(dlut_adlx::IAdlxDisplay3DLut*,
        dlut_adlx::Adlx3DLutTransferFunction tf, dlut_adlx::Adlx3DLutColorSpace cs,
        int32_t pts, const dlut_adlx::Adlx3DLutData* d) {
        g->sdrSetCalled = true; g->lastTf = tf; g->lastCs = cs; g->lastPoints = pts;
        if (d) g->lastData = *d;
        return dlut_adlx::ADLX_OK;
    }
    static dlut_adlx::AdlxResult __stdcall LutSetHdr(dlut_adlx::IAdlxDisplay3DLut*,
        dlut_adlx::Adlx3DLutTransferFunction tf, dlut_adlx::Adlx3DLutColorSpace cs,
        int32_t pts, const dlut_adlx::Adlx3DLutData* d) {
        g->hdrSetCalled = true; g->lastTf = tf; g->lastCs = cs; g->lastPoints = pts;
        if (d) g->lastData = *d;
        return dlut_adlx::ADLX_OK;
    }
    // Non-trivial permutation (G outer, B middle, R inner) to prove hw_lut_adlx honors GetUser3DLUTIndex!
    static dlut_adlx::AdlxResult __stdcall LutGetIndex(dlut_adlx::IAdlxDisplay3DLut*,
        int32_t lutSize, const dlut_adlx::AdlxUint16Rgb* coord, int32_t* outIdx) {
        if (g->failGetIndex && coord->red == 5 && coord->green == 5 && coord->blue == 5)
            return dlut_adlx::ADLX_FAIL;
        if (g->duplicateIndex) {
            *outIdx = 0;
            return dlut_adlx::ADLX_OK;
        }
        *outIdx = ((int32_t)coord->green * lutSize + (int32_t)coord->blue) * lutSize + (int32_t)coord->red;
        return dlut_adlx::ADLX_OK;
    }

    static dlut_adlx::AdlxResult __stdcall DispName(dlut_adlx::IAdlxDisplay*, const char** n) {
        *n = "Mock Radeon OLED"; return dlut_adlx::ADLX_OK;
    }
    static dlut_adlx::AdlxResult __stdcall DispUid(dlut_adlx::IAdlxDisplay*, size_t* uid) {
        *uid = 0x12345u; return dlut_adlx::ADLX_OK;
    }

    static uint32_t __stdcall ListBegin(dlut_adlx::IAdlxDisplayList*) { return 0u; }
    static uint32_t __stdcall ListEnd(dlut_adlx::IAdlxDisplayList*) { return 1u; }
    static dlut_adlx::AdlxResult __stdcall ListAt(dlut_adlx::IAdlxDisplayList*, uint32_t loc, dlut_adlx::IAdlxDisplay** out) {
        if (loc != 0u) return dlut_adlx::ADLX_INVALID_ARGS;
        g->refBalance++;
        *out = &g->dispObj;
        return dlut_adlx::ADLX_OK;
    }

    static dlut_adlx::AdlxResult __stdcall SvcGetDisplays(dlut_adlx::IAdlxDisplayServices*, dlut_adlx::IAdlxDisplayList** out) {
        g->refBalance++;
        *out = &g->listObj;
        return dlut_adlx::ADLX_OK;
    }
    static dlut_adlx::AdlxResult __stdcall SvcGet3DLut(dlut_adlx::IAdlxDisplayServices*, dlut_adlx::IAdlxDisplay*, dlut_adlx::IAdlxDisplay3DLut** out) {
        g->refBalance++;
        *out = &g->lutObj;
        return dlut_adlx::ADLX_OK;
    }
    static dlut_adlx::AdlxResult __stdcall SysGetDispSvc(dlut_adlx::IAdlxSystem*, dlut_adlx::IAdlxDisplayServices** out) {
        g->refBalance++;
        *out = &g->svcObj;
        return dlut_adlx::ADLX_OK;
    }
    static dlut_adlx::AdlxResult __cdecl Initialize(uint64_t, dlut_adlx::IAdlxSystem** ppSys) {
        g->initCalls++;
        *ppSys = &g->sysObj;
        return g->initReturn;
    }

    dlut_adlx::IAdlxSystemVtbl sysVtbl{};
    dlut_adlx::IAdlxDisplayServicesVtbl svcVtbl{};
    dlut_adlx::IAdlxDisplayListVtbl listVtbl{};
    dlut_adlx::IAdlxDisplayVtbl dispVtbl{};
    dlut_adlx::IAdlxDisplay3DLutVtbl lutVtbl{};
    dlut_adlx::IAdlxSystem sysObj{};
    dlut_adlx::IAdlxDisplayServices svcObj{};
    dlut_adlx::IAdlxDisplayList listObj{};
    dlut_adlx::IAdlxDisplay dispObj{};
    dlut_adlx::IAdlxDisplay3DLut lutObj{};

    MockAdlxState() {
        sysVtbl.GetDisplaysServices = &SysGetDispSvc;
        svcVtbl.Acquire = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplayServices*)>(&ObjAcquire);
        svcVtbl.Release = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplayServices*)>(&ObjRelease);
        svcVtbl.GetDisplays = &SvcGetDisplays;
        svcVtbl.Get3DLUT = &SvcGet3DLut;

        listVtbl.Acquire = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplayList*)>(&ObjAcquire);
        listVtbl.Release = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplayList*)>(&ObjRelease);
        listVtbl.Begin = &ListBegin;
        listVtbl.End = &ListEnd;
        listVtbl.At_DisplayList = &ListAt;

        dispVtbl.Acquire = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplay*)>(&ObjAcquire);
        dispVtbl.Release = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplay*)>(&ObjRelease);
        dispVtbl.Name = &DispName;
        dispVtbl.UniqueId = &DispUid;

        lutVtbl.Acquire = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplay3DLut*)>(&ObjAcquire);
        lutVtbl.Release = reinterpret_cast<long(__stdcall*)(dlut_adlx::IAdlxDisplay3DLut*)>(&ObjRelease);
        lutVtbl.IsSupportedUser3DLUT = &LutSupported;
        lutVtbl.ClearUser3DLUT = &LutClear;
        lutVtbl.SetSDRUser3DLUT = &LutSetSdr;
        lutVtbl.SetHDRUser3DLUT = &LutSetHdr;
        lutVtbl.GetUser3DLUTIndex = &LutGetIndex;

        sysObj.pVtbl = &sysVtbl;
        svcObj.pVtbl = &svcVtbl;
        listObj.pVtbl = &listVtbl;
        dispObj.pVtbl = &dispVtbl;
        lutObj.pVtbl = &lutVtbl;
    }

    dlut_adlx::AdlxRuntimeOps Ops() const {
        return { &QueryFullVer, &QueryVer, &Initialize, &Terminate };
    }
};

// ===========================================================================
// Synthetic Intel IGCL C-ABI mock harness (exercises real src/hw_lut_igcl.cpp!)
// ===========================================================================
struct MockIgclState {
    uint32_t reportedVersion = dlut_igcl::CtlMakeVersion(1u, 1u);
    bool expose3DLut = true;
    dlut_igcl::CtlResult setReturn = dlut_igcl::CTL_RESULT_SUCCESS;
    int initCalls = 0;
    int closeCalls = 0;
    int pixTxSetCalls = 0;
    bool setCustomCalled = false;
    bool restoreCalled = false;
    uint32_t lastFlags = 0xFFFFFFFFu;
    uint32_t lastBlockId = 0;
    uint32_t lastNumSamples = 0;
    uint32_t lastRestoreThreeDLutSize = 0;
    std::vector<dlut_igcl::CtlPixTx3DLutSample> uploaded;

    static inline MockIgclState* g = nullptr;

    static dlut_igcl::CtlResult __cdecl Init(dlut_igcl::CtlInitArgs* args, dlut_igcl::CtlApiHandle* out) {
        if (!args || args->Size != sizeof(dlut_igcl::CtlInitArgs)) return dlut_igcl::CTL_RESULT_ERROR_INVALID_ARGUMENT;
        args->SupportedVersion = g->reportedVersion;
        g->initCalls++;
        *out = reinterpret_cast<dlut_igcl::CtlApiHandle>(0x101u);
        return dlut_igcl::CTL_RESULT_SUCCESS;
    }
    static dlut_igcl::CtlResult __cdecl Close(dlut_igcl::CtlApiHandle) {
        g->closeCalls++;
        return dlut_igcl::CTL_RESULT_SUCCESS;
    }
    static dlut_igcl::CtlResult __cdecl EnumDev(dlut_igcl::CtlApiHandle, uint32_t* cnt, dlut_igcl::CtlDeviceAdapterHandle* out) {
        if (!out) { *cnt = 1u; return dlut_igcl::CTL_RESULT_SUCCESS; }
        if (*cnt >= 1u) out[0] = reinterpret_cast<dlut_igcl::CtlDeviceAdapterHandle>(0x202u);
        *cnt = 1u;
        return dlut_igcl::CTL_RESULT_SUCCESS;
    }
    static dlut_igcl::CtlResult __cdecl EnumOut(dlut_igcl::CtlDeviceAdapterHandle, uint32_t* cnt, dlut_igcl::CtlDisplayOutputHandle* out) {
        if (!out) { *cnt = 1u; return dlut_igcl::CTL_RESULT_SUCCESS; }
        if (*cnt >= 1u) out[0] = reinterpret_cast<dlut_igcl::CtlDisplayOutputHandle>(0x303u);
        *cnt = 1u;
        return dlut_igcl::CTL_RESULT_SUCCESS;
    }
    static dlut_igcl::CtlResult __cdecl PixTxGet(dlut_igcl::CtlDisplayOutputHandle, dlut_igcl::CtlPixTxPipeGetConfig* cfg) {
        if (!cfg || cfg->Size != sizeof(dlut_igcl::CtlPixTxPipeGetConfig)) return dlut_igcl::CTL_RESULT_ERROR_INVALID_ARGUMENT;
        cfg->NumBlocks = g->expose3DLut ? 2u : 1u;
        if (cfg->pBlockConfigs) {
            cfg->pBlockConfigs[0].BlockId = 10u;
            cfg->pBlockConfigs[0].BlockType = dlut_igcl::CTL_PIXTX_BLOCK_TYPE_1D_LUT;
            if (g->expose3DLut) {
                cfg->pBlockConfigs[1].BlockId = 42u;
                cfg->pBlockConfigs[1].BlockType = dlut_igcl::CTL_PIXTX_BLOCK_TYPE_3D_LUT;
                cfg->pBlockConfigs[1].Config.ThreeDLutConfig.NumSamplesPerChannel = 17u;
            }
        }
        return dlut_igcl::CTL_RESULT_SUCCESS;
    }
    static dlut_igcl::CtlResult __cdecl PixTxSet(dlut_igcl::CtlDisplayOutputHandle, dlut_igcl::CtlPixTxPipeSetConfig* cfg) {
        if (!cfg || cfg->Size != sizeof(dlut_igcl::CtlPixTxPipeSetConfig)) return dlut_igcl::CTL_RESULT_ERROR_INVALID_ARGUMENT;
        g->pixTxSetCalls++;
        g->lastFlags = cfg->Flags;
        if (g->setReturn != dlut_igcl::CTL_RESULT_SUCCESS) return g->setReturn;
        if (cfg->OperationType == dlut_igcl::CTL_PIXTX_CONFIG_OPERATION_TYPE_SET_CUSTOM) {
            if (cfg->NumBlocks != 1u || !cfg->pBlockConfigs) return dlut_igcl::CTL_RESULT_ERROR_INVALID_ARGUMENT;
            const auto& blk = cfg->pBlockConfigs[0];
            g->lastBlockId = blk.BlockId;
            g->lastNumSamples = blk.Config.ThreeDLutConfig.NumSamplesPerChannel;
            const size_t n = (size_t)g->lastNumSamples * g->lastNumSamples * g->lastNumSamples;
            g->uploaded.assign(blk.Config.ThreeDLutConfig.pSampleValues, blk.Config.ThreeDLutConfig.pSampleValues + n);
            g->setCustomCalled = true;
        } else if (cfg->OperationType == dlut_igcl::CTL_PIXTX_CONFIG_OPERATION_TYPE_RESTORE_DEFAULT) {
            if (cfg->NumBlocks == 1u && cfg->pBlockConfigs) {
                g->lastBlockId = cfg->pBlockConfigs[0].BlockId;
                g->lastRestoreThreeDLutSize = cfg->pBlockConfigs[0].Config.ThreeDLutConfig.Size;
            }
            g->restoreCalled = true;
        }
        return dlut_igcl::CTL_RESULT_SUCCESS;
    }

    dlut_igcl::IgclRuntimeOps Ops() const {
        return { &Init, &Close, &EnumDev, &EnumOut, &PixTxGet, &PixTxSet };
    }
};

}  // namespace

TEST_CASE("CP5: Tetrahedral 33^3 -> 17^3 resampler accuracy and NaN rejection") {
    const auto swap33 = GenerateSwapRG3DLutRgba(33);
    std::vector<float> rFast17, bFast17;
    REQUIRE(Resample3DLutTetrahedral(swap33, 33, 17, false, rFast17));
    REQUIRE(Resample3DLutTetrahedral(swap33, 33, 17, true, bFast17));
    REQUIRE(rFast17.size() == 17u * 17u * 17u * 3u);
    REQUIRE(bFast17.size() == 17u * 17u * 17u * 3u);

    // Check R-fastest at (r=16, g=4, b=8): SwapRG maps (1.0, 0.25, 0.5) -> (0.25, 1.0, 0.5)
    const size_t idxR = (((size_t)8 * 17 + 4) * 17 + 16) * 3;
    CHECK(rFast17[idxR + 0] == doctest::Approx(0.25f).epsilon(1e-4));
    CHECK(rFast17[idxR + 1] == doctest::Approx(1.00f).epsilon(1e-4));
    CHECK(rFast17[idxR + 2] == doctest::Approx(0.50f).epsilon(1e-4));

    // Check B-fastest (Intel IGCL layout) at the exact same grid point (r=16, g=4, b=8)
    const size_t idxB = (((size_t)16 * 17 + 4) * 17 + 8) * 3;
    CHECK(bFast17[idxB + 0] == doctest::Approx(0.25f).epsilon(1e-4));
    CHECK(bFast17[idxB + 1] == doctest::Approx(1.00f).epsilon(1e-4));
    CHECK(bFast17[idxB + 2] == doctest::Approx(0.50f).epsilon(1e-4));

    // NaN input must be cleanly rejected
    auto bad = swap33;
    bad[12] = std::numeric_limits<float>::quiet_NaN();
    std::vector<float> outBad;
    CHECK_FALSE(Resample3DLutTetrahedral(bad, 33, 17, false, outBad));
}

TEST_CASE("CP5: AMD ADLX and Intel IGCL hardware 3D LUT sinks via synthetic C-ABI mocks") {
    // 1. AMD ADLX mock end-to-end
    {
        MockAdlxState mock;
        MockAdlxState::g = &mock;
        {
            auto sink = dlut_adlx::CreateAdlxHwLutSinkWithOps(mock.Ops());
            const HwLutProbeResult pr = sink->Probe();
            CHECK(pr.dllLoaded);
            CHECK(pr.initialized);
            CHECK(pr.available);
            CHECK(pr.version == "1.4");
            REQUIRE(pr.displays.size() == 1u);
            CHECK(pr.displays[0].name == "Mock Radeon OLED");
            CHECK(pr.displays[0].vendorUniqueId == 0x12345u);
            CHECK(pr.displays[0].supports3DLut);

            const auto swap33 = GenerateSwapRG3DLutRgba(33);
            std::string err;
            REQUIRE(sink->Apply3DLut(0, swap33, 33, /*isHdr=*/true, err));
            CHECK(mock.hdrSetCalled);
            CHECK(mock.lastTf == dlut_adlx::TF_PQ);
            CHECK(mock.lastCs == dlut_adlx::CS_BT2020);
            CHECK(mock.lastPoints == 17);
            // Verify GetUser3DLUTIndex permutation ((g*17 + b)*17 + r) on asymmetric point (r=16, g=8, b=2)
            // so any R/G/B axis swap is caught: SwapRG maps (1.0, 0.5, 0.125) -> (32768, 65535, 8192).
            const int32_t permIdx = (8 * 17 + 2) * 17 + 16;
            CHECK(mock.lastData.data[permIdx].red >= 32767u);
            CHECK(mock.lastData.data[permIdx].red <= 32768u);
            CHECK(mock.lastData.data[permIdx].green == 65535u);
            CHECK(mock.lastData.data[permIdx].blue >= 8191u);
            CHECK(mock.lastData.data[permIdx].blue <= 8193u);

            REQUIRE(sink->Apply3DLut(0, swap33, 33, /*isHdr=*/false, err));
            CHECK(mock.sdrSetCalled);
            CHECK(mock.lastTf == dlut_adlx::TF_SRGB);
            CHECK(mock.lastCs == dlut_adlx::CS_SRGB);

            REQUIRE(sink->ResetToNeutral(0, err));
            CHECK(mock.clearCalled);

            // Fail closed if GetUser3DLUTIndex fails mid-table or returns duplicate indices (no silent fallback!).
            mock.failGetIndex = true;
            CHECK_FALSE(sink->Apply3DLut(0, swap33, 33, false, err));
            mock.failGetIndex = false;
            mock.duplicateIndex = true;
            CHECK_FALSE(sink->Apply3DLut(0, swap33, 33, false, err));
            mock.duplicateIndex = false;
        }
        CHECK(mock.initCalls == 1);
        CHECK(mock.termCalls == 1);
        CHECK(mock.refBalance == 0);   // zero leaked ADLX COM refcounts!

        // ADLX_ALREADY_INITIALIZED must NOT call ADLXTerminate on Shutdown!
        {
            MockAdlxState shared;
            shared.initReturn = dlut_adlx::ADLX_ALREADY_INITIALIZED;
            MockAdlxState::g = &shared;
            {
                auto sink = dlut_adlx::CreateAdlxHwLutSinkWithOps(shared.Ops());
                CHECK(sink->Probe().initialized);
            }
            CHECK(shared.initCalls == 1);
            CHECK(shared.termCalls == 0);
            CHECK(shared.refBalance == 0);
        }

        // Unsupported ABI major version (2.0) must fail closed before calling Initialize!
        MockAdlxState badVer;
        badVer.reportedVersion = (2ull << 48);
        MockAdlxState::g = &badVer;
        auto badSink = dlut_adlx::CreateAdlxHwLutSinkWithOps(badVer.Ops());
        const HwLutProbeResult badPr = badSink->Probe();
        CHECK_FALSE(badPr.initialized);
        CHECK(badVer.initCalls == 0);
        MockAdlxState::g = nullptr;
    }

    // 2. Intel IGCL mock end-to-end
    {
        MockIgclState mock;
        MockIgclState::g = &mock;
        {
            auto sink = dlut_igcl::CreateIgclHwLutSinkWithOps(mock.Ops());
            const HwLutProbeResult pr = sink->Probe();
            CHECK(pr.dllLoaded);
            CHECK(pr.initialized);
            CHECK(pr.available);
            CHECK(pr.version == "1.1");
            REQUIRE(pr.displays.size() == 1u);
            CHECK(pr.displays[0].vendorUniqueId == 42u);
            CHECK(pr.displays[0].hwLutPoints == 17u);

            const auto swap33 = GenerateSwapRG3DLutRgba(33);
            std::string err;
            REQUIRE(sink->Apply3DLut(0, swap33, 33, false, err));
            CHECK(mock.setCustomCalled);
            CHECK(mock.lastBlockId == 42u);
            CHECK(mock.lastNumSamples == 17u);
            CHECK(mock.lastFlags == 0u);   // transient (never persists across reboot)
            REQUIRE(mock.uploaded.size() == 17u * 17u * 17u);
            // B-fastest index for asymmetric (r=16, g=8, b=2) is (16*17 + 8)*17 + 2; SwapRG -> (0.5, 1.0, 0.125)
            const size_t idx = ((size_t)16 * 17u + 8u) * 17u + 2u;
            CHECK(mock.uploaded[idx].Red == doctest::Approx(0.5).epsilon(1e-4));
            CHECK(mock.uploaded[idx].Green == doctest::Approx(1.0).epsilon(1e-4));
            CHECK(mock.uploaded[idx].Blue == doctest::Approx(0.125).epsilon(1e-4));

            REQUIRE(sink->ResetToNeutral(0, err));
            CHECK(mock.restoreCalled);
            CHECK(mock.lastBlockId == 42u);
            CHECK(mock.lastRestoreThreeDLutSize == sizeof(dlut_igcl::CtlPixTx3DLutConfig));

            // HDR unsupported error code must surface a clear HDR diagnostic message.
            mock.setReturn = dlut_igcl::CTL_RESULT_ERROR_3DLUT_NOT_SUPPORTED_IN_HDR;
            CHECK_FALSE(sink->Apply3DLut(0, swap33, 33, true, err));
            CHECK(err.find("HDR") != std::string::npos);
            mock.setReturn = dlut_igcl::CTL_RESULT_SUCCESS;
        }
        CHECK(mock.initCalls == 1);
        CHECK(mock.closeCalls == 1);

        // Display without a 3D LUT block MUST fail closed on ResetToNeutral (never send NumBlocks=0 restore-all!).
        {
            MockIgclState noLut;
            noLut.expose3DLut = false;
            MockIgclState::g = &noLut;
            auto sink = dlut_igcl::CreateIgclHwLutSinkWithOps(noLut.Ops());
            CHECK_FALSE(sink->Probe().available);
            std::string err;
            CHECK_FALSE(sink->ResetToNeutral(0, err));
            CHECK(noLut.pixTxSetCalls == 0);
        }
        // SupportedVersion == 0 must fail closed.
        {
            MockIgclState zeroVer;
            zeroVer.reportedVersion = 0u;
            MockIgclState::g = &zeroVer;
            auto sink = dlut_igcl::CreateIgclHwLutSinkWithOps(zeroVer.Ops());
            CHECK_FALSE(sink->Probe().initialized);
            CHECK(zeroVer.closeCalls == 1);
        }
        MockIgclState::g = nullptr;
    }
}

TEST_CASE("CP5: CAT16 circadian warmth matrix math and WARP GPU rendering of all 3 in-DWM display modules") {
    // 1. Pure CAT16 math checks
    float idMat[9] = {}, warm4000[9] = {}, warm2700[9] = {}, nanMat[9] = {};
    dlut_cat16::ComputeCat16WarmthMatrix(6500.0f, idMat);
    CHECK(idMat[0] == 1.0f); CHECK(idMat[4] == 1.0f); CHECK(idMat[8] == 1.0f);
    CHECK(idMat[1] == 0.0f); CHECK(idMat[3] == 0.0f);

    dlut_cat16::ComputeCat16WarmthMatrix(std::numeric_limits<float>::quiet_NaN(), nanMat);
    CHECK(nanMat[0] == 1.0f); CHECK(nanMat[4] == 1.0f); CHECK(nanMat[8] == 1.0f);

    dlut_cat16::ComputeCat16WarmthMatrix(4000.0f, warm4000);
    dlut_cat16::ComputeCat16WarmthMatrix(2700.0f, warm2700);
    float warm4001[9] = {};
    dlut_cat16::ComputeCat16WarmthMatrix(4001.0f, warm4001);
    auto applyWhite = [](const float m[9], float out[3]) {
        for (int r = 0; r < 3; r++) out[r] = m[r * 3 + 0] + m[r * 3 + 1] + m[r * 3 + 2];
    };
    float w4[3] = {}, w4001[3] = {}, w27[3] = {};
    applyWhite(warm4000, w4);
    applyWhite(warm4001, w4001);
    applyWhite(warm2700, w27);
    // Warm CCT shifts R > G > B, monotonically warmer at 2700K than 4000K, max white <= 1.0, and smooth across 4000K->4001K!
    CHECK(w4[0] > w4[1]);
    CHECK(w4[1] > w4[2]);
    CHECK(w4[0] <= 1.0001f);
    CHECK(w27[2] < w4[2]);
    CHECK(w27[0] <= 1.0001f);
    CHECK(std::fabs(w4001[1] - w4[1]) < 0.002f);
    CHECK(std::fabs(w4001[2] - w4[2]) < 0.002f);

    // 2. Real WARP D3D11 tests of CAT16 warmth, Heatmap/Gamut/Zebra analysis, and Dirty-Rect-Safe FP16 Deband!
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    const bool saved25h2 = isWindows11_25h2;
    const int savedNumMons = g_numMonitorHdrStates;
    MonitorHdrState savedMons[16];
    std::memcpy(savedMons, g_monitorHdrStates, sizeof(savedMons));
    struct Guard {
        ID3D11Device* d; ID3D11DeviceContext* c;
        bool s25; int sNum; MonitorHdrState sMons[16];
        ~Guard() {
            UninitializeStuff();
            ResetContextRouting();
            isWindows11_25h2 = s25;
            g_numMonitorHdrStates = sNum;
            std::memcpy(g_monitorHdrStates, sMons, sizeof(sMons));
            if (c) c->Release();
            if (d) d->Release();
        }
    } g{ dev, dc, saved25h2, savedNumMons, {} };
    std::memcpy(g.sMons, savedMons, sizeof(savedMons));

    UninitializeStuff();
    ResetContextRouting();
    isWindows11_25h2 = true;

    std::memset(g_monitorHdrStates, 0, sizeof(g_monitorHdrStates));
    g_numMonitorHdrStates = 1;
    g_monitorHdrStates[0].left = 700; g_monitorHdrStates[0].top = 800;
    g_monitorHdrStates[0].width = 16; g_monitorHdrStates[0].height = 16;
    g_monitorHdrStates[0].bpc = 10;   g_monitorHdrStates[0].linkBpc = 10;
    g_monitorHdrStates[0].isHdr = true;
    g_monitorHdrStates[0].sdrWhiteNits = 200.0f;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* bb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &bb)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)));
    struct BbGuard { ID3D11Texture2D* t; ID3D11RenderTargetView* r; ~BbGuard() { if (r) r->Release(); if (t) t->Release(); } } bbg{ bb, rtv };

    void* fakeCtx = reinterpret_cast<void*>(0x50001000ull);
    tagRECT fullRc = { 0, 0, 16, 16 };

    // Module A: CAT16 Warmth standalone (NO 3D LUT, NO tonemap!) on HDR white (1.0 = 80 nits)
    // Plus defense-in-depth: an all-zero warmthMatrix must fall back to identity instead of blacking out DWM!
    {
        g_monitorHdrStates[0].policyFlags = DWM_HOOK_POLICY_WARMTH;
        std::memcpy(g_monitorHdrStates[0].warmthMatrix, warm4000, sizeof(warm4000));
        const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        dc->ClearRenderTargetView(rtv, white);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float px[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 8, px));
        CHECK(std::fabs(px[0] - w4[0]) < 0.02f);
        CHECK(std::fabs(px[1] - w4[1]) < 0.02f);
        CHECK(std::fabs(px[2] - w4[2]) < 0.02f);

        std::memset(g_monitorHdrStates[0].warmthMatrix, 0, sizeof(g_monitorHdrStates[0].warmthMatrix));
        dc->ClearRenderTargetView(rtv, white);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 8, px));
        CHECK(std::fabs(px[0] - 1.0f) < 0.02f);
        CHECK(std::fabs(px[1] - 1.0f) < 0.02f);
        CHECK(std::fabs(px[2] - 1.0f) < 0.02f);
    }

    // Module B1: In-DWM Analysis Mode 1 — False-Color Nits Heatmap (dark blue vs 100-nit green vs 5000-nit white)
    {
        g_monitorHdrStates[0].policyFlags = (1u << DWM_HOOK_POLICY_ANALYSIS_SHIFT);
        const float dark[4] = { 0.005f, 0.005f, 0.005f, 1.0f };  // 0.4 nits -> deep blue
        dc->ClearRenderTargetView(rtv, dark);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float pxDark[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 8, pxDark));
        CHECK(pxDark[2] > pxDark[0] + 0.5f);
        CHECK(pxDark[2] > pxDark[1] + 0.3f);

        const float nit100[4] = { 1.25f, 1.25f, 1.25f, 1.0f };   // 100 nits -> green
        dc->ClearRenderTargetView(rtv, nit100);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float px100[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 8, px100));
        CHECK(px100[1] > px100[0] + 0.5f);
        CHECK(px100[1] > px100[2] + 0.5f);
    }

    // Module B2: In-DWM Analysis Mode 2 — Gamut Excursion Map (Rec.709 neutral vs P3 green vs OOG magenta)
    {
        g_monitorHdrStates[0].policyFlags = (2u << DWM_HOOK_POLICY_ANALYSIS_SHIFT);
        // In-Rec.709 gray -> neutral R==G==B
        const float gray709[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        dc->ClearRenderTargetView(rtv, gray709);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float px709[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 8, px709));
        CHECK(std::fabs(px709[0] - px709[1]) < 0.02f);
        CHECK(std::fabs(px709[1] - px709[2]) < 0.02f);

        // Pure Display P3 green in scRGB (~(-0.15, 1.0, -0.04)) -> cyan-green (G > R)
        const float p3Green[4] = { -0.15f, 1.0f, -0.04f, 1.0f };
        dc->ClearRenderTargetView(rtv, p3Green);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float pxP3[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 8, pxP3));
        CHECK(pxP3[1] > 1.5f);
        CHECK(pxP3[0] < 0.1f);

        // Modest Out-of-Rec.2020 negative excursion (-0.20, 0.20, -0.20 -> r2020.r = -0.068 scRGB) -> bright magenta!
        // Specifically catches the 125x scale mismatch on scrgb_to_bt2100.
        const float oog[4] = { -0.20f, 0.20f, -0.20f, 1.0f };
        dc->ClearRenderTargetView(rtv, oog);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float pxOog[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 8, pxOog));
        CHECK(pxOog[0] > 1.5f);
        CHECK(pxOog[2] > 1.5f);
        CHECK(pxOog[1] < 0.1f);
    }

    // Module B3: In-DWM Analysis Mode 3 — Clipping Zebra across HDR (including saturated blue MaxCLL & tonemap ON),
    // ACM SDR (valid P3 green NOT false-flagged!), and Legacy SDR BGRA8 (255/255 triggers zebra, 200/255 does not).
    {
        g_monitorHdrStates[0].policyFlags = (3u << DWM_HOOK_POLICY_ANALYSIS_SHIFT);
        const float below[4] = { 2.0f, 2.0f, 2.0f, 1.0f };   // 160 nits < 1000 nits -> untouched
        dc->ClearRenderTargetView(rtv, below);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float pxBelow[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 2, 2, pxBelow));
        CHECK(std::fabs(pxBelow[0] - 2.0f) < 0.02f);

        const float clipped[4] = { 20.0f, 20.0f, 20.0f, 1.0f };  // 1600 nits > 1000 nits -> zebra stripe!
        dc->ClearRenderTargetView(rtv, clipped);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        float pxA[4] = {}, pxB[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 0, 0, pxA));
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 0, pxB));
        CHECK(std::fabs(pxA[0] - pxB[0]) > 1.0f);   // red stripe vs dark stripe

        // Saturated pure blue at 1200 nits channel peak (Y = 86 nits < 1000 nits, MaxCLL > 1000 nits) -> zebra!
        const float satBlue[4] = { 0.0f, 0.0f, 16.0f, 1.0f };
        dc->ClearRenderTargetView(rtv, satBlue);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 0, 0, pxA));
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 0, pxB));
        CHECK(std::fabs(pxA[0] - pxB[0]) > 1.0f);

        // HDR WITH tonemapping ON (targetPeakNits = 400): 800-nit input is compressed by tonemapper,
        // yet Zebra inspects preSignal and STILL flags clipping above 400 nits!
        if (LocalTonemapParams* tp = FindTonemapForMonitor(0, 0)) {
            const LocalTonemapParams savedTp = *tp;
            const int savedL = g_monitorHdrStates[0].left;
            const int savedT = g_monitorHdrStates[0].top;
            g_monitorHdrStates[0].left = 0;
            g_monitorHdrStates[0].top = 0;
            *tp = {};
            tp->left = 0;
            tp->top = 0;
            tp->enabled = true;
            tp->curve = DWMHOOK_TONEMAP_BT2390;
            tp->sourcePeakNits = 1000.0f;
            tp->targetPeakNits = 400.0f;
            tp->pqSourcePeak = 0.751827f;
            tp->pqTargetPeak = 0.652579f;
            void* tmCtx = reinterpret_cast<void*>(0x50001500ull);
            const float hdr800[4] = { 10.0f, 10.0f, 10.0f, 1.0f }; // 800 nits > 400 nits target
            dc->ClearRenderTargetView(rtv, hdr800);
            CHECK(ApplyLUTDirect(tmCtx, bb, &fullRc, 1, nullptr));
            REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 0, 0, pxA));
            REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 8, 0, pxB));
            CHECK(std::fabs(pxA[0] - pxB[0]) > 1.0f);
            *tp = savedTp;
            g_monitorHdrStates[0].left = savedL;
            g_monitorHdrStates[0].top = savedT;
        }

        // ACM SDR: valid Display P3 green (-0.15, 1.0, -0.04) has r2020 <= 1.0 -> must NOT falsely trigger zebra!
        g_monitorHdrStates[0].isHdr = false;
        const float p3GreenAcm[4] = { -0.15f, 1.0f, -0.04f, 1.0f };
        dc->ClearRenderTargetView(rtv, p3GreenAcm);
        CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
        REQUIRE(ReadPixelFP16_CP5(dev, dc, bb, 0, 0, pxA));
        CHECK(std::fabs(pxA[1] - 1.0f) < 0.02f);

        // Legacy SDR BGRA8: 255/255 white triggers zebra stripes; 200/255 gray stays untouched!
        D3D11_TEXTURE2D_DESC sdrDesc = td;
        sdrDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        ID3D11Texture2D* sdrBb = nullptr;
        ID3D11RenderTargetView* sdrRtv = nullptr;
        REQUIRE(SUCCEEDED(dev->CreateTexture2D(&sdrDesc, nullptr, &sdrBb)));
        REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(sdrBb, nullptr, &sdrRtv)));
        struct SdrGuard { ID3D11Texture2D* t; ID3D11RenderTargetView* r; ~SdrGuard() { if (r) r->Release(); if (t) t->Release(); } } sg{ sdrBb, sdrRtv };
        const float sdrClip[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        dc->ClearRenderTargetView(sdrRtv, sdrClip);
        CHECK(ApplyLUTDirect(fakeCtx, sdrBb, &fullRc, 1, nullptr));
        uint8_t sA[4] = {}, sB[4] = {};
        REQUIRE(ReadPixelBGRA8_CP5(dev, dc, sdrBb, 0, 0, sA));
        REQUIRE(ReadPixelBGRA8_CP5(dev, dc, sdrBb, 8, 0, sB));
        CHECK(std::abs((int)sA[0] - (int)sB[0]) > 150);

        const float sdrMid[4] = { 200.0f / 255.0f, 200.0f / 255.0f, 200.0f / 255.0f, 1.0f };
        dc->ClearRenderTargetView(sdrRtv, sdrMid);
        CHECK(ApplyLUTDirect(fakeCtx, sdrBb, &fullRc, 1, nullptr));
        REQUIRE(ReadPixelBGRA8_CP5(dev, dc, sdrBb, 0, 0, sA));
        CHECK(std::abs((int)sA[0] - 200) <= 2);

        // Legacy SDR CAT16 warmth: white (255,255,255) shifts R > G > B cleanly.
        g_monitorHdrStates[0].policyFlags = DWM_HOOK_POLICY_WARMTH;
        std::memcpy(g_monitorHdrStates[0].warmthMatrix, warm4000, sizeof(warm4000));
        dc->ClearRenderTargetView(sdrRtv, sdrClip);
        CHECK(ApplyLUTDirect(fakeCtx, sdrBb, &fullRc, 1, nullptr));
        REQUIRE(ReadPixelBGRA8_CP5(dev, dc, sdrBb, 8, 8, sA));
        CHECK(sA[0] > sA[1]);
        CHECK(sA[1] > sA[2]);
    }

    // Module C: Clean-copy FP16 Debanding on an ANISOTROPIC 64x32 (2:1) back buffer!
    // Catches anisotropic UV rotation (C1), OLED true-black lift (C2), dirty-rect backBuffer double-correction (H3),
    // and proves genuine smoothing (tight bounds that FAIL if deband is identity!).
    {
        constexpr UINT kW = 64u, kH = 32u;
        D3D11_TEXTURE2D_DESC wd = td;
        wd.Width = kW; wd.Height = kH;
        ID3D11Texture2D* wideBb = nullptr;
        REQUIRE(SUCCEEDED(dev->CreateTexture2D(&wd, nullptr, &wideBb)));
        struct WideGuard { ID3D11Texture2D* t; ~WideGuard() { if (t) t->Release(); } } wg{ wideBb };

        g_monitorHdrStates[0].left = 900; g_monitorHdrStates[0].top = 900;
        g_monitorHdrStates[0].width = kW; g_monitorHdrStates[0].height = kH;
        g_monitorHdrStates[0].isHdr = false;   // ACM SDR (colorMode = 2)
        g_monitorHdrStates[0].policyFlags = DWM_HOOK_POLICY_DEBAND;
        g_monitorHdrStates[0].debandStrength = 1.0f;

        void* wideCtx = reinterpret_cast<void*>(0x50002000ull);
        tagRECT wideFull = { 0, 0, (LONG)kW, (LONG)kH };

        // Layout (each band >= 8 px tall so interior rows stay >= 4 px clear of inter-band hard edges):
        //   y = 0..7:   pure OLED black (0, 0, 0) -> MUST stay bit-exact (0, 0, 0)!
        //   y = 8..23:  shallow 1-code staircase (x < 32: 0.250, x >= 32: 0.256) -> MUST blend across x=31..32!
        //   y = 24..31: hard edge (x < 32: 0.0, x >= 32: 1.0) -> MUST stay razor sharp!
        std::vector<uint16_t> initPx((size_t)kW * kH * 4u, 0);
        auto setWidePx = [&](UINT x, UINT y, float r, float g, float b) {
            const size_t o = ((size_t)y * kW + x) * 4u;
            initPx[o + 0] = DirectX::PackedVector::XMConvertFloatToHalf(r);
            initPx[o + 1] = DirectX::PackedVector::XMConvertFloatToHalf(g);
            initPx[o + 2] = DirectX::PackedVector::XMConvertFloatToHalf(b);
            initPx[o + 3] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);
        };
        auto bandVal = [](UINT x, UINT y) -> float {
            if (y < 8u) return 0.0f;
            if (y < 24u) return (x < 32u) ? 0.250f : 0.256f;
            return (x < 32u) ? 0.0f : 1.0f;
        };
        for (UINT y = 0; y < kH; y++)
            for (UINT x = 0; x < kW; x++) {
                const float v = bandVal(x, y);
                setWidePx(x, y, v, v, v);
            }
        dc->UpdateSubresource(wideBb, 0, nullptr, initPx.data(), kW * 8u, 0);
        // Frame 1 (full frame): primes per-monitor clean copy and runs deband!
        CHECK(ApplyLUTDirect(wideCtx, wideBb, &wideFull, 1, nullptr));

        // Corrupt backBuffer OUTSIDE partial dirty rect [24..40, 0..32] with bright magenta (5,0,5) to simulate
        // already-corrected backBuffer pixels: Frame 2 MUST read neighbors from the clean copy, NOT the sentinel!
        for (UINT y = 0; y < kH; y++) {
            for (UINT x = 0; x < kW; x++) {
                if (x < 24u || x >= 40u) {
                    setWidePx(x, y, 5.0f, 0.0f, 5.0f);
                } else {
                    const float v = bandVal(x, y);
                    setWidePx(x, y, v, v, v);
                }
            }
        }
        dc->UpdateSubresource(wideBb, 0, nullptr, initPx.data(), kW * 8u, 0);
        tagRECT partialRc = { 24, 0, 40, (LONG)kH };
        CHECK(ApplyLUTDirect(wideCtx, wideBb, &partialRc, 1, nullptr));

        // 1. Pure black MUST stay exact 0.0 (zero OLED black lift!).
        float pxBlack[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, wideBb, 32, 2, pxBlack));
        CHECK(pxBlack[0] == 0.0f);
        CHECK(pxBlack[1] == 0.0f);
        CHECK(pxBlack[2] == 0.0f);

        // 2. Border inside dirty rect (x=25, y=16) MUST have zero magenta bleed from x<24 sentinel!
        float pxBorder[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, wideBb, 25, 16, pxBorder));
        CHECK(std::fabs(pxBorder[0] - 0.250f) < 0.01f);
        CHECK(std::fabs(pxBorder[1] - 0.250f) < 0.01f);
        CHECK(std::fabs(pxBorder[2] - 0.250f) < 0.01f);

        // 3. Shallow step across x=31..32 in interior rows (y=12..19) MUST actually narrow (proves deband is NOT identity!).
        double sumL = 0.0, sumR = 0.0;
        for (UINT y = 12; y <= 19; y++) {
            float l[4] = {}, r[4] = {};
            REQUIRE(ReadPixelFP16_CP5(dev, dc, wideBb, 31, y, l));
            REQUIRE(ReadPixelFP16_CP5(dev, dc, wideBb, 32, y, r));
            sumL += l[0];
            sumR += r[0];
        }
        const double avgL = sumL / 8.0;
        const double avgR = sumR / 8.0;
        CHECK(avgL > 0.2505);    // pulled upward from 0.250 toward 0.256
        CHECK(avgR < 0.2555);    // pulled downward from 0.256 toward 0.250
        CHECK((avgR - avgL) < 0.0045);   // original step was 0.006 -> measurably smoothed!

        // 4. Hard edge MUST stay sharp!
        float pxHardL[4] = {}, pxHardR[4] = {};
        REQUIRE(ReadPixelFP16_CP5(dev, dc, wideBb, 31, 28, pxHardL));
        REQUIRE(ReadPixelFP16_CP5(dev, dc, wideBb, 32, 28, pxHardR));
        CHECK(pxHardL[0] < 0.01f);
        CHECK(pxHardR[0] > 0.99f);

        // 5. HDR (colorMode = 1) pure black MUST ALSO stay exact 0.0 (zero PQ OLED black lift!).
        g_monitorHdrStates[0].isHdr = true;
        for (UINT y = 0; y < kH; y++)
            for (UINT x = 0; x < kW; x++)
                setWidePx(x, y, 0.0f, 0.0f, 0.0f);
        dc->UpdateSubresource(wideBb, 0, nullptr, initPx.data(), kW * 8u, 0);
        CHECK(ApplyLUTDirect(wideCtx, wideBb, &wideFull, 1, nullptr));
        REQUIRE(ReadPixelFP16_CP5(dev, dc, wideBb, 32, 16, pxBlack));
        CHECK(pxBlack[0] == 0.0f);
        CHECK(pxBlack[1] == 0.0f);
        CHECK(pxBlack[2] == 0.0f);
    }
}

TEST_CASE("CP5: Mixed-Hz / HAGS / Compositor Clock diagnostic advisor") {
    auto hasCode = [](const DwmDiagnosticReport& r, const char* code, const char* sev = nullptr) {
        for (const auto& it : r.items) {
            if (it.code == code && (!sev || it.severity == sev)) return true;
        }
        return false;
    };

    // Case 1: Non-integer mixed-Hz (60 + 144 Hz), HAGS on, hook active without selective iFlip, persistent reg override
    DwmDiagnosticInput in1;
    in1.hwSchMode = 2;
    in1.compositorClockPolicy = 0;
    in1.regOverlayTestMode = 5;
    in1.hookModeEnabled = true;
    in1.hookActive = true;
    in1.selectiveIFlipEnabled = false;
    in1.sdrGammaSplicedThisDwm = true;
    {
        DwmDiagMonitor m0; m0.name = "Primary 60"; m0.width = 3840; m0.height = 2160; m0.refreshHz = 60.0; m0.isPrimary = true; m0.isHdr = true;
        DwmDiagMonitor m1; m1.name = "Gaming 144"; m1.width = 2560; m1.height = 1440; m1.refreshHz = 144.0; m1.hookBypassSuspected = true;
        in1.monitors = { m0, m1 };
    }
    const DwmDiagnosticReport r1 = AnalyzeDwmDiagnostics(in1);
    CHECK(r1.mixedRefreshRates);
    CHECK(r1.nonIntegerRefreshRatio);
    CHECK(hasCode(r1, "mixed_hz_non_integer", "warn"));
    CHECK(hasCode(r1, "compositor_clock_primary_slower", "warn"));
    CHECK(hasCode(r1, "hags_composed_pacing", "info"));   // OS-level HAGS characteristic -> info (never permanent warn)
    CHECK(hasCode(r1, "dwm_registry_overrides", "warn"));
    CHECK(hasCode(r1, "sdr_gamma_splice_active", "info"));
    CHECK(hasCode(r1, "hook_bypass_suspected", "warn"));

    // Case 2: Exact fractional integer multiple (59.94 + 119.88 Hz via exact rationals) -> clean integer OK!
    DwmDiagnosticInput in2;
    in2.hwSchMode = 2;
    in2.compositorClockPolicy = 1;
    in2.hookModeEnabled = true;
    in2.hookActive = true;
    in2.selectiveIFlipEnabled = true;
    {
        DwmDiagMonitor m0; m0.name = "Side 59.94"; m0.refreshNum = 60000; m0.refreshDen = 1001; m0.refreshHz = 60000.0 / 1001.0;
        DwmDiagMonitor m1; m1.name = "Main 119.88"; m1.refreshNum = 120000; m1.refreshDen = 1001; m1.refreshHz = 120000.0 / 1001.0; m1.isPrimary = true;
        in2.monitors = { m0, m1 };
    }
    const DwmDiagnosticReport r2 = AnalyzeDwmDiagnostics(in2);
    CHECK(r2.mixedRefreshRates);
    CHECK_FALSE(r2.nonIntegerRefreshRatio);
    CHECK(hasCode(r2, "mixed_hz_integer_ok", "info"));
    CHECK(hasCode(r2, "hags_composed_pacing", "info"));
    CHECK_FALSE(hasCode(r2, "compositor_clock_primary_slower"));

    // Case 3: 3-monitor setup where min/max are integer (60 + 240) but middle display (144 or 180) is non-integer!
    {
        DwmDiagnosticInput in3;
        DwmDiagMonitor a; a.name = "A"; a.refreshHz = 60.0;
        DwmDiagMonitor b; b.name = "B"; b.refreshHz = 180.0;
        DwmDiagMonitor c; c.name = "C"; c.refreshHz = 240.0; c.isPrimary = true;
        in3.monitors = { a, b, c };
        const DwmDiagnosticReport r3 = AnalyzeDwmDiagnostics(in3);
        CHECK(r3.mixedRefreshRates);
        CHECK(r3.nonIntegerRefreshRatio);
        CHECK(hasCode(r3, "mixed_hz_non_integer", "warn"));
    }

    // Case 4: Subtle fractional drift (59.94 vs 120.00 -> 0.10% -> info fractional drift) vs 60 vs 118 (1.67% -> warn!)
    {
        DwmDiagnosticInput inDrift;
        DwmDiagMonitor a; a.name = "A"; a.refreshNum = 60000; a.refreshDen = 1001; a.refreshHz = 60000.0 / 1001.0;
        DwmDiagMonitor b; b.name = "B"; b.refreshHz = 120.0; b.isPrimary = true;
        inDrift.monitors = { a, b };
        const DwmDiagnosticReport rd = AnalyzeDwmDiagnostics(inDrift);
        CHECK(rd.mixedRefreshRates);
        CHECK(rd.nonIntegerRefreshRatio);
        CHECK(hasCode(rd, "mixed_hz_fractional_drift", "info"));

        DwmDiagnosticInput inJudder;
        DwmDiagMonitor j0; j0.name = "J0"; j0.refreshHz = 60.0;
        DwmDiagMonitor j1; j1.name = "J1"; j1.refreshHz = 118.0; j1.isPrimary = true;
        inJudder.monitors = { j0, j1 };
        const DwmDiagnosticReport rj = AnalyzeDwmDiagnostics(inJudder);
        CHECK(rj.nonIntegerRefreshRatio);
        CHECK(hasCode(rj, "mixed_hz_non_integer", "warn"));
    }
}

TEST_CASE("CP5: ADLX multi-holder session refcounting prevents premature ADLXTerminate across overlapping sinks") {
    // Scenario 1: Temporary sinkA initializes first (ADLX_OK), longer-lived sinkB joins (ADLX_ALREADY_INITIALIZED),
    // then sinkA destructs FIRST -> MUST NOT call ADLXTerminate while sinkB still holds the session!
    {
        MockAdlxState mock;
        MockAdlxState::g = &mock;

        auto sinkA = dlut_adlx::CreateAdlxHwLutSinkWithOps(mock.Ops());
        mock.initReturn = dlut_adlx::ADLX_OK;
        CHECK(sinkA->Probe().initialized);
        CHECK(mock.initCalls == 1);
        CHECK(mock.termCalls == 0);

        auto sinkB = dlut_adlx::CreateAdlxHwLutSinkWithOps(mock.Ops());
        mock.initReturn = dlut_adlx::ADLX_ALREADY_INITIALIZED;
        CHECK(sinkB->Probe().initialized);
        CHECK(mock.initCalls == 2);
        CHECK(mock.termCalls == 0);

        // Destroy the ORIGINAL initializer first: session refcount drops 2 -> 1, ADLXTerminate MUST NOT fire!
        sinkA.reset();
        CHECK(mock.termCalls == 0);

        // sinkB's IADLXSystem remains live and usable for ResetAll / ClearUser3DLUT!
        std::string err;
        CHECK(sinkB->ResetAll(err));
        CHECK(mock.clearCalled);
        CHECK(mock.termCalls == 0);

        // Destroy the last remaining holder: session refcount drops 1 -> 0, ADLXTerminate fires ONCE!
        sinkB.reset();
        CHECK(mock.termCalls == 1);
        CHECK(mock.refBalance == 0);

        // Session slot is cleanly recycled for a subsequent ADLX session on the same runtime ops.
        mock.initReturn = dlut_adlx::ADLX_OK;
        auto sinkC = dlut_adlx::CreateAdlxHwLutSinkWithOps(mock.Ops());
        CHECK(sinkC->Probe().initialized);
        CHECK(mock.initCalls == 3);
        CHECK(mock.termCalls == 1);
        sinkC.reset();
        CHECK(mock.termCalls == 2);
        CHECK(mock.refBalance == 0);
        MockAdlxState::g = nullptr;
    }

    // Scenario 2: External owner in process (EVERY holder sees ADLX_ALREADY_INITIALIZED) -> NEVER calls ADLXTerminate!
    {
        MockAdlxState extMock;
        extMock.initReturn = dlut_adlx::ADLX_ALREADY_INITIALIZED;
        MockAdlxState::g = &extMock;

        auto sinkA = dlut_adlx::CreateAdlxHwLutSinkWithOps(extMock.Ops());
        auto sinkB = dlut_adlx::CreateAdlxHwLutSinkWithOps(extMock.Ops());
        CHECK(sinkA->Probe().initialized);
        CHECK(sinkB->Probe().initialized);
        CHECK(extMock.initCalls == 2);

        sinkA.reset();
        CHECK(extMock.termCalls == 0);
        sinkB.reset();
        CHECK(extMock.termCalls == 0);
        CHECK(extMock.refBalance == 0);
        MockAdlxState::g = nullptr;
    }
}

TEST_CASE("CP5: Viewing and diagnostic hook modules drive LiveLayersNeeded and clear cleanly when reset to neutral") {
    const bool savedHookMode = g_dwmHookMode.load();
    const float savedDeband = g_dwmHookDebandStrength.load();
    const float savedWarmth = g_dwmHookWarmthKelvin.load();
    const int savedAnalysis = g_dwmHookAnalysisMode.load();
    const bool savedSdr22 = g_dwmHookSdrGamma22.load();
    const bool savedUserDg = g_userDesktopGammaMode.load();
    const bool savedAnalysisOvl = g_analysisEnabled.load();
    std::vector<MonitorSettings> savedSettings;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        savedSettings = g_gui.monitorSettings;
        g_gui.monitorSettings.assign(1, MonitorSettings{});
    }

    struct RestoreGlobals {
        bool hm; float db; float wk; int am; bool s22; bool udg; bool ao;
        std::vector<MonitorSettings> ms;
        ~RestoreGlobals() {
            SetDwmSdrGammaSplicedLatchForTest(0u);
            g_dwmHookMode.store(hm);
            g_dwmHookDebandStrength.store(db);
            g_dwmHookWarmthKelvin.store(wk);
            g_dwmHookAnalysisMode.store(am);
            g_dwmHookSdrGamma22.store(s22);
            g_userDesktopGammaMode.store(udg);
            g_analysisEnabled.store(ao);
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            g_gui.monitorSettings = std::move(ms);
        }
    } restore{ savedHookMode, savedDeband, savedWarmth, savedAnalysis, savedSdr22, savedUserDg, savedAnalysisOvl, std::move(savedSettings) };

    g_dwmHookMode.store(true);
    g_userDesktopGammaMode.store(false);
    g_analysisEnabled.store(false);
    g_dwmHookDebandStrength.store(0.0f);
    g_dwmHookWarmthKelvin.store(6500.0f);
    g_dwmHookAnalysisMode.store(0);
    g_dwmHookSdrGamma22.store(false);
    SetDwmSdrGammaSplicedLatchForTest(0u);

    CHECK_FALSE(LiveLayersNeeded());
    CHECK_FALSE(AnyMonitorHasCorrections());

    // Warmth active -> needs DWM hook live layer
    g_dwmHookWarmthKelvin.store(4200.0f);
    CHECK(LiveLayersNeeded());
    CHECK(AnyMonitorHasCorrections());

    // Analysis active -> needs DWM hook live layer
    g_dwmHookWarmthKelvin.store(6500.0f);
    g_dwmHookAnalysisMode.store(2);
    CHECK(LiveLayersNeeded());
    CHECK(AnyMonitorHasCorrections());

    // Clean reset (as DoDisableAll performs outside calibration) drops live-layer need back to false!
    g_dwmHookDebandStrength.store(0.0f);
    g_dwmHookWarmthKelvin.store(6500.0f);
    g_dwmHookAnalysisMode.store(0);
    CHECK_FALSE(LiveLayersNeeded());
    CHECK_FALSE(AnyMonitorHasCorrections());

    // H3: While SDR Gamma 2.2 is opted in OR a splice is active on the current dwm.exe PID, an HDR desktop keeps
    // the hook resident so SyncSdrGammaStateForDevice can observe a same-PID device reset and live-revert cleanly.
    // Once both the switch is off and the splice is cleared, LiveLayersNeeded() returns false.
    g_dwmHookSdrGamma22.store(false);
    SetDwmSdrGammaSplicedLatchForTest(4321u);
    CHECK(LiveLayersNeeded() == AnyDxgiMonitorHdr());
    SetDwmSdrGammaSplicedLatchForTest(0u);
    CHECK_FALSE(LiveLayersNeeded());
}
