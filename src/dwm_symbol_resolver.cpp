// DesktopLUT - dwm_symbol_resolver.cpp
// Host-side 3-tier self-healing symbol resolver for dwmcore.dll (Tier 1 GUID table -> Tier 2 local PDB -> Tier 3 AOB/vtable).

#include "dwm_symbol_resolver.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

// Verified built-in dwmcore.dll builds (disassembled & audited offline against Windows binaries).
struct KnownDwmcoreBuild {
    uint8_t  guid[16];
    uint32_t age;
    uint32_t sizeOfImage;
    uint32_t presentRva;
    uint32_t overlaysEnabledRva;
    uint32_t overlayTestModeRva;
    uint32_t disableIndependentFlipRva;
    uint32_t ddisplaySwapChainVtableRva;
    uint32_t ddisplayCheckIFlipRva;
    uint32_t legacySwapChainVtableRva;
    uint32_t legacyCheckIFlipRva;
    // CP4 live BoostSDRLuminance shader eviction RVAs + struct offsets
    uint32_t deviceManagerRva;
    uint32_t cd3dPixelShaderVtableRva;
    uint32_t linkedShaderVtableRva;
    uint32_t linkedShaderTableVtableRva;
    uint32_t resMgrVtableRva;
    uint32_t resMgrDestroyResourceRva;
    uint32_t swapChainGetDeviceRva;
    uint32_t offDmCs;
    uint32_t offDmVec;
    uint32_t offDevD3d11;
    uint32_t offDevLost;
    uint32_t offDevResMgr;
    uint32_t offResMgrList;
    uint32_t offResMgrDev;
    uint32_t offResMgrBackptr;
    uint32_t offResNotifiers;
    uint32_t offResListEntry;
    uint32_t offResValid;
    uint32_t offResD3dPs;
    uint32_t offLinkedBlob;
    uint32_t offTableInLinked;
};

// Windows 11 25H2 10.0.26100.9168 (RSDS GUID 245D8635-5256-8E69-CD9C-8C4FD23F23D8, age 1, SizeOfImage 0x42F000).
// Every RVA and struct offset directly verified against C:\Windows\System32\dwmcore.dll.
const KnownDwmcoreBuild kKnownBuilds[] = {
    {
        { 0x35, 0x86, 0x5D, 0x24, 0x56, 0x52, 0x69, 0x8E, 0xCD, 0x9C, 0x8C, 0x4F, 0xD2, 0x3F, 0x23, 0xD8 },
        1u,
        0x0042F000u,
        0x22F610u,   // COverlayContext::Present
        0x1CDF68u,   // COverlayContext::OverlaysEnabled
        0x3FB498u,   // CCommonRegistryData::m_dwOverlayTestMode
        0x000000u,   // filled/cross-checked by AOB by-name derivation below
        0x3097C0u,   // CDDisplaySwapChain::`vftable'
        0x1C40A0u,   // CDDisplaySwapChain::CheckIndependentFlipSupport (vt[36], COMDAT `mov al,1; ret`)
        0x30A810u,   // CLegacySwapChain::`vftable'
        0x2C8DE0u,   // CLegacySwapChain::CheckIndependentFlipSupport (vt[36])
        // CP4 live BoostSDRLuminance eviction (10.0.26100.9168)
        0x3FAD20u,   // dwmcore!g_DeviceManager
        0x2F9590u,   // dwmcore!CD3DPixelShader::`vftable'
        0x2FC7B8u,   // dwmcore!CLinkedShader::`vftable'
        0x2FEBF0u,   // dwmcore!CDeviceResourceTable<CD3DPixelShader,CLinkedShader>::`vftable'
        0x3024B8u,   // dwmcore!CD3DResourceManager::`vftable'
        0x1C4480u,   // dwmcore!CD3DResourceManager::DestroyResource
        0x1DCDE0u,   // COverlaySwapChain::GetDevice (vt[5])
        0x10u,       // offDmCs
        0x38u,       // offDmVec
        0x228u,      // offDevD3d11
        0x458u,      // offDevLost
        0x460u,      // offDevResMgr
        0x20u,       // offResMgrList
        0x50u,       // offResMgrDev
        0x28u,       // offResMgrBackptr
        0x30u,       // offResNotifiers
        0x60u,       // offResListEntry
        0x76u,       // offResValid
        0x78u,       // offResD3dPs
        0x10u,       // offLinkedBlob
        0x20u,       // offTableInLinked
    },
};

void ClearCp4Fields(DwmHookResolution& r) {
    r.deviceManagerRva = 0u;
    r.cd3dPixelShaderVtableRva = 0u;
    r.linkedShaderVtableRva = 0u;
    r.linkedShaderTableVtableRva = 0u;
    r.resMgrVtableRva = 0u;
    r.resMgrDestroyResourceRva = 0u;
    r.swapChainGetDeviceRva = 0u;
    r.offDmCs = 0u;
    r.offDmVec = 0u;
    r.offDevD3d11 = 0u;
    r.offDevLost = 0u;
    r.offDevResMgr = 0u;
    r.offResMgrList = 0u;
    r.offResMgrDev = 0u;
    r.offResMgrBackptr = 0u;
    r.offResNotifiers = 0u;
    r.offResListEntry = 0u;
    r.offResValid = 0u;
    r.offResD3dPs = 0u;
    r.offLinkedBlob = 0u;
    r.offTableInLinked = 0u;
}

bool IsValidCodeRva(const DwmcoreImage& img, uint32_t rva, size_t needBytes) {
    return rva >= 0x1000u && (size_t)rva + needBytes <= img.bytes.size();
}

template <typename T>
bool ReadImgVal(const DwmcoreImage& img, size_t rva, T& out) {
    if (rva > img.bytes.size() || img.bytes.size() - rva < sizeof(T)) return false;
    std::memcpy(&out, img.bytes.data() + rva, sizeof(T));
    return true;
}

struct PeSectionRanges {
    size_t textStart = 0, textEnd = 0;
    size_t rdataStart = 0, rdataEnd = 0;
    size_t dataStart = 0, dataEnd = 0;
    uint32_t pdataRva = 0, pdataSize = 0;
    uint32_t importRva = 0, importSize = 0;
    bool ok = false;
};

PeSectionRanges ParsePeRanges(const DwmcoreImage& img) {
    PeSectionRanges r;
    if (!img.valid || img.bytes.size() < 0x1000u) return r;
    uint32_t lfanew = 0;
    if (!ReadImgVal(img, 0x3C, lfanew) || lfanew < 0x40u || (size_t)lfanew + 24u + sizeof(IMAGE_OPTIONAL_HEADER64) > img.bytes.size())
        return r;
    uint32_t sig = 0;
    uint16_t numSec = 0, optSz = 0;
    if (!ReadImgVal(img, lfanew, sig) || sig != IMAGE_NT_SIGNATURE) return r;
    if (!ReadImgVal(img, lfanew + 6u, numSec) || !ReadImgVal(img, lfanew + 20u, optSz)) return r;
    if (optSz < sizeof(IMAGE_OPTIONAL_HEADER64)) return r;

    IMAGE_OPTIONAL_HEADER64 oh = {};
    if (!ReadImgVal(img, (size_t)lfanew + 24u, oh) || oh.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return r;
    if (oh.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        r.pdataRva = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress;
        r.pdataSize = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size;
    }
    if (oh.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_IMPORT) {
        r.importRva = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
        r.importSize = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size;
    }

    const size_t secTable = (size_t)lfanew + 24u + optSz;
    for (uint16_t s = 0; s < numSec; s++) {
        const size_t so = secTable + (size_t)s * 40u;
        if (so + 40u > img.bytes.size()) break;
        const char* sname = reinterpret_cast<const char*>(img.bytes.data() + so);
        uint32_t vsz = 0, vrva = 0, chars = 0;
        ReadImgVal(img, so + 8u, vsz);
        ReadImgVal(img, so + 12u, vrva);
        ReadImgVal(img, so + 36u, chars);
        if (vrva == 0 || vsz == 0 || vrva >= img.bytes.size()) continue;
        const size_t end = (std::min)((size_t)vrva + vsz, img.bytes.size());
        if (r.textEnd == 0 && std::strncmp(sname, ".text", 5) == 0) {
            r.textStart = vrva; r.textEnd = end;
        } else if (r.rdataEnd == 0 &&
                   (std::strncmp(sname, ".rdata", 6) == 0 ||
                    ((chars & 0x40000040u) == 0x40000040u && (chars & 0xA0000000u) == 0u))) {
            r.rdataStart = vrva; r.rdataEnd = end;
        } else if (r.dataEnd == 0 &&
                   (std::strncmp(sname, ".data", 5) == 0 ||
                    ((chars & 0xC0000040u) == 0xC0000040u && (chars & 0x20000000u) == 0u))) {
            r.dataStart = vrva; r.dataEnd = end;
        }
    }
    r.ok = (r.textEnd > r.textStart && r.rdataEnd > r.rdataStart);
    return r;
}

bool FindEnclosingFunctionPdata(const DwmcoreImage& img, const PeSectionRanges& pe,
                                uint32_t rva, uint32_t& outBegin, uint32_t& outEnd) {
    outBegin = outEnd = 0;
    if (pe.pdataRva == 0 || pe.pdataSize < 12u) return false;
    if ((size_t)pe.pdataRva + pe.pdataSize > img.bytes.size()) return false;
    const size_t count = pe.pdataSize / 12u;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        uint32_t b = 0;
        ReadImgVal(img, (size_t)pe.pdataRva + mid * 12u, b);
        if (b <= rva) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == 0) return false;
    uint32_t b = 0, e = 0;
    ReadImgVal(img, (size_t)pe.pdataRva + (lo - 1u) * 12u + 0u, b);
    ReadImgVal(img, (size_t)pe.pdataRva + (lo - 1u) * 12u + 4u, e);
    if (b <= rva && rva < e && e <= img.bytes.size()) {
        outBegin = b;
        outEnd = e;
        return true;
    }
    return false;
}

bool ReadVtableSlotRvaInRange(const DwmcoreImage& img, uint32_t vtRva, int slot,
                              size_t codeStart, size_t codeEnd, size_t needBytes, uint32_t& outRva) {
    outRva = 0;
    if (img.imageBase == 0 || slot < 0) return false;
    uint64_t va = 0;
    if (!ReadImgVal(img, (size_t)vtRva + (size_t)slot * 8u, va)) return false;
    if (va <= img.imageBase) return false;
    const uint64_t diff = va - img.imageBase;
    if (diff < codeStart || diff + needBytes > codeEnd) return false;
    outRva = static_cast<uint32_t>(diff);
    return true;
}

