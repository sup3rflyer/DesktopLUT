// The DWM hook's FALD layer on WARP — dwm_hook/hook_fald.cpp compiled into this exe as the DLL builds it
// (DesktopLUT.Tests.vcxproj: DLUT_HOOK_TESTING = the test seams, no host events, a %TEMP% log), driven the way
// hook_render.cpp RenderLUT drives it with no LUT and no tone map: FaldAcquire -> FaldSetLiveSettings -> FaldUpdateClean
// (the present's dirty rects) -> the clean copy into the intermediate -> FaldRun into the back buffer -> FaldReturn.
// Cases: the change-driven path against the full path, the core governor's held run, the panel clock against the overlay
// and its own change-driven path, the frame-changed word, the always-on core against the overlay's.
// (Until 2026-11-12 this file also held the hook's flank-fade cases, compared with the overlay's fade dumps: tag
// archive/fald-flank-fade.)
// Opt-in: FALD_TEST_FADE_DIR (the cells; the variable keeps its historical name), FALD_TEST_CORE2_DIR (the core case);
// without them those cases report SKIPPED. Always on (end of file): the hook against the overlay on a synthetic panel —
// both paths, the panel clock on a set time, the frame-changed word, a held run, NaN / +Inf pixels, the fused star graph
// against the separate sweeps (both hosts), the starfield's AUTO tuning and its line rule across a zone border.
#include "doctest.h"
#include "../dwm_hook/hook_fald.h"
#include "../shared/fald_core_governor.h"   // g_faldCoreHoldOverride (the held-run case)
#include "fald_pass_probe.h"                // which passes a present ran (the "did not run" pins)
#include "../shared/fald_core_mode.h"       // the always-on core's modes (the cases run C and KC5)

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string HookEnv(const char* name) {
    char buf[1024] = {};
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return (n > 0 && n < sizeof(buf)) ? std::string(buf, n) : std::string();
}

bool ReadAll(const std::string& path, std::vector<unsigned char>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

std::wstring OwnerPanelPath(const wchar_t* rel) {
    // beside this checkout (a worktree) or in the main checkout
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    for (int up = 0; up < 8; up++) {
        const size_t s = dir.find_last_of(L"\\/");
        if (s == std::wstring::npos) break;
        dir.resize(s);
        const std::wstring cand = dir + L"\\" + rel;
        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return cand;
    }
    const std::wstring main = std::wstring(L"H:\\Projects\\DesktopLUT\\") + rel;
    return GetFileAttributesW(main.c_str()) != INVALID_FILE_ATTRIBUTES ? main : std::wstring();
}

struct HookWarp {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ic = nullptr;
    bool ok = false;
    HookWarp() {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic))) return;
        ok = FaldInitShaders(dev, ic);   // the hook's own init (compiles the layer's core + feature shaders, as at attach)
    }
    ~HookWarp() {
        FaldReleaseAll();
        FaldReleaseShaders();
        if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); }
        if (dev) dev->Release();
    }
};

std::vector<unsigned char> ReadBackTex(ID3D11Device* dev, ID3D11DeviceContext* ic, ID3D11Texture2D* t) {
    std::vector<unsigned char> out;
    if (!t) return out;
    D3D11_TEXTURE2D_DESC d; t->GetDesc(&d);
    const unsigned bpp = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : d.Format == DXGI_FORMAT_R32G32_FLOAT ? 8u : 4u;
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return out;
    ic->CopyResource(st, t);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ic->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        out.resize((size_t)d.Width * d.Height * bpp);
        for (UINT y = 0; y < d.Height; y++)
            std::memcpy(out.data() + (size_t)y * d.Width * bpp, (const unsigned char*)m.pData + (size_t)y * m.RowPitch, (size_t)d.Width * bpp);
        ic->Unmap(st, 0);
    }
    st->Release();
    return out;
}

std::vector<unsigned char> ReadBackBuf(ID3D11Device* dev, ID3D11DeviceContext* ic, ID3D11Buffer* b) {
    std::vector<unsigned char> out;
    if (!b) return out;
    D3D11_BUFFER_DESC d; b->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; d.StructureByteStride = 0;
    ID3D11Buffer* st = nullptr;
    if (FAILED(dev->CreateBuffer(&d, nullptr, &st))) return out;
    ic->CopyResource(st, b);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ic->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        out.assign((const unsigned char*)m.pData, (const unsigned char*)m.pData + d.ByteWidth);
        ic->Unmap(st, 0);
    }
    st->Release();
    return out;
}

// One monitor's presents through the hook layer (position 0,0), the back buffer standing for DWM's.
struct HookMonitor {
    HookWarp& w;
    unsigned W, H;
    bool hdr, star;
    ID3D11Texture2D* back = nullptr;
    ID3D11RenderTargetView* backRTV = nullptr;
    ID3D11SamplerState* foreignSampler = nullptr;   // POINT/WRAP sampler left on CS s0 to catch passes that forget CSSetSamplers
    std::vector<unsigned char> frame;   // the frame DWM composed for this present
    HookMonitor(HookWarp& warp, unsigned width, unsigned height, bool isHdr, bool starOn)
        : w(warp), W(width), H(height), hdr(isHdr), star(starOn) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(w.dev->CreateTexture2D(&d, nullptr, &back))) w.dev->CreateRenderTargetView(back, nullptr, &backRTV);
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        w.dev->CreateSamplerState(&sd, &foreignSampler);
    }
    ~HookMonitor() { if (foreignSampler) foreignSampler->Release(); if (backRTV) backRTV->Release(); if (back) back->Release(); }
    bool Load(const std::string& path) {
        if (!ReadAll(path, frame) || frame.size() != (size_t)W * H * 8u) return false;
        return true;
    }
    // One present. newContent: DWM composed a new frame (one full-frame dirty rect); false = a present with no dirty rect.
    // Returns the run's state; out / fields are read only when asked.
    struct Result { bool ran = false, partial = false; uint32_t word75 = 0xFFFFFFFFu; std::string err;
                    unsigned int coreGovState = 0; unsigned long long heldRuns = 0;
                    unsigned long long clockElapsed = 0; bool clockSeeded = false, lastPartial = false;
                    // the fast paths' state after the run (hook_fald.h test seams): the held runs' kept rects, the run's kind,
                    // whether the intermediate exists, which conv variants' tables / the tune scratch exist, the tuner's state
                    unsigned int heldRectCount = 0, runKind = 0, convVariantsBuilt = 0, convTuneState = 0, convSo = 0;
                    bool hasIntermediate = false, hasTuneScratch = false; };
    const DwmHookFaldTuning* tuning = nullptr;   // the shared config's tuning tail (LED lag, the refresh period); null = none
    // The caller's "the frame changed everywhere" word (hook_fald.h FaldRun frameChanged: the dynamic tone map's peak
    // moved): a 16-byte buffer as the smoothing pass writes, (4, moved, 0, 0); null = a static pass. With
    // `intermediateWhole` the WHOLE frame goes into the intermediate on a partial present (what the LUT pass's indirect
    // full-frame draw does when the peak moved), instead of the rects alone.
    ID3D11Buffer* frameChangedBuf = nullptr;
    bool intermediateWhole = false;
    // The frame as the LUT / tone-map pass would leave it in the intermediate (null = the clean copy itself, no pass): on
    // a partial present its rects go in (or the whole of it with intermediateWhole), on a full one the whole of it.
    const std::vector<unsigned char>* intermediateFrame = nullptr;
    unsigned int coreMode = 0;   // the always-on core's mode (faldFlags bits 16-19; shared/fald_core_mode.h): 0 C, 4 KC5
    unsigned int debugMode = 0;  // the layer's debug view (faldFlags bits 4-7; 9 = the starfield's zone map)
    // No LUT / tone map pass at all (hook_render.cpp's useCleanAsSource): the layer reads the clean copy itself and nothing
    // is written into the intermediate (false = the copy into the intermediate, as before).
    bool cleanSource = false;
    unsigned int convHint = 0;   // the host's cached conv variant + 1 (faldFlags bits 20-23; 0 = none)
    // rects: this present's dirty rects (the frame already edited inside them); null = a full-frame rect (new content) or none
    Result Present(bool newContent, bool readCB, const std::vector<RECT>* rects = nullptr) {
        Result r;
        // DWM composes only the dirty rects into its back buffer (elsewhere it holds the previous output); with rects, the
        // stand-in gets exactly those regions of the frame
        if (newContent && !rects) w.ic->UpdateSubresource(back, 0, nullptr, frame.data(), W * 8u, 0);
        else if (rects)
            for (const RECT& rc : *rects) {
                if (rc.right <= rc.left || rc.bottom <= rc.top) continue;
                D3D11_BOX box = { (UINT)rc.left, (UINT)rc.top, 0, (UINT)rc.right, (UINT)rc.bottom, 1 };
                w.ic->UpdateSubresource(back, 0, &box, frame.data() + ((size_t)rc.top * W + (size_t)rc.left) * 8u, W * 8u, 0);
            }
        FaldMonitor* m = FaldAcquire(0, 0, hdr, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!m) { r.err = "FaldAcquire: no layer"; return r; }
        FaldSetLiveSettings(m, debugMode, 0, star, tuning, 0, 0, false, coreMode, convHint);
        RECT full = { 0, 0, (LONG)W, (LONG)H };
        const RECT* rc = rects ? rects->data() : (newContent ? &full : nullptr);
        const int nrc = rects ? (int)rects->size() : (newContent ? 1 : 0);
        if (!FaldUpdateClean(m, back, rc, nrc)) {
            FaldReturn(m);
            FaldMarkStale(0, 0);
            r.err = "unprimed";
            return r;
        }
        // no LUT, no tone map (RenderLUT): the whole clean copy into the intermediate, or this present's rects only on the
        // change-driven path (hook_render.cpp)
        const bool partial = FaldPlanPartial(m, 0x9E3779B97F4A7C15ull);
        const std::vector<unsigned char>* inter = intermediateFrame;
        if (cleanSource) {}                  // nothing into the intermediate: every pass reads the clean copy
        else if (partial && intermediateWhole && inter) w.ic->UpdateSubresource(FaldIntermediateTexture(m), 0, nullptr, inter->data(), W * 8u, 0);
        else if (partial) {
            for (int i = 0; i < nrc; i++) {
                if (rc[i].right <= rc[i].left || rc[i].bottom <= rc[i].top) continue;
                D3D11_BOX box = { (UINT)rc[i].left, (UINT)rc[i].top, 0, (UINT)rc[i].right, (UINT)rc[i].bottom, 1 };
                if (inter) w.ic->UpdateSubresource(FaldIntermediateTexture(m), 0, &box, inter->data() + ((size_t)rc[i].top * W + (size_t)rc[i].left) * 8u, W * 8u, 0);
                else w.ic->CopySubresourceRegion(FaldIntermediateTexture(m), 0, (UINT)rc[i].left, (UINT)rc[i].top, 0, FaldCleanTexture(m), 0, &box);
            }
        } else if (inter) w.ic->UpdateSubresource(FaldIntermediateTexture(m), 0, nullptr, inter->data(), W * 8u, 0);
        else w.ic->CopyResource(FaldIntermediateTexture(m), FaldCleanTexture(m));
        r.partial = partial;
        // Simulate a foreign DWM compute sampler left on CS s0 so any hook compute pass that samples without CSSetSamplers fails loudly.
        if (foreignSampler) w.ic->CSSetSamplers(0, 1, &foreignSampler);
#ifdef FALD_RUN_HAS_CLEAN_SOURCE
        r.ran = FaldRun(m, backRTV, newContent, 0x9E3779B97F4A7C15ull, frameChangedBuf, 4u, cleanSource);   // hook_render.cpp's key for "no LUT pass"
#elif defined(FALD_RUN_HAS_FRAME_CHANGED)
        r.ran = FaldRun(m, backRTV, newContent, 0x9E3779B97F4A7C15ull, frameChangedBuf, 4u);   // hook_render.cpp's key for "no LUT pass"
#elif defined(FALD_RUN_HAS_FRAME_KEY)
        r.ran = FaldRun(m, backRTV, newContent, 0x9E3779B97F4A7C15ull);   // hook_render.cpp's key for "no LUT pass"
#else
        r.ran = FaldRun(m, backRTV, newContent);
#endif
#ifdef FALD_RUN_HAS_FRAME_KEY
        r.coreGovState = FaldTestCoreGovState(m);
        r.heldRuns = FaldTestHeldRuns(m);
        r.clockElapsed = FaldTestClockElapsed(m);
        r.clockSeeded = FaldTestClockSeeded(m);
        r.lastPartial = FaldTestLastPartial(m);
#endif
#ifdef FALD_RUN_HAS_CLEAN_SOURCE
        r.heldRectCount = FaldTestHeldRectCount(m);
        r.runKind = FaldTestLastRunKind(m);
        r.hasIntermediate = FaldTestHasIntermediate(m);
        r.convVariantsBuilt = FaldTestConvVariantsBuilt(m);
        r.hasTuneScratch = FaldTestHasTuneScratch(m);
        r.convTuneState = FaldTestConvTuneState(m);
        r.convSo = FaldTestConvSo(m);
#endif
        if (!r.ran) w.ic->CopyResource(back, cleanSource ? FaldCleanTexture(m) : FaldIntermediateTexture(m));
        if (readCB) {
            const std::vector<unsigned char> cb = ReadBackBuf(w.dev, w.ic, FaldTestCB(m));
            if (cb.size() >= 76 * 4) std::memcpy(&r.word75, cb.data() + 75 * 4, 4);
        }
        FaldReturn(m);
        w.ic->Flush();
        return r;
    }
};

std::string HookFnvLine(const std::vector<unsigned char>& b) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : b) { h ^= c; h *= 1099511628211ull; }
    char buf[64];
    snprintf(buf, sizeof(buf), "%zu %016llx", b.size(), (unsigned long long)h);
    return buf;
}

struct Staged {
    std::string root;   // what FaldLoadPanelFiles is given (it reads <root>\fald\*.bin)
    bool ok = false;
    Staged(const std::wstring& panel, bool hdr) {
        char tmp[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, tmp);
        root = std::string(tmp) + "dlut_hook_fald_test_" + std::to_string(GetCurrentProcessId());
        CreateDirectoryA(root.c_str(), nullptr);
        const std::string dir = root + "\\fald";
        CreateDirectoryA(dir.c_str(), nullptr);
        // one file per test: whatever an earlier case left is removed
        DeleteFileA((dir + "\\0_0.bin").c_str());
        DeleteFileA((dir + "\\0_0_hdr.bin").c_str());
        const std::string dst = dir + (hdr ? "\\0_0_hdr.bin" : "\\0_0.bin");
        std::wstring dstW(dst.begin(), dst.end());
        ok = CopyFileW(panel.c_str(), dstW.c_str(), FALSE) != FALSE;
    }
    ~Staged() {
        DeleteFileA((root + "\\fald\\0_0.bin").c_str());
        DeleteFileA((root + "\\fald\\0_0_hdr.bin").c_str());
        RemoveDirectoryA((root + "\\fald").c_str());
        RemoveDirectoryA(root.c_str());
    }
};

}  // namespace

// The flags word's trip host -> DLL: dwm_inject.cpp packs the settings, hook_render.cpp RenderLUT unpacks them for
// FaldSetLiveSettings. Bits 8-10 (the removed flank fade's) are never set by this host.
TEST_CASE("FALD hook: faldFlags keeps every field in its bits, the removed fade's bits 8-10 clear") {
    for (int star = 0; star < 2; star++)
        for (int ped = 0; ped < 2; ped++)
            for (uint32_t dbg = 0; dbg <= 9; dbg++)
                for (int force = 0; force < 2; force++) {
                    const uint32_t w = DwmHookFaldPackCore2(DwmHookFaldPack(1, dbg, ped, star, force), FALD_CORE_MODE_KC5);
                    CHECK(DwmHookFaldEnabled(w) == 1);
                    CHECK(DwmHookFaldDebugMode(w) == dbg);
                    CHECK(DwmHookFaldPedMode(w) == ped);
                    CHECK(DwmHookFaldStar(w) == star);
                    CHECK(DwmHookFaldCoreForce(w) == force);
                    CHECK(DwmHookFaldCoreMode(w) == FALD_CORE_MODE_KC5);
                    CHECK((w & 0x00000700u) == 0u);
                }
}

// The change-driven path in the hook (hook_fald.h FaldPlanPartial; shared/fald_change.h): presents with small dirty rects
// after a full one, the layer run twice over the same sequence — once with the path forced off, once by its rules — and
// the back buffer compared present for present (the overlay's case holds every field). The intermediate receives only the
// rects on the partial path, as hook_render.cpp draws.
TEST_CASE("FALD hook: the change-driven path equals the full path present for present (WARP; FALD_TEST_FADE_DIR)") {
    const std::string cells = HookEnv("FALD_TEST_FADE_DIR");
    if (cells.empty()) { MESSAGE("SKIPPED (local fixture absent): FALD_TEST_FADE_DIR not set"); return; }
    const std::wstring C = OwnerPanelPath(L"DLC\\results\\fald_candidate_2026-10-09\\candidate_C_fade3_only.bin");
    REQUIRE_FALSE(C.empty());
    struct Step { RECT rc; uint16_t value; const char* what; };
    const Step steps[] = {
        { { 1000, 1500, 1040, 1530 }, 0x0400, "a dark 40 x 30 patch: no drive moves" },
        { { 300, 300, 500, 500 }, 0x3C00, "a 200 x 200 white patch: drives move" },
        { { 0, 0, 1, 1 }, 0x0000, "the kick pixel (no content change)" },
        { { 300, 300, 500, 500 }, 0x0000, "the white patch to black" },
        { { 2000, 1000, 2002, 1002 }, 0x3C00, "a 2 x 2 white speck" },
    };
    // the always-on core (shared/fald_core_mode.h): C (the core off) and KC5 (the default, stateless: the path reuses its fields)
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
    for (int star = 0; star < 2; star++) {
        std::vector<std::vector<unsigned char>> outs[2];
        int partialPresents = 0;
        for (int forced = 0; forced < 2; forced++) {
            g_faldPartialOverride = forced == 0 ? 0 : -1;
            HookWarp w;
            REQUIRE(w.ok);
            Staged staged(C, true);
            REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
            HookMonitor hm(w, 3840, 2160, true, star != 0);
                hm.coreMode = coreMode;
            REQUIRE(hm.Load(cells + "/n7_lamp.rgba16f"));
            HookMonitor::Result r;
            for (int i = 0; i < 3; i++) { r = hm.Present(true, false); if (r.ran) break; }   // primed on the first full present
            REQUIRE_MESSAGE(r.ran, r.err);
            outs[forced].push_back(ReadBackTex(w.dev, w.ic, hm.back));
            for (const Step& s : steps) {
                for (LONG y = s.rc.top; y < s.rc.bottom; y++)
                    for (LONG x = s.rc.left; x < s.rc.right; x++)
                        for (int c = 0; c < 3; c++) std::memcpy(&hm.frame[((size_t)y * 3840 + x) * 8 + c * 2], &s.value, 2);
                std::vector<RECT> rects = { s.rc };
                r = hm.Present(true, false, &rects);
                REQUIRE_MESSAGE(r.ran, std::string(s.what) << ": " << r.err);
                if (forced == 1 && r.partial) partialPresents++;
                outs[forced].push_back(ReadBackTex(w.dev, w.ic, hm.back));
            }
            g_faldPartialOverride = -1;
        }
        REQUIRE(outs[0].size() == outs[1].size());
        for (size_t i = 0; i < outs[0].size(); i++)
            CHECK_MESSAGE(outs[0][i] == outs[1][i], "core mode " << coreMode << " star " << star << ": present " << i << " differs between the full and the change-driven path");
        CHECK_MESSAGE(partialPresents == (int)(sizeof(steps) / sizeof(steps[0])), "core mode " << coreMode << " star " << star << ": every present after the first should be partial (" << partialPresents << ")");
    }
}

