// DesktopLUT - test_dwm_hook_cp3.cpp
// Checkpoint 3 unit & live x64/WARP verification tests:
//   - GPR-aware unload drain (DwmHookContextInRanges catches indirect vtable-hook pointers in RAX..R15)
//   - 3-tier self-healing symbol resolver (Tier 1 GUID table, Tier 3 .rdata structural vtable scan, resolution.dat round-trip)
//   - Offline IPA volatile-register reuse audit on real System32\dwmcore.dll (OverlaysEnabled callers)
//   - LIVE x64 machine-code execution test of EmitRegisterPreservingBoolThunk verifying 100% bit-exact preservation
//     of RCX, RDX, R8..R11, XMM0..XMM5 across a clobbering C++ helper
//   - WARP per-monitor VRR passthrough fast-bypass (DWM_HOOK_POLICY_VRR_PASSTHROUGH toggles 0 ms without unloading LUT)

#include "doctest.h"
#include "../shared/dwm_hook_unload.h"
#include "../shared/dwm_hook_resolution.h"
#include "../shared/dwm_hook_config.h"
#include "../shared/dwm_hook_lut_bin.h"
#include "../dwm_hook/hook_render.h"
#include "../dwm_hook/hook_lut.h"
#include "dwm_symbol_resolver.h"
#include "dwmcore_scan.h"
#include "whitelist.h"
#include "dwm_inject.h"
#include "gui.h"
#include "../shared/dwm_hook_selective_policy.h"

#include <windows.h>
#include <d3d11.h>
#include <emmintrin.h>
#include <cstdint>
#include <cstring>

extern bool isWindows11_25h2;

namespace {

// Helper deliberately called by EmitRegisterPreservingBoolThunk: clobbers volatile XMM0..XMM5 and GPRs
// and records the received `ctx` pointer to verify argument forwarding.
static uintptr_t g_thunkReceivedCtx = 0;
static volatile bool g_thunkReturnVal = false;

static volatile int g_thunkSink = 0;

__declspec(noinline) extern "C" bool __fastcall ClobberingBoolHelper(void* ctx) noexcept {
    g_thunkReceivedCtx = reinterpret_cast<uintptr_t>(ctx);
    // Aggressively overwrite xmm0..xmm5 and scratch values to guarantee the thunk actually saved & restored them.
    const int s = g_thunkSink;
    __m128i junk0 = _mm_set1_epi32(0x11111111 + s);
    __m128i junk1 = _mm_set1_epi32(0x22222222 + s);
    __m128i junk2 = _mm_set1_epi32(0x33333333 + s);
    __m128i junk3 = _mm_set1_epi32(0x44444444 + s);
    __m128i junk4 = _mm_set1_epi32(0x55555555 + s);
    __m128i junk5 = _mm_set1_epi32(0x66666666 + s);
    __m128i acc = _mm_xor_si128(junk0, junk1);
    acc = _mm_xor_si128(acc, junk2);
    acc = _mm_xor_si128(acc, junk3);
    acc = _mm_xor_si128(acc, junk4);
    acc = _mm_xor_si128(acc, junk5);
    g_thunkSink = _mm_cvtsi128_si32(acc);
    return g_thunkReturnVal;
}

bool ReadCenterPixelBGRA8_CP3(ID3D11Device* dev, ID3D11DeviceContext* dc, ID3D11Texture2D* tex,
                              uint8_t& r, uint8_t& g, uint8_t& b) {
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
    b = p[0]; g = p[1]; r = p[2];
    dc->Unmap(stg, 0);
    stg->Release();
    return true;
}

}  // namespace

TEST_CASE("CP3: DwmHookContextInRanges catches indirect vtable-hook pointers in GPRs (RAX..R15) without false positives") {
    const DwmHookCodeRange ranges[1] = { { 0x7FF000001000ull, 0x7FF000040000ull } };
    const uintptr_t indirectTargets[2] = { 0x7FF000012340ull, 0x7FF000012580ull };

    alignas(16) CONTEXT ctx = {};
    ctx.Rip = 0x7FF812345678ull;   // inside dwmcore.dll (outside DwmHook.dll!)
    ctx.Rax = 0x7FF000001000ull;   // module base (NOT an exact indirectTarget -> must NOT false-positive!)
    ctx.Rcx = 0x0000020012340000ull;

    uintptr_t hit = 0;
    bool viaGpr = false;
    CHECK_FALSE(DwmHookContextInRanges(ctx, ranges, 1, indirectTargets, 2, &hit, &viaGpr));

    // Preempted right after `mov rax, [vtable+0x120]` before `call __guard_dispatch_icall_fptr`!
    ctx.Rax = indirectTargets[0];
    CHECK(DwmHookContextInRanges(ctx, ranges, 1, indirectTargets, 2, &hit, &viaGpr));
    CHECK(viaGpr);
    CHECK(hit == indirectTargets[0]);

    // Also caught in R11 / R15 (non-RAX register allocation).
    ctx.Rax = 0;
    ctx.R11 = indirectTargets[1];
    CHECK(DwmHookContextInRanges(ctx, ranges, 1, indirectTargets, 2, &hit, &viaGpr));
    CHECK(viaGpr);
    CHECK(hit == indirectTargets[1]);

    // Direct RIP inside DLL image still caught with viaGpr == false.
    ctx.R11 = 0;
    ctx.Rip = 0x7FF000015000ull;
    CHECK(DwmHookContextInRanges(ctx, ranges, 1, indirectTargets, 2, &hit, &viaGpr));
    CHECK_FALSE(viaGpr);
    CHECK(hit == 0x7FF000015000ull);
}