bool FindImportIatRva(const DwmcoreImage& img, const PeSectionRanges& pe, const char* funcName, uint32_t& outIatRva) {
    outIatRva = 0;
    if (!funcName || pe.importRva == 0 || pe.importSize < 20u) return false;
    const size_t nLen = std::strlen(funcName);
    if (nLen == 0) return false;
    for (size_t off = pe.importRva; off + 20u <= img.bytes.size(); off += 20u) {
        uint32_t ilt = 0, nameRva = 0, iat = 0;
        ReadImgVal(img, off + 0u, ilt);
        ReadImgVal(img, off + 12u, nameRva);
        ReadImgVal(img, off + 16u, iat);
        if (nameRva == 0 && iat == 0) break;
        const uint32_t lookup = ilt ? ilt : iat;
        if (lookup == 0 || iat == 0) continue;
        for (size_t k = 0; k < 4096u; k++) {
            uint64_t entry = 0;
            if (!ReadImgVal(img, (size_t)lookup + k * 8u, entry) || entry == 0) break;
            if ((entry >> 63) != 0) continue;  // ordinal import
            const size_t hintNameRva = static_cast<size_t>(entry & 0x7FFFFFFFull);
            if (hintNameRva + 2u + nLen + 1u > img.bytes.size()) continue;
            if (std::memcmp(img.bytes.data() + hintNameRva + 2u, funcName, nLen + 1u) == 0) {
                outIatRva = static_cast<uint32_t>((size_t)iat + k * 8u);
                return true;
            }
        }
    }
    return false;
}

// Check if bytes[rva..rva+24) looks like AddRef (contains `lock xadd [rcx+disp], reg` = F0 0F C1)
// or is a single E9 tail jump to one.
bool LooksLikeRefCountOp(const DwmcoreImage& img, const PeSectionRanges& pe, uint32_t rva, bool allowTailJmp) {
    if (rva < pe.textStart || (size_t)rva + 16u > pe.textEnd) return false;
    const unsigned char* b = img.bytes.data();
    uint32_t target = rva;
    if (allowTailJmp && b[rva] == 0xE9) {
        int32_t rel = 0;
        ReadImgVal(img, (size_t)rva + 1u, rel);
        const int64_t dst = (int64_t)rva + 5 + rel;
        if (dst < (int64_t)pe.textStart || (size_t)dst + 24u > pe.textEnd) return false;
        target = static_cast<uint32_t>(dst);
    }
    const size_t lim = (std::min)((size_t)target + 32u, pe.textEnd);
    for (size_t p = target; p + 3u <= lim; p++) {
        if (b[p] == 0xF0 && b[p + 1] == 0x0F && b[p + 2] == 0xC1) return true;
    }
    return false;
}

// Validate CD3DPixelShader::`vftable':
//   vt[1] AddRef, vt[2] Release,
//   vt[3] IsValid:   `8A 41 <offResValid> F6 D8 1B C0 F7 D0 25 8D 00 98 88 C3`
//   vt[5] GetDevice: `48 8B 41 <offResMgrBackptr> 48 8B 40 <offResMgrDev> C3`
bool ValidateCd3dPixelShaderVtable(const DwmcoreImage& img, const PeSectionRanges& pe, uint32_t vtRva,
                                   uint32_t& outOffResValid, uint32_t& outOffResMgrBackptr, uint32_t& outOffResMgrDev) {
    outOffResValid = outOffResMgrBackptr = outOffResMgrDev = 0;
    if (vtRva < pe.rdataStart || (size_t)vtRva + 8u * 8u > pe.rdataEnd) return false;
    uint32_t r1 = 0, r2 = 0, r3 = 0, r5 = 0;
    if (!ReadVtableSlotRvaInRange(img, vtRva, 1, pe.textStart, pe.textEnd, 16u, r1) ||
        !ReadVtableSlotRvaInRange(img, vtRva, 2, pe.textStart, pe.textEnd, 5u,  r2) ||
        !ReadVtableSlotRvaInRange(img, vtRva, 3, pe.textStart, pe.textEnd, 15u, r3) ||
        !ReadVtableSlotRvaInRange(img, vtRva, 5, pe.textStart, pe.textEnd, 9u,  r5)) {
        return false;
    }
    if (!LooksLikeRefCountOp(img, pe, r1, true) || !LooksLikeRefCountOp(img, pe, r2, true))
        return false;

    const unsigned char* fn3 = img.bytes.data() + r3;
    if (!(fn3[0] == 0x8A && fn3[1] == 0x41 &&
          fn3[3] == 0xF6 && fn3[4] == 0xD8 &&
          fn3[5] == 0x1B && fn3[6] == 0xC0 &&
          fn3[7] == 0xF7 && fn3[8] == 0xD0 &&
          fn3[9] == 0x25 && fn3[10] == 0x8D && fn3[11] == 0x00 && fn3[12] == 0x98 && fn3[13] == 0x88 &&
          fn3[14] == 0xC3)) {
        return false;
    }
    const unsigned char* fn5 = img.bytes.data() + r5;
    if (!(fn5[0] == 0x48 && fn5[1] == 0x8B && fn5[2] == 0x41 &&
          fn5[4] == 0x48 && fn5[5] == 0x8B && fn5[6] == 0x40 &&
          fn5[8] == 0xC3)) {
        return false;
    }
    outOffResValid = fn3[2];
    outOffResMgrBackptr = fn5[3];
    outOffResMgrDev = fn5[7];
    return outOffResValid != 0u && outOffResMgrBackptr != 0u && outOffResMgrDev != 0u;
}

// Extract offsets + RegisterResource target from CD3DPixelShader::Initialize.
bool ExtractFromPixelShaderInitialize(const DwmcoreImage& img, const PeSectionRanges& pe, uint32_t initRva,
                                      uint32_t& outOffResMgrBackptr, uint32_t& outOffResValid,
                                      uint32_t& outOffResD3dPs, uint32_t& outRegFnRva) {
    outOffResMgrBackptr = outOffResValid = outOffResD3dPs = outRegFnRva = 0;
    if (initRva < pe.textStart || (size_t)initRva + 0x40u > pe.textEnd) return false;
    uint32_t fnBegin = initRva, fnEnd = static_cast<uint32_t>((std::min)((size_t)initRva + 0x80u, pe.textEnd));
    if (FindEnclosingFunctionPdata(img, pe, initRva, fnBegin, fnEnd)) {
        if (fnBegin > initRva) fnBegin = initRva;
    }
    const unsigned char* b = img.bytes.data();
    uint32_t offMgr = 0, offValid = 0, offPs = 0, regCall = 0;
    for (size_t p = initRva; p + 5u <= fnEnd; p++) {
        // mov [rcx + disp8], rdx  (48 89 51 xx)
        if (offMgr == 0 && b[p] == 0x48 && b[p + 1] == 0x89 && b[p + 2] == 0x51 && b[p + 3] != 0) {
            offMgr = b[p + 3];
        }
        // mov byte ptr [rcx + disp8], 1  (C6 41 xx 01)
        if (offValid == 0 && b[p] == 0xC6 && b[p + 1] == 0x41 && b[p + 2] != 0 && b[p + 3] == 0x01) {
            offValid = b[p + 2];
        }
        // call RegisterResource (E8 rel32), followed within 16 bytes by `mov [rbx + disp8], rdi` (48 89 7B xx)
        if (regCall == 0 && offMgr != 0 && offValid != 0 && b[p] == 0xE8) {
            int32_t rel = 0;
            ReadImgVal(img, p + 1u, rel);
            const int64_t tgt = (int64_t)p + 5 + rel;
            if (tgt >= (int64_t)pe.textStart && (size_t)tgt + 0x30u <= pe.textEnd) {
                const size_t lim = (std::min)(p + 20u, (size_t)fnEnd);
                for (size_t q = p + 5u; q + 4u <= lim; q++) {
                    if (b[q] == 0x48 && b[q + 1] == 0x89 && b[q + 2] == 0x7B && b[q + 3] > offValid) {
                        regCall = static_cast<uint32_t>(tgt);
                        offPs = b[q + 3];
                        break;
                    }
                }
            }
        }
    }
    if (offMgr == 0 || offValid == 0 || offPs == 0 || regCall == 0) return false;
    outOffResMgrBackptr = offMgr;
    outOffResValid = offValid;
    outOffResD3dPs = offPs;
    outRegFnRva = regCall;
    return true;
}

// Extract offResMgrList + offResListEntry from CD3DResourceManager::RegisterResource:
//   `48 8D 41 <offResMgrList>` (`lea rax, [rcx+disp8]`)
//   `48 83 C2 <offResListEntry>` (`add rdx, disp8`)
//   followed closely by `48 39 01` (`cmp [rcx], rax`)
bool ExtractFromRegisterResource(const DwmcoreImage& img, const PeSectionRanges& pe, uint32_t regRva,
                                 uint32_t& outOffResMgrList, uint32_t& outOffResListEntry) {
    outOffResMgrList = outOffResListEntry = 0;
    if (regRva < pe.textStart || (size_t)regRva + 0x28u > pe.textEnd) return false;
    uint32_t fnBegin = regRva, fnEnd = static_cast<uint32_t>((std::min)((size_t)regRva + 0x60u, pe.textEnd));
    FindEnclosingFunctionPdata(img, pe, regRva, fnBegin, fnEnd);
    const size_t scanEnd = (std::min)((size_t)fnEnd, (size_t)regRva + 0x50u);
    const unsigned char* b = img.bytes.data();

    uint32_t offList = 0, offEntry = 0;
    size_t entryPos = 0;
    for (size_t p = regRva; p + 4u <= scanEnd; p++) {
        if (offList == 0 && b[p] == 0x48 && b[p + 1] == 0x8D && b[p + 2] == 0x41 && b[p + 3] != 0) {
            offList = b[p + 3];
        } else if (offList != 0 && offEntry == 0 &&
                   b[p] == 0x48 && b[p + 1] == 0x83 && b[p + 2] == 0xC2 && b[p + 3] != 0) {
            offEntry = b[p + 3];
            entryPos = p + 4u;
            break;
        }
    }
    if (offList == 0 || offEntry == 0) return false;
    const size_t cmpLim = (std::min)(entryPos + 12u, scanEnd);
    bool sawCmp = false;
    for (size_t q = entryPos; q + 3u <= cmpLim; q++) {
        if (b[q] == 0x48 && b[q + 1] == 0x39 && b[q + 2] == 0x01) { sawCmp = true; break; }
    }
    if (!sawCmp) return false;
    outOffResMgrList = offList;
    outOffResListEntry = offEntry;
    return true;
}