#ifdef FALD_RUN_HAS_FRAME_KEY
// The core governor's cap in the hook (shared/fald_core_governor.h): a held run keeps the entry's fields, reproduces the
// full run's output on the same frame, corrects a new frame with the old fields, and leaves no residue — the full run
// after it equals a fresh entry's full run on the same frames.
TEST_CASE("FALD hook: a held run (the core governor's cap) keeps the fields and corrects the new frame with them (WARP; FALD_TEST_FADE_DIR)") {
    const std::string cells = HookEnv("FALD_TEST_FADE_DIR");
    if (cells.empty()) { MESSAGE("SKIPPED (local fixture absent): FALD_TEST_FADE_DIR not set"); return; }
    const std::wstring ODD = std::wstring(cells.begin(), cells.end()) + L"\\odd_panel.bin";
    const int saved = g_faldCoreHoldOverride;
    auto present = [&](HookMonitor& hm) {
        HookMonitor::Result r;
        for (int i = 0; i < 3; i++) { r = hm.Present(true, false); if (r.ran || r.err != "unprimed") break; }
        REQUIRE_MESSAGE(r.ran, r.err);
        return r;
    };
    auto whitePatch = [](std::vector<unsigned char>& f) {   // a 200 x 200 white patch (FP16 1.0 = 0x3C00, little-endian)
        for (int y = 100; y < 300; y++)
            for (int x = 100; x < 300; x++)
                for (int c = 0; c < 3; c++) { f[((size_t)y * 1366 + x) * 8 + c * 2] = 0x00; f[((size_t)y * 1366 + x) * 8 + c * 2 + 1] = 0x3C; }
    };
    std::vector<unsigned char> fullA, heldB, fullB, refB;
    {
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(ODD, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, 1366, 768, true, false);
        REQUIRE(hm.Load(cells + "/x_odd1366.rgba16f"));
        g_faldCoreHoldOverride = 0;
        HookMonitor::Result r = present(hm);                   // full (primed)
        CHECK(r.heldRuns == 0ull);
        fullA = ReadBackTex(w.dev, w.ic, hm.back);
        g_faldCoreHoldOverride = 1;
        r = present(hm);                                       // held on the same frame: the same output
        CHECK(r.heldRuns == 1ull);
        CHECK(ReadBackTex(w.dev, w.ic, hm.back) == fullA);
        whitePatch(hm.frame);
        r = present(hm);                                       // held on the new frame: A's fields, B's picture
        CHECK(r.heldRuns == 2ull);
        heldB = ReadBackTex(w.dev, w.ic, hm.back);
        CHECK(heldB != fullA);
        g_faldCoreHoldOverride = 0;
        r = present(hm);                                       // the full run after: B's fields
        CHECK(r.heldRuns == 2ull);
        CHECK(r.coreGovState == 1u);                           // Running (the seam held, not the governor)
        fullB = ReadBackTex(w.dev, w.ic, hm.back);
        CHECK(fullB != heldB);
    }
    {   // no residue: a fresh entry's full runs on A then B give the same B
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(ODD, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, 1366, 768, true, false);
        REQUIRE(hm.Load(cells + "/x_odd1366.rgba16f"));
        present(hm);
        whitePatch(hm.frame);
        present(hm);
        refB = ReadBackTex(w.dev, w.ic, hm.back);
    }
    REQUIRE(!fullB.empty());
    CHECK(fullB == refB);
    g_faldCoreHoldOverride = saved;
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// The panel clock (LED lag mode 3, shared/fald_temporal.h) in the hook's layer, present for present: the hook's full path
// against the overlay's (src/fald.cpp on its own WARP device: the reference tests/test_fald_clock_gate.cpp holds to main),
// and the hook's change-driven path against its full path. A SCHEDULED k sequence as the overlay's gate (the hook's
// tuning admits refresh periods below 1000 ms: 900 here, on the odd 1366 x 768 panel so three runs fit a period).
// (2026-10-22: the clock pass's B_true map went into round 0's slot while round 1's convolution read round 1's.)
// ---------------------------------------------------------------------------------------------------------------------
#include "../src/fald.h"          // the overlay's layer (FALD_RUN_HAS_RECTS: the change-driven path is built)
#include "../src/types.h"
#include "../src/globals.h"
#include "../shared/fald_temporal.h"
#ifdef FALD_RUN_HAS_RECTS

namespace {

long long HkQpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
long long HkQpcFreq() { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }
void HkWaitUntil(long long targetQpc) {
    const long long f = HkQpcFreq();
    for (;;) {
        const long long now = HkQpc();
        if (now >= targetQpc) return;
        if ((double)(targetQpc - now) * 1000.0 / (double)f > 3.0) Sleep(1); else YieldProcessor();
    }
}
struct HkStep { int k; RECT rc; uint16_t value; bool newContent, fullRect; const char* what; };
const HkStep kClockSteps[] = {
    { 0, { 0, 0, 0, 0 }, 0, true, true, "the first frame: the seeding run" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still (settle)" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still (settle)" },
    { 2, { 200, 150, 600, 450 }, 0x3C00, true, true, "a new frame (a white block)" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still" },
    { 1, { 300, 500, 340, 530 }, 0x0400, true, false, "a dark 40 x 30 patch" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still" },
    { 3, { 200, 150, 600, 450 }, 0x0000, true, true, "a new frame after three refreshes (the block black)" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still" },
    { 2, { 0, 0, 0, 0 }, 0, false, false, "still after two refreshes" },
    { 1, { 100, 100, 300, 300 }, 0x3C00, true, false, "a 200 x 200 white patch" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still" },
    { 1, { 700, 500, 702, 502 }, 0x3C00, true, false, "a 2 x 2 white speck" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still" },
    { 1, { 0, 0, 0, 0 }, 0, false, false, "still" },
};
const int kClockStepCount = (int)(sizeof(kClockSteps) / sizeof(kClockSteps[0]));
const float kClockPeriodMs = 900.0f;
const int kClockW = 1366, kClockH = 768;

void HkPatch(std::vector<unsigned char>& f, const RECT& rc, uint16_t value) {
    for (LONG y = rc.top; y < rc.bottom; y++)
        for (LONG x = rc.left; x < rc.right; x++)
            for (int c = 0; c < 3; c++) std::memcpy(&f[((size_t)y * kClockW + x) * 8 + c * 2], &value, 2);
}

// The overlay's layer in mode 3 on its own WARP device (the reference of the hook's output).
struct OverlayClockRef {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ic = nullptr; ID3D11VertexShader* vs = nullptr;
    ID3D11Texture2D* target = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    MonitorContext ctx;
    bool ok = false;
    explicit OverlayClockRef(const std::wstring& panel) {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic))) return;
        g_device = dev; g_context = ic;
        static const char* vsSrc = "struct O { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };"
                                   "O main(uint id : SV_VertexID) { O o; o.uv = float2((id << 1) & 2, id & 2);"
                                   "o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }";
        ID3DBlob* b = nullptr;
        if (FAILED(D3DCompile(vsSrc, std::strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &b, nullptr))) return;
        dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
        b->Release();
        if (!vs || !InitFaldShaders()) return;
        ctx.width = kClockW; ctx.height = kClockH; ctx.isHDREnabled = true; ctx.isFP16SDR = false;
        ctx.swapchainFormat = DXGI_FORMAT_R16G16B16A16_FLOAT; ctx.frameTimeExactMs = kClockPeriodMs;
        FaldSettings& fs = ctx.hdrColorCorrection.fald;
        fs.enabled = true; fs.paramsPath = panel; fs.star.enabled = true;
        fs.star.autoTune = false;         // CUSTOM: the v1 numbers the hook's tuning carries here (AUTO has its own case below)
        fs.coreMode = FALD_CORE_MODE_C;   // the overlay reference runs C, as the hook harness's monitors do (coreMode 0)
        fs.temporalMode = FALD_TEMPORAL_PANEL; fs.clockParity = -1; fs.clockClosure = FALD_CLOCK_CLOSURE_DEFAULT;
        if (!FaldEnsureResources(&ctx, fs)) return;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kClockW; td.Height = kClockH; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &target)) && SUCCEEDED(dev->CreateRenderTargetView(target, nullptr, &rtv));
    }
    ~OverlayClockRef() {
        if (rtv) rtv->Release();
        if (target) target->Release();
        FaldReleaseResources(&ctx);
        ReleaseFaldShaders();
        if (vs) vs->Release();
        g_context = nullptr; g_device = nullptr;
        if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); }
        if (dev) dev->Release();
    }
    std::vector<unsigned char> Run(const std::vector<unsigned char>& frame, bool newContent) {
        D3D11_VIEWPORT vp = { 0, 0, (float)kClockW, (float)kClockH, 0, 1 };
        ic->RSSetViewports(1, &vp);
        ic->VSSetShader(vs, nullptr, 0);
        ic->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ic->UpdateSubresource(ctx.fald->inter, 0, nullptr, frame.data(), (UINT)kClockW * 8u, 0);
        FaldRunPasses(&ctx, rtv, newContent, 0x9E3779B97F4A7C15ull);
        ic->Flush();
        return ReadBackTex(dev, ic, target);
    }
};

}  // namespace

TEST_CASE("FALD hook: the panel clock (LED lag mode 3) equals the overlay's and its change-driven path's, present for present (WARP; FALD_TEST_FADE_DIR)") {
    const std::string cells = HookEnv("FALD_TEST_FADE_DIR");
    if (cells.empty()) { MESSAGE("SKIPPED (local fixture absent): FALD_TEST_FADE_DIR not set"); return; }
    const std::wstring ODD = std::wstring(cells.begin(), cells.end()) + L"\\odd_panel.bin";
    std::vector<unsigned char> base;
    REQUIRE(ReadAll(cells + "/x_odd1366.rgba16f", base));
    REQUIRE(base.size() == (size_t)kClockW * kClockH * 8u);
    const long long f = HkQpcFreq();
    const long long periodQpc = (long long)((double)kClockPeriodMs * (double)f / 1000.0);
    DwmHookFaldTuning tuning = {};
    tuning.starEven = 0.8f; tuning.starTargetGain = 1.0f; tuning.starKeepNits = 100.0f; tuning.starStrength = 1.0f;
    tuning.starAreaLo = 40.0f; tuning.starAreaHi = 160.0f; tuning.starNbLo = 0.15f; tuning.starNbHi = 0.30f;
    tuning.starReach = 2u; tuning.starEvenReach = 8u;
    tuning.tempMode = FALD_TEMPORAL_PANEL; tuning.tempClockClosure = FALD_CLOCK_CLOSURE_DEFAULT; tuning.tempClockParity = -1;
    tuning.refreshMs = kClockPeriodMs;
    // three passes on the same schedule: the overlay (full), the hook's full path, the hook's change-driven path
    std::vector<std::vector<unsigned char>> outs[3];
    std::vector<unsigned long long> ks[3];
    int partialPresents = 0;
    for (int pass = 0; pass < 3; pass++) {
        g_faldPartialOverride = pass == 2 ? -1 : 0;
        long long N = 0;
        if (pass == 0) {
            std::vector<unsigned char> frame = base;
            OverlayClockRef ov(ODD);
            REQUIRE(ov.ok);
            const long long t0 = HkQpc() + periodQpc / 4;   // the schedule starts after the shaders compiled
            for (int i = 0; i < kClockStepCount; i++) {
                const HkStep& s = kClockSteps[i];
                if (s.newContent && i > 0) HkPatch(frame, s.rc, s.value);
                N += s.k;
                HkWaitUntil(t0 + N * periodQpc);
                outs[0].push_back(ov.Run(frame, s.newContent));
                ks[0].push_back(i == 0 ? 0ull : ov.ctx.fald->clkElapsed);
                const bool seedOk = i == 0 ? ov.ctx.fald->clkSeeded : !ov.ctx.fald->clkSeeded;
                CHECK_MESSAGE(seedOk, "overlay " << i << " (" << std::string(s.what) << "): seeded " << ov.ctx.fald->clkSeeded);
            }
        } else {
            HookWarp w;
            REQUIRE(w.ok);
            Staged staged(ODD, true);
            REQUIRE(staged.ok);
            REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
            HookMonitor hm(w, kClockW, kClockH, true, true);
                hm.tuning = &tuning;
            hm.frame = base;
            const long long t0 = HkQpc() + periodQpc / 4;   // the schedule starts after the shaders compiled
            for (int i = 0; i < kClockStepCount; i++) {
                const HkStep& s = kClockSteps[i];
                if (s.newContent && i > 0) HkPatch(hm.frame, s.rc, s.value);
                std::vector<RECT> rects;
                if (s.newContent && !s.fullRect) rects.push_back(s.rc);
                N += s.k;
                HookMonitor::Result r;
                HkWaitUntil(t0 + N * periodQpc);
                if (i == 0) {
                    for (int a = 0; a < 3; a++) { r = hm.Present(true, false); if (r.ran) break; }   // primed on the first full present
                } else {
                    r = hm.Present(s.newContent, false, rects.empty() ? nullptr : &rects);
                }
                REQUIRE_MESSAGE(r.ran, "hook pass " << pass << " step " << i << ": " << r.err);
                outs[pass].push_back(ReadBackTex(w.dev, w.ic, hm.back));
                ks[pass].push_back(i == 0 ? 0ull : r.clockElapsed);
                const bool seedOk = i == 0 ? r.clockSeeded : !r.clockSeeded;
                CHECK_MESSAGE(seedOk, "hook pass " << pass << " step " << i << ": seeded " << r.clockSeeded);
                if (pass == 2) {
                    // the seed and the first clock run after it (the routing rule) are full, as is a whole new frame (the cap)
                    const bool expectPartial = i >= 2 && !s.fullRect;
                    CHECK_MESSAGE(r.lastPartial == expectPartial, "hook change-driven step " << i << " (" << std::string(s.what) << "): partial " << r.lastPartial << ", expected " << expectPartial);
                    if (r.lastPartial) partialPresents++;
                }
            }
        }
        g_faldPartialOverride = -1;
    }
    for (int i = 0; i < kClockStepCount; i++) {
        const HkStep& s = kClockSteps[i];
        const bool kOk = ks[0][i] == (unsigned long long)s.k && ks[1][i] == (unsigned long long)s.k && ks[2][i] == (unsigned long long)s.k;
        CHECK_MESSAGE(kOk, "step " << i << " (" << std::string(s.what) << "): k overlay " << ks[0][i] << ", hook " << ks[1][i] << ", hook change-driven " << ks[2][i]
                      << " (target " << s.k << ": the schedule slipped - rerun)");
        REQUIRE(!outs[0][i].empty());
        CHECK_MESSAGE(outs[1][i] == outs[0][i], "step " << i << " (" << std::string(s.what) << "): the hook's output differs from the overlay's");
        CHECK_MESSAGE(outs[2][i] == outs[1][i], "step " << i << " (" << std::string(s.what) << "): the hook's change-driven output differs from its full path's");
    }
    MESSAGE("hook panel clock: " << partialPresents << " of " << kClockStepCount << " presents took the change-driven path");
}

// The dynamic tone map's peak in the hook (hook_fald.h FaldRun frameChanged; shared/peak_detect.h): the LUT pass is the
// same function of every pixel between two presents unless the smoothed peak MOVED, which the smoothing pass decides on
// the GPU and writes as the pass's draw arguments (4, moved, 0, 0). The layer copies `moved` into its change flags: set,
// the whole frame counts as changed and every sweep runs in full (the hook's LUT pass drew the whole frame); clear, only
// the rects changed and the change-driven path stands. Here the word is a test buffer, the "tone map" an edit of the
// whole frame, and the presents compare with the full path's present for present: with the word the partial path is
// exact whatever changed; without it (the negative control) a whole-frame change under a small rect would be wrong —
// which is why a dynamic peak keyed 0 before 2026-10-22 and never engaged the path at all.
TEST_CASE("FALD hook: the frame-changed word (the dynamic peak) keeps the change-driven path exact when the whole frame moved (WARP; FALD_TEST_FADE_DIR)") {
    const std::string cells = HookEnv("FALD_TEST_FADE_DIR");
    if (cells.empty()) { MESSAGE("SKIPPED (local fixture absent): FALD_TEST_FADE_DIR not set"); return; }
    const std::wstring ODD = std::wstring(cells.begin(), cells.end()) + L"\\odd_panel.bin";
    std::vector<unsigned char> base;
    REQUIRE(ReadAll(cells + "/x_odd1366.rgba16f", base));
    REQUIRE(base.size() == (size_t)kClockW * kClockH * 8u);
    {   // a mid-grey region (320 nits: drives between the floor and the ceiling), so a scale of the whole frame moves
        // zone drives the rects never touch — what the negative control needs to show; and a black band at the bottom,
        // where the control's rects lie: a black rect in a black zone moves no statistic (no star / drive flag on the
        // GPU), so without the word nothing downstream runs and the stale output shows
        const uint16_t grey = 0x4400, black = 0;
        for (LONG y = 50; y < 350; y++)
            for (LONG x = 800; x < 1300; x++)
                for (int c = 0; c < 3; c++) std::memcpy(&base[((size_t)y * kClockW + x) * 8 + c * 2], &grey, 2);
        for (LONG y = 500; y < kClockH; y++)   // (the odd panel: 17 x 9 zones of 80 x 85 px; rows 510-765 wholly black)
            for (LONG x = 0; x < kClockW; x++)
                for (int c = 0; c < 3; c++) std::memcpy(&base[((size_t)y * kClockW + x) * 8 + c * 2], &black, 2);
    }
    // the whole frame scaled (every pixel's half multiplied in float, re-packed): "the tone map's peak moved"
    auto scaleAll = [](std::vector<unsigned char>& f, float k) {
        for (size_t i = 0; i + 1 < f.size(); i += 2) {
            if ((i / 2) % 4 == 3) continue;                                    // alpha untouched
            uint16_t h; std::memcpy(&h, &f[i], 2);
            const uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
            float v = e == 0 ? (float)m * (1.0f / 16777216.0f) : (e == 31 ? 0.0f : std::ldexp(1.0f + (float)m / 1024.0f, (int)e - 15));
            if (s) v = -v;
            v *= k;
            uint16_t o = 0;
            if (v != 0.0f) {
                const float av = v < 0 ? -v : v;
                int ex; const float fr = std::frexp(av, &ex);                   // av = fr * 2^ex, fr in [0.5, 1)
                const int e2 = ex - 1 + 15;
                if (e2 >= 1 && e2 <= 30) o = (uint16_t)((v < 0 ? 0x8000u : 0u) | ((uint32_t)e2 << 10) | ((uint32_t)((fr * 2.0f - 1.0f) * 1024.0f + 0.5f) & 0x3FFu));
            }
            std::memcpy(&f[i], &o, 2);
        }
    };
    // scale = the tone map's current gain on the whole frame (its "peak"): a step where it differs from the previous
    // step's is a present on which the peak MOVED (the word 1, the whole frame through the pass); the same scale = the
    // pass stands (the word 0, the rect alone)
    struct Step { RECT rc; uint16_t value; float scale; const char* what; };
    const Step steps[] = {
        { { 300, 650, 340, 680 }, 0x0000, 1.0f, "a kick in a black zone, the pass as it was" },
        { { 300, 650, 340, 680 }, 0x0000, 0.5f, "the same kick, the pass now 0.5 x on the whole frame (the peak moved)" },
        { { 100, 100, 300, 300 }, 0x3C00, 0.5f, "a white patch, the pass as it was" },
        { { 700, 650, 702, 652 }, 0x0000, 2.0f, "a kick in a black zone and the pass 2 x (moved)" },
        { { 700, 650, 702, 652 }, 0x0000, 2.0f, "the same kick, the pass as it was" },
        { { 700, 650, 702, 652 }, 0x0000, 0.25f, "the same kick, the pass 0.25 x (moved)" },
    };
    const int n = (int)(sizeof(steps) / sizeof(steps[0]));
    // three passes: the full path; the change-driven path with the word; the change-driven path WITHOUT the word on a
    // whole-frame change (the negative control: it must differ on the scaled steps — the word is load-bearing)
    std::vector<std::vector<unsigned char>> outs[3];
    std::vector<bool> partials[3];
    for (int pass = 0; pass < 3; pass++) {
        g_faldPartialOverride = pass == 0 ? 0 : -1;
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(ODD, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, kClockW, kClockH, true, true);
        hm.frame = base;
        // the word's buffer: (4, moved, 0, 0) as the smoothing pass writes it
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        const uint32_t init[4] = { 4u, 0u, 0u, 0u };
        D3D11_SUBRESOURCE_DATA sd = { init, 0, 0 };
        ID3D11Buffer* word = nullptr;
        REQUIRE(SUCCEEDED(w.dev->CreateBuffer(&bd, &sd, &word)));
        hm.frameChangedBuf = pass == 1 ? word : nullptr;
        HookMonitor::Result r;
        for (int i = 0; i < 3; i++) { r = hm.Present(true, false); if (r.ran) break; }   // primed on the first full present
        REQUIRE_MESSAGE(r.ran, r.err);
        outs[pass].push_back(ReadBackTex(w.dev, w.ic, hm.back)); partials[pass].push_back(r.lastPartial);
        std::vector<unsigned char> composed = base, passed;                    // the composed frame; what the pass made of it
        float prevScale = 1.0f;
        for (int i = 0; i < n; i++) {
            const Step& s = steps[i];
            for (LONG y = s.rc.top; y < s.rc.bottom; y++)
                for (LONG x = s.rc.left; x < s.rc.right; x++)
                    for (int c = 0; c < 3; c++) std::memcpy(&composed[((size_t)y * kClockW + x) * 8 + c * 2], &s.value, 2);
            hm.frame = composed;                                               // the clean copy's rects
            passed = composed;
            if (s.scale != 1.0f) scaleAll(passed, s.scale);
            hm.intermediateFrame = &passed;
            const bool moved = s.scale != prevScale;
            prevScale = s.scale;
            const uint32_t movedWord[4] = { 4u, moved ? 1u : 0u, 0u, 0u };
            w.ic->UpdateSubresource(word, 0, nullptr, movedWord, 0, 0);
            hm.intermediateWhole = moved;                                      // the LUT pass's full-frame draw on a moved peak
            std::vector<RECT> rects = { s.rc };
            if (pass == 0) r = hm.Present(true, false);                        // the full path: the whole frame
            else r = hm.Present(true, false, &rects);
            REQUIRE_MESSAGE(r.ran, std::string(s.what) << ": " << r.err);
            outs[pass].push_back(ReadBackTex(w.dev, w.ic, hm.back)); partials[pass].push_back(r.lastPartial);
        }
        hm.intermediateFrame = nullptr;
        word->Release();
        g_faldPartialOverride = -1;
    }
    int partialWithWord = 0, movedSteps = 0;
    float prev = 1.0f;
    for (int i = 0; i <= n; i++) {
        const std::string what = i == 0 ? "the first frame" : steps[i - 1].what;
        const bool moved = i > 0 && steps[i - 1].scale != prev;
        if (i > 0) prev = steps[i - 1].scale;
        MESSAGE("step " << i << " (" << what << "): full " << HookFnvLine(outs[0][i]) << ", word " << HookFnvLine(outs[1][i]) << " partial "
                << (int)(bool)partials[1][i] << ", bare " << HookFnvLine(outs[2][i]) << " partial " << (int)(bool)partials[2][i]);
        CHECK_MESSAGE(outs[1][i] == outs[0][i], "with the word, step " << i << " (" << what << ") differs from the full path");
        if (i > 0) {
            CHECK_MESSAGE(partials[1][i], "with the word, step " << i << " (" << what << ") should be partial");
            if (partials[1][i]) partialWithWord++;
            if (moved) {
                movedSteps++;
                CHECK_MESSAGE(outs[2][i] != outs[0][i], "WITHOUT the word, step " << i << " (" << what << ") should be wrong (the negative control; partial "
                              << (int)(bool)partials[2][i] << ")");
            }
        }
    }
    MESSAGE("the dynamic peak: " << partialWithWord << " of " << n << " presents partial with the word, exact on all; the whole frame redone on "
            << movedSteps << " of them by the GPU's own decision");
}
// The always-on core KC5 (shared/fald_core2.h; faldFlags bits 16-19): the hook's layer with the core on equals the
// overlay's, BYTE FOR BYTE, on the frames of DLC tests/test_fald_core2_warp.py (FALD_TEST_CORE2_DIR: panel.bin,
// fNN.rgba16f and the overlay's dumps dNN/fald_out.rgba16f from tests/test_fald_core2.cpp's case, run first); the starfield
// is off.
#include "../shared/fald_core2.h"
TEST_CASE("FALD hook: the always-on core in the DWM hook's layer equals the overlay's, frame for frame (WARP; FALD_TEST_CORE2_DIR)") {
    const std::string dir = HookEnv("FALD_TEST_CORE2_DIR");
    if (dir.empty()) { MESSAGE("SKIPPED (local fixture absent): FALD_TEST_CORE2_DIR not set"); return; }
    std::ifstream probe(dir + "/d00/fald_out.rgba16f", std::ios::binary);
    if (!probe) {                                          // the overlay's case has not run on this directory
        MESSAGE("SKIPPED (local fixture absent): " << dir << "/d00/fald_out.rgba16f missing (run test_fald_core2.cpp's case first)");
        return;
    }
    probe.close();
    HookWarp w;
    REQUIRE(w.ok);
    REQUIRE(FaldCore2ShadersReady());
    const std::wstring panel = std::wstring(dir.begin(), dir.end()) + L"\\panel.bin";
    Staged staged(panel, true);
    REQUIRE(staged.ok);
    REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
    HookMonitor hm(w, 960, 540, true, false);
    hm.coreMode = FALD_CORE_MODE_KC5;
    int compared = 0;
    for (int run = 0; run < 100; run++) {
        char name[64];
        snprintf(name, sizeof(name), "/f%02d.rgba16f", run);
        if (!hm.Load(dir + name)) break;
        HookMonitor::Result r;
        for (int tries = 0; tries < 50; tries++) {          // unprimed presents do not run the layer
            r = hm.Present(true, false);
            if (r.ran || r.err != "unprimed") break;
        }
        REQUIRE_MESSAGE(r.ran, r.err);
        std::vector<unsigned char> ref;
        snprintf(name, sizeof(name), "/d%02d/fald_out.rgba16f", run);
        REQUIRE(ReadAll(dir + name, ref));
        const std::vector<unsigned char> got = ReadBackTex(w.dev, w.ic, hm.back);
        CHECK_MESSAGE(got == ref, "run " << run << ": the hook's output differs from the overlay's");
        compared++;
    }
    CHECK(compared > 0);
}

#endif