TEST_CASE("CP3: Symbol resolver (Tier 1 GUID + Tier 3 .rdata structural vtable scan), resolution.dat round-trip, and IPA audit") {
    wchar_t sysDir[MAX_PATH] = {};
    REQUIRE(GetSystemDirectoryW(sysDir, MAX_PATH) > 0);
    DwmcoreImage img;
    if (!LoadDwmcoreImage(std::wstring(sysDir) + L"\\dwmcore.dll", img)) {
        MESSAGE("Skipping System32\\dwmcore.dll test (file unavailable)");
        return;
    }
    REQUIRE(img.valid);
    REQUIRE(img.hasCodeView);

    // 1. Resolve via ResolveDwmcoreSymbols (gate 25H2-specific assertions on actual 25H2 branch)
    const bool is25h2Img = (DwmHookBranchFor(26200u, &img) == DwmHookBranch::Win11_25H2);
    const DwmHookResolution res = ResolveDwmcoreSymbols(img, 26200u);
    if (!is25h2Img) {
        MESSAGE("Skipping 25H2-specific symbol assertions on non-25H2 dwmcore.dll");
        return;
    }
    CHECK(res.valid);
    CHECK(res.hasGuid);
    CHECK(res.presentRva != 0u);
    CHECK(res.overlaysEnabledRva != 0u);
    CHECK(res.overlayTestModeRva != 0u);
    CHECK(res.ddisplaySwapChainVtableRva != 0u);
    CHECK(res.ddisplayCheckIFlipRva != 0u);
    CHECK(res.legacySwapChainVtableRva != 0u);
    CHECK(res.legacyCheckIFlipRva != 0u);

    // 2. Independently run Tier 3 structural .rdata scanner and confirm it finds the EXACT same vtables!
    uint32_t ddVt = 0, dd36 = 0, legVt = 0, leg36 = 0;
    CHECK(DiscoverSwapChainVtablesStructural(img, ddVt, dd36, legVt, leg36));
    CHECK(ddVt == res.ddisplaySwapChainVtableRva);
    CHECK(dd36 == res.ddisplayCheckIFlipRva);
    CHECK(legVt == res.legacySwapChainVtableRva);
    CHECK(leg36 == res.legacyCheckIFlipRva);

    // 3. Serialize & parse `resolution.dat` round-trip + malformed/overlong-hex rejection
    char buf[1024] = {};
    const size_t n = DwmHookSerializeResolution(res, buf, sizeof(buf));
    REQUIRE(n > 0u);
    DwmHookResolution parsed;
    REQUIRE(DwmHookParseResolutionText(buf, parsed));
    CHECK(std::memcmp(parsed.pdbGuid, res.pdbGuid, 16) == 0);
    CHECK(parsed.pdbAge == res.pdbAge);
    CHECK(parsed.sizeOfImage == res.sizeOfImage);
    CHECK(parsed.presentRva == res.presentRva);
    CHECK(parsed.overlaysEnabledRva == res.overlaysEnabledRva);
    CHECK(parsed.ddisplaySwapChainVtableRva == res.ddisplaySwapChainVtableRva);
    CHECK(parsed.ddisplayCheckIFlipRva == res.ddisplayCheckIFlipRva);
    CHECK(parsed.legacySwapChainVtableRva == res.legacySwapChainVtableRva);
    CHECK(parsed.legacyCheckIFlipRva == res.legacyCheckIFlipRva);

    DwmHookResolution bad;
    CHECK_FALSE(DwmHookParseResolutionText("sym present 1234\n", bad));
    CHECK_FALSE(DwmHookParseResolutionText("v1\nguid 00112233445566778899aabbccddeeff00 1 10000\n", bad));

    // 4. Verify DwmHookReadLoadedModuleIdentity against our own mapped module and crafted truncated/overflow inputs
    HMODULE hSelf = GetModuleHandleW(nullptr);
    REQUIRE(hSelf != nullptr);
    size_t selfImgSz = 0;
    uint8_t selfGuid[16] = {};
    uint32_t selfAge = 0;
    // Truncated mappedSize must fail cleanly without OOB read
    CHECK_FALSE(DwmHookReadLoadedModuleIdentity(reinterpret_cast<const unsigned char*>(hSelf), 32, &selfImgSz, selfGuid, &selfAge));
    // Synthetic malformed PE with overflow dbgRva + dbgSz > uint32_max must fail cleanly
    std::vector<uint8_t> bogus(4096, 0);
    bogus[0] = 'M'; bogus[1] = 'Z';
    uint32_t lf = 0x80; std::memcpy(bogus.data() + 0x3C, &lf, 4);
    bogus[0x80] = 'P'; bogus[0x81] = 'E';
    uint16_t optSz = 240, magic = 0x20B;
    std::memcpy(bogus.data() + 0x80 + 20, &optSz, 2);
    std::memcpy(bogus.data() + 0x80 + 24, &magic, 2);
    uint32_t imgSz = 0x20000u, numDirs = 16u, dbgRva = 0xFFFFFFF0u, dbgSz = 0x100u;
    std::memcpy(bogus.data() + 0x80 + 24 + 56, &imgSz, 4);
    std::memcpy(bogus.data() + 0x80 + 24 + 108, &numDirs, 4);
    std::memcpy(bogus.data() + 0x80 + 24 + 112 + 6 * 8, &dbgRva, 4);
    std::memcpy(bogus.data() + 0x80 + 24 + 112 + 6 * 8 + 4, &dbgSz, 4);
    CHECK_FALSE(DwmHookReadLoadedModuleIdentity(bogus.data(), bogus.size(), &selfImgSz, selfGuid, &selfAge));

    // 5. Offline IPA audit on OverlaysEnabled: proves real dwmcore.dll callers reuse volatile regs across call!
    const DwmIpaAuditResult ipa = AuditTargetCallerIpa(img, res.overlaysEnabledRva);
    CHECK(ipa.totalCallers >= 1);
    MESSAGE("dwmcore OverlaysEnabled IPA audit: totalCallers=", ipa.totalCallers,
            ", volatileReuseCallers=", ipa.volatileReuseCallers);
    CHECK(ipa.volatileReuseCallers >= 1);
}