// Validate CD3DResourceManager::DestroyResource and extract offResNotifiers from its InvalidateNotifiers callee.
bool ValidateDestroyResource(const DwmcoreImage& img, const PeSectionRanges& pe, uint32_t destroyRva,
                             uint32_t expOffMgrBackptr, uint32_t expOffListEntry,
                             uint32_t expOffValid, uint32_t expOffMgrDev,
                             uint32_t& outOffNotifiers) {
    outOffNotifiers = 0;
    if (destroyRva < pe.textStart || (size_t)destroyRva + 0xA0u > pe.textEnd) return false;
    uint32_t fnBegin = destroyRva, fnEnd = static_cast<uint32_t>((std::min)((size_t)destroyRva + 0x140u, pe.textEnd));
    FindEnclosingFunctionPdata(img, pe, destroyRva, fnBegin, fnEnd);
    const unsigned char* b = img.bytes.data();

    bool sawClearBackptr = false;
    bool sawListEntry = false;
    bool sawMgrDev = false;
    for (size_t p = destroyRva; p + 5u <= fnEnd; p++) {
        // and qword ptr [rbx + expOffMgrBackptr], 0  (48 83 63 xx 00)
        if (b[p] == 0x48 && b[p + 1] == 0x83 && b[p + 2] == 0x63 && b[p + 3] == expOffMgrBackptr && b[p + 4] == 0x00)
            sawClearBackptr = true;
        // lea rax, [rbx + expOffListEntry]  (48 8D 43 xx)
        if (b[p] == 0x48 && b[p + 1] == 0x8D && b[p + 2] == 0x43 && b[p + 3] == expOffListEntry)
            sawListEntry = true;
        // mov rcx, qword ptr [rdi + expOffMgrDev]  (48 8B 4F xx)
        if (b[p] == 0x48 && b[p + 1] == 0x8B && b[p + 2] == 0x4F && b[p + 3] == expOffMgrDev)
            sawMgrDev = true;
    }
    if (!sawClearBackptr || !sawListEntry || !sawMgrDev) return false;

    // Follow E8 calls in the first 0x70 bytes to find CD3DResource::DestroyResource/InvalidateNotifiers:
    //   80 79 <expOffValid> 00  ...  C6 41 <expOffValid> 00  ...  48 8B 59 <off+8>  48 2B 59 <off>
    const size_t callLim = (std::min)((size_t)destroyRva + 0x70u, (size_t)fnEnd);
    uint32_t foundOff = 0;
    for (size_t p = destroyRva; p + 5u <= callLim; p++) {
        if (b[p] != 0xE8) continue;
        int32_t rel = 0;
        ReadImgVal(img, p + 1u, rel);
        const int64_t callee = (int64_t)p + 5 + rel;
        if (callee < (int64_t)pe.textStart || (size_t)callee + 0x30u > pe.textEnd) continue;
        const size_t cEnd = (std::min)((size_t)callee + 0x40u, pe.textEnd);
        bool hasCmpValid = false, hasClearValid = false;
        uint32_t notOff = 0;
        for (size_t q = (size_t)callee; q + 8u <= cEnd; q++) {
            if (b[q] == 0x80 && b[q + 1] == 0x79 && b[q + 2] == expOffValid && b[q + 3] == 0x00)
                hasCmpValid = true;
            if (b[q] == 0xC6 && b[q + 1] == 0x41 && b[q + 2] == expOffValid && b[q + 3] == 0x00)
                hasClearValid = true;
            if (b[q] == 0x48 && b[q + 1] == 0x8B && b[q + 2] == 0x59 &&
                b[q + 4] == 0x48 && b[q + 5] == 0x2B && b[q + 6] == 0x59 &&
                b[q + 3] == static_cast<unsigned char>(b[q + 7] + 8u) && b[q + 7] != 0) {
                notOff = b[q + 7];
            }
        }
        if (hasCmpValid && hasClearValid && notOff != 0) {
            if (foundOff != 0 && foundOff != notOff) return false;
            foundOff = notOff;
        }
    }
    if (foundOff == 0) return false;
    outOffNotifiers = foundOff;
    return true;
}

// Validate CDeviceResourceTable<CD3DPixelShader,CLinkedShader>::vftable[0] (`NotifyInvalidResource` = `E9 -> ReleaseResource`)
// and extract offResNotifiers from its `RemoveNotifier` callee (`48 8B 51 <off+8> 48 8B 49 <off>`).
bool ValidateLinkedTableVtable(const DwmcoreImage& img, const PeSectionRanges& pe, uint32_t tableVtRva,
                               uint32_t& outOffNotifiers) {
    outOffNotifiers = 0;
    if (tableVtRva < pe.rdataStart || (size_t)tableVtRva + 2u * 8u > pe.rdataEnd) return false;
    uint32_t vt0 = 0;
    if (!ReadVtableSlotRvaInRange(img, tableVtRva, 0, pe.textStart, pe.textEnd, 5u, vt0)) return false;
    const unsigned char* b = img.bytes.data();
    if (b[vt0] != 0xE9) return false;
    int32_t jmpRel = 0;
    ReadImgVal(img, (size_t)vt0 + 1u, jmpRel);
    const int64_t relRes = (int64_t)vt0 + 5 + jmpRel;
    if (relRes < (int64_t)pe.textStart || (size_t)relRes + 0x40u > pe.textEnd) return false;

    const size_t scanEnd = (std::min)((size_t)relRes + 0x70u, pe.textEnd);
    uint32_t foundOff = 0;
    for (size_t p = (size_t)relRes; p + 5u <= scanEnd; p++) {
        if (b[p] != 0xE8) continue;
        int32_t cRel = 0;
        ReadImgVal(img, p + 1u, cRel);
        const int64_t callee = (int64_t)p + 5 + cRel;
        if (callee < (int64_t)pe.textStart || (size_t)callee + 0x28u > pe.textEnd) continue;
        const size_t cEnd = (std::min)((size_t)callee + 0x28u, pe.textEnd);
        for (size_t q = (size_t)callee; q + 8u <= cEnd; q++) {
            if (b[q] == 0x48 && b[q + 1] == 0x8B && b[q + 2] == 0x51 &&
                b[q + 4] == 0x48 && b[q + 5] == 0x8B && b[q + 6] == 0x49 &&
                b[q + 3] == static_cast<unsigned char>(b[q + 7] + 8u) && b[q + 7] != 0) {
                const uint32_t off = b[q + 7];
                if (foundOff != 0 && foundOff != off) return false;
                foundOff = off;
            }
        }
    }
    if (foundOff == 0) return false;
    outOffNotifiers = foundOff;
    return true;
}

// Extract linkedShaderVt, linkedTableVt, offLinkedBlob, offTableInLinked from a CLinkedShader constructor range.
bool ExtractFromLinkedShaderCtorRange(const DwmcoreImage& img, const PeSectionRanges& pe,
                                      size_t rangeStart, size_t rangeEnd,
                                      uint32_t& outLinkedVt, uint32_t& outTableVt,
                                      uint32_t& outOffBlob, uint32_t& outOffTable,
                                      uint32_t& outOffNotifiers) {
    outLinkedVt = outTableVt = outOffBlob = outOffTable = outOffNotifiers = 0;
    const unsigned char* b = img.bytes.data();
    int hits = 0;
    for (size_t p = rangeStart; p + 64u <= rangeEnd; p++) {
        // lea rax, [CLinkedShader::vftable]; mov [rcx], rax
        if (!(b[p] == 0x48 && b[p + 1] == 0x8D && b[p + 2] == 0x05 &&
              b[p + 7] == 0x48 && b[p + 8] == 0x89 && b[p + 9] == 0x01))
            continue;
        int32_t rel1 = 0;
        ReadImgVal(img, p + 3u, rel1);
        const int64_t vt1 = (int64_t)p + 7 + rel1;
        if (vt1 < (int64_t)pe.rdataStart || (size_t)vt1 + 8u * 8u > pe.rdataEnd) continue;

        const size_t qLim = (std::min)(p + 64u, rangeEnd - 16u);
        for (size_t q = p + 10u; q < qLim; q++) {
            if (!(b[q] == 0x48 && b[q + 1] == 0x8D && b[q + 2] == 0x05)) continue;
            int32_t rel2 = 0;
            ReadImgVal(img, q + 3u, rel2);
            const int64_t vt2 = (int64_t)q + 7 + rel2;
            if (vt2 < (int64_t)pe.rdataStart || (size_t)vt2 + 2u * 8u > pe.rdataEnd) continue;

            uint32_t offTbl = 0;
            const size_t kLim = (std::min)(q + 24u, rangeEnd - 4u);
            for (size_t k = q + 7u; k < kLim; k++) {
                // mov [rdi + offTbl], rax (48 89 47 xx) followed by mov [rdi + offTbl + 8], rdi (48 89 7F yy)
                if (b[k] == 0x48 && b[k + 1] == 0x89 && b[k + 2] == 0x47 && b[k + 3] != 0) {
                    const uint32_t candTbl = b[k + 3];
                    const size_t k2Lim = (std::min)(k + 16u, rangeEnd - 4u);
                    for (size_t k2 = k + 4u; k2 < k2Lim; k2++) {
                        if (b[k2] == 0x48 && b[k2 + 1] == 0x89 && b[k2 + 2] == 0x7F && b[k2 + 3] == candTbl + 8u) {
                            offTbl = candTbl;
                            break;
                        }
                    }
                    if (offTbl != 0) break;
                }
            }
            if (offTbl == 0) continue;

            // Find `add rcx, offBlob` (48 83 C1 xx) between p+10 and q
            uint32_t offBlob = 0;
            for (size_t k = p + 10u; k + 4u <= q; k++) {
                if (b[k] == 0x48 && b[k + 1] == 0x83 && b[k + 2] == 0xC1 && b[k + 3] > 0 && b[k + 3] < offTbl) {
                    offBlob = b[k + 3];
                    break;
                }
            }
            if (offBlob == 0) continue;

            uint32_t notOff = 0;
            if (!ValidateLinkedTableVtable(img, pe, static_cast<uint32_t>(vt2), notOff)) continue;

            outLinkedVt = static_cast<uint32_t>(vt1);
            outTableVt = static_cast<uint32_t>(vt2);
            outOffBlob = offBlob;
            outOffTable = offTbl;
            outOffNotifiers = notOff;
            hits++;
            break;
        }
    }
    return hits == 1;
}

bool MatchSwapChainGetDeviceShape(const unsigned char* fn) {
    // COverlaySwapChain::GetDevice (vt[5]): `48 8B 41 xx C3` (`mov rax, [rcx+disp8]; ret`)
    return fn[0] == 0x48 && fn[1] == 0x8B && fn[2] == 0x41 && fn[4] == 0xC3;
}

