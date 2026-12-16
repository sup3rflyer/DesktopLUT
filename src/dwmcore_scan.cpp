// DesktopLUT - dwmcore_scan.cpp
// DwmHook.dll's dwmcore pattern scan, on a file read as data (dwmcore_scan.h). The loops below are copies of
// DllMain's (dwm_hook/dllmain.cpp, DLL_PROCESS_ATTACH): keep them in step.

#include "dwmcore_scan.h"
#include "dwm_symbol_resolver.h"
#include "../shared/dwm_hook_patterns.h"
#include "../shared/dwm_hook_scan.h"

#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace {

constexpr size_t kMaxImage = 256u * 1024u * 1024u;   // a sanity bound, far above any dwmcore

template <typename T>
bool ReadAt(const std::vector<unsigned char>& f, size_t off, T& out) {
    if (off > f.size() || f.size() - off < sizeof(T)) return false;
    memcpy(&out, f.data() + off, sizeof(T));
    return true;
}

// Shared AOB matcher (shared/dwm_hook_scan.h): true = MISMATCH ('?' matches anything).
bool AobMismatch(const unsigned char* buf, const unsigned char* pat, size_t len) {
    return dwm_scan::AobMismatch(buf, pat, len);
}

int32_t ReadI32(const std::vector<unsigned char>& img, size_t off) {
    int32_t v = 0;
    memcpy(&v, img.data() + off, sizeof(v));
    return v;
}

// The file's version: VS_FIXEDFILEINFO follows the key L"VS_VERSION_INFO" (padded to 32 bits) in the resource.
DwmcoreVersion FindFixedFileVersion(const std::vector<unsigned char>& img) {
    DwmcoreVersion v;
    static const wchar_t kKey[] = L"VS_VERSION_INFO";
    const size_t keyBytes = sizeof(kKey);
    for (size_t i = 0; i + keyBytes + 8 + sizeof(VS_FIXEDFILEINFO) <= img.size(); i += 2) {
        if (memcmp(img.data() + i, kKey, keyBytes) != 0) continue;
        size_t off = (i + keyBytes + 3) & ~(size_t)3;
        VS_FIXEDFILEINFO ffi;
        if (off + sizeof(ffi) > img.size()) break;
        memcpy(&ffi, img.data() + off, sizeof(ffi));
        if (ffi.dwSignature != 0xFEEF04BD) continue;
        v.major = HIWORD(ffi.dwFileVersionMS);
        v.minor = LOWORD(ffi.dwFileVersionMS);
        v.build = HIWORD(ffi.dwFileVersionLS);
        v.rev = LOWORD(ffi.dwFileVersionLS);
        v.valid = true;
        break;
    }
    return v;
}

// --- Shared registry-global derivation (shared/dwm_hook_scan.h) ---

bool DeriveRegistryGlobal(const std::vector<unsigned char>& img, const wchar_t* name, size_t nameBytes, size_t& out) {
    return dwm_scan::DeriveRegistryGlobalRva(
        img.data(), img.size(), reinterpret_cast<const unsigned char*>(name), nameBytes, out);
}

void ResolveDisableIndependentFlip(const std::vector<unsigned char>& img, size_t otm, DwmcoreScan& s) {
    static const wchar_t kOtmName[] = L"OverlayTestMode";
    static const wchar_t kDifName[] = L"DisableIndependentFlip";
    size_t otmByName = 0;
    if (!DeriveRegistryGlobal(img, kOtmName, sizeof(kOtmName), otmByName) || otmByName != otm) {
        s.disableIndependentFlipWhy = "name-derivation cross-check failed";
        return;
    }
    size_t dif = 0;
    if (!DeriveRegistryGlobal(img, kDifName, sizeof(kDifName), dif)) {
        s.disableIndependentFlipWhy = "value name not found";
        return;
    }
    const int64_t delta = (int64_t)dif - (int64_t)otm;
    const int64_t absDelta = delta < 0 ? -delta : delta;
    if (absDelta > 0x200 || (dif & 3) != 0) {   // the module base is 64 KB aligned: RVA alignment = address alignment
        s.disableIndependentFlipWhy = "implausible location";
        return;
    }
    const int32_t cur = ReadI32(img, dif);   // the file's initial value (DllMain reads the live registry value)
    if (cur != 0 && cur != 1) {
        s.disableIndependentFlipWhy = "non-boolean value";
        return;
    }
    s.disableIndependentFlipResolved = true;
    s.disableIndependentFlipRva = (uint32_t)dif;
}

void RecordHit(DwmcoreScan& s, DwmPattern p, size_t rva) {
    DwmPatternHit& h = s.hits[(int)p];
    h.matchCount++;
    if (h.matchCount == 1) {
        h.found = true;
        h.rva = (uint32_t)rva;
    } else {
        // Ambiguous (>1 match): fail closed, matching DllMain's uniqueness requirement.
        h.found = false;
        h.ambiguous = true;
        h.rva = 0;
    }
}

void Found(DwmcoreScan& s, DwmPattern p, size_t rva) {
    DwmPatternHit& h = s.hits[(int)p];
    h.matchCount = 1;
    h.found = true;
    h.ambiguous = false;
    h.rva = (uint32_t)rva;
}

