// DesktopLUT - shared/dwm_hook_scan.h
// Shared low-level binary scan helpers used by BOTH DwmHook.dll (in-process dwmcore scan)
// and DesktopLUT.exe (offline/pre-flight dwmcore scan in src/dwmcore_scan.cpp).
// Header-only, zero heap allocation, zero C++ destructors — safe inside SEH __try/__except blocks.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dwm_scan {

// Window (in bytes) after the name-string lea in which the storing instruction
// must appear. Generous enough to clear the argument setup and the call, tight
// enough that it cannot wander into an unrelated store.
constexpr size_t kRegistryStoreWindow = 0x80;

// True = MISMATCH ('?' / 0x3F in the pattern matches any byte).
inline bool AobMismatch(const unsigned char* buf, const unsigned char* pat, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] != pat[i] && pat[i] != '?') return true;
    }
    return false;
}

inline const unsigned char* FindBytes(const unsigned char* hay, size_t haySize,
                                      const unsigned char* pat, size_t patLen) {
    if (!hay || !pat || patLen == 0 || haySize < patLen) return nullptr;
    const unsigned char first = pat[0];
    for (size_t i = 0; i + patLen <= haySize; ++i) {
        if (hay[i] != first) continue;
        size_t k = 1;
        for (; k < patLen; ++k) {
            if (hay[i + k] != pat[k]) break;
        }
        if (k == patLen) return hay + i;
    }
    return nullptr;
}

// Resolve a registry-backed dwmcore int global by its UTF-16LE value name (including NUL):
//   lea r8, [rip + <name>]          ; 48/4C 8D /r  mod=00 rm=101
//   ... (within kRegistryStoreWindow bytes) ...
//   mov dword ptr [rip + <global>], reg ; 89 /r    mod=00 rm=101
// Writes the RVA (offset from modBase) to `outRva` on success.
inline bool DeriveRegistryGlobalRva(const unsigned char* modBase, size_t modSize,
                                    const unsigned char* nameUtf16, size_t nameBytes,
                                    size_t& outRva) {
    const unsigned char* str = FindBytes(modBase, modSize, nameUtf16, nameBytes);
    if (!str) return false;
    const size_t strRva = static_cast<size_t>(str - modBase);

    for (size_t i = 0; i + 7 <= modSize; ++i) {
        const unsigned char* p = modBase + i;
        if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != 0x8D || (p[2] & 0xC7) != 0x05)
            continue;
        int32_t disp = 0;
        std::memcpy(&disp, p + 3, sizeof(disp));
        if (static_cast<int64_t>(i) + 7 + disp != static_cast<int64_t>(strRva))
            continue;

        size_t q = i + 7;
        size_t lim = q + kRegistryStoreWindow;
        if (lim > modSize - 6) lim = modSize - 6;
        for (; q < lim; ++q) {
            if (modBase[q] != 0x89 || (modBase[q + 1] & 0xC7) != 0x05) continue;
            int32_t storeDisp = 0;
            std::memcpy(&storeDisp, modBase + q + 2, sizeof(storeDisp));
            const int64_t tgt = static_cast<int64_t>(q) + 6 + storeDisp;
            if (tgt >= 0 && static_cast<uint64_t>(tgt) + sizeof(int32_t) <= modSize) {
                outRva = static_cast<size_t>(tgt);
                return true;
            }
            break;
        }
    }
    return false;
}

}  // namespace dwm_scan