// Verify exact leaf instruction shapes of IOverlaySwapChain slots to guard against shifted vtables:
//   vt[7]  IsHardwareProtected:  `8A 41 xx C3` (`mov al, [rcx+disp8]; ret`) or `0F B6 41 xx C3`
//   vt[27] GetDisplayAdapterLuid:`48 8B 41 xx 48 89 02 48 8B C2 C3`
//   vt[28] GetVidPnSourceId:     `8B 41 xx C3`
bool MatchVt7Shape(const unsigned char* fn) {
    return (fn[0] == 0x8A && fn[1] == 0x41 && fn[3] == 0xC3) ||
           (fn[0] == 0x0F && fn[1] == 0xB6 && fn[2] == 0x41 && fn[4] == 0xC3);
}
bool MatchVt27Shape(const unsigned char* fn) {
    return fn[0] == 0x48 && fn[1] == 0x8B && fn[2] == 0x41 &&
           fn[4] == 0x48 && fn[5] == 0x89 && fn[6] == 0x02 &&
           fn[7] == 0x48 && fn[8] == 0x8B && fn[9] == 0xC2 && fn[10] == 0xC3;
}
bool MatchVt28Shape(const unsigned char* fn) {
    return fn[0] == 0x8B && fn[1] == 0x41 && fn[3] == 0xC3;
}
// CDDisplaySwapChain::vt[36] = `B0 01 C3` (`mov al, 1; ret`)
bool MatchDDisplayVt36Shape(const unsigned char* fn) {
    return fn[0] == 0xB0 && fn[1] == 0x01 && fn[2] == 0xC3;
}
// CLegacySwapChain::vt[36] = `48 8B 41 ?? 81 B8 ?? ?? ?? ?? 14 05 00 00 0F 9D` (checks WDDM >= 0x514)
bool MatchLegacyVt36Shape(const unsigned char* fn) {
    return fn[0] == 0x48 && fn[1] == 0x8B && fn[2] == 0x41 &&
           fn[4] == 0x81 && fn[5] == 0xB8 &&
           fn[10] == 0x14 && fn[11] == 0x05 && fn[12] == 0x00 && fn[13] == 0x00 &&
           fn[14] == 0x0F && fn[15] == 0x9D;
}

bool ValidateVtableCandidate(const DwmcoreImage& img, uint32_t vtRva, bool isDDisplay, uint32_t& outVt36Rva) {
    outVt36Rva = 0;
    if (!img.valid || img.imageBase == 0) return false;
    const size_t vtSize = 38u * 8u;
    if ((size_t)vtRva + vtSize > img.bytes.size()) return false;

    auto readSlotRva = [&](int slot, uint32_t& rva) -> bool {
        uint64_t va = 0;
        std::memcpy(&va, img.bytes.data() + vtRva + (size_t)slot * 8u, 8);
        if (va <= img.imageBase) return false;
        const uint64_t diff = va - img.imageBase;
        if (diff < 0x1000u || diff + 16u > img.bytes.size()) return false;
        rva = static_cast<uint32_t>(diff);
        return true;
    };

    uint32_t r7 = 0, r27 = 0, r28 = 0, r36 = 0;
    if (!readSlotRva(7, r7) || !readSlotRva(27, r27) || !readSlotRva(28, r28) || !readSlotRva(36, r36))
        return false;

    const unsigned char* b = img.bytes.data();
    if (!MatchVt7Shape(b + r7) || !MatchVt27Shape(b + r27) || !MatchVt28Shape(b + r28))
        return false;
    if (isDDisplay) {
        if (!MatchDDisplayVt36Shape(b + r36)) return false;
    } else {
        if (!MatchLegacyVt36Shape(b + r36)) return false;
    }
    outVt36Rva = r36;
    return true;
}

bool Cp4StructuralFieldsMatch(const DwmHookResolution& a, const DwmHookResolution& b) {
    return a.cd3dPixelShaderVtableRva == b.cd3dPixelShaderVtableRva &&
           a.linkedShaderVtableRva == b.linkedShaderVtableRva &&
           a.linkedShaderTableVtableRva == b.linkedShaderTableVtableRva &&
           a.resMgrVtableRva == b.resMgrVtableRva &&
           a.resMgrDestroyResourceRva == b.resMgrDestroyResourceRva &&
           a.swapChainGetDeviceRva == b.swapChainGetDeviceRva &&
           a.offDevD3d11 == b.offDevD3d11 &&
           a.offDevLost == b.offDevLost &&
           a.offDevResMgr == b.offDevResMgr &&
           a.offResMgrList == b.offResMgrList &&
           a.offResMgrDev == b.offResMgrDev &&
           a.offResMgrBackptr == b.offResMgrBackptr &&
           a.offResNotifiers == b.offResNotifiers &&
           a.offResListEntry == b.offResListEntry &&
           a.offResValid == b.offResValid &&
           a.offResD3dPs == b.offResD3dPs &&
           a.offLinkedBlob == b.offLinkedBlob &&
           a.offTableInLinked == b.offTableInLinked;
}

void CopyCp4Fields(DwmHookResolution& dst, const DwmHookResolution& src, bool includeDeviceManager) {
    if (includeDeviceManager) {
        dst.deviceManagerRva = src.deviceManagerRva;
        dst.offDmCs = src.offDmCs;
        dst.offDmVec = src.offDmVec;
    } else {
        dst.deviceManagerRva = 0u;
        dst.offDmCs = 0u;
        dst.offDmVec = 0u;
    }
    dst.cd3dPixelShaderVtableRva = src.cd3dPixelShaderVtableRva;
    dst.linkedShaderVtableRva = src.linkedShaderVtableRva;
    dst.linkedShaderTableVtableRva = src.linkedShaderTableVtableRva;
    dst.resMgrVtableRva = src.resMgrVtableRva;
    dst.resMgrDestroyResourceRva = src.resMgrDestroyResourceRva;
    dst.swapChainGetDeviceRva = src.swapChainGetDeviceRva;
    dst.offDevD3d11 = src.offDevD3d11;
    dst.offDevLost = src.offDevLost;
    dst.offDevResMgr = src.offDevResMgr;
    dst.offResMgrList = src.offResMgrList;
    dst.offResMgrDev = src.offResMgrDev;
    dst.offResMgrBackptr = src.offResMgrBackptr;
    dst.offResNotifiers = src.offResNotifiers;
    dst.offResListEntry = src.offResListEntry;
    dst.offResValid = src.offResValid;
    dst.offResD3dPs = src.offResD3dPs;
    dst.offLinkedBlob = src.offLinkedBlob;
    dst.offTableInLinked = src.offTableInLinked;
}