void ParseCodeView(const std::vector<unsigned char>& img, const IMAGE_OPTIONAL_HEADER64& oh, DwmcoreImage& out) {
    if (oh.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG) return;
    const IMAGE_DATA_DIRECTORY& dir = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_DEBUG_DIRECTORY)) return;
    const size_t count = dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
    for (size_t i = 0; i < count; ++i) {
        IMAGE_DEBUG_DIRECTORY dbg;
        if (!ReadAt(img, (size_t)dir.VirtualAddress + i * sizeof(dbg), dbg)) break;
        if (dbg.Type != IMAGE_DEBUG_TYPE_CODEVIEW || dbg.SizeOfData < 24 || dbg.AddressOfRawData == 0) continue;
        const size_t off = (size_t)dbg.AddressOfRawData;
        if (off + 24 > img.size()) continue;
        if (memcmp(img.data() + off, "RSDS", 4) != 0) continue;
        memcpy(out.pdbGuid, img.data() + off + 4, 16);
        memcpy(&out.pdbAge, img.data() + off + 20, 4);
        const size_t nameMax = (std::min<size_t>)(img.size() - (off + 24), (size_t)dbg.SizeOfData - 24);
        const char* ns = reinterpret_cast<const char*>(img.data() + off + 24);
        size_t nlen = 0;
        while (nlen < nameMax && ns[nlen] != '\0') ++nlen;
        out.pdbName.assign(ns, nlen);
        out.hasCodeView = true;
        return;
    }
}

void MarkScanned(DwmcoreScan& s, std::initializer_list<DwmPattern> ps) {
    for (DwmPattern p : ps) s.hits[(int)p].scanned = true;
}

// 25H2: OverlaysEnabled's `cmp dword ptr [rip+disp32], 5` operand is OverlayTestMode (DllMain: rip_offset at +2,
// instruction length 7).
void ResolveOverlayTestMode(const std::vector<unsigned char>& img, size_t oe, DwmcoreScan& s) {
    const int64_t cand = (int64_t)oe + 7 + ReadI32(img, oe + 2);
    if (cand >= 0 && (uint64_t)cand < img.size()) {
        s.overlayTestModeResolved = true;
        s.overlayTestModeRva = (uint32_t)cand;
        ResolveDisableIndependentFlip(img, (size_t)cand, s);
    }
}

// --- The branch loops: copies of DllMain's ---

void Scan25h2(const std::vector<unsigned char>& img, DwmcoreScan& s) {
    using P = DwmPattern;
    MarkScanned(s, { P::Present, P::IsCandidateDirectFlipCompatible, P::OverlaysEnabled,
                     P::CWindowContext_IsCandidateDirectFlipCompatible, P::CCompSwapChain_IsCandidateDirectFlipCompatible,
                     P::CCompVisual_IsCandidateForPromotion, P::COverlayContext_IsDirectFlipSupportedOnTarget,
                     P::CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible });
    const size_t size = img.size();
    if (size < sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2) return;
    // Full-image scan with uniqueness check (mirrors DllMain): no premature break that could skip secondary hooks.
    for (size_t i = 0; i < size; i++) {
        const unsigned char* a = img.data() + i;
        const size_t left = size - i;
        if (sizeof COverlayContext_Present_bytes_w11_25h2 <= left &&
            !AobMismatch(a, COverlayContext_Present_bytes_w11_25h2, sizeof COverlayContext_Present_bytes_w11_25h2))
            RecordHit(s, P::Present, i);
        // Note: COverlayContext_IsCandidateDirectFlipCompatible (27 B) is an exact prefix of
        // CCompSwapChain_IsCandidateDirectFlipCompatible (30 B); match CCompSwapChain first so a
        // CCompSwapChain hit does not make COverlayContext_IsCandidateDirectFlipCompatible ambiguous.
        bool isCompSc = false;
        if (sizeof CCompSwapChain_IsCandidateDirectFlipCompatible_bytes_w11_25h2 <= left &&
            !AobMismatch(a, CCompSwapChain_IsCandidateDirectFlipCompatible_bytes_w11_25h2,
                         sizeof CCompSwapChain_IsCandidateDirectFlipCompatible_bytes_w11_25h2)) {
            isCompSc = true;
            RecordHit(s, P::CCompSwapChain_IsCandidateDirectFlipCompatible, i);
        }
        if (!isCompSc && sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_25h2 <= left &&
            !AobMismatch(a, COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_25h2,
                         sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_25h2))
            RecordHit(s, P::IsCandidateDirectFlipCompatible, i);
        if (sizeof CWindowContext_IsCandidateDirectFlipCompatible_bytes_w11_25h2 <= left &&
            !AobMismatch(a, CWindowContext_IsCandidateDirectFlipCompatible_bytes_w11_25h2,
                         sizeof CWindowContext_IsCandidateDirectFlipCompatible_bytes_w11_25h2))
            RecordHit(s, P::CWindowContext_IsCandidateDirectFlipCompatible, i);
        if (sizeof CCompVisual_IsCandidateForPromotion_bytes_w11_25h2 <= left &&
            !AobMismatch(a, CCompVisual_IsCandidateForPromotion_bytes_w11_25h2,
                         sizeof CCompVisual_IsCandidateForPromotion_bytes_w11_25h2))
            RecordHit(s, P::CCompVisual_IsCandidateForPromotion, i);
        if (sizeof COverlayContext_IsDirectFlipSupportedOnTarget_bytes_w11_25h2 <= left &&
            !AobMismatch(a, COverlayContext_IsDirectFlipSupportedOnTarget_bytes_w11_25h2,
                         sizeof COverlayContext_IsDirectFlipSupportedOnTarget_bytes_w11_25h2))
            RecordHit(s, P::COverlayContext_IsDirectFlipSupportedOnTarget, i);
        if (sizeof CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_bytes_w11_25h2 <= left &&
            !AobMismatch(a, CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_bytes_w11_25h2,
                         sizeof CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_bytes_w11_25h2))
            RecordHit(s, P::CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible, i);
        if (sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2 <= left &&
            !AobMismatch(a, COverlayContext_OverlaysEnabled_bytes_w11_25h2,
                         sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2))
            RecordHit(s, P::OverlaysEnabled, i);
    }
    if (s.Hit(P::OverlaysEnabled).found)
        ResolveOverlayTestMode(img, s.Hit(P::OverlaysEnabled).rva, s);
}