// ---------------------------------------------------------------------------------------------------------------------
// What a present RUNS (shared/fald_change.h): the layer's passes by a pass counter (tests/fald_pass_probe.h — which GPU
// commands the present issued and, for the indirect ones, whether the decide passes' arguments let them run; never a
// timing), on a synthetic desktop where each step changes exactly one kind of thing. Beside every pin the back buffer is
// held to the full path's, present for present. The always-on core KC5 (the default) and C.
// With the starfield on, both graphs (g_faldStarFuseOverride): S0 + round 0's whole sweep, and the fused one (S0F, then a
// sweep of the zones Balance can change alone), each with the passes IT should run, and the same picture from both.
// The frame: 960 x 540, the owner's 48 x 48 lattice stretched over it (a fractional-pitch copy of the panel file made
// here, its area statistic's A0 scaled with the zone area so a lit zone's statistic is its peak, as at 4K): a 100-nit
// field with a 1-nit band down the left quarter.
// ---------------------------------------------------------------------------------------------------------------------
namespace {
uint16_t HkHalf(float f) {                       // positive normal floats only (the test's levels)
    uint32_t u; std::memcpy(&u, &f, 4);
    const int e = (int)((u >> 23) & 0xFF) - 127 + 15;
    return (uint16_t)((e << 10) | ((u >> 13) & 0x3FF));
}
bool HkStretchedPanel(const std::wstring& src, const std::string& dst, unsigned W, unsigned H) {
    std::vector<unsigned char> b;
    std::string narrow;                           // ASCII paths (a test convenience)
    for (wchar_t ch : src) narrow += (char)ch;
    if (!ReadAll(narrow, b) || b.size() < 128) return false;
    uint32_t w[32]; float f[32];
    std::memcpy(w, b.data(), sizeof(w)); std::memcpy(f, b.data(), sizeof(f));
    const float area = (float)(W * H) / (float)(w[1] * w[4] * w[2] * w[5]);
    f[15] *= area;                                // A0, px^2 (word 15)
    std::memcpy(&w[15], &f[15], 4);
    w[4] = 0; w[5] = 0; w[31] = W | (H << 16);    // the lattice's extent (docs/fald-fractional-pitch.md)
    std::memcpy(b.data(), w, sizeof(w));
    std::ofstream o(dst, std::ios::binary);
    o.write((const char*)b.data(), (std::streamsize)b.size());
    return (bool)o;
}
struct HkPassStep {
    const char* what;
    RECT rc; float nits;             // the edit: the rect's pixels to this level (nits < 0: no edit; an empty rect: no rect at all)
    // the passes that RAN beyond the touched zones' own sweeps, as a signature (HkPassSignature), per configuration:
    // [0] KC5, starfield off  [1] KC5, starfield on  [2] C, starfield off  [3] C, starfield on
    const char* expect[4];
    // the starfield on with the FUSED graph: [0] KC5  [1] C. A plan that moved next to no zone Balance acts in orders nothing
    // (this desktop holds none): what is left is what the starfield-off layer runs, plus the plan passes S
    const char* fused[2];
    bool starList;                   // ... and whether round 0's star-list sweep ran (a touched zone holds a star-sized spot)
};
// S = the starfield's plan passes (S1 / S2), F0 = round 0's sweep in full, Z = the core's zone passes, C0 / G0 = round 0's
// convolution / gain, K0 = round 0's cap, F1 = round 1's sweep in full, C1 / G1 / K1 = round 1's, PF = the pixel pass over
// the whole frame. (Not in the signature: the decide stages and the touched zones' sweeps, which every partial run has, and
// the fused graph's S3, which runs with S or with a star-sized spot in a touched zone: checked beside it.)
std::string HkPassSignature(const FaldPassProbe& p) {
    static const struct { unsigned int pass; const char* tag; } order[] = {
        { FALD_HP_STAR_S1, "S" }, { FALD_HP_STAT0_FULL, "F0" }, { FALD_HP_CORE_ZONE, "Z" }, { FALD_HP_CONV0, "C0" }, { FALD_HP_GAIN0, "G0" },
        { FALD_HP_CORE_CAP0, "K0" }, { FALD_HP_STAT1_FULL, "F1" }, { FALD_HP_CONV1, "C1" }, { FALD_HP_GAIN1, "G1" }, { FALD_HP_CORE_CAP1, "K1" },
        { FALD_HP_PIXEL_FULL, "PF" } };
    std::string sig;
    for (const auto& o : order)
        if (p.ran[o.pass]) { if (!sig.empty()) sig += ' '; sig += o.tag; }
    return sig.empty() ? std::string("-") : sig;
}
}  // namespace

TEST_CASE("FALD hook: a present runs only the passes whose inputs changed, and equals the full path (WARP; FALD_TEST_FADE_DIR)") {
    if (HookEnv("FALD_TEST_FADE_DIR").empty()) {             // the opt-in switch of every WARP case here (no cell is read)
        MESSAGE("SKIPPED (local fixture absent): FALD_TEST_FADE_DIR not set");
        return;
    }
    const std::wstring C = OwnerPanelPath(L"DLC\\results\\fald_candidate_2026-10-09\\candidate_C_fade3_only.bin");
    REQUIRE_FALSE(C.empty());
    const unsigned W = 960, H = 540;
    char tmp[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp);
    const std::string panel = std::string(tmp) + "dlut_hook_pass_panel_" + std::to_string(GetCurrentProcessId()) + ".bin";
    REQUIRE(HkStretchedPanel(C, panel, W, H));
    struct Cleanup { std::string f; ~Cleanup() { DeleteFileA(f.c_str()); } } cleanup{ panel };

    const char* const kAll = "Z C0 G0 K0 F1 C1 G1 K1 PF";
    const HkPassStep steps[] = {
        { "the same pixels again (a rect, nothing changed)", { 700, 295, 701, 302 }, -1.0f,
          { "-", "-", "-", "-" }, { "-", "-" }, false },
        // the zone's mean and geometric mean move, and the starfield's lit sum: Z1 / Z2 and S1 / S2 run, find alpha_z and the
        // plan where they were, and nothing at full resolution follows (2026-11-12; before: the round-1 sweep and the pixel
        // pass over the whole frame, and with the starfield on both rounds entire)
        { "a caret in the lit field: the zone's statistics move, nothing the correction reads does", { 700, 295, 701, 302 }, 90.0f,
          { "Z", "S Z", "-", "S" }, { "S Z", "S" }, false },
        { "the caret off again", { 700, 295, 701, 302 }, 100.0f,
          { "Z", "S Z", "-", "S" }, { "S Z", "S" }, false },
        // alpha_z follows a dark zone's geometric mean (the core's level law below 2 nits): the round-1 sweep and the pixel
        // pass run in full, the convolutions do not; with the starfield on the pixel is also the zone's new darkest one —
        // its background in the plan — so the plan moved and everything follows (fused: no zone near it acts, so nothing does)
        { "one pixel of the dark band dims: alpha_z moves, no drive does", { 100, 200, 101, 201 }, 0.7f,
          { "Z F1 PF", "S F0 Z C0 G0 K0 F1 C1 G1 K1 PF", "-", "S F0 C0 G0 F1 C1 G1 PF" }, { "S Z F1 PF", "S" }, false },
        // (the patch covers 4 rows of the zones above and below it: 80 px^2 there, but S0's probe follows them into the block
        // for 2 x span px — a line or more, no star: nothing to sweep from the list)
        { "a bright patch in the dark band: drives move", { 60, 300, 100, 330 }, 1000.0f,
          { kAll, "S F0 Z C0 G0 K0 F1 C1 G1 K1 PF", "C0 G0 F1 C1 G1 PF", "S F0 C0 G0 F1 C1 G1 PF" },
          { "S Z C0 G0 K0 F1 C1 G1 K1 PF", "S C0 G0 F1 C1 G1 PF" }, false },
        // the same passes for a spot that IS a star (2 x 2 px inside one zone, far from the lit field and the patch), swept from
        // the list; the first zone Balance acts in
        { "a star in the dark band: its zone is swept from the list", { 30, 95, 32, 97 }, 300.0f,
          { kAll, "S F0 Z C0 G0 K0 F1 C1 G1 K1 PF", "C0 G0 F1 C1 G1 PF", "S F0 C0 G0 F1 C1 G1 PF" },
          { "S Z C0 G0 K0 F1 C1 G1 K1 PF", "S C0 G0 F1 C1 G1 PF" }, true },
        { "no rect at all", { 0, 0, 0, 0 }, -1.0f,
          { "-", "-", "-", "-" }, { "-", "-" }, false },
    };
    struct SeamRestore { int fuse = g_faldStarFuseOverride; ~SeamRestore() { g_faldStarFuseOverride = fuse; g_faldPartialOverride = -1; } } seams;
    for (unsigned int coreMode : { FALD_CORE_MODE_KC5, FALD_CORE_MODE_C })
    for (int star = 0; star < 2; star++) {
        std::vector<std::vector<unsigned char>> unfusedFull;   // the other graph's picture of the same presents
    for (int fuse = 0; fuse <= star; fuse++) {                 // the star graph: 0 the separate sweeps, 1 fused
        g_faldStarFuseOverride = fuse;
        const int cfg = (coreMode == FALD_CORE_MODE_KC5 ? 0 : 2) + star;
        std::vector<std::vector<unsigned char>> outs[2];
        for (int forced = 0; forced < 2; forced++) {           // 0: every run full (the reference); 1: the path by its rules, pinned
            g_faldPartialOverride = forced == 0 ? 0 : -1;
            HookWarp w;
            REQUIRE(w.ok);
            Staged staged(std::wstring(panel.begin(), panel.end()), true);
            REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
            HookMonitor hm(w, W, H, true, star != 0);
            hm.coreMode = coreMode;
            hm.frame.assign((size_t)W * H * 8u, 0);
            const uint16_t lit = HkHalf(100.0f / 80.0f), dark = HkHalf(1.0f / 80.0f), ink = HkHalf(85.0f / 80.0f), one = HkHalf(1.0f);
            for (unsigned y = 0; y < H; y++)
                for (unsigned x = 0; x < W; x++) {
                    // (one 85-nit "ink" pixel in the caret's zone: the zone's darkest pixel is there before the caret comes
                    // and after it goes, and it is the starfield's background: max(darkest, 0.75 x the geometric mean))
                    const uint16_t v = (x == 705 && y == 298) ? ink : (x < W / 4 ? dark : lit);
                    const uint16_t px[4] = { v, v, v, one };
                    std::memcpy(&hm.frame[((size_t)y * W + x) * 8u], px, 8);
                }
            FaldPassProbe probe(w.dev, w.ic, false);
            HookMonitor::Result r;
            for (int i = 0; i < 3; i++) { r = hm.Present(true, false); if (r.ran) break; }
            REQUIRE_MESSAGE(r.ran, r.err);
            outs[forced].push_back(ReadBackTex(w.dev, w.ic, hm.back));
            for (const HkPassStep& s : steps) {
                const bool hasRect = s.rc.right > s.rc.left;
                if (s.nits >= 0.0f) {
                    const uint16_t v = HkHalf(s.nits / 80.0f);
                    for (LONG y = s.rc.top; y < s.rc.bottom; y++)
                        for (LONG x = s.rc.left; x < s.rc.right; x++)
                            for (int c = 0; c < 3; c++) std::memcpy(&hm.frame[((size_t)y * W + x) * 8 + c * 2], &v, 2);
                }
                std::vector<RECT> rects;
                if (hasRect) rects.push_back(s.rc);
                probe.BeginPresent();
                r = hm.Present(hasRect, false, &rects);
                REQUIRE_MESSAGE(r.ran, std::string(s.what) << ": " << r.err);
                FaldMonitor* m = FaldAcquire(0, 0, true, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT);
                REQUIRE(m);
                probe.EndPresent(FaldTestArgs(m), FaldTestLateArgs(m));
                FaldReturn(m);
                outs[forced].push_back(ReadBackTex(w.dev, w.ic, hm.back));
                if (forced == 0) continue;
                const std::string id = std::string("core ") + (coreMode == FALD_CORE_MODE_KC5 ? "KC5" : "C") + ", starfield "
                                     + (star ? (fuse ? "on, fused" : "on, separate sweeps") : "off") + ": " + s.what;
                CHECK_MESSAGE(r.partial, id << ": the present should take the change-driven path");
                const std::string sig = HkPassSignature(probe);
                const std::string want = fuse ? s.fused[coreMode == FALD_CORE_MODE_KC5 ? 0 : 1] : s.expect[cfg];
                CHECK_MESSAGE(sig == want, id << ": ran [" << sig << "], expected [" << want << "]");
                if (fuse) {
                    // S0F holds round 0's sweep: the whole-lattice one never follows it, the listed zones' does only when S3
                    // listed one; S3 runs when the plan passes ran or a touched zone is pending, never on an unchanged frame
                    CHECK_MESSAGE(!probe.ran[FALD_HP_STAT0_FULL], id << ": round 0's whole sweep ran beside S0F");
                    CHECK_MESSAGE(probe.ran[FALD_HP_STAT0] == s.starList, id << ": round 0's star-list sweep ran " << probe.ran[FALD_HP_STAT0]);
                    CHECK_MESSAGE(probe.ran[FALD_HP_STAR_S3] == (probe.ran[FALD_HP_STAR_S1] || s.starList), id << ": S3 ran " << probe.ran[FALD_HP_STAR_S3]);
                    CHECK_MESSAGE(probe.ran[FALD_HP_STAR_S0] == hasRect, id << ": S0F ran " << probe.ran[FALD_HP_STAR_S0]);
                } else {
                    CHECK_MESSAGE(!probe.issued[FALD_HP_STAR_S3], id << ": S3 belongs to the fused graph alone");
                }
                // what was not full was done on the touched zones / the rects, never both, never neither
                if (hasRect) {
                    CHECK_MESSAGE(probe.ran[FALD_HP_STAT1] != probe.ran[FALD_HP_STAT1_FULL], id << ": round 1's sweep, touched zones XOR full");
                    CHECK_MESSAGE(probe.ran[FALD_HP_PIXEL_RECTS] != probe.ran[FALD_HP_PIXEL_FULL], id << ": the pixel pass, rects XOR the whole frame");
                } else {
                    CHECK_MESSAGE(!probe.ran[FALD_HP_PIXEL_RECTS], id << ": no rect, no rect draw");
                }
            }
            g_faldPartialOverride = -1;
        }
        REQUIRE(outs[0].size() == outs[1].size());
        for (size_t i = 0; i < outs[0].size(); i++)
            CHECK_MESSAGE(outs[0][i] == outs[1][i], "core mode " << coreMode << " star " << star << " fused " << fuse << ": present " << i << " differs between the full and the change-driven path");
        if (fuse == 0) unfusedFull = std::move(outs[0]);
        else {
            REQUIRE(outs[0].size() == unfusedFull.size());
            for (size_t i = 0; i < unfusedFull.size(); i++)
                CHECK_MESSAGE(outs[0][i] == unfusedFull[i], "core mode " << coreMode << ": present " << i << " differs between the fused and the separate star sweeps");
        }
    }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The hook's shader init (hook_fald.h FaldInitShadersStep): created from the shipped bytecode — never compiled — a bounded
// slice per call, and nothing is "ready" before the last step, so a present never runs the layer on half a set.
// ---------------------------------------------------------------------------------------------------------------------
#include "../shared/fald_shader_set.h"
TEST_CASE("FALD hook: the layer's shaders are created from shipped bytecode in steps, ready only after the last (WARP)") {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ic = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic)));
    FaldReleaseAll();
    FaldReleaseShaders();
    CHECK_FALSE(FaldShadersReady());
    CHECK_FALSE(FaldShadersFailed());
    // no layer before its shaders: FaldAcquire refuses whatever panel file is held
    CHECK(FaldAcquire(0, 0, true, 3840u, 2160u, DXGI_FORMAT_R16G16B16A16_FLOAT) == nullptr);
    // a zero budget = exactly one object per call: every shader of the list, plus the states (timing rings are per monitor)
    unsigned int calls = 0;
    bool ready = false;
    while (!ready && calls < 200u) {
        ready = FaldInitShadersStep(dev, ic, 0.0);
        calls++;
        if (!ready) CHECK_FALSE(FaldShadersReady());
    }
    CHECK(ready);
    CHECK(FaldShadersReady());
    CHECK_FALSE(FaldShadersFailed());
    CHECK(calls == FALD_SH_COUNT + 1u);
    CHECK(FaldCore2ShadersReady());                          // the always-on core's kernels came with them
    CHECK(FaldInitShadersStep(dev, ic, 0.0));                // done: a further call creates nothing and says so
    // a release starts over; everything at once = FaldInitShaders (the tests' way)
    FaldReleaseShaders();
    CHECK_FALSE(FaldShadersReady());
    CHECK(FaldInitShaders(dev, ic));
    CHECK(FaldShadersReady());
    FaldReleaseShaders();
    ic->ClearState(); ic->Flush();
    ic->Release(); dev->Release();
}

// ---------------------------------------------------------------------------------------------------------------------
// The panel clock AT REST (shared/fald_temporal.h above FALD_CLOCK_REST_ALLOWED), by counters and bytes. One schedule of
// presents — a frame, the settle presents of a still desktop, presents half a second apart, edits that move no drive
// and edits that do — runs three times with the time SET (g_faldTestNowQpc): the hook with the clock never at rest
// (g_faldClockRestOverride = 0: the layer as it was, "U"), the hook as shipped ("R"), the overlay as shipped. Held:
//   * R comes to rest on the still desktop (the watch pass's words, read back here), and from then on a still present
//     runs no convolution and no whole-frame pass (the pass probe's counters), where U keeps paying for them while its
//     maps move;
//   * every still frame of R's first rest is, byte for byte, a frame U produced since the last content present;
//   * a content present that moves no drive leaves R at rest (no convolution), and R's settle hold ends within a few
//     presents of it (the non-blocking readback) where U's runs its full count;
//   * the present after an edit that moves drives finds R's clock NOT at rest and pays in full; R rests again later;
//   * R's output is never further from U's than a bound (reported per kept present: components and nits);
//   * the overlay as shipped equals the hook as shipped, present for present.
// ---------------------------------------------------------------------------------------------------------------------
namespace {
struct HkRestStep { int k; int kind; bool keep; };   // kind: 0 still, 1 the frame (seed), 2 the same pixels in a rect, 3 a dark patch,
                                                    // 4 a white patch, 5 the white patch black again
std::vector<HkRestStep> HkRestSchedule() {
    std::vector<HkRestStep> s;
    auto stills = [&s](int n, int keepLast) { for (int i = 0; i < n; i++) s.push_back({ 1, 0, i >= n - keepLast || i < 2 }); };
    s.push_back({ 0, 1, true });
    stills(30, 2);
    s.push_back({ 64, 0, true }); stills(28, 2);          // half a second later: a present without content, its settle presents
    s.push_back({ 64, 2, true }); stills(6, 6);           // the same pixels recomposed
    s.push_back({ 64, 3, true }); stills(6, 6);           // a dark patch
    s.push_back({ 64, 4, true }); stills(30, 2);          // a white patch: drives move
    s.push_back({ 64, 0, true }); stills(28, 2);
    s.push_back({ 64, 5, true }); stills(8, 8);           // the patch black: drives move again
    return s;
}
const RECT kRestSame = { 700, 295, 740, 330 }, kRestDark = { 300, 500, 340, 530 }, kRestWhite = { 100, 100, 300, 300 };
struct HkRestRun {
    std::vector<std::string> hash;                         // every present's output
    std::vector<std::vector<unsigned char>> kept;          // the kept presents' bytes (empty otherwise)
    std::vector<int> rest;                                 // 1 = the clock run of this present was at rest, 0 = not, -1 = no clock run
    std::vector<int> costly;                               // the present ran a convolution or a whole-frame pass
    std::vector<unsigned int> settleLeft;
    std::vector<int> pairs;                                // zones with a toggle pair (the watch pass's levels)
};
}  // namespace