// Tier 2: Dynamically load dbghelp.dll strictly from System32 (ZERO link dependency, hijack-safe) and
// query a local offline PDB file if present. Serialized because dbghelp.dll is single-threaded.
bool TryResolveFromLocalPdb(const DwmcoreImage& img, const std::wstring& cacheDir, DwmHookResolution& out) {
    if (cacheDir.empty() || !img.valid || !img.hasCodeView) return false;
    static std::mutex s_dbghelpMutex;
    std::lock_guard<std::mutex> lock(s_dbghelpMutex);

    // Build Microsoft symbol-server cache path: <cacheDir>\<GUID_UPPER_32><age>\dwmcore.pdb
    char gHex[33];
    uint32_t d1 = 0; uint16_t d2 = 0, d3 = 0;
    std::memcpy(&d1, img.pdbGuid + 0, 4);
    std::memcpy(&d2, img.pdbGuid + 4, 2);
    std::memcpy(&d3, img.pdbGuid + 6, 2);
    snprintf(gHex, sizeof(gHex), "%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X",
             d1, d2, d3,
             img.pdbGuid[8], img.pdbGuid[9], img.pdbGuid[10], img.pdbGuid[11],
             img.pdbGuid[12], img.pdbGuid[13], img.pdbGuid[14], img.pdbGuid[15]);
    wchar_t wKey[64] = {};
    swprintf_s(wKey, L"%S%X", gHex, img.pdbAge);
    std::wstring pdbDir = cacheDir;
    if (!pdbDir.empty() && pdbDir.back() != L'\\' && pdbDir.back() != L'/') pdbDir += L'\\';
    std::wstring pdbPath = pdbDir + L"dwmcore.pdb\\" + wKey + L"\\dwmcore.pdb";
    if (GetFileAttributesW(pdbPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        pdbPath = pdbDir + wKey + L"\\dwmcore.pdb";
        if (GetFileAttributesW(pdbPath.c_str()) == INVALID_FILE_ATTRIBUTES)
            return false;
    }

    HMODULE hDbg = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hDbg) return false;

    struct SYMBOL_INFOW_MIN {
        ULONG SizeOfStruct;
        ULONG TypeIndex;
        ULONG64 Reserved[2];
        ULONG Index;
        ULONG Size;
        ULONG64 ModBase;
        ULONG Flags;
        ULONG64 Value;
        ULONG64 Address;
        ULONG Register;
        ULONG Scope;
        ULONG Tag;
        ULONG NameLen;
        ULONG MaxNameLen;
        WCHAR Name[1];
    };
    using SymInitializeW_t = BOOL(WINAPI*)(HANDLE, PCWSTR, BOOL);
    using SymCleanup_t = BOOL(WINAPI*)(HANDLE);
    using SymGetOptions_t = DWORD(WINAPI*)();
    using SymSetOptions_t = DWORD(WINAPI*)(DWORD);
    using SymLoadModuleExW_t = DWORD64(WINAPI*)(HANDLE, HANDLE, PCWSTR, PCWSTR, DWORD64, DWORD, void*, DWORD);
    using SymFromNameW_t = BOOL(WINAPI*)(HANDLE, PCWSTR, SYMBOL_INFOW_MIN*);

    auto pInit = reinterpret_cast<SymInitializeW_t>(GetProcAddress(hDbg, "SymInitializeW"));
    auto pClean = reinterpret_cast<SymCleanup_t>(GetProcAddress(hDbg, "SymCleanup"));
    auto pGetOpt = reinterpret_cast<SymGetOptions_t>(GetProcAddress(hDbg, "SymGetOptions"));
    auto pSetOpt = reinterpret_cast<SymSetOptions_t>(GetProcAddress(hDbg, "SymSetOptions"));
    auto pLoad = reinterpret_cast<SymLoadModuleExW_t>(GetProcAddress(hDbg, "SymLoadModuleExW"));
    auto pFromName = reinterpret_cast<SymFromNameW_t>(GetProcAddress(hDbg, "SymFromNameW"));
    if (!pInit || !pClean || !pGetOpt || !pSetOpt || !pLoad || !pFromName) {
        FreeLibrary(hDbg);
        return false;
    }

    HANDLE symHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x444C5554u));
    const std::wstring symSearch = pdbPath.substr(0, pdbPath.find_last_of(L"\\/"));
    const DWORD prevOpts = pGetOpt();
    // Strict offline, exact-match options: never consult _NT_SYMBOL_PATH or initiate network downloads.
    pSetOpt(0x00000002u /*SYMOPT_UNDNAME*/ | 0x00000004u /*SYMOPT_DEFERRED_LOADS*/ |
            0x00000400u /*SYMOPT_EXACT_SYMBOLS*/ | 0x00001000u /*SYMOPT_IGNORE_NT_SYMPATH*/ |
            0x00080000u /*SYMOPT_NO_PROMPTS*/ | 0x02000000u /*SYMOPT_DISABLE_SYMSRV_AUTODETECT*/);
    if (!pInit(symHandle, symSearch.c_str(), FALSE)) {
        pSetOpt(prevOpts);
        FreeLibrary(hDbg);
        return false;
    }

    constexpr DWORD64 kFakeBase = 0x10000000ull;
    DWORD64 modBase = pLoad(symHandle, nullptr, pdbPath.c_str(), L"dwmcore", kFakeBase, img.sizeOfImage, nullptr, 0);
    bool anyFound = false;
    if (modBase != 0) {
        auto lookup = [&](const wchar_t* symName) -> uint32_t {
            unsigned char buf[sizeof(SYMBOL_INFOW_MIN) + 512] = {};
            auto* si = reinterpret_cast<SYMBOL_INFOW_MIN*>(buf);
            si->SizeOfStruct = sizeof(SYMBOL_INFOW_MIN);
            si->MaxNameLen = 256;
            if (!pFromName(symHandle, symName, si)) return 0;
            if (si->Address <= modBase) return 0;
            const DWORD64 rva = si->Address - modBase;
            return (rva < img.sizeOfImage) ? static_cast<uint32_t>(rva) : 0u;
        };
        auto lookupFirst = [&](std::initializer_list<const wchar_t*> names) -> uint32_t {
            for (const wchar_t* nm : names) {
                if (uint32_t r = lookup(nm)) return r;
            }
            return 0u;
        };
        if (out.presentRva == 0) {
            if (uint32_t r = lookup(L"dwmcore!COverlayContext::Present")) { out.presentRva = r; anyFound = true; }
        }
        if (out.overlaysEnabledRva == 0) {
            if (uint32_t r = lookup(L"dwmcore!COverlayContext::OverlaysEnabled")) { out.overlaysEnabledRva = r; anyFound = true; }
        }
        if (out.overlayTestModeRva == 0) {
            if (uint32_t r = lookup(L"dwmcore!CCommonRegistryData::m_dwOverlayTestMode")) out.overlayTestModeRva = r;
        }
        if (out.disableIndependentFlipRva == 0) {
            if (uint32_t r = lookup(L"dwmcore!CCommonRegistryData::m_fDisableIndependentFlip")) out.disableIndependentFlipRva = r;
        }
        const wchar_t* ddNames[] = {
            L"dwmcore!CDDisplaySwapChain::`vftable'{for `IOverlaySwapChain'}",
            L"dwmcore!CDDisplaySwapChain::`vftable'"
        };
        for (const wchar_t* nm : ddNames) {
            if (out.ddisplaySwapChainVtableRva != 0) break;
            if (uint32_t r = lookup(nm)) {
                uint32_t vt36 = 0;
                if (ValidateVtableCandidate(img, r, true, vt36)) {
                    out.ddisplaySwapChainVtableRva = r;
                    out.ddisplayCheckIFlipRva = vt36;
                    anyFound = true;
                }
            }
        }
        const wchar_t* legNames[] = {
            L"dwmcore!CLegacySwapChain::`vftable'{for `IOverlaySwapChain'}",
            L"dwmcore!CLegacySwapChain::`vftable'"
        };
        for (const wchar_t* nm : legNames) {
            if (out.legacySwapChainVtableRva != 0) break;
            if (uint32_t r = lookup(nm)) {
                uint32_t vt36 = 0;
                if (ValidateVtableCandidate(img, r, false, vt36)) {
                    out.legacySwapChainVtableRva = r;
                    out.legacyCheckIFlipRva = vt36;
                    anyFound = true;
                }
            }
        }

        // CP4 live BoostSDRLuminance eviction symbols (Tier 2 PDB + instruction extraction + structural cross-check).
        // Fail closed (leave all CP4 fields zero) on ANY missing symbol or offset mismatch!
        const PeSectionRanges pe = ParsePeRanges(img);
        DwmHookResolution structCp4;
        if (pe.ok && DiscoverCp4Structural(img, structCp4)) {
            const uint32_t dmRva = lookup(L"dwmcore!g_DeviceManager");
            const uint32_t psVtRva = lookupFirst({
                L"dwmcore!CD3DPixelShader::`vftable'",
                L"dwmcore!CD3DPixelShader::`vftable'{for `CD3DResource'}",
            });
            const uint32_t linkedVtRva = lookupFirst({
                L"dwmcore!CLinkedShader::`vftable'",
            });
            const uint32_t tableVtRva = lookupFirst({
                L"dwmcore!CDeviceResourceTable<CD3DPixelShader,CLinkedShader>::`vftable'",
                L"dwmcore!CDeviceResourceTable<CD3DPixelShader, CLinkedShader>::`vftable'",
            });
            const uint32_t resMgrVtRva = lookupFirst({
                L"dwmcore!CD3DResourceManager::`vftable'",
            });
            const uint32_t destroyRva = lookup(L"dwmcore!CD3DResourceManager::DestroyResource");
            const uint32_t initRva = lookup(L"dwmcore!CD3DPixelShader::Initialize");
            const uint32_t regRva = lookup(L"dwmcore!CD3DResourceManager::RegisterResource");
            const uint32_t linkedCtorRva = lookup(L"dwmcore!CLinkedShader::CLinkedShader");
            const uint32_t dmFnHintRva = lookupFirst({
                L"dwmcore!CDeviceManager::FlushAllDevices",
                L"dwmcore!CDeviceManager::GetWarpDevice",
            });

            if (dmRva && psVtRva && linkedVtRva && tableVtRva && resMgrVtRva &&
                destroyRva && initRva && regRva && linkedCtorRva) {
                uint32_t vtValid = 0, vtBackptr = 0, vtMgrDev = 0;
                uint32_t initBackptr = 0, initValid = 0, initD3dPs = 0, initRegCallee = 0;
                uint32_t regList = 0, regEntry = 0;
                uint32_t destroyNotifiers = 0;
                uint32_t ctorLinkedVt = 0, ctorTableVt = 0, ctorBlob = 0, ctorTable = 0, ctorNotifiers = 0;
                uint32_t dmCs = 0, dmVec = 0;

                uint32_t ctorBegin = linkedCtorRva, ctorEnd = static_cast<uint32_t>((std::min)((size_t)linkedCtorRva + 0x90u, pe.textEnd));
                FindEnclosingFunctionPdata(img, pe, linkedCtorRva, ctorBegin, ctorEnd);

                const bool okPsVt = ValidateCd3dPixelShaderVtable(img, pe, psVtRva, vtValid, vtBackptr, vtMgrDev);
                const bool okInit = ExtractFromPixelShaderInitialize(img, pe, initRva, initBackptr, initValid, initD3dPs, initRegCallee);
                const bool okReg = ExtractFromRegisterResource(img, pe, regRva, regList, regEntry);
                const bool okDestroy = okPsVt && okReg &&
                                       ValidateDestroyResource(img, pe, destroyRva, vtBackptr, regEntry, vtValid, vtMgrDev, destroyNotifiers);
                const bool okCtor = ExtractFromLinkedShaderCtorRange(img, pe, ctorBegin, ctorEnd,
                                                                     ctorLinkedVt, ctorTableVt, ctorBlob, ctorTable, ctorNotifiers);
                const bool okDm = ExtractDeviceManagerOffsets(img, dmRva, dmFnHintRva, dmCs, dmVec);

                const bool pdbSelfConsistent =
                    okPsVt && okInit && okReg && okDestroy && okCtor && okDm &&
                    initBackptr == vtBackptr && initValid == vtValid && initRegCallee == regRva &&
                    ctorLinkedVt == linkedVtRva && ctorTableVt == tableVtRva &&
                    ctorNotifiers == destroyNotifiers;

                if (pdbSelfConsistent) {
                    DwmHookResolution cand = structCp4;
                    cand.valid = true;
                    cand.hasGuid = true;
                    cand.deviceManagerRva = dmRva;
                    cand.cd3dPixelShaderVtableRva = psVtRva;
                    cand.linkedShaderVtableRva = linkedVtRva;
                    cand.linkedShaderTableVtableRva = tableVtRva;
                    cand.resMgrVtableRva = resMgrVtRva;
                    cand.resMgrDestroyResourceRva = destroyRva;
                    cand.offDmCs = dmCs;
                    cand.offDmVec = dmVec;
                    cand.offResMgrList = regList;
                    cand.offResMgrDev = vtMgrDev;
                    cand.offResMgrBackptr = vtBackptr;
                    cand.offResNotifiers = destroyNotifiers;
                    cand.offResListEntry = regEntry;
                    cand.offResValid = vtValid;
                    cand.offResD3dPs = initD3dPs;
                    cand.offLinkedBlob = ctorBlob;
                    cand.offTableInLinked = ctorTable;

                    // Cross-check EVERY PDB-resolved RVA and offset against independent Tier 3 structural discovery!
                    if (Cp4StructuralFieldsMatch(cand, structCp4) && DwmHookResolutionHasCp4LiveEvict(cand)) {
                        CopyCp4Fields(out, cand, /*includeDeviceManager=*/true);
                        anyFound = true;
                    } else {
                        ClearCp4Fields(out);
                    }
                } else {
                    ClearCp4Fields(out);
                }
            }
        }
    }

    pClean(symHandle);
    pSetOpt(prevOpts);
    FreeLibrary(hDbg);
    return anyFound;
}

}  // namespace