void Scan24h2(const std::vector<unsigned char>& img, DwmcoreScan& s) {
    using P = DwmPattern;
    MarkScanned(s, { P::Present, P::IsCandidateDirectFlipCompatible, P::OverlaysEnabled });
    const size_t size = img.size();
    if (size < sizeof COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2) return;
    bool havePresent = false;
    bool haveOvEn = false;
    uint32_t ovEnRva = 0;
    bool ovEnAmbiguous = false;
    for (size_t i = 0; i < size; i++) {
        const unsigned char* a = img.data() + i;
        const size_t left = size - i;
        // 24H2 Present is a 6-byte prologue: preserve first-match semantics (mirrors DllMain).
        if (!havePresent && sizeof COverlayContext_Present_bytes_w11_24h2 <= left &&
            !AobMismatch(a, COverlayContext_Present_bytes_w11_24h2, sizeof COverlayContext_Present_bytes_w11_24h2)) {
            Found(s, P::Present, i);
            havePresent = true;
        }
        if (sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_24h2 <= left &&
            !AobMismatch(a, COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_24h2,
                         sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_24h2))
            RecordHit(s, P::IsCandidateDirectFlipCompatible, i);
        // Deduplicate relative CALL sites by resolved target RVA (mirrors DllMain).
        if (sizeof COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2 <= left &&
            !AobMismatch(a, COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2,
                         sizeof COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2)) {
            const int64_t tgt = (int64_t)i + 5 + ReadI32(img, i + 1);
            if (tgt >= 0 && (uint64_t)tgt < size) {
                if (!haveOvEn) { haveOvEn = true; ovEnRva = (uint32_t)tgt; }
                else if (ovEnRva != (uint32_t)tgt) ovEnAmbiguous = true;
            }
        }
    }
    if (haveOvEn) {
        if (!ovEnAmbiguous) {
            Found(s, P::OverlaysEnabled, ovEnRva);
        } else {
            DwmPatternHit& h = s.hits[(int)P::OverlaysEnabled];
            h.found = false;
            h.ambiguous = true;
            h.matchCount = 2;
        }
    }
}

void ScanWin11(const std::vector<unsigned char>& img, DwmcoreScan& s) {
    using P = DwmPattern;
    MarkScanned(s, { P::Present, P::IsCandidateDirectFlipCompatible, P::OverlaysEnabled });
    const size_t size = img.size();
    if (size < sizeof COverlayContext_OverlaysEnabled_bytes_w11) return;
    bool haveOvEn = false;
    for (size_t i = 0; i < size; i++) {
        const unsigned char* a = img.data() + i;
        const size_t left = size - i;
        if (sizeof COverlayContext_Present_bytes_w11 <= left &&
            !AobMismatch(a, COverlayContext_Present_bytes_w11, sizeof COverlayContext_Present_bytes_w11))
            RecordHit(s, P::Present, i);
        if (sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11 <= left &&
            !AobMismatch(a, COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11,
                         sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11))
            RecordHit(s, P::IsCandidateDirectFlipCompatible, i);
        // Pre-24H2 Win11 OverlaysEnabled has only 4 fixed bytes: preserve first-match semantics (mirrors DllMain).
        if (!haveOvEn && sizeof COverlayContext_OverlaysEnabled_bytes_w11 <= left &&
            !AobMismatch(a, COverlayContext_OverlaysEnabled_bytes_w11, sizeof COverlayContext_OverlaysEnabled_bytes_w11)) {
            Found(s, P::OverlaysEnabled, i);
            haveOvEn = true;
        }
    }
}

