// DesktopLUT - test_dwm_hook_cp2.cpp
// Checkpoint 2 unit & WARP integration tests:
//   - DwmHookSharedConfigV2 layout & frozen v1/Ex compatibility
//   - Authz DACL verification of SectionShared against a DWM-1 token (S-1-5-90-0) — catches C1 access-mask bugs
//   - Deterministic 25H2 IOverlaySwapChain VidPn identity getter + PtrInDwmcore + instruction-shape guard
//   - Hot 3D LUT delivery via named section with REAL WARP rendered-pixel verification (swap, NaN refusal, clear)
//   - Deterministic VidPn twin routing (reverse present order, dimension cross-check, holder demotion, ambiguity)
//   - TDH-verified Windows 11 DxgKrnl ETW present-mode parser (Events 116/171/215/252/259/266) + bypass classifier

#include "doctest.h"
#include "../shared/dwm_hook_config.h"
#include "../shared/dwm_hook_lut_bin.h"
#include "../shared/dwm_hook_security.h"
#include "../dwm_hook/hook_render.h"
#include "../dwm_hook/hook_lut.h"
#include "dwm_etw_monitor.h"
#include "dwm_inject.h"

#include <windows.h>
#include <authz.h>
#include <sddl.h>
#include <d3d11.h>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#pragma comment(lib, "authz.lib")

extern bool isWindows11_25h2;

namespace {

// Read back a single RGBA pixel from a WARP BGRA8 or FP16 texture via a 1x1 staging copy.
bool ReadCenterPixelBGRA8(ID3D11Device* dev, ID3D11DeviceContext* dc, ID3D11Texture2D* tex,
                          uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& a) {
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Width = 1; sd.Height = 1; sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg)) || !stg) return false;
    D3D11_BOX box = { td.Width / 2, td.Height / 2, 0, td.Width / 2 + 1, td.Height / 2 + 1, 1 };
    dc->CopySubresourceRegion(stg, 0, 0, 0, 0, tex, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(dc->Map(stg, 0, D3D11_MAP_READ, 0, &m))) { stg->Release(); return false; }
    const uint8_t* p = static_cast<const uint8_t*>(m.pData);
    b = p[0]; g = p[1]; r = p[2]; a = p[3];
    dc->Unmap(stg, 0);
    stg->Release();
    return true;
}

}  // namespace

TEST_CASE("CP2: DwmHookSharedConfigV2 preserves frozen v1 head (464 B) and Ex (1504 B) offsets") {
    CHECK(sizeof(DwmHookSharedConfig) == 464u);
    CHECK(sizeof(DwmHookSharedConfigEx) == 464u + 16u + 128u * MAX_DWM_HOOK_MONITORS);
    CHECK(offsetof(DwmHookSharedConfigV2, ex) == 0u);
    CHECK(offsetof(DwmHookSharedConfigV2, ext) == sizeof(DwmHookSharedConfigEx));
    CHECK(sizeof(DwmHookMonitorExt) == 96u);
    CHECK(sizeof(DwmHookLutBlob) == 48u);
    CHECK(sizeof(DwmHookMonitorTelemetry) == 64u);
    CHECK(sizeof(DwmHookTelemetryBlock) == 16u + 64u * MAX_DWM_HOOK_MONITORS + 8u);
    CHECK(std::strcmp(CtxPosMethodName(CTXPOS_IDENTITY), "identity") == 0);
    wchar_t name[96];
    swprintf_s(name, DWM_HOOK_LUT_BLOB_NAME_FMT, 1234ul, 56ul);
    CHECK(std::wstring(name) == L"Global\\DesktopLUT_DwmHook_LutBlob_1234_56");
}