bool DiscoverSwapChainVtablesStructural(const DwmcoreImage& img,
                                        uint32_t& outDDisplayVtRva, uint32_t& outDDisplayCheckIFlipRva,
                                        uint32_t& outLegacyVtRva, uint32_t& outLegacyCheckIFlipRva)
{
    outDDisplayVtRva = outDDisplayCheckIFlipRva = 0;
    outLegacyVtRva = outLegacyCheckIFlipRva = 0;
    if (!img.valid || img.imageBase == 0 || img.bytes.size() < 0x4000u) return false;

    // Scan 8-byte-aligned slots in the PE image for IOverlaySwapChain vtables matching verified leaf getter shapes:
    //   vt[7] (IsHardwareProtected), vt[27] (GetDisplayAdapterLuid), vt[28] (GetVidPnSourceId),
    //   plus vt[36] (CDDisplaySwapChain `B0 01 C3` OR CLegacySwapChain WDDM >= 0x514 check).
    // Fail closed if more than one unique vtable matches either class!
    int ddCount = 0, legCount = 0;
    uint32_t ddVt = 0, dd36 = 0, legVt = 0, leg36 = 0;

    // Find .rdata bounds from PE section headers to avoid scanning code/data noise.
    if (img.bytes.size() < 0x100u) return false;
    uint32_t lfanew = 0;
    std::memcpy(&lfanew, img.bytes.data() + 0x3C, 4);
    if ((size_t)lfanew + 24u > img.bytes.size()) return false;
    uint16_t numSec = 0, optSz = 0;
    std::memcpy(&numSec, img.bytes.data() + lfanew + 6, 2);
    std::memcpy(&optSz,  img.bytes.data() + lfanew + 20, 2);
    const size_t secTable = (size_t)lfanew + 24u + optSz;

    for (uint16_t s = 0; s < numSec; s++) {
        const size_t so = secTable + (size_t)s * 40u;
        if (so + 40u > img.bytes.size()) break;
        const char* sname = reinterpret_cast<const char*>(img.bytes.data() + so);
        uint32_t vsz = 0, vrva = 0, chars = 0;
        std::memcpy(&vsz, img.bytes.data() + so + 8, 4);
        std::memcpy(&vrva, img.bytes.data() + so + 12, 4);
        std::memcpy(&chars, img.bytes.data() + so + 36, 4);
        // Only read-only non-executable initialized data sections (.rdata)
        const bool isRdata = (std::strncmp(sname, ".rdata", 6) == 0) ||
                             ((chars & 0x40000040u) == 0x40000040u && (chars & 0xA0000000u) == 0u);
        if (!isRdata || vrva == 0 || vsz < 38u * 8u) continue;
        const size_t end = (std::min)((size_t)vrva + vsz, img.bytes.size());
        if (end < (size_t)vrva + 38u * 8u) continue;

        for (size_t off = ((size_t)vrva + 7u) & ~7u; off + 38u * 8u <= end; off += 8u) {
            // Fast prefilter: check slot 27 pointer lies inside image before checking all 4 slots.
            uint64_t va27 = 0;
            std::memcpy(&va27, img.bytes.data() + off + 27u * 8u, 8);
            if (va27 <= img.imageBase) continue;
            const uint64_t rva27 = va27 - img.imageBase;
            if (rva27 < 0x1000u || rva27 + 16u > img.bytes.size()) continue;
            if (!MatchVt27Shape(img.bytes.data() + rva27)) continue;

            uint32_t vt36 = 0;
            if (ValidateVtableCandidate(img, static_cast<uint32_t>(off), true, vt36)) {
                ddVt = static_cast<uint32_t>(off);
                dd36 = vt36;
                ddCount++;
            } else if (ValidateVtableCandidate(img, static_cast<uint32_t>(off), false, vt36)) {
                legVt = static_cast<uint32_t>(off);
                leg36 = vt36;
                legCount++;
            }
        }
    }

    if (ddCount == 1) {
        outDDisplayVtRva = ddVt;
        outDDisplayCheckIFlipRva = dd36;
    }
    if (legCount == 1) {
        outLegacyVtRva = legVt;
        outLegacyCheckIFlipRva = leg36;
    }
    return (outDDisplayVtRva != 0 && outLegacyVtRva != 0);
}

bool ExtractDeviceManagerOffsets(const DwmcoreImage& img, uint32_t deviceManagerRva, uint32_t fnHintRva,
                                 uint32_t& outOffDmCs, uint32_t& outOffDmVec)
{
    outOffDmCs = outOffDmVec = 0;
    const PeSectionRanges pe = ParsePeRanges(img);
    if (!pe.ok || deviceManagerRva == 0) return false;
    if (pe.dataEnd > pe.dataStart) {
        if (deviceManagerRva < pe.dataStart || (size_t)deviceManagerRva + 0x50u > pe.dataEnd) return false;
    } else {
        if (deviceManagerRva < 0x1000u || (size_t)deviceManagerRva + 0x50u > img.bytes.size()) return false;
    }

    uint32_t enterCsIat = 0;
    if (!FindImportIatRva(img, pe, "EnterCriticalSection", enterCsIat)) return false;

    const unsigned char* b = img.bytes.data();
    auto scanRange = [&](size_t start, size_t end, uint32_t& csFound, uint32_t& vecFound, int& hitCount) -> bool {
        for (size_t p = start; p + 32u <= end; p++) {
            // lea rcx, [rip+disp32] -> [deviceManagerRva + csOff]
            if (!(b[p] == 0x48 && b[p + 1] == 0x8D && b[p + 2] == 0x0D)) continue;
            int32_t relCs = 0;
            ReadImgVal(img, p + 3u, relCs);
            const int64_t csRva = (int64_t)p + 7 + relCs;
            if (csRva <= (int64_t)deviceManagerRva || csRva >= (int64_t)deviceManagerRva + 0x80) continue;

            // call qword ptr [rip+disp32] -> EnterCriticalSection IAT within next 24 bytes
            size_t afterEnter = 0;
            const size_t eLim = (std::min)(p + 28u, end - 7u);
            for (size_t q = p + 7u; q < eLim; q++) {
                if (b[q] == 0x48 && b[q + 1] == 0xFF && b[q + 2] == 0x15) {
                    int32_t relIat = 0;
                    ReadImgVal(img, q + 3u, relIat);
                    if ((int64_t)q + 7 + relIat == (int64_t)enterCsIat) {
                        afterEnter = q + 7u;
                        break;
                    }
                }
            }
            if (afterEnter == 0) continue;

            const uint32_t csOff = static_cast<uint32_t>(csRva - deviceManagerRva);
            // Collect RIP-relative MOV/CMP accesses to [deviceManagerRva + off] within next 48 bytes
            uint32_t refs[16] = {};
            int nRefs = 0;
            const size_t rLim = (std::min)(afterEnter + 48u, end - 7u);
            for (size_t q = afterEnter; q < rLim && nRefs < 16; q++) {
                if ((b[q] == 0x48 || b[q] == 0x4C) &&
                    (b[q + 1] == 0x8B || b[q + 1] == 0x3B || b[q + 1] == 0x39) &&
                    (b[q + 2] & 0xC7) == 0x05) {
                    int32_t relV = 0;
                    ReadImgVal(img, q + 3u, relV);
                    const int64_t t = (int64_t)q + 7 + relV;
                    if (t > (int64_t)deviceManagerRva && t < (int64_t)deviceManagerRva + 0x100) {
                        refs[nRefs++] = static_cast<uint32_t>(t - deviceManagerRva);
                    }
                }
            }
            for (int i = 0; i < nRefs; i++) {
                const uint32_t off = refs[i];
                if (off <= csOff) continue;
                bool hasEnd = false;
                for (int j = 0; j < nRefs; j++) {
                    if (refs[j] == off + 8u) { hasEnd = true; break; }
                }
                if (!hasEnd) continue;
                if (hitCount > 0 && (csFound != csOff || vecFound != off)) return false;  // conflicting layout!
                csFound = csOff;
                vecFound = off;
                hitCount++;
                break;
            }
        }
        return true;
    };

    uint32_t csFound = 0, vecFound = 0;
    int hitCount = 0;
    if (!scanRange(pe.textStart, pe.textEnd, csFound, vecFound, hitCount) || hitCount == 0)
        return false;

    // If a PDB CDeviceManager function hint was supplied, ensure it does not contradict the image-wide offsets.
    if (fnHintRva >= pe.textStart && fnHintRva < pe.textEnd) {
        uint32_t hb = fnHintRva, he = static_cast<uint32_t>((std::min)((size_t)fnHintRva + 0x200u, pe.textEnd));
        FindEnclosingFunctionPdata(img, pe, fnHintRva, hb, he);
        uint32_t hCs = 0, hVec = 0;
        int hHits = 0;
        if (!scanRange(hb, he, hCs, hVec, hHits)) return false;
        if (hHits > 0 && (hCs != csFound || hVec != vecFound)) return false;
    }

    if ((size_t)deviceManagerRva + vecFound + 16u > img.bytes.size()) return false;
    outOffDmCs = csFound;
    outOffDmVec = vecFound;
    return true;
}