TEST_CASE("FALD hook: the panel clock comes to rest on a still desktop, a present then costs what it changes, a moved drive ends the rest (WARP; FALD_TEST_FADE_DIR)") {
    const std::string cells = HookEnv("FALD_TEST_FADE_DIR");
    if (cells.empty()) { MESSAGE("SKIPPED (local fixture absent): FALD_TEST_FADE_DIR not set"); return; }
    const std::wstring ODD = std::wstring(cells.begin(), cells.end()) + L"\\odd_panel.bin";
    std::vector<unsigned char> base;
    REQUIRE(ReadAll(cells + "/x_odd1366.rgba16f", base));
    REQUIRE(base.size() == (size_t)kClockW * kClockH * 8u);
    const float periodMs = 1000.0f / 120.0f;
    const long long f = HkQpcFreq();
    const double periodQpc = (double)periodMs * (double)f / 1000.0;
    DwmHookFaldTuning tuning = {};
    tuning.starEven = 0.8f; tuning.starTargetGain = 1.0f; tuning.starKeepNits = 100.0f; tuning.starStrength = 1.0f;
    tuning.starAreaLo = 40.0f; tuning.starAreaHi = 160.0f; tuning.starNbLo = 0.15f; tuning.starNbHi = 0.30f;
    tuning.starReach = 2u; tuning.starEvenReach = 8u;
    tuning.tempMode = FALD_TEMPORAL_PANEL; tuning.tempClockClosure = FALD_CLOCK_CLOSURE_DEFAULT; tuning.tempClockParity = -1;
    tuning.refreshMs = periodMs;
    const std::vector<HkRestStep> sched = HkRestSchedule();
    const int n = (int)sched.size();
    struct Restore { ~Restore() { g_faldClockRestOverride = -1; g_faldTestNowQpc = 0; g_faldPartialOverride = -1; } } restore;
    auto edit = [](std::vector<unsigned char>& frame, const std::vector<unsigned char>& orig, int kind, std::vector<RECT>& rects) {
        if (kind == 2) rects.push_back(kRestSame);
        else if (kind == 3) { HkPatch(frame, kRestDark, 0x0400); rects.push_back(kRestDark); }
        else if (kind == 4) { HkPatch(frame, kRestWhite, 0x3C00); rects.push_back(kRestWhite); }
        else if (kind == 5) { HkPatch(frame, kRestWhite, 0x0000); rects.push_back(kRestWhite); }
        (void)orig;
    };
    HkRestRun runs[3];                                     // 0 = U (hook, never at rest), 1 = R (hook as shipped), 2 = the overlay as shipped
    for (int pass = 0; pass < 3; pass++) {
        HkRestRun& out = runs[pass];
        g_faldClockRestOverride = pass == 0 ? 0 : -1;
        g_faldPartialOverride = -1;
        const long long t0 = HkQpc();
        long long N = 0;
        if (pass == 2) {
            std::vector<unsigned char> frame = base;
            OverlayClockRef ov(ODD);
            REQUIRE(ov.ok);
            ov.ctx.frameTimeExactMs = periodMs;
            for (int i = 0; i < n; i++) {
                std::vector<RECT> rects;
                edit(frame, base, sched[i].kind, rects);
                N += sched[i].k;
                g_faldTestNowQpc = t0 + (long long)((double)N * periodQpc + 0.5);
                out.hash.push_back(HookFnvLine(ov.Run(frame, sched[i].kind != 0)));
            }
            g_faldTestNowQpc = 0;
            continue;
        }
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(ODD, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, kClockW, kClockH, true, true);
        hm.tuning = &tuning;
        hm.frame = base;
        FaldPassProbe probe(w.dev, w.ic, false);
        for (int i = 0; i < n; i++) {
            std::vector<RECT> rects;
            edit(hm.frame, base, sched[i].kind, rects);
            N += sched[i].k;
            g_faldTestNowQpc = t0 + (long long)((double)N * periodQpc + 0.5);
            HookMonitor::Result r;
            probe.BeginPresent();
            if (sched[i].kind == 1) { for (int a = 0; a < 3; a++) { r = hm.Present(true, false); if (r.ran) break; } }
            else r = hm.Present(sched[i].kind != 0, false, &rects);        // (a still present: no rect)
            REQUIRE_MESSAGE(r.ran, "pass " << pass << " present " << i << ": " << r.err);
            FaldMonitor* m = FaldAcquire(0, 0, true, kClockW, kClockH, DXGI_FORMAT_R16G16B16A16_FLOAT);
            REQUIRE(m);
            probe.EndPresent(FaldTestArgs(m), FaldTestLateArgs(m));
            const std::vector<unsigned char> words = ReadBackBuf(w.dev, w.ic, FaldTestClockRestWords(m));
            int rest = -1, pairs = 0;
            if (words.size() >= 16 && r.clockElapsed >= 1ull && !r.clockSeeded) {
                uint32_t wd[4]; std::memcpy(wd, words.data(), 16);
                CHECK_MESSAGE(wd[1] == FaldTestClockRunSeq(m), "pass " << pass << " present " << i << ": the watch pass's echo is not this clock run's number");
                rest = ((wd[2] & FALD_CLOCK_REST_ALLOWED) != 0u && wd[0] != wd[1]) ? 1 : 0;
                const std::vector<unsigned char> lv = ReadBackBuf(w.dev, w.ic, FaldTestClockLevels(m));
                for (size_t z = 0; z + 16 <= lv.size(); z += 16) { float v[4]; std::memcpy(v, lv.data() + z, 16); if (v[2] >= 2.0f) pairs++; }
            }
            out.rest.push_back(rest);
            out.pairs.push_back(pairs);
            out.settleLeft.push_back(FaldTestSettleLeft(m));
            out.costly.push_back((!FaldTestLastPartial(m) || probe.ran[FALD_HP_CONV0] || probe.ran[FALD_HP_CONV1] || probe.ran[FALD_HP_PIXEL_FULL] ||
                                  probe.ran[FALD_HP_STAT0_FULL] || probe.ran[FALD_HP_STAT1_FULL]) ? 1 : 0);
            FaldReturn(m);
            std::vector<unsigned char> px = ReadBackTex(w.dev, w.ic, hm.back);
            out.hash.push_back(HookFnvLine(px));
            out.kept.push_back(sched[i].keep ? std::move(px) : std::vector<unsigned char>());
        }
        g_faldTestNowQpc = 0;
    }
    g_faldClockRestOverride = -1;
    const HkRestRun& U = runs[0]; const HkRestRun& R = runs[1];
    REQUIRE((int)U.hash.size() == n);
    REQUIRE((int)R.hash.size() == n);
    REQUIRE((int)runs[2].hash.size() == n);

    // the unheld layer never rests; the overlay as shipped is the hook as shipped
    int firstRest = -1, restPresents = 0, uCostlyStill = 0, rCostlyStill = 0, uCostlyAtRest = 0;
    for (int i = 0; i < n; i++) {
        CHECK_MESSAGE(U.rest[i] != 1, "present " << i << ": the clock rested with g_faldClockRestOverride = 0");
        CHECK_MESSAGE(runs[2].hash[i] == R.hash[i], "present " << i << ": the overlay's output differs from the hook's (both as shipped)");
        if (R.rest[i] == 1) { restPresents++; if (firstRest < 0) firstRest = i; }
        if (sched[i].kind == 0) { uCostlyStill += U.costly[i]; rCostlyStill += R.costly[i]; if (R.rest[i] == 1) uCostlyAtRest += U.costly[i]; }
    }
    // (1) the still desktop: at rest before the first edit, and from the first rest to that edit every present is at rest,
    // costs no convolution and no whole-frame pass, and shows a frame U produced since the last content present
    int firstEdit = 0;
    for (int i = 1; i < n; i++) if (sched[i].kind >= 2) { firstEdit = i; break; }
    REQUIRE(firstEdit > 0);
    CHECK_MESSAGE((firstRest > 0 && firstRest < firstEdit), "the clock did not come to rest on the still desktop (first rest at present " << firstRest << ")");
    if (firstRest > 0 && firstRest < firstEdit) {
        CHECK_MESSAGE(R.hash[firstRest - 1] == U.hash[firstRest - 1], "the run before the first rest is not the unheld layer's");
        for (int i = firstRest; i < firstEdit; i++) {
            CHECK_MESSAGE(R.rest[i] == 1, "present " << i << ": a still desktop, and the clock left its rest");
            CHECK_MESSAGE(R.costly[i] == 0, "present " << i << ": at rest, and a convolution or a whole-frame pass ran");
            bool inSet = false;
            for (int j = 0; j <= i && !inSet; j++) inSet = U.hash[j] == R.hash[i];
            CHECK_MESSAGE(inSet, "present " << i << ": the frame at rest is not one the unheld layer produced");
        }
    }
    // (2) / (3) the edits
    for (int i = firstEdit; i < n; i++) {
        const int kind = sched[i].kind;
        if (kind < 2 || i + 1 >= n) continue;
        const std::string id = "present " + std::to_string(i) + " (edit kind " + std::to_string(kind) + ")";
        if (kind == 2) {            // the same pixels: nothing moved
            CHECK_MESSAGE(R.rest[i] == 1, id << ": the content present itself (the clock sees the previous target)");
            CHECK_MESSAGE(R.costly[i] == 0, id << ": the same pixels, and a convolution or a whole-frame pass ran");
            CHECK_MESSAGE(R.rest[i + 1] == 1, id << ": the present after the same pixels left the rest");
            // the settle hold: armed by the content present, ended by the readback of a clock run at rest after it
            CHECK_MESSAGE(R.settleLeft[i] > 0u, id << ": the content present should arm the settle hold");
            bool ended = false;
            for (int j = i + 1; j <= i + 5 && j < n; j++) if (R.settleLeft[j] == 0u) ended = true;
            CHECK_MESSAGE(ended, id << ": the settle hold did not end within five presents at rest");
            CHECK_MESSAGE(U.settleLeft[((i + 5 < n - 1) ? i + 5 : n - 1)] > 0u, id << ": the unheld layer's settle hold should still run");
        }
        if (kind == 4 || kind == 5) {   // drives move: the next present's clock run is not at rest, and it pays
            CHECK_MESSAGE(R.rest[i + 1] == 0, id << ": the present after a moved drive found the clock at rest");
            CHECK_MESSAGE(R.costly[i + 1] == 1, id << ": the present after a moved drive ran no convolution");
        }
        if (kind == 3)
            MESSAGE(id << ": after the dark patch the clock is " << std::string(R.rest[i + 1] == 1 ? "at rest (no drive moved)" : "not at rest (a drive moved)")
                    << ", the present after it " << std::string(R.costly[i + 1] ? "paid in full" : "ran no convolution"));
    }
    // it rests again after the white patch (before the patch goes black)
    {
        int white = -1, black = -1;
        for (int i = 0; i < n; i++) { if (sched[i].kind == 4) white = i; if (sched[i].kind == 5) black = i; }
        bool again = false;
        for (int i = white + 2; i < black; i++) if (R.rest[i] == 1) again = true;
        CHECK_MESSAGE(again, "the clock did not come to rest again after the white patch");
    }
    CHECK(rCostlyStill <= uCostlyStill);
    // (4) how far the picture at rest is from the unheld layer's: per kept present
    size_t worstComp = 0; double worstAbs = 0.0; int differing = 0, kept = 0, worstAt = -1;
    for (int i = 0; i < n; i++) {
        if (U.kept[i].empty() || R.kept[i].empty()) continue;
        kept++;
        if (U.kept[i] == R.kept[i]) continue;
        differing++;
        const uint16_t* a = (const uint16_t*)U.kept[i].data(); const uint16_t* b = (const uint16_t*)R.kept[i].data();
        size_t comp = 0; double mx = 0.0;
        for (size_t j = 0; j < U.kept[i].size() / 2; j++) {
            if (a[j] == b[j]) continue;
            comp++;
            auto half = [](uint16_t h) { const int e = (h >> 10) & 0x1F, mt = h & 0x3FF; const double v = e == 0 ? std::ldexp((double)mt, -24) : std::ldexp((double)(mt | 0x400), e - 25); return (h & 0x8000) ? -v : v; };
            { const double dv = std::fabs(half(a[j]) - half(b[j])); if (dv > mx) mx = dv; }
        }
        if (comp > worstComp) worstComp = comp;
        if (mx > worstAbs) { worstAbs = mx; worstAt = i; }
    }
    MESSAGE("the clock at rest (WARP, " << kClockW << " x " << kClockH << ", " << n << " presents): first rest at present " << firstRest << ", " << restPresents
            << " clock runs at rest; still presents that ran a convolution or a whole-frame pass: unheld " << uCostlyStill << " (" << uCostlyAtRest
            << " of them where the shipped layer rests), as shipped " << rCostlyStill << "; zones with a toggle pair at the end: " << R.pairs[n - 1]
            << "; of " << kept << " kept presents " << differing << " differ from the unheld layer's, at most " << worstComp << " components, max "
            << worstAbs * 80.0 << " nits (present " << worstAt << ")");
    CHECK_MESSAGE(worstAbs * 80.0 <= 1.0, "the picture at rest is further from the unheld layer's than 1 nit");
}

// ---------------------------------------------------------------------------------------------------------------------
// The clock at rest, the bookkeeping alone (shared/fald_temporal.h FaldClockRestBegin / FaldClockRestNote; no D3D): the
// flags a clock run is given, what a readback's words mean, and which readback may end the settle hold.
// ---------------------------------------------------------------------------------------------------------------------
TEST_CASE("FALD: the clock at rest - a clock run's flags, the readback's verdict and the settle hold (no D3D)") {
    struct Restore { ~Restore() { g_faldClockRestOverride = -1; } } restore;
    g_faldClockRestOverride = -1;
    const uint32_t A = FALD_CLOCK_REST_ALLOWED, RS = FALD_CLOCK_REST_RESET, ST = FALD_CLOCK_REST_STILL;
    FaldTemporalState r;
    // the first clock run after a seed: the levels start over and the pass may not rest (its maps are not written yet)
    FaldClockRestBegin(&r);
    CHECK(r.clkRunSeq == 1u);
    CHECK(r.clkRestFlags == (RS | ST));
    // the next: allowed, still
    FaldClockRestBegin(&r);
    CHECK(r.clkRunSeq == 2u);
    CHECK(r.clkRestFlags == (A | ST));
    // that run had new content: it arms the hold and its target comes from content
    FaldTemporalRun run = {};
    run.mode = FALD_TEMPORAL_PANEL; run.panel = true; run.clock = FaldClockPlan{ true, true, false, true };
    r.clkElapsed = 1;
    FaldTemporalEndRun(&r, run, true);
    const unsigned int hold = FaldPanelClockSettleFrames(r.clkClosure);
    CHECK(r.settleLeft == hold);
    CHECK(r.clkArmSeq == 2u);
    FaldClockRestBegin(&r);                                  // run 3 watches the target the content run committed
    CHECK(r.clkRestFlags == A);
    FaldTemporalEndRun(&r, run, false);                      // a still run: the hold pays its refresh, the next watch is still
    CHECK(r.settleLeft == hold - 1u);
    // readbacks. Run 2 rested, but it watched the target from BEFORE the arming frame: the hold stays
    CHECK(FaldClockRestNote(&r, 0u, 2u, A | ST));
    CHECK(r.settleLeft == hold - 1u);
    CHECK(r.clkRestRuns == 1ull);
    // run 3 did not rest (a zone was not confined: the mark is its number)
    CHECK_FALSE(FaldClockRestNote(&r, 3u, 3u, A));
    CHECK(r.settleLeft == hold - 1u);
    CHECK_FALSE(r.clkRestKnown);
    // run 4 rests, after the arming: nothing is left to settle
    FaldClockRestBegin(&r);
    CHECK(r.clkRestFlags == (A | ST));
    CHECK(FaldClockRestNote(&r, 3u, 4u, A | ST));
    CHECK(r.settleLeft == 0u);
    CHECK(r.clkRestRuns == 2ull);
    CHECK(r.clkRestKnown);
    // an older or repeated readback, one from the future, one of a run that was not allowed to rest: no verdict
    CHECK_FALSE(FaldClockRestNote(&r, 0u, 3u, A));
    CHECK_FALSE(FaldClockRestNote(&r, 0u, 4u, A));
    CHECK_FALSE(FaldClockRestNote(&r, 0u, 9u, A));
    CHECK(r.clkRestRuns == 2ull);
    FaldClockRestBegin(&r);
    CHECK_FALSE(FaldClockRestNote(&r, 0u, 5u, ST));           // (the flags it ran with: not ALLOWED)
    // the seam: never allowed
    g_faldClockRestOverride = 0;
    FaldClockRestBegin(&r);
    CHECK((r.clkRestFlags & A) == 0u);
    g_faldClockRestOverride = -1;
    // a layer-off period forgets the levels: the next clock run starts them over and may not rest
    FaldTemporalIdle(&r);
    FaldClockRestBegin(&r);
    CHECK((r.clkRestFlags & RS) != 0u);
    CHECK((r.clkRestFlags & A) == 0u);
    FaldClockRestBegin(&r);
    CHECK((r.clkRestFlags & A) != 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// ALWAYS ON (no DLC/results fixture, no env): the hook's layer against the overlay's on the synthetic panel of
// tests/test_fald_change.cpp (FaldSynthPanel: 8 x 6 zones of 80 x 45 px, FLD4 HDR; FaldSynthFrame: 640 x 270). The
// overlay (src/fald.cpp, its own WARP device) is the reference; the hook (dwm_hook/hook_fald.cpp) runs the same frames
// on another. Cases: the full and the change-driven paths with the core C / KC5 and the starfield off / on; the panel
// clock on a SET time (g_faldTestNowQpc: no waiting, no slipped schedule); the frame-changed word; a held run (the core
// governor's cap); and the adversarial pixels — NaN and +Inf in the composed frame.
// ---------------------------------------------------------------------------------------------------------------------
#ifdef FALD_RUN_HAS_RECTS
#include <DirectXPackedVector.h>
std::vector<char> FaldSynthPanel(unsigned int cols, unsigned int rows, unsigned int cellW, unsigned int cellH, float curveExp,
                                 float kernelScale);   // tests/test_fald_change.cpp
std::vector<uint16_t> FaldSynthFrame(int W, int H);
uint16_t FaldSynthHalf(float v);

namespace {
constexpr int kSyW = 640, kSyH = 270;

struct SyPanelFile {
    std::wstring path;
    explicit SyPanelFile(const std::vector<char>& bytes) {
        wchar_t dir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, dir);
        path = std::wstring(dir) + L"dlut_fald_hook_synth_" + std::to_wstring(GetCurrentProcessId()) + L".bin";
        std::ofstream f(path, std::ios::binary);
        f.write(bytes.data(), (std::streamsize)bytes.size());
    }
    ~SyPanelFile() { DeleteFileW(path.c_str()); }
};
std::vector<unsigned char> SyBytes(const std::vector<uint16_t>& f) {
    std::vector<unsigned char> b(f.size() * 2);
    std::memcpy(b.data(), f.data(), b.size());
    return b;
}
void SyPatch(std::vector<unsigned char>& f, const RECT& rc, uint16_t value) {
    for (LONG y = rc.top; y < rc.bottom; y++)
        for (LONG x = rc.left; x < rc.right; x++)
            for (int c = 0; c < 3; c++) std::memcpy(&f[((size_t)y * kSyW + x) * 8 + c * 2], &value, 2);
}
// every test seam these cases set, put back however a case ends
struct SyRestore {
    int hold = g_faldCoreHoldOverride, partial = g_faldPartialOverride, rest = g_faldClockRestOverride, starFuse = g_faldStarFuseOverride;
    long long now = g_faldTestNowQpc;
    ~SyRestore() {
        g_faldCoreHoldOverride = hold; g_faldPartialOverride = partial; g_faldClockRestOverride = rest; g_faldStarFuseOverride = starFuse;
        g_faldTestNowQpc = now;
    }
};
// the shared config's tuning tail as the host writes it: the starfield's defaults (src/types.h FaldStarfieldSettings),
// LED lag, the refresh period
DwmHookFaldTuning SyTuning(unsigned int tempMode, float refreshMs) {
    DwmHookFaldTuning t = {};
    t.starEven = 0.8f; t.starTargetGain = 1.0f; t.starTargetSigma = 0.0f; t.starKeepNits = 100.0f; t.starCapNits = 0.0f;
    t.starStrength = 1.0f; t.starAreaLo = 40.0f; t.starAreaHi = 160.0f; t.starPeakHi = 0.0f; t.starNbLo = 0.15f; t.starNbHi = 0.30f;
    t.starReach = 2u; t.starEvenReach = 8u;
    t.tempMode = tempMode; t.tempClockClosure = FALD_CLOCK_CLOSURE_DEFAULT; t.tempClockParity = -1;
    t.refreshMs = refreshMs;
    return t;
}
// The overlay's layer on its own WARP device (OverlayClockRef generalised: any panel, core mode, LED lag, period).
struct SyOverlay {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ic = nullptr; ID3D11VertexShader* vs = nullptr;
    ID3D11Texture2D* target = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    MonitorContext ctx;
    bool ok = false;
    SyOverlay(const std::wstring& panel, bool star, unsigned int coreMode, unsigned int temporal, float periodMs) {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic))) return;
        g_device = dev; g_context = ic;
        static const char* vsSrc = "struct O { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };"
                                   "O main(uint id : SV_VertexID) { O o; o.uv = float2((id << 1) & 2, id & 2);"
                                   "o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }";
        ID3DBlob* b = nullptr;
        if (FAILED(D3DCompile(vsSrc, std::strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &b, nullptr))) return;
        dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
        b->Release();
        if (!vs || !InitFaldShaders()) return;
        if (!Reopen(panel, star, coreMode, temporal, periodMs)) return;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kSyW; td.Height = kSyH; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &target)) && SUCCEEDED(dev->CreateRenderTargetView(target, nullptr, &rtv));
    }
    // The layer built anew for another configuration on the same device (no state of the one before is left)
    bool Reopen(const std::wstring& panel, bool star, unsigned int coreMode, unsigned int temporal, float periodMs) {
        FaldReleaseResources(&ctx);
        ctx.width = kSyW; ctx.height = kSyH; ctx.isHDREnabled = true; ctx.isFP16SDR = false;
        ctx.swapchainFormat = DXGI_FORMAT_R16G16B16A16_FLOAT; ctx.frameTimeExactMs = periodMs;
        FaldSettings& fs = ctx.hdrColorCorrection.fald;
        fs.enabled = true; fs.paramsPath = panel; fs.star.enabled = star; fs.coreMode = coreMode;
        fs.star.autoTune = false;                    // CUSTOM: SyTuning's numbers (a case of the AUTO resolve sets it itself)
        fs.temporalMode = temporal; fs.clockParity = -1; fs.clockClosure = FALD_CLOCK_CLOSURE_DEFAULT;
        return FaldEnsureResources(&ctx, fs);
    }
    ~SyOverlay() {
        if (rtv) rtv->Release();
        if (target) target->Release();
        FaldReleaseResources(&ctx);
        ReleaseFaldShaders();
        if (vs) vs->Release();
        g_context = nullptr; g_device = nullptr;
        if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); }
        if (dev) dev->Release();
    }
    // the whole frame into the intermediate (the overlay's capture), the run with the rects (null = unknown: full), the
    // caller's frame-changed word (null = none)
    std::vector<unsigned char> Run(const std::vector<unsigned char>& frame, bool newContent, unsigned long long key,
                                   const std::vector<RECT>* rects = nullptr, ID3D11Buffer* word = nullptr) {
        D3D11_VIEWPORT vp = { 0, 0, (float)kSyW, (float)kSyH, 0, 1 };
        ic->RSSetViewports(1, &vp);
        ic->VSSetShader(vs, nullptr, 0);
        ic->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ic->UpdateSubresource(ctx.fald->inter, 0, nullptr, frame.data(), (UINT)kSyW * 8u, 0);
        std::vector<FaldChangeRect> rc;
        if (rects) for (const RECT& r : *rects) rc.push_back({ (int)r.left, (int)r.top, (int)r.right, (int)r.bottom });
        FaldRunPasses(&ctx, rtv, newContent, key, rects ? rc.data() : nullptr, rects ? (int)rc.size() : -1, word, 4u);
        ic->Flush();
        return ReadBackTex(dev, ic, target);
    }
};
// a frame-changed word's buffer, (4, moved, 0, 0) as the smoothing pass writes it, on either device
ID3D11Buffer* SyWordBuffer(ID3D11Device* dev) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    const uint32_t init[4] = { 4u, 0u, 0u, 0u };
    D3D11_SUBRESOURCE_DATA sd = { init, 0, 0 };
    ID3D11Buffer* word = nullptr;
    return SUCCEEDED(dev->CreateBuffer(&bd, &sd, &word)) ? word : nullptr;
}
// a full present (one full-frame dirty rect), primed (the clean copy) within a few
HookMonitor::Result SyPrime(HookMonitor& hm) {
    HookMonitor::Result r;
    for (int i = 0; i < 3; i++) { r = hm.Present(true, false); if (r.ran || r.err != "unprimed") break; }
    return r;
}
std::string SyCfg(unsigned int coreMode, int star) {
    return std::string("core ") + FaldCoreModeName(coreMode) + " star " + std::to_string(star);
}
struct SyStep { RECT rc; float value; bool newContent; const char* what; };
const SyStep kSySteps[] = {
    { { 100, 200, 140, 230 }, 0.004f, true, "a dark 40 x 30 patch" },
    { { 250, 100, 280, 130 }, 12.0f, true, "a bright 30 x 30 patch" },
    { { 0, 0, 0, 0 }, 0.0f, false, "no new content" },
    { { 79, 44, 81, 46 }, 3.0f, true, "a 2 x 2 patch across four zones' corner" },
    { { 500, 30, 502, 32 }, 25.0f, true, "a 2 x 2 speck" },
    { { 250, 100, 280, 130 }, 0.0f, true, "the bright patch to black" },
    { { 320, 135, 321, 136 }, 40.0f, true, "a one-pixel kick" },
};
}  // namespace

TEST_CASE("FALD hook: the hook's full and change-driven paths equal the overlay's on a synthetic panel (WARP, always on)") {
    const SyRestore restore;
    g_faldCoreHoldOverride = 0;                      // no held runs (their own case below)
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const std::vector<unsigned char> base = SyBytes(FaldSynthFrame(kSyW, kSyH));
    const int n = (int)(sizeof(kSySteps) / sizeof(kSySteps[0]));
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
        for (int star = 0; star < 2; star++) {
            // the reference: the overlay's full path on every frame
            std::vector<std::vector<unsigned char>> ref;
            {
                g_faldPartialOverride = 0;
                SyOverlay ov(panel.path, star != 0, coreMode, 0, 16.667f);
                REQUIRE(ov.ok);
                std::vector<unsigned char> frame = base;
                unsigned long long key = 100;
                ref.push_back(ov.Run(frame, true, key));
                for (const SyStep& s : kSySteps) {
                    if (s.newContent) { SyPatch(frame, s.rc, FaldSynthHalf(s.value)); key++; }
                    ref.push_back(ov.Run(frame, s.newContent, key));
                }
            }
            const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
            for (int partialPath = 0; partialPath < 2; partialPath++) {
                g_faldPartialOverride = partialPath ? -1 : 0;
                HookWarp w;
                REQUIRE(w.ok);
                Staged staged(panel.path, true);
                REQUIRE(staged.ok);
                REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
                HookMonitor hm(w, kSyW, kSyH, true, star != 0);
                hm.coreMode = coreMode; hm.tuning = &tuning;
                hm.frame = base;
                HookMonitor::Result r = SyPrime(hm);
                REQUIRE_MESSAGE(r.ran, r.err);
                CHECK_MESSAGE(ReadBackTex(w.dev, w.ic, hm.back) == ref[0], SyCfg(coreMode, star) << ": the first frame differs from the overlay's");
                int partials = 0;
                for (int i = 0; i < n; i++) {
                    const SyStep& s = kSySteps[i];
                    if (s.newContent) SyPatch(hm.frame, s.rc, FaldSynthHalf(s.value));
                    std::vector<RECT> rects;
                    if (s.newContent) rects.push_back(s.rc);
                    if (partialPath) r = hm.Present(s.newContent, false, s.newContent ? &rects : nullptr);
                    else r = hm.Present(s.newContent, false);
                    REQUIRE_MESSAGE(r.ran, SyCfg(coreMode, star) << " " << s.what << ": " << r.err);
                    if (r.lastPartial) partials++;
                    CHECK_MESSAGE(ReadBackTex(w.dev, w.ic, hm.back) == ref[(size_t)i + 1], SyCfg(coreMode, star)
                                  << (partialPath ? " change-driven" : " full") << " step " << i << " (" << s.what << "): the hook differs from the overlay");
                }
                if (partialPath) CHECK_MESSAGE(partials == n, SyCfg(coreMode, star) << ": " << partials << " of " << n << " presents partial");
                else CHECK_MESSAGE(partials == 0, SyCfg(coreMode, star) << ": the forced full path ran " << partials << " partial presents");
            }
        }
}