TEST_CASE("CP2: SectionShared DACL grants DWM (S-1-5-90-0) FILE_MAP_READ|WRITE and denies READ_CONTROL and Everyone") {
    DwmHookSd sd;
    REQUIRE(DwmHookObjectSd(sd, DwmHookObjectKind::SectionShared, DwmHookSidAdministrators()));
    REQUIRE(sd.Attributes() != nullptr);

    AUTHZ_RESOURCE_MANAGER_HANDLE rm = nullptr;
    REQUIRE(AuthzInitializeResourceManager(AUTHZ_RM_FLAG_NO_AUDIT, nullptr, nullptr, nullptr, L"TestRM", &rm));
    struct RmGuard { AUTHZ_RESOURCE_MANAGER_HANDLE h; ~RmGuard() { if (h) AuthzFreeResourceManager(h); } } rmg{ rm };

    PSID dwmUserSid = nullptr;
    PSID dwmGroupSid = nullptr;
    PSID worldSid = nullptr;
    REQUIRE(ConvertStringSidToSidW(L"S-1-5-90-0-1", &dwmUserSid));
    REQUIRE(ConvertStringSidToSidW(L"S-1-5-90-0", &dwmGroupSid));
    REQUIRE(ConvertStringSidToSidW(L"S-1-1-0", &worldSid));
    struct SidGuard { PSID a, b, c; ~SidGuard() { if (a) LocalFree(a); if (b) LocalFree(b); if (c) LocalFree(c); } } sg{ dwmUserSid, dwmGroupSid, worldSid };

    LUID zeroLuid = {};
    AUTHZ_CLIENT_CONTEXT_HANDLE baseDwmCtx = nullptr;
    REQUIRE(AuthzInitializeContextFromSid(AUTHZ_SKIP_TOKEN_GROUPS, dwmUserSid, rm, nullptr, zeroLuid, nullptr, &baseDwmCtx));
    struct CtxGuard { AUTHZ_CLIENT_CONTEXT_HANDLE h; ~CtxGuard() { if (h) AuthzFreeContext(h); } } bcg{ baseDwmCtx };

    // Add Window Manager Group (S-1-5-90-0) to the simulated DWM-1 token.
    SID_AND_ATTRIBUTES groupSaa = {};
    groupSaa.Sid = dwmGroupSid;
    groupSaa.Attributes = SE_GROUP_ENABLED;
    AUTHZ_CLIENT_CONTEXT_HANDLE dwmCtx = nullptr;
    REQUIRE(AuthzAddSidsToContext(baseDwmCtx, &groupSaa, 1, nullptr, 0, &dwmCtx));
    CtxGuard cg{ dwmCtx };

    auto checkAccess = [&](AUTHZ_CLIENT_CONTEXT_HANDLE ctx, ACCESS_MASK desired) -> DWORD {
        AUTHZ_ACCESS_REQUEST req = {};
        req.DesiredAccess = desired;
        DWORD granted = 0;
        DWORD err = ERROR_ACCESS_DENIED;
        AUTHZ_ACCESS_REPLY rep = {};
        rep.ResultListLength = 1;
        rep.GrantedAccessMask = &granted;
        rep.Error = &err;
        if (!AuthzAccessCheck(0, ctx, &req, nullptr, sd.Attributes()->lpSecurityDescriptor, nullptr, 0, &rep, nullptr))
            return GetLastError();
        return err;
    };

    // DWM-1 with Window Managers group MUST be granted FILE_MAP_READ | FILE_MAP_WRITE (the exact mask DLL opens with).
    CHECK(checkAccess(dwmCtx, FILE_MAP_READ | FILE_MAP_WRITE) == ERROR_SUCCESS);
    // DWM-1 MUST NOT have READ_CONTROL (regression lock proving DLL must never request READ_CONTROL on SectionShared).
    CHECK(checkAccess(dwmCtx, FILE_MAP_READ | FILE_MAP_WRITE | READ_CONTROL) == ERROR_ACCESS_DENIED);

    // Unprivileged Everyone token MUST be denied even FILE_MAP_READ.
    AUTHZ_CLIENT_CONTEXT_HANDLE worldCtx = nullptr;
    REQUIRE(AuthzInitializeContextFromSid(AUTHZ_SKIP_TOKEN_GROUPS, worldSid, rm, nullptr, zeroLuid, nullptr, &worldCtx));
    CtxGuard wcg{ worldCtx };
    CHECK(checkAccess(worldCtx, FILE_MAP_READ) == ERROR_ACCESS_DENIED);
}