#if defined(_M_X64)
TEST_CASE("CP3: EmitRegisterPreservingBoolThunk preserves 100% of volatile GPRs and XMM0..XMM5 in live x64 execution") {
    struct alignas(16) RegSnapshot {
        uint64_t rcx, rdx, r8, r9, r10, r11;
        uint64_t retVal, pad;
        uint64_t xmm[6][2];
    };
    static_assert(offsetof(RegSnapshot, rcx) == 0x00, "rcx");
    static_assert(offsetof(RegSnapshot, rdx) == 0x08, "rdx");
    static_assert(offsetof(RegSnapshot, r8)  == 0x10, "r8");
    static_assert(offsetof(RegSnapshot, r9)  == 0x18, "r9");
    static_assert(offsetof(RegSnapshot, r10) == 0x20, "r10");
    static_assert(offsetof(RegSnapshot, r11) == 0x28, "r11");
    static_assert(offsetof(RegSnapshot, retVal) == 0x30, "retVal");
    static_assert(offsetof(RegSnapshot, xmm) == 0x40, "xmm");

    void* page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    REQUIRE(page != nullptr);
    struct PageGuard { void* p; ~PageGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } pg{ page };

    uint8_t* thunk = static_cast<uint8_t*>(page);
    const size_t thunkLen = EmitRegisterPreservingBoolThunk(thunk, 256, reinterpret_cast<const void*>(&ClobberingBoolHelper));
    REQUIRE(thunkLen > 0u);
    REQUIRE(thunkLen < 240u);
    auto* rtFn = static_cast<PRUNTIME_FUNCTION>(DwmHookWriteBoolThunkUnwindTable(thunk, 512, thunkLen));
    REQUIRE(rtFn != nullptr);
    REQUIRE(RtlAddFunctionTable(rtFn, 1, reinterpret_cast<DWORD64>(thunk)));
    struct UnwindGuard { PRUNTIME_FUNCTION fn; ~UnwindGuard() { if (fn) RtlDeleteFunctionTable(fn); } } ug{ rtFn };
    // Verify Windows x64 runtime lookup finds our unwind entry for an IP inside the thunk body.
    DWORD64 imgBase = 0;
    PRUNTIME_FUNCTION looked = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(thunk + 20), &imgBase, nullptr);
    REQUIRE(looked != nullptr);
    CHECK(imgBase == reinterpret_cast<DWORD64>(thunk));
    CHECK(looked->BeginAddress == 0u);
    CHECK(looked->EndAddress == (DWORD)thunkLen);

    // Emit a tiny x64 harness at page + 0x200:
    //   void __fastcall RunHarness(RegSnapshot* in /*rcx*/, RegSnapshot* out /*rdx*/, void* thunkAddr /*r8*/)
    // Loads all 6 volatile GPRs and XMM0..XMM5 from `in`, calls `thunkAddr`, and saves all 6 volatile GPRs,
    // XMM0..XMM5, and RAX into `out`!
    uint8_t* harness = thunk + 0x200;
    size_t o = 0;
    auto put = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) harness[o++] = b;
    };
    // Save callee-saved rbx, rsi, rdi (3 pushes -> RSP aligned on 16-byte boundary before sub rsp, 0x28 -> 8-mod-16 -> call makes 16-aligned!)
    put({ 0x53, 0x56, 0x57 });                   // push rbx; push rsi; push rdi
    put({ 0x48, 0x83, 0xEC, 0x20 });             // sub rsp, 0x20 (3 pushes + ret = 32B -> 16B aligned; -0x20 -> 16B aligned)
    put({ 0x48, 0x89, 0xCB });                   // mov rbx, rcx (in)
    put({ 0x48, 0x89, 0xD6 });                   // mov rsi, rdx (out)
    put({ 0x4C, 0x89, 0xC7 });                   // mov rdi, r8  (thunkAddr)
    // Load XMM0..XMM5 from [rbx+0x40..0x90]
    put({ 0x0F, 0x28, 0x43, 0x40 });             // movaps xmm0, [rbx+0x40]
    put({ 0x0F, 0x28, 0x4B, 0x50 });             // movaps xmm1, [rbx+0x50]
    put({ 0x0F, 0x28, 0x53, 0x60 });             // movaps xmm2, [rbx+0x60]
    put({ 0x0F, 0x28, 0x5B, 0x70 });             // movaps xmm3, [rbx+0x70]
    put({ 0x0F, 0x28, 0xA3, 0x80, 0x00, 0x00, 0x00 }); // movaps xmm4, [rbx+0x80]
    put({ 0x0F, 0x28, 0xAB, 0x90, 0x00, 0x00, 0x00 }); // movaps xmm5, [rbx+0x90]
    // Load volatile GPRs from [rbx+0x00..0x28]
    put({ 0x48, 0x8B, 0x4B, 0x00 });             // mov rcx, [rbx+0x00]
    put({ 0x48, 0x8B, 0x53, 0x08 });             // mov rdx, [rbx+0x08]
    put({ 0x4C, 0x8B, 0x43, 0x10 });             // mov r8,  [rbx+0x10]
    put({ 0x4C, 0x8B, 0x4B, 0x18 });             // mov r9,  [rbx+0x18]
    put({ 0x4C, 0x8B, 0x53, 0x20 });             // mov r10, [rbx+0x20]
    put({ 0x4C, 0x8B, 0x5B, 0x28 });             // mov r11, [rbx+0x28]
    // Call thunk!
    put({ 0xFF, 0xD7 });                         // call rdi
    // Save resulting volatile GPRs + RAX + XMM0..XMM5 into [rsi+...]
    put({ 0x48, 0x89, 0x4E, 0x00 });             // mov [rsi+0x00], rcx
    put({ 0x48, 0x89, 0x56, 0x08 });             // mov [rsi+0x08], rdx
    put({ 0x4C, 0x89, 0x46, 0x10 });             // mov [rsi+0x10], r8
    put({ 0x4C, 0x89, 0x4E, 0x18 });             // mov [rsi+0x18], r9
    put({ 0x4C, 0x89, 0x56, 0x20 });             // mov [rsi+0x20], r10
    put({ 0x4C, 0x89, 0x5E, 0x28 });             // mov [rsi+0x28], r11
    put({ 0x48, 0x89, 0x46, 0x30 });             // mov [rsi+0x30], rax
    put({ 0x0F, 0x29, 0x46, 0x40 });             // movaps [rsi+0x40], xmm0
    put({ 0x0F, 0x29, 0x4E, 0x50 });             // movaps [rsi+0x50], xmm1
    put({ 0x0F, 0x29, 0x56, 0x60 });             // movaps [rsi+0x60], xmm2
    put({ 0x0F, 0x29, 0x5E, 0x70 });             // movaps [rsi+0x70], xmm3
    put({ 0x0F, 0x29, 0xA6, 0x80, 0x00, 0x00, 0x00 }); // movaps [rsi+0x80], xmm4
    put({ 0x0F, 0x29, 0xAE, 0x90, 0x00, 0x00, 0x00 }); // movaps [rsi+0x90], xmm5
    put({ 0x48, 0x83, 0xC4, 0x20 });             // add rsp, 0x20
    put({ 0x5F, 0x5E, 0x5B, 0xC3 });             // pop rdi; pop rsi; pop rbx; ret

    FlushInstructionCache(GetCurrentProcess(), page, 4096);

    using HarnessFn = void(__fastcall*)(const RegSnapshot*, RegSnapshot*, void*);
    auto runHarness = reinterpret_cast<HarnessFn>(harness);

    RegSnapshot in = {};
    in.rcx = 0x00001234CAFEBABEull;
    in.rdx = 0xDEADBEEF00112233ull;
    in.r8  = 0xFEDCBA9876543210ull;
    in.r9  = 0x0123456789ABCDEFull;
    in.r10 = 0xA5A5A5A55A5A5A5Aull;
    in.r11 = 0x13579BDF2468ACE0ull;
    for (int i = 0; i < 6; i++) {
        in.xmm[i][0] = 0x1010101010101010ull * (uint64_t)(i + 1) + 0xAAu;
        in.xmm[i][1] = 0x2020202020202020ull * (uint64_t)(i + 1) + 0x55u;
    }

    for (bool want : { true, false }) {
        RegSnapshot out = {};
        g_thunkReceivedCtx = 0;
        g_thunkReturnVal = want;
        runHarness(&in, &out, thunk);

        CHECK(g_thunkReceivedCtx == in.rcx);
        CHECK(out.retVal == (want ? 1ull : 0ull));
        CHECK(out.rcx == in.rcx);
        CHECK(out.rdx == in.rdx);
        CHECK(out.r8  == in.r8);
        CHECK(out.r9  == in.r9);
        CHECK(out.r10 == in.r10);
        CHECK(out.r11 == in.r11);
        for (int i = 0; i < 6; i++) {
            CHECK(out.xmm[i][0] == in.xmm[i][0]);
            CHECK(out.xmm[i][1] == in.xmm[i][1]);
        }
    }
}
#endif