void ScanWin10(const std::vector<unsigned char>& img, DwmcoreScan& s) {
    using P = DwmPattern;
    MarkScanned(s, { P::Present, P::IsCandidateDirectFlipCompatible, P::OverlaysEnabled });
    const size_t size = img.size();
    if (size < sizeof(COverlayContext_Present_bytes)) return;
    auto miss = [&](P p) { return !s.Hit(p).found; };
    int found = 0;   // DllMain: a function-static counter (first injection into a dwm.exe)
    for (size_t i = 0; i <= size - sizeof(COverlayContext_Present_bytes); i++) {
        const unsigned char* a = img.data() + i;
        // DllMain compares with memcmp near the image end without a length guard; stay inside the buffer here.
        const size_t left = size - i;
        if (miss(P::Present) && sizeof(COverlayContext_Present_bytes) <= left &&
            !memcmp(a, COverlayContext_Present_bytes, sizeof(COverlayContext_Present_bytes)))
            Found(s, P::Present, i);
        else if (miss(P::IsCandidateDirectFlipCompatible) &&
                 sizeof(COverlayContext_IsCandidateDirectFlipCompatbile_bytes) <= left &&
                 !memcmp(a, COverlayContext_IsCandidateDirectFlipCompatbile_bytes,
                         sizeof(COverlayContext_IsCandidateDirectFlipCompatbile_bytes))) {
            if (++found == 2) Found(s, P::IsCandidateDirectFlipCompatible, i - 0xa);
        } else if (miss(P::OverlaysEnabled) && sizeof(COverlayContext_OverlaysEnabled_bytes) <= left &&
                   !memcmp(a, COverlayContext_OverlaysEnabled_bytes, sizeof(COverlayContext_OverlaysEnabled_bytes)))
            Found(s, P::OverlaysEnabled, i - 0x7);
        if (!miss(P::Present) && !miss(P::IsCandidateDirectFlipCompatible) && !miss(P::OverlaysEnabled)) break;
    }
}

}  // namespace

const char* DwmPatternName(DwmPattern p) {
    switch (p) {
    case DwmPattern::Present: return "COverlayContext::Present";
    case DwmPattern::IsCandidateDirectFlipCompatible: return "COverlayContext::IsCandidateDirectFlipCompatible";
    case DwmPattern::OverlaysEnabled: return "COverlayContext::OverlaysEnabled";
    case DwmPattern::CWindowContext_IsCandidateDirectFlipCompatible: return "CWindowContext::IsCandidateDirectFlipCompatible";
    case DwmPattern::CCompSwapChain_IsCandidateDirectFlipCompatible: return "CCompSwapChain::IsCandidateDirectFlipCompatible";
    case DwmPattern::CCompVisual_IsCandidateForPromotion: return "CCompVisual::IsCandidateForPromotion";
    case DwmPattern::COverlayContext_IsDirectFlipSupportedOnTarget: return "COverlayContext::IsDirectFlipSupportedOnTarget";
    case DwmPattern::CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible:
        return "CGlobalCompositionSurfaceInfo::IsAdvancedDirectFlipCompatible";
    case DwmPattern::Count: break;
    }
    return "?";
}