TEST_CASE("CP2: ReadSwapChainIdentity_25H2 extracts LUID + VidPnSourceId + leaf VidPnTargetId with PtrInDwmcore bounds") {
    void* codePage = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    void* outsidePage = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    REQUIRE(codePage != nullptr);
    REQUIRE(outsidePage != nullptr);
    struct PageGuard { void* a; void* b; ~PageGuard() { if (a) VirtualFree(a, 0, MEM_RELEASE); if (b) VirtualFree(b, 0, MEM_RELEASE); } } guard{ codePage, outsidePage };

    // Layout inside the single simulated "dwmcore.dll" page:
    //   +0x000..+0x0FF: getter stubs
    //   +0x100..+0x2FF: vtable array (must also lie inside [g_dwmcoreBase, g_dwmcoreEnd))
    unsigned char* p = static_cast<unsigned char*>(codePage);
    unsigned char* fn27 = p + 0x00;
    unsigned char* fn28 = p + 0x20;
    unsigned char* fn29Leaf = p + 0x40;
    unsigned char* fn29NonLeaf = p + 0x60;
    unsigned char* fnBad = p + 0x80;
    unsigned char* fn28Outside = static_cast<unsigned char*>(outsidePage);

    static const unsigned char kFn27[] = { 0x48, 0x8B, 0x41, 0x34, 0x48, 0x89, 0x02, 0x48, 0x8B, 0xC2, 0xC3 };
    static const unsigned char kFn28[] = { 0x8B, 0x41, 0x30, 0xC3 };
    static const unsigned char kFn29Leaf[] = { 0x8B, 0x41, 0x3C, 0xC3 };
    static const unsigned char kFn29NonLeaf[] = { 0x40, 0x53, 0x48, 0x81, 0xEC, 0x20, 0x01, 0x00, 0x00, 0xC3 };
    static const unsigned char kFnBad[] = { 0x90, 0x90, 0x90, 0xC3 };

    std::memcpy(fn27, kFn27, sizeof(kFn27));
    std::memcpy(fn28, kFn28, sizeof(kFn28));
    std::memcpy(fn29Leaf, kFn29Leaf, sizeof(kFn29Leaf));
    std::memcpy(fn29NonLeaf, kFn29NonLeaf, sizeof(kFn29NonLeaf));
    std::memcpy(fnBad, kFnBad, sizeof(kFnBad));
    std::memcpy(fn28Outside, kFn28, sizeof(kFn28));
    FlushInstructionCache(GetCurrentProcess(), codePage, 4096);
    FlushInstructionCache(GetCurrentProcess(), outsidePage, 4096);

    void** vtable = reinterpret_cast<void**>(p + 0x100);
    std::memset(vtable, 0, 40 * sizeof(void*));
    vtable[27] = fn27;
    vtable[28] = fn28;
    vtable[29] = fn29Leaf;

    struct FakeSwapChain {
        void** vt;
        unsigned char pad[0x28];
        uint32_t vidPnSourceId;   // +0x30
        uint32_t luidLow;         // +0x34
        int32_t  luidHigh;        // +0x38
        uint32_t vidPnTargetId;   // +0x3C
    };
    static_assert(offsetof(FakeSwapChain, vidPnSourceId) == 0x30, "src offset");
    static_assert(offsetof(FakeSwapChain, luidLow) == 0x34, "luid offset");
    static_assert(offsetof(FakeSwapChain, vidPnTargetId) == 0x3C, "tgt offset");

    FakeSwapChain sc = {};
    sc.vt = vtable;
    sc.vidPnSourceId = 2u;
    sc.luidLow = 0x1234ABCDu;
    sc.luidHigh = 0;
    sc.vidPnTargetId = 0x00040100u;

    // Enforce REAL non-zero PtrInDwmcore module bounds!
    const uintptr_t savedBase = g_dwmcoreBase, savedEnd = g_dwmcoreEnd;
    g_dwmcoreBase = reinterpret_cast<uintptr_t>(codePage);
    g_dwmcoreEnd = g_dwmcoreBase + 4096u;

    // 1. CDDisplaySwapChain shape (all 3 leaf getters inside dwmcore bounds)
    MonitorVidPnIdentity id = {};
    CHECK(ReadSwapChainIdentity_25H2(&sc, id));
    CHECK(id.valid);
    CHECK(id.adapterLuidLow == 0x1234ABCDu);
    CHECK(id.adapterLuidHigh == 0);
    CHECK(id.vidPnSourceId == 2u);
    CHECK(id.targetValid);
    CHECK(id.vidPnTargetId == 0x00040100u);

    // 2. CLegacySwapChain shape (vt[29] non-leaf -> still returns valid LUID + sourceId without calling vt[29])
    vtable[29] = fn29NonLeaf;
    id = {};
    CHECK(ReadSwapChainIdentity_25H2(&sc, id));
    CHECK(id.valid);
    CHECK(id.vidPnSourceId == 2u);
    CHECK_FALSE(id.targetValid);

    // 3. Pointer outside dwmcore bounds -> rejected by PtrInDwmcore!
    vtable[28] = fn28Outside;
    id = {};
    CHECK_FALSE(ReadSwapChainIdentity_25H2(&sc, id));
    CHECK_FALSE(id.valid);

    // 4. Shifted vtable (vt[28] wrong shape) -> fails closed without invoking fnBad
    vtable[28] = fnBad;
    id = {};
    CHECK_FALSE(ReadSwapChainIdentity_25H2(&sc, id));
    CHECK_FALSE(id.valid);

    g_dwmcoreBase = savedBase; g_dwmcoreEnd = savedEnd;
}

