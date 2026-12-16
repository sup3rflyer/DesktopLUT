// DesktopLUT - dwm_symbol_resolver.h
// Host-side 3-tier self-healing symbol resolver for dwmcore.dll:
//   Tier 1: Built-in CodeView RSDS GUID table of verified Windows builds (instant, offline, exact).
//   Tier 2: Optional local cached PDB lookup via dynamically-loaded dbghelp.dll
//           (%ProgramData%\DesktopLUT\symbols\<GUID><age>\dwmcore.pdb — offline by default).
//   Tier 3: Uniqueness-verified AOB + .rdata IOverlaySwapChain vtable structural discovery fallback.
//
// Produces a validated DwmHookResolution (shared/dwm_hook_resolution.h) that the host stages as
// `luts\resolution.dat`. DwmHook.dll verifies the loaded dwmcore.dll's RSDS GUID + Age + SizeOfImage
// and every vtable slot's instruction shape before touching any pointer, failing closed on any mismatch.

#pragma once

#include "dwmcore_scan.h"
#include "../shared/dwm_hook_resolution.h"
#include <string>

// Resolve dwmcore.dll symbols for `img` (live dwm.exe image or System32\dwmcore.dll) via Tier 1 -> 2 -> 3.
// `localSymbolCacheDir`: optional folder containing `<GUID><age>\dwmcore.pdb` (empty = skip Tier 2).
DwmHookResolution ResolveDwmcoreSymbols(const DwmcoreImage& img, uint32_t osBuild,
                                        const std::wstring& localSymbolCacheDir = L"");

// Structural .rdata vtable discovery alone (exposed for unit tests to verify Tier 3 independent of Tier 1).
bool DiscoverSwapChainVtablesStructural(const DwmcoreImage& img,
                                        uint32_t& outDDisplayVtRva, uint32_t& outDDisplayCheckIFlipRva,
                                        uint32_t& outLegacyVtRva, uint32_t& outLegacyCheckIFlipRva);

// Structural CP4 shader/resource-manager discovery & verification (Tier 3, independent of Tier 1 GUID / Tier 2 PDB).
// Populates all non-g_DeviceManager CP4 RVAs (cd3dPixelShaderVtableRva, linkedShaderVtableRva,
// linkedShaderTableVtableRva, resMgrVtableRva, resMgrDestroyResourceRva, swapChainGetDeviceRva) and the 12
// CD3DDevice / CD3DResourceManager / CD3DPixelShader / CLinkedShader offsets. Leaves `deviceManagerRva`, `offDmCs`,
// and `offDmVec` at 0 so Tier 3 alone never enables live eviction without a Tier 1 GUID or Tier 2 PDB match.
bool DiscoverCp4Structural(const DwmcoreImage& img, DwmHookResolution& out);

// Verify `deviceManagerRva` (from Tier 1 GUID or Tier 2 PDB) against EnterCriticalSection IAT + vector loops
// inside `img` and extract the unique `(offDmCs, offDmVec)` pair. Fails closed on 0 or conflicting hits.
bool ExtractDeviceManagerOffsets(const DwmcoreImage& img, uint32_t deviceManagerRva, uint32_t fnHintRva,
                                 uint32_t& outOffDmCs, uint32_t& outOffDmVec);

// Offline IPA audit helper: scan all direct E8 callers of `targetRva` inside `img` and report whether
// any caller reads volatile registers (DL/RDX, R8, RCX) immediately after the call without reloading them.
struct DwmIpaAuditResult {
    int totalCallers = 0;
    int volatileReuseCallers = 0;
};
DwmIpaAuditResult AuditTargetCallerIpa(const DwmcoreImage& img, uint32_t targetRva);
