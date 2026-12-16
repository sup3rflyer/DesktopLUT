// DesktopLUT - dwm_hook_resolution.h
// Shared host <-> DLL symbol resolution manifest (`resolution.dat` staged in luts\ beside monitors.dat)
// and IPA-safe x64 register-preserving thunk emitter for leaf DWM hooks.
//
// Zero external dependencies; compiled by both DesktopLUT.exe (host) and DwmHook.dll.

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define DWM_HOOK_RESOLUTION_FILE_A "resolution.dat"
#define DWM_HOOK_RESOLUTION_FILE_W L"resolution.dat"

enum DwmHookResolutionTier : uint32_t {
    DWM_RES_TIER_NONE = 0,
    DWM_RES_TIER_KNOWN_GUID = 1,     // Verified built-in CodeView GUID table
    DWM_RES_TIER_LOCAL_PDB = 2,      // Host-side cached dbghelp.dll PDB symbol lookup
    DWM_RES_TIER_AOB_STRUCTURAL = 3, // Uniqueness-verified AOB + .rdata vtable signature scan
};

struct DwmHookResolution {
    bool     valid = false;
    bool     hasGuid = false;
    uint8_t  pdbGuid[16] = {};
    uint32_t pdbAge = 0;
    uint32_t sizeOfImage = 0;
    uint32_t tier = DWM_RES_TIER_NONE;

    // Resolved RVAs inside dwmcore.dll (0 = unresolved):
    uint32_t presentRva = 0;
    uint32_t overlaysEnabledRva = 0;
    uint32_t overlayTestModeRva = 0;
    uint32_t disableIndependentFlipRva = 0;
    uint32_t ddisplaySwapChainVtableRva = 0;
    uint32_t ddisplayCheckIFlipRva = 0;
    uint32_t legacySwapChainVtableRva = 0;
    uint32_t legacyCheckIFlipRva = 0;

    // CP4 live BoostSDRLuminance shader eviction (Opus two-phase notifier sweep + Neon unified resource list).
    // All 0 on older manifests or unresolved builds -> DLL fails closed to passive CreatePixelShader mode.
    uint32_t deviceManagerRva = 0;           // dwmcore!g_DeviceManager
    uint32_t cd3dPixelShaderVtableRva = 0;   // dwmcore!CD3DPixelShader::`vftable'
    uint32_t linkedShaderVtableRva = 0;      // dwmcore!CLinkedShader::`vftable'
    uint32_t linkedShaderTableVtableRva = 0; // dwmcore!CDeviceResourceTable<CD3DPixelShader,CLinkedShader>::`vftable'
    uint32_t resMgrVtableRva = 0;            // dwmcore!CD3DResourceManager::`vftable'
    uint32_t resMgrDestroyResourceRva = 0;   // dwmcore!CD3DResourceManager::DestroyResource (optional diagnostic)
    uint32_t swapChainGetDeviceRva = 0;      // COverlaySwapChain::GetDevice (vt[5])

    // Struct byte offsets (0 = unresolved):
    uint32_t offDmCs = 0;                    // g_DeviceManager -> CRITICAL_SECTION (0x10 on 9168)
    uint32_t offDmVec = 0;                   // g_DeviceManager -> device vector begin/end (0x38 on 9168)
    uint32_t offDevD3d11 = 0;                // CD3DDevice -> ID3D11Device* (0x228)
    uint32_t offDevLost = 0;                 // CD3DDevice -> 4-byte HRESULT m_hrLost (0x458)
    uint32_t offDevResMgr = 0;               // CD3DDevice -> embedded CD3DResourceManager (0x460)
    uint32_t offResMgrList = 0;              // CD3DResourceManager -> live LIST_ENTRY head (0x20)
    uint32_t offResMgrDev = 0;               // CD3DResourceManager -> back-pointer to CD3DDevice (0x50)
    uint32_t offResMgrBackptr = 0;           // CD3DResource -> CD3DResourceManager* (0x28)
    uint32_t offResNotifiers = 0;            // CD3DResource -> notifier vector begin/end (0x30)
    uint32_t offResListEntry = 0;            // CD3DResource -> live LIST_ENTRY (0x60)
    uint32_t offResValid = 0;                // CD3DResource -> valid flag byte (0x76)
    uint32_t offResD3dPs = 0;                // CD3DPixelShader -> ID3D11PixelShader* (0x78)
    uint32_t offLinkedBlob = 0;              // CLinkedShader -> ID3DBlob* (0x10)
    uint32_t offTableInLinked = 0;           // CLinkedShader -> embedded CDeviceResourceTable (0x20)
};