TEST_CASE("CP2: SyncHotLutDelivery swaps, rejects NaN, and clears 3D LUTs with real WARP pixel verification") {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    const bool saved25h2 = isWindows11_25h2;
    const int savedNumMons = g_numMonitorHdrStates;
    MonitorHdrState savedMons[16];
    std::memcpy(savedMons, g_monitorHdrStates, sizeof(savedMons));

    struct StateGuard {
        ID3D11Device* d; ID3D11DeviceContext* c;
        bool s25; int sNum; MonitorHdrState sMons[16];
        ~StateGuard() {
            UninitializeStuff();
            ResetContextRouting();
            isWindows11_25h2 = s25;
            g_numMonitorHdrStates = sNum;
            std::memcpy(g_monitorHdrStates, sMons, sizeof(sMons));
            if (c) c->Release();
            if (d) d->Release();
        }
    } sg{ dev, dc, saved25h2, savedNumMons, {} };
    std::memcpy(sg.sMons, savedMons, sizeof(savedMons));

    UninitializeStuff();
    ResetContextRouting();
    isWindows11_25h2 = true;
    CHECK(GetActiveLutCount() == 0);

    const uint32_t pid = GetCurrentProcessId();
    auto makeSolidSection = [&](uint32_t gen, int left, int top, uint32_t isHdr, uint32_t lutSize,
                                float outR, float outG, float outB, bool injectNaN,
                                HANDLE& outSec, DwmHookLutBlob*& outView) {
        const size_t payloadBytes = lutSize ? DlutBinPayloadBytes(lutSize) : 0u;
        const size_t totalBytes = sizeof(DwmHookLutBlob) + payloadBytes;
        wchar_t name[128];
        swprintf_s(name, L"Local\\DesktopLUT_DwmHook_LutBlob_%lu_%lu", (unsigned long)pid, (unsigned long)gen);
        outSec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)totalBytes, name);
        REQUIRE(outSec != nullptr);
        outView = static_cast<DwmHookLutBlob*>(MapViewOfFile(outSec, FILE_MAP_WRITE, 0, 0, totalBytes));
        REQUIRE(outView != nullptr);
        std::memset(outView, 0, sizeof(DwmHookLutBlob));
        outView->magic = DWM_HOOK_LUT_BLOB_MAGIC;
        outView->headerBytes = sizeof(DwmHookLutBlob);
        outView->gen = gen;
        outView->left = left;
        outView->top = top;
        outView->isHdr = isHdr;
        outView->lutSize = lutSize;
        outView->payloadBytes = (uint32_t)payloadBytes;
        if (payloadBytes > 0) {
            float* dst = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(outView) + sizeof(DwmHookLutBlob));
            const size_t n = (size_t)lutSize * lutSize * lutSize;
            for (size_t i = 0; i < n; i++) {
                dst[i * 4 + 0] = outR;
                dst[i * 4 + 1] = outG;
                dst[i * 4 + 2] = outB;
                dst[i * 4 + 3] = 1.0f;
            }
            if (injectNaN) dst[4] = std::numeric_limits<float>::quiet_NaN();
        }
    };

    // Configure one SDR BGRA8 monitor at (100, 200) and a 16x16 WARP back buffer filled with mid-gray (128,128,128).
    std::memset(g_monitorHdrStates, 0, sizeof(g_monitorHdrStates));
    g_numMonitorHdrStates = 1;
    g_monitorHdrStates[0].left = 100; g_monitorHdrStates[0].top = 200;
    g_monitorHdrStates[0].width = 16; g_monitorHdrStates[0].height = 16;
    g_monitorHdrStates[0].bpc = 8;    g_monitorHdrStates[0].isHdr = false;
    g_monitorHdrStates[0].hostPid = pid;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* bb = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &bb)));
    ID3D11RenderTargetView* rtv = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)));
    struct BbGuard { ID3D11Texture2D* t; ID3D11RenderTargetView* r; ~BbGuard() { if (r) r->Release(); if (t) t->Release(); } } bbg{ bb, rtv };
    auto resetBackBufferGray = [&]() {
        const float gray[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
        dc->ClearRenderTargetView(rtv, gray);
    };

    void* fakeCtx = reinterpret_cast<void*>(0x20001000ull);
    tagRECT fullRc = { 0, 0, 16, 16 };

    // 1. Live deliver constant-GREEN 4^3 SDR LUT (gen 9001) -> WARP back buffer must turn green!
    HANDLE h1 = nullptr; DwmHookLutBlob* v1 = nullptr;
    makeSolidSection(9001u, 100, 200, 0u, 4u, 0.0f, 1.0f, 0.0f, false, h1, v1);
    g_monitorHdrStates[0].lutGen[0] = 9001u;
    resetBackBufferGray();
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    CHECK(v1->ackGen == 9001u);
    CHECK(v1->ackStatus == DWM_HOOK_LUT_ACK_APPLIED);
    CHECK(GetActiveLutCount() == 1);
    uint8_t r = 0, g = 0, b = 0, a = 0;
    REQUIRE(ReadCenterPixelBGRA8(dev, dc, bb, r, g, b, a));
    CHECK(r <= 2);
    CHECK(g >= 253);
    CHECK(b <= 2);
    UnmapViewOfFile(v1); CloseHandle(h1);

    // 2. Live swap to constant-RED 4^3 SDR LUT (gen 9002) -> WARP back buffer must turn red!
    HANDLE h2 = nullptr; DwmHookLutBlob* v2 = nullptr;
    makeSolidSection(9002u, 100, 200, 0u, 4u, 1.0f, 0.0f, 0.0f, false, h2, v2);
    g_monitorHdrStates[0].lutGen[0] = 9002u;
    resetBackBufferGray();
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    CHECK(v2->ackGen == 9002u);
    CHECK(v2->ackStatus == DWM_HOOK_LUT_ACK_APPLIED);
    REQUIRE(ReadCenterPixelBGRA8(dev, dc, bb, r, g, b, a));
    CHECK(r >= 253);
    CHECK(g <= 2);
    CHECK(b <= 2);
    UnmapViewOfFile(v2); CloseHandle(h2);

    // 3. Reject NaN payload (gen 9003) -> REFUSED, AND WARP back buffer stays RED (previous LUT preserved)!
    HANDLE h3 = nullptr; DwmHookLutBlob* v3 = nullptr;
    makeSolidSection(9003u, 100, 200, 0u, 8u, 0.0f, 0.0f, 1.0f, true, h3, v3);
    g_monitorHdrStates[0].lutGen[0] = 9003u;
    resetBackBufferGray();
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    CHECK(v3->ackGen == 9003u);
    CHECK(v3->ackStatus == DWM_HOOK_LUT_ACK_REFUSED);
    REQUIRE(ReadCenterPixelBGRA8(dev, dc, bb, r, g, b, a));
    CHECK(r >= 253);
    CHECK(g <= 2);
    CHECK(b <= 2);
    UnmapViewOfFile(v3); CloseHandle(h3);

    // 4. Live clear (lutSize == 0, gen 9004) -> CLEARED, ApplyLUTDirect returns false (no work), pixels stay untouched gray!
    HANDLE h4 = nullptr; DwmHookLutBlob* v4 = nullptr;
    makeSolidSection(9004u, 100, 200, 0u, 0u, 0.0f, 0.0f, 0.0f, false, h4, v4);
    g_monitorHdrStates[0].lutGen[0] = 9004u;
    resetBackBufferGray();
    CHECK_FALSE(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    CHECK(v4->ackGen == 9004u);
    CHECK(v4->ackStatus == DWM_HOOK_LUT_ACK_CLEARED);
    CHECK(GetActiveLutCount() == 0);
    bool hasSdr = true, hasHdr = true;
    HasMonitorLutForModes(100, 200, hasSdr, hasHdr);
    CHECK_FALSE(hasSdr);
    CHECK_FALSE(hasHdr);
    REQUIRE(ReadCenterPixelBGRA8(dev, dc, bb, r, g, b, a));
    CHECK(r >= 126); CHECK(r <= 130);
    CHECK(g >= 126); CHECK(g <= 130);
    CHECK(b >= 126); CHECK(b <= 130);
    UnmapViewOfFile(v4); CloseHandle(h4);
}

TEST_CASE("CP2: ApplyLUTDirect routes identical twins via VidPn identity, cross-checks dims, and demotes stale holders") {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &dev, &fl, &dc)));

    const bool saved25h2 = isWindows11_25h2;
    const int savedNumMons = g_numMonitorHdrStates;
    MonitorHdrState savedMons[16];
    std::memcpy(savedMons, g_monitorHdrStates, sizeof(savedMons));

    struct StateGuard {
        ID3D11Device* d; ID3D11DeviceContext* c;
        bool s25; int sNum; MonitorHdrState sMons[16];
        ~StateGuard() {
            UninitializeStuff();
            ResetContextRouting();
            isWindows11_25h2 = s25;
            g_numMonitorHdrStates = sNum;
            std::memcpy(g_monitorHdrStates, sMons, sizeof(sMons));
            if (c) c->Release();
            if (d) d->Release();
        }
    } sg{ dev, dc, saved25h2, savedNumMons, {} };
    std::memcpy(sg.sMons, savedMons, sizeof(savedMons));

    UninitializeStuff();
    ResetContextRouting();
    isWindows11_25h2 = true;

    std::memset(g_monitorHdrStates, 0, sizeof(g_monitorHdrStates));
    g_numMonitorHdrStates = 2;
    g_monitorHdrStates[0].left = 0;      g_monitorHdrStates[0].top = 0;
    g_monitorHdrStates[0].width = 64;    g_monitorHdrStates[0].height = 64;
    g_monitorHdrStates[0].bpc = 10;      g_monitorHdrStates[0].isHdr = true;
    g_monitorHdrStates[0].adapterLuidLow = 0xAABBCCDDu; g_monitorHdrStates[0].adapterLuidHigh = 0;
    g_monitorHdrStates[0].vidPnSourceId = 0u; g_monitorHdrStates[0].vidPnTargetId = 0x100u;
    g_monitorHdrStates[0].identityValid = true;

    g_monitorHdrStates[1].left = 2560;   g_monitorHdrStates[1].top = 0;
    g_monitorHdrStates[1].width = 64;    g_monitorHdrStates[1].height = 64;
    g_monitorHdrStates[1].bpc = 10;      g_monitorHdrStates[1].isHdr = true;
    g_monitorHdrStates[1].adapterLuidLow = 0xAABBCCDDu; g_monitorHdrStates[1].adapterLuidHigh = 0;
    g_monitorHdrStates[1].vidPnSourceId = 1u; g_monitorHdrStates[1].vidPnTargetId = 0x200u;
    g_monitorHdrStates[1].identityValid = true;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* bb = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &bb)));
    td.Width = 32; td.Height = 32;
    ID3D11Texture2D* bbWrongSize = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &bbWrongSize)));
    struct BbGuard { ID3D11Texture2D* a; ID3D11Texture2D* b; ~BbGuard() { if (a) a->Release(); if (b) b->Release(); } } bbg{ bb, bbWrongSize };

    void* fakeCtxRight = reinterpret_cast<void*>(0x10002000ull);
    void* fakeCtxLeft  = reinterpret_cast<void*>(0x10001000ull);
    void* fakeCtxStale = reinterpret_cast<void*>(0x10009000ull);
    void* fakeCtxWrong = reinterpret_cast<void*>(0x10008000ull);

    // Pre-seed a stale holder on (2560, 0) to verify CTXPOS_IDENTITY demotes it.
    CacheContextPositionEx(fakeCtxStale, 2560, 0, CTXPOS_ORDER);

    // 1. Present RIGHT twin FIRST -> must land on (2560, 0) via CTXPOS_IDENTITY and demote fakeCtxStale!
    MonitorVidPnIdentity idRight = { 0xAABBCCDDu, 0, 1u, 0x200u, true, true };
    ApplyLUTDirect(fakeCtxRight, bb, nullptr, 0, &idRight);

    // 2. Present LEFT twin SECOND -> must land on (0, 0) via CTXPOS_IDENTITY.
    MonitorVidPnIdentity idLeft = { 0xAABBCCDDu, 0, 0u, 0x100u, true, true };
    ApplyLUTDirect(fakeCtxLeft, bb, nullptr, 0, &idLeft);

    // 3. Mismatched back-buffer size (32x32 vs 64x64) -> MUST NOT accept CTXPOS_IDENTITY!
    ApplyLUTDirect(fakeCtxWrong, bbWrongSize, nullptr, 0, &idLeft);

    bool foundRightId = false, foundLeftId = false, staleDemoted = false, wrongRejected = false;
    for (int i = 0; i < g_numContextPosCache; i++) {
        if (g_contextPosCache[i].context == fakeCtxRight) {
            CHECK(g_contextPosCache[i].left == 2560);
            CHECK(g_contextPosCache[i].top == 0);
            foundRightId = (g_contextPosCache[i].method == CTXPOS_IDENTITY && !g_contextPosCache[i].provisional);
        }
        if (g_contextPosCache[i].context == fakeCtxLeft) {
            CHECK(g_contextPosCache[i].left == 0);
            CHECK(g_contextPosCache[i].top == 0);
            foundLeftId = (g_contextPosCache[i].method == CTXPOS_IDENTITY && !g_contextPosCache[i].provisional);
        }
        if (g_contextPosCache[i].context == fakeCtxStale) {
            staleDemoted = (g_contextPosCache[i].method == CTXPOS_PROVISIONAL && g_contextPosCache[i].provisional);
        }
        if (g_contextPosCache[i].context == fakeCtxWrong) {
            wrongRejected = (g_contextPosCache[i].method != CTXPOS_IDENTITY);
        }
    }
    CHECK(foundRightId);
    CHECK(foundLeftId);
    CHECK(staleDemoted);
    CHECK(wrongRejected);
}