bool LoadDwmcoreImage(const std::wstring& path, DwmcoreImage& out) {
    out = DwmcoreImage();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { out.error = "cannot open the file"; return false; }
    LARGE_INTEGER sz = {};
    std::vector<unsigned char> file;
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && (uint64_t)sz.QuadPart <= kMaxImage;
    if (ok) {
        file.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        size_t done = 0;
        while (ok && done < file.size()) {
            const DWORD want = (DWORD)(std::min<size_t>)(file.size() - done, 1u << 24);
            ok = ReadFile(h, file.data() + done, want, &got, nullptr) && got > 0;
            done += got;
        }
    }
    CloseHandle(h);
    if (!ok) { out.error = "cannot read the file"; return false; }

    IMAGE_DOS_HEADER dos;
    if (!ReadAt(file, 0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        out.error = "not a PE file"; return false;
    }
    const size_t nt = (size_t)dos.e_lfanew;
    DWORD sig = 0;
    IMAGE_FILE_HEADER fh;
    if (!ReadAt(file, nt, sig) || sig != IMAGE_NT_SIGNATURE || !ReadAt(file, nt + 4, fh)) {
        out.error = "not a PE file"; return false;
    }
    const size_t opt = nt + 4 + sizeof(IMAGE_FILE_HEADER);
    IMAGE_OPTIONAL_HEADER64 oh;
    if (fh.SizeOfOptionalHeader < sizeof(oh) || !ReadAt(file, opt, oh) || oh.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        out.error = "not a 64-bit PE image"; return false;
    }
    if (oh.SizeOfImage == 0 || oh.SizeOfImage > kMaxImage || oh.SizeOfHeaders > oh.SizeOfImage) {
        out.error = "implausible image size"; return false;
    }
    out.bytes.assign(oh.SizeOfImage, 0);
    memcpy(out.bytes.data(), file.data(), (std::min<size_t>)(oh.SizeOfHeaders, file.size()));
    const size_t secs = opt + fh.SizeOfOptionalHeader;
    for (WORD k = 0; k < fh.NumberOfSections; ++k) {
        IMAGE_SECTION_HEADER sh;
        if (!ReadAt(file, secs + (size_t)k * sizeof(sh), sh)) { out.error = "truncated section table"; return false; }
        size_t n = sh.SizeOfRawData;
        if (sh.Misc.VirtualSize != 0 && sh.Misc.VirtualSize < n) n = sh.Misc.VirtualSize;
        if (sh.PointerToRawData > file.size()) continue;
        n = (std::min<size_t>)(n, file.size() - sh.PointerToRawData);
        if (sh.VirtualAddress >= out.bytes.size()) continue;
        n = (std::min<size_t>)(n, out.bytes.size() - sh.VirtualAddress);
        memcpy(out.bytes.data() + sh.VirtualAddress, file.data() + sh.PointerToRawData, n);
    }
    out.imageBase = oh.ImageBase;
    out.timeDateStamp = fh.TimeDateStamp;
    out.sizeOfImage = oh.SizeOfImage;
    ParseCodeView(out.bytes, oh, out);
    out.version = FindFixedFileVersion(out.bytes);
    out.valid = true;
    return true;
}

namespace {

struct RemoteDwmcoreHeader {
    const unsigned char* remoteBase = nullptr;
    uint32_t sizeOfImage = 0;
    uint32_t timeDateStamp = 0;
    uint32_t pdbAge = 0;
    bool hasCodeView = false;
    uint8_t pdbGuid[16] = {};
    std::string pdbName;
    IMAGE_FILE_HEADER fh = {};
    IMAGE_OPTIONAL_HEADER64 oh = {};
    size_t secsOffset = 0;
    std::vector<unsigned char> headers;
};

// Lightweight remote read: enumerates dwmcore.dll (growing the module list dynamically) and reads ONLY
// its PE headers + Debug/CodeView RSDS record so cached live pre-flights never bulk-read 4+ MB of sections.
bool ReadRemoteDwmcoreHeader(HANDLE hProc, RemoteDwmcoreHeader& hdr, std::string& errOut) {
    hdr = RemoteDwmcoreHeader();
    if (!hProc) { errOut = "no process handle"; return false; }

    std::vector<HMODULE> mods(512, nullptr);
    DWORD needed = 0;
    for (int tries = 0; tries < 3; ++tries) {
        if (!EnumProcessModulesEx(hProc, mods.data(), (DWORD)(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_64BIT)) {
            errOut = "EnumProcessModulesEx failed";
            return false;
        }
        if (needed <= mods.size() * sizeof(HMODULE)) break;
        mods.resize((needed / sizeof(HMODULE)) + 64u, nullptr);
    }
    const DWORD count = (std::min<DWORD>)(needed / sizeof(HMODULE), (DWORD)mods.size());
    HMODULE dwmcoreMod = nullptr;
    for (DWORD i = 0; i < count; ++i) {
        wchar_t baseName[MAX_PATH] = {};
        if (GetModuleBaseNameW(hProc, mods[i], baseName, _countof(baseName)) &&
            _wcsicmp(baseName, L"dwmcore.dll") == 0) {
            dwmcoreMod = mods[i];
            break;
        }
    }
    if (!dwmcoreMod) { errOut = "dwmcore.dll not loaded in process"; return false; }

    MODULEINFO mi = {};
    if (!GetModuleInformation(hProc, dwmcoreMod, &mi, sizeof(mi)) || mi.SizeOfImage == 0 || mi.SizeOfImage > kMaxImage) {
        errOut = "GetModuleInformation failed";
        return false;
    }
    hdr.remoteBase = static_cast<const unsigned char*>(mi.lpBaseOfDll);
    hdr.sizeOfImage = mi.SizeOfImage;

    const size_t hdrInit = (std::min<size_t>)(4096u, mi.SizeOfImage);
    hdr.headers.assign(hdrInit, 0);
    SIZE_T got = 0;
    if (!ReadProcessMemory(hProc, hdr.remoteBase, hdr.headers.data(), hdrInit, &got) || got < sizeof(IMAGE_DOS_HEADER)) {
        errOut = "cannot read remote PE header";
        return false;
    }
    IMAGE_DOS_HEADER dos;
    if (!ReadAt(hdr.headers, 0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        errOut = "not a PE image";
        return false;
    }
    const size_t nt = (size_t)dos.e_lfanew;
    DWORD sig = 0;
    if (!ReadAt(hdr.headers, nt, sig) || sig != IMAGE_NT_SIGNATURE || !ReadAt(hdr.headers, nt + 4, hdr.fh)) {
        errOut = "not a PE image";
        return false;
    }
    const size_t opt = nt + 4 + sizeof(IMAGE_FILE_HEADER);
    if (hdr.fh.SizeOfOptionalHeader < sizeof(hdr.oh) || !ReadAt(hdr.headers, opt, hdr.oh) ||
        hdr.oh.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        errOut = "not a 64-bit PE image";
        return false;
    }
    hdr.secsOffset = opt + hdr.fh.SizeOfOptionalHeader;
    if (hdr.oh.SizeOfHeaders > hdrInit && hdr.oh.SizeOfHeaders <= mi.SizeOfImage && hdr.oh.SizeOfHeaders <= 65536u) {
        hdr.headers.assign(hdr.oh.SizeOfHeaders, 0);
        if (!ReadProcessMemory(hProc, hdr.remoteBase, hdr.headers.data(), hdr.oh.SizeOfHeaders, &got) ||
            got < hdr.secsOffset) {
            errOut = "cannot read remote section headers";
            return false;
        }
    }
    hdr.timeDateStamp = hdr.fh.TimeDateStamp;

    // Read only the Debug directory + RSDS payload remotely so cache lookup requires zero bulk section reads.
    if (hdr.oh.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_DEBUG) {
        const IMAGE_DATA_DIRECTORY& dir = hdr.oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        if (dir.VirtualAddress != 0 && dir.Size >= sizeof(IMAGE_DEBUG_DIRECTORY) &&
            (size_t)dir.VirtualAddress + dir.Size <= mi.SizeOfImage && dir.Size <= 4096u) {
            std::vector<unsigned char> dbgBuf(dir.Size, 0);
            SIZE_T dbgGot = 0;
            if (ReadProcessMemory(hProc, hdr.remoteBase + dir.VirtualAddress, dbgBuf.data(), dbgBuf.size(), &dbgGot) &&
                dbgGot >= sizeof(IMAGE_DEBUG_DIRECTORY)) {
                const size_t nDbg = dbgGot / sizeof(IMAGE_DEBUG_DIRECTORY);
                for (size_t i = 0; i < nDbg; ++i) {
                    IMAGE_DEBUG_DIRECTORY dbg;
                    memcpy(&dbg, dbgBuf.data() + i * sizeof(dbg), sizeof(dbg));
                    if (dbg.Type != IMAGE_DEBUG_TYPE_CODEVIEW || dbg.SizeOfData < 24 || dbg.SizeOfData > 512 ||
                        dbg.AddressOfRawData == 0 || (size_t)dbg.AddressOfRawData + dbg.SizeOfData > mi.SizeOfImage)
                        continue;
                    std::vector<unsigned char> cv(dbg.SizeOfData, 0);
                    SIZE_T cvGot = 0;
                    if (ReadProcessMemory(hProc, hdr.remoteBase + dbg.AddressOfRawData, cv.data(), cv.size(), &cvGot) &&
                        cvGot >= 24 && memcmp(cv.data(), "RSDS", 4) == 0) {
                        memcpy(hdr.pdbGuid, cv.data() + 4, 16);
                        memcpy(&hdr.pdbAge, cv.data() + 20, 4);
                        const char* ns = reinterpret_cast<const char*>(cv.data() + 24);
                        size_t nlen = 0;
                        while (nlen < cvGot - 24 && ns[nlen] != '\0') ++nlen;
                        hdr.pdbName.assign(ns, nlen);
                        hdr.hasCodeView = true;
                        break;
                    }
                }
            }
        }
    }
    return true;
}

bool ReadRemoteDwmcoreSections(HANDLE hProc, const RemoteDwmcoreHeader& hdr, DwmcoreImage& out) {
    out = DwmcoreImage();
    out.bytes.assign(hdr.sizeOfImage, 0);
    const size_t hdrCopy = (std::min<size_t>)(hdr.headers.size(), out.bytes.size());
    memcpy(out.bytes.data(), hdr.headers.data(), hdrCopy);

    bool anyCodeSection = false;
    for (WORD k = 0; k < hdr.fh.NumberOfSections; ++k) {
        IMAGE_SECTION_HEADER sh;
        if (!ReadAt(hdr.headers, hdr.secsOffset + (size_t)k * sizeof(sh), sh)) break;
        if (sh.VirtualAddress >= out.bytes.size()) continue;
        size_t secSize = sh.Misc.VirtualSize ? sh.Misc.VirtualSize : sh.SizeOfRawData;
        secSize = (std::min<size_t>)(secSize, out.bytes.size() - sh.VirtualAddress);
        const bool isCode = (sh.Characteristics & (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE)) != 0;
        // Require every mapped code page (up to min(VirtualSize, SizeOfRawData)) to read cleanly so a
        // mid-restart dwm.exe cannot hand back zeroed .text and poison the live pre-flight cache.
        const size_t requiredCodeBytes = isCode
            ? (std::min<size_t>)(secSize, (size_t)sh.SizeOfRawData) : 0u;
        if (isCode && requiredCodeBytes > 0) anyCodeSection = true;

        for (size_t pos = 0; pos < secSize; pos += 65536u) {
            const size_t chunk = (std::min<size_t>)(65536u, secSize - pos);
            SIZE_T readBytes = 0;
            if (!ReadProcessMemory(hProc, hdr.remoteBase + sh.VirtualAddress + pos,
                                   out.bytes.data() + sh.VirtualAddress + pos, chunk, &readBytes) ||
                readBytes < chunk) {
                for (size_t pg = 0; pg < chunk; pg += 4096u) {
                    const size_t pgLen = (std::min<size_t>)(4096u, chunk - pg);
                    SIZE_T pgGot = 0;
                    const bool pgOk = ReadProcessMemory(hProc, hdr.remoteBase + sh.VirtualAddress + pos + pg,
                                                        out.bytes.data() + sh.VirtualAddress + pos + pg, pgLen, &pgGot) &&
                                      pgGot == pgLen;
                    if (!pgOk && isCode && (pos + pg) < requiredCodeBytes) {
                        out.bytes.clear();
                        out.error = "remote code section read failed (process exited/restarted)";
                        return false;
                    }
                }
            }
        }
    }
    if (!anyCodeSection) {
        out.bytes.clear();
        out.error = "no readable code section in remote dwmcore.dll";
        return false;
    }
    out.imageBase = (uint64_t)(uintptr_t)hdr.remoteBase;
    out.timeDateStamp = hdr.timeDateStamp;
    out.sizeOfImage = hdr.sizeOfImage;
    out.hasCodeView = hdr.hasCodeView;
    memcpy(out.pdbGuid, hdr.pdbGuid, 16);
    out.pdbAge = hdr.pdbAge;
    out.pdbName = hdr.pdbName;
    if (!out.hasCodeView) ParseCodeView(out.bytes, hdr.oh, out);
    out.version = FindFixedFileVersion(out.bytes);
    out.valid = true;
    return true;
}

}  // namespace

bool LoadDwmcoreImageFromProcess(void* hDwmProcess, DwmcoreImage& out) {
    out = DwmcoreImage();
    HANDLE hProc = static_cast<HANDLE>(hDwmProcess);
    RemoteDwmcoreHeader hdr;
    if (!ReadRemoteDwmcoreHeader(hProc, hdr, out.error)) return false;
    return ReadRemoteDwmcoreSections(hProc, hdr, out);
}

DwmcoreScan ScanDwmcoreBranch(const DwmcoreImage& img, DwmHookBranch branch) {
    DwmcoreScan s;
    s.branch = branch;
    if (!img.valid) return s;
    switch (branch) {
    case DwmHookBranch::Win11_25H2: Scan25h2(img.bytes, s); break;
    case DwmHookBranch::Win11_24H2: Scan24h2(img.bytes, s); break;
    case DwmHookBranch::Win11:      ScanWin11(img.bytes, s); break;
    case DwmHookBranch::Win10:      ScanWin10(img.bytes, s); break;
    }
    return s;
}

// A copy of DllMain's Dwmcore25h2AnchorsResolve (the 24H2-build path choice): both patterns unique (count == 1),
// OverlaysEnabled's OverlayTestMode operand inside the image.
bool Dwmcore25h2AnchorsResolve(const DwmcoreImage& img) {
    if (!img.valid) return false;
    const std::vector<unsigned char>& b = img.bytes;
    const size_t size = b.size();
    int cPresent = 0, cOverlays = 0;
    bool otmOk = false;
    for (size_t i = 0; i < size; i++) {
        const unsigned char* a = b.data() + i;
        const size_t left = size - i;
        if (sizeof COverlayContext_Present_bytes_w11_25h2 <= left &&
            !AobMismatch(a, COverlayContext_Present_bytes_w11_25h2, sizeof COverlayContext_Present_bytes_w11_25h2))
            cPresent++;
        if (sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2 <= left &&
            !AobMismatch(a, COverlayContext_OverlaysEnabled_bytes_w11_25h2, sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2)) {
            cOverlays++;
            const int64_t otm = (int64_t)i + 7 + ReadI32(b, i + 2);
            if (otm >= 0 && (uint64_t)otm < size) otmOk = true;
        }
    }
    return cPresent == 1 && cOverlays == 1 && otmOk;
}

DwmHookBranch DwmHookBranchFor(uint32_t osBuild, const DwmcoreImage* img) {
    const DwmHookBranch byOs = DwmHookBranchForOsBuild(osBuild);
    if (byOs == DwmHookBranch::Win11_24H2 && img && img->valid && Dwmcore25h2AnchorsResolve(*img))
        return DwmHookBranch::Win11_25H2;
    return byOs;
}

DwmHookPreflight PreflightDwmcore(uint32_t osBuild, const DwmcoreImage& img) {
    DwmHookPreflight p;
    p.branch = DwmHookBranchFor(osBuild, &img);
    if (!img.valid) {   // nothing to judge by: the DLL decides, as before
        p.error = img.error.empty() ? "no image" : img.error;
        return p;
    }
    p.ran = true;
    const DwmcoreScan s = ScanDwmcoreBranch(img, p.branch);
    auto need = [&](DwmPattern pat) { if (!s.Hit(pat).found) p.missing.push_back(pat); };
    need(DwmPattern::Present);
    need(DwmPattern::OverlaysEnabled);
    if (p.branch == DwmHookBranch::Win11_25H2) {
        // OverlaysEnabled found but its OverlayTestMode operand outside the image: DllMain patches nothing of it.
        if (s.Hit(DwmPattern::OverlaysEnabled).found && !s.overlayTestModeResolved)
            p.missing.push_back(DwmPattern::OverlaysEnabled);
    } else {
        need(DwmPattern::IsCandidateDirectFlipCompatible);
        // 24H2: the call target DllMain hooks must lie inside the image.
        const DwmPatternHit& oe = s.Hit(DwmPattern::OverlaysEnabled);
        if (oe.found && oe.rva >= img.bytes.size()) p.missing.push_back(DwmPattern::OverlaysEnabled);
    }
    p.ok = p.missing.empty();
    return p;
}

const DwmHookPreflight& DwmHookPreflightCheck() {
    static const DwmHookPreflight s = [] {
        LARGE_INTEGER f = {}, t0 = {}, t1 = {};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        DwmHookPreflight p;
        wchar_t sys[MAX_PATH] = {};
        const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
        DwmcoreImage img;
        if (n > 0 && n < MAX_PATH) LoadDwmcoreImage(std::wstring(sys) + L"\\dwmcore.dll", img);
        p = PreflightDwmcore(DwmHookBuildCheck().osBuild, img);
        QueryPerformanceCounter(&t1);
        p.scanMs = f.QuadPart ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart) : 0.0;
        return p;
    }();
    return s;
}

DwmHookPreflight DwmHookPreflightForProcess(void* hDwmProcess) {
    LARGE_INTEGER f = {}, t0 = {}, t1 = {};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);

    // Lightweight identity read first: check cache before bulk-reading ~4 MB of sections.
    RemoteDwmcoreHeader hdr;
    std::string hdrErr;
    if (!ReadRemoteDwmcoreHeader(static_cast<HANDLE>(hDwmProcess), hdr, hdrErr))
        return DwmHookPreflightCheck();   // fallback to on-disk scan when remote read unavailable

    struct CacheKey {
        uint32_t ts = 0;
        uint32_t sz = 0;
        uint32_t age = 0;
        bool hasCv = false;
        uint8_t guid[16] = {};
        bool operator==(const CacheKey& o) const {
            return ts == o.ts && sz == o.sz && age == o.age && hasCv == o.hasCv && memcmp(guid, o.guid, 16) == 0;
        }
    };
    static std::mutex s_cacheMu;
    static bool s_hasCached = false;
    static CacheKey s_cachedKey;
    static DwmHookPreflight s_cachedResult;

    CacheKey key;
    key.ts = hdr.timeDateStamp;
    key.sz = hdr.sizeOfImage;
    key.age = hdr.pdbAge;
    key.hasCv = hdr.hasCodeView;
    memcpy(key.guid, hdr.pdbGuid, 16);
    {
        std::lock_guard<std::mutex> g(s_cacheMu);
        if (s_hasCached && s_cachedKey == key) return s_cachedResult;
    }

    DwmcoreImage img;
    if (!ReadRemoteDwmcoreSections(static_cast<HANDLE>(hDwmProcess), hdr, img))
        return DwmHookPreflightCheck();   // partial/failed remote read: NEVER cache !ok

    DwmHookPreflight p = PreflightDwmcore(DwmHookBuildCheck().osBuild, img);
    QueryPerformanceCounter(&t1);
    p.scanMs = f.QuadPart ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart) : 0.0;
    // Cache only when code sections read completely; do not cache a failure if another process patched live code
    // temporarily (only cache positive results so an unpatched restart immediately succeeds).
    if (p.ok) {
        std::lock_guard<std::mutex> g(s_cacheMu);
        s_cachedKey = key;
        s_cachedResult = p;
        s_hasCached = true;
    }
    return p;
}