inline bool DwmHookResolutionHasCp4LiveEvict(const DwmHookResolution& r)
{
    return r.valid && r.hasGuid &&
           r.deviceManagerRva != 0u &&
           r.cd3dPixelShaderVtableRva != 0u &&
           r.linkedShaderVtableRva != 0u &&
           r.linkedShaderTableVtableRva != 0u &&
           r.resMgrVtableRva != 0u &&
           r.offDmCs != 0u && r.offDmVec != 0u &&
           r.offDevD3d11 != 0u && r.offDevLost != 0u && r.offDevResMgr != 0u &&
           r.offResMgrList != 0u && r.offResMgrDev != 0u &&
           r.offResMgrBackptr != 0u && r.offResNotifiers != 0u &&
           r.offResListEntry != 0u && r.offResValid != 0u && r.offResD3dPs != 0u &&
           r.offLinkedBlob != 0u && r.offTableInLinked != 0u;
}

inline void DwmHookFormatGuidHex(const uint8_t guid[16], char out33[33])
{
    static const char kHex[] = "0123456789ABCDEF";
    for (int i = 0; i < 16; i++) {
        out33[i * 2 + 0] = kHex[(guid[i] >> 4) & 0xF];
        out33[i * 2 + 1] = kHex[guid[i] & 0xF];
    }
    out33[32] = '\0';
}