TEST_CASE("CP3: Per-monitor VRR passthrough policy suspends and resumes shading on WARP with zero LUT unload") {
    // 1. Verify host whitelist target tracking
    SetMonitorVrrPassthroughState(true, false, { { 2560, 0 } });
    CHECK(IsMonitorVrrPassthrough(2560, 0));
    CHECK_FALSE(IsMonitorVrrPassthrough(0, 0));
    SetMonitorVrrPassthroughState(false, false, {});
    CHECK_FALSE(IsMonitorVrrPassthrough(2560, 0));

    // 2. Verify RenderLUT VRR_PASSTHROUGH fast-bypass toggles shading off and back on without unloading the 3D LUT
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
            HookSetSelectiveIFlipActive(false);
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

    const uint32_t pid = GetCurrentProcessId();
    const uint32_t gen = 9901u;
    const size_t payloadBytes = DlutBinPayloadBytes(4u);
    const size_t totalBytes = sizeof(DwmHookLutBlob) + payloadBytes;
    wchar_t name[128];
    swprintf_s(name, L"Local\\DesktopLUT_DwmHook_LutBlob_%lu_%lu", (unsigned long)pid, (unsigned long)gen);
    HANDLE hSec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)totalBytes, name);
    REQUIRE(hSec != nullptr);
    auto* blob = static_cast<DwmHookLutBlob*>(MapViewOfFile(hSec, FILE_MAP_WRITE, 0, 0, totalBytes));
    REQUIRE(blob != nullptr);
    std::memset(blob, 0, sizeof(DwmHookLutBlob));
    blob->magic = DWM_HOOK_LUT_BLOB_MAGIC;
    blob->headerBytes = sizeof(DwmHookLutBlob);
    blob->gen = gen; blob->left = 300; blob->top = 400; blob->isHdr = 0u;
    blob->lutSize = 4u; blob->payloadBytes = (uint32_t)payloadBytes;
    float* dst = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(blob) + sizeof(DwmHookLutBlob));
    for (size_t i = 0; i < 64u; i++) {
        dst[i * 4 + 0] = 1.0f; dst[i * 4 + 1] = 0.0f; dst[i * 4 + 2] = 0.0f; dst[i * 4 + 3] = 1.0f;
    }

    std::memset(g_monitorHdrStates, 0, sizeof(g_monitorHdrStates));
    g_numMonitorHdrStates = 1;
    g_monitorHdrStates[0].left = 300; g_monitorHdrStates[0].top = 400;
    g_monitorHdrStates[0].width = 16; g_monitorHdrStates[0].height = 16;
    g_monitorHdrStates[0].bpc = 8;    g_monitorHdrStates[0].isHdr = false;
    g_monitorHdrStates[0].hostPid = pid;
    g_monitorHdrStates[0].lutGen[0] = gen;
    g_monitorHdrStates[0].policyFlags = DWM_HOOK_POLICY_NEEDS_COMPOSITION;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* bb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &bb)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)));
    struct BbGuard { ID3D11Texture2D* t; ID3D11RenderTargetView* r; HANDLE s; void* v; ~BbGuard() { if (r) r->Release(); if (t) t->Release(); if (v) UnmapViewOfFile(v); if (s) CloseHandle(s); } } bbg{ bb, rtv, hSec, blob };

    void* fakeCtx = reinterpret_cast<void*>(0x30001000ull);
    tagRECT fullRc = { 0, 0, 16, 16 };
    const float gray[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
    uint8_t r = 0, g = 0, b = 0;

    // Active composition -> RED pixels
    HookSetSelectiveIFlipActive(false);
    dc->ClearRenderTargetView(rtv, gray);
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    REQUIRE(ReadCenterPixelBGRA8_CP3(dev, dc, bb, r, g, b));
    CHECK(r >= 253); CHECK(g <= 2); CHECK(b <= 2);

    // Default-config safety check (CP3 audit H1): with Selective iFlip OFF, even if VRR_PASSTHROUGH is set
    // in policyFlags, RenderLUT must NOT bypass the 3D LUT (preserves legacy hook mode behavior).
    g_monitorHdrStates[0].policyFlags |= DWM_HOOK_POLICY_VRR_PASSTHROUGH;
    dc->ClearRenderTargetView(rtv, gray);
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    REQUIRE(ReadCenterPixelBGRA8_CP3(dev, dc, bb, r, g, b));
    CHECK(r >= 253); CHECK(g <= 2); CHECK(b <= 2);

    // Engage Selective iFlip + VRR passthrough -> 0 ms bypass, pixels stay GRAY, LUT stays resident!
    HookSetSelectiveIFlipActive(true);
    dc->ClearRenderTargetView(rtv, gray);
    CHECK_FALSE(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    CHECK(GetActiveLutCount() == 1);
    REQUIRE(ReadCenterPixelBGRA8_CP3(dev, dc, bb, r, g, b));
    CHECK(r >= 126); CHECK(r <= 130);
    CHECK(g >= 126); CHECK(g <= 130);
    CHECK(b >= 126); CHECK(b <= 130);

    // Exit VRR passthrough -> RED pixels immediately return on the very next frame!
    g_monitorHdrStates[0].policyFlags &= ~DWM_HOOK_POLICY_VRR_PASSTHROUGH;
    dc->ClearRenderTargetView(rtv, gray);
    CHECK(ApplyLUTDirect(fakeCtx, bb, &fullRc, 1, nullptr));
    REQUIRE(ReadCenterPixelBGRA8_CP3(dev, dc, bb, r, g, b));
    CHECK(r >= 253); CHECK(g <= 2); CHECK(b <= 2);
}

TEST_CASE("CP3 selective: DwmHookSelectiveRefuseByIdentity handles calibrated, VRR passthrough, uncalibrated, clones, targetId, and fail-closed fallback") {
    // Topology:
    //   Row 0: calibrated primary (NEEDS_COMPOSITION), LUID (0xAA, 0), source 0, target 0x100
    //   Row 1: calibrated + VRR_PASSTHROUGH secondary, LUID (0xAA, 0), source 1, target 0x200
    //   Row 2: uncalibrated tertiary (policyFlags = 0), LUID (0xAA, 0), source 2, target 0x300
    const DwmHookSelectivePolicyRow rows[3] = {
        { DWM_HOOK_POLICY_NEEDS_COMPOSITION, true, 0xAAu, 0, 0u, 0x100u, 0, 0 },
        { DWM_HOOK_POLICY_NEEDS_COMPOSITION | DWM_HOOK_POLICY_VRR_PASSTHROUGH, true, 0xAAu, 0, 1u, 0x200u, 3840, 0 },
        { 0u, true, 0xAAu, 0, 2u, 0x300u, -1920, 0 },
    };
    int why = -1;

    // 1. Matched calibrated row -> refuse (MATCHED).
    CHECK(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xAAu, 0, 0u, true, 0x100u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);

    // 2. Matched calibrated + VRR_PASSTHROUGH row -> allow (MATCHED).
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xAAu, 0, 1u, true, 0x200u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);

    // 3. Matched uncalibrated row (policyFlags == 0) while Row 0 needs composition -> allow (MATCHED)!
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xAAu, 0, 2u, true, 0x300u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);

    // 4. targetValid == true discriminates targetId; targetValid == false matches by LUID+source only.
    why = -1;
    CHECK(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xAAu, 0, 2u, true, 0x999u, &why)); // wrong targetId -> UNMATCHED -> fail closed!
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xAAu, 0, 2u, false, 0x999u, &why)); // targetValid=false -> MATCHED Row 2 -> allow!
    CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);

    // 5. Cloned display (2 rows sharing LUID+source, one calibrated + one uncalibrated) -> refuse (fail closed across clones, either row order!).
    {
        const DwmHookSelectivePolicyRow clonesA[2] = {
            { DWM_HOOK_POLICY_NEEDS_COMPOSITION, true, 0xBBu, 1, 0u, 0x100u, 0, 0 },
            { 0u,                                true, 0xBBu, 1, 0u, 0x200u, 0, 0 },
        };
        const DwmHookSelectivePolicyRow clonesB[2] = { clonesA[1], clonesA[0] };

        why = -1;
        CHECK(DwmHookSelectiveRefuseByIdentity(clonesA, 2, true, 0xBBu, 1, 0u, false, 0u, &why));
        CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);
        why = -1;
        CHECK(DwmHookSelectiveRefuseByIdentity(clonesB, 2, true, 0xBBu, 1, 0u, false, 0u, &why));
        CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);

        // When targetValid == true, individual clone target can still be discriminated if targets differ; if targets also match, refuses.
        const DwmHookSelectivePolicyRow sameTargetClones[2] = {
            { 0u,                                true, 0xBBu, 1, 0u, 0x100u, 0, 0 },
            { DWM_HOOK_POLICY_NEEDS_COMPOSITION, true, 0xBBu, 1, 0u, 0x100u, 0, 0 },
        };
        why = -1;
        CHECK(DwmHookSelectiveRefuseByIdentity(sameTargetClones, 2, true, 0xBBu, 1, 0u, true, 0x100u, &why));
        CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);
    }

    // 6. scValid == false, row.identityValid == false, or unmatched identity:
    //    fail closed when ANY row needs composition (UNMATCHED); allow when NO row needs composition!
    why = -1;
    CHECK(DwmHookSelectiveRefuseByIdentity(rows, 3, /*scValid=*/false, 0xAAu, 0, 2u, true, 0x300u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    why = -1;
    CHECK(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xCCu, 0, 2u, false, 0u, &why)); // wrong LUID low
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    why = -1;
    CHECK(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xAAu, 9, 2u, false, 0u, &why)); // wrong LUID high
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    why = -1;
    CHECK(DwmHookSelectiveRefuseByIdentity(rows, 3, true, 0xAAu, 0, 7u, false, 0u, &why)); // wrong sourceId
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    // Row with identityValid == false cannot match even if numbers agree -> fails closed when another row needs composition.
    const DwmHookSelectivePolicyRow invalidIdRows[2] = {
        { DWM_HOOK_POLICY_NEEDS_COMPOSITION, true,  0xAAu, 0, 0u, 0x100u, 0, 0 },
        { 0u,                                false, 0xAAu, 0, 2u, 0x300u, -1920, 0 },
    };
    why = -1;
    CHECK(DwmHookSelectiveRefuseByIdentity(invalidIdRows, 2, true, 0xAAu, 0, 2u, true, 0x300u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    // When NO row needs composition (only uncalibrated and VRR_PASSTHROUGH rows), unmatched / scValid==false allows flip!
    const DwmHookSelectivePolicyRow noCompRows[2] = {
        { DWM_HOOK_POLICY_NEEDS_COMPOSITION | DWM_HOOK_POLICY_VRR_PASSTHROUGH, true, 0xAAu, 0, 1u, 0x200u, 3840, 0 },
        { 0u, true, 0xAAu, 0, 2u, 0x300u, -1920, 0 },
    };
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByIdentity(noCompRows, 2, false, 0u, 0, 0u, false, 0u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByIdentity(noCompRows, 2, true, 0xFFu, 0, 9u, false, 0u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    // Empty / null row table allows cleanly.
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByIdentity(nullptr, 0, true, 0xAAu, 0, 0u, false, 0u, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);
}

TEST_CASE("CP3 selective: DwmHookRoutingMethodIsAuthoritative and DwmHookSelectiveRefuseByPos") {
    // 1. Exhaustively verify every DwmHookRoutingMethod enum value.
    for (bool confirmed : { false, true }) {
        CHECK(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_IDENTITY, confirmed));
        CHECK(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_BEACON, confirmed));
        CHECK(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_UNIQUE, confirmed));
        CHECK(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_BPC, confirmed));
        CHECK(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_SCAN, confirmed));

        CHECK(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_PINNED, confirmed) == confirmed);

        CHECK_FALSE(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_ORDER, confirmed));
        CHECK_FALSE(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_PROVISIONAL, confirmed));
        CHECK_FALSE(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_REPLACED, confirmed));
        CHECK_FALSE(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_LEGACY, confirmed));
        CHECK_FALSE(DwmHookRoutingMethodIsAuthoritative(DWM_HOOK_ROUTING_UNKNOWN, confirmed));
        CHECK_FALSE(DwmHookRoutingMethodIsAuthoritative(999u, confirmed));
    }

    // 2. DwmHookSelectiveRefuseByPos:
    const DwmHookSelectivePolicyRow rows[3] = {
        { DWM_HOOK_POLICY_NEEDS_COMPOSITION, false, 0, 0, 0, 0, -3840, 0 },
        { DWM_HOOK_POLICY_NEEDS_COMPOSITION | DWM_HOOK_POLICY_VRR_PASSTHROUGH, false, 0, 0, 0, 0, 0, 0 },
        { 0u, false, 0, 0, 0, 0, 3840, 0 },
    };
    int why = -1;

    // Non-authoritative position MUST fail closed when any display needs composition, even if (left, top)
    // numerically matches an uncalibrated (3840, 0) or VRR_PASSTHROUGH (0, 0) display!
    CHECK(DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/false, 3840, 0, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);
    why = -1;
    CHECK(DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/false, 0, 0, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    // Authoritative position on uncalibrated or VRR_PASSTHROUGH display allows flip while (-3840, 0) stays calibrated!
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/true, 3840, 0, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/true, 0, 0, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);

    // Authoritative position on calibrated display (-3840, 0) refuses flip.
    why = -1;
    CHECK(DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/true, -3840, 0, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_MATCHED);

    // Authoritative position not in table fails closed when any row needs composition, allows when none does.
    why = -1;
    CHECK(DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/true, 9999, 9999, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);

    const DwmHookSelectivePolicyRow uncalOnly[1] = { rows[2] };
    why = -1;
    CHECK_FALSE(DwmHookSelectiveRefuseByPos(uncalOnly, 1, /*posAuthoritative=*/false, 3840, 0, &why));
    CHECK(why == DWM_HOOK_SELECTIVE_UNMATCHED);
}