// The panel clock (LED lag mode 3) on a SET time: every run's time is t0 + N refresh periods (g_faldTestNowQpc, both
// hosts), so the elapsed refreshes k are exact and nothing waits. The overlay's full path, the hook's full path and its
// change-driven path, present for present; the clock never rests here (g_faldClockRestOverride = 0: the unheld layer).
TEST_CASE("FALD hook: the panel clock on a set time equals the overlay's, full and change-driven (WARP, always on)") {
    const SyRestore restore;
    g_faldCoreHoldOverride = 0;
    g_faldClockRestOverride = 0;
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const std::vector<unsigned char> base = SyBytes(FaldSynthFrame(kSyW, kSyH));
    const float periodMs = 1000.0f / 60.0f;
    struct ClkStep { int k; RECT rc; float value; bool newContent, fullRect; const char* what; };
    const ClkStep steps[] = {
        { 0, { 0, 0, 0, 0 }, 0.0f, true, true, "the first frame: the seeding run" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still (settle)" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still (settle)" },
        { 2, { 160, 90, 400, 225 }, 10.0f, true, true, "a new frame (a bright block)" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still" },
        { 1, { 500, 200, 540, 230 }, 0.004f, true, false, "a dark 40 x 30 patch" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still" },
        { 3, { 160, 90, 400, 225 }, 0.0f, true, true, "a new frame after three refreshes (the block black)" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still" },
        { 2, { 0, 0, 0, 0 }, 0.0f, false, false, "still after two refreshes" },
        { 1, { 40, 40, 100, 90 }, 1.0f, true, false, "a 60 x 50 white patch" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still" },
        { 1, { 600, 20, 602, 22 }, 25.0f, true, false, "a 2 x 2 speck" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still" },
        { 1, { 0, 0, 0, 0 }, 0.0f, false, false, "still" },
    };
    const int n = (int)(sizeof(steps) / sizeof(steps[0]));
    const long long periodQpc = (long long)((double)periodMs * (double)HkQpcFreq() / 1000.0);
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 }) {
        std::vector<std::vector<unsigned char>> outs[3];
        std::vector<unsigned long long> ks[3];
        for (int pass = 0; pass < 3; pass++) {
            g_faldPartialOverride = pass == 2 ? -1 : 0;
            const long long t0 = HkQpc();
            long long N = 0;
            if (pass == 0) {
                SyOverlay ov(panel.path, true, coreMode, FALD_TEMPORAL_PANEL, periodMs);
                REQUIRE(ov.ok);
                std::vector<unsigned char> frame = base;
                for (int i = 0; i < n; i++) {
                    const ClkStep& s = steps[i];
                    if (s.newContent && i > 0) SyPatch(frame, s.rc, FaldSynthHalf(s.value));
                    N += s.k;
                    g_faldTestNowQpc = t0 + N * periodQpc;
                    outs[0].push_back(ov.Run(frame, s.newContent, 0x9E3779B97F4A7C15ull));
                    ks[0].push_back(i == 0 ? 0ull : ov.ctx.fald->clkElapsed);
                }
            } else {
                const DwmHookFaldTuning tuning = SyTuning(FALD_TEMPORAL_PANEL, periodMs);
                HookWarp w;
                REQUIRE(w.ok);
                Staged staged(panel.path, true);
                REQUIRE(staged.ok);
                REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
                HookMonitor hm(w, kSyW, kSyH, true, true);
                hm.coreMode = coreMode; hm.tuning = &tuning;
                hm.frame = base;
                for (int i = 0; i < n; i++) {
                    const ClkStep& s = steps[i];
                    if (s.newContent && i > 0) SyPatch(hm.frame, s.rc, FaldSynthHalf(s.value));
                    std::vector<RECT> rects;
                    if (s.newContent && !s.fullRect) rects.push_back(s.rc);
                    N += s.k;
                    g_faldTestNowQpc = t0 + N * periodQpc;
                    HookMonitor::Result r;
                    if (i == 0) r = SyPrime(hm);
                    else if (pass == 2 && !rects.empty()) r = hm.Present(true, false, &rects);
                    else r = hm.Present(s.newContent, false);
                    REQUIRE_MESSAGE(r.ran, "hook pass " << pass << " step " << i << ": " << r.err);
                    outs[pass].push_back(ReadBackTex(w.dev, w.ic, hm.back));
                    ks[pass].push_back(i == 0 ? 0ull : r.clockElapsed);
                    if (pass == 2) {
                        // the seed and the first clock run after it (the routing rule) are full, as is a whole new frame
                        const bool expectPartial = i >= 2 && !s.fullRect;
                        CHECK_MESSAGE(r.lastPartial == expectPartial, "core " << FaldCoreModeName(coreMode) << " change-driven step " << i
                                      << " (" << s.what << "): partial " << r.lastPartial << ", expected " << expectPartial);
                    }
                }
            }
            g_faldTestNowQpc = 0;
        }
        for (int i = 0; i < n; i++) {
            const ClkStep& s = steps[i];
            CHECK_MESSAGE((ks[0][i] == (unsigned long long)s.k && ks[1][i] == (unsigned long long)s.k && ks[2][i] == (unsigned long long)s.k),
                          "core " << FaldCoreModeName(coreMode) << " step " << i << " (" << s.what << "): k overlay " << ks[0][i]
                          << ", hook " << ks[1][i] << ", hook change-driven " << ks[2][i] << " (set: " << s.k << ")");
            CHECK_MESSAGE(outs[1][i] == outs[0][i], "core " << FaldCoreModeName(coreMode) << " step " << i << " (" << s.what << "): the hook differs from the overlay");
            CHECK_MESSAGE(outs[2][i] == outs[1][i], "core " << FaldCoreModeName(coreMode) << " step " << i << " (" << s.what << "): the hook's change-driven path differs from its full path");
        }
    }
}

// The frame-changed word (the dynamic peak) on the synthetic panel: the "pass" scales the whole frame; a step whose scale
// differs from the previous one moved the peak (word 1, the whole frame through the pass). The overlay's full path is
// the reference; the overlay's and the hook's change-driven paths with the word equal it; the hook's WITHOUT the word
// (the negative control) is wrong on the moved steps — the word is load-bearing.
TEST_CASE("FALD hook: the frame-changed word keeps both hosts' change-driven paths equal to the overlay's full path (WARP, always on)") {
    const SyRestore restore;
    g_faldCoreHoldOverride = 0;
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    std::vector<unsigned char> base = SyBytes(FaldSynthFrame(kSyW, kSyH));
    SyPatch(base, { 400, 20, 600, 120 }, FaldSynthHalf(4.0f));                  // a mid-grey region: drives between floor and ceiling
    SyPatch(base, { 0, 180, kSyW, kSyH }, 0);                                   // a black band: zone rows 4 and 5 wholly black
    auto scaleAll = [](std::vector<unsigned char>& f, float k) {
        for (size_t i = 0; i + 1 < f.size(); i += 2) {
            if ((i / 2) % 4 == 3) continue;                                     // alpha untouched
            uint16_t h; std::memcpy(&h, &f[i], 2);
            const uint16_t o = FaldSynthHalf(DirectX::PackedVector::XMConvertHalfToFloat(h) * k);
            std::memcpy(&f[i], &o, 2);
        }
    };
    struct Step { RECT rc; float value; float scale; const char* what; };
    const Step steps[] = {
        { { 100, 200, 140, 230 }, 0.0f, 1.0f, "a kick in a black zone, the pass as it was" },
        { { 100, 200, 140, 230 }, 0.0f, 0.5f, "the same kick, the pass 0.5 x (moved)" },
        { { 50, 50, 150, 100 }, 1.0f, 0.5f, "a white patch, the pass as it was" },
        { { 300, 240, 302, 242 }, 0.0f, 2.0f, "a kick in a black zone and the pass 2 x (moved)" },
        { { 300, 240, 302, 242 }, 0.0f, 2.0f, "the same kick, the pass as it was" },
        { { 300, 240, 302, 242 }, 0.0f, 0.25f, "the same kick, the pass 0.25 x (moved)" },
    };
    const int n = (int)(sizeof(steps) / sizeof(steps[0]));
    // the frames: what DWM composed (the clean copy) and what the pass made of it (the intermediate)
    std::vector<std::vector<unsigned char>> composed(1, base), passed(1, base);
    std::vector<bool> moved(1, false);
    {
        std::vector<unsigned char> c = base;
        float prev = 1.0f;
        for (const Step& s : steps) {
            SyPatch(c, s.rc, FaldSynthHalf(s.value));
            std::vector<unsigned char> p = c;
            if (s.scale != 1.0f) scaleAll(p, s.scale);
            composed.push_back(c); passed.push_back(p); moved.push_back(s.scale != prev);
            prev = s.scale;
        }
    }
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 }) {
        std::vector<std::vector<unsigned char>> ovFull, ovWord, hkWord, hkBare;
        for (int withWord = 0; withWord < 2; withWord++) {
            g_faldPartialOverride = withWord ? -1 : 0;
            SyOverlay ov(panel.path, true, coreMode, 0, 16.667f);
            REQUIRE(ov.ok);
            ID3D11Buffer* word = SyWordBuffer(ov.dev);
            REQUIRE(word != nullptr);
            auto& outs = withWord ? ovWord : ovFull;
            unsigned long long key = 300;
            outs.push_back(ov.Run(passed[0], true, key));
            for (int i = 1; i <= n; i++) {
                const uint32_t mw[4] = { 4u, moved[i] ? 1u : 0u, 0u, 0u };
                ov.ic->UpdateSubresource(word, 0, nullptr, mw, 0, 0);
                std::vector<RECT> rects = { steps[i - 1].rc };
                key++;
                outs.push_back(withWord ? ov.Run(passed[i], true, key, &rects, word) : ov.Run(passed[i], true, key));
            }
            word->Release();
        }
        for (int withWord = 0; withWord < 2; withWord++) {
            g_faldPartialOverride = -1;
            HookWarp w;
            REQUIRE(w.ok);
            Staged staged(panel.path, true);
            REQUIRE(staged.ok);
            REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
            HookMonitor hm(w, kSyW, kSyH, true, true);
            const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
            hm.coreMode = coreMode; hm.tuning = &tuning;
            ID3D11Buffer* word = SyWordBuffer(w.dev);
            REQUIRE(word != nullptr);
            hm.frameChangedBuf = withWord ? word : nullptr;
            auto& outs = withWord ? hkWord : hkBare;
            hm.frame = composed[0];
            hm.intermediateFrame = &passed[0];
            HookMonitor::Result r = SyPrime(hm);
            REQUIRE_MESSAGE(r.ran, r.err);
            outs.push_back(ReadBackTex(w.dev, w.ic, hm.back));
            for (int i = 1; i <= n; i++) {
                hm.frame = composed[i];
                hm.intermediateFrame = &passed[i];
                const uint32_t mw[4] = { 4u, moved[i] ? 1u : 0u, 0u, 0u };
                w.ic->UpdateSubresource(word, 0, nullptr, mw, 0, 0);
                hm.intermediateWhole = moved[i];
                std::vector<RECT> rects = { steps[i - 1].rc };
                r = hm.Present(true, false, &rects);
                REQUIRE_MESSAGE(r.ran, steps[i - 1].what << ": " << r.err);
                if (withWord) CHECK_MESSAGE(r.lastPartial, "core " << FaldCoreModeName(coreMode) << " hook with the word, step " << i << " should be partial");
                outs.push_back(ReadBackTex(w.dev, w.ic, hm.back));
            }
            hm.intermediateFrame = nullptr;
            word->Release();
        }
        int movedSteps = 0;
        for (int i = 0; i <= n; i++) {
            const std::string what = i == 0 ? "the first frame" : steps[i - 1].what;
            CHECK_MESSAGE(ovWord[i] == ovFull[i], "core " << FaldCoreModeName(coreMode) << " overlay with the word, step " << i << " (" << what << ") differs from its full path");
            CHECK_MESSAGE(hkWord[i] == ovFull[i], "core " << FaldCoreModeName(coreMode) << " hook with the word, step " << i << " (" << what << ") differs from the overlay's full path");
            if (i > 0 && moved[i]) {
                movedSteps++;
                CHECK_MESSAGE(hkBare[i] != ovFull[i], "core " << FaldCoreModeName(coreMode) << " hook WITHOUT the word, step " << i << " (" << what
                              << ") should be wrong (the negative control)");
            }
        }
        CHECK(movedSteps == 3);
    }
}

// A held run (the core governor's cap, g_faldCoreHoldOverride = 1) in both hosts on the synthetic panel: full on A, held
// on A (the same output), held on B (A's fields, B's picture), full on B — the hook's output equals the overlay's at each.
TEST_CASE("FALD hook: a held run equals the overlay's held run (WARP, always on)") {
    const SyRestore restore;
    g_faldPartialOverride = 0;
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const std::vector<unsigned char> A = SyBytes(FaldSynthFrame(kSyW, kSyH));
    std::vector<unsigned char> B = A;
    SyPatch(B, { 40, 40, 140, 120 }, FaldSynthHalf(1.0f));
    const int holds[4] = { 0, 1, 1, 0 };
    const unsigned long long heldExpect[4] = { 0, 1, 2, 2 };
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
        for (int star = 0; star < 2; star++) {
            std::vector<std::vector<unsigned char>> ov, hk;
            {
                SyOverlay o(panel.path, star != 0, coreMode, 0, 16.667f);
                REQUIRE(o.ok);
                for (int i = 0; i < 4; i++) {
                    g_faldCoreHoldOverride = holds[i];
                    ov.push_back(o.Run(i < 2 ? A : B, true, 400 + (unsigned long long)i));
                    CHECK_MESSAGE(o.ctx.fald->heldRuns == heldExpect[i], SyCfg(coreMode, star) << " overlay run " << i << ": held " << o.ctx.fald->heldRuns);
                }
            }
            {
                HookWarp w;
                REQUIRE(w.ok);
                Staged staged(panel.path, true);
                REQUIRE(staged.ok);
                REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
                HookMonitor hm(w, kSyW, kSyH, true, star != 0);
                const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
                hm.coreMode = coreMode; hm.tuning = &tuning;
                for (int i = 0; i < 4; i++) {
                    g_faldCoreHoldOverride = holds[i];
                    hm.frame = i < 2 ? A : B;
                    HookMonitor::Result r = SyPrime(hm);
                    REQUIRE_MESSAGE(r.ran, r.err);
                    CHECK_MESSAGE(r.heldRuns == heldExpect[i], SyCfg(coreMode, star) << " hook run " << i << ": held " << r.heldRuns);
                    hk.push_back(ReadBackTex(w.dev, w.ic, hm.back));
                }
            }
            CHECK_MESSAGE(ov[1] == ov[0], SyCfg(coreMode, star) << ": the overlay's held run on the same frame should repeat the full run");
            CHECK_MESSAGE(ov[2] != ov[1], SyCfg(coreMode, star) << ": the overlay's held run on a new frame should show it");
            for (int i = 0; i < 4; i++)
                CHECK_MESSAGE(hk[i] == ov[i], SyCfg(coreMode, star) << " run " << i << " (hold " << holds[i] << "): the hook differs from the overlay");
        }
}

// Adversarial pixels in the composed frame (a broken app, a bad decoder): NaN must not count as lit content (the layer's
// fields must not move: the output outside the NaN region is the output of the same frame with the region BLACK, byte for
// byte) and +Inf must not poison the fields (no NaN anywhere in the output; the +Inf pixels themselves come out as
// positive, non-NaN light, never black). Both hosts, the core C / KC5, the starfield off / on; full runs.
namespace {
bool SyHalfNaN(uint16_t h) { return (h & 0x7C00u) == 0x7C00u && (h & 0x03FFu) != 0; }
bool SyHalfInf(uint16_t h) { return (h & 0x7FFFu) == 0x7C00u; }
struct SyAdversarial {
    std::vector<unsigned char> Z, N, Wt, I;   // the region black / NaN / white; +Inf inside the speck
    RECT region = { 20, 150, 60, 180 }, inf = { 97, 203, 99, 205 };
    SyAdversarial() {
        const std::vector<unsigned char> base = SyBytes(FaldSynthFrame(kSyW, kSyH));
        Z = base; SyPatch(Z, region, 0);
        N = base; SyPatch(N, region, 0x7E00);
        Wt = base; SyPatch(Wt, region, FaldSynthHalf(10.0f));
        I = base; SyPatch(I, inf, 0x7C00);
    }
    static bool In(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
};
// out-of-region equality, finiteness and the +Inf pixels' rule; empty = all held, else a short reason
std::string SyCheckAdversarial(const SyAdversarial& a, const std::vector<unsigned char>& z, const std::vector<unsigned char>& nOut,
                               const std::vector<unsigned char>& w, const std::vector<unsigned char>& iOut) {
    std::string why;
    if (z.size() != (size_t)kSyW * kSyH * 8 || nOut.size() != z.size() || w.size() != z.size() || iOut.size() != z.size()) return "readback size";
    size_t nDiff = 0, nNonFinite = 0, wDiff = 0, iNaN = 0, iNonFinite = 0, infBad = 0;
    for (int y = 0; y < kSyH; y++)
        for (int x = 0; x < kSyW; x++)
            for (int c = 0; c < 3; c++) {
                const size_t o = ((size_t)y * kSyW + x) * 8 + (size_t)c * 2;
                uint16_t hz, hn, hw, hi;
                std::memcpy(&hz, &z[o], 2); std::memcpy(&hn, &nOut[o], 2); std::memcpy(&hw, &w[o], 2); std::memcpy(&hi, &iOut[o], 2);
                if (!SyAdversarial::In(a.region, x, y)) {
                    if (hn != hz) nDiff++;
                    if (SyHalfNaN(hn) || SyHalfInf(hn)) nNonFinite++;
                    if (hw != hz) wDiff++;
                }
                if (SyHalfNaN(hi)) iNaN++;
                if (SyAdversarial::In(a.inf, x, y)) {
                    if (SyHalfNaN(hi) || (hi & 0x8000u) || (hi & 0x7FFFu) == 0) infBad++;
                } else if (SyHalfInf(hi)) iNonFinite++;
            }
    if (nDiff) why += "NaN frame: " + std::to_string(nDiff) + " channels outside the region differ from the black-region frame; ";
    if (nNonFinite) why += "NaN frame: " + std::to_string(nNonFinite) + " non-finite channels outside the region; ";
    if (!wDiff) why += "sanity: a WHITE region moved nothing outside it (the case cannot see a NaN counted as light); ";
    if (iNaN) why += "+Inf frame: " + std::to_string(iNaN) + " NaN channels; ";
    if (iNonFinite) why += "+Inf frame: " + std::to_string(iNonFinite) + " infinite channels outside the +Inf pixels; ";
    if (infBad) why += "+Inf frame: " + std::to_string(infBad) + " channels of the +Inf pixels NaN, negative or black; ";
    return why;
}
}  // namespace

TEST_CASE("FALD hook + overlay: NaN pixels are not light and +Inf pixels poison nothing (WARP, always on)") {
    const SyRestore restore;
    g_faldCoreHoldOverride = 0;
    g_faldPartialOverride = 0;
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const SyAdversarial a;
    const std::vector<unsigned char>* frames[4] = { &a.Z, &a.N, &a.Wt, &a.I };
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
        for (int star = 0; star < 2; star++) {
            std::vector<std::vector<unsigned char>> ov, hk;
            {
                SyOverlay o(panel.path, star != 0, coreMode, 0, 16.667f);
                REQUIRE(o.ok);
                for (int i = 0; i < 4; i++) ov.push_back(o.Run(*frames[i], true, 500 + (unsigned long long)i));
            }
            {
                HookWarp w;
                REQUIRE(w.ok);
                Staged staged(panel.path, true);
                REQUIRE(staged.ok);
                REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
                HookMonitor hm(w, kSyW, kSyH, true, star != 0);
                const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
                hm.coreMode = coreMode; hm.tuning = &tuning;
                for (int i = 0; i < 4; i++) {
                    hm.frame = *frames[i];
                    HookMonitor::Result r = SyPrime(hm);
                    REQUIRE_MESSAGE(r.ran, r.err);
                    hk.push_back(ReadBackTex(w.dev, w.ic, hm.back));
                }
            }
            const std::string ovWhy = SyCheckAdversarial(a, ov[0], ov[1], ov[2], ov[3]);
            const std::string hkWhy = SyCheckAdversarial(a, hk[0], hk[1], hk[2], hk[3]);
            CHECK_MESSAGE(ovWhy.empty(), SyCfg(coreMode, star) << " overlay: " << ovWhy);
            CHECK_MESSAGE(hkWhy.empty(), SyCfg(coreMode, star) << " hook: " << hkWhy);
        }
}

// ---------------------------------------------------------------------------------------------------------------------
// The fast paths (2026-12, Wave 1-B): a held run that draws only its rects (E4), the layer reading the clean copy itself
// when no LUT / tone map pass runs (E3: no intermediate), the conv variants' tables made on demand and the tune scratch
// released (lazy conv), and the host's conv hint. Every one must leave the picture byte for byte what the slow path drew.
// Synthetic panel, WARP, always on (no environment variable).
// ---------------------------------------------------------------------------------------------------------------------
#ifdef FALD_RUN_HAS_CLEAN_SOURCE
#include "../shared/fald_shader.h"   // FaldConvSoOf
namespace {
unsigned int HkBits(unsigned int v) { unsigned int n = 0; for (; v; v &= v - 1u) n++; return n; }
// every seam these cases set, put back however a case ends (with SyRestore's)
struct HkFastRestore {
    int heldRects = g_faldHeldRectsOverride, tune = g_faldConvTuneOverride;
    std::string cache = g_faldConvTuneCachePath;
    ~HkFastRestore() { g_faldHeldRectsOverride = heldRects; g_faldConvTuneOverride = tune; g_faldConvTuneCachePath = cache; }
};
}  // namespace

// E4: the governor holds two runs (g_faldCoreHoldOverride 1) while two rects change. With the held runs' rects
// (g_faldHeldRectsOverride -1) each held present draws only its rects with the standing fields and keeps them; the next
// run that is not held re-sweeps their zones (change-driven) and drops them. With the seam at 0 every held present draws
// the whole frame and the next run is full. The back buffer must be the same bytes after every present.
TEST_CASE("FALD hook: a held run that draws only its rects equals the whole-frame held run, and the next run takes the rects (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const std::vector<unsigned char> base = SyBytes(FaldSynthFrame(kSyW, kSyH));
    struct HeldStep { RECT rc; float value; int hold; const char* what; };
    const HeldStep steps[] = {
        { { 100, 60, 160, 110 }, 9.0f, 1, "held: a bright patch" },
        { { 330, 150, 372, 190 }, 0.01f, 1, "held: a dark patch in another zone" },
        { { 500, 30, 504, 34 }, 30.0f, 0, "not held: a speck (re-sweeps the held rects' zones)" },
        { { 0, 0, 0, 0 }, 0.0f, 0, "not held: no new content" },
    };
    const int n = (int)(sizeof(steps) / sizeof(steps[0]));
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
        for (int star = 0; star < 2; star++) {
            std::vector<std::vector<unsigned char>> out[2];
            for (int rectsMode = 0; rectsMode < 2; rectsMode++) {      // 0: whole-frame held runs, 1: the held runs' rects
                g_faldHeldRectsOverride = rectsMode ? -1 : 0;
                g_faldCoreHoldOverride = 0;
                g_faldPartialOverride = 0;
                HookWarp w;
                REQUIRE(w.ok);
                Staged staged(panel.path, true);
                REQUIRE(staged.ok);
                REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
                HookMonitor hm(w, kSyW, kSyH, true, star != 0);
                const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
                hm.coreMode = coreMode; hm.tuning = &tuning;
                hm.frame = base;
                HookMonitor::Result r = SyPrime(hm);
                REQUIRE_MESSAGE(r.ran, r.err);
                out[rectsMode].push_back(ReadBackTex(w.dev, w.ic, hm.back));
                unsigned int keptExpect = 0;
                for (int i = 0; i < n; i++) {
                    const HeldStep& s = steps[i];
                    const bool content = s.rc.right > s.rc.left;
                    g_faldCoreHoldOverride = s.hold;
                    // a held run needs a full plan; the run after the held ones takes the change-driven path
                    g_faldPartialOverride = s.hold ? 0 : -1;
                    if (content) SyPatch(hm.frame, s.rc, FaldSynthHalf(s.value));
                    std::vector<RECT> rects;
                    if (content) rects.push_back(s.rc);
                    r = hm.Present(content, false, content ? &rects : nullptr);
                    REQUIRE_MESSAGE(r.ran, SyCfg(coreMode, star) << " step " << i << " (" << s.what << "): " << r.err);
                    if (s.hold) {
                        CHECK_MESSAGE(r.runKind == 2u, SyCfg(coreMode, star) << " step " << i << ": run kind " << r.runKind << ", not held");
                        if (rectsMode) keptExpect++;
                    } else {
                        keptExpect = 0;
                    }
                    CHECK_MESSAGE(r.heldRectCount == keptExpect, SyCfg(coreMode, star) << (rectsMode ? " rects" : " whole") << " step " << i
                                  << " (" << s.what << "): " << r.heldRectCount << " held rects kept, " << keptExpect << " expected");
                    out[rectsMode].push_back(ReadBackTex(w.dev, w.ic, hm.back));
                }
            }
            REQUIRE(out[0].size() == out[1].size());
            for (size_t i = 0; i < out[0].size(); i++)
                CHECK_MESSAGE(out[1][i] == out[0][i], SyCfg(coreMode, star) << " present " << i
                              << ": the held runs' rects differ from the whole-frame held runs");
            CHECK_MESSAGE(out[0][1] != out[0][0], SyCfg(coreMode, star) << ": the first held present should show its patch");
        }
}

// E3: no LUT / tone map pass — the layer reads the clean copy (FaldRun useCleanAsSource) and the full-size intermediate
// is never made. The same frames with the copy into the intermediate (the path before) must give the same bytes, on the
// full and the change-driven paths, and the clean-source run must leave no intermediate behind.
TEST_CASE("FALD hook: with no LUT pass the layer reads the clean copy, makes no intermediate, and draws the same bytes (WARP, always on)") {
    const SyRestore restore;
    g_faldCoreHoldOverride = 0;
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const std::vector<unsigned char> base = SyBytes(FaldSynthFrame(kSyW, kSyH));
    const int n = (int)(sizeof(kSySteps) / sizeof(kSySteps[0]));
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
        for (int star = 0; star < 2; star++)
            for (int partialPath = 0; partialPath < 2; partialPath++) {
                std::vector<std::vector<unsigned char>> out[2];
                for (int clean = 0; clean < 2; clean++) {
                    g_faldPartialOverride = partialPath ? -1 : 0;
                    HookWarp w;
                    REQUIRE(w.ok);
                    Staged staged(panel.path, true);
                    REQUIRE(staged.ok);
                    REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
                    HookMonitor hm(w, kSyW, kSyH, true, star != 0);
                    const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
                    hm.coreMode = coreMode; hm.tuning = &tuning; hm.cleanSource = clean != 0;
                    hm.frame = base;
                    HookMonitor::Result r = SyPrime(hm);
                    REQUIRE_MESSAGE(r.ran, r.err);
                    if (clean) CHECK_MESSAGE(!r.hasIntermediate, SyCfg(coreMode, star) << ": the first clean-source run made the intermediate");
                    else CHECK(r.hasIntermediate);
                    out[clean].push_back(ReadBackTex(w.dev, w.ic, hm.back));
                    for (int i = 0; i < n; i++) {
                        const SyStep& s = kSySteps[i];
                        if (s.newContent) SyPatch(hm.frame, s.rc, FaldSynthHalf(s.value));
                        std::vector<RECT> rects;
                        if (s.newContent) rects.push_back(s.rc);
                        if (partialPath) r = hm.Present(s.newContent, false, s.newContent ? &rects : nullptr);
                        else r = hm.Present(s.newContent, false);
                        REQUIRE_MESSAGE(r.ran, SyCfg(coreMode, star) << " step " << i << " (" << s.what << "): " << r.err);
                        if (clean) CHECK_MESSAGE(!r.hasIntermediate, SyCfg(coreMode, star) << (partialPath ? " change-driven" : " full")
                                                 << " step " << i << " (" << s.what << "): the clean-source run made the intermediate");
                        out[clean].push_back(ReadBackTex(w.dev, w.ic, hm.back));
                    }
                }
                REQUIRE(out[0].size() == out[1].size());
                for (size_t i = 0; i < out[0].size(); i++)
                    CHECK_MESSAGE(out[1][i] == out[0][i], SyCfg(coreMode, star) << (partialPath ? " change-driven" : " full")
                                  << " present " << i << ": reading the clean copy differs from reading the intermediate");
            }
}

// Lazy conv tables: a build makes the tables of the variant in use only (and no tune scratch); the auto-tune makes the
// others and its scratch on demand while it times them, and drops all of it once it decided. The tuned output is the
// policy's, byte for byte (the variants are byte-identical).
TEST_CASE("FALD hook: the conv variants' tables are made on demand and the tune scratch goes once the auto-tune decided (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    g_faldCoreHoldOverride = 0;
    g_faldPartialOverride = 0;                 // full runs: the auto-tune times one dispatch per full run
    g_faldConvTuneCachePath = "-";             // no cache file (never the real one)
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const std::vector<unsigned char> A = SyBytes(FaldSynthFrame(kSyW, kSyH));
    std::vector<unsigned char> B = A;
    SyPatch(B, { 40, 40, 140, 120 }, FaldSynthHalf(6.0f));
    const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
    std::vector<unsigned char> policyOut;
    {   // the policy alone: the reference picture
        g_faldConvTuneOverride = 0;
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(panel.path, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, kSyW, kSyH, true, false);
        hm.coreMode = FALD_CORE_MODE_KC5; hm.tuning = &tuning;
        hm.frame = B;
        HookMonitor::Result r = SyPrime(hm);
        REQUIRE_MESSAGE(r.ran, r.err);
        CHECK(r.convTuneState == 0u);
        CHECK_MESSAGE(HkBits(r.convVariantsBuilt) == 1u, "the policy's build made the tables of " << HkBits(r.convVariantsBuilt) << " variants");
        CHECK(!r.hasTuneScratch);
        policyOut = ReadBackTex(w.dev, w.ic, hm.back);
    }
    g_faldConvTuneOverride = 1;                // tune (nothing is cached anyway)
    HookWarp w;
    REQUIRE(w.ok);
    Staged staged(panel.path, true);
    REQUIRE(staged.ok);
    REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
    {   // the build alone, before any run: one variant's tables, no scratch, no intermediate
        FaldMonitor* m = FaldAcquire(0, 0, true, kSyW, kSyH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        REQUIRE(m);
        CHECK(FaldTestConvTuneState(m) == 2u);
        CHECK_MESSAGE(HkBits(FaldTestConvVariantsBuilt(m)) == 1u, "the build made the tables of " << HkBits(FaldTestConvVariantsBuilt(m)) << " variants");
        CHECK(!FaldTestHasTuneScratch(m));
        CHECK(!FaldTestHasIntermediate(m));
        FaldReturn(m);
    }
    HookMonitor hm(w, kSyW, kSyH, true, false);
    hm.coreMode = FALD_CORE_MODE_KC5; hm.tuning = &tuning;
    hm.frame = A;
    HookMonitor::Result r = SyPrime(hm);
    REQUIRE_MESSAGE(r.ran, r.err);
    bool sawScratch = r.hasTuneScratch;
    unsigned int mostBuilt = HkBits(r.convVariantsBuilt);
    int runs = 0;
    for (; runs < 240 && r.convTuneState == 2u; runs++) {
        hm.frame = (runs & 1) ? B : A;
        r = hm.Present(true, false);
        REQUIRE_MESSAGE(r.ran, "tune run " << runs << ": " << r.err);
        sawScratch = sawScratch || r.hasTuneScratch;
        const unsigned int builtNow = HkBits(r.convVariantsBuilt);
        if (builtNow > mostBuilt) mostBuilt = builtNow;
        if ((runs % 8) == 7) ReadBackTex(w.dev, w.ic, hm.back);   // a read-back now and then lets the timing queries finish
    }
    MESSAGE("the hook's conv auto-tune decided after " << runs << " full runs");
    REQUIRE(r.convTuneState == 3u);
    CHECK(sawScratch);
    CHECK_MESSAGE(mostBuilt == FALD_CONV_TUNE_VARIANTS, "the tune made the tables of at most " << mostBuilt << " variants");
    CHECK_MESSAGE(HkBits(r.convVariantsBuilt) == 1u, "after the tune the tables of " << HkBits(r.convVariantsBuilt) << " variants stay");
    for (unsigned int v = 0; v < FALD_CONV_TUNE_VARIANTS; v++)
        if (r.convVariantsBuilt & (1u << v)) CHECK(FaldConvSoOf(v) == r.convSo);   // the tables kept are the variant in use
    CHECK(!r.hasTuneScratch);
    hm.frame = B;
    r = hm.Present(true, false);
    REQUIRE_MESSAGE(r.ran, r.err);
    CHECK(!r.hasTuneScratch);
    CHECK_MESSAGE(ReadBackTex(w.dev, w.ic, hm.back) == policyOut, "the tuned variant's picture differs from the policy's");
}

// The host's conv hint (faldFlags bits 20-23: the overlay's cached variant + 1): it ends a tune at once (Cached, one
// variant's tables, no scratch) and a changed hint switches the variant between two presents, the picture byte for
// byte the same.
TEST_CASE("FALD hook: the host's conv hint is used at once, a new hint switches cleanly, the picture stays the same (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    g_faldCoreHoldOverride = 0;
    g_faldPartialOverride = 0;
    g_faldConvTuneCachePath = "-";
    const SyPanelFile panel(FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f));
    const std::vector<unsigned char> A = SyBytes(FaldSynthFrame(kSyW, kSyH));
    std::vector<unsigned char> B = A;
    SyPatch(B, { 200, 90, 300, 170 }, FaldSynthHalf(4.0f));
    const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
    std::vector<unsigned char> policyOut;
    {
        g_faldConvTuneOverride = 0;
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(panel.path, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, kSyW, kSyH, true, false);
        hm.coreMode = FALD_CORE_MODE_KC5; hm.tuning = &tuning;
        hm.frame = B;
        HookMonitor::Result r = SyPrime(hm);
        REQUIRE_MESSAGE(r.ran, r.err);
        policyOut = ReadBackTex(w.dev, w.ic, hm.back);
    }
    g_faldConvTuneOverride = -1;               // the rule: the host's hint first (the test exe's default is 0, the policy)
    HookWarp w;
    REQUIRE(w.ok);
    Staged staged(panel.path, true);
    REQUIRE(staged.ok);
    REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
    HookMonitor hm(w, kSyW, kSyH, true, false);
    hm.coreMode = FALD_CORE_MODE_KC5; hm.tuning = &tuning;
    hm.convHint = 2u;                          // variant 1 (S = 2)
    hm.frame = A;
    HookMonitor::Result r = SyPrime(hm);
    REQUIRE_MESSAGE(r.ran, r.err);
    CHECK_MESSAGE(r.convTuneState == 1u, "the hint did not end the tune: state " << r.convTuneState);
    CHECK(r.convVariantsBuilt == (1u << 1));
    CHECK(r.convSo == FaldConvSoOf(1u));
    CHECK(!r.hasTuneScratch);
    hm.frame = B;
    r = hm.Present(true, false);
    REQUIRE_MESSAGE(r.ran, r.err);
    const std::vector<unsigned char> out1 = ReadBackTex(w.dev, w.ic, hm.back);
    CHECK_MESSAGE(out1 == policyOut, "the hinted variant's picture differs from the policy's");
    hm.convHint = 4u;                          // the host's cache changed: variant 3 (S = 8)
    r = hm.Present(true, false);
    REQUIRE_MESSAGE(r.ran, r.err);
    CHECK(r.convTuneState == 1u);
    CHECK(r.convVariantsBuilt == (1u << 3));
    CHECK(r.convSo == FaldConvSoOf(3u));
    CHECK(!r.hasTuneScratch);
    CHECK_MESSAGE(ReadBackTex(w.dev, w.ic, hm.back) == out1, "switching the hinted variant changed the picture");
    hm.convHint = 0u;                          // the hint withdrawn: the variant in use stays (nothing to switch to)
    r = hm.Present(true, false);
    REQUIRE_MESSAGE(r.ran, r.err);
    CHECK(r.convSo == FaldConvSoOf(3u));
    CHECK(ReadBackTex(w.dev, w.ic, hm.back) == out1);
}

// FLD5 (P10 ctxpow) on a two-slice lattice (8x3 zones of 80x90 px = 7200 > 4096 px -> 2 slices) with starfield ON:
// exercises hook FillCB words 80-84, hook doubled partial-buffer sizing, and starfield S0 `solid` + combine `q.u.w`
// carry; proves hook (full + partial) matches overlay byte for byte and differs from the same-tables FLD4 panel.
TEST_CASE("FALD hook: FLD5 ctxpow with starfield on a two-slice lattice equals the overlay and populates CB words 80-84 (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    g_faldCoreHoldOverride = 0;
    const float kM0 = 1.9645f, kGLit = 0.0556f, kFloor = 0.1539f, kEps = 0.05f;
    std::vector<char> fld4Bytes = FaldSynthPanel(8, 3, 80, 90, 1.3f, 0.9f);   // 8*80=640, 3*90=270, 80*90=7200 (2 slices)
    std::vector<char> fld5Bytes = fld4Bytes;
    const uint32_t magic5 = 0x464C4435u, kind1 = 1u;
    std::memcpy(fld5Bytes.data() + 0 * 4, &magic5, 4);
    std::memcpy(fld5Bytes.data() + 42 * 4, &kind1, 4);
    std::memcpy(fld5Bytes.data() + 43 * 4, &kM0, 4);
    std::memcpy(fld5Bytes.data() + 44 * 4, &kGLit, 4);
    std::memcpy(fld5Bytes.data() + 45 * 4, &kFloor, 4);
    std::memcpy(fld5Bytes.data() + 46 * 4, &kEps, 4);

    // Frame with black zone (0,0), lit 20-nit zone (1,0), and bright 1-px specks in the SECOND slice (y=85 -> k=6805>4096)
    // plus a solid bright block in (2,1) so starfield S0 `solid` and S0 combine carry both exercise the ctx branch.
    std::vector<unsigned char> frameA = SyBytes(FaldSynthFrame(kSyW, kSyH));
    SyPatch(frameA, { 0, 0, 80, 90 }, FaldSynthHalf(0.0f));
    SyPatch(frameA, { 80, 0, 160, 90 }, FaldSynthHalf(0.25f));
    SyPatch(frameA, { 5, 85, 6, 86 }, FaldSynthHalf(12.5f));       // 1-px 1000-nit speck on black, slice 1
    SyPatch(frameA, { 85, 85, 86, 86 }, FaldSynthHalf(12.5f));     // 1-px 1000-nit speck on lit field, slice 1
    SyPatch(frameA, { 170, 100, 230, 170 }, FaldSynthHalf(6.0f));  // solid block in zone (2,1)
    std::vector<unsigned char> frameB = frameA;
    const RECT dirtyRc = { 84, 84, 88, 88 };
    SyPatch(frameB, dirtyRc, FaldSynthHalf(18.0f));                // touch slice 1 of lit zone (1,0)

    const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);
    std::vector<unsigned char> ovFld5A, ovFld5B, ovFld4A;
    {
        g_faldPartialOverride = 0;
        const SyPanelFile pf5(fld5Bytes);
        SyOverlay ov(pf5.path, true, FALD_CORE_MODE_KC5, 0, 16.667f);
        REQUIRE(ov.ok);
        REQUIRE(ov.ctx.fald->zoneSlices == 2u);
        ovFld5A = ov.Run(frameA, true, 1);
        ovFld5B = ov.Run(frameB, true, 2);
    }
    {
        g_faldPartialOverride = 0;
        const SyPanelFile pf4(fld4Bytes);
        SyOverlay ov(pf4.path, true, FALD_CORE_MODE_KC5, 0, 16.667f);
        REQUIRE(ov.ok);
        ovFld4A = ov.Run(frameA, true, 1);
    }
    CHECK_MESSAGE(ovFld5A != ovFld4A, "FLD5 ctxpow must differ from same-tables FLD4 on speck-in-slice-1 frame");

    for (int partialMode : { 0, -1 }) {
        CAPTURE(partialMode);
        g_faldPartialOverride = partialMode;
        const SyPanelFile pf5(fld5Bytes);
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(pf5.path, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, kSyW, kSyH, true, true);                 // star = true
        hm.coreMode = FALD_CORE_MODE_KC5;
        hm.tuning = &tuning;
        hm.frame = frameA;
        HookMonitor::Result rA = SyPrime(hm);
        REQUIRE_MESSAGE(rA.ran, rA.err);
        CHECK_MESSAGE(ReadBackTex(w.dev, w.ic, hm.back) == ovFld5A, "hook FLD5 frame A differs from overlay");

        // Verify hook FillCB actually populated words 80-84 on the GPU CB.
        {
            FaldMonitor* m = FaldAcquire(0, 0, true, kSyW, kSyH, DXGI_FORMAT_R16G16B16A16_FLOAT);
            REQUIRE(m);
            const std::vector<unsigned char> cb = ReadBackBuf(w.dev, w.ic, FaldTestCB(m));
            FaldReturn(m);
            REQUIRE(cb.size() >= 85u * 4u);
            uint32_t w80 = 0; float w81 = 0, w82 = 0, w83 = 0, w84 = 0;
            std::memcpy(&w80, cb.data() + 80 * 4, 4);
            std::memcpy(&w81, cb.data() + 81 * 4, 4);
            std::memcpy(&w82, cb.data() + 82 * 4, 4);
            std::memcpy(&w83, cb.data() + 83 * 4, 4);
            std::memcpy(&w84, cb.data() + 84 * 4, 4);
            CHECK(w80 == 1u);
            CHECK(w81 == kM0);
            CHECK(w82 == kGLit);
            CHECK(w83 == kFloor);
            CHECK(w84 == kEps);
        }

        const std::vector<RECT> rects = { dirtyRc };
        hm.frame = frameB;
        HookMonitor::Result rB = hm.Present(true, false, partialMode == -1 ? &rects : nullptr);
        REQUIRE_MESSAGE(rB.ran, rB.err);
        if (partialMode == -1) CHECK(rB.lastPartial);
        CHECK_MESSAGE(ReadBackTex(w.dev, w.ic, hm.back) == ovFld5B, "hook FLD5 frame B differs from overlay");
    }
}

TEST_CASE("FALD hook: stepped resource acquire (FaldAcquireStepped) converges across slices and matches synchronous build bit-for-bit (WARP)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    g_faldCoreHoldOverride = 0;
    const std::vector<char> panelBytes = FaldSynthPanel(8, 4, 80, 68, 1.3f, 0.9f);   // 640 x 272
    const unsigned W = 640, H = 272;
    const std::vector<unsigned char> frame = SyBytes(FaldSynthFrame(W, H));
    const DwmHookFaldTuning tuning = SyTuning(0, 16.667f);

    // Reference: synchronous FaldAcquire via HookMonitor.
    std::vector<unsigned char> syncOut;
    {
        const SyPanelFile pf(panelBytes);
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(pf.path, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);
        HookMonitor hm(w, W, H, true, false);
        hm.coreMode = FALD_CORE_MODE_KC5;
        hm.tuning = &tuning;
        hm.frame = frame;
        HookMonitor::Result r = SyPrime(hm);
        REQUIRE_MESSAGE(r.ran, r.err);
        syncOut = ReadBackTex(w.dev, w.ic, hm.back);
    }

    // Stepped: acquire with a 1 us budget so each Present advances a bounded stage, then render once ready.
    {
        const SyPanelFile pf(panelBytes);
        HookWarp w;
        REQUIRE(w.ok);
        Staged staged(pf.path, true);
        REQUIRE(staged.ok);
        REQUIRE(FaldLoadPanelFiles(staged.root.c_str()) == 1);

        FaldMonitor* m = nullptr;
        int steps = 0;
        for (; steps < 16 && !m; ++steps) {
            m = FaldAcquireStepped(0, 0, true, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1u);
        }
        REQUIRE(m != nullptr);
        CHECK(steps >= 2);   // genuinely spanned multiple bounded slices (not a single blocking stall)
        CHECK(steps <= 8);   // finishes within the 5 build stages
        FaldReturn(m);

        HookMonitor hm(w, W, H, true, false);
        hm.coreMode = FALD_CORE_MODE_KC5;
        hm.tuning = &tuning;
        hm.frame = frame;
        HookMonitor::Result r = SyPrime(hm);
        REQUIRE_MESSAGE(r.ran, r.err);
        CHECK_MESSAGE(ReadBackTex(w.dev, w.ic, hm.back) == syncOut,
                      "stepped FALD build output differs from synchronous build");
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The fused star graph (shared/fald_shader.h above g_faldStarFuseSource; CB word 85 starFuse): S0 and round 0's sweep in
// one pass, then a balanced sweep over only the zones Balance can change, and a per-zone gate in the pixel pass. It must be
// the separate sweeps bit for bit, on both hosts. Every case below runs its presents four times — overlay and hook, each
// with g_faldStarFuseOverride 0 and 1 — and compares the output after every present: overlay fused == overlay unfused,
// hook fused == hook unfused, hook fused == overlay fused. CB word 85 is read back on every run, so a host that silently
// fell back to the separate sweeps (a missing shader or buffer) fails instead of comparing a graph with itself.
// The frames are small-area lights on a dark sky, far enough from solid content for Balance to act (the frame the other
// cases use has its speck beside a solid block: Balance leaves it alone). Their zone counts were worked out beforehand with
// a CPU emulation of S0 - S3, not read off a run.
// ---------------------------------------------------------------------------------------------------------------------
namespace {
constexpr float kSfPeriodMs = 1000.0f / 60.0f;
enum SfPath { SF_FULL, SF_PART, SF_WORD, SF_STILL, SF_HELD, SF_HELD_RECTS };   // SF_WORD: rects + the frame-changed word (1)

// one present: what DWM composed, what the LUT / tone-map pass made of it (the layer's source), and the path it should take
struct SfPresent {
    SfPath path;
    std::vector<RECT> rects;
    std::vector<unsigned char> composed, passed;
    std::string what;
};
struct SfCase {
    std::string name;
    std::vector<char> panel;
    unsigned int coreMode = FALD_CORE_MODE_KC5;
    bool clock = false, star = true;
    unsigned int debugMode = 0;
    FaldStarfieldSettings fs;                        // (its enabled is `star`, its autoTune the next)
    bool autoTune = false;                           // the panel's own numbers: the overlay resolves them, the hook is handed them
    const std::vector<SfPresent>* presents = nullptr;   // (shared by the cases: the frames are big)
};
// the GPU's state after a present
struct SfState {
    uint32_t fuse = 0xFFFFFFFFu;                     // CB word 85
    uint32_t any = 0xFFFFFFFFu, acts = 0;            // the gate's word "some zone acts", and how many do
    uint32_t groups = 0xFFFFFFFFu;                   // round 0's star-list sweep: its group count X = zones swept
    uint32_t pixelInstances = 0xFFFFFFFFu;           // the whole-frame pixel draw's instances (written on the change-driven path alone)
    bool partial = false, held = false;
};
struct SfRun { std::vector<std::vector<unsigned char>> out; std::vector<SfState> st; };
struct SfResult { SfRun ov[2], hk[2]; };             // [0] the separate sweeps, [1] fused

uint32_t SfWord(const std::vector<unsigned char>& b, size_t word) {
    uint32_t v = 0xFFFFFFFFu;
    if (b.size() >= (word + 1) * 4) std::memcpy(&v, b.data() + word * 4, 4);
    return v;
}
SfState SfReadState(ID3D11Device* dev, ID3D11DeviceContext* ic, ID3D11Buffer* cb, ID3D11Buffer* gate, ID3D11Buffer* late, unsigned int zones) {
    SfState s;
    s.fuse = SfWord(ReadBackBuf(dev, ic, cb), 85);
    if (gate) {
        const std::vector<unsigned char> g = ReadBackBuf(dev, ic, gate);
        s.any = SfWord(g, zones);
        for (unsigned int z = 0; z < zones; z++) s.acts += SfWord(g, (size_t)zones + 1 + z) == 1u ? 1u : 0u;
    }
    const std::vector<unsigned char> a = ReadBackBuf(dev, ic, late);
    s.groups = SfWord(a, FALD_ARGS_STAT0_STAR / 4);
    s.pixelInstances = SfWord(a, FALD_ARGS_PIXEL / 4 + 1);
    return s;
}
void SfSeams(const SfCase& c, SfPath path, long long t0, long long refresh) {
    g_faldPartialOverride = (path == SF_PART || path == SF_WORD || path == SF_STILL) ? -1 : 0;
    g_faldCoreHoldOverride = (path == SF_HELD || path == SF_HELD_RECTS) ? 1 : 0;
    g_faldClockRestOverride = 0;                     // the unheld clock: every run is a clock run
    g_faldHeldRectsOverride = path == SF_HELD ? 0 : -1;   // the hook: the whole frame, or its rects (the overlay has the former alone)
    g_faldTestNowQpc = c.clock ? t0 + refresh * (long long)((double)kSfPeriodMs * (double)HkQpcFreq() / 1000.0) : 0;
}
void SfWriteWord(ID3D11DeviceContext* ic, ID3D11Buffer* word) {
    const uint32_t moved[4] = { 4u, 1u, 0u, 0u };
    ic->UpdateSubresource(word, 0, nullptr, moved, 0, 0);
}
unsigned int SfZones(const SfCase& c) {
    uint32_t w[3] = {};
    std::memcpy(w, c.panel.data(), sizeof(w));
    return w[1] * w[2];
}

SfRun SfRunOverlay(SyOverlay& ov, const SfCase& c, int fuse) {
    SfRun run;
    g_faldStarFuseOverride = fuse;
    const SyPanelFile pf(c.panel);
    REQUIRE_MESSAGE(ov.Reopen(pf.path, c.star, c.coreMode, c.clock ? FALD_TEMPORAL_PANEL : FALD_TEMPORAL_OFF, kSfPeriodMs), c.name);
    FaldSettings& s = ov.ctx.hdrColorCorrection.fald;
    s.star = c.fs; s.star.enabled = c.star; s.star.autoTune = c.autoTune; s.debugMode = c.debugMode;
    ID3D11Buffer* word = SyWordBuffer(ov.dev);
    REQUIRE(word != nullptr);
    SfWriteWord(ov.ic, word);
    const long long t0 = HkQpc();
    unsigned long long key = 1000;
    for (size_t i = 0; i < c.presents->size(); i++) {
        const SfPresent& p = (*c.presents)[i];
        SfSeams(c, p.path, t0, (long long)i);
        const bool content = p.path != SF_STILL, rects = p.path == SF_PART || p.path == SF_WORD || p.path == SF_HELD_RECTS;
        if (content) key++;
        const unsigned long long heldBefore = ov.ctx.fald->heldRuns;
        run.out.push_back(ov.Run(p.passed, content, key, rects ? &p.rects : nullptr, p.path == SF_WORD ? word : nullptr));
        SfState st = SfReadState(ov.dev, ov.ic, ov.ctx.fald->cb, ov.ctx.fald->starGateBuf, ov.ctx.fald->argsLateBuf, SfZones(c));
        st.partial = ov.ctx.fald->lastPartial; st.held = ov.ctx.fald->heldRuns != heldBefore;
        run.st.push_back(st);
    }
    word->Release();
    FaldReleaseResources(&ov.ctx);                   // (before the panel file goes)
    return run;
}

// what the host writes into the hook's tuning for STAR TUNING = AUTO (src/dwm_inject.cpp UpdateDwmHookSharedConfig)
FaldStarResolved SfResolve(const std::wstring& panelPath) {
    FaldPanelParams p;
    std::string err;
    REQUIRE_MESSAGE(LoadFaldPanelParams(panelPath, p, err), err);
    const FaldStarPanelFacts facts = FaldStarPanelFactsFrom(p);
    REQUIRE(facts.valid);
    return FaldStarfieldResolve(facts);
}
SfRun SfRunHook(HookWarp& w, const SfCase& c, int fuse) {
    SfRun run;
    g_faldStarFuseOverride = fuse;
    FaldReleaseAll();                                // no layer, no panel file of the configuration before
    const SyPanelFile pf(c.panel);
    Staged staged(pf.path, true);
    REQUIRE(staged.ok);
    REQUIRE_MESSAGE(FaldLoadPanelFiles(staged.root.c_str()) == 1, c.name);
    HookMonitor hm(w, kSyW, kSyH, true, c.star);
    DwmHookFaldTuning tuning = SyTuning(c.clock ? FALD_TEMPORAL_PANEL : FALD_TEMPORAL_OFF, kSfPeriodMs);
    tuning.starEven = c.fs.even; tuning.starTargetGain = c.fs.targetGain; tuning.starTargetSigma = c.fs.targetSigma;
    tuning.starKeepNits = c.fs.keepNits; tuning.starCapNits = c.fs.capNits; tuning.starStrength = c.fs.strength;
    tuning.starAreaLo = c.fs.areaLo; tuning.starAreaHi = c.fs.areaHi; tuning.starPeakHi = c.fs.peakHi;
    tuning.starNbLo = c.fs.nbLo; tuning.starNbHi = c.fs.nbHi; tuning.starReach = c.fs.reach; tuning.starEvenReach = c.fs.evenReach;
    if (c.autoTune) {
        const FaldStarResolved v = SfResolve(pf.path);
        tuning.starAreaLo = v.areaLo; tuning.starAreaHi = v.areaHi; tuning.starKeepNits = v.keepNits;
        tuning.starReach = v.reach; tuning.starEvenReach = v.evenReach;
    }
    hm.coreMode = c.coreMode; hm.tuning = &tuning; hm.debugMode = c.debugMode;
    ID3D11Buffer* word = SyWordBuffer(w.dev);
    REQUIRE(word != nullptr);
    SfWriteWord(w.ic, word);
    const long long t0 = HkQpc();
    for (size_t i = 0; i < c.presents->size(); i++) {
        const SfPresent& p = (*c.presents)[i];
        SfSeams(c, p.path, t0, (long long)i);
        hm.frame = p.composed;
        hm.intermediateFrame = &p.passed;
        hm.intermediateWhole = p.path == SF_WORD;
        hm.frameChangedBuf = p.path == SF_WORD ? word : nullptr;
        HookMonitor::Result r;
        if (i == 0) r = SyPrime(hm);
        else if (p.path == SF_STILL) r = hm.Present(false, false);
        else if (p.path == SF_FULL || p.path == SF_HELD) r = hm.Present(true, false);
        else r = hm.Present(true, false, &p.rects);
        REQUIRE_MESSAGE(r.ran, c.name << " present " << i << " (" << p.what << "): " << r.err);
        run.out.push_back(ReadBackTex(w.dev, w.ic, hm.back));
        FaldMonitor* m = FaldAcquire(0, 0, true, kSyW, kSyH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        REQUIRE(m);
        SfState st = SfReadState(w.dev, w.ic, FaldTestCB(m), FaldTestStarGate(m), FaldTestLateArgs(m), SfZones(c));
        FaldReturn(m);
        st.partial = r.lastPartial; st.held = r.runKind == 2u;
        run.st.push_back(st);
    }
    word->Release();
    return run;
}

// Every case on both hosts with both graphs; the three equalities and the state each run should have had. One WARP device
// per host for all cases (the layer is built anew for each). The outputs the caller still needs: none, the fused graph's, all.
enum SfKeep { SF_KEEP_NONE, SF_KEEP_FUSED, SF_KEEP_ALL };
std::vector<SfResult> SfRunAll(const std::vector<SfCase>& cases, SfKeep keep) {
    std::vector<SfResult> res(cases.size());
    auto checkState = [](const SfCase& c, const SfRun& r, bool hook, int fuse) {
        const std::vector<SfPresent>& ps = *c.presents;
        REQUIRE(r.st.size() == ps.size());
        for (size_t i = 0; i < r.st.size(); i++) {
            const SfPath path = ps[i].path;
            const bool wantHeld = path == SF_HELD || path == SF_HELD_RECTS;
            const uint32_t want = (c.star && fuse) ? (wantHeld ? 2u : 1u) : 0u;
            const std::string id = c.name + (hook ? ", hook" : ", overlay") + (fuse ? " fused" : " separate sweeps") + ", present " + std::to_string(i)
                                 + " (" + ps[i].what + ")";
            CHECK_MESSAGE(r.st[i].fuse == want, id << ": CB word 85 is " << r.st[i].fuse << ", expected " << want);
            CHECK_MESSAGE(r.st[i].held == wantHeld, id << ": held " << r.st[i].held);
            // the change-driven path: not on a full present, not on the overlay right after a held run (it keeps no rects), not
            // on the first clock run after the seed (another drive map is read)
            const bool prevHeld = i > 0 && (ps[i - 1].path == SF_HELD || ps[i - 1].path == SF_HELD_RECTS);
            const bool wantPartial = (path == SF_PART || path == SF_WORD || path == SF_STILL) && !(prevHeld && !hook) && !(c.clock && i == 1);
            CHECK_MESSAGE(r.st[i].partial == wantPartial, id << ": partial " << r.st[i].partial << ", expected " << wantPartial);
        }
    };
    auto same = [](const SfCase& c, const SfRun& a, const SfRun& b, const char* what) {
        REQUIRE(a.out.size() == b.out.size());
        for (size_t i = 0; i < a.out.size(); i++) {
            CHECK_MESSAGE(!a.out[i].empty(), c.name << ": present " << i << " gave no picture");
            CHECK_MESSAGE(a.out[i] == b.out[i], c.name << ", present " << i << " (" << (*c.presents)[i].what << "): " << what);
        }
    };
    {
        auto first = std::make_unique<SyPanelFile>(cases[0].panel);   // (for the device and the shaders: every case builds its
        SyOverlay ov(first->path, true, cases[0].coreMode, FALD_TEMPORAL_OFF, kSfPeriodMs);   // own layer from its own file)
        first.reset();
        REQUIRE(ov.ok);
        for (size_t k = 0; k < cases.size(); k++) {
            for (int fuse = 0; fuse < 2; fuse++) { res[k].ov[fuse] = SfRunOverlay(ov, cases[k], fuse); checkState(cases[k], res[k].ov[fuse], false, fuse); }
            same(cases[k], res[k].ov[1], res[k].ov[0], "the overlay's fused graph differs from its separate sweeps");
            if (keep != SF_KEEP_ALL) res[k].ov[0].out = {};
        }
    }
    {
        HookWarp w;
        REQUIRE(w.ok);
        for (size_t k = 0; k < cases.size(); k++) {
            for (int fuse = 0; fuse < 2; fuse++) { res[k].hk[fuse] = SfRunHook(w, cases[k], fuse); checkState(cases[k], res[k].hk[fuse], true, fuse); }
            same(cases[k], res[k].hk[1], res[k].hk[0], "the hook's fused graph differs from its separate sweeps");
            same(cases[k], res[k].hk[1], res[k].ov[1], "the hook's fused graph differs from the overlay's");
            if (keep != SF_KEEP_ALL) res[k].hk[0].out = {};
            if (keep == SF_KEEP_NONE) { res[k].ov[1].out = {}; res[k].hk[1].out = {}; }
        }
    }
    return res;
}

// 8 x 6 zones of 80 x 45 px (one 4096-px slice each) or 8 x 3 of 80 x 90 (two): the same frame size, the two sweep shapes
std::vector<char> SfPanel(bool twoSlices) { return twoSlices ? FaldSynthPanel(8, 3, 80, 90, 1.3f, 0.9f) : FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f); }
const char* SfLattice(bool twoSlices) { return twoSlices ? "8x3 two slices" : "8x6 one slice"; }
void SfU(std::vector<char>& b, size_t word, uint32_t v) { std::memcpy(b.data() + word * 4, &v, 4); }
void SfF(std::vector<char>& b, size_t word, float v) { std::memcpy(b.data() + word * 4, &v, 4); }
// The LIT-or-MEAN black-frame boost with a step for every zone count these frames reach (+ a margin): a single zone whose
// flag differs moves B_true, so the count the fused sweep keeps by + (new - old) is in the picture. Lit above 300 nits: from
// the halved frame on, lights stand above that before Balance and below it after (the CPU emulation's counts on the word's
// present: 23 zones unbalanced and 19 balanced of the 8 x 6, 10 and 7 of the 8 x 3).
void SfAddBoost(std::vector<char>& b, bool twoSlices) {
    SfU(b, 48, 24u); SfF(b, 49, 300.0f); SfF(b, 50, 0.0f); SfF(b, 51, 1.0f); SfF(b, 52, 0.5f);
    SfU(b, 53, 1u); SfF(b, 54, 0.62f); SfF(b, 55, 1.0f);
    for (uint32_t i = 0; i < 24u; i++) {
        SfF(b, 56 + 2 * i, (float)(twoSlices ? i : 16u + i) / (twoSlices ? 24.0f : 48.0f));
        SfF(b, 57 + 2 * i, 1.6f - 0.02f * (float)i);
    }
}
void SfAddCtxPow(std::vector<char>& b) {             // FLD5 (P10 ctxpow), the values of the case above
    SfU(b, 0, 0x464C4435u); SfU(b, 42, 1u); SfF(b, 43, 1.9645f); SfF(b, 44, 0.0556f); SfF(b, 45, 0.1539f); SfF(b, 46, 0.05f);
}

std::vector<unsigned char> SfFlat(float scRGB) {
    std::vector<unsigned char> f((size_t)kSyW * kSyH * 8u);
    const uint16_t v = FaldSynthHalf(scRGB), one = FaldSynthHalf(1.0f);
    const uint16_t px[4] = { v, v, v, one };
    for (size_t i = 0; i < f.size(); i += 8) std::memcpy(&f[i], px, 8);
    return f;
}
RECT SfAt(int x, int y, int w = 2, int h = 2) { return RECT{ x, y, x + w, y + h }; }
float SfPx(const std::vector<unsigned char>& f, int x, int y) {      // the red channel of one pixel, scRGB
    uint16_t v = 0;
    const size_t o = ((size_t)y * kSyW + x) * 8u;
    if (o + 2 <= f.size()) std::memcpy(&v, &f[o], 2);
    return DirectX::PackedVector::XMConvertHalfToFloat(v);
}
// A dark sloping sky with two black areas, one solid block at the right, and lights of 4 - 16 px at 60 - 2000 nits: one
// coloured, one across a zone border, one in a black zone.
std::vector<unsigned char> SfNight() {
    std::vector<unsigned char> f = SfFlat(0.0f);
    for (int y = 0; y < kSyH; y++)
        for (int x = 0; x < kSyW; x++) SyPatch(f, SfAt(x, y, 1, 1), FaldSynthHalf(0.003f + 0.04f * (float)(x + 2 * y) / (float)(kSyW + 2 * kSyH)));
    SyPatch(f, { 320, 225, 640, 270 }, 0);
    SyPatch(f, { 400, 0, 560, 45 }, 0);
    SyPatch(f, { 570, 100, 630, 170 }, FaldSynthHalf(5.0f));
    SyPatch(f, SfAt(96, 202, 4, 4), FaldSynthHalf(25.0f));
    SyPatch(f, SfAt(300, 40), FaldSynthHalf(12.5f));
    SyPatch(f, SfAt(170, 100), FaldSynthHalf(7.5f));
    SyPatch(f, SfAt(30, 30, 3, 3), FaldSynthHalf(0.75f));
    SyPatch(f, SfAt(238, 134, 4, 3), FaldSynthHalf(10.0f));          // across the zones' border at x 240 (and y 135 of 8 x 6)
    SyPatch(f, SfAt(350, 250), FaldSynthHalf(12.5f));
    const uint16_t orange[3] = { FaldSynthHalf(14.0f), FaldSynthHalf(3.0f), FaldSynthHalf(0.5f) };
    for (int y = 200; y < 202; y++)
        for (int x = 250; x < 252; x++) std::memcpy(&f[((size_t)y * kSyW + x) * 8u], orange, 6);
    return f;
}
std::vector<unsigned char> SfScaled(const std::vector<unsigned char>& f, float k) {
    std::vector<unsigned char> o = f;
    if (k == 1.0f) return o;
    for (size_t i = 0; i + 1 < o.size(); i += 2) {
        if ((i / 2) % 4 == 3) continue;                              // alpha untouched
        uint16_t h; std::memcpy(&h, &o[i], 2);
        const uint16_t v = FaldSynthHalf(DirectX::PackedVector::XMConvertHalfToFloat(h) * k);
        std::memcpy(&o[i], &v, 2);
    }
    return o;
}
struct SfEdit { RECT rc; float value; };
// the next present: the frame before it with `edits` drawn in, through a pass of `scale`
void SfNext(std::vector<SfPresent>& list, std::vector<unsigned char>& frame, SfPath path, const std::vector<SfEdit>& edits, const char* what, float scale = 1.0f) {
    SfPresent p;
    p.path = path; p.what = what;
    for (const SfEdit& e : edits) { SyPatch(frame, e.rc, FaldSynthHalf(e.value)); p.rects.push_back(e.rc); }
    p.composed = frame;
    p.passed = SfScaled(frame, scale);
    list.push_back(std::move(p));
}

// every kind of present once, in an order that leaves each the standing state it needs
std::vector<SfPresent> SfEveryPath(bool clock) {
    std::vector<SfPresent> l;
    std::vector<unsigned char> f = SfNight();
    SfNext(l, f, SF_FULL, {}, "the first frame, full");
    if (clock) SfNext(l, f, SF_STILL, {}, "still: the first clock run");
    SfNext(l, f, SF_PART, { { SfAt(500, 250), 25.0f }, { SfAt(300, 40), 1.0f } }, "two rects: a new light in a black zone, another dims");
    SfNext(l, f, SF_WORD, { { SfAt(20, 200, 4, 4), 0.0f } }, "a rect, and the pass now halves the whole frame (the word)", 0.5f);
    SfNext(l, f, SF_HELD, { { { 420, 150, 480, 190 }, 6.0f } }, "held: a new block, the whole frame with the standing fields", 0.5f);
    SfNext(l, f, SF_FULL, { { SfAt(450, 20), 30.0f } }, "full: another light", 0.5f);
    // (the hook's next run takes these rects too, all of them grown by 2 x span: no more than half of the 8 x 3 lattice, or it is
    // a full run)
    SfNext(l, f, SF_HELD_RECTS, { { { 350, 60, 370, 100 }, 9.0f }, { SfAt(170, 100), 0.01f } }, "held, its rects: a new block, a light goes out", 0.5f);
    SfNext(l, f, SF_PART, { { SfAt(96, 202, 4, 4), 0.02f } }, "the rects after the held run: a light goes out", 0.5f);
    return l;
}
void SfMatrix(bool twoSlices) {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const std::vector<SfPresent> presents[2] = { SfEveryPath(false), SfEveryPath(true) };
    std::vector<SfCase> cases;
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
        for (int kind = 0; kind < 3; kind++)
            for (int clock = 0; clock < 2; clock++) {
                SfCase c;
                static const char* const kinds[3] = { "FLD4", "FLD4 boost", "FLD5 ctxpow" };
                c.name = std::string(SfLattice(twoSlices)) + ", core " + FaldCoreModeName(coreMode) + ", " + kinds[kind] + (clock ? ", clock" : "");
                c.panel = SfPanel(twoSlices);
                if (kind == 1) SfAddBoost(c.panel, twoSlices);
                if (kind == 2) SfAddCtxPow(c.panel);
                c.coreMode = coreMode; c.clock = clock != 0;
                c.presents = &presents[clock];
                cases.push_back(std::move(c));
            }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_NONE);
    // not a comparison of two idle layers: zones act on the first frame, and round 0's second sweep takes those alone
    for (size_t k = 0; k < cases.size(); k++) {
        const uint32_t zones = SfZones(cases[k]);
        for (const SfRun* r : { &res[k].ov[1], &res[k].hk[1] }) {
            const SfState& s = r->st[0];
            CHECK_MESSAGE(s.any == 1u, cases[k].name << ": no zone acts on the first frame");
            CHECK_MESSAGE((s.groups > 0u && s.groups < zones), cases[k].name << ": " << s.groups << " of " << zones << " zones swept balanced");
            CHECK_MESSAGE(s.groups == s.acts, cases[k].name << ": " << s.groups << " zones swept, " << s.acts << " act");
        }
    }
}
}  // namespace

TEST_CASE("FALD star fuse: fused equals the separate sweeps on both hosts, every path, zones of one slice (WARP, always on)") { SfMatrix(false); }
TEST_CASE("FALD star fuse: fused equals the separate sweeps on both hosts, every path, zones of two slices (WARP, always on)") { SfMatrix(true); }

// What the graph is for: a desktop with nothing to balance costs no round-0 sweep beyond S0F's own, and one light costs one
// zone. On the change-driven path a touched speck zone is swept once even when nothing acts there (S0F leaves its
// statistic to the list: "pending"), so the count there is the touched speck zones, never the lattice.
TEST_CASE("FALD star fuse: nothing to balance sweeps no zone, one bright light sweeps its own (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    std::vector<SfPresent> presents;
    std::vector<unsigned char> flat = SfFlat(0.125f);
    SfNext(presents, flat, SF_FULL, {}, "a flat 10-nit frame");
    std::vector<unsigned char> f = SfFlat(0.0125f);
    for (const RECT& rc : { SfAt(100, 60), SfAt(260, 150), SfAt(420, 200) }) SyPatch(f, rc, FaldSynthHalf(0.5f));
    SfNext(presents, f, SF_FULL, {}, "three 40-nit specks on 1 nit: all below keepNits");
    SfNext(presents, f, SF_PART, { { { 590, 10, 620, 40 }, 0.02f } }, "a rect in a zone without a speck");
    SfNext(presents, f, SF_PART, { { SfAt(100, 60), 0.45f } }, "a rect over one of the dim specks");
    SfNext(presents, f, SF_FULL, { { SfAt(180, 160), 12.5f } }, "a 1000-nit 2 x 2 light, full");
    SfNext(presents, f, SF_PART, { { SfAt(180, 160), 0.0125f } }, "the light goes out");
    SfNext(presents, f, SF_PART, { { SfAt(180, 160), 12.5f } }, "the light comes back");
    struct Want { uint32_t groups, any; };
    const Want want[] = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 } };
    REQUIRE(presents.size() == sizeof(want) / sizeof(want[0]));
    std::vector<SfCase> cases;
    for (int twoSlices = 0; twoSlices < 2; twoSlices++)
        for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 }) {
            SfCase c;
            c.name = std::string(SfLattice(twoSlices != 0)) + ", core " + FaldCoreModeName(coreMode);
            c.panel = SfPanel(twoSlices != 0); c.coreMode = coreMode; c.presents = &presents;
            cases.push_back(std::move(c));
        }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_FUSED);
    for (size_t k = 0; k < cases.size(); k++) {
        for (int host = 0; host < 2; host++) {
            const SfRun& r = host ? res[k].hk[1] : res[k].ov[1];
            for (size_t i = 0; i < r.st.size(); i++) {
                const std::string id = cases[k].name + (host ? ", hook: " : ", overlay: ") + presents[i].what;
                CHECK_MESSAGE(r.st[i].groups == want[i].groups, id << ": round 0's second sweep took " << r.st[i].groups << " zones, expected " << want[i].groups);
                CHECK_MESSAGE(r.st[i].any == want[i].any, id << ": the gate's word is " << r.st[i].any << ", expected " << want[i].any);
                CHECK_MESSAGE(r.st[i].acts == want[i].any, id << ": " << r.st[i].acts << " zones act");
            }
        }
        // (the light is pulled, not only listed: out and back it is the same picture, and neither the picture without it)
        CHECK(res[k].hk[1].out[6] == res[k].hk[1].out[4]);
        CHECK(res[k].hk[1].out[5] != res[k].hk[1].out[4]);
        CHECK(res[k].hk[1].out[5] == res[k].hk[1].out[3]);
    }
}

