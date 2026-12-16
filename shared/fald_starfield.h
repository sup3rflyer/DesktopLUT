// DesktopLUT - shared/fald_starfield.h
// Starfield balancing's settings outside the shaders (the rules themselves: shared/fald_shader.h above
// g_faldStarStatSource): the limits and the one clamp, and the AUTO resolver, which derives the five settings that depend on
// the PANEL (areaLo, areaHi, reach, evenReach, keepNits) from the panel file. One copy for the host (overlay path, UI, IPC)
// and the DWM hook; the DLC twin of the resolver is dlc/fald/starfield.py resolve_auto (the same double operations in the
// same order).
//
// Header-only, standalone: no D3D, no Windows headers, no allocation, nothing throws (this runs inside dwm.exe too). The
// panel file's parameters reach it as FaldStarPanelFacts (shared/fald_panel.h FaldStarPanelFactsFrom), so this file does not
// know the file format. (std::min) / (std::max) are parenthesised: an includer may have windows.h's min / max macros.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

// ---------------------------------------------------------------------------------------------------------------------
// Starfield balancing's settings, clamped ONE way for both paths (src/fald.cpp FaldStarfieldClamp on the overlay's
// settings, dwm_hook/hook_fald.cpp SanitizeTuning on the tuning tail the hook reads): every field into its documented
// range (DLC StarfieldParams; the mock's validation uses the same limits), NaN -> the default, the smoothstep pairs kept
// ordered (hi >= lo, also when hi was NaN), the reaches bounded (they size shader loops). Any value already in range is
// returned unchanged, so valid settings give the same CB words as before on either path.
// ---------------------------------------------------------------------------------------------------------------------
constexpr unsigned int FALD_STAR_EVEN_REACH_MAX = 12;
constexpr unsigned int FALD_STAR_REACH_MAX = 4;
inline void FaldSanitizeStarfieldFields(float& even, float& targetGain, float& targetSigma,
                                        float& keepNits, float& capNits, float& strength,
                                        float& areaLo, float& areaHi, float& peakHi,
                                        float& nbLo, float& nbHi,
                                        unsigned int& reach, unsigned int& evenReach) {
    auto clampF = [](float v, float lo, float hi, float dflt) { return (v != v) ? dflt : (v < lo ? lo : (v > hi ? hi : v)); };
    even = clampF(even, 0.0f, 1.0f, 0.8f);
    targetGain = clampF(targetGain, 0.05f, 2.0f, 1.0f);
    targetSigma = clampF(targetSigma, 0.0f, 4.0f, 0.0f);
    keepNits = clampF(keepNits, 0.0f, 10000.0f, 100.0f);
    if (evenReach > FALD_STAR_EVEN_REACH_MAX) evenReach = FALD_STAR_EVEN_REACH_MAX;
    capNits = clampF(capNits, 0.0f, 10000.0f, 0.0f);
    strength = clampF(strength, 0.0f, 1.0f, 1.0f);
    areaLo = clampF(areaLo, 0.0f, 1.0e6f, 40.0f);
    areaHi = clampF(areaHi, 0.0f, 1.0e6f, 160.0f);
    if (areaHi < areaLo) areaHi = areaLo;
    peakHi = clampF(peakHi, 0.0f, 10000.0f, 0.0f);
    if (reach > FALD_STAR_REACH_MAX) reach = FALD_STAR_REACH_MAX;
    nbLo = clampF(nbLo, 0.0f, 1.0f, 0.15f);
    nbHi = clampF(nbHi, 0.0f, 1.0f, 0.30f);
    if (nbHi < nbLo) nbHi = nbLo;
}

// ---------------------------------------------------------------------------------------------------------------------
// The AUTO resolver (Starfield "Light & Elastic", step 2)
// ---------------------------------------------------------------------------------------------------------------------
// What the resolver reads of a panel file. valid = false (no file, an unreadable one) resolves to the v1 numbers.
struct FaldStarPanelFacts {
    bool valid = false;
    uint32_t cols = 0, rows = 0, latW = 0, latH = 0;   // the zone lattice: zones and extent in px
    uint32_t halfRing = 0;                             // FaldStarHalfRing of the file's kTrue: the real spread, in zones
    float area0 = 0.0f, tmin = 0.0f, white = 0.0f;
};
// The settings AUTO governs + the span derived from areaHi. The defaults are the v1 constants, tuned on the PA32UCXR (48 x 48
// zones at 4K), whose own files resolve to exactly these.
struct FaldStarResolved {
    float areaLo = 40.0f, areaHi = 160.0f, keepNits = 100.0f;
    uint32_t reach = 2u, evenReach = 8u, span = 12u;
};

// The star passes' length scale in px (CB word 87, fald_shader.h starSpan; always derived from the areaHi in effect, AUTO or
// CUSTOM): the side of the square whose area is areaHi. S0's probe walks 2 x span px each way and calls a run of span ..
// 2 x span px a line; S1's flank test looks span px behind a zone edge. 4..31 keeps a direction's walk inside the probe's 64
// groupshared slots. (Clamped before the cast: same value, and no out-of-range cast for an infinite areaHi.)
inline uint32_t FaldStarSpan(float areaHi) {
    const double side = std::floor(std::sqrt((double)(areaHi > 0.0f ? areaHi : 0.0f)));
    return (uint32_t)(side < 4.0 ? 4.0 : (side > 31.0 ? 31.0 : side));
}