TEST_CASE("CP3 selective: DwmHookConfigWantsFaldKicker, FaldKickDecide, and SelectRecomposeMonitorRects") {
    // 1. DwmHookConfigWantsFaldKicker (V2 and V1 overloads)
    {
        DwmHookSharedConfigV2 v2 = {};
        CHECK_FALSE(DwmHookConfigWantsFaldKicker(v2));
        CHECK_FALSE(DwmHookConfigWantsFaldKicker(v2.ex.head));

        v2.ex.head.numMonitors = 2;
        CHECK_FALSE(DwmHookConfigWantsFaldKicker(v2));

        // Monitor 0 has FALD active, Monitor 1 has FALD off -> wanted!
        v2.ex.head.faldFlags[0] = DwmHookFaldPack(1, 0, 0);
        CHECK(DwmHookConfigWantsFaldKicker(v2));
        CHECK(DwmHookConfigWantsFaldKicker(v2.ex.head));

        // ONLY FALD monitor has DWM_HOOK_POLICY_VRR_PASSTHROUGH -> V2 suppresses kicker (false!), V1 head still reports true.
        v2.ext.mon[0].policyFlags = DWM_HOOK_POLICY_NEEDS_COMPOSITION | DWM_HOOK_POLICY_VRR_PASSTHROUGH;
        CHECK_FALSE(DwmHookConfigWantsFaldKicker(v2));
        CHECK(DwmHookConfigWantsFaldKicker(v2.ex.head));

        // Second monitor also enables FALD without passthrough -> V2 wants kicker again!
        v2.ex.head.faldFlags[1] = DwmHookFaldPack(1, 0, 0);
        v2.ext.mon[1].policyFlags = DWM_HOOK_POLICY_NEEDS_COMPOSITION;
        CHECK(DwmHookConfigWantsFaldKicker(v2));

        // Both FALD monitors in VRR passthrough -> V2 suppresses kicker again!
        v2.ext.mon[1].policyFlags |= DWM_HOOK_POLICY_VRR_PASSTHROUGH;
        CHECK_FALSE(DwmHookConfigWantsFaldKicker(v2));
    }

    // 2. FaldKickDecide
    {
        // Settling + !contentArrived + !vrrPassthrough -> show (if hidden) and kick!
        const FaldKickDecision showAndKick = FaldKickDecide(/*settling=*/true, /*contentArrived=*/false, /*vrrPassthrough=*/false, /*currentlyShown=*/false);
        CHECK(showAndKick.wantShow);
        CHECK(showAndKick.wantKick);
        CHECK_FALSE(showAndKick.wantHide);

        const FaldKickDecision keepShownAndKick = FaldKickDecide(true, false, false, /*currentlyShown=*/true);
        CHECK_FALSE(keepShownAndKick.wantShow);
        CHECK(keepShownAndKick.wantKick);
        CHECK_FALSE(keepShownAndKick.wantHide);

        // Settling + contentArrived + !vrrPassthrough -> redundant kick skipped, visibility unchanged.
        const FaldKickDecision contentWhileShown = FaldKickDecide(true, /*contentArrived=*/true, false, true);
        CHECK_FALSE(contentWhileShown.wantShow);
        CHECK_FALSE(contentWhileShown.wantKick);
        CHECK_FALSE(contentWhileShown.wantHide);

        const FaldKickDecision contentWhileHidden = FaldKickDecide(true, true, false, false);
        CHECK_FALSE(contentWhileHidden.wantShow);
        CHECK_FALSE(contentWhileHidden.wantKick);
        CHECK_FALSE(contentWhileHidden.wantHide);

        // vrrPassthrough == true -> ALWAYS suppress kick/show, and hide immediately if currentlyShown!
        for (bool settling : { false, true }) {
            for (bool content : { false, true }) {
                const FaldKickDecision vrrShown = FaldKickDecide(settling, content, /*vrrPassthrough=*/true, /*currentlyShown=*/true);
                CHECK(vrrShown.wantHide);
                CHECK_FALSE(vrrShown.wantShow);
                CHECK_FALSE(vrrShown.wantKick);

                const FaldKickDecision vrrHidden = FaldKickDecide(settling, content, /*vrrPassthrough=*/true, /*currentlyShown=*/false);
                CHECK_FALSE(vrrHidden.wantHide);
                CHECK_FALSE(vrrHidden.wantShow);
                CHECK_FALSE(vrrHidden.wantKick);
            }
        }

        // Idle timeout / !settling while currentlyShown == true -> hides cleanly (prevents 15.6 ms tick-edge stuck window).
        for (bool content : { false, true }) {
            const FaldKickDecision idleShown = FaldKickDecide(/*settling=*/false, content, false, /*currentlyShown=*/true);
            CHECK(idleShown.wantHide);
            CHECK_FALSE(idleShown.wantShow);
            CHECK_FALSE(idleShown.wantKick);

            const FaldKickDecision idleHidden = FaldKickDecide(false, content, false, /*currentlyShown=*/false);
            CHECK_FALSE(idleHidden.wantHide);
            CHECK_FALSE(idleHidden.wantShow);
            CHECK_FALSE(idleHidden.wantKick);
        }
    }

    // 3. SelectRecomposeMonitorRects
    {
        const RECT r0 = { 0, 0, 3840, 2160 };
        const RECT r1 = { -3840, 0, 0, 2160 };
        const RECT r2 = { 3840, 0, 5760, 1080 };
        const std::vector<RECT> all = { r0, r1, r2 };

        // Excludes any monitor with vrrBypass[i] == true, keeps non-bypass monitors in order.
        const std::vector<RECT> kept = SelectRecomposeMonitorRects(all, { true, false, false });
        REQUIRE(kept.size() == 2u);
        CHECK(kept[0].left == -3840); CHECK(kept[0].right == 0);
        CHECK(kept[1].left == 3840);  CHECK(kept[1].right == 5760);

        // All bypassed -> empty (recompose window is not shown at all!).
        CHECK(SelectRecomposeMonitorRects(all, { true, true, true }).empty());

        // Empty monitors -> empty.
        CHECK(SelectRecomposeMonitorRects({}, {}).empty());
        CHECK(SelectRecomposeMonitorRects({}, { true }).empty());

        // Shorter vrrBypass vector treats missing entries as not bypassed.
        const std::vector<RECT> tailKept = SelectRecomposeMonitorRects(all, { true });
        REQUIRE(tailKept.size() == 2u);
        CHECK(tailKept[0].left == -3840);
        CHECK(tailKept[1].left == 3840);
    }
}