inline bool DwmHookParseGuidHex(const char* s, uint8_t out[16])
{
    if (!s) return false;
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (int i = 0; i < 16; i++) {
        const int hi = hexVal(s[i * 2 + 0]);
        const int lo = hexVal(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return s[32] == '\0' || s[32] == ' ' || s[32] == '\t' || s[32] == '\r' || s[32] == '\n';
}

// Serialize `r` into a compact plain-text `resolution.dat` buffer. Returns bytes written (excluding NUL), 0 on error.
inline size_t DwmHookSerializeResolution(const DwmHookResolution& r, char* outBuf, size_t cap)
{
    if (!outBuf || cap < 256 || !r.valid || !r.hasGuid) return 0;
    char guidHex[33];
    DwmHookFormatGuidHex(r.pdbGuid, guidHex);
    int n = snprintf(outBuf, cap,
        "v1\n"
        "guid %s %u %X %u\n"
        "sym present %X\n"
        "sym overlays_enabled %X\n"
        "sym overlay_test_mode %X\n"
        "sym disable_iflip %X\n"
        "sym ddisplay_vt %X\n"
        "sym ddisplay_check_iflip %X\n"
        "sym legacy_vt %X\n"
        "sym legacy_check_iflip %X\n",
        guidHex, r.pdbAge, r.sizeOfImage, r.tier,
        r.presentRva, r.overlaysEnabledRva, r.overlayTestModeRva, r.disableIndependentFlipRva,
        r.ddisplaySwapChainVtableRva, r.ddisplayCheckIFlipRva,
        r.legacySwapChainVtableRva, r.legacyCheckIFlipRva);
    if (n <= 0 || (size_t)n >= cap) return 0;
    size_t pos = (size_t)n;
    auto appendHex = [&](const char* kind, const char* key, uint32_t val) -> bool {
        if (val == 0u) return true;
        int w = snprintf(outBuf + pos, cap - pos, "%s %s %X\n", kind, key, val);
        if (w <= 0 || (size_t)w >= cap - pos) return false;
        pos += (size_t)w;
        return true;
    };
    if (!appendHex("sym", "device_manager", r.deviceManagerRva) ||
        !appendHex("sym", "cd3d_ps_vt", r.cd3dPixelShaderVtableRva) ||
        !appendHex("sym", "linked_shader_vt", r.linkedShaderVtableRva) ||
        !appendHex("sym", "linked_table_vt", r.linkedShaderTableVtableRva) ||
        !appendHex("sym", "resmgr_vt", r.resMgrVtableRva) ||
        !appendHex("sym", "resmgr_destroy", r.resMgrDestroyResourceRva) ||
        !appendHex("sym", "sc_get_device", r.swapChainGetDeviceRva) ||
        !appendHex("off", "dm_cs", r.offDmCs) ||
        !appendHex("off", "dm_vec", r.offDmVec) ||
        !appendHex("off", "dev_d3d11", r.offDevD3d11) ||
        !appendHex("off", "dev_lost", r.offDevLost) ||
        !appendHex("off", "dev_resmgr", r.offDevResMgr) ||
        !appendHex("off", "resmgr_list", r.offResMgrList) ||
        !appendHex("off", "resmgr_dev", r.offResMgrDev) ||
        !appendHex("off", "res_mgr", r.offResMgrBackptr) ||
        !appendHex("off", "res_notifiers", r.offResNotifiers) ||
        !appendHex("off", "res_list", r.offResListEntry) ||
        !appendHex("off", "res_valid", r.offResValid) ||
        !appendHex("off", "res_ps", r.offResD3dPs) ||
        !appendHex("off", "linked_blob", r.offLinkedBlob) ||
        !appendHex("off", "table_in_linked", r.offTableInLinked)) {
        return 0;
    }
    return pos;
}

// Parse `resolution.dat` text into `out`. Fails closed (returns false) on malformed or missing GUID header.
inline bool DwmHookParseResolutionText(const char* text, DwmHookResolution& out)
{
    out = DwmHookResolution{};
    if (!text) return false;
    const char* p = text;
    bool sawV1 = false;
    while (*p) {
        const char* nl = p;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char line[160] = {};
        size_t len = (size_t)(nl - p);
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        p = nl;
        while (*p == '\r' || *p == '\n') p++;

        if (len == 0 || line[0] == '#') continue;
        if (strcmp(line, "v1") == 0) { sawV1 = true; continue; }
        if (strncmp(line, "guid ", 5) == 0) {
            char ghex[40] = {};
            unsigned age = 0, sz = 0, tier = 0;
            if (sscanf_s(line + 5, "%39s %u %X %u", ghex, (unsigned)sizeof(ghex), &age, &sz, &tier) == 4 &&
                strlen(ghex) == 32 &&
                DwmHookParseGuidHex(ghex, out.pdbGuid) && sz >= 0x10000u) {
                out.hasGuid = true;
                out.pdbAge = age;
                out.sizeOfImage = sz;
                out.tier = tier;
            }
            continue;
        }
        if (strncmp(line, "sym ", 4) == 0) {
            char name[48] = {};
            unsigned rva = 0;
            if (sscanf_s(line + 4, "%47s %X", name, (unsigned)sizeof(name), &rva) == 2) {
                if (strcmp(name, "present") == 0) out.presentRva = rva;
                else if (strcmp(name, "overlays_enabled") == 0) out.overlaysEnabledRva = rva;
                else if (strcmp(name, "overlay_test_mode") == 0) out.overlayTestModeRva = rva;
                else if (strcmp(name, "disable_iflip") == 0) out.disableIndependentFlipRva = rva;
                else if (strcmp(name, "ddisplay_vt") == 0) out.ddisplaySwapChainVtableRva = rva;
                else if (strcmp(name, "ddisplay_check_iflip") == 0) out.ddisplayCheckIFlipRva = rva;
                else if (strcmp(name, "legacy_vt") == 0) out.legacySwapChainVtableRva = rva;
                else if (strcmp(name, "legacy_check_iflip") == 0) out.legacyCheckIFlipRva = rva;
                else if (strcmp(name, "device_manager") == 0) out.deviceManagerRva = rva;
                else if (strcmp(name, "cd3d_ps_vt") == 0) out.cd3dPixelShaderVtableRva = rva;
                else if (strcmp(name, "linked_shader_vt") == 0) out.linkedShaderVtableRva = rva;
                else if (strcmp(name, "linked_table_vt") == 0) out.linkedShaderTableVtableRva = rva;
                else if (strcmp(name, "resmgr_vt") == 0) out.resMgrVtableRva = rva;
                else if (strcmp(name, "resmgr_destroy") == 0) out.resMgrDestroyResourceRva = rva;
                else if (strcmp(name, "sc_get_device") == 0) out.swapChainGetDeviceRva = rva;
            }
            continue;
        }
        if (strncmp(line, "off ", 4) == 0) {
            char name[48] = {};
            unsigned val = 0;
            if (sscanf_s(line + 4, "%47s %X", name, (unsigned)sizeof(name), &val) == 2 && val < 0x10000u) {
                if (strcmp(name, "dm_cs") == 0) out.offDmCs = val;
                else if (strcmp(name, "dm_vec") == 0) out.offDmVec = val;
                else if (strcmp(name, "dev_d3d11") == 0) out.offDevD3d11 = val;
                else if (strcmp(name, "dev_lost") == 0) out.offDevLost = val;
                else if (strcmp(name, "dev_resmgr") == 0) out.offDevResMgr = val;
                else if (strcmp(name, "resmgr_list") == 0) out.offResMgrList = val;
                else if (strcmp(name, "resmgr_dev") == 0) out.offResMgrDev = val;
                else if (strcmp(name, "res_mgr") == 0) out.offResMgrBackptr = val;
                else if (strcmp(name, "res_notifiers") == 0) out.offResNotifiers = val;
                else if (strcmp(name, "res_list") == 0) out.offResListEntry = val;
                else if (strcmp(name, "res_valid") == 0) out.offResValid = val;
                else if (strcmp(name, "res_ps") == 0) out.offResD3dPs = val;
                else if (strcmp(name, "linked_blob") == 0) out.offLinkedBlob = val;
                else if (strcmp(name, "table_in_linked") == 0) out.offTableInLinked = val;
            }
        }
    }
    out.valid = sawV1 && out.hasGuid;
    return out.valid;
}

// Read RSDS CodeView PDB GUID + Age + SizeOfImage from an already-loaded PE32+ module in memory.
// Overflow-safe bounds checks against `mappedSize` (caller inside dwm.exe should also wrap in SEH).
inline bool DwmHookReadLoadedModuleIdentity(const unsigned char* base, size_t mappedSize,
                                            size_t* outSizeOfImage, uint8_t outGuid[16], uint32_t* outAge)
{
    if (!base || mappedSize < 0x1000u || !outSizeOfImage || !outGuid || !outAge) return false;
    if (base[0] != 'M' || base[1] != 'Z') return false;
    uint32_t lfanew = 0;
    memcpy(&lfanew, base + 0x3C, 4);
    if (lfanew < 0x40u || lfanew > 0x1000u || (size_t)lfanew + 24u + 168u > mappedSize) return false;
    const unsigned char* nt = base + lfanew;
    if (nt[0] != 'P' || nt[1] != 'E' || nt[2] != 0 || nt[3] != 0) return false;
    uint16_t optSz = 0;
    memcpy(&optSz, nt + 20, 2);
    if (optSz < 168u || (size_t)lfanew + 24u + (size_t)optSz > mappedSize) return false;
    uint16_t magic = 0;
    memcpy(&magic, nt + 24, 2);
    if (magic != 0x20Bu) return false;   // PE32+ (x64)
    uint32_t sizeOfImage = 0;
    memcpy(&sizeOfImage, nt + 24 + 56, 4);
    if (sizeOfImage < 0x10000u || sizeOfImage > 0x40000000u || (size_t)sizeOfImage > mappedSize) return false;

    uint32_t numDirs = 0;
    memcpy(&numDirs, nt + 24 + 108, 4);
    if (numDirs <= 6u) return false;
    uint32_t dbgRva = 0, dbgSz = 0;
    memcpy(&dbgRva, nt + 24 + 112 + 6 * 8, 4);
    memcpy(&dbgSz,  nt + 24 + 112 + 6 * 8 + 4, 4);
    if (dbgRva == 0u || dbgSz < 28u || dbgRva > sizeOfImage || dbgSz > sizeOfImage - dbgRva) return false;

    const uint32_t count = dbgSz / 28u;
    for (uint32_t i = 0; i < count; i++) {
        const unsigned char* dir = base + dbgRva + (size_t)i * 28u;
        uint32_t type = 0, szData = 0, addrRva = 0;
        memcpy(&type,    dir + 12, 4);
        memcpy(&szData,  dir + 16, 4);
        memcpy(&addrRva, dir + 20, 4);
        if (type == 2u && szData >= 24u && addrRva != 0u &&
            addrRva <= sizeOfImage && 24u <= sizeOfImage - addrRva) {
            const unsigned char* cv = base + addrRva;
            if (cv[0] == 'R' && cv[1] == 'S' && cv[2] == 'D' && cv[3] == 'S') {
                *outSizeOfImage = sizeOfImage;
                memcpy(outGuid, cv + 4, 16);
                memcpy(outAge, cv + 20, 4);
                return true;
            }
        }
    }
    return false;
}

#if defined(_M_X64)
// Emit an IPA-safe x64 thunk that preserves EVERY Win64 volatile register (RCX, RDX, R8..R11, XMM0..XMM5)
// plus RBP and forces 16-byte stack alignment before calling `bool __fastcall helperFn(void* rcx)`.
// Only RAX (zero-extended boolean return value in AL) and EFLAGS change — required for hooking PGO/LTCG
// leaf functions such as COverlayContext::OverlaysEnabled whose callers reuse DL, R8, and RCX across the call.
// Returns bytes written (115 bytes), or 0 if `cap < 128` or `!helperFn`.
inline size_t EmitRegisterPreservingBoolThunk(uint8_t* buf, size_t cap, const void* helperFn)
{
    if (!buf || cap < 128 || !helperFn) return 0;
    size_t o = 0;
    auto put = [&](const void* src, size_t n) { memcpy(buf + o, src, n); o += n; };

    static const uint8_t kPrologue[] = {
        0x51,                               // push rcx
        0x52,                               // push rdx
        0x41, 0x50,                         // push r8
        0x41, 0x51,                         // push r9
        0x41, 0x52,                         // push r10
        0x41, 0x53,                         // push r11
        0x55,                               // push rbp
        0x48, 0x89, 0xE5,                   // mov rbp, rsp
        0x48, 0x83, 0xE4, 0xF0,             // and rsp, -16         (16-byte aligned!)
        0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, // sub rsp, 0x80 (0x20 shadow + 6x16B XMM)
        0x0F, 0x29, 0x44, 0x24, 0x20,       // movaps [rsp+0x20], xmm0
        0x0F, 0x29, 0x4C, 0x24, 0x30,       // movaps [rsp+0x30], xmm1
        0x0F, 0x29, 0x54, 0x24, 0x40,       // movaps [rsp+0x40], xmm2
        0x0F, 0x29, 0x5C, 0x24, 0x50,       // movaps [rsp+0x50], xmm3
        0x0F, 0x29, 0x64, 0x24, 0x60,       // movaps [rsp+0x60], xmm4
        0x0F, 0x29, 0x6C, 0x24, 0x70,       // movaps [rsp+0x70], xmm5
        0x48, 0xB8                          // movabs rax, <imm64>
    };
    const uint64_t fnAddr = (uint64_t)(uintptr_t)helperFn;
    static const uint8_t kEpilogue[] = {
        0xFF, 0xD0,                         // call rax             (rcx still holds original arg0!)
        0x0F, 0xB6, 0xC0,                   // movzx eax, al
        0x0F, 0x28, 0x44, 0x24, 0x20,       // movaps xmm0, [rsp+0x20]
        0x0F, 0x28, 0x4C, 0x24, 0x30,       // movaps xmm1, [rsp+0x30]
        0x0F, 0x28, 0x54, 0x24, 0x40,       // movaps xmm2, [rsp+0x40]
        0x0F, 0x28, 0x5C, 0x24, 0x50,       // movaps xmm3, [rsp+0x50]
        0x0F, 0x28, 0x64, 0x24, 0x60,       // movaps xmm4, [rsp+0x60]
        0x0F, 0x28, 0x6C, 0x24, 0x70,       // movaps xmm5, [rsp+0x70]
        0x48, 0x8D, 0x65, 0x00,             // lea rsp, [rbp+0]     (canonical Win64 epilogue)
        0x5D,                               // pop rbp
        0x41, 0x5B,                         // pop r11
        0x41, 0x5A,                         // pop r10
        0x41, 0x59,                         // pop r9
        0x41, 0x58,                         // pop r8
        0x5A,                               // pop rdx
        0x59,                               // pop rcx
        0xC3                                // ret
    };
    put(kPrologue, sizeof(kPrologue));
    put(&fnAddr, sizeof(fnAddr));
    put(kEpilogue, sizeof(kEpilogue));
    return o;
}

// Write matching x64 UNWIND_INFO + RUNTIME_FUNCTION into the same executable page (`page`, >= 512 bytes)
// for a thunk emitted at `page + 0` of length `thunkLen`, so Windows SEH/stack unwinding works cleanly
// across the dynamic thunk. Pass the returned `RUNTIME_FUNCTION*` to `RtlAddFunctionTable(..., 1, (DWORD64)page)`
// and `RtlDeleteFunctionTable(...)` before `VirtualFree`.
inline void* DwmHookWriteBoolThunkUnwindTable(uint8_t* page, size_t pageCap, size_t thunkLen)
{
    if (!page || pageCap < 512 || thunkLen == 0 || thunkLen > 240) return nullptr;
    // UNWIND_INFO at +0x100 (4-byte aligned): matches kPrologue offsets 0..14 (7 pushes + mov rbp, rsp).
    static const uint8_t kUnwindInfo[20] = {
        0x01,       // Version=1, Flags=0
        14,         // SizeOfProlog (bytes 0..14: push rcx..rbp + mov rbp, rsp)
        8,          // CountOfCodes
        0x05,       // FrameRegister=5 (RBP), FrameOffset=0
        14, 0x03,   // offset 14: UWOP_SET_FPREG (3)
        11, 0x50,   // offset 11: UWOP_PUSH_NONVOL (0), reg 5 (RBP)
        10, 0xB0,   // offset 10: UWOP_PUSH_NONVOL (0), reg 11 (R11)
        8,  0xA0,   // offset 8:  UWOP_PUSH_NONVOL (0), reg 10 (R10)
        6,  0x90,   // offset 6:  UWOP_PUSH_NONVOL (0), reg 9 (R9)
        4,  0x80,   // offset 4:  UWOP_PUSH_NONVOL (0), reg 8 (R8)
        2,  0x20,   // offset 2:  UWOP_PUSH_NONVOL (0), reg 2 (RDX)
        1,  0x10    // offset 1:  UWOP_PUSH_NONVOL (0), reg 1 (RCX)
    };
    memcpy(page + 0x100, kUnwindInfo, sizeof(kUnwindInfo));
    // RUNTIME_FUNCTION { DWORD BeginAddress, EndAddress, UnwindData } at +0x120.
    uint32_t rtFn[3] = { 0u, (uint32_t)thunkLen, 0x100u };
    memcpy(page + 0x120, rtFn, sizeof(rtFn));
    return page + 0x120;
}
#endif