// The settings at which a shorter skip rule would be wrong (the list above g_faldStarFuseSource), against the starfield off:
// evenReach 0 - a flat 1-nit zone's own peak is its target, and between the zone centres that low target reaches a 60-nit
// speck below its own (a rule on the zone's OWN target or keepNits alone would skip it); even 0 - no pull, but a 4000-nit
// pixel still comes down to white; strength 0 - no zone acts, the picture is the starfield-off one; nbLo == nbHi - the
// protection is a step.
TEST_CASE("FALD star fuse: the settings at the edges of the skip rule, fused equals the separate sweeps (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    std::vector<SfPresent> low, over, night;
    std::vector<unsigned char> f = SfFlat(0.0125f);
    SfNext(low, f, SF_FULL, { { SfAt(161, 110), 0.75f } }, "a 60-nit speck beside a flat 1-nit zone");
    SfNext(low, f, SF_PART, { { SfAt(161, 110), 0.9f } }, "the speck brightens to 72 nits");
    f = SfFlat(0.0125f);
    SfNext(over, f, SF_FULL, { { SfAt(200, 110), 50.0f } }, "a 4000-nit speck, white 1000");
    SfNext(over, f, SF_PART, { { SfAt(200, 110), 40.0f } }, "the speck dims to 3200 nits");
    f = SfNight();
    SfNext(night, f, SF_FULL, {}, "the night frame");
    SfNext(night, f, SF_PART, { { SfAt(300, 40), 10.0f } }, "a light dims");
    struct Edge { const char* name; const std::vector<SfPresent>* presents; FaldStarfieldSettings fs; bool acts; };
    std::vector<Edge> edges(4);
    edges[0] = { "evenReach 0", &low, {}, true };       edges[0].fs.evenReach = 0;
    edges[1] = { "even 0", &over, {}, true };           edges[1].fs.even = 0.0f;
    edges[2] = { "strength 0", &night, {}, false };     edges[2].fs.strength = 0.0f;
    edges[3] = { "nbLo == nbHi", &night, {}, true };    edges[3].fs.nbLo = 0.2f; edges[3].fs.nbHi = 0.2f;
    struct Layer { bool twoSlices; unsigned int coreMode; };
    std::vector<SfCase> cases;                       // per layer and edge: the starfield on, then off
    for (const Layer& l : { Layer{ false, FALD_CORE_MODE_C }, Layer{ false, FALD_CORE_MODE_KC5 }, Layer{ true, FALD_CORE_MODE_KC5 } })
        for (const Edge& e : edges)
            for (int star = 1; star >= 0; star--) {
                SfCase c;
                c.name = std::string(SfLattice(l.twoSlices)) + ", core " + FaldCoreModeName(l.coreMode) + ", " + e.name + (star ? "" : " (starfield off)");
                c.panel = SfPanel(l.twoSlices); c.coreMode = l.coreMode; c.star = star != 0; c.fs = e.fs; c.presents = e.presents;
                cases.push_back(std::move(c));
            }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_FUSED);
    for (size_t k = 0; k < cases.size(); k += 2) {
        const Edge& e = edges[(k / 2) % edges.size()];
        const uint32_t zones = SfZones(cases[k]);
        for (int host = 0; host < 2; host++) {
            const SfRun& on = host ? res[k].hk[1] : res[k].ov[1];
            const SfRun& off = host ? res[k + 1].hk[1] : res[k + 1].ov[1];
            const std::string id = cases[k].name + (host ? ", hook" : ", overlay");
            CHECK_MESSAGE(on.st[0].any == (e.acts ? 1u : 0u), id << ": the gate's word is " << on.st[0].any);
            if (e.acts) CHECK_MESSAGE((on.st[0].groups > 0u && on.st[0].groups < zones), id << ": " << on.st[0].groups << " of " << zones << " zones swept balanced");
            else CHECK_MESSAGE(on.st[0].groups == 0u, id << ": " << on.st[0].groups << " zones swept balanced");
            for (size_t i = 0; i < on.out.size(); i++)
                CHECK_MESSAGE((on.out[i] != off.out[i]) == e.acts, id << ", present " << i << ": the starfield " << (e.acts ? "changed nothing" : "changed the picture"));
        }
    }
}