bool DiscoverCp4Structural(const DwmcoreImage& img, DwmHookResolution& out)
{
    ClearCp4Fields(out);
    const PeSectionRanges pe = ParsePeRanges(img);
    if (!pe.ok || img.imageBase == 0) return false;
    const unsigned char* b = img.bytes.data();

    // 1. COverlaySwapChain::GetDevice (vt[5]) + optional offDevLost cross-check from CDDisplaySwapChain::vt[3].
    uint32_t ddVt = out.ddisplaySwapChainVtableRva;
    uint32_t legVt = out.legacySwapChainVtableRva;
    if (ddVt == 0 || legVt == 0) {
        uint32_t dd36 = 0, leg36 = 0;
        if (!DiscoverSwapChainVtablesStructural(img, ddVt, dd36, legVt, leg36)) return false;
    }
    uint32_t ddGetDev = 0, legGetDev = 0;
    if (!ReadVtableSlotRvaInRange(img, ddVt, 5, pe.textStart, pe.textEnd, 5u, ddGetDev) ||
        !ReadVtableSlotRvaInRange(img, legVt, 5, pe.textStart, pe.textEnd, 5u, legGetDev) ||
        ddGetDev != legGetDev ||
        !MatchSwapChainGetDeviceShape(b + ddGetDev)) {
        return false;
    }
    uint32_t scOffDevLost = 0;
    uint32_t ddVt3 = 0;
    if (ReadVtableSlotRvaInRange(img, ddVt, 3, pe.textStart, pe.textEnd, 12u, ddVt3)) {
        // `48 8B 41 xx 8B 88 <disp32>` (`mov rax, [rcx+disp8]; mov ecx, [rax+offDevLost]`)
        if (b[ddVt3] == 0x48 && b[ddVt3 + 1] == 0x8B && b[ddVt3 + 2] == 0x41 &&
            b[ddVt3 + 4] == 0x8B && b[ddVt3 + 5] == 0x88) {
            ReadImgVal(img, (size_t)ddVt3 + 6u, scOffDevLost);
        }
    }

    // 2. CD3DDevice::CreatePixelShader -> unique match for `cmp dword [rcx+offDevLost], 0; jne; mov rcx, [rcx+offDevD3d11]; ... mov rax, [rcx]; mov rax, [rax+0x78]`
    uint32_t createPsFnRva = 0, offDevLost = 0, offDevD3d11 = 0;
    int cpsHits = 0;
    for (size_t p = pe.textStart; p + 40u <= pe.textEnd; p++) {
        if (!(b[p] == 0x83 && b[p + 1] == 0xB9 && b[p + 6] == 0x00 && b[p + 7] == 0x75 &&
              b[p + 9] == 0x48 && b[p + 10] == 0x8B && b[p + 11] == 0x89))
            continue;
        bool sawVt15 = false;
        const size_t wLim = (std::min)(p + 40u, pe.textEnd - 7u);
        for (size_t q = p + 16u; q <= wLim; q++) {
            if (b[q] == 0x48 && b[q + 1] == 0x8B && b[q + 2] == 0x01 &&
                b[q + 3] == 0x48 && b[q + 4] == 0x8B && b[q + 5] == 0x40 && b[q + 6] == 0x78) {
                sawVt15 = true;
                break;
            }
        }
        if (!sawVt15) continue;
        uint32_t candLost = 0, candD3d = 0;
        ReadImgVal(img, p + 2u, candLost);
        ReadImgVal(img, p + 12u, candD3d);
        uint32_t fnBegin = 0, fnEnd = 0;
        if (!FindEnclosingFunctionPdata(img, pe, static_cast<uint32_t>(p), fnBegin, fnEnd)) continue;
        createPsFnRva = fnBegin;
        offDevLost = candLost;
        offDevD3d11 = candD3d;
        cpsHits++;
    }
    if (cpsHits != 1 || offDevLost == 0 || offDevLost >= 0x4000u || (offDevLost & 3u) != 0u ||
        offDevD3d11 == 0 || offDevD3d11 >= 0x4000u || (offDevD3d11 & 7u) != 0u) {
        return false;
    }
    if (scOffDevLost != 0 && scOffDevLost != offDevLost) return false;

    // 3. CD3DPixelShader::Create -> unique caller of CD3DDevice::CreatePixelShader referencing CD3DPixelShader::vftable
    //    and calling CD3DPixelShader::Initialize with `lea rdx, [reg + offDevResMgr]`.
    uint32_t psVtRva = 0, offDevResMgr = 0, initFnRva = 0;
    uint32_t vtOffValid = 0, vtOffBackptr = 0, vtOffMgrDev = 0;
    int createHits = 0;
    for (size_t p = pe.textStart; p + 5u <= pe.textEnd; p++) {
        if (b[p] != 0xE8) continue;
        int32_t rel = 0;
        ReadImgVal(img, p + 1u, rel);
        if ((int64_t)p + 5 + rel != (int64_t)createPsFnRva) continue;
        uint32_t fnBegin = 0, fnEnd = 0;
        if (!FindEnclosingFunctionPdata(img, pe, static_cast<uint32_t>(p), fnBegin, fnEnd)) continue;

        uint32_t candVt = 0, cValid = 0, cBackptr = 0, cMgrDev = 0;
        for (size_t q = fnBegin; q + 7u <= p; q++) {
            if (b[q] == 0x48 && b[q + 1] == 0x8D && (b[q + 2] == 0x0D || b[q + 2] == 0x05)) {
                int32_t vRel = 0;
                ReadImgVal(img, q + 3u, vRel);
                const int64_t vRva = (int64_t)q + 7 + vRel;
                if (vRva >= (int64_t)pe.rdataStart && (size_t)vRva + 64u <= pe.rdataEnd &&
                    ValidateCd3dPixelShaderVtable(img, pe, static_cast<uint32_t>(vRva), cValid, cBackptr, cMgrDev)) {
                    candVt = static_cast<uint32_t>(vRva);
                    break;
                }
            }
        }
        if (candVt == 0) continue;

        uint32_t candOffResMgr = 0, candInit = 0;
        const size_t postLim = (std::min)(p + 48u, (size_t)fnEnd);
        for (size_t q = p + 5u; q + 7u <= postLim; q++) {
            // lea rdx, [reg + disp32] -> 48 8D <90..97, !=94> <disp32>
            if (b[q] == 0x48 && b[q + 1] == 0x8D && (b[q + 2] & 0xF8) == 0x90 && b[q + 2] != 0x94) {
                uint32_t disp = 0;
                ReadImgVal(img, q + 3u, disp);
                if (disp > 0 && disp < 0x4000u && (disp & 7u) == 0u) {
                    const size_t cLim = (std::min)(q + 24u, (size_t)fnEnd);
                    for (size_t k = q + 7u; k + 5u <= cLim; k++) {
                        if (b[k] == 0xE8) {
                            int32_t iRel = 0;
                            ReadImgVal(img, k + 1u, iRel);
                            const int64_t iTgt = (int64_t)k + 5 + iRel;
                            if (iTgt >= (int64_t)pe.textStart && (size_t)iTgt + 0x40u <= pe.textEnd) {
                                candOffResMgr = disp;
                                candInit = static_cast<uint32_t>(iTgt);
                                break;
                            }
                        }
                    }
                    if (candInit != 0) break;
                }
            }
        }
        if (candOffResMgr == 0 || candInit == 0) continue;

        psVtRva = candVt;
        offDevResMgr = candOffResMgr;
        initFnRva = candInit;
        vtOffValid = cValid;
        vtOffBackptr = cBackptr;
        vtOffMgrDev = cMgrDev;
        createHits++;
    }
    if (createHits != 1) return false;

    // 4. CD3DPixelShader::Initialize + CD3DResourceManager::RegisterResource
    uint32_t initBackptr = 0, initValid = 0, offResD3dPs = 0, regFnRva = 0;
    if (!ExtractFromPixelShaderInitialize(img, pe, initFnRva, initBackptr, initValid, offResD3dPs, regFnRva))
        return false;
    if (initBackptr != vtOffBackptr || initValid != vtOffValid) return false;

    uint32_t offResMgrList = 0, offResListEntry = 0;
    if (!ExtractFromRegisterResource(img, pe, regFnRva, offResMgrList, offResListEntry))
        return false;

    // 5. CD3DResourceManager::vftable + CD3DResourceManager::DestroyResource + offResNotifiers
    uint32_t resMgrVtRva = 0, destroyRva = 0, destroyNotifiers = 0;
    int resMgrHits = 0;
    for (size_t p = pe.textStart; p + 24u <= pe.textEnd; p++) {
        if (!(b[p] == 0x48 && b[p + 1] == 0x8D && b[p + 2] == 0x05)) continue;
        int32_t vRel = 0;
        ReadImgVal(img, p + 3u, vRel);
        const int64_t vtCand = (int64_t)p + 7 + vRel;
        if (vtCand < (int64_t)pe.rdataStart || (size_t)vtCand + 32u > pe.rdataEnd) continue;
        bool storesAtResMgr = false;
        const size_t sLim = (std::min)(p + 24u, pe.textEnd - 7u);
        for (size_t q = p + 7u; q < sLim; q++) {
            // mov [reg + offDevResMgr], rax  (48 89 <80..87, !=84> <disp32>)
            if (b[q] == 0x48 && b[q + 1] == 0x89 && (b[q + 2] & 0xF8) == 0x80 && b[q + 2] != 0x84) {
                uint32_t disp = 0;
                ReadImgVal(img, q + 3u, disp);
                if (disp == offDevResMgr) { storesAtResMgr = true; break; }
            }
        }
        if (!storesAtResMgr) continue;
        uint32_t vt1 = 0;
        if (!ReadVtableSlotRvaInRange(img, static_cast<uint32_t>(vtCand), 1, pe.textStart, pe.textEnd, 5u, vt1))
            continue;
        if (b[vt1] != 0xE9) continue;
        int32_t jRel = 0;
        ReadImgVal(img, (size_t)vt1 + 1u, jRel);
        const int64_t dTgt = (int64_t)vt1 + 5 + jRel;
        if (dTgt < (int64_t)pe.textStart || (size_t)dTgt + 0xA0u > pe.textEnd) continue;
        uint32_t notOff = 0;
        if (!ValidateDestroyResource(img, pe, static_cast<uint32_t>(dTgt),
                                     vtOffBackptr, offResListEntry, vtOffValid, vtOffMgrDev, notOff)) {
            continue;
        }
        if (resMgrHits > 0 && (resMgrVtRva != (uint32_t)vtCand || destroyRva != (uint32_t)dTgt || destroyNotifiers != notOff))
            return false;
        if (resMgrHits == 0) {
            resMgrVtRva = static_cast<uint32_t>(vtCand);
            destroyRva = static_cast<uint32_t>(dTgt);
            destroyNotifiers = notOff;
            resMgrHits = 1;
        }
    }
    if (resMgrHits != 1) return false;

    // 6. CLinkedShader::CLinkedShader -> linkedShaderVtableRva, linkedShaderTableVtableRva, offLinkedBlob, offTableInLinked
    uint32_t linkedVtRva = 0, tableVtRva = 0, offLinkedBlob = 0, offTableInLinked = 0, tableNotifiers = 0;
    if (!ExtractFromLinkedShaderCtorRange(img, pe, pe.textStart, pe.textEnd,
                                          linkedVtRva, tableVtRva, offLinkedBlob, offTableInLinked, tableNotifiers)) {
        return false;
    }
    if (tableNotifiers != destroyNotifiers) return false;

    out.cd3dPixelShaderVtableRva = psVtRva;
    out.linkedShaderVtableRva = linkedVtRva;
    out.linkedShaderTableVtableRva = tableVtRva;
    out.resMgrVtableRva = resMgrVtRva;
    out.resMgrDestroyResourceRva = destroyRva;
    out.swapChainGetDeviceRva = ddGetDev;
    out.offDevD3d11 = offDevD3d11;
    out.offDevLost = offDevLost;
    out.offDevResMgr = offDevResMgr;
    out.offResMgrList = offResMgrList;
    out.offResMgrDev = vtOffMgrDev;
    out.offResMgrBackptr = vtOffBackptr;
    out.offResNotifiers = destroyNotifiers;
    out.offResListEntry = offResListEntry;
    out.offResValid = vtOffValid;
    out.offResD3dPs = offResD3dPs;
    out.offLinkedBlob = offLinkedBlob;
    out.offTableInLinked = offTableInLinked;
    return true;
}