TEST_CASE("CP2: TDH-verified DxgKrnl ETW parser and bypass classifier distinguish primary, MPO, and iFlip accurately") {
    DwmEtwSnapshot snap;

    // 1. Event 266 v3 (IndependentFlip): +0 hContext(8), +8 SubmitSeq(4), +12 VidPnSourceId(4)
    uint8_t ev266[16] = {};
    uint32_t src2 = 2u;
    std::memcpy(ev266 + 12, &src2, 4);
    EtwProcessEventPayload(DwmEtwProviderKind::Dxgkrnl, 266, ev266, sizeof(ev266), 2000u, snap);
    REQUIRE(snap.sources.size() == 1u);
    CHECK(snap.sources[0].vidPnSourceId == 2u);
    CHECK(snap.sources[0].directFlips == 1u);
    CHECK(snap.sources[0].mpoFlips == 0u);

    // 2. Event 259 v3 (MMIOFlipMultiPlaneOverlay): LayerIndex=0 -> primary composed flip (NOT MPO!)
    uint8_t ev259[112] = {};
    uint64_t adapterA = 0xFFFF800011223344ull;
    uint32_t src1 = 1u, layer0 = 0u, layer1 = 1u, enabled = 1u;
    std::memcpy(ev259 + 0, &adapterA, 8);
    std::memcpy(ev259 + 8, &src1, 4);
    std::memcpy(ev259 + 12, &layer0, 4);
    std::memcpy(ev259 + 108, &enabled, 4);
    EtwProcessEventPayload(DwmEtwProviderKind::Dxgkrnl, 259, ev259, sizeof(ev259), 2050u, snap);
    REQUIRE(snap.sources.size() == 2u);
    CHECK(snap.sources[1].adapterKey == adapterA);
    CHECK(snap.sources[1].composedFlips == 1u);
    CHECK(snap.sources[1].mpoFlips == 0u);

    // 3. Event 259 v3 with LayerIndex=1, Enabled=1 -> secondary MPO plane!
    std::memcpy(ev259 + 12, &layer1, 4);
    EtwProcessEventPayload(DwmEtwProviderKind::Dxgkrnl, 259, ev259, sizeof(ev259), 2100u, snap);
    CHECK(snap.sources[1].mpoFlips == 1u);

    // 4. Event 252 v0 (FlipMultiPlaneOverlay): +0 VidPnSourceId(4), +4 LayerIndex(4), +8 Enabled(4)
    uint8_t ev252[12] = {};
    std::memcpy(ev252 + 0, &src1, 4);
    std::memcpy(ev252 + 4, &layer1, 4);
    std::memcpy(ev252 + 8, &enabled, 4);
    EtwProcessEventPayload(DwmEtwProviderKind::Dxgkrnl, 252, ev252, sizeof(ev252), 2120u, snap);
    CHECK(snap.sources[1].mpoFlips == 2u);

    // 5. Event 116 v0 (MMIOFlip) on a second GPU adapter (same VidPnSourceId=1) creates a distinct slot!
    uint8_t ev116[12] = {};
    uint64_t adapterB = 0xFFFF800055667788ull;
    std::memcpy(ev116 + 0, &adapterB, 8);
    std::memcpy(ev116 + 8, &src1, 4);
    EtwProcessEventPayload(DwmEtwProviderKind::Dxgkrnl, 116, ev116, sizeof(ev116), 2130u, snap);
    REQUIRE(snap.sources.size() == 3u);
    CHECK(snap.sources[2].adapterKey == adapterB);
    CHECK(snap.sources[2].mmioFlips == 1u);

    // 6. ClassifyDwmBypass: iFlip active + stalled hook -> bypassSuspected == true!
    DwmHookMonitorTelemetry tel = {};
    tel.presentCount = 50u;
    tel.lastTickMs = 100u;   // stale
    DwmBypassVerdict v1 = ClassifyDwmBypass(&snap.sources[0], &tel, 0u, true, true, 2200u, 1500u);
    CHECK(v1.active);
    CHECK(v1.bypassSuspected);
    CHECK(v1.mode == DwmPresentMode::IndependentFlip);

    // 7. VRR passthrough intentionally active -> bypassSuspected == false!
    tel.bypassFlags = DWM_HOOK_BYPASS_VRR_SUSPEND;
    DwmBypassVerdict v2 = ClassifyDwmBypass(&snap.sources[0], &tel, 0u, true, true, 2200u, 1500u);
    CHECK_FALSE(v2.bypassSuspected);

    // 8. Hardware-protected DRM surface -> HardwareProtected, bypassSuspected == false!
    tel.bypassFlags = DWM_HOOK_BYPASS_PROTECTED;
    DwmBypassVerdict v3 = ClassifyDwmBypass(&snap.sources[0], &tel, 0u, true, true, 2200u, 1500u);
    CHECK_FALSE(v3.bypassSuspected);
    CHECK(v3.mode == DwmPresentMode::HardwareProtected);

    // 9. Hook Present advancing -> Composed, bypassSuspected == false!
    tel.bypassFlags = DWM_HOOK_BYPASS_NONE;
    tel.lastTickMs = 2190u;
    DwmBypassVerdict v4 = ClassifyDwmBypass(&snap.sources[0], &tel, 12u, true, true, 2200u, 1500u);
    CHECK_FALSE(v4.bypassSuspected);
    CHECK(v4.mode == DwmPresentMode::Composed);

    // 10. MPO secondary plane active + stalled hook -> MpoDirect + bypassSuspected!
    tel.lastTickMs = 100u;
    DwmBypassVerdict v5 = ClassifyDwmBypass(&snap.sources[1], &tel, 0u, true, true, 2200u, 1500u);
    CHECK(v5.bypassSuspected);
    CHECK(v5.mode == DwmPresentMode::MpoDirect);
}