// Zones that change their kind on the change-driven path: the gate, the list and the standing statistics must follow. Each
// sequence also runs with every present full: the same pictures.
TEST_CASE("FALD star fuse: a zone becoming a speck zone, losing its speck, going idle on the change-driven path (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const RECT light = SfAt(260, 150), block = SfAt(245, 140, 30, 30);
    std::vector<SfPresent> part;
    std::vector<unsigned char> f = SfFlat(0.0125f);
    SfNext(part, f, SF_FULL, { { SfAt(100, 60), 0.5f } }, "one 40-nit speck on 1 nit: idle");
    SfNext(part, f, SF_PART, { { light, 12.5f } }, "no speck -> a 1000-nit light");
    SfNext(part, f, SF_PART, { { block, 12.5f } }, "the light grows into a block: no speck zone");
    SfNext(part, f, SF_PART, { { block, 0.0125f }, { light, 12.5f } }, "the block shrinks to the light");
    SfNext(part, f, SF_PART, { { light, 0.0125f } }, "the light goes out: idle");
    std::vector<SfPresent> full = part;
    for (SfPresent& p : full) p.path = SF_FULL;
    std::vector<SfCase> cases;                       // per layer: the change-driven path, then every present full
    for (int twoSlices = 0; twoSlices < 2; twoSlices++)
        for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
            for (const std::vector<SfPresent>* l : { &part, &full }) {
                SfCase c;
                c.name = std::string(SfLattice(twoSlices != 0)) + ", core " + FaldCoreModeName(coreMode) + (l == &full ? ", all full" : ", change-driven");
                c.panel = SfPanel(twoSlices != 0); c.coreMode = coreMode; c.presents = l;
                cases.push_back(std::move(c));
            }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_FUSED);
    for (size_t k = 0; k < cases.size(); k += 2)
        for (int host = 0; host < 2; host++) {
            const SfRun& p = host ? res[k].hk[1] : res[k].ov[1];
            const SfRun& a = host ? res[k + 1].hk[1] : res[k + 1].ov[1];
            const std::string id = cases[k].name + (host ? ", hook" : ", overlay");
            for (size_t i = 0; i < part.size(); i++) {
                CHECK_MESSAGE(p.out[i] == a.out[i], id << ", present " << i << " (" << part[i].what << "): differs from the full path");
                CHECK_MESSAGE((p.st[i].any == a.st[i].any && p.st[i].acts == a.st[i].acts), id << ", present " << i << " (" << part[i].what << "): the gate (word "
                              << p.st[i].any << ", " << p.st[i].acts << " zones) differs from the full path's (word " << a.st[i].any << ", " << a.st[i].acts << " zones)");
            }
            CHECK_MESSAGE((p.st[0].any == 0u && p.st[1].any == 1u && p.st[3].any == 1u && p.st[4].any == 0u), id << ": the gate's word went "
                          << p.st[0].any << " " << p.st[1].any << " " << p.st[2].any << " " << p.st[3].any << " " << p.st[4].any << ", expected 0 1 - 1 0");
            CHECK_MESSAGE(p.out[4] == p.out[0], id << ": idle again should be the first picture");
        }
}