std::wstring DwmHookPreflightReason(const DwmHookPreflight& p) {
    if (p.ok) return {};
    std::wstring r = L"This Windows update moved what the DWM hook needs in the desktop compositor (dwmcore.dll), so "
                     L"DesktopLUT did not inject it. Not found:";
    for (DwmPattern m : p.missing) {
        const char* name = DwmPatternName(m);
        r += L"\n  ";
        while (*name) r += (wchar_t)(unsigned char)*name++;
    }
    return r;
}

std::string FormatDwmcoreCp4Summary(const DwmcoreImage& img, uint32_t osBuild,
                                    const std::wstring& localSymbolCacheDir) {
    if (!img.valid) return "  CP4 live-evict audit: invalid image\n";
    const DwmHookResolution res = ResolveDwmcoreSymbols(img, osBuild, localSymbolCacheDir);
    DwmHookResolution st;
    const bool structOk = DiscoverCp4Structural(img, st);
    const bool liveReady = DwmHookResolutionHasCp4LiveEvict(res);

    const char* tierName = "none";
    if (res.tier == DWM_RES_TIER_KNOWN_GUID) tierName = "Tier 1 (GUID)";
    else if (res.tier == DWM_RES_TIER_LOCAL_PDB) tierName = "Tier 2 (PDB)";
    else if (res.tier == DWM_RES_TIER_AOB_STRUCTURAL) tierName = "Tier 3 (structural)";

    char buf[1024];
    snprintf(buf, sizeof(buf),
        "  CP4 live-evict audit [%s, liveEvict=%s, structural=%s]:\n"
        "    RVAs: g_DeviceManager=0x%X CD3DPixelShader::vt=0x%X CLinkedShader::vt=0x%X\n"
        "          LinkedTable::vt=0x%X CD3DResourceManager::vt=0x%X DestroyResource=0x%X GetDevice=0x%X\n"
        "    Offs: dmCs=0x%X dmVec=0x%X devD3d11=0x%X devLost=0x%X devResMgr=0x%X\n"
        "          rmList=0x%X rmDev=0x%X resMgr=0x%X resNotif=0x%X resList=0x%X resValid=0x%X resPs=0x%X\n"
        "          linkedBlob=0x%X tableInLinked=0x%X\n",
        tierName, liveReady ? "READY" : "PASSIVE_ONLY", structOk ? "ok" : "fail",
        res.deviceManagerRva, res.cd3dPixelShaderVtableRva, res.linkedShaderVtableRva,
        res.linkedShaderTableVtableRva, res.resMgrVtableRva, res.resMgrDestroyResourceRva, res.swapChainGetDeviceRva,
        res.offDmCs, res.offDmVec, res.offDevD3d11, res.offDevLost, res.offDevResMgr,
        res.offResMgrList, res.offResMgrDev, res.offResMgrBackptr, res.offResNotifiers, res.offResListEntry,
        res.offResValid, res.offResD3dPs, res.offLinkedBlob, res.offTableInLinked);
    return std::string(buf);
}