TEST_CASE("CP2: Host hot-LUT delivery ack/abandon state guards and pre-lock .cube validation") {
    struct Cp2TempFile {
        std::wstring path;
        explicit Cp2TempFile(const wchar_t* tag) {
            wchar_t tmp[MAX_PATH] = {};
            REQUIRE(GetTempPathW(MAX_PATH, tmp) > 0);
            path = std::wstring(tmp) + L"dlut_cp2_" + tag + L"_" + std::to_wstring(GetCurrentProcessId()) + L".cube";
        }
        ~Cp2TempFile() { _wremove(path.c_str()); }
    };

    // 1. Zero / untracked generation queries and abandon calls are safe, lock-free-friendly no-ops.
    CHECK(DwmHookLutAckStatus(0, 0, false, 0u) == DWM_HOOK_LUT_ACK_NONE);
    CHECK(DwmHookLutAckStatus(0, 0, true, 0u) == DWM_HOOK_LUT_ACK_NONE);
    CHECK(DwmHookLutAckStatus(100, 200, false, 999999u) == DWM_HOOK_LUT_ACK_NONE);

    CHECK_FALSE(AbandonDwmHookLutDelivery(0, 0, false, 0u));
    CHECK_FALSE(AbandonDwmHookLutDelivery(100, 200, false, 1u));
    CHECK_FALSE(AbandonDwmHookLutDelivery(100, 200, true, 999999u));
    CHECK_FALSE(DwmHookLutVerdictPending());
    CHECK_FALSE(DwmHookLutFallbackOwed());
    CHECK_FALSE(TakeDwmHookLutFallback());

    // 2. DeliverDwmHookLutLive validates .cube existence, syntax, and finite bounds outside the lock before touching IPC.
    std::wstring why;
    uint32_t gen = 123u;
    Cp2TempFile missing(L"missing");
    CHECK_FALSE(DeliverDwmHookLutLive(0, 0, false, missing.path, &why, &gen));
    CHECK(gen == 0u);
    CHECK(why.find(L"could not be parsed") != std::wstring::npos);

    Cp2TempFile badCube(L"bad");
    {
        std::ofstream f(badCube.path, std::ios::binary | std::ios::trunc);
        f << "LUT_3D_SIZE 2\n0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1e9 0 1\n0 1 1\n1 1 1\n";
    }
    gen = 456u;
    why.clear();
    CHECK_FALSE(DeliverDwmHookLutLive(0, 0, false, badCube.path, &why, &gen));
    CHECK(gen == 0u);
    CHECK_FALSE(why.empty());

    // 3. Valid 2x2x2 .cube and empty-path clear fail cleanly at the shared-memory gate without mutating pending/fallback state.
    Cp2TempFile goodCube(L"good");
    {
        std::ofstream f(goodCube.path, std::ios::binary | std::ios::trunc);
        f << "LUT_3D_SIZE 2\n";
        for (int b = 0; b < 2; b++)
            for (int g = 0; g < 2; g++)
                for (int r = 0; r < 2; r++)
                    f << r << " " << g << " " << b << "\n";
    }
    gen = 789u;
    why.clear();
    CHECK_FALSE(DeliverDwmHookLutLive(0, 0, false, goodCube.path, &why, &gen));
    CHECK(gen == 0u);
    CHECK(why == L"no shared memory");

    gen = 321u;
    why.clear();
    CHECK_FALSE(DeliverDwmHookLutLive(0, 0, true, L"", &why, &gen));
    CHECK(gen == 0u);
    CHECK(why == L"no shared memory");
    CHECK_FALSE(DwmHookLutVerdictPending());
    CHECK_FALSE(DwmHookLutFallbackOwed());
}
