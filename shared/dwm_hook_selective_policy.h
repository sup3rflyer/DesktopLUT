// DesktopLUT - dwm_hook_selective_policy.h
// CP3 Selective iFlip: the pure decisions behind "may this swap chain / overlay context leave DWM composition?".
//
// Pure header: no Windows, no D3D, no globals. DwmHook.dll (dwm_hook/dllmain.cpp) snapshots its monitor state into
// DwmHookSelectivePolicyRow rows under its lock and asks these functions; the unit tests include this header directly.
//
// The one rule, for every caller: a display NEEDS COMPOSITION when the host set DWM_HOOK_POLICY_NEEDS_COMPOSITION on it
// and did not also set DWM_HOOK_POLICY_VRR_PASSTHROUGH (a passthrough window was granted native flip on purpose).
//   - The swap chain / context is matched to one or more rows (a clone matches several): refuse iff ANY matching row
//     needs composition (fail closed across clones).
//   - It matches no row (identity unreadable, position unknown, or a twin routed by a guess): refuse iff ANY display
//     needs composition (fail closed: never let a calibrated display flip past the LUT on a guess; with nothing
//     calibrated anywhere, nothing is refused).
#pragma once

#include <stdint.h>
#include "dwm_hook_config.h"   // DWM_HOOK_POLICY_* (itself pure: stdint / stddef / wchar only)

struct DwmHookSelectivePolicyRow {
    uint32_t policyFlags;      // DWM_HOOK_POLICY_* of this display (MonitorHdrState::policyFlags)
    bool     identityValid;    // the VidPn identity below came from DisplayConfig (CP2)
    uint32_t adapterLuidLow;
    int32_t  adapterLuidHigh;
    uint32_t vidPnSourceId;
    uint32_t vidPnTargetId;
    int32_t  left;             // desktop position (the hook's routing key)
    int32_t  top;
};

// How a context's position was resolved: mirrors CtxPosMethod in dwm_hook/hook_render.h value for value
// (hook_render.h static_asserts every one).
enum DwmHookRoutingMethod : uint16_t {
    DWM_HOOK_ROUTING_UNKNOWN     = 0,
    DWM_HOOK_ROUTING_UNIQUE      = 1,
    DWM_HOOK_ROUTING_BPC         = 2,
    DWM_HOOK_ROUTING_SCAN        = 3,
    DWM_HOOK_ROUTING_PINNED      = 4,
    DWM_HOOK_ROUTING_ORDER       = 5,
    DWM_HOOK_ROUTING_LEGACY      = 6,
    DWM_HOOK_ROUTING_PROVISIONAL = 7,
    DWM_HOOK_ROUTING_REPLACED    = 8,
    DWM_HOOK_ROUTING_BEACON      = 9,
    DWM_HOOK_ROUTING_IDENTITY    = 10,
};

// Why a selective decision came out as it did (diagnostics; the callers log it change-gated).
enum DwmHookSelectiveWhy : int {
    DWM_HOOK_SELECTIVE_MATCHED   = 0,   // matched one or more rows
    DWM_HOOK_SELECTIVE_UNMATCHED = 1,   // matched none: fell back to "any display needs composition"
    DWM_HOOK_SELECTIVE_CONTENDED = 2,   // the caller could not read its state without blocking: failed closed
};

// The display needs DWM composition (calibrated / processed) and was not granted VRR passthrough.
inline bool DwmHookSelectiveRowNeedsComposition(const DwmHookSelectivePolicyRow& r)
{
    return (r.policyFlags & DWM_HOOK_POLICY_NEEDS_COMPOSITION) != 0u &&
           (r.policyFlags & DWM_HOOK_POLICY_VRR_PASSTHROUGH) == 0u;
}

// True ONLY for a routing method that identified the context's display, not one that guessed it:
//   identity (vt[27]/vt[28] matched DisplayConfig), beacon (the host's corner colour was read back), unique (one
//   display has that back-buffer size), bpc (same size told apart by bit depth), scan (reserved, deterministic).
//   pinned counts only while the host confirmed the routing file (`routingConfirmed`): an unconfirmed pin is a
//   persisted first-present order. order (a coin toss), provisional (a replacement guess), replaced (settled from
//   liveness, not identity), legacy (not a 25H2 cache method) and unknown are never authoritative.
inline bool DwmHookRoutingMethodIsAuthoritative(uint16_t method, bool routingConfirmed = false)
{
    switch (method) {
    case DWM_HOOK_ROUTING_IDENTITY:
    case DWM_HOOK_ROUTING_BEACON:
    case DWM_HOOK_ROUTING_UNIQUE:
    case DWM_HOOK_ROUTING_BPC:
    case DWM_HOOK_ROUTING_SCAN:
        return true;
    case DWM_HOOK_ROUTING_PINNED:
        return routingConfirmed;
    default:
        return false;
    }
}