// The smallest Chebyshev ring (in zones) around a zone that holds at least 48 % of the real spread kernel's light: kTrue =
// [sub * sub][2 reachTrueR + 1][2 reachTrueC + 1], summed over every sub-offset. (The kernel table's own width is the fit's
// cut-off, 17-29 on real files, and says nothing about the spread.) 2 — the v1 reach — for a missing, short or empty table.
constexpr uint32_t FALD_STAR_RINGS_MAX = 128u;   // the loader accepts reaches up to 64 (fald_panel.cpp)
inline uint32_t FaldStarHalfRing(const float* kTrue, size_t count, uint32_t sub, uint32_t reachTrueC, uint32_t reachTrueR) {
    const uint32_t maxRing = (std::max)(reachTrueC, reachTrueR);
    if (!kTrue || sub == 0u || maxRing >= FALD_STAR_RINGS_MAX) return 2u;
    const size_t wt = 2u * (size_t)reachTrueC + 1u, ht = 2u * (size_t)reachTrueR + 1u, slices = (size_t)sub * sub;
    if (count / (ht * wt) < slices) return 2u;   // = count < slices * ht * wt, without the product's overflow
    double ring[FALD_STAR_RINGS_MAX] = {};
    double total = 0.0;
    const float* k = kTrue;
    for (size_t s = 0; s < slices; s++)
        for (size_t j = 0; j < ht; j++) {
            const size_t dj = j > reachTrueR ? j - reachTrueR : reachTrueR - j;
            for (size_t i = 0; i < wt; i++, k++) {
                const size_t di = i > reachTrueC ? i - reachTrueC : reachTrueC - i;
                ring[dj > di ? dj : di] += (double)*k;
            }
        }
    for (uint32_t r = 0; r <= maxRing; r++) total += ring[r];
    if (!(total > 0.0)) return 2u;
    double cum = 0.0;
    for (uint32_t r = 0; r <= maxRing; r++) {
        cum += ring[r];
        if (cum >= 0.48 * total) return r;
    }
    return maxRing;
}

// The panel's own values of the governed settings. All in double, in this order: the Python twin computes the same numbers.
//   areaHi    the v1 160 px^2 scaled with the zone's SIDE (a star spans a fixed part of a zone's width), 32..1024, never more
//             than 0.35 of a zone nor 0.40 A0 (a zone driven to its area law's knee is no star); areaLo a quarter of it
//   evenReach the target window (2 E + 1)^2 covers 1/8 of the screen
//   reach     the spread's half-light ring
//   keepNits  the level at which a star's haze, tmin white (nits / white)^0.6, reaches 0.326 nits (what 100 nits make on the
//             PA32 in HDR): below it there is nothing to even out. 100 nits at least, 0.82 x white at most (a panel with hardly
//             any leakage: the cap, the pull then almost inert); rounded to 5
inline FaldStarResolved FaldStarfieldResolve(const FaldStarPanelFacts& f) {
    FaldStarResolved out;   // the v1 numbers
    if (!f.valid || f.cols == 0u || f.rows == 0u || f.latW == 0u || f.latH == 0u || !(f.white > 0.0f) || !(f.area0 > 0.0f)) return out;
    const double white = (double)f.white;
    const double zones = (double)f.cols * (double)f.rows;
    const double cell = ((double)f.latW * (double)f.latH) / zones;
    double hi = 160.0 * std::sqrt(cell / 3600.0);
    hi = (std::min)({ (std::max)(hi, 32.0), 1024.0, 0.35 * cell, 0.40 * (double)f.area0 });
    hi = (std::max)(std::floor(hi + 0.5), 12.0);
    const double lo = (std::max)(std::floor(hi / 4.0 + 0.5), 8.0);
    const double even = std::clamp(std::floor((std::sqrt(zones / 8.0) - 1.0) / 2.0 + 0.5), 2.0, (double)FALD_STAR_EVEN_REACH_MAX);
    const double haze = (double)(std::max)(f.tmin, 0.0f) * white;
    const double cap = 0.82 * white;
    double keep = (haze <= 0.0) ? cap : (haze < 0.326 * 1e6 ? (std::min)(white * std::pow(0.326 / haze, 1.0 / 0.6), cap) : 0.0);
    keep = (std::min)((std::max)(keep, 100.0), cap);
    keep = 5.0 * std::floor(keep / 5.0 + 0.5);
    out.areaLo = (float)lo;
    out.areaHi = (float)hi;
    out.keepNits = (float)keep;
    out.reach = std::clamp(f.halfRing, (uint32_t)1u, (uint32_t)FALD_STAR_REACH_MAX);
    out.evenReach = (uint32_t)even;
    out.span = FaldStarSpan((float)hi);
    return out;
}

// Are the five governed settings the v1 defaults (an INI that never touched them: AUTO may take over)?
inline bool FaldStarIsV1Defaults(float keepNits, unsigned int evenReach, float areaLo, float areaHi, unsigned int reach) {
    return std::fabs(keepNits - 100.0f) <= 1e-3f && evenReach == 8u && std::fabs(areaLo - 40.0f) <= 1e-3f &&
           std::fabs(areaHi - 160.0f) <= 1e-3f && reach == 2u;
}