TEST_CASE("CP3 selective: DwmHookSelectiveIFlipOverlaysEnabled per-monitor OverlaysEnabled policy under OverlayTestMode=5") {
    // Three-display setup matching a calibrated primary (0,0), a VRR-passthrough calibrated display (-3840,0),
    // and an uncalibrated secondary (3840,0).
    DwmHookSelectivePolicyRow rows[3] = {};
    rows[0].policyFlags = DWM_HOOK_POLICY_NEEDS_COMPOSITION;
    rows[0].left = 0;     rows[0].top = 0;
    rows[1].policyFlags = DWM_HOOK_POLICY_NEEDS_COMPOSITION | DWM_HOOK_POLICY_VRR_PASSTHROUGH;
    rows[1].left = -3840; rows[1].top = 0;
    rows[2].policyFlags = 0u;
    rows[2].left = 3840;  rows[2].top = 0;

    // With OverlayTestMode == 5 active, original OverlaysEnabled() returns FALSE on every display.
    // 1. Calibrated display (0,0): must force TRUE to disable 25H2's single-plane full-monitor bypass
    //    (otherwise fullscreen apps like mpv escape into m_overlayPlanes[0] and trigger the OTM debug tint).
    const bool refCal = DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/true, 0, 0);
    CHECK(refCal);
    CHECK(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/true, refCal, /*origRes=*/false));

    // 2. VRR-passthrough display (-3840,0): must pass through origRes (FALSE) so AddPotentialOverlayCandidate
    //    stays on Path 1 (CDirectFlipInfo -> vt[36]) for native Independent Flip / G-SYNC VRR.
    const bool refVrr = DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/true, -3840, 0);
    CHECK_FALSE(refVrr);
    CHECK_FALSE(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/true, refVrr, /*origRes=*/false));

    // 3. Uncalibrated display (3840,0): also passes through origRes (FALSE).
    const bool refUncal = DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/true, 3840, 0);
    CHECK_FALSE(refUncal);
    CHECK_FALSE(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/true, refUncal, /*origRes=*/false));

    // 4. Unknown / non-authoritative routing fails closed to TRUE whenever any display needs composition,
    //    and passes through origRes (FALSE) when no display needs composition.
    const bool refUnknown = DwmHookSelectiveRefuseByPos(rows, 3, /*posAuthoritative=*/false, 3840, 0);
    CHECK(refUnknown);
    CHECK(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/true, refUnknown, /*origRes=*/false));

    const DwmHookSelectivePolicyRow uncalOnly[1] = { rows[2] };
    const bool refUncalOnly = DwmHookSelectiveRefuseByPos(uncalOnly, 1, /*posAuthoritative=*/false, 3840, 0);
    CHECK_FALSE(refUncalOnly);
    CHECK_FALSE(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/true, refUncalOnly, /*origRes=*/false));

    // 5. Safety guard: when OverlayTestMode == 5 is NOT active, NEVER force TRUE (passes through origRes).
    CHECK_FALSE(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/false, /*refuseDirectFlip=*/true, /*origRes=*/false));
    CHECK(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/false, /*refuseDirectFlip=*/true, /*origRes=*/true));
    CHECK_FALSE(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/false, /*refuseDirectFlip=*/false, /*origRes=*/false));
    CHECK(DwmHookSelectiveIFlipOverlaysEnabled(/*overlayTestModePatched=*/false, /*refuseDirectFlip=*/false, /*origRes=*/true));
}