// Swap-chain side (CDDisplaySwapChain / CLegacySwapChain vt[36] CheckIndependentFlipSupport): refuse independent flip
// for this swap chain? A row matches when the swap chain's identity is valid, the row's identity is valid, the adapter
// LUID and VidPn source agree, and (only when the swap chain reported one) the VidPn target agrees.
// `outWhy` (optional): DWM_HOOK_SELECTIVE_MATCHED / _UNMATCHED.
inline bool DwmHookSelectiveRefuseByIdentity(const DwmHookSelectivePolicyRow* rows, int count,
                                             bool scValid, uint32_t luidLow, int32_t luidHigh, uint32_t sourceId,
                                             bool targetValid, uint32_t targetId, int* outWhy = nullptr)
{
    bool matched = false;
    bool matchedNeedsComp = false;
    bool anyNeedsComp = false;
    if (rows != nullptr && count > 0) {
        for (int i = 0; i < count; i++) {
            const DwmHookSelectivePolicyRow& r = rows[i];
            const bool needsComp = DwmHookSelectiveRowNeedsComposition(r);
            if (needsComp) anyNeedsComp = true;
            if (scValid && r.identityValid &&
                r.adapterLuidLow == luidLow && r.adapterLuidHigh == luidHigh &&
                r.vidPnSourceId == sourceId &&
                (!targetValid || r.vidPnTargetId == targetId)) {
                matched = true;
                if (needsComp) matchedNeedsComp = true;   // clones: any matching row that needs composition refuses
            }
        }
    }
    if (outWhy) *outWhy = matched ? DWM_HOOK_SELECTIVE_MATCHED : DWM_HOOK_SELECTIVE_UNMATCHED;
    return matched ? matchedNeedsComp : anyNeedsComp;
}

// Context side (COverlayContext DirectFlip checks, Selective MPO): refuse for the context at desktop position
// (left, top)? A row matches only when the position is authoritative (DwmHookRoutingMethodIsAuthoritative, or the
// pre-25H2 context's own clip box) and equal. An unknown or guessed position matches nothing.
inline bool DwmHookSelectiveRefuseByPos(const DwmHookSelectivePolicyRow* rows, int count,
                                        bool posAuthoritative, int32_t left, int32_t top, int* outWhy = nullptr)
{
    bool matched = false;
    bool matchedNeedsComp = false;
    bool anyNeedsComp = false;
    if (rows != nullptr && count > 0) {
        for (int i = 0; i < count; i++) {
            const DwmHookSelectivePolicyRow& r = rows[i];
            const bool needsComp = DwmHookSelectiveRowNeedsComposition(r);
            if (needsComp) anyNeedsComp = true;
            if (posAuthoritative && r.left == left && r.top == top) {
                matched = true;
                if (needsComp) matchedNeedsComp = true;
            }
        }
    }
    if (outWhy) *outWhy = matched ? DWM_HOOK_SELECTIVE_MATCHED : DWM_HOOK_SELECTIVE_UNMATCHED;
    return matched ? matchedNeedsComp : anyNeedsComp;
}

// Selective iFlip on Windows 11 25H2 (OverlayTestMode == 5, non-Selective-MPO): what COverlayContext::OverlaysEnabled
// must return for a context whose selective policy decision is `refuseDirectFlip` and whose original OverlaysEnabled()
// result is `origRes` (FALSE while OverlayTestMode == 5).
//   - On a context that NEEDS composition (`refuseDirectFlip == true`), returning TRUE while OverlayTestMode == 5
//     disables 25H2's single-plane full-monitor bypass (AddPotentialOverlayCandidate / CheckAndApplyOverlayConfig),
//     so DWM checks the plane caps clamped by OverlayTestMode == 5 (0 RGB/YUV planes), rejects every overlay plane,
//     never paints the OverlayTestMode >= 1 debug tint into the primary back buffer, and keeps fullscreen windows
//     100% composed (matching 4ode).
//   - On an uncalibrated / VRR-passthrough / protected context (`refuseDirectFlip == false`), returning `origRes`
//     (FALSE under OverlayTestMode == 5) keeps AddPotentialOverlayCandidate on Path 1 (CDirectFlipInfo -> vt[36]) for
//     native Independent Flip / G-SYNC VRR without populating m_overlayPlanes.
//   - When OverlayTestMode == 5 is NOT active (`overlayTestModePatched == false`), never force TRUE (would permit real
//     MPO planes on calibrated multi-plane monitors): pass through `origRes`.
inline bool DwmHookSelectiveIFlipOverlaysEnabled(bool overlayTestModePatched, bool refuseDirectFlip, bool origRes)
{
    if (!overlayTestModePatched) return origRes;
    return refuseDirectFlip ? true : origRes;
}