// A plan that moves where nothing is pulled: a 5-nit speck on black grows from 4 to 56 px^2 (its zone's weight falls from 1
// to 0.95; no LED is driven before or after). The separate sweeps repaint the whole frame for it. The fused graph repaints
// the rect alone - except in debug view 9, which draws the plan itself: there the whole zone changes colour and the whole
// frame must be repainted.
TEST_CASE("FALD star fuse: a plan move that pulls nothing repaints the rect alone, the whole frame in debug view 9 (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const RECT grown = SfAt(260, 150, 8, 7);
    std::vector<SfPresent> presents;
    std::vector<unsigned char> f = SfFlat(0.0f);
    SfNext(presents, f, SF_FULL, { { SfAt(260, 150), 0.0625f } }, "a 5-nit 2 x 2 speck on black");
    SfNext(presents, f, SF_PART, { { grown, 0.0625f } }, "it grows to 8 x 7");
    SfNext(presents, f, SF_FULL, {}, "the same frame in full");
    std::vector<SfCase> cases;
    for (int twoSlices = 0; twoSlices < 2; twoSlices++)
        for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
            for (unsigned int view : { 0u, 9u }) {
                SfCase c;
                c.name = std::string(SfLattice(twoSlices != 0)) + ", core " + FaldCoreModeName(coreMode) + ", view " + std::to_string(view);
                c.panel = SfPanel(twoSlices != 0); c.coreMode = coreMode; c.debugMode = view; c.presents = &presents;
                cases.push_back(std::move(c));
            }
    auto changedOutside = [&](const std::vector<unsigned char>& a, const std::vector<unsigned char>& b) {
        size_t n = 0;
        if (a.size() != b.size() || a.size() != (size_t)kSyW * kSyH * 8u) return n;
        for (int y = 0; y < kSyH; y++)
            for (int x = 0; x < kSyW; x++) {
                if (x >= grown.left && x < grown.right && y >= grown.top && y < grown.bottom) continue;
                const size_t o = ((size_t)y * kSyW + x) * 8u;
                if (std::memcmp(&a[o], &b[o], 8) != 0) n++;
            }
        return n;
    };
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_ALL);
    for (size_t k = 0; k < cases.size(); k++)
        for (int host = 0; host < 2; host++)
            for (int fuse = 0; fuse < 2; fuse++) {
                const SfRun& r = host ? res[k].hk[fuse] : res[k].ov[fuse];
                const std::string id = cases[k].name + (host ? ", hook" : ", overlay") + (fuse ? " fused" : " separate sweeps");
                const bool view9 = cases[k].debugMode == 9u;
                CHECK_MESSAGE(r.out[1] == r.out[2], id << ": the change-driven present differs from the full one");
                const size_t moved = changedOutside(r.out[0], r.out[1]);
                CHECK_MESSAGE((moved > 0) == view9, id << ": " << moved << " pixels changed outside the rect");
                if (fuse) CHECK_MESSAGE((r.st[1].any == 0u && r.st[1].groups == 1u), id << ": the gate's word " << r.st[1].any << ", "
                                        << r.st[1].groups << " zones swept (the touched speck zone alone expected)");
                // (the core off: KC5's own zone statistics move with the speck and may order the repaint themselves)
                if (cases[k].coreMode == FALD_CORE_MODE_C) {
                    const uint32_t want = (fuse && !view9) ? 0u : 1u;
                    CHECK_MESSAGE(r.st[1].pixelInstances == want, id << ": the whole-frame draw has " << r.st[1].pixelInstances << " instances, expected " << want);
                }
            }
}

// Held rects followed by a partial run where the updated plan still has act == 0 (no full-frame repaint):
// an isolated 1-px star goes 50 -> 130 nits during a held-rects present (drawn with the old 100-nit target),
// then a partial present updates the plan to 156 nits (act 0 -> 0, drive 0). PixelPass must redraw heldRects too.
TEST_CASE("FALD star fuse: held rects followed by a partial run repaints the held star (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const RECT starPx = SfAt(260, 150, 1, 1);
    std::vector<SfPresent> presents;
    std::vector<unsigned char> f = SfFlat(0.0f);
    SfNext(presents, f, SF_FULL, { { starPx, 0.625f } }, "50-nit 1-px star on black");
    SfNext(presents, f, SF_HELD_RECTS, { { starPx, 1.625f } }, "held rects: star jumps to 130 nits (drawn with old plan)");
    SfNext(presents, f, SF_PART, {}, "partial settle: plan updates to 156 nits with act=0 and must repaint held rect");
    SfNext(presents, f, SF_FULL, {}, "the same frame in full");
    std::vector<SfCase> cases;
    for (int twoSlices = 0; twoSlices < 2; twoSlices++) {
        SfCase c;
        c.name = std::string(SfLattice(twoSlices != 0)) + ", core C";
        c.panel = SfPanel(twoSlices != 0);
        c.coreMode = FALD_CORE_MODE_C;
        c.presents = &presents;
        cases.push_back(std::move(c));
    }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_ALL);
    for (size_t k = 0; k < cases.size(); k++)
        for (int fuse = 0; fuse < 2; fuse++) {
            const SfRun& hk = res[k].hk[fuse];
            const std::string id = cases[k].name + (fuse ? ", hook fused" : ", hook separate");
            CHECK_MESSAGE(hk.out[2] == hk.out[3], id << ": held-rects -> partial differs from full run");
        }
}
// STAR TUNING = AUTO on the two hosts: the overlay resolves the panel file's own settings itself (FaldRunPasses), the hook is
// handed the resolved numbers in its tuning tail (src/dwm_inject.cpp; the DLL knows nothing of AUTO). The same picture on
// every path — and not the picture of the stored v1 numbers, on either host.
TEST_CASE("FALD star AUTO: the overlay's own resolve equals the hook on the host's, every path (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const std::vector<SfPresent> presents = SfEveryPath(false);
    std::vector<SfCase> cases;                       // per layer: AUTO, then CUSTOM with the v1 numbers
    for (int twoSlices = 0; twoSlices < 2; twoSlices++) {
        const std::vector<char> panel = SfPanel(twoSlices != 0);
        const FaldStarResolved v = SfResolve(SyPanelFile(panel).path);
        CHECK(v.areaLo == (twoSlices ? 57.0f : 40.0f));
        CHECK(v.areaHi == (twoSlices ? 226.0f : 160.0f));
        CHECK(v.keepNits == 155.0f);
        CHECK(v.evenReach == 2u);
        CHECK(v.reach == 1u);
        CHECK(v.span == (twoSlices ? 15u : 12u));
        for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
            for (bool autoTune : { true, false }) {
                SfCase c;
                c.name = std::string(SfLattice(twoSlices != 0)) + ", core " + FaldCoreModeName(coreMode) + (autoTune ? ", AUTO" : ", CUSTOM v1");
                c.panel = panel; c.coreMode = coreMode; c.autoTune = autoTune; c.presents = &presents;
                cases.push_back(std::move(c));
            }
    }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_FUSED);
    for (size_t k = 0; k < cases.size(); k += 2)
        for (int host = 0; host < 2; host++) {
            const SfRun& a = host ? res[k].hk[1] : res[k].ov[1];
            const SfRun& v1 = host ? res[k + 1].hk[1] : res[k + 1].ov[1];
            CHECK_MESSAGE(a.st[0].any == 1u, cases[k].name << (host ? ", hook" : ", overlay") << ": no zone acts on the first frame");
            for (size_t i = 0; i < presents.size(); i++)
                CHECK_MESSAGE(a.out[i] != v1.out[i], cases[k].name << (host ? ", hook" : ", overlay") << ", present " << i << " (" << presents[i].what
                              << "): the picture of the v1 numbers: AUTO is not in effect");
        }
}

// S0's probe reads the source up to 2 x span px past a zone's border, so a zone's star rule hangs on pixels outside the zone:
// a partial run must sweep the neighbours within that distance too (the rects grown by 2 x FaldStarSpan(areaHi), FaldTouchedZones
// inflatePx). Each step edits ONLY the far side of a zone border: the 12-px stub on the near side is a short bright spot (pulled
// to 160 nits) until its continuation makes it a 30-px line (left alone) and again when that goes; the F line ends 17 px past
// the border its rect does not touch. Without the grown rects the stubs keep the kind they had. Every present also runs in full.
// (near solid content the rule would let go by itself: nbLo / nbHi 0.9 / 1 keep that out of it. The seven 40-nit specks hold the
// target at keepNits. Both lattices have borders at x 160 and 240 and y 90.)
TEST_CASE("FALD star v2: line ending inside neighbour zone matches full path on partial run (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const float sky = 0.0125f, lit = 12.5f;          // 1 and 1000 nits
    std::vector<SfPresent> part;
    std::vector<unsigned char> f = SfFlat(sky);
    for (const RECT& rc : { SfAt(40, 20), SfAt(120, 60), SfAt(200, 20), SfAt(360, 60), SfAt(520, 20), SfAt(600, 200), SfAt(280, 250) })
        SyPatch(f, rc, FaldSynthHalf(0.5f));
    const RECT hOn = SfAt(240, 110, 18, 1), vOn = SfAt(420, 90, 1, 18), fOn = SfAt(177, 200, 5, 1);   // beyond the borders x 240, y 90, x 160
    SfNext(part, f, SF_FULL, { { SfAt(228, 110, 12, 1), lit }, { SfAt(420, 78, 1, 12), lit }, { SfAt(156, 200, 21, 1), lit } },
           "two 12-px stubs up to a border, a 21-px line across one");
    SfNext(part, f, SF_PART, { { hOn, lit } }, "the horizontal stub goes on in the next zone: a line");
    SfNext(part, f, SF_PART, { { vOn, lit } }, "the vertical one too");
    SfNext(part, f, SF_PART, { { fOn, lit } }, "the line across the border grows, 17 px from it");
    SfNext(part, f, SF_PART, { { hOn, sky } }, "the horizontal line ends at the border again");
    SfNext(part, f, SF_PART, { { vOn, sky } }, "the vertical one too");
    SfNext(part, f, SF_PART, { { fOn, sky } }, "the third is 21 px again");
    const uint32_t acts[] = { 4, 3, 2, 0, 1, 2, 4 };   // zones Balance can change (the CPU emulation's): each stub's, the third line's two
    REQUIRE(part.size() == sizeof(acts) / sizeof(acts[0]));
    std::vector<SfPresent> full = part;
    for (SfPresent& p : full) p.path = SF_FULL;
    std::vector<SfCase> cases;                       // per layer: the change-driven path, then every present full
    for (int twoSlices = 0; twoSlices < 2; twoSlices++)
        for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
            for (const std::vector<SfPresent>* l : { &part, &full }) {
                SfCase c;
                c.name = std::string(SfLattice(twoSlices != 0)) + ", core " + FaldCoreModeName(coreMode) + (l == &full ? ", all full" : ", change-driven");
                c.panel = SfPanel(twoSlices != 0); c.coreMode = coreMode; c.presents = l;
                c.fs.nbLo = 0.9f; c.fs.nbHi = 1.0f;
                cases.push_back(std::move(c));
            }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_FUSED);
    for (size_t k = 0; k < cases.size(); k += 2)
        for (int host = 0; host < 2; host++) {
            const SfRun& p = host ? res[k].hk[1] : res[k].ov[1];
            const SfRun& a = host ? res[k + 1].hk[1] : res[k + 1].ov[1];
            const std::string id = cases[k].name + (host ? ", hook" : ", overlay");
            for (size_t i = 0; i < part.size(); i++) {
                CHECK_MESSAGE(p.out[i] == a.out[i], id << ", present " << i << " (" << part[i].what << "): differs from the full path");
                CHECK_MESSAGE(p.st[i].acts == acts[i], id << ", present " << i << " (" << part[i].what << "): " << p.st[i].acts << " zones act, expected " << acts[i]);
                CHECK_MESSAGE(a.st[i].acts == acts[i], id << ", present " << i << " in full (" << part[i].what << "): " << a.st[i].acts << " zones act, expected " << acts[i]);
            }
            // what moved lies outside the rects: the stubs, pulled / left alone / pulled (off 1000 nits: 12.5)
            const struct { int x, y; size_t on, off; const char* what; } stubs[2] = { { 230, 110, 1, 4, "horizontal" }, { 420, 80, 2, 5, "vertical" } };
            for (const auto& s : stubs) {
                const float before = SfPx(p.out[s.on - 1], s.x, s.y), line = SfPx(p.out[s.on], s.x, s.y), after = SfPx(p.out[s.off], s.x, s.y);
                CHECK_MESSAGE(line > 12.0f, id << ": the " << s.what << " line is not left alone: " << line);
                CHECK_MESSAGE((before < 0.5f * line && after < 0.5f * line), id << ": the " << s.what << " stub " << before << " -> " << line << " -> " << after);
            }
        }
}

// A 1-px line crosses zones as a small lit area (80 px^2 of a zone 80 px wide) and is no star: untouched, the picture bit for
// bit that of the starfield off. A lone 2 x 2 star beside it is pulled and leaves the lines where they were. AUTO and CUSTOM.
TEST_CASE("FALD star v2: a 1-px line is left alone while a lone star is pulled (WARP, always on)") {
    const SyRestore restore;
    const HkFastRestore fastRestore;
    const float lit = 12.5f;                         // 1000 nits = the panel's white, on a 1-nit sky
    const int hx0 = 90, hx1 = 251, hy = 110, vx = 40, vy0 = 20, vy1 = 101, sx = 520, sy = 110;
    std::vector<SfPresent> presents;
    std::vector<unsigned char> f = SfFlat(0.0125f);
    for (const RECT& rc : { SfAt(120, 60), SfAt(200, 20), SfAt(360, 60), SfAt(600, 200), SfAt(280, 250) }) SyPatch(f, rc, FaldSynthHalf(0.5f));
    SfNext(presents, f, SF_FULL, { { { hx0, hy, hx1, hy + 1 }, lit }, { { vx, vy0, vx + 1, vy1 }, lit } }, "a horizontal and a vertical 1-px line");
    SfNext(presents, f, SF_PART, { { SfAt(sx, sy), lit } }, "a 2 x 2 star far from both");
    std::vector<SfCase> cases;                       // per layer and tuning: the starfield on, then off
    for (int twoSlices = 0; twoSlices < 2; twoSlices++)
        for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 })
            for (bool autoTune : { false, true })
                for (int star = 1; star >= 0; star--) {
                    SfCase c;
                    c.name = std::string(SfLattice(twoSlices != 0)) + ", core " + FaldCoreModeName(coreMode) + (autoTune ? ", AUTO" : ", CUSTOM v1")
                           + (star ? "" : " (starfield off)");
                    c.panel = SfPanel(twoSlices != 0); c.coreMode = coreMode; c.autoTune = autoTune; c.star = star != 0; c.presents = &presents;
                    cases.push_back(std::move(c));
                }
    const std::vector<SfResult> res = SfRunAll(cases, SF_KEEP_FUSED);
    for (size_t k = 0; k < cases.size(); k += 2)
        for (int host = 0; host < 2; host++) {
            const SfRun& on = host ? res[k].hk[1] : res[k].ov[1];
            const SfRun& off = host ? res[k + 1].hk[1] : res[k + 1].ov[1];
            const std::string id = cases[k].name + (host ? ", hook" : ", overlay");
            CHECK_MESSAGE((on.st[0].any == 0u && on.st[0].acts == 0u && on.st[0].groups == 0u), id << ": the lines alone: the gate's word " << on.st[0].any << ", "
                          << on.st[0].acts << " zones act, " << on.st[0].groups << " swept");
            CHECK_MESSAGE(on.out[0] == off.out[0], id << ": the starfield changed a picture of lines alone");
            CHECK_MESSAGE((on.st[1].acts == 1u && on.st[1].groups == 1u), id << ": with the star " << on.st[1].acts << " zones act, " << on.st[1].groups << " swept");
            float starOn = 0.0f, starOff = 0.0f, lo = 1.0e9f, hi = 0.0f;
            for (int y = sy; y < sy + 2; y++)
                for (int x = sx; x < sx + 2; x++) { starOn = (std::max)(starOn, SfPx(on.out[1], x, y)); starOff = (std::max)(starOff, SfPx(off.out[1], x, y)); }
            auto ratio = [&](int x, int y) {
                const float r = SfPx(on.out[1], x, y) / SfPx(off.out[1], x, y);
                lo = (std::min)(lo, r); hi = (std::max)(hi, r);
            };
            for (int x = hx0; x < hx1; x++) ratio(x, hy);
            for (int y = vy0; y < vy1; y++) ratio(vx, y);
            CHECK_MESSAGE((starOff > 10.0f && starOn < 0.5f * starOff), id << ": the star is " << starOff << " with the starfield off and " << starOn << " with it on");
            CHECK_MESSAGE((lo > 0.99f && hi < 1.01f), id << ": the lines beside a pulled star are at " << lo << " .. " << hi << " of the starfield off");
        }
}
#endif
#endif