DwmHookResolution ResolveDwmcoreSymbols(const DwmcoreImage& img, uint32_t osBuild,
                                        const std::wstring& localSymbolCacheDir)
{
    DwmHookResolution r;
    if (!img.valid || !img.hasCodeView) return r;

    std::memcpy(r.pdbGuid, img.pdbGuid, 16);
    r.pdbAge = img.pdbAge;
    r.sizeOfImage = img.sizeOfImage;
    r.hasGuid = true;

    // Run AOB scan first so we always have cross-checked Present/OverlaysEnabled/OverlayTestMode/DisableIndependentFlip.
    const DwmHookBranch branch = DwmHookBranchFor(osBuild, &img);
    const DwmcoreScan scan = ScanDwmcoreBranch(img, branch);

    if (scan.Hit(DwmPattern::Present).found) r.presentRva = scan.Hit(DwmPattern::Present).rva;
    if (scan.Hit(DwmPattern::OverlaysEnabled).found) r.overlaysEnabledRva = scan.Hit(DwmPattern::OverlaysEnabled).rva;
    if (scan.overlayTestModeResolved) r.overlayTestModeRva = scan.overlayTestModeRva;
    if (scan.disableIndependentFlipResolved) r.disableIndependentFlipRva = scan.disableIndependentFlipRva;

    // Tier 1: Exact built-in CodeView GUID table match (cross-validated against image shapes & structural discovery!).
    for (const auto& kb : kKnownBuilds) {
        if (std::memcmp(kb.guid, img.pdbGuid, 16) == 0 &&
            kb.age == img.pdbAge &&
            kb.sizeOfImage == img.sizeOfImage) {
            if (kb.presentRva && IsValidCodeRva(img, kb.presentRva, 16)) r.presentRva = kb.presentRva;
            if (kb.overlaysEnabledRva && IsValidCodeRva(img, kb.overlaysEnabledRva, 16)) r.overlaysEnabledRva = kb.overlaysEnabledRva;
            if (kb.overlayTestModeRva && kb.overlayTestModeRva < img.sizeOfImage) r.overlayTestModeRva = kb.overlayTestModeRva;
            if (kb.disableIndependentFlipRva && kb.disableIndependentFlipRva < img.sizeOfImage)
                r.disableIndependentFlipRva = kb.disableIndependentFlipRva;

            uint32_t dd36 = 0, leg36 = 0;
            if (ValidateVtableCandidate(img, kb.ddisplaySwapChainVtableRva, true, dd36) &&
                dd36 == kb.ddisplayCheckIFlipRva) {
                r.ddisplaySwapChainVtableRva = kb.ddisplaySwapChainVtableRva;
                r.ddisplayCheckIFlipRva = dd36;
            }
            if (ValidateVtableCandidate(img, kb.legacySwapChainVtableRva, false, leg36) &&
                leg36 == kb.legacyCheckIFlipRva) {
                r.legacySwapChainVtableRva = kb.legacySwapChainVtableRva;
                r.legacyCheckIFlipRva = leg36;
            }

            // Tier 1 CP4 cross-validation: verify PE bounds, vtable/prologue sanity, independent structural discovery,
            // and g_DeviceManager CS/vector offset extraction before arming live eviction!
            if (kb.deviceManagerRva != 0u && kb.deviceManagerRva < img.sizeOfImage &&
                kb.cd3dPixelShaderVtableRva < img.sizeOfImage &&
                kb.linkedShaderVtableRva < img.sizeOfImage &&
                kb.linkedShaderTableVtableRva < img.sizeOfImage &&
                kb.resMgrVtableRva < img.sizeOfImage &&
                kb.resMgrDestroyResourceRva < img.sizeOfImage &&
                kb.swapChainGetDeviceRva < img.sizeOfImage) {
                DwmHookResolution st;
                st.ddisplaySwapChainVtableRva = r.ddisplaySwapChainVtableRva;
                st.legacySwapChainVtableRva = r.legacySwapChainVtableRva;
                uint32_t dmCs = 0, dmVec = 0;
                DwmHookResolution expected;
                expected.valid = true;
                expected.hasGuid = true;
                expected.deviceManagerRva = kb.deviceManagerRva;
                expected.cd3dPixelShaderVtableRva = kb.cd3dPixelShaderVtableRva;
                expected.linkedShaderVtableRva = kb.linkedShaderVtableRva;
                expected.linkedShaderTableVtableRva = kb.linkedShaderTableVtableRva;
                expected.resMgrVtableRva = kb.resMgrVtableRva;
                expected.resMgrDestroyResourceRva = kb.resMgrDestroyResourceRva;
                expected.swapChainGetDeviceRva = kb.swapChainGetDeviceRva;
                expected.offDmCs = kb.offDmCs;
                expected.offDmVec = kb.offDmVec;
                expected.offDevD3d11 = kb.offDevD3d11;
                expected.offDevLost = kb.offDevLost;
                expected.offDevResMgr = kb.offDevResMgr;
                expected.offResMgrList = kb.offResMgrList;
                expected.offResMgrDev = kb.offResMgrDev;
                expected.offResMgrBackptr = kb.offResMgrBackptr;
                expected.offResNotifiers = kb.offResNotifiers;
                expected.offResListEntry = kb.offResListEntry;
                expected.offResValid = kb.offResValid;
                expected.offResD3dPs = kb.offResD3dPs;
                expected.offLinkedBlob = kb.offLinkedBlob;
                expected.offTableInLinked = kb.offTableInLinked;

                if (DiscoverCp4Structural(img, st) &&
                    Cp4StructuralFieldsMatch(expected, st) &&
                    ExtractDeviceManagerOffsets(img, kb.deviceManagerRva, 0u, dmCs, dmVec) &&
                    dmCs == kb.offDmCs && dmVec == kb.offDmVec &&
                    DwmHookResolutionHasCp4LiveEvict(expected)) {
                    CopyCp4Fields(r, expected, /*includeDeviceManager=*/true);
                } else {
                    ClearCp4Fields(r);
                }
            }

            r.tier = DWM_RES_TIER_KNOWN_GUID;
            r.valid = (r.presentRva != 0);
            return r;
        }
    }

    // Tier 2: Host-side local cached PDB lookup (offline dbghelp.dll).
    bool usedPdb = false;
    if (!localSymbolCacheDir.empty() && TryResolveFromLocalPdb(img, localSymbolCacheDir, r)) {
        usedPdb = true;
    }

    // Tier 3: Uniqueness-verified AOB + .rdata IOverlaySwapChain vtable structural discovery (also fills in any
    // vtable RVAs that Tier 2 PDB name lookup did not match).
    if (branch == DwmHookBranch::Win11_25H2 &&
        (r.ddisplaySwapChainVtableRva == 0 || r.legacySwapChainVtableRva == 0)) {
        uint32_t ddVt = 0, dd36 = 0, legVt = 0, leg36 = 0;
        DiscoverSwapChainVtablesStructural(img, ddVt, dd36, legVt, leg36);
        if (r.ddisplaySwapChainVtableRva == 0 && ddVt != 0) {
            r.ddisplaySwapChainVtableRva = ddVt;
            r.ddisplayCheckIFlipRva = dd36;
        }
        if (r.legacySwapChainVtableRva == 0 && legVt != 0) {
            r.legacySwapChainVtableRva = legVt;
            r.legacyCheckIFlipRva = leg36;
        }
    }

    // Tier 3 CP4 structural verification (diagnostic only when Tier 1 GUID and Tier 2 PDB did not verify CP4):
    // Intentionally leaves deviceManagerRva/offDmCs/offDmVec at 0 so DwmHookResolutionHasCp4LiveEvict stays false
    // on unverified future builds (fail closed to passive CreatePixelShader fallback).
    if (branch == DwmHookBranch::Win11_25H2 && r.deviceManagerRva == 0u) {
        DwmHookResolution st;
        st.ddisplaySwapChainVtableRva = r.ddisplaySwapChainVtableRva;
        st.legacySwapChainVtableRva = r.legacySwapChainVtableRva;
        if (DiscoverCp4Structural(img, st)) {
            CopyCp4Fields(r, st, /*includeDeviceManager=*/false);
        }
    }

    r.tier = usedPdb ? DWM_RES_TIER_LOCAL_PDB : DWM_RES_TIER_AOB_STRUCTURAL;
    r.valid = (r.presentRva != 0);
    return r;
}

DwmIpaAuditResult AuditTargetCallerIpa(const DwmcoreImage& img, uint32_t targetRva)
{
    DwmIpaAuditResult out;
    if (!img.valid || targetRva == 0 || img.bytes.size() < 0x2000u) return out;

    // Locate .text section
    uint32_t lfanew = 0;
    std::memcpy(&lfanew, img.bytes.data() + 0x3C, 4);
    if ((size_t)lfanew + 24u > img.bytes.size()) return out;
    uint16_t numSec = 0, optSz = 0;
    std::memcpy(&numSec, img.bytes.data() + lfanew + 6, 2);
    std::memcpy(&optSz,  img.bytes.data() + lfanew + 20, 2);
    const size_t secTable = (size_t)lfanew + 24u + optSz;

    for (uint16_t s = 0; s < numSec; s++) {
        const size_t so = secTable + (size_t)s * 40u;
        if (so + 40u > img.bytes.size()) break;
        const char* sname = reinterpret_cast<const char*>(img.bytes.data() + so);
        uint32_t vsz = 0, vrva = 0;
        std::memcpy(&vsz, img.bytes.data() + so + 8, 4);
        std::memcpy(&vrva, img.bytes.data() + so + 12, 4);
        if (std::strncmp(sname, ".text", 5) != 0) continue;
        const size_t end = (std::min)((size_t)vrva + vsz, img.bytes.size());

        for (size_t pos = vrva; pos + 21u <= end; pos++) {
            if (img.bytes[pos] != 0xE8) continue;
            int32_t rel = 0;
            std::memcpy(&rel, img.bytes.data() + pos + 1, 4);
            if ((int64_t)pos + 5 + rel != (int64_t)targetRva) continue;
            out.totalCallers++;

            // Inspect the first 16 bytes immediately after the call for volatile-register reads before write:
            //   - `84 D2` (`test dl, dl`) -> reads RDX!
            //   - `41 83 B8 ...` / `49 8D 88 ...` (`cmp/lea [r8+disp]`) -> reads R8!
            //   - `F3 0F 10 41 ...` (`movss xmm0, [rcx+disp]`) -> reads RCX!
            const unsigned char* post = img.bytes.data() + pos + 5;
            bool reusesVol = false;
            for (int k = 0; k + 3 < 16; k++) {
                if (post[k] == 0x84 && post[k + 1] == 0xD2) { reusesVol = true; break; }
                if (post[k] == 0x41 && post[k + 1] == 0x83 && post[k + 2] == 0xB8) { reusesVol = true; break; }
                if (post[k] == 0xF3 && post[k + 1] == 0x0F && post[k + 2] == 0x10 && post[k + 3] == 0x41) { reusesVol = true; break; }
            }
            if (reusesVol) out.volatileReuseCallers++;
        }
    }
    return out;
}
