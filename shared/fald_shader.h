// FALD (mini-LED local dimming) context-dependence correction — HLSL sources.
//
// The panel sets every pixel's LCD opening from ITS OWN estimate of the backlight under that pixel;
// the estimate differs from the real spread (width, a sample-point offset, a hard support limit), so
// content beside highlights renders too bright on one side and too dark on the other. This layer
// predicts both fields from the frame the panel receives and pre-distorts each pixel so the panel
// lands on the requested luminance. Reference: DLC/src/dlc/fald/{model,correct}.py — every formula
// here mirrors that code; the drive curve and the two sub-cell kernel tables are TABULATED by the
// Python exporter (dlc.fald.export) so no kernel math is duplicated on the GPU.
//
// Signal domain: the processed frame is FP16 scRGB linear BT.709 (1.0 = 80 nits) in HDR and in SDR under
// Windows ACM alike; what differs is the CODE the panel receives. transfer 0 (PQ, HDR): Windows composes
// scRGB -> BT.2020 PQ, as-if-white nits = rec2020_c x 80. transfer 1 (gamma, ACM SDR): Windows encodes
// scRGB -> the 8/10-bit sRGB code (sRGB_OETF, the same encode the main SDR shader assumes) and the panel
// shows it with its own power law, as-if-white nits = white x sRGB_OETF(scRGB)^sdrGamma (DLC
// FaldParams.code_to_nits with transfer "gamma"; the reference formula is FaldParams.scrgb_to_nits).
// That recovers the panel-bound code only under the output profile the panel file was profiled with (DLC's
// native state: sRGB / identity); an SDR MHC2 calibration changes the per-channel code at scanout (HDR: same
// limit with an HDR MHC).
//
// Passes per frame (overlay path, on the processed frame, after tonemap/LUT/WB):
//   CS star S0 / S1 / S2 (opt., starfield balancing, work guide S1; rules in the header above g_faldStarStatSource):
//                       per-zone statistics of the SOURCE frame -> tapered protection field + zone weights -> the
//                       fields the pixels read. From here on every pass reads the BALANCED frame Balance(source)
//                       (statistic rounds, boost flags, Correct, output); off = none of it
//                       FUSED (starFuse != 0): S0F = S0 + the round-0 statistic of the UNBALANCED frame in one sweep, then
//                       S1, S2, S3 (per zone: can Balance change a pixel in it?), then the round-0 statistic over S3's
//                       zone list alone — the zones Balance can change (rules above g_faldStarFuseSource)
//   CS panel clock (opt., temporal mode 3; rules in fald.h above FALD_TEMPORAL_PANEL): once per frame, from PAST frames
//                       only — both parity clocks' LED states advance toward the previous frame's drives, the two maps
//                       the kernels see in BOTH rounds are written
//   CS stat  (round 0): per cell, area statistic over every pixel -> drive texture (cols x rows)
//                       (+ the zone's NON-BLACK flag for the black-frame LED boost when the panel file has a boost LUT)
//                       (+ with a boost LUT: the frame's non-black zone count -> step LUT -> LED boost, 2 x 1 texture,
//                       finished by the last zone of the sweep)
//   CS conv           : drives (x) K_true [x boost], drives (x) K_est on the sub-cell grid (cols*sub x rows*sub)
//   CS stat  (round 1): same statistic (and zone flags) on the CORRECTED frame (the correction moves the drives, and
//                       the panel counts the zones of the frame it RECEIVES)
//   CS conv           : final backlight fields
//   PS                : per pixel: req = (img + ped_ref - ped) * one scale (gain; soft knee toward the ceiling)
// The change-driven (PARTIAL) path, shared/fald_change.h: with a present's dirty rects and an otherwise unchanged state,
// the sweeps run on the touched zones only and compare; a decide pass (g_faldDecideSource) after each writes the indirect
// arguments of what follows, so the GPU skips the convolution, the gain, the full round-1 sweep and the full pixel pass
// when nothing moved — the same shaders, the same values, bit for bit.
//
// Zone lattice (docs/fald-fractional-pitch.md): cols x rows zones over latW x latH px from (originX, originY) — a
// RATIONAL pitch latW / cols, so a 48 x 24 lattice on a 2560 x 1440 frame has 53.33-px zones. Every pixel -> zone map
// goes through ZoneEdgeX / ZoneEdgeY / ZoneOfPixel (integer math, exact on every device); an integer pitch gives
// exactly the whole-pixel formulas (c * cellW, lx / cellW). The fine grid and the kernel tables are in CELL units.
#pragma once
#include <cmath>   // FaldGainBlurFused (ceilf) for every includer

inline const char* g_faldCommonSource = R"(
cbuffer FaldCB : register(b0) {
    uint frameW; uint frameH; uint cols; uint rows;
    uint sub; uint cellW; uint cellH; uint roundIdx;                // cellW / cellH: the WIDEST zone (= the pitch of an
                                                                    // integer lattice); the zones' own spans: ZoneEdgeX / Y
    uint reachTrueC; uint reachTrueR; uint reachEstC; uint reachEstR;
    uint curveN; float white; float tmin; float area0;
    float wR; float wG; float wB; float gainMin;
    float gainMax; float driveFloor; float curveLogMin; float curveLogMax;
    uint debugMode; uint originX; uint originY; uint blurDir;      // blurDir: 0 = horizontal, 1 = vertical pass
    float fadeLo; float fadeHi; float gainSmoothFine; uint transfer; // gainSmoothFine: Gaussian sigma in fine samples (0 = off);
                                                                    // transfer: 0 = PQ codes (HDR), 1 = gamma codes (ACM SDR)
    float lumFadeLo; float lumFadeHi; uint boostN; uint starOn;     // pixel-luminance fade, as-if-white nits (lo = hi = 0: off);
                                                                    // boostN: steps of the black-frame LED boost LUT (t12),
                                                                    // 0 = no boost term (no LUT in the panel file, or the
                                                                    // flat-lattice normalisation pass): the layer is then
                                                                    // exactly the boost-less one; starOn: 1 = starfield
                                                                    // balancing (the frame every pass reads is
                                                                    // Balance(source), plan in t15), 0 = the layer without it
    float tminR; float tminG; float tminB; uint pedMode;            // tmin * the panel file's leak colour (= tmin for FLD1);
                                                                    // pedMode 0 = white pedestal, common-factor subtraction;
                                                                    // 1 = coloured pedestal, per-channel floor (GUI toggle)
    float chromaGain; float chromaLo; float chromaHi; float sdrGamma; // colour part of the pedestal term: strength + its own
                                                                    // pixel-luminance fade (lo = hi = 0: none); sdrGamma: the
                                                                    // panel's EOTF exponent (transfer 1 only)
    uint _pad44; uint _pad45; uint _pad46; uint _pad47;             // LED lag modes 1 / 2's words (the first-order filter,
                                                                    // pass 1b; removed 2026-11-12). 44 / 45 are the panel
                                                                    // clock's again (2026-11-13, passes 1c-0 / 1c only, under
                                                                    // their names there: the clock run's number and its
                                                                    // FALD_CLOCK_REST_* flags); 46 / 47 = 0 always
    float boostLitNits; float boostLitFrac; float boostDimNits; float boostDimFrac; // zone activation rule of the boost count
                                                                    // (DLC FaldModel.active_zone_fraction): a zone is non-black
                                                                    // when more than LitFrac of its pixels exceed LitNits (0 =
                                                                    // any pixel) OR more than DimFrac of them exceed DimNits
                                                                    // (as-if-white nits of the pixel's brightest channel)
    float starEven; float starRetired53; float starTargetGain; float starCapNits; // starfield balancing (DLC
                                                                    // dlc/fald/starfield.py StarfieldParams; read only when
                                                                    // starOn != 0): pull of a peak above the local target
                                                                    // (fraction of the way, log domain); word 53 held the lift
                                                                    // (retired 2026-10-26): written 0, never read; gain on the local target
                                                                    // (words 64 / 65 shape it), absolute ceiling in as-if-white
                                                                    // nits (0 = none)
    float starStrength; float starAreaLo; float starAreaHi; float starPeakHi; // overall blend; effective lit area px^2 (fully
                                                                    // star-like at / below Lo, not at all at / above Hi); zones
                                                                    // whose peak exceeds PeakHi are left alone (0 = no limit)
    float starNbLo; float starNbHi; uint starReach; uint starEvenReach; // solid drive (the tapered protection field / a carrying
                                                                    // zone's own): full effect at / below Lo, none at / above
                                                                    // Hi; full protection within starReach zones (the taper
                                                                    // adds one); the local target looks starEvenReach zones
                                                                    // (tapered window)
    float starTargetSigma; float starKeepNits; float clkW0; float clkW1; // the target sits starTargetSigma standard deviations
                                                                    // of ln peak above the local mean (0 = the geometric mean;
                                                                    // 0..4) and never below starKeepNits (as-if-white nits);
                                                                    // clkW0 / clkW1: panel clock (temporal mode 3, pass 1c
                                                                    // only), the two parity clocks' weights (unknown parity
                                                                    // 1/2 each, known parity 1 / 0)
    float clkTrue0; float clkEst0; float clkTrue1; float clkEst1;   // panel clock: per parity clock the blend toward the
                                                                    // previous frame's drives that gives its LED state of
                                                                    // this frame's first refresh (True) and of the refresh
                                                                    // before it, which the panel's compensation uses (Est):
                                                                    // 1 - (1 - closure)^ticks (C++ FaldPanelClockFactors)
    uint boostRule; float boostMeanGamma; float boostMeanThresh; uint _pad75; // the boost count's zone rule (work guide C12b;
                                                                    // read only when boostN != 0): 0 = LIT-or-DIM as above, 1 =
                                                                    // LIT-or-MEAN: LIT OR the zone mean of (brightest channel,
                                                                    // as-if-white nits)^boostMeanGamma >= boostMeanThresh;
                                                                    // _pad75 = 0 always (the flank fade's flags until
                                                                    // 2026-11-12)
    uint latW; uint latH; uint _pad78; uint runMode;                // the zone lattice's extent in px (cols * cellW / rows *
                                                                    // cellH for an integer pitch; docs/fald-fractional-pitch.md);
                                                                    // _pad78 = 0 always (the flank fade's no-fuse operand
                                                                    // until 2026-11-12);
                                                                    // runMode (shared/fald_change.h, the partial path): bits
                                                                    // 0-7 = 0 full sweep (a zone per group id) / 1 partial
                                                                    // (the zones of t38, the touched-zone list, and a change
                                                                    // flag per moved value) / 2 full sweep + the flags / 3 a
                                                                    // zone list without them, bits 8-14 = the conv pass's
                                                                    // sub-offsets per thread, bit 15 = the conv pass skips
                                                                    // t5 / t6 (FALD_RUN_SKIP_BFIELDS), bits 16-31 = the
                                                                    // list's length
    uint statKind; float ctxM0; float ctxGLit; float ctxFloor;      // the zone statistic (FLD5 words 42-46; fald_panel.h
    float ctxEps; uint _pad85; uint _pad86; uint _pad87;            // FALD_STAT_*): 0 = the area law (FLD1-FLD4; ctxM0/
                                                                    // ctxGLit/ctxFloor unread, ctxEps also used by S0/S0F
                                                                    // blended bg), 1 = P10 ctxpow (FaldCtxDrive);
                                                                    // 85 / 86 = the fused star graph's words (starFuse,
                                                                    // starRunSeq below), 87 = starSpan, the star passes'
                                                                    // length scale in px; all 0 with the starfield off
};
Texture2D<float4> frameTex : register(t0);   // processed frame, scRGB linear BT.709, 1.0 = 80 nits
Texture2D<float>  curveTex : register(t1);   // drive vs ln(nits), curveN x 1, linear in ln(nits)
Buffer<float>     kTrue    : register(t2);   // [sub][sub][2*reachTrueR+1][2*reachTrueC+1]
Buffer<float>     kEst     : register(t3);   // [sub][sub][2*reachEstR+1][2*reachEstC+1]
Texture2D<float>  driveTex : register(t4);   // cols x rows
Texture2D<float>  bTrueTex : register(t5);   // cols*sub x rows*sub
Texture2D<float>  bEstTex  : register(t6);
Texture2D<float>  flatTrueTex : register(t7); // the same two fields for a fully driven lattice (normalisation)
Texture2D<float>  flatEstTex  : register(t8);
Texture2D<float2> gainTex     : register(t9); // R32G32F, fine grid, low-passed together (passes 2b / 2c): .x = the gain,
                                              // .y = the flat-normalised B_est the soft knee takes its CEILING from (C15)
Texture2D<float>  driveEstTex : register(t10); // conv: the drive map the ESTIMATE kernel sees (= driveTex unless LED lag's
                                               // panel clock routes its map); pixel pass view 7: the clocks' LED state
                                               // (driveTex = the instantaneous drive)
                                               // (t11 was LED lag modes 1 / 2's state texture, removed 2026-11-12: free)
Buffer<float>     boostLut    : register(t12); // [boostN][2]: (first non-black zone COUNT of the step, LED boost), ascending
Texture2D<float>  activeTex   : register(t13); // cols x rows: 1 = the zone counts as non-black (boost pass; pixel view 8)
Texture2D<float>  boostTex    : register(t14); // 2 x 1: [0] = the frame's LED boost, [1] = its non-black zone count (conv pass)
// Starfield balancing, all cols x rows RGBA32F, texel centres = zone centres (rules: the star-pass header below)
Texture2D<float4> starPlanTex  : register(t15); // S2 out: (w0_field, ln target, 0, ln peak) — Balance samples it bilinearly
                                                // (statistic rounds + pixel pass; view 9 loads it)
Texture2D<float4> starStatTex  : register(t16); // S0 out: (peak, gate G, sparse, solid) — read by S1 and S2
Texture2D<float4> starWTex     : register(t17); // S1 out: (wt = the zone's weight in the target average, wt * ln peak, flank
                                                // flag, gate G) — read by S2
Texture2D<float4> starPlan2Tex : register(t18); // S1 out: (ln background, near, gate G, w) — Balance samples .xy
                                                // bilinearly and loads .z of the pixel's OWN zone (nearest)
Texture2D<float4> starBgTex    : register(t19); // S0 out: (ln background, the brightest pixel's index ly * zw + lx inside
                                                // the zone (zw = the zone's own width), lit sum, a_eff) — read by S1
Buffer<uint>      starGateTex  : register(t20); // the fused star graph's zone gate (S3 out; read only when starFuse != 0):
                                                // [z] = asuint of the zone's threshold — Balance is the identity on its
                                                // pixels at or below it (FLT_MAX: on all) — and [cols * rows] = 0 when no
                                                // zone holds a pixel above its own. (t21 / t22: S0F's combine; t23 free)
Buffer<uint>      zoneList     : register(t38); // the partial path (runMode bits 0-7 = 1): the zones (row * cols + col) a
                                                // present's rects touched, one per group of the statistic / S0 sweeps
Texture2D<float4> fieldsTex    : register(t39); // the round's fields PACKED, (B_true, flat B_true, B_est, flat B_est) per fine
                                                // texel (the conv pass's u2): SampleFields and the gain passes read all four
                                                // with ONE sample / load (bit-identical: the filter runs per channel on the
                                                // same texels with the same weights; t5..t8 stay for the dumps and the tests)
SamplerState linearClamp : register(s0);
// Does this pass compare with the previous run (0 = no, 1 / 2 = yes)? Mode 3 = a zone list of a FULL run: no compare
uint RunModePartial() { uint m = runMode & 0xFFu; return m == 3u ? 0u : m; }
// The zone of a sweep's group: its id in a full sweep, the list's entry in modes 1 and 3 (the group's x)
uint2 SweepZone(uint3 gid) {
    const uint m = runMode & 0xFFu;
    uint2 zone = gid.xy;
    if (m == 1u || m == 3u) { const uint z = zoneList[gid.x]; zone = uint2(z % cols, z / cols); }
    return zone;                                                  // (one exit: fxc's X4000 saw an uninitialised path in two)
}
)" /* MSVC caps ONE string literal at 16380 bytes (C2026); adjacent literals concatenate (limit 65535), so the common
      source is split here. Tools that read this header as text (DLC tests, the fxc checkers) drop the seam. */ R"(
// Ceiling-rule soft knee (correct.py KNEE_START / KNEE_CAP_TRUST; DLC tests/test_fald_transfer.py pins them equal).
static const float FALD_KNEE_START = 0.9f;
static const float FALD_KNEE_CAP_TRUST = 1.0f;

static const float3x3 BT709_TO_BT2020 = float3x3(
    0.6274040f, 0.3292820f, 0.0433136f,
    0.0690970f, 0.9195400f, 0.0113612f,
    0.0163916f, 0.0880132f, 0.8955950f);
static const float3x3 BT2020_TO_BT709 = float3x3(
    1.6604910f, -0.5876411f, -0.0728499f,
   -0.1245505f,  1.1328999f, -0.0083494f,
   -0.0181508f, -0.1005789f,  1.1187297f);

// The sRGB piecewise transfer (IEC 61966-2-1) — Windows' scRGB <-> 8/10-bit SDR composition encode under ACM,
// NOT the panel's EOTF (that is the measured power law sdrGamma). Analytic, so a code round-trips exactly.
float SrgbOetf(float L) {
    L = saturate(L);
    return (L <= 0.0031308f) ? 12.92f * L : 1.055f * pow(L, 1.0f / 2.4f) - 0.055f;
}
float SrgbEotf(float V) {
    V = saturate(V);
    return (V <= 0.04045f) ? V / 12.92f : pow((V + 0.055f) / 1.055f, 2.4f);
}
// Non-finite frame components (a client can compose NaN / +-Inf into an FP16 back buffer): NaN and -Inf read as 0,
// +Inf as the brightest code the panel shows (HDR: scRGB white / 80 = `white` nits; ACM SDR: 1.0). Tested on the BITS
// (exponent all ones; integer ops, which no compiler folds the way it may fold x != x), and applied as a per-component
// select: a finite component is returned as the very same value, so for finite frames every later instruction sees the
// bits it saw before (the shipped hashes stay). Before this, +Inf reached the zone statistics in HDR and spread through
// the kernels (Inf - Inf = NaN); SDR's saturate already mapped NaN to 0 and +Inf to 1, which this keeps exactly.
float3 PanelFinite(float3 scrgb) {
    const uint3 b = asuint(scrgb);
    const bool3 nonFinite = (b & 0x7F800000u) == 0x7F800000u;
    const bool3 posInf = b == 0x7F800000u;
    const float top = (transfer == 1u) ? 1.0f : white / 80.0f;
    float3 r;
    r.x = nonFinite.x ? (posInf.x ? top : 0.0f) : scrgb.x;
    r.y = nonFinite.y ? (posInf.y ? top : 0.0f) : scrgb.y;
    r.z = nonFinite.z ? (posInf.z ? top : 0.0f) : scrgb.z;
    return r;
}
)" /* the second seam of the common source (same 16380-byte cap) */ R"(
// Per-channel "as-if-white" nits of the panel-bound signal. transfer 0 (HDR): the PQ code the panel
// receives for a channel decodes to rec2020_c * 80 nits (Windows composes scRGB -> BT.2020 PQ).
// transfer 1 (ACM SDR): the panel receives code = sRGB_OETF(scRGB_c) and shows white * code^sdrGamma
// (values outside 0..1 are clipped by the composition; saturate mirrors that). The physical
// contribution of channel c is w_c times this; the model works in as-if-white units throughout.
float3 PanelNits(float3 scrgb) {
    scrgb = PanelFinite(scrgb);   // NaN / +-Inf only; finite components pass bit for bit
    float3 nits;
    if (transfer == 1u) {
        float3 code = float3(SrgbOetf(scrgb.r), SrgbOetf(scrgb.g), SrgbOetf(scrgb.b));   // 0..1 by construction
        nits = white * pow(max(code, 0.0f), sdrGamma);
    } else {
        nits = max(mul(BT709_TO_BT2020, scrgb), 0.0f) * 80.0f;
    }
    return nits;
}
float3 PanelNitsToScRGB(float3 nits) {
    float3 scrgb;
    if (transfer == 1u) {
        float3 code = pow(saturate(nits / white), 1.0f / sdrGamma);
        scrgb = float3(SrgbEotf(code.r), SrgbEotf(code.g), SrgbEotf(code.b));
    } else {
        scrgb = mul(BT2020_TO_BT709, nits / 80.0f);
    }
    return scrgb;
}
// scRGB value of a debug grey: 100 nits in HDR; the SDR white (1.0) under ACM.
float DebugWhite() { return (transfer == 1u) ? 1.0f : (100.0f / 80.0f); }

// Panel LED drive for a cell statistic (nits). LUT is linear in ln(nits); below the first knot the
// table already holds the floor (0 below driveFloor) exactly as FaldModel.drive_of does.
float DriveOf(float statNits) {
    if (statNits < driveFloor) return 0.0f;      // exact floor (the LUT would interpolate across the step)
    float u = saturate((log(max(statNits, 1e-3f)) - curveLogMin) / (curveLogMax - curveLogMin));
    return curveTex.SampleLevel(linearClamp, float2((u * (float)(curveN - 1) + 0.5f) / (float)curveN, 0.5f), 0);
}

// Fine-grid sample position for a frame pixel: the fine grid spans the cell LATTICE (origin..origin+
// latW), so texel centres map to pixel centres with plain clamped bilinear sampling
// (= FaldModel._bilinear) once the lattice origin is removed.
float2 FineUV(float2 px) {
    return (px - float2((float)originX, (float)originY) + 0.5f) / float2((float)latW, (float)latH);
}
// Both fields at a frame pixel, divided by their flat-lattice response (FaldModel.backlights with
// flat_norm): a uniform field then gives B_true == B_est everywhere -> gain 1, no sub-cell sawtooth,
// no border ramp.
void SampleFields(float2 px, out float bTrue, out float bEst) {
    float4 f = fieldsTex.SampleLevel(linearClamp, FineUV(px), 0);   // (B_true, flat B_true, B_est, flat B_est): one sample
    bTrue = f.x / max(f.y, 1e-6f);
    bEst  = f.z / max(f.w, 1e-6f);
}
// Pixels outside the lattice have no cell and no reference behaviour: pass them through.
bool InLattice(int2 px) {
    return px.x >= (int)originX && px.y >= (int)originY &&
           px.x < (int)(originX + latW) && px.y < (int)(originY + latH);
}
// The zones (C++ reference FaldZoneEdge / FaldZoneOfPixel): zone c spans the lattice-local pixels [ZoneEdgeX(c),
// ZoneEdgeX(c + 1)) — c * pitch rounded to the nearest pixel edge, ties to the lower one — and a pixel belongs to the
// zone its CENTRE lies in. Integer pitch P: c * P and lx / P. < 2^32 for the loader's 512 zones x 65535 px.
uint ZoneEdgeX(uint c) { return (2u * c * latW + cols - 1u) / (2u * cols); }
uint ZoneEdgeY(uint r) { return (2u * r * latH + rows - 1u) / (2u * rows); }
uint2 ZoneOfPixel(int2 px) {                                              // px inside the lattice
    uint2 l = uint2((uint)(px.x - (int)originX), (uint)(px.y - (int)originY));
    return uint2(((2u * l.x + 1u) * cols) / (2u * latW), ((2u * l.y + 1u) * rows) / (2u * latH));
}

// Starfield balancing (work guide S1; reference DLC dlc/fald/starfield.py, GPU-order twin dlc/fald/gpuemu.py).
// starfield._smoothstep: the denominator floor makes lo == hi a step at lo instead of a division by zero.
float StarSmooth(float lo, float hi, float x) {
    float t = saturate((x - lo) / max(hi - lo, 1e-12f));
    return t * t * (3.0f - 2.0f * t);
}
// The pull takes every pixel above its THRESHOLD T': the target while the target is well above the background (a
// soft star comes down as a whole: no bright ring around a pulled core), rising to the bottom of the speck band
// b + SPECK_LO (peak - b) — 0.25 of the way from the (interpolated) zone background to the (interpolated) zone peak —
// as target / background falls from GATE_HI to GATE_LO: a target below the sky leaves the sky alone, and out(m) stays
// monotone in m (starfield.pixel_rule; DLC tests/test_fald_transfer.py pins the constants equal). Nothing is ever
// brightened: the lift of dim specks toward the target was retired 2026-10-26 (it raised the haze it was meant to even,
// multiplied lifted stars x8-x50, and lit 1-px UI lines — a line across a zone passes the speck-area test).
static const float FALD_STAR_SPECK_LO = 0.25f;
static const float FALD_STAR_GATE_LO = 1.0f;
static const float FALD_STAR_GATE_HI = 2.0f;
// Flank zones (S1): a zone whose brightest pixel lies within FLANK_PX of the edge / corner it shares with a neighbour of
// LARGER peak whose own brightest pixel lies within starSpan px of that edge is the spill of that neighbour's star, not
// an independent dim star: it carries no weight in the target average (starfield.FLANK_PX; starSpan = CB word 87, 12 px at
// areaHi 160).
static const int FALD_STAR_FLANK_PX = 2;
// S0's cross-run probe: a run that climbs to PROBE_F0 .. PROBE_F1 times the zone's own peak is the flank of a brighter
// feature across the border (no length of this zone's); and the gate G = saturate(GATE_INV * sparse).
static const float FALD_STAR_PROBE_F0 = 1.25f;
static const float FALD_STAR_PROBE_F1 = 2.0f;
static const float FALD_STAR_GATE_INV = 10.0f;
// A zone whose peak is not more than max(ABS, REL * peak) above its background is flat — no speck to speak of: not
// star-like, and the area quotient is never formed (starfield.FLAT_ABS / FLAT_REL).
static const float FALD_STAR_FLAT_ABS = 1e-6f;
static const float FALD_STAR_FLAT_REL = 0.02f;
// A pull that ends within this (relative) of the pixel itself is no pull: the pixel is returned untouched. The
// background floor is exp(bilinear ln b) — equal to b only to rounding — so without it a sky ABOVE the target (cap_nits
// or target_gain below the sky) would be rewritten as exp(log(sky)) instead of staying bit-identical (starfield.PULL_EPS).
static const float FALD_STAR_PULL_EPS = 1e-5f;
// balance_image for one pixel: img = as-if-white nits per channel of the SOURCE frame, px = the frame pixel. The plan
// texture holds one texel per zone, so clamped hardware bilinear at FineUV (texel coordinate
// (px - origin + 0.5) / pitch - 0.5) IS starfield._bilinear_zones: interpolation between zone CENTRES, the border
// zones' values held outside the outermost centres (t18's ln background and near likewise). The protection (near) is
// interpolated on its own and applied per pixel, so a star drifting away from solid content gains weight continuously.
// OWN-ZONE GATE: a pixel is acted on only as far as the zone it lies in is a star zone (nearest-zone Load of its gate G,
// 0..1, a factor on the weight) — a non-star shape in a zone that merely CARRIES its neighbours' weight (G = 0) is never
// touched, and a feature growing out of the star range lets go continuously. ONE scale for the three channels; a pixel nothing acts on is returned untouched (bit-identical), not as exp(log(x)). A pull stops at the
// (interpolated) zone background — a target below the sky must not dig a hole into it — and never ends above the pixel
// itself (a neighbour zone's brighter background, interpolated in, must not brighten it). px lies inside the lattice
// (the statistic pass sweeps lattice cells, the pixel pass returns the source outside it).
float3 Balance(float3 img, int2 px) {
    float m = max(img.r, max(img.g, img.b));
    if (!(m > 0.0f)) return img;                                          // the cheap tests first: black pixels ...
    uint2 zone = ZoneOfPixel(px);                                         // integer math, as view 9
    float gate = starPlan2Tex.Load(int3((int2)zone, 0)).z;                // ... and the own-zone gate, before the two taps
    if (!(gate > 0.0f)) return img;
    float2 uv = FineUV(float2(px));
    float4 plan = starPlanTex.SampleLevel(linearClamp, uv, 0);           // w0, ln target, (unused, 0), ln peak
    float2 p2 = starPlan2Tex.SampleLevel(linearClamp, uv, 0).xy;         // ln background, near
    float wPx = gate * plan.x * (1.0f - StarSmooth(starNbLo, starNbHi, p2.y));
    if (!(wPx > 0.0f)) return img;
    float safe = max(m, 1e-12f);
    float tPx = exp(plan.y);
    float bPx = exp(p2.x);                                                        // >= 1e-12: a black sky gates fully open
    float spanPx = exp(plan.w) - bPx;
    // the pull threshold T': the target while it is well above the background (the whole profile of a soft star comes
    // down together), rising to the bottom of the speck band as target / background falls from GATE_HI to GATE_LO — the
    // sky is never reached. out(m) = m up to T', m^(1 - a) T'^a above it: MONOTONE in m (no bright ring, no "donut")
    float g = StarSmooth(FALD_STAR_GATE_LO, FALD_STAR_GATE_HI, tPx / bPx);
    float tFloor = bPx + FALD_STAR_SPECK_LO * max(spanPx, 0.0f);
    float lnTp = lerp(log(max(tPx, tFloor)), plan.y, g);
    if (!(m > exp(lnTp))) return img;                                             // at / below T': untouched
    float lnShown = log(min(safe, white));                                        // from the level the panel SHOWS (clips at white)
    float outM = exp(lnShown + wPx * starEven * (lnTp - lnShown));                // pulled toward T' (log domain)
    outM = max(outM, min(bPx, safe));                                             // ... never below the background
    if (!(outM < safe * (1.0f - FALD_STAR_PULL_EPS))) return img;
    return img * (outM / safe);
}

// Raw per-sample gain with clamp and deep-dark fade (used by the gain pass; the pixel pass reads the
// smoothed version from gainTex).
float RawGain(float bTrue, float bEst) {
    bTrue = max(bTrue, 0.0f);
    float gain = clamp(bEst / max(bTrue, 1e-9f), gainMin, gainMax);
    float wfade = smoothstep(fadeLo, fadeHi, bEst);
    return 1.0f + (gain - 1.0f) * wfade;
}

// Pedestal term per channel (correct.py pedestal_adjust), as-if-white nits, BEFORE the fades. mode 0 = "white":
// tminV = tmin on all channels, one common factor on the subtraction vector so no channel goes below zero (the
// 2026-09-12 rule: the same amount from all channels, limited by the darkest one; a per-channel clip of a WHITE
// pedestal zeroed R/G and left B -> blue rims on dark edges). mode 1 = "channel": tminV = tmin * the file's leak
// colour, each channel floors on its own. delta_c = ref - actual (uniform field of the pixel's own level vs this
// context); delta > 0 is a plain lift.
float3 PedestalAdjust(float3 img, float s, float bTrue, uint mode) {
    float3 tminV = (mode == 1) ? float3(tminR, tminG, tminB) : float3(tmin, tmin, tmin);
    float3 pedRef = white * DriveOf(s) * tminV;    // pedestal a uniform field of this level carries
    float3 ped = white * bTrue * tminV;            // pedestal in THIS context
    float3 delta = pedRef - ped;
    if (mode == 1) return max(delta, -img);
    float f = 1.0f;
    if (delta.r < 0.0f) f = min(f, img.r / -delta.r);
    if (delta.g < 0.0f) f = min(f, img.g / -delta.g);
    if (delta.b < 0.0f) f = min(f, img.b / -delta.b);
    return delta * f;
}

// The fade weight the correction applies at this pixel (deep-dark fade on B_est x pixel-luminance fade).
float FadeWeight(float maxc, float bEst) {
    float wfade = smoothstep(fadeLo, fadeHi, bEst);
    if (lumFadeHi > lumFadeLo) wfade *= smoothstep(lumFadeLo, lumFadeHi, maxc);
    return wfade;
}

// The pedestal term as applied (as-if-white nits, fades included). pedMode 1 splits it: the white part (the "white"
// rule) keeps the correction's fade, the COLOUR part (adj_channel - adj_white, luminance-neutral) runs at chromaGain
// with its own pixel-luminance fade (chromaLo/Hi; 0/0 = none) on top of the B_est deep-dark fade.
float3 PedestalTerm(float3 img, float s, float bTrue, float bEst, float maxc, uint mode) {
    float3 a0 = PedestalAdjust(img, s, bTrue, 0u);
    float wfade = FadeWeight(maxc, bEst);
    if (mode != 1) return a0 * wfade;
    float3 a1 = PedestalAdjust(img, s, bTrue, 1u);
    float wchroma = smoothstep(fadeLo, fadeHi, bEst);
    if (chromaHi > chromaLo) wchroma *= smoothstep(chromaLo, chromaHi, maxc);
    return a0 * wfade + (a1 - a0) * chromaGain * wchroma;
}

// correct.py::correct_image for one pixel. img = as-if-white nits per channel (original frame);
// gs = gainTex sampled at the pixel: .x the (smoothed) gain, .y the smoothed B_est of the ceiling.
// Ceiling rule (work guide C10 + C11, 2026-09-15): ONE scale for all three channels (hue cannot rotate). Darkening
// applies the full gain; brightening goes through a soft knee on the brightest channel toward the LCD ceiling
// C = white * B_est — identity up to FALD_KNEE_START * C, then a smooth roll-off that never ends below the original
// and asymptotes to max(original, C): the layer never brightens INTO the (low-passed) ceiling (isolated highlights keep their
// gradients) and saturated highlights keep their request. The scale always lies between 1 and the gain, so no fade
// gate is needed (the fades already pulled the gain toward 1).
// C15 (2026-09-22): the ceiling's B_est is gs.y, low-passed exactly like the gain — NOT the per-pixel bEst. The fitted
// estimate kernel peaks sharply at every LED sample point; inside a small bright shape the per-pixel ceiling therefore
// let the knee brighten only near the LEDs, which printed the zone lattice once the knee bound (>= ~500 nits; owner
// photos + gpuemu, results/phone_camera_2026-09-22/circles_xraw/). The pedestal term's fade keeps the per-pixel bEst.
float3 Correct(float3 img, float bTrue, float bEst, float2 gs) {
    float gain = gs.x;
    float maxc = max(img.r, max(img.g, img.b));
    float s = min(maxc, white);
    bTrue = max(bTrue, 0.0f);
    // pixel-luminance fade (doc S33): no baseline below ~1 nit -> the correction ramps in over lumFadeLo..lumFadeHi
    // of the pixel's own level (applied after the gain low-pass, per pixel; gainTex/debug view stay unfaded)
    if (lumFadeHi > lumFadeLo) gain = 1.0f + (gain - 1.0f) * smoothstep(lumFadeLo, lumFadeHi, maxc);
    float3 u = img + PedestalTerm(img, s, bTrue, bEst, maxc, pedMode);   // GUI toggle: 0 white, 1 per-channel
    float m = max(u.r, max(u.g, u.b));
    float ge = gain;
    if (gain > 1.0f && m > 1e-9f) {
        float cap = white * max(gs.y, 1e-9f);
        float C = (FALD_KNEE_CAP_TRUST > 0.0f) ? min(white, cap / FALD_KNEE_CAP_TRUST) : white;
        float a = m * gain;
        float K = a;
        if (a > FALD_KNEE_START * C) {
            float t = (a / C - FALD_KNEE_START) / (1.0f - FALD_KNEE_START);
            K = C * (FALD_KNEE_START + (1.0f - FALD_KNEE_START) * t / (1.0f + t));
        }
        ge = max(m, K) / m;
    }
    return max(u * ge, 0.0f);
}
)" /* the third seam of the common source (same 16380-byte cap) */ R"(
// Zone sweeps — the statistic pass and starfield S0 (work guide C14). A zone's pixels k = 0 .. n - 1
// (row-major inside the zone) are cut into slices of FALD_ZONE_SLICE_PX; each (zone, slice) is one 256-thread group
// (SV_GroupID.xy = the zone, .z = the slice), so the sweep's parallelism is pixels / FALD_ZONE_SLICE_PX whatever the zone
// count. One group per zone ran an 8 x 2 edge-lit lattice at 6 ms and a 1 x 1 at 111 ms per frame on an RTX 5090.
// A zone of ONE slice (n <= FALD_ZONE_SLICE_PX: every mini-LED lattice at 4K down to ~2000 zones) is finished by its own
// group exactly as before (bit-identical). With more slices each group writes its partial (ZonePart, u2) and the pass's
// combine variant (compiled with FALD_ZONE_COMBINE, one group per zone) folds them — thread t the slices t, t + 256, ...
// in order, then the same tree — and finishes the zone. C++: FALD_ZONE_SLICE_PX / FaldZoneSlices (below the shaders);
// DLC gpuemu.Emu.zone_pow_sum emulates the order. Each zone sweeps its OWN zw x zh pixels (ZoneEdgeX / Y; a fractional
// pitch makes zones differ by one pixel); the slice count is the WIDEST zone's (cellW x cellH), so a narrower zone's last
// slice may hold no pixel — its group writes the identity partial (max 0, sums 0, min 3e38, count 0) and the fold is
// unchanged.
static const uint FALD_ZONE_SLICE_PX = 4096u;
struct ZonePart { float4 f; uint4 u; };
uint ZoneSlices() { return (cellW * cellH + FALD_ZONE_SLICE_PX - 1u) / FALD_ZONE_SLICE_PX; }
uint ZonePartIndex(uint cx, uint cy, uint s) { return (cy * cols + cx) * ZoneSlices() + s; }
// statKind 1 only: the statistic pass's second record per slice (f.x = the slice's sum of ln max(s, ctxEps)), in the
// buffer's second half (the hosts size it 2 x for an FLD5 file: FaldZonePartRecords). Starfield S0 carries it in u.w.
uint ZoneCtxPartIndex(uint cx, uint cy, uint s) { return cols * rows * ZoneSlices() + ZonePartIndex(cx, cy, s); }

// The P10 zone statistic (statKind 1, FLD5; DLC gpuemu Emu._zone_drive_from_sums, op for op): peak / total = the floored
// lit max / sum (as the area law), lnSum = sum over ALL the zone's n pixels of ln max(s, ctxEps), s = min(mc, white).
// m = the geometric mean, w = m / (m0 + m), gamma = gLit + (1 - gLit)(1 - w), stat = peak min(1, total / (A0 peak))^gamma,
// drive = max(DriveOf(stat), floor (1 - w) DriveOf(peak)); a zone without a lit pixel drives 0 (DriveOf(0)).
float FaldCtxDrive(float peak, float total, float lnSum, uint n) {
    const float m = exp(lnSum / (float)n);
    const float w = m / (ctxM0 + m);
    const float gam = ctxGLit + (1.0f - ctxGLit) * (1.0f - w);
    const float frac = saturate(total / max(area0 * peak, 1e-9f));   // = min(1, .): total >= 0 (saturate: pow's base is >= 0)
    const bool has = peak > 0.0f;
    const float stat = has ? peak * pow(frac, gam) : 0.0f;
    const float fl = has ? ctxFloor * (1.0f - w) * DriveOf(peak) : 0.0f;
    return max(DriveOf(stat), fl);
}

)" /* the fourth seam: the always-on core KC5 (shared/fald_core2.h; off = coreFlags 0, CoreGain = identity). The hosts bind
      t48 per consumer: round 0's cap for the round-1 statistic (compute), round 1's for the pixel pass. */ R"(
cbuffer FaldCoreCB : register(b3) {
    uint coreFlags; uint _corePad1; uint _corePad2; uint _corePad3;      // flags (fald_core_mode.h): bit 0 alpha, 3 the fine
                                                                         // grid, 6 the cap, 7 alpha's level law (KC5 = all four)
    float coreMuInf; float coreLh; float coreZ; float coreKStart;        // alpha(L) = clamp(muInf L / (L + Lh) - z, 0, 1)
    float coreBeta; float coreTau; uint _corePad10; uint _corePad11;     // the spread gate
    float coreW0; float coreW1; float coreW2; float coreW3;              // the sigma-0.7 Gaussian's taps (centre .. 3)
};
Texture2D<float4> coreStatTex  : register(t40);   // P, M, lnG (stat round 0)
Texture2D<float4> coreZoneTex  : register(t41);   // alpha_z, k, ln P
Texture2D<float>  coreNodeDTex : register(t48);   // the brightening cap A on the FINE grid (this round)
// Correct's gain at both call sites (fald_core2.h): brightening shrunk by alpha and capped at A; darkening untouched.
// With coreFlags 0 (the core off, b3 bound with zeros or not at all) the input is returned unchanged.
float2 CoreGain(float2 g, float2 px) {
    if ((coreFlags & 3u) == 0u || !(g.x > 1.0f)) return g;
    float lg = log(g.x);
    const float2 uv = FineUV(px);
    if ((coreFlags & 1u) != 0u) lg *= saturate(coreZoneTex.SampleLevel(linearClamp, uv, 0).x);
    if ((coreFlags & 64u) != 0u) lg = min(lg, max(coreNodeDTex.SampleLevel(linearClamp, uv, 0), 0.0f));   // the cap A
    g.x = exp(lg);
    return g;
}
float CoreW(int d) { d = abs(d); return d == 0 ? coreW0 : (d == 1 ? coreW1 : (d == 2 ? coreW2 : coreW3)); }

// The change-driven path's indirect arguments (shared/fald_change.h FALD_ARGS_*: byte offsets, 3 uints a dispatch, 4 a
// draw). Two raw buffers of this one layout: the decide pass writes the passes' arguments into the first and the LATE
// ones — the two statistic sweeps', the pixel pass's — into the second; a pass that COMPARES its own output with the
// previous run's (S1 / S2: the starfield plan; the core's Z2: alpha_z; a round's last cap pass) and finds it moved
// re-orders what reads that output by storing into the late buffer itself (the macros below; every thread that sees a
// difference stores the same words), so no decide stage follows it — and no dispatch writes the buffer its own arguments
// come from.
static const uint ARGS_STAR_S1 = 0, ARGS_STAR_S2 = 16, ARGS_STAT0_FULL = 32, ARGS_STAT0_FULL_COMBINE = 48, ARGS_STAT0_PART = 64,
                  ARGS_STAT0_PART_COMBINE = 80, ARGS_CONV0 = 96, ARGS_GAIN0 = 112, ARGS_STAT1_FULL = 128, ARGS_STAT1_FULL_COMBINE = 144,
                  ARGS_STAT1_PART = 160, ARGS_STAT1_PART_COMBINE = 176, ARGS_CONV1 = 192, ARGS_GAIN1 = 208, ARGS_PIXEL = 224,
                  ARGS_STAR_S0_FULL = 240, ARGS_STAR_S0_FULL_COMBINE = 256,
                  ARGS_CORE_LATTICE = 272, ARGS_CORE_FINE0 = 288, ARGS_CORE_FINE1 = 304,   // the always-on core (fald_core2.h)
                  ARGS_PIXEL_RECTS = 320, ARGS_STAR_S0_PART = 336, ARGS_STAR_S0_PART_COMBINE = 352,   // the complements (fald_change.h)
                  ARGS_STAT0_STAR = 368, ARGS_STAT0_STAR_COMBINE = 384, ARGS_STAR_S3 = 400;   // the fused star graph
// a statistic sweep over the WHOLE lattice instead of the touched zones (FULL / FULLC / PART / PARTC = its slots)
#define FALD_ORDER_SWEEP_FULL(buf, FULL, FULLC, PART, PARTC) { \
    buf.Store3(FULL, uint3(cols, rows, ZoneSlices())); buf.Store3(FULLC, uint3(cols, rows, 1u)); \
    buf.Store3(PART, uint3(0u, 0u, 0u)); buf.Store3(PARTC, uint3(0u, 0u, 0u)); }
// the pixel pass over the WHOLE frame instead of the present's rects
#define FALD_ORDER_PIXEL_FULL(buf) { buf.Store4(ARGS_PIXEL, uint4(3u, 1u, 0u, 0u)); buf.Store4(ARGS_PIXEL_RECTS, uint4(3u, 0u, 0u, 0u)); }

// The fused star graph (the rules above g_faldStarFuseSource; C++ FaldCBParams starFuse / starRunSeq, 0 with the starfield
// off): starFuse 0 = S0 + round 0's whole sweep, 1 = fused, 2 = fused and this run HELD the plan (new pixels, standing gate).
#define starFuse _pad85
#define starRunSeq _pad86
// The star passes' length scale in px (C++ FaldStarSpan(areaHi) = floor(sqrt(areaHi)), 4..31; 0 with the starfield off): S0's
// probe walks 2 * starSpan px each way and calls a run of starSpan .. 2 * starSpan px a line; S1's flank test.
#define starSpan _pad87
// zone z's threshold as-if-white nits: Balance leaves every pixel of the zone at or below it untouched (0 unfused: Balance
// itself decides, black pixels aside)
float StarZoneThr(uint z) {
    float thr = 0.0f;
    [branch] if (starFuse != 0u) thr = asfloat(starGateTex[z]);
    return thr;
}
// A zone's stamp in changeFlags[4 + z] (fald_change.h): (starRunSeq << 3) | bits; another run's counts as none.
#define FALD_STAR_STAMPED(s) (((s) & ~7u) == (starRunSeq << 3))
#define FALD_STAR_STAMP(flags, z, bit) { const uint st_ = flags[4u + (z)]; \
    flags[4u + (z)] = (FALD_STAR_STAMPED(st_) ? st_ : (starRunSeq << 3)) | (bit); }
)";

// Pass 1: per-cell area statistic -> drive. One thread group per cell, 256 threads sweep the block.
// With a boost LUT (boostN != 0) the same sweep counts the zone's pixels above boostLitNits / boostDimNits and writes
// the zone's NON-BLACK flag (u1) — on the frame the PANEL receives: the source in round 0, the corrected frame in
// round 1 (DLC correct_image re-reads the boost from each round's request). boostRule 1 (LIT-or-MEAN, C12b) also sums
// nits^boostMeanGamma over the zone's pixels (exp(gamma * log) under mc > 0: no pow(0) / negative / NaN case) and
// replaces the DIM test by mean >= boostMeanThresh; rule 0 computes exactly what it did before the rule existed.
// Zones of more than FALD_ZONE_SLICE_PX pixels are swept in slices (the rules above ZoneSlices in the common source).
// The frame's LED boost (2026-10-22, work guide core-speed; before: a 1-group pass per round, ~5-18 us of a dispatch each):
// every finished zone adds (its new flag - its old flag) to boostCount[round], so the counter is the map's non-black zone
// count after any sweep, full or partial (the flag map and the counter start zeroed; a device loss rebuilds them); the
// decide pass (g_faldDecideSource) that follows each round's sweep reads it and looks the staircase up by COUNT exactly
// as FaldModel.boost_of_fraction (the last step whose first count is <= N; below the first step 1) into the 2 x 1
// texture the conv reads. An integer count in any order: the same N, the same step, bit for bit the separate pass.
// The partial path (shared/fald_change.h; runMode): the group's zone comes from the touched-zone list, and a drive or a
// flag that differs from the texture's previous value sets changeFlags[round] — a zone the rects did not touch has the
// same pixels, so its values stand unchanged.
// With the fused star graph round 0 runs this pass over S3's zone list alone (t38 = the star list; runMode 1 on the partial
// path, 3 on the full one), and both rounds call Balance only for pixels above the zone's threshold (StarZoneThr: at or
// below it Balance returns the pixel itself; unfused the threshold is 0 = Balance's own first test).
inline const char* g_faldStatSource = R"(
RWTexture2D<float> driveOut : register(u0);
RWTexture2D<float> activeOut : register(u1);
RWStructuredBuffer<ZonePart> zonePart : register(u2);   // slice partials (zones of more than one slice only)
RWStructuredBuffer<uint> boostCount : register(u3);     // [round] = the non-black zones of that round's map (boost LUT only):
                                                        // every finished zone adds (new flag - old flag), so the count
                                                        // follows the map whether the sweep is full or partial
RWTexture2D<float4> coreStatOut : register(u4);          // the always-on core (fald_core2.h), round 0 only: P, M, lnG over
                                                        // ALL the zone's pixels (null = the core off: never written)
RWStructuredBuffer<uint> changeFlags : register(u5);    // the partial path: [round] = a drive / flag of that round moved,
                                                        // [2] = the starfield's S0 moved, [3] = the caller's "the frame changed
                                                        // everywhere" (read and cleared by the decide pass; fald_change.h);
                                                        // [0] bit 1 (2u) = a zone's core statistics moved, bit 2 (4u) = a
                                                        // node peak moved (fald_change.h has every bit)
RWTexture2D<uint> coreNodePeakOut : register(u6);        // core round 3: per FINE node the peak min(mc, white) of the pixels whose
                                                        // nearest node it is — the finished zone's S x S nodes stored whole
RWStructuredBuffer<uint> coreNodePart : register(u7);    // core round 3, lattices of more than one slice: each slice's S x S node
                                                        // peaks ([ZonePartIndex * S * S + node]), folded by the combine variant
groupshared uint gNodeMax[256];                          // round 3: this zone's S x S node peaks (asuint, S <= 16)
groupshared float gMax[256];
groupshared float gSum[256];
groupshared uint gLit[256];
groupshared uint gDim[256];
groupshared float gPow[256];
groupshared float gCMax[256];
groupshared float gCSum[256];
groupshared float gCLn[256];
groupshared float gLnS[256];                                     // statKind 1: sum of ln max(s, ctxEps) (FaldCtxDrive)

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint2 zone = SweepZone(gid);                                  // the group's zone (full sweep) or the list's (partial)
    uint cx = zone.x, cy = zone.y;
    uint x0 = ZoneEdgeX(cx), y0 = ZoneEdgeY(cy);                  // the zone's own pixels (lattice-local)
    uint zw = ZoneEdgeX(cx + 1u) - x0, zh = ZoneEdgeY(cy + 1u) - y0;
    uint n = zw * zh;
    float m = 0.0f, sum = 0.0f;
    uint lit = 0, dim = 0;
    float powSum = 0.0f;
    const bool ctxStat = statKind == 1u;                          // P10 (FLD5): every round's zones (FaldCtxDrive)
    float lnS = 0.0f;
    const bool coreOn = roundIdx == 0 && (coreFlags & 3u) != 0u;   // core round 2: the source's zone statistics
    const bool coreNodes = coreOn && (coreFlags & 8u) != 0u && sub <= 16u;   // round 3: the per-node peaks too
    float cMax = 0.0f, cSum = 0.0f, cLn = 0.0f;
    if (coreNodes) { gNodeMax[tid.x] = 0u; }
    GroupMemoryBarrierWithGroupSync();
#ifdef FALD_ZONE_COMBINE
    for (uint s = tid.x; s < ZoneSlices(); s += 256) {            // the zone's slice partials, in order
        ZonePart q = zonePart[ZonePartIndex(cx, cy, s)];
        m = max(m, q.f.x); sum += q.f.y; powSum += q.f.z; lit += q.u.x; dim += q.u.y;
        if (coreOn) { cMax = max(cMax, q.f.w); cSum += asfloat(q.u.z); cLn += asfloat(q.u.w); }
        [branch] if (ctxStat) lnS += zonePart[ZoneCtxPartIndex(cx, cy, s)].f.x;
    }
    if (coreNodes && tid.x < sub * sub) {                         // the zone's node peaks: the max over its slices' partials
        uint v = 0u;
        for (uint s2 = 0; s2 < ZoneSlices(); s2++) v = max(v, coreNodePart[ZonePartIndex(cx, cy, s2) * sub * sub + tid.x]);
        gNodeMax[tid.x] = v;
    }
#else
    uint kEnd = min(n, (gid.z + 1u) * FALD_ZONE_SLICE_PX);
    // thread t sweeps k = t, t + 256, ... of its slice (the same pixels in the same order as ever); k = ly * zw + lx is
    // stepped with a carry (256 = sq * zw + sr) instead of a division and a modulo per pixel
    uint kS = gid.z * FALD_ZONE_SLICE_PX + tid.x, lx = kS % zw, ly = kS / zw, sq = 256u / zw, sr = 256u % zw;
    const float starThr = StarZoneThr(cy * cols + cx);            // nothing at / below it is balanced
    for (uint k = kS; k < kEnd; k += 256, ly += sq + ((lx + sr >= zw) ? 1u : 0u), lx = (lx + sr >= zw) ? lx + sr - zw : lx + sr) {
        uint px = originX + x0 + lx;
        uint py = originY + y0 + ly;
        if (px >= frameW || py >= frameH) continue;
        float3 img = PanelNits(frameTex.Load(int3(px, py, 0)).rgb);
        [branch] if (max(img.r, max(img.g, img.b)) > starThr) {
            if (starOn != 0u) img = Balance(img, int2((int)px, (int)py));   // the frame the layer works on (S1)
        }
        if (roundIdx == 1) {
            float bT, bE; SampleFields(float2((float)px, (float)py), bT, bE);
            float2 g = gainTex.SampleLevel(linearClamp, FineUV(float2((float)px, (float)py)), 0);
            img = Correct(img, bT, bE, CoreGain(g, float2((float)px, (float)py)));
        }
        float mc = max(img.r, max(img.g, img.b));
        float s = min(mc, white);
        if (s > driveFloor) { m = max(m, s); sum += s; }
        [branch] if (ctxStat) lnS += log(max(s, ctxEps));
        if (coreOn) { cMax = max(cMax, s); cSum += mc; cLn += log(max(mc, 0.05f)); }
        if (coreNodes) {                                          // the pixel's NEAREST fine node, inside this zone
            const float tx = ((float)(px - originX) + 0.5f) * (float)(cols * sub) / (float)latW - 0.5f;
            const float ty = ((float)(py - originY) + 0.5f) * (float)(rows * sub) / (float)latH - 0.5f;
            const int nx = clamp((int)floor(tx + 0.5f) - (int)(cx * sub), 0, (int)sub - 1);
            const int ny = clamp((int)floor(ty + 0.5f) - (int)(cy * sub), 0, (int)sub - 1);
            InterlockedMax(gNodeMax[ny * (int)sub + nx], asuint(s));
        }
        if (boostN != 0u) {
            if (mc > boostLitNits) lit++;
            if (mc > boostDimNits) dim++;
            if (boostRule == 1u && mc > 0.0f) powSum += exp(boostMeanGamma * log(mc));
        }
    }
#endif
    // The boost counts (lit, dim, powSum) are REDUCED only with a boost LUT (boostN: a CB word, the same branch for the
    // whole group): without one every thread's are 0 / 0 / +0, so [0] already holds the sums the slice partial below
    // writes, and nothing else reads them.
    const bool boostSums = boostN != 0u;   // (named: DLC pins the count of the two boost gates)
    gMax[tid.x] = m; gSum[tid.x] = sum;
    gLit[tid.x] = lit; gDim[tid.x] = dim;
    gPow[tid.x] = powSum;
    if (coreOn) { gCMax[tid.x] = cMax; gCSum[tid.x] = cSum; gCLn[tid.x] = cLn; }
    [branch] if (ctxStat) gLnS[tid.x] = lnS;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128; stride > 0; stride >>= 1) {
        if (tid.x < stride) {
            gMax[tid.x] = max(gMax[tid.x], gMax[tid.x + stride]);
            gSum[tid.x] += gSum[tid.x + stride];
            [branch] if (ctxStat) gLnS[tid.x] += gLnS[tid.x + stride];
            if (boostSums) {
                gLit[tid.x] += gLit[tid.x + stride];
                gDim[tid.x] += gDim[tid.x + stride];
                gPow[tid.x] += gPow[tid.x + stride];
            }
            if (coreOn) {
                gCMax[tid.x] = max(gCMax[tid.x], gCMax[tid.x + stride]);
                gCSum[tid.x] += gCSum[tid.x + stride];
                gCLn[tid.x] += gCLn[tid.x + stride];
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
#ifndef FALD_ZONE_COMBINE
    if (ZoneSlices() > 1u) {                                      // one slice of a larger zone: its partials, finished later
        if (coreNodes && tid.x < sub * sub) coreNodePart[ZonePartIndex(cx, cy, gid.z) * sub * sub + tid.x] = gNodeMax[tid.x];
        if (tid.x == 0) {
            ZonePart q;
            q.f = float4(gMax[0], gSum[0], gPow[0], coreOn ? gCMax[0] : 0.0f);
            q.u = uint4(gLit[0], gDim[0], coreOn ? asuint(gCSum[0]) : 0u, coreOn ? asuint(gCLn[0]) : 0u);
            zonePart[ZonePartIndex(cx, cy, gid.z)] = q;
            if (ctxStat) { q.f = float4(gLnS[0], 0.0f, 0.0f, 0.0f); q.u = uint4(0u, 0u, 0u, 0u); zonePart[ZoneCtxPartIndex(cx, cy, gid.z)] = q; }
        }
        return;
    }
#endif
    if (coreNodes && tid.x < sub * sub) {                         // the finished zone's node peaks, stored whole (an order-free
        const uint2 node = uint2(cx * sub + tid.x % sub, cy * sub + tid.x / sub);   // max: = the prototype's cleared InterlockedMax map);
        if (RunModePartial() != 0u && coreNodePeakOut[node] != gNodeMax[tid.x]) InterlockedOr(changeFlags[0], 4u);   // moved -> the caps
        coreNodePeakOut[node] = gNodeMax[tid.x];
    }
    if (tid.x == 0) {
        float drive;
        if (ctxStat) drive = FaldCtxDrive(gMax[0], gSum[0], gLnS[0], n);   // P10 (FLD5)
        else {
            float stat = min(gMax[0], gSum[0] / area0);   // min(brightest lit px, sum lit nits*px^2 / A0)
            drive = DriveOf(stat);
        }
        // the partial path (1 = touched list, 2 = full-lattice sweep inside a partial run): a drive that moved flags this round
        if (RunModePartial() != 0u && driveOut[uint2(cx, cy)] != drive) InterlockedOr(changeFlags[roundIdx], 1u);
        driveOut[uint2(cx, cy)] = drive;
        if (coreOn) {                                 // P, M, lnG over ALL the zone's pixels (round 0; fald_core2.h) — on the
            const float M = gCSum[0] / (float)n;      // partial path a value that moved flags the core (bit 1 of [0])
            const float4 cs = float4(gCMax[0], M, gCLn[0] / (float)n, 0.0f);
            if (RunModePartial() != 0u && any(coreStatOut[uint2(cx, cy)].xyz != cs.xyz)) InterlockedOr(changeFlags[0], 2u);
            coreStatOut[uint2(cx, cy)] = cs;
        }
        if (boostN != 0u) {
            // LIT-or-DIM / LIT-or-MEAN (FaldModel.active_zones): fractions of the zone's pixels (the lattice lies inside
            // the frame — FaldLatticeFits — so every zone has its zw * zh of them)
            float litF = (float)gLit[0] / (float)n;
            float dimF = (float)gDim[0] / (float)n;
            bool second = (boostRule == 1u) ? (gPow[0] / (float)n >= boostMeanThresh) : (dimF > boostDimFrac);
            bool active = litF > boostLitFrac || second;
            // the round's non-black count follows the flag map: + (new - old) per zone (the map starts all zero)
            uint newA = active ? 1u : 0u, oldA = (activeOut[uint2(cx, cy)] > 0.5f) ? 1u : 0u;
            if (newA != oldA) {
                InterlockedAdd(boostCount[roundIdx], newA - oldA);
                if (RunModePartial() != 0u) InterlockedOr(changeFlags[roundIdx], 1u);
            }
            activeOut[uint2(cx, cy)] = active ? 1.0f : 0.0f;
        }
    }
}
)";

// =====================================================================================================================
// STARFIELD BALANCING — THE RULES (2026-09-19; step 2, the blended background, the probe and the continuous gate, 2026-12-16;
// experimental, default off). Reference: DLC dlc/fald/starfield.py
// (module docstring = this text), GPU-order twin dlc/fald/gpuemu.py; tests DLC tests/test_fald_starfield*.py.
// s = a pixel's brightest channel (as-if-white nits) clipped to white; ss = StarSmooth; all zone textures cols x rows
// RGBA32F with texel centres = zone centres.
//
// Per zone                                                                                          pass  texture.channel
//   peak, total   floored statistic (pixels above driveFloor), has = peak > 0, drive = DriveOf(min(peak, total / A0))  S0
//   peakAll, sumAll, n   over ALL in-frame pixels (no floor)                                                 S0
//   b       = max(min, 0.75 max(GM - 4 eps, 0)), GM = exp(sum ln max(s, eps) / n), eps = max(ctxEps, 1e-6): the zone's
//             BACKGROUND over the same pixels: its darkest one, or most of their geometric mean (one dead pixel in a lit sky
//             must not turn the sky into the star's area)                                                    S0
//   arg     = ly * zw + lx of the brightest pixel (zw x zh = the zone's own size; ties: nearest a zone border, key
//             max(|2lx - (zw-1)| zh, |2ly - (zh-1)| zw), then the first in row-major order)                 S0   bg.y
//   speck   = peakAll - b > max(FLAT_ABS 1e-6, FLAT_REL 0.02 * peakAll)                                     S0
//   a_eff   = (sumAll - b n) / (peakAll - b)   px^2 at the peak level above the background (0 if !speck)    S0
//   the PROBE, only where has && speck && a_eff < areaHi: from arg along +x, -x, +y, -y, at most 2 span px each way and ACROSS
//             zone borders (the lattice's in-frame pixels), a run lasts while s >= b + (peakAll - b) / 2; span = floor(sqrt(
//             areaHi)) in 4..31; h, v = the horizontal / vertical run through arg, px; mx = the largest s on the four runs
//     own   = 1 - ss(PROBE_F0 1.25, PROBE_F1 2, mx / peakAll)   0 = the runs climb into a brighter feature: a flank, its length
//             is not this zone's
//     line  = own * ss(span, 2 span, max(h, v))                 1 = a line (a UI rule, a window border, text underlining)
//     area  = max(a_eff, own * pi / 4 * h * v)                  the true size of a feature cut by a zone border; no probe: a_eff,
//             line 0                                                                                        S0   bg.w = area
//   sparse  = (1 - ss(areaLo, areaHi, area)) (1 - line) [x 1 - ss(peakHi, 2 peakHi, peak) if peakHi > 0], 0 unless has && speck   stat.z
//   solid   = (1 - sparse) * drive * has                                                                    S0   stat.w
//   G       = saturate(GATE_INV 10 * sparse)          the GATE: 0 = no star zone, 1 = fully one (sparse >= 0.1)   S0   stat.y
//   near    = max over chebyshev d <= reach + 1 of solid * clamp((reach + 1 - d) / 2, 0, 1)   (tapered)     S1   plan2.y
//   w       = sparse * strength * (1 - ss(nbLo, nbHi, near))   the zone's protected weight                  S1   plan2.w
//   flank   = the zone's brightest pixel hugs (FLANK_PX 2) the edge / corner shared with a neighbour of LARGER peak whose
//             brightest pixel lies just behind it (span px): the spill of that star; n = neighbours with that
//             geometry and an EQUAL peak (a flat-topped straddler: one vote, shared);
//             wt = flank ? 0 : w / (1 + n) = the weight in the target average (a flank zone keeps w / w0_field: its
//             pixels are still acted on, with the shared target)                                          S1   w.x = wt, w.y = wt ln peak, w.z = flank
//   target  = max(exp(mean + targetSigma * std) * targetGain, keepNits), min capNits if > 0, min white; mean / std of ln peak with
//             weights wt * (E + 1 - d) / (E + 1) over box(evenReach) (tapered; the variance is summed ABOUT the mean in a
//             second sweep); own peak if no weight within reach                                             S2
//   w0_field= lerp(carry, sparse * strength, G), carry = strength * sum sparse / max(sum G, 1) over the 3x3 zones * (1 - ss(nbLo, nbHi, solid))   plan.x
//   ln_t = ln target (ln white if 0);  ln_pk = lerp(ln_t, ln peak, G);  plan.z = 0 (was the lift, retired 2026-10-26)
//                                                                                                           S2   plan.yzw
//   ln_b = ln max(b, 1e-12)                                                                                 S0   bg.x -> S1 plan2.x
// Textures: stat (S0 u0) = peak, G, sparse, solid | bg (S0 u1) = ln b, arg, total, area | w (S1 u0) = wt, wt ln peak,
//   flank, G | plan2 (S1 u1) = ln b, near, G, w | plan (S2 u0) = w0_field, ln_t, 0, ln_pk.
// Bindings: S0 reads t0 frame + t1 curve; S1 reads t16 stat + t19 bg; S2 reads t16 stat + t17 w; the statistic rounds and
//   the pixel pass (Balance) read t15 plan + t18 plan2. Order per frame: S0, S1, S2, then the unchanged layer.
//
// Per pixel (Balance; m = its brightest channel): plan and plan2.xy sampled BILINEARLY at FineUV (= between zone centres,
//   border zones held), plan2.z loaded for the pixel's OWN zone (nearest).
//   w_px = G * w0_px * (1 - ss(nbLo, nbHi, near_px)), G the own zone's;   untouched unless w_px > 0 and m > 0
//   pull threshold T' = exp(lerp(ln max(t_px, b_px + 0.25 max(pk_px - b_px, 0)), ln t_px, ss(GATE_LO 1, GATE_HI 2, t_px / b_px)))
//   m >  T'  : mc = min(m, white) (the level the panel SHOWS); out = max(exp(ln mc + w_px * even * (ln T' - ln mc)),
//              min(b_px, m))   MONOTONE in m (out(T') = T', slope 1 - w_px even >= 0, flat above white);
//              acts if out < m (1 - PULL_EPS 1e-5)
//   m <= T'  : untouched (nothing is ever brightened)
//   acts -> rgb * out / m (one scale, hue-preserving); else the pixel is returned BIT-identical.
//   Consequences: a field whose peaks all lie below keepNits is bit-identical; with the target below / near the sky a star
//   stops at the bottom of its speck band b + 0.25 (pk - b), so capNits below that is not reached.
// Settings (CB words 35, 52-65; defaults): on 0 | even 0.8, (word 53 unused, 0), targetGain 1, capNits 0 | strength 1, areaLo 40, areaHi 160,
//   peakHi 0 | nbLo 0.15, nbHi 0.30, reach 2 (0..4), evenReach 8 (0..12) | targetSigma 0 (0..4), keepNits 100 (0..10000).
//   areaLo / areaHi / reach / evenReach / keepNits can follow the panel file (AUTO: shared/fald_starfield.h
//   FaldStarfieldResolve; the PA32UCXR's files give the defaults). Word 87 = span, always derived from areaHi.
// =====================================================================================================================

// Starfield pass S0 (starOn only): the star statistic of the SOURCE frame (starfield.zone_stats / zone_levels /
// zone_plan). Two statistics per zone over every in-frame pixel, s = brightest channel clipped to white:
//   floored (exactly the statistic pass's): peak = max, sum over pixels above driveFloor -> has = peak > 0 and the
//     zone's drive DriveOf(min(peak, sum / A0));
//   un-gated (NO drive floor — real content never sits on code 0, a lit sky would count into sum / peak): peakAll = max, min,
//     sumAll, the sum of ln max(s, eps) (the geometric mean; every file, not only FLD5), n = pixel count; b (the zone's
//     BACKGROUND) = max(min, 0.75 max(GM - 4 eps, 0)).
//   a_eff = (sumAll - b n) / (peakAll - b): px^2 at the peak level ABOVE the background; a flat / near-flat zone
//     (peakAll - b <= max(FLAT_ABS, FLAT_REL peakAll)) is not star-like and the quotient is never formed;
//   the probe (a zone the area rule calls star-like only): the half-peak runs through the brightest pixel along the two axes,
//     2 * starSpan px each way, ACROSS zone borders -> `area` (a feature cut by a border gets its true size) and `lineFactor`
//     (a line is no star, however small its area inside one zone). It reads the FRAME (t0) in the combine variant too, and
//     it makes a zone's values depend on pixels up to 2 * starSpan outside it: the partial path grows the rects by that
//     much (fald_change.h FaldTouchedZones inflatePx). It reuses gMaxAll / gArg / gMin, read by every thread before;
//   sparse = (1 - smoothstep(areaLo, areaHi, area)) * lineFactor [x the peakHi term] where the peak is LIT (has), else 0;
//   solid = (1 - sparse) * drive * has — a star-free zone of a lit sky is "solid" at its dim drive (below nbLo for a
//     dark sky, so the sky does not protect the stars sitting on it);
//   gate = saturate(GATE_INV * sparse): 1 = a star zone (a lit peak that rises above the zone's own background with a
//     STAR-SIZED area above it — a grainy sky passes the flat rule but reads about half the zone), 0 = none, continuous
//     between — the carry, the peak field of the plan pass and the own-zone gate of Balance key on it;
//   arg = the brightest pixel's position inside the zone, ly * zw + lx (un-gated maximum; ties: the pixel nearest a
//     zone border — mirror-symmetric — then the first in row-major order; StarEdgeKey / StarBetter) — S1's flank test.
// u0 = (peak, gate, sparse, solid); u1 = (ln b, arg, lit sum, area) — S1 copies ln b into the texture the pixels sample.
// Zones of more than FALD_ZONE_SLICE_PX pixels are swept in slices (the rules above ZoneSlices in the common source); the
// brightest pixel's position merges across slices by the same total order (StarBetter), so it is the same pixel.
inline const char* g_faldStarStatSource = R"(
RWTexture2D<float4> starStatOut : register(u0);
RWTexture2D<float4> starBgOut : register(u1);
RWStructuredBuffer<ZonePart> zonePart : register(u2);   // slice partials (zones of more than one slice only)
RWStructuredBuffer<uint> changeFlags : register(u5);    // the partial path: [2] = a zone's stat / bg moved (the statistic pass's u5)
groupshared float gMax[256];
groupshared float gSum[256];
groupshared float gMaxAll[256];
groupshared float gMin[256];
groupshared float gSumAll[256];
groupshared uint gCount[256];
groupshared uint gArg[256];
groupshared float gLnS[256];                                     // sum of ln max(s, bgEps): the background; FaldCtxDrive

// Position of the zone's brightest pixel: k = ly * zw + lx (zw x zh = the zone's own size). Ties: the pixel nearest the
// zone border (largest key), then the first in row-major order — a total order, so the parallel reduction gives the same
// pixel whatever its shape (the emulator applies the same rule). A flat-topped speck at an edge then counts as AT the
// edge on either side.
uint StarEdgeKey(uint k, uint zw, uint zh) {
    int lx = (int)(k % zw), ly = (int)(k / zw);
    return (uint)max(abs(2 * lx - ((int)zw - 1)) * (int)zh, abs(2 * ly - ((int)zh - 1)) * (int)zw);
}
bool StarBetter(float va, uint ka, float vb, uint kb, uint zw, uint zh) {   // is (vb, kb) preferred over (va, ka)?
    if (vb != va) return vb > va;
    uint ea = StarEdgeKey(ka, zw, zh), eb = StarEdgeKey(kb, zw, zh);
    if (eb != ea) return eb > ea;
    return kb < ka;
}

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint2 zone = SweepZone(gid);                                  // the group's zone (full sweep) or the list's (partial)
    uint cx = zone.x, cy = zone.y;
    uint x0 = ZoneEdgeX(cx), y0 = ZoneEdgeY(cy);                  // the zone's own pixels (lattice-local)
    uint zw = ZoneEdgeX(cx + 1u) - x0, zh = ZoneEdgeY(cy + 1u) - y0;
    uint n = zw * zh;
    float m = 0.0f, sum = 0.0f, mAll = -1.0f, mn = 3.0e38f, sumAll = 0.0f;
    uint count = 0, kAll = 0;
    const bool ctxStat = statKind == 1u;                          // P10 (FLD5): the zone's drive of `solid`
    const float bgEps = max(ctxEps, 1e-6f);                       // (= ctxEps on every FLD5 file: the loader wants >= 1e-4)
    float lnS = 0.0f;
#ifdef FALD_ZONE_COMBINE
    for (uint s = tid.x; s < ZoneSlices(); s += 256) {            // the zone's slice partials, in order
        ZonePart q = zonePart[ZonePartIndex(cx, cy, s)];
        m = max(m, q.f.x); sum += q.f.y;
        if (StarBetter(mAll, kAll, q.f.z, q.u.x, zw, zh)) { mAll = q.f.z; kAll = q.u.x; }
        mn = min(mn, q.f.w); sumAll += asfloat(q.u.z); count += q.u.y;
        lnS += asfloat(q.u.w);
    }
#else
    uint kEnd = min(n, (gid.z + 1u) * FALD_ZONE_SLICE_PX);
    uint kS = gid.z * FALD_ZONE_SLICE_PX + tid.x, lx = kS % zw, ly = kS / zw, sq = 256u / zw, sr = 256u % zw;   // as the statistic pass
    for (uint k = kS; k < kEnd; k += 256, ly += sq + ((lx + sr >= zw) ? 1u : 0u), lx = (lx + sr >= zw) ? lx + sr - zw : lx + sr) {
        uint px = originX + x0 + lx;
        uint py = originY + y0 + ly;
        if (px >= frameW || py >= frameH) continue;          // only in-frame pixels count (n, min and sums alike)
        float3 img = PanelNits(frameTex.Load(int3(px, py, 0)).rgb);
        float s = min(max(img.r, max(img.g, img.b)), white);
        if (s > driveFloor) { m = max(m, s); sum += s; }
        if (StarBetter(mAll, kAll, s, k, zw, zh)) { mAll = s; kAll = k; }
        mn = min(mn, s); sumAll += s; count++;
        lnS += log(max(s, bgEps));
    }
#endif
    gMax[tid.x] = m; gSum[tid.x] = sum;
    gMaxAll[tid.x] = mAll; gArg[tid.x] = kAll; gMin[tid.x] = mn; gSumAll[tid.x] = sumAll; gCount[tid.x] = count;
    gLnS[tid.x] = lnS;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128; stride > 0; stride >>= 1) {
        if (tid.x < stride) {
            gMax[tid.x] = max(gMax[tid.x], gMax[tid.x + stride]);
            gSum[tid.x] += gSum[tid.x + stride];
            if (StarBetter(gMaxAll[tid.x], gArg[tid.x], gMaxAll[tid.x + stride], gArg[tid.x + stride], zw, zh)) {
                gMaxAll[tid.x] = gMaxAll[tid.x + stride]; gArg[tid.x] = gArg[tid.x + stride];
            }
            gMin[tid.x] = min(gMin[tid.x], gMin[tid.x + stride]);
            gSumAll[tid.x] += gSumAll[tid.x + stride];
            gCount[tid.x] += gCount[tid.x + stride];
            gLnS[tid.x] += gLnS[tid.x + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
#ifndef FALD_ZONE_COMBINE
    if (ZoneSlices() > 1u) {                                      // one slice of a larger zone: its partial, finished later
        if (tid.x == 0) {
            ZonePart q;
            q.f = float4(gMax[0], gSum[0], gMaxAll[0], gMin[0]);
            q.u = uint4(gArg[0], gCount[0], asuint(gSumAll[0]), asuint(gLnS[0]));
            zonePart[ZonePartIndex(cx, cy, gid.z)] = q;
        }
        return;                                                   // the whole group (a CB word decides): barriers follow
    }
#endif
    // The zone's star rule (every thread: the probe is the group's work, and its result is everyone's). S0 and S0F hold this
    // block word for word the same.
    const float peak = gMax[0], total = gSum[0];
    const float peakAll = max(gMaxAll[0], 0.0f), sumAll0 = gSumAll[0];   // (-1 = a thread / zone without an in-frame pixel)
    const uint cntU = gCount[0], arg0 = gArg[0];
    const float cnt = (float)cntU;
    const float gm = (cntU != 0u) ? exp(gLnS[0] / cnt) : 0.0f;
    const float b = (cntU != 0u) ? max(gMin[0], 0.75f * max(gm - 4.0f * bgEps, 0.0f)) : 0.0f;   // no in-frame pixel: 0, nothing acts
    const bool has = peak > 0.0f;                                 // the brightest pixel is LIT (above the drive floor)
    const float dSpan = peakAll - b;
    const bool speck = dSpan > max(FALD_STAR_FLAT_ABS, FALD_STAR_FLAT_REL * peakAll);
    const float aEff = speck ? (sumAll0 - b * cnt) / max(dSpan, 1e-12f) : 0.0f;
    const bool needProbe = has && speck && aEff < starAreaHi && starSpan > 0u;
    float area = aEff, lineFactor = 1.0f;
    [branch] if (needProbe) {                                     // (the same for the whole group: formed from its [0]s)
        GroupMemoryBarrierWithGroupSync();                        // everyone has read [0] of the arrays the probe reuses
        const uint pN = min(2u * starSpan, 64u);                  // px each way: +x, -x, +y, -y = four runs of pN in gMaxAll
        const int ax = (int)(originX + x0 + arg0 % zw);
        const int ay = (int)(originY + y0 + arg0 / zw);
        if (tid.x < 4u * pN) {
            const uint dir = tid.x / pN, stp = (tid.x % pN) + 1u;
            const int qx = ax + ((dir == 0u) ? (int)stp : ((dir == 1u) ? -(int)stp : 0));
            const int qy = ay + ((dir == 2u) ? (int)stp : ((dir == 3u) ? -(int)stp : 0));
            float ps = -1.0f;                                     // outside the lattice or the frame: ends the run
            if (qx >= (int)originX && qx < (int)(originX + latW) && qy >= (int)originY && qy < (int)(originY + latH) &&
                qx < (int)frameW && qy < (int)frameH) {
                const float3 pn = PanelNits(frameTex.Load(int3(qx, qy, 0)).rgb);
                ps = min(max(pn.r, max(pn.g, pn.b)), white);
            }
            gMaxAll[tid.x] = ps;
        }
        GroupMemoryBarrierWithGroupSync();
        if (tid.x < 4u) {                                         // one thread per run: its length and its largest pixel
            const float thr = b + 0.5f * dSpan;
            uint rLen = 0u;
            float rMax = 0.0f;
            for (uint k2 = 0u; k2 < pN; k2++) {
                const float ps2 = gMaxAll[tid.x * pN + k2];
                if (ps2 < thr) break;
                rLen++; rMax = max(rMax, ps2);
            }
            gArg[tid.x] = rLen; gMin[tid.x] = rMax;
        }
        GroupMemoryBarrierWithGroupSync();
        const float h = 1.0f + (float)(gArg[0] + gArg[1]);
        const float v = 1.0f + (float)(gArg[2] + gArg[3]);
        const float mxRun = max(max(gMin[0], gMin[1]), max(gMin[2], gMin[3]));
        const float own = 1.0f - StarSmooth(FALD_STAR_PROBE_F0, FALD_STAR_PROBE_F1, mxRun / max(peakAll, 1e-12f));
        const float lineF = own * StarSmooth((float)starSpan, (float)(2u * starSpan), max(h, v));
        area = max(aEff, own * 0.78539816f * h * v);
        lineFactor = 1.0f - lineF;
    }
    float sparse = (has && speck) ? (1.0f - StarSmooth(starAreaLo, starAreaHi, area)) * lineFactor : 0.0f;
    if (starPeakHi > 0.0f) sparse *= 1.0f - StarSmooth(starPeakHi, 2.0f * starPeakHi, peak);
    const float gate = saturate(FALD_STAR_GATE_INV * sparse);
    if (tid.x == 0) {
        float solid;
        if (ctxStat) solid = has ? (1.0f - sparse) * FaldCtxDrive(peak, total, gLnS[0], n) : 0.0f;   // P10 (FLD5)
        else solid = has ? (1.0f - sparse) * DriveOf(min(peak, total / area0)) : 0.0f;
        const float4 statV = float4(peak, gate, sparse, solid);
        const float4 bgV = float4(log(max(b, 1e-12f)), (cntU != 0u) ? (float)arg0 : 0.0f, total, area);
        // the partial path: a zone whose star statistic moved flags the starfield (its plan is then re-formed everywhere)
        if (RunModePartial() != 0u && (any(starStatOut[uint2(cx, cy)] != statV) || any(starBgOut[uint2(cx, cy)] != bgV)))
            InterlockedOr(changeFlags[2], 1u);
        starStatOut[uint2(cx, cy)] = statV;
        starBgOut[uint2(cx, cy)] = bgV;
    }
}
)";

// ---------------------------------------------------------------------------------------------------------------------
// THE FUSED STAR GRAPH (starFuse != 0): S0F -> S1 -> S2 -> S3 -> round 0's statistic over S3's list -> the unchanged rest.
// Unfused, S0 and round 0 read the whole frame one after the other although Balance changes almost none of it on a desktop.
// The skip condition. For zone z with the 3 x 3 neighbourhood N inside the lattice and d = 1 / 1024:
//   L = min_N plan.y (ln target), W = max_N plan.x (w0_field), Q = min_N plan2.y (near)
//   can = G(z) > 0 && W > 0 && !(Q >= nbHi + d),   thr = can ? exp(L - d) : FLT_MAX,   act = can && plan(z).w (ln_pk) >= L - d
// Balance returns a pixel of z unchanged when its brightest channel is <= thr, and every pixel of z when !act:
//   its samples are convex combinations of N's texels (a pixel centre of zone c reads texels c - 1 .. c + 1); W = 0 gives the
//   weight 0, Q >= nbHi a StarSmooth of exactly 1 and the weight 0; the pull threshold T' is never below exp(plan.y) >=
//   exp(L) (d is ~100 x the float32 rounding of that chain); targets are <= white, so min(m, white) <= the zone's peak decides.
//   (0 < G < 1: plan(z).w lies between ln peak and the zone's own ln target >= L, so it is >= L - d whenever ln peak is: act can
//   only err towards listing a zone whose balanced values equal its unbalanced ones.)
// So a zone with act = 0 has the SAME round-0 statistic balanced and unbalanced, and S0F's sweep is exact for it. (Tests that
// do NOT hold: own peak <= own target or <= keepNits — a neighbour without weight in reach uses its own low peak as target —
// and starEven == 0: Balance still brings pixels above white down to white.)
// S0F writes every zone's star statistic and: whole-lattice runs (runMode 0 / 2) its unbalanced round-0 values (S3 lists the
// act zones, whose sweep overwrites them); on the touched-zone list (runMode 1) those of zones with G = 0 only — a star
// zone's (G > 0) previous values stand (what its own balanced sweep compares with; unbalanced ones would raise a false "moved") and
// the zone is stamped PENDING, which makes S3 list it. The boost count follows every write (+ new - old), so two writes of a
// zone in one run telescope.
// S1 / S2 on the partial path stamp the zones whose fields moved instead of ordering round 0 in full; S3 lists a star zone
// when it is pending or when a field in N moved and the zone acts now or acted before, and raises "the plan moved" only for
// the latter: elsewhere the old and the new Balance are both the identity.
// The hosts fall back to starFuse 0 when a pass or a buffer of the graph could not be created or the lattice has more than
// FALD_STAR_FUSE_ZONES_MAX zones; the graph is part of the settings key, so a switch starts with a full run.
//
// Pass S0F: S0 and the statistic pass's round 0 in one sweep: both passes' per-pixel expressions, thread order, reduction
// tree and finish, operation for operation (Balance and Correct absent), so every value is theirs bit for bit — with one
// PanelNits per pixel. The brightest pixel's edge key is carried instead of recomputed per comparison (integers: exact).
// S0's probe runs in the variants that finish a zone — the COMBINE one included, so that one reads the frame (t0) too — on
// S0's arrays alone (gMaxAll, gArg, gMin): every round-0 sum and gLnS stand for the finish after it.
// The union of the outputs is 10 UAVs (D3D11: 8), hence three variants:
//   (none)                   lattices of ONE slice per zone: sweep + finish           FALD_SH_STAR_FUSE
//   FALD_STAR_FUSE_SLICE     one slice of a larger zone -> its partials (u2, u7)      FALD_SH_STAR_FUSE_SLICE
//   FALD_STAR_FUSE_COMBINE   one group per zone: the partials (t21, t22) -> finish    FALD_SH_STAR_FUSE_COMBINE
// Partials: FaldStarPartRecords, two ZonePart per slice: [2 i] = S0's record, [2 i + 1] = the statistic pass's other sums.
// The core's b3 must hold THIS run's constants before S0F (round 0's core statistics are written here).
inline const char* g_faldStarFuseSliceDefine = "#define FALD_STAR_FUSE_SLICE 1\n";
inline const char* g_faldStarFuseCombineDefine = "#define FALD_STAR_FUSE_COMBINE 1\n";
inline const char* g_faldStarFuseSource = R"(
#ifdef FALD_STAR_FUSE_SLICE
RWStructuredBuffer<ZonePart> starPartOut : register(u2);
RWStructuredBuffer<uint> coreNodePart : register(u7);    // the statistic pass's node partials, its layout
#else
RWTexture2D<float4> starStatOut : register(u0);          // S0's two textures
RWTexture2D<float4> starBgOut : register(u1);
RWTexture2D<float> driveOut : register(u2);              // round 0's outputs of the statistic pass
RWStructuredBuffer<uint> boostCount : register(u3);
RWTexture2D<float4> coreStatOut : register(u4);
RWStructuredBuffer<uint> changeFlags : register(u5);     // [0], [2] and the zones' stamps [4 + z] (fald_change.h)
RWTexture2D<uint> coreNodePeakOut : register(u6);
RWTexture2D<float> activeOut : register(u7);
#endif
#ifdef FALD_STAR_FUSE_COMBINE
StructuredBuffer<ZonePart> starPartIn : register(t21);
StructuredBuffer<uint> coreNodePartIn : register(t22);
#endif
groupshared uint gNodeMax[256];                          // the statistic pass's ...
groupshared float gMax[256];                             // (gMax, gSum, gLnS: one value for both passes)
groupshared float gSum[256];
groupshared uint gLit[256];
groupshared uint gDim[256];
groupshared float gPow[256];
groupshared float gCMax[256];
groupshared float gCSum[256];
groupshared float gCLn[256];
groupshared float gLnS[256];
groupshared float gMaxAll[256];                          // ... and S0's
groupshared float gMin[256];
groupshared float gSumAll[256];
groupshared uint gCount[256];
groupshared uint gArg[256];

// S0's order of the brightest pixel (larger value, then larger edge key, then first in row-major order)
uint StarEdgeKeyAt(int lx, int ly, uint zw, uint zh) {
    return (uint)max(abs(2 * lx - ((int)zw - 1)) * (int)zh, abs(2 * ly - ((int)zh - 1)) * (int)zw);
}
uint StarEdgeKey(uint k, uint zw, uint zh) { return StarEdgeKeyAt((int)(k % zw), (int)(k / zw), zw, zh); }
bool StarBetter(float va, uint ka, float vb, uint kb, uint zw, uint zh) {   // is (vb, kb) preferred over (va, ka)?
    if (vb != va) return vb > va;
    uint ea = StarEdgeKey(ka, zw, zh), eb = StarEdgeKey(kb, zw, zh);
    if (eb != ea) return eb > ea;
    return kb < ka;
}

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint2 zone = SweepZone(gid);                                  // the group's zone (full sweep) or the list's (partial)
    uint cx = zone.x, cy = zone.y;
    uint x0 = ZoneEdgeX(cx), y0 = ZoneEdgeY(cy);                  // the zone's own pixels (lattice-local)
    uint zw = ZoneEdgeX(cx + 1u) - x0, zh = ZoneEdgeY(cy + 1u) - y0;
    uint n = zw * zh;
    float m = 0.0f, sum = 0.0f, mAll = -1.0f, mn = 3.0e38f, sumAll = 0.0f, powSum = 0.0f, lnS = 0.0f;
    uint count = 0, kAll = 0, lit = 0, dim = 0;
    const bool ctxStat = statKind == 1u;                          // P10 (FLD5): the zone's drive
    const float bgEps = max(ctxEps, 1e-6f);                       // (= ctxEps on every FLD5 file: the loader wants >= 1e-4)
    const bool coreOn = (coreFlags & 3u) != 0u;                   // the core's zone statistics of round 0
    const bool coreNodes = coreOn && (coreFlags & 8u) != 0u && sub <= 16u;
    float cMax = 0.0f, cSum = 0.0f, cLn = 0.0f;
    if (coreNodes) { gNodeMax[tid.x] = 0u; }
    GroupMemoryBarrierWithGroupSync();
#ifdef FALD_STAR_FUSE_COMBINE
    for (uint s = tid.x; s < ZoneSlices(); s += 256) {            // the zone's slice partials, in order
        const uint at = 2u * ZonePartIndex(cx, cy, s);
        ZonePart q = starPartIn[at], r = starPartIn[at + 1u];
        m = max(m, q.f.x); sum += q.f.y;
        if (StarBetter(mAll, kAll, q.f.z, q.u.x, zw, zh)) { mAll = q.f.z; kAll = q.u.x; }
        mn = min(mn, q.f.w); sumAll += asfloat(q.u.z); count += q.u.y;
        lnS += asfloat(q.u.w);
        powSum += r.f.x; lit += r.u.x; dim += r.u.y;
        if (coreOn) { cMax = max(cMax, r.f.y); cSum += r.f.z; cLn += r.f.w; }
    }
    if (coreNodes && tid.x < sub * sub) {                         // the zone's node peaks: the max over its slices' partials
        uint v = 0u;
        for (uint s2 = 0; s2 < ZoneSlices(); s2++) v = max(v, coreNodePartIn[ZonePartIndex(cx, cy, s2) * sub * sub + tid.x]);
        gNodeMax[tid.x] = v;
    }
#else
    uint kEnd = min(n, (gid.z + 1u) * FALD_ZONE_SLICE_PX);
    uint kS = gid.z * FALD_ZONE_SLICE_PX + tid.x, lx = kS % zw, ly = kS / zw, sq = 256u / zw, sr = 256u % zw;   // as the statistic pass
    uint eAll = 0u;                                               // the kept pixel's edge key
    for (uint k = kS; k < kEnd; k += 256, ly += sq + ((lx + sr >= zw) ? 1u : 0u), lx = (lx + sr >= zw) ? lx + sr - zw : lx + sr) {
        uint px = originX + x0 + lx;
        uint py = originY + y0 + ly;
        if (px >= frameW || py >= frameH) continue;          // only in-frame pixels count (n, min and sums alike)
        float3 img = PanelNits(frameTex.Load(int3(px, py, 0)).rgb);
        float mc = max(img.r, max(img.g, img.b));
        float s = min(mc, white);
        if (s > driveFloor) { m = max(m, s); sum += s; }
        // StarBetter(mAll, kAll, s, k): the first pixel always wins (mAll = -1 < s); k only grows, so an equal key keeps kAll
        [branch] if (s >= mAll) {
            const uint e = StarEdgeKeyAt((int)lx, (int)ly, zw, zh);
            if (s > mAll || e > eAll) { mAll = s; kAll = k; eAll = e; }
        }
        mn = min(mn, s); sumAll += s; count++;
        lnS += log(max(s, bgEps));
        if (coreOn) { cMax = max(cMax, s); cSum += mc; cLn += log(max(mc, 0.05f)); }
        if (coreNodes) {                                          // the pixel's NEAREST fine node, inside this zone
            const float tx = ((float)(px - originX) + 0.5f) * (float)(cols * sub) / (float)latW - 0.5f;
            const float ty = ((float)(py - originY) + 0.5f) * (float)(rows * sub) / (float)latH - 0.5f;
            const int nx = clamp((int)floor(tx + 0.5f) - (int)(cx * sub), 0, (int)sub - 1);
            const int ny = clamp((int)floor(ty + 0.5f) - (int)(cy * sub), 0, (int)sub - 1);
            InterlockedMax(gNodeMax[ny * (int)sub + nx], asuint(s));
        }
        if (boostN != 0u) {
            if (mc > boostLitNits) lit++;
            if (mc > boostDimNits) dim++;
            if (boostRule == 1u && mc > 0.0f) powSum += exp(boostMeanGamma * log(mc));
        }
    }
#endif
)" /* this pass's one seam (the 16380-byte cap): above the sweep, below the reduction and the finish */ R"(
    const bool boostSums = boostN != 0u;                          // (all zero without a boost LUT, as the statistic pass)
    gMax[tid.x] = m; gSum[tid.x] = sum;
    gLit[tid.x] = lit; gDim[tid.x] = dim;
    gPow[tid.x] = powSum;
    gMaxAll[tid.x] = mAll; gArg[tid.x] = kAll; gMin[tid.x] = mn; gSumAll[tid.x] = sumAll; gCount[tid.x] = count;
    if (coreOn) { gCMax[tid.x] = cMax; gCSum[tid.x] = cSum; gCLn[tid.x] = cLn; }
    gLnS[tid.x] = lnS;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128; stride > 0; stride >>= 1) {
        if (tid.x < stride) {
            gMax[tid.x] = max(gMax[tid.x], gMax[tid.x + stride]);
            gSum[tid.x] += gSum[tid.x + stride];
            if (StarBetter(gMaxAll[tid.x], gArg[tid.x], gMaxAll[tid.x + stride], gArg[tid.x + stride], zw, zh)) {
                gMaxAll[tid.x] = gMaxAll[tid.x + stride]; gArg[tid.x] = gArg[tid.x + stride];
            }
            gMin[tid.x] = min(gMin[tid.x], gMin[tid.x + stride]);
            gSumAll[tid.x] += gSumAll[tid.x + stride];
            gCount[tid.x] += gCount[tid.x + stride];
            gLnS[tid.x] += gLnS[tid.x + stride];
            if (boostSums) {
                gLit[tid.x] += gLit[tid.x + stride];
                gDim[tid.x] += gDim[tid.x + stride];
                gPow[tid.x] += gPow[tid.x + stride];
            }
            if (coreOn) {
                gCMax[tid.x] = max(gCMax[tid.x], gCMax[tid.x + stride]);
                gCSum[tid.x] += gCSum[tid.x + stride];
                gCLn[tid.x] += gCLn[tid.x + stride];
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
#ifdef FALD_STAR_FUSE_SLICE
    if (coreNodes && tid.x < sub * sub) coreNodePart[ZonePartIndex(cx, cy, gid.z) * sub * sub + tid.x] = gNodeMax[tid.x];
    if (tid.x == 0) {
        const uint at = 2u * ZonePartIndex(cx, cy, gid.z);
        ZonePart q;
        q.f = float4(gMax[0], gSum[0], gMaxAll[0], gMin[0]);
        q.u = uint4(gArg[0], gCount[0], asuint(gSumAll[0]), asuint(gLnS[0]));
        starPartOut[at] = q;
        q.f = float4(gPow[0], coreOn ? gCMax[0] : 0.0f, coreOn ? gCSum[0] : 0.0f, coreOn ? gCLn[0] : 0.0f);
        q.u = uint4(gLit[0], gDim[0], 0u, 0u);
        starPartOut[at + 1u] = q;
    }
#else
    // The zone's star rule (every thread: the probe is the group's work, and its result is everyone's). S0 and S0F hold this
    // block word for word the same.
    const float peak = gMax[0], total = gSum[0];
    const float peakAll = max(gMaxAll[0], 0.0f), sumAll0 = gSumAll[0];   // (-1 = a thread / zone without an in-frame pixel)
    const uint cntU = gCount[0], arg0 = gArg[0];
    const float cnt = (float)cntU;
    const float gm = (cntU != 0u) ? exp(gLnS[0] / cnt) : 0.0f;
    const float b = (cntU != 0u) ? max(gMin[0], 0.75f * max(gm - 4.0f * bgEps, 0.0f)) : 0.0f;   // no in-frame pixel: 0, nothing acts
    const bool has = peak > 0.0f;                                 // the brightest pixel is LIT (above the drive floor)
    const float dSpan = peakAll - b;
    const bool speck = dSpan > max(FALD_STAR_FLAT_ABS, FALD_STAR_FLAT_REL * peakAll);
    const float aEff = speck ? (sumAll0 - b * cnt) / max(dSpan, 1e-12f) : 0.0f;
    const bool needProbe = has && speck && aEff < starAreaHi && starSpan > 0u;
    float area = aEff, lineFactor = 1.0f;
    [branch] if (needProbe) {                                     // (the same for the whole group: formed from its [0]s)
        GroupMemoryBarrierWithGroupSync();                        // everyone has read [0] of the arrays the probe reuses
        const uint pN = min(2u * starSpan, 64u);                  // px each way: +x, -x, +y, -y = four runs of pN in gMaxAll
        const int ax = (int)(originX + x0 + arg0 % zw);
        const int ay = (int)(originY + y0 + arg0 / zw);
        if (tid.x < 4u * pN) {
            const uint dir = tid.x / pN, stp = (tid.x % pN) + 1u;
            const int qx = ax + ((dir == 0u) ? (int)stp : ((dir == 1u) ? -(int)stp : 0));
            const int qy = ay + ((dir == 2u) ? (int)stp : ((dir == 3u) ? -(int)stp : 0));
            float ps = -1.0f;                                     // outside the lattice or the frame: ends the run
            if (qx >= (int)originX && qx < (int)(originX + latW) && qy >= (int)originY && qy < (int)(originY + latH) &&
                qx < (int)frameW && qy < (int)frameH) {
                const float3 pn = PanelNits(frameTex.Load(int3(qx, qy, 0)).rgb);
                ps = min(max(pn.r, max(pn.g, pn.b)), white);
            }
            gMaxAll[tid.x] = ps;
        }
        GroupMemoryBarrierWithGroupSync();
        if (tid.x < 4u) {                                         // one thread per run: its length and its largest pixel
            const float thr = b + 0.5f * dSpan;
            uint rLen = 0u;
            float rMax = 0.0f;
            for (uint k2 = 0u; k2 < pN; k2++) {
                const float ps2 = gMaxAll[tid.x * pN + k2];
                if (ps2 < thr) break;
                rLen++; rMax = max(rMax, ps2);
            }
            gArg[tid.x] = rLen; gMin[tid.x] = rMax;
        }
        GroupMemoryBarrierWithGroupSync();
        const float h = 1.0f + (float)(gArg[0] + gArg[1]);
        const float v = 1.0f + (float)(gArg[2] + gArg[3]);
        const float mxRun = max(max(gMin[0], gMin[1]), max(gMin[2], gMin[3]));
        const float own = 1.0f - StarSmooth(FALD_STAR_PROBE_F0, FALD_STAR_PROBE_F1, mxRun / max(peakAll, 1e-12f));
        const float lineF = own * StarSmooth((float)starSpan, (float)(2u * starSpan), max(h, v));
        area = max(aEff, own * 0.78539816f * h * v);
        lineFactor = 1.0f - lineF;
    }
    float sparse = (has && speck) ? (1.0f - StarSmooth(starAreaLo, starAreaHi, area)) * lineFactor : 0.0f;
    if (starPeakHi > 0.0f) sparse *= 1.0f - StarSmooth(starPeakHi, 2.0f * starPeakHi, peak);
    const float gate = saturate(FALD_STAR_GATE_INV * sparse);
    // on the touched-zone list a star zone's round-0 values are left to its balanced sweep (the rules above)
    const bool pending = (gate > 0.0f) && (RunModePartial() == 1u);
    if (!pending && coreNodes && tid.x < sub * sub) {             // the finished zone's node peaks (as the statistic pass)
        const uint2 node = uint2(cx * sub + tid.x % sub, cy * sub + tid.x / sub);
        if (RunModePartial() != 0u && coreNodePeakOut[node] != gNodeMax[tid.x]) InterlockedOr(changeFlags[0], 4u);
        coreNodePeakOut[node] = gNodeMax[tid.x];
    }
    if (tid.x == 0) {
        float drive;                                              // the UNBALANCED zone's: `solid`, and round 0's drive
        if (ctxStat) drive = FaldCtxDrive(peak, total, gLnS[0], n);   // P10 (FLD5)
        else drive = DriveOf(min(peak, total / area0));
        const float solid = has ? (1.0f - sparse) * drive : 0.0f;
        const float4 statV = float4(peak, gate, sparse, solid);
        const float4 bgV = float4(log(max(b, 1e-12f)), (cntU != 0u) ? (float)arg0 : 0.0f, total, area);
        if (RunModePartial() != 0u && (any(starStatOut[uint2(cx, cy)] != statV) || any(starBgOut[uint2(cx, cy)] != bgV)))
            InterlockedOr(changeFlags[2], 1u);
        starStatOut[uint2(cx, cy)] = statV;
        starBgOut[uint2(cx, cy)] = bgV;
        if (pending) {
            changeFlags[4u + cy * cols + cx] = (starRunSeq << 3) | 1u;   // (the run's first stamp of the zone)
            InterlockedOr(changeFlags[2], 4u);
        } else {                                                  // the statistic pass's finish of round 0
            if (RunModePartial() != 0u && driveOut[uint2(cx, cy)] != drive) InterlockedOr(changeFlags[0], 1u);
            driveOut[uint2(cx, cy)] = drive;
            if (coreOn) {
                const float M = gCSum[0] / (float)n;
                const float4 cs = float4(gCMax[0], M, gCLn[0] / (float)n, 0.0f);
                if (RunModePartial() != 0u && any(coreStatOut[uint2(cx, cy)].xyz != cs.xyz)) InterlockedOr(changeFlags[0], 2u);
                coreStatOut[uint2(cx, cy)] = cs;
            }
            if (boostSums) {
                float litF = (float)gLit[0] / (float)n;
                float dimF = (float)gDim[0] / (float)n;
                bool second = (boostRule == 1u) ? (gPow[0] / (float)n >= boostMeanThresh) : (dimF > boostDimFrac);
                bool active = litF > boostLitFrac || second;
                uint newA = active ? 1u : 0u, oldA = (activeOut[uint2(cx, cy)] > 0.5f) ? 1u : 0u;
                if (newA != oldA) {
                    InterlockedAdd(boostCount[0], newA - oldA);
                    if (RunModePartial() != 0u) InterlockedOr(changeFlags[0], 1u);
                }
                activeOut[uint2(cx, cy)] = active ? 1.0f : 0.0f;
            }
        }
    }
#endif
}
)";

// Pass S3 of the fused star graph (the rules above g_faldStarFuseSource): per zone the gate's threshold and act flag, the
// word "some zone acts", and the list round 0's balanced sweep runs over — its indirect arguments count up here (zero
// groups before: S2 resets them on a full run, the decide pass after S0F on a partial one). starGate, FaldStarGateWords
// uints: [z] = the threshold's bits, [zones] = the word, [zones + 1 + z] = act (the previous run's value is read here).
// View 9 draws the plan itself, so there any moved plan repaints.
inline const char* g_faldStarListSource = R"(
RWBuffer<uint> starGateOut : register(u0);
RWBuffer<uint> starListOut : register(u1);              // the zones (row * cols + col), bound over t38 for the sweep
RWStructuredBuffer<uint> changeFlags : register(u5);    // the stamps [4 + z] read; [2] |= 2u = the plan moved where it matters
RWByteAddressBuffer lateArgs : register(u6);
static const float STAR_GATE_EPS = 1.0f / 1024.0f;      // the rules' d (ln target, and near against nbHi)

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= cols || id.y >= rows) return;
    const uint Z = cols * rows, z = id.y * cols + id.x;
    const bool part = RunModePartial() == 1u;
    float L = 3.0e38f, W = 0.0f, Q = 3.0e38f;
    uint moved = 0u, own = 0u;
    for (int dy = -1; dy <= 1; dy++) {
        int y = (int)id.y + dy; if (y < 0 || y >= (int)rows) continue;
        for (int dx = -1; dx <= 1; dx++) {
            int x = (int)id.x + dx; if (x < 0 || x >= (int)cols) continue;
            float4 p = starPlanTex.Load(int3(x, y, 0));
            L = min(L, p.y); W = max(W, p.x);
            Q = min(Q, starPlan2Tex.Load(int3(x, y, 0)).y);
            [branch] if (part) {
                uint s = changeFlags[4u + (uint)y * cols + (uint)x];
                if (FALD_STAR_STAMPED(s)) { moved |= s & 6u; if (dx == 0 && dy == 0) own = s & 1u; }
            }
        }
    }
    const bool hasGate = starPlan2Tex.Load(int3(id.xy, 0)).z > 0.0f;   // any gate at all: Balance acts from G > 0 on
    const bool can = hasGate && W > 0.0f && !(Q >= starNbHi + STAR_GATE_EPS);
    const uint act = (can && starPlanTex.Load(int3(id.xy, 0)).w >= L - STAR_GATE_EPS) ? 1u : 0u;
    const uint prev = starGateOut[Z + 1u + z];
    starGateOut[z] = can ? asuint(exp(L - STAR_GATE_EPS)) : 0x7F7FFFFFu;
    starGateOut[Z + 1u + z] = act;
    if (act != 0u) InterlockedOr(starGateOut[Z], 1u);

    bool list = act != 0u;                               // a full run, or the frame changed everywhere: S0F wrote every zone
    [branch] if (part) {
        const bool changed = moved != 0u && (act | prev) != 0u;
        if (changed || (moved != 0u && debugMode == 9u)) InterlockedOr(changeFlags[2], 2u);
        if (changeFlags[3] == 0u) list = hasGate && (own != 0u || changed);
    }
    if (list) {
        uint slot, dummy;
        lateArgs.InterlockedAdd(ARGS_STAT0_STAR, 1u, slot);
        lateArgs.InterlockedAdd(ARGS_STAT0_STAR_COMBINE, 1u, dummy);
        starListOut[slot] = z;
    }
}
)";

// Starfield pass S1: the tapered protection field, the flank test and the zone weight of the target average.
//   near = max over zones at chebyshev distance d <= starReach + 1 of solid * k(d), k(d) = clamp((starReach + 1 - d) / 2,
//          0, 1) (reach 2: d <= 1 -> 1, d = 2 -> 0.5, d = 3 -> 0; reach 0: the zone itself at 0.5); zero outside the lattice
//   w    = sparse * strength * (1 - smoothstep(nbLo, nbHi, near))
//   flank: the zone's brightest pixel lies within FLANK_PX of the edge / corner shared with a neighbour of LARGER peak
//          whose own brightest pixel lies within starSpan px behind that edge (and, along a shared edge, within
//          starSpan px of this one): the spill of that star, no independent dim star. The same geometry with an EQUAL
//          peak = a flat-topped feature straddling the border: a partner, the zones share one vote.
//   wt   = flank ? 0 : w / (1 + partners)   — the weight in S2's target sums (w itself still drives the zone's pixels)
// u0 = (wt, wt * ln peak, flank, G) for the sums of S2; u1 = the second field texture the pixels read:
// (ln background [copied from S0's t19], near, G, w).
inline const char* g_faldStarWeightSource = R"(
RWTexture2D<float4> starWOut : register(u0);
RWTexture2D<float4> starPlan2Out : register(u1);
RWStructuredBuffer<uint> changeFlags : register(u5);    // the partial path: [2] |= 2u = the plan the pixels read moved
RWByteAddressBuffer lateArgs : register(u6);            // ... and round 0's sweep is re-ordered over the whole lattice

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= cols || id.y >= rows) return;
    float4 st = starStatTex.Load(int3(id.xy, 0));
    int R = (int)starReach + 1;
    float near = 0.0f;
    for (int dy = -R; dy <= R; dy++) {
        int y = (int)id.y + dy; if (y < 0 || y >= (int)rows) continue;
        for (int dx = -R; dx <= R; dx++) {
            int x = (int)id.x + dx; if (x < 0 || x >= (int)cols) continue;
            float k = clamp((float)(R - max(abs(dx), abs(dy))) * 0.5f, 0.0f, 1.0f);
            near = max(near, starStatTex.Load(int3(x, y, 0)).a * k);
        }
    }
    float w = st.b * starStrength * (1.0f - StarSmooth(starNbLo, starNbHi, near));
    // flank: this zone's brightest pixel hugs the edge / corner shared with a neighbour of LARGER peak whose own brightest
    // pixel lies just behind that edge (and near this one along it): one feature straddling the border
    uint k0 = (uint)(starBgTex.Load(int3(id.xy, 0)).y + 0.5f);
    int zw0 = (int)(ZoneEdgeX(id.x + 1u) - ZoneEdgeX(id.x)), zh0 = (int)(ZoneEdgeY(id.y + 1u) - ZoneEdgeY(id.y));   // own size
    int lx = (int)(k0 % (uint)zw0), ly = (int)(k0 / (uint)zw0);
    bool flank = false;
    float partners = 0.0f;                                        // neighbours with the same geometry and an EQUAL peak
    for (int fy = -1; fy <= 1; fy++) {
        int y = (int)id.y + fy; if (y < 0 || y >= (int)rows) continue;
        for (int fx = -1; fx <= 1; fx++) {
            int x = (int)id.x + fx; if (x < 0 || x >= (int)cols || (fx == 0 && fy == 0)) continue;
            float np_ = starStatTex.Load(int3(x, y, 0)).r;        // a LARGER peak = this zone is its flank; an EQUAL one = a
            if (!(np_ >= st.r && np_ > 0.0f)) continue;           // flat-topped feature straddling the border: they share a vote
            uint k1 = (uint)(starBgTex.Load(int3(x, y, 0)).y + 0.5f);
            int zw1 = (int)(ZoneEdgeX((uint)x + 1u) - ZoneEdgeX((uint)x)), zh1 = (int)(ZoneEdgeY((uint)y + 1u) - ZoneEdgeY((uint)y));
            int nx = (int)(k1 % (uint)zw1), ny = (int)(k1 / (uint)zw1);   // the neighbour's index in ITS own size
            bool okx = (fx == 1) ? (lx >= zw0 - FALD_STAR_FLANK_PX && nx < (int)starSpan)
                     : (fx == -1) ? (lx < FALD_STAR_FLANK_PX && nx >= zw1 - (int)starSpan)
                     : (abs(lx - nx) <= (int)starSpan);
            bool oky = (fy == 1) ? (ly >= zh0 - FALD_STAR_FLANK_PX && ny < (int)starSpan)
                     : (fy == -1) ? (ly < FALD_STAR_FLANK_PX && ny >= zh1 - (int)starSpan)
                     : (abs(ly - ny) <= (int)starSpan);
            if (okx && oky) { if (np_ > st.r) flank = true; else partners += 1.0f; }
        }
    }
    float wt = flank ? 0.0f : w / (1.0f + partners);              // the zone's weight in the target average
    starWOut[id.xy] = float4(wt, wt * log(max(st.r, 1e-12f)), flank ? 1.0f : 0.0f, st.g);
    // The partial path: what Balance reads of this pass compared with the previous run's; moved = the flag (every later
    // decide counts it) and round 0's sweep over the whole lattice. Real branches (HLSL's && evaluates both operands): the
    // loads are for the partial path alone, and not even there once the sweep is ordered in full anyway.
    // Fused: the zone's stamp instead (S3 decides what a moved field orders); w is not compared, Balance never reads it.
    [branch] if (RunModePartial() == 1u) {
        [branch] if (starFuse != 0u) {
            if (any(starPlan2Out[id.xy].xyz != float3(starBgTex.Load(int3(id.xy, 0)).x, near, st.g)))
                FALD_STAR_STAMP(changeFlags, id.y * cols + id.x, 2u)
        } else [branch] if (lateArgs.Load(ARGS_STAT0_FULL) == 0u) {
            if (any(starPlan2Out[id.xy] != float4(starBgTex.Load(int3(id.xy, 0)).x, near, st.g, w))) {
                InterlockedOr(changeFlags[2], 2u);
                FALD_ORDER_SWEEP_FULL(lateArgs, ARGS_STAT0_FULL, ARGS_STAT0_FULL_COMBINE, ARGS_STAT0_PART, ARGS_STAT0_PART_COMBINE)
            }
        }
    }
    starPlan2Out[id.xy] = float4(starBgTex.Load(int3(id.xy, 0)).x, near, st.g, w);
}
)";

// Starfield pass S2: the plan the pixels sample (starfield.zone_plan + balance_image's zone fields).
//   target  = max(exp(mean + targetSigma * std) * targetGain, keepNits), then min capNits (when > 0), then min white;
//             mean / std of ln peak with the weights wt * (E + 1 - d) / (E + 1) over the zones at chebyshev distance
//             d <= E = starEvenReach (a tapered window: a star entering it does not swing the target); the zone's own
//             peak where no weight lies within reach
//   w0_field = a STAR zone's (gate G = 1) own w0 = sparse * strength (WITHOUT the protection: that is the near field, applied
//             per pixel); a zone with G = 0 (empty, star-free (grainy) sky, a non-star shape) carries the mean w0 of
//             the star zones in its 3x3 neighbourhood (sum sparse / max(sum G, 1)) x its own non-protection 1 -
//             smoothstep(nbLo, nbHi, own solid drive): a window / UI zone carries 0, a dark sky zone the full mean. The
//             carry only serves the border pixels of the neighbouring star zones (own-zone gate in Balance). 0 < G < 1:
//             lerp(carry, own, G)
//   ln_t    = ln(target) (ln(white) where the target is 0), ln_pk = lerp(ln_t, ln(peak), G) (a zone with G = 0: its sky is
//             no "peak"); plan.z is written 0 (it held the lift, retired 2026-10-26). G >= 1 takes the own values
//             themselves: a lerp at 1 is not bit-exact
// (2026-10-22, work guide core-speed) The window of starWTex a 16 x 16 group of zones reads — the tile + an apron of E
// each side, E <= FALD_STAR_EVEN_REACH_MAX 12: 40 x 40 texels — is staged in groupshared memory by the whole group (a few
// loads per thread) instead of ~300 serial texture loads per thread: the pass was a latency floor of ~38 us at every
// resolution. The sums are the same terms in the same order (dy, then dx, ascending; the lattice's zones only); the
// barrier comes before any thread returns.
inline const char* g_faldStarPlanSource = R"(
RWTexture2D<float4> starPlanOut : register(u0);
RWBuffer<uint> starGateOut : register(u1);              // the fused graph on a full run: the word "some zone acts", reset
RWStructuredBuffer<uint> changeFlags : register(u5);    // the partial path: [2] |= 2u = the plan the pixels read moved
RWByteAddressBuffer lateArgs : register(u6);            // ... and round 0's sweep is re-ordered over the whole lattice
groupshared float4 gW[40 * 40];   // starWTex over the tile + apron (row-major, 40 wide); outside the lattice unread

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    int E = (int)starEvenReach;
    int span = 16 + 2 * E;
    int wx0 = (int)gid.x * 16 - E, wy0 = (int)gid.y * 16 - E;               // the window's origin in zones
    for (uint e = tid.y * 16u + tid.x; e < (uint)(span * span); e += 256u) {
        int ax = (int)(e % (uint)span), ay = (int)(e / (uint)span);
        int x = wx0 + ax, y = wy0 + ay;
        if (x >= 0 && x < (int)cols && y >= 0 && y < (int)rows) gW[ay * 40 + ax] = starWTex.Load(int3(x, y, 0));
    }
    GroupMemoryBarrierWithGroupSync();
    if (id.x >= cols || id.y >= rows) return;
    float4 st = starStatTex.Load(int3(id.xy, 0));
    float peak = st.r;
    float4 sw = gW[((int)tid.y + E) * 40 + (int)tid.x + E];                  // = starWTex.Load(id.xy)
    float gate = sw.a;                                                        // G: 1 = a star zone, 0 = none
    float lp = log(max(peak, 1e-12f));
    float wsum = 0.0f, wl = 0.0f;
    for (int dy = -E; dy <= E; dy++) {
        int y = (int)id.y + dy; if (y < 0 || y >= (int)rows) continue;
        for (int dx = -E; dx <= E; dx++) {
            int x = (int)id.x + dx; if (x < 0 || x >= (int)cols) continue;
            float4 t = gW[((int)tid.y + E + dy) * 40 + (int)tid.x + E + dx];
            float k = (float)(E + 1 - max(abs(dx), abs(dy))) / (float)(E + 1);   // tapered window: continuous at its rim
            wsum += t.r * k; wl += t.g * k;
        }
    }
    float target = peak;                                          // no weight within reach: the zone's own peak
    if (wsum > 0.0f) {
        float mean = wl / wsum;
        float var = 0.0f;
        if (starTargetSigma > 0.0f) {
            // the SPREAD of ln peak, summed about the mean in a second sweep (sum2 / wsum - mean^2 would lose a uniform
            // field's exact 0 in float32 and nudge every target up); ln peak of a neighbour = t.g / t.r
            for (int vy = -E; vy <= E; vy++) {
                int y2 = (int)id.y + vy; if (y2 < 0 || y2 >= (int)rows) continue;
                for (int vx = -E; vx <= E; vx++) {
                    int x2 = (int)id.x + vx; if (x2 < 0 || x2 >= (int)cols) continue;
                    float4 t2 = gW[((int)tid.y + E + vy) * 40 + (int)tid.x + E + vx];
                    if (!(t2.r > 0.0f)) continue;
                    float k2 = (float)(E + 1 - max(abs(vx), abs(vy))) / (float)(E + 1);
                    float dl = t2.g / t2.r - mean;
                    var += t2.r * k2 * dl * dl;
                }
            }
            var = max(var / wsum, 0.0f);
        }
        target = exp(mean + starTargetSigma * sqrt(var)) * starTargetGain;   // mean + k std: compress the outliers only
        target = max(target, starKeepNits);                       // the absolute floor: below ~100 nits there is no haze to fix
        if (starCapNits > 0.0f) target = min(target, starCapNits);
        target = min(target, white);
    }
    float s3 = 0.0f, n3 = 0.0f;
    for (int ey = -1; ey <= 1; ey++) {
        int y = (int)id.y + ey; if (y < 0 || y >= (int)rows) continue;
        for (int ex = -1; ex <= 1; ex++) {
            int x = (int)id.x + ex; if (x < 0 || x >= (int)cols) continue;
            s3 += starStatTex.Load(int3(x, y, 0)).b; n3 += gW[((int)tid.y + E + ey) * 40 + (int)tid.x + E + ex].a;
        }
    }
    float carry = s3 * starStrength / max(n3, 1.0f) * (1.0f - StarSmooth(starNbLo, starNbHi, st.a));   // sparse > 0 only where G > 0
    float ownW = st.b * starStrength;
    float wField = (gate >= 1.0f) ? ownW : lerp(carry, ownW, gate);
    float lnT = log(max((target > 0.0f) ? target : white, 1e-12f));
    float lnPk = (gate >= 1.0f) ? lp : lerp(lnT, lp, gate);
    [branch] if (RunModePartial() == 1u) {                                   // (as S1: the plan moved -> round 0's sweep in full)
        [branch] if (starFuse != 0u) {                                       // ... fused: the zone's stamp
            if (any(starPlanOut[id.xy] != float4(wField, lnT, 0.0f, lnPk)))
                FALD_STAR_STAMP(changeFlags, id.y * cols + id.x, 4u)
        } else [branch] if (lateArgs.Load(ARGS_STAT0_FULL) == 0u) {
            if (any(starPlanOut[id.xy] != float4(wField, lnT, 0.0f, lnPk))) {
                InterlockedOr(changeFlags[2], 2u);
                FALD_ORDER_SWEEP_FULL(lateArgs, ARGS_STAT0_FULL, ARGS_STAT0_FULL_COMBINE, ARGS_STAT0_PART, ARGS_STAT0_PART_COMBINE)
            }
        }
    }
    starPlanOut[id.xy] = float4(wField, lnT, 0.0f, lnPk);
    // The fused graph on a full run, which has no decide pass before S3: an empty star list, no zone acting yet
    [branch] if (starFuse != 0u && RunModePartial() == 0u && id.x == 0u && id.y == 0u) {
        lateArgs.Store3(ARGS_STAT0_STAR, uint3(0u, 1u, ZoneSlices()));
        lateArgs.Store3(ARGS_STAT0_STAR_COMBINE, uint3(0u, 1u, 1u));
        starGateOut[cols * rows] = 0u;
    }
}
)";

// (Pass 1a, the black-frame LED boost's own dispatch, was folded into the statistic pass on 2026-10-22: see its header.)

// Pass 2: the two backlight fields on the sub-cell grid. out[k] = sum_i d[k - i] * kern[i]
// (scipy fftconvolve 'same', odd kernels, zero outside the lattice), kernel chosen by sub-offset.
// The black-frame LED boost (boostN != 0) multiplies B_true ONLY — the panel's own estimate does not know it
// (FaldModel.backlights). The flat-lattice normalisation fields are built with boostN = 0.
// Thread layout (2026-10-22, work guide core-speed): one thread per (cell, GROUP of FALD_CONV_SO consecutive sub-offsets
// so = g * S .. g * S + S - 1, S = 1 / 2 / 4 / 8). The C++ compiles the pass once per S (g_faldConvSoDefine) and picks
// one per device and lattice (FaldConvVariant): a thread's drive texel feeds S multiply-adds instead of one, and the S
// weights of a tap are CONTIGUOUS — the panel file's [sub][sub][H][W] table is re-laid out as [g][jj][ii][s] with every
// (g, jj) row starting at a multiple of 4 floats (shared/fald_panel.h FaldConvTableLayout), so they are read four at a
// time through the float4 views at t36 / t37 (the same buffers as t2 / t3). Every row starts with one float4 header:
// the first and last tap column (as ints) at which any of the row's S slices is non-zero — the estimate kernel's table
// holds exact zeros outside its hard support (28-86 % of it on the owner's files) and a tap that is exactly +0 on every
// slice adds +0 to every accumulator, which leaves a non-negative sum bit for bit (the C++ writes full rows for a table
// with a negative tap, where a -0 could differ: FaldConvTableLayout). A group is FALD_CONV_THREADS consecutive
// cells (row-major) of ONE sub-offset group, so all its threads read the SAME kernel taps at every step and neighbouring
// drive texels; a linear cell index wastes no lanes on a lattice that is not a multiple of 16. The loops run over the
// taps whose source cell lies on the lattice (the range is clamped once instead of testing every tap).
// Per OUTPUT the multiply-adds are the same taps in the same order as ever — rows, then columns, ascending, one add after
// the other (the pre-2026-09-22 loop; S = 1 = the 2026-09-22 pass with four loads in flight) — so the fields are
// bit-identical for every S (HW + WARP gates); only how the taps are fetched changed.
inline const char* g_faldConvSource = R"(
#ifndef FALD_CONV_SO
#define FALD_CONV_SO 1
#endif
// runMode bit 15 (= the C++ FALD_RUN_SKIP_BFIELDS below): write the packed fields (u2) only, not the single B_true /
// B_est textures (u0 / u1) that nothing but the dumps and the tests read. Clear (every caller until 2026-12-15) = as ever.
static const uint FALD_RUN_SKIP_BFIELDS = 0x8000u;
RWTexture2D<float> bTrueOut : register(u0);
RWTexture2D<float> bEstOut  : register(u1);
RWTexture2D<float4> fieldsOut : register(u2);   // the two with their flat response: (B_true, flat, B_est, flat) = t39
Buffer<float4> kTrue4 : register(t36);   // t2 viewed four floats wide (every table row starts at a multiple of 4)
Buffer<float4> kEst4  : register(t37);   // t3 likewise

// acc[s] += the sum over i = i0 .. i1 (ascending) of dmap(cx - i, sy) * k(tap ii = i + RC, s), s = 0 .. S - 1.
// rowHead = the (g, jj) row's first float: its header float4 (lo, hi: the row's non-zero tap columns), then the taps —
// the S weights of tap ii sit at rowHead + 4 + ii * S (a multiple of 4 for S >= 4: the tap's float4 index is (rowHead + 4
// + ii * S) / 4; S = 2: a float4 holds taps ii, ii + 1 for even ii; S = 1: the taps one at a time through t2, four loads
// in flight).
void ConvRow(Texture2D<float> dmap, Buffer<float> kt, Buffer<float4> kt4, int cx, int sy, uint rowHead, int RC, int i0, int i1,
             inout float acc[FALD_CONV_SO]) {
    float4 head = kt4[rowHead >> 2];
    i0 = max(i0, asint(head.x) - RC); i1 = min(i1, asint(head.y) - RC);   // the row's non-zero taps only (header: lo, hi)
    uint rowBase = rowHead + 4u;
    int i = i0;
#if FALD_CONV_SO == 1
    // the 2026-09-22 loop: four taps' loads in flight, the adds one after the other (a float4 fetch with its alignment
    // head / tail measured slower at 1080p on an RTX 5090: short rows)
    uint kb = rowBase + (uint)RC;
    [loop] for (; i + 3 <= i1; i += 4) {
        float d0 = dmap.Load(int3(cx - i, sy, 0)),     d1 = dmap.Load(int3(cx - i - 1, sy, 0));
        float d2 = dmap.Load(int3(cx - i - 2, sy, 0)), d3 = dmap.Load(int3(cx - i - 3, sy, 0));
        float k0 = kt[kb + (uint)i], k1 = kt[kb + (uint)(i + 1)], k2 = kt[kb + (uint)(i + 2)], k3 = kt[kb + (uint)(i + 3)];
        acc[0] += d0 * k0; acc[0] += d1 * k1; acc[0] += d2 * k2; acc[0] += d3 * k3;
    }
    [loop] for (; i <= i1; i++) acc[0] += dmap.Load(int3(cx - i, sy, 0)) * kt[kb + (uint)i];
#elif FALD_CONV_SO == 2
    if (i <= i1 && (((uint)(i + RC)) & 1u) != 0u) {                                // an odd first tap: its float4's second pair
        float d = dmap.Load(int3(cx - i, sy, 0));
        float4 k = kt4[(rowBase + 2u * (uint)(i + RC)) >> 2];
        acc[0] += d * k.z; acc[1] += d * k.w;
        i++;
    }
    [loop] for (; i + 1 <= i1; i += 2) {
        float d0 = dmap.Load(int3(cx - i, sy, 0)), d1 = dmap.Load(int3(cx - i - 1, sy, 0));
        float4 k = kt4[(rowBase + 2u * (uint)(i + RC)) >> 2];
        acc[0] += d0 * k.x; acc[1] += d0 * k.y; acc[0] += d1 * k.z; acc[1] += d1 * k.w;
    }
    if (i <= i1) {
        float d = dmap.Load(int3(cx - i, sy, 0));
        float4 k = kt4[(rowBase + 2u * (uint)(i + RC)) >> 2];
        acc[0] += d * k.x; acc[1] += d * k.y;
    }
#elif FALD_CONV_SO == 4
    [loop] for (; i + 1 <= i1; i += 2) {
        float d0 = dmap.Load(int3(cx - i, sy, 0)), d1 = dmap.Load(int3(cx - i - 1, sy, 0));
        uint q = (rowBase + 4u * (uint)(i + RC)) >> 2;
        float4 ka = kt4[q], kb = kt4[q + 1u];
        acc[0] += d0 * ka.x; acc[1] += d0 * ka.y; acc[2] += d0 * ka.z; acc[3] += d0 * ka.w;
        acc[0] += d1 * kb.x; acc[1] += d1 * kb.y; acc[2] += d1 * kb.z; acc[3] += d1 * kb.w;
    }
    if (i <= i1) {
        float d = dmap.Load(int3(cx - i, sy, 0));
        float4 k = kt4[(rowBase + 4u * (uint)(i + RC)) >> 2];
        acc[0] += d * k.x; acc[1] += d * k.y; acc[2] += d * k.z; acc[3] += d * k.w;
    }
#else
    [loop] for (; i <= i1; i++) {
        float d = dmap.Load(int3(cx - i, sy, 0));
        uint q = (rowBase + 8u * (uint)(i + RC)) >> 2;
        float4 ka = kt4[q], kb = kt4[q + 1u];
        acc[0] += d * ka.x; acc[1] += d * ka.y; acc[2] += d * ka.z; acc[3] += d * ka.w;
        acc[4] += d * kb.x; acc[5] += d * kb.y; acc[6] += d * kb.z; acc[7] += d * kb.w;
    }
#endif
}

// The group's drive texels, staged once in groupshared memory (2026-12-15, bit for bit ConvRow: the same taps, the same
// order, the same adds — only where the drive is read from changed). A group's 64 cells lie on the rows cyLo .. cyHi; a
// map with row reach R reads only the BAND of rows cyLo - R .. cyHi + R (clamped to the lattice), stored row-major from
// its first row (gDrive[(sy - band row 0) * cols + sx]). The true map's band is staged, used, then the estimate map's in
// the same array (the true loop is finished before the estimate loop starts). A band of more than FALD_CONV_LDS_FLOATS
// texels (a huge lattice / reach) runs ConvRow on the textures instead — the decision is the GROUP's (from the group id
// and the CB only), so every barrier is reached by all its threads.
// Zero drives: DriveOf returns +0 below driveFloor, the accumulators start at +0, and the panel file's kernel taps are
// finite (ParseFaldPanelParams refuses any other): a tap with d == 0 adds d * k = +-0, which leaves any sum that is not -0
// unchanged, and a sum that starts at +0 is never -0 (x + y = 0 exactly rounds to +0). A block of taps whose drives are all
// zero is therefore skipped — its kernel loads and multiply-adds — and a block with any non-zero drive runs exactly as
// ConvRow's, so the fields are the same bits.
#define FALD_CONV_LDS_FLOATS 4096
groupshared float gDrive[FALD_CONV_LDS_FLOATS];
// ConvRow over gDrive: o = the band offset of (cx, sy) = rowOff + cx; the drive of tap i sits at o - i.
void ConvRowLds(int o, Buffer<float> kt, Buffer<float4> kt4, uint rowHead, int RC, int i0, int i1, inout float acc[FALD_CONV_SO]) {
    float4 head = kt4[rowHead >> 2];
    i0 = max(i0, asint(head.x) - RC); i1 = min(i1, asint(head.y) - RC);
    uint rowBase = rowHead + 4u;
    int i = i0;
#if FALD_CONV_SO == 1
    uint kb = rowBase + (uint)RC;
    [loop] for (; i + 3 <= i1; i += 4) {
        float d0 = gDrive[o - i], d1 = gDrive[o - i - 1], d2 = gDrive[o - i - 2], d3 = gDrive[o - i - 3];
        [branch] if (d0 != 0.0f || d1 != 0.0f || d2 != 0.0f || d3 != 0.0f) {
            float k0 = kt[kb + (uint)i], k1 = kt[kb + (uint)(i + 1)], k2 = kt[kb + (uint)(i + 2)], k3 = kt[kb + (uint)(i + 3)];
            acc[0] += d0 * k0; acc[0] += d1 * k1; acc[0] += d2 * k2; acc[0] += d3 * k3;
        }
    }
    [loop] for (; i <= i1; i++) {
        float d = gDrive[o - i];
        [branch] if (d != 0.0f) acc[0] += d * kt[kb + (uint)i];
    }
#elif FALD_CONV_SO == 2
    if (i <= i1 && (((uint)(i + RC)) & 1u) != 0u) {
        float d = gDrive[o - i];
        [branch] if (d != 0.0f) {
            float4 k = kt4[(rowBase + 2u * (uint)(i + RC)) >> 2];
            acc[0] += d * k.z; acc[1] += d * k.w;
        }
        i++;
    }
    [loop] for (; i + 1 <= i1; i += 2) {
        float d0 = gDrive[o - i], d1 = gDrive[o - i - 1];
        [branch] if (d0 != 0.0f || d1 != 0.0f) {
            float4 k = kt4[(rowBase + 2u * (uint)(i + RC)) >> 2];
            acc[0] += d0 * k.x; acc[1] += d0 * k.y; acc[0] += d1 * k.z; acc[1] += d1 * k.w;
        }
    }
    if (i <= i1) {
        float d = gDrive[o - i];
        [branch] if (d != 0.0f) {
            float4 k = kt4[(rowBase + 2u * (uint)(i + RC)) >> 2];
            acc[0] += d * k.x; acc[1] += d * k.y;
        }
    }
#elif FALD_CONV_SO == 4
    [loop] for (; i + 1 <= i1; i += 2) {
        float d0 = gDrive[o - i], d1 = gDrive[o - i - 1];
        [branch] if (d0 != 0.0f || d1 != 0.0f) {
            uint q = (rowBase + 4u * (uint)(i + RC)) >> 2;
            float4 ka = kt4[q], kb = kt4[q + 1u];
            acc[0] += d0 * ka.x; acc[1] += d0 * ka.y; acc[2] += d0 * ka.z; acc[3] += d0 * ka.w;
            acc[0] += d1 * kb.x; acc[1] += d1 * kb.y; acc[2] += d1 * kb.z; acc[3] += d1 * kb.w;
        }
    }
    if (i <= i1) {
        float d = gDrive[o - i];
        [branch] if (d != 0.0f) {
            float4 k = kt4[(rowBase + 4u * (uint)(i + RC)) >> 2];
            acc[0] += d * k.x; acc[1] += d * k.y; acc[2] += d * k.z; acc[3] += d * k.w;
        }
    }
#else
    [loop] for (; i <= i1; i++) {
        float d = gDrive[o - i];
        [branch] if (d != 0.0f) {
            uint q = (rowBase + 8u * (uint)(i + RC)) >> 2;
            float4 ka = kt4[q], kb = kt4[q + 1u];
            acc[0] += d * ka.x; acc[1] += d * ka.y; acc[2] += d * ka.z; acc[3] += d * ka.w;
            acc[4] += d * kb.x; acc[5] += d * kb.y; acc[6] += d * kb.z; acc[7] += d * kb.w;
        }
    }
#endif
}
// The band of map rows a group with cell rows cyLo .. cyHi reads at row reach R: its first row and its texel count.
void ConvBand(int cyLo, int cyHi, int R, out int sy0, out uint n) {
    sy0 = max(cyLo - R, 0);
    n = (uint)(min(cyHi + R, (int)rows - 1) - sy0 + 1) * cols;
}
void ConvStage(Texture2D<float> dmap, int sy0, uint n, uint t) {
    for (uint k = t; k < n; k += 64u) gDrive[k] = dmap.Load(int3((int)(k % cols), sy0 + (int)(k / cols), 0));
}

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint cell = gid.x * 64u + tid.x;
    const bool active = cell < cols * rows;             // the grid's tail stages with the group, then stays idle
    uint g = gid.y;                                     // the sub-offset group: so = g * FALD_CONV_SO + s
    int cx = (int)(cell % cols), cy = (int)(cell / cols);

    // taps whose source cell sx = cx - i, sy = cy - j lies on the lattice (zero outside it: those terms are absent)
    int RC = (int)reachTrueC, RR = (int)reachTrueR;
    uint Wt = 2 * reachTrueC + 1, Ht = 2 * reachTrueR + 1;
    uint strideT = 4u + ((Wt * FALD_CONV_SO + 3u) & ~3u);   // = FaldConvRowStride(Wt, S): the header + the padded taps
    int i0 = max(-RC, cx - (int)cols + 1), i1 = min(RC, cx);
    int j0 = max(-RR, cy - (int)rows + 1), j1 = min(RR, cy);
    float accT[FALD_CONV_SO], accE[FALD_CONV_SO];
    [unroll] for (uint s0 = 0; s0 < FALD_CONV_SO; s0++) { accT[s0] = 0.0f; accE[s0] = 0.0f; }
    int EC = (int)reachEstC, ER = (int)reachEstR;
    uint We = 2 * reachEstC + 1, He = 2 * reachEstR + 1;
    uint strideE = 4u + ((We * FALD_CONV_SO + 3u) & ~3u);
    int e0 = max(-EC, cx - (int)cols + 1), e1 = min(EC, cx);
    int f0 = max(-ER, cy - (int)rows + 1), f1 = min(ER, cy);
    // the group's cell rows and the two bands (from the group id and the CB only: the same for every thread)
    const int cyLo = (int)((gid.x * 64u) / cols), cyHi = (int)(min(gid.x * 64u + 63u, cols * rows - 1u) / cols);
    int syT, syE; uint nT, nE;
    ConvBand(cyLo, cyHi, RR, syT, nT);
    ConvBand(cyLo, cyHi, ER, syE, nE);
    [branch] if (nT <= FALD_CONV_LDS_FLOATS && nE <= FALD_CONV_LDS_FLOATS) {
        ConvStage(driveTex, syT, nT, tid.x);
        GroupMemoryBarrierWithGroupSync();
        [branch] if (active) {
            [loop] for (int j = j0; j <= j1; j++)
                ConvRowLds((cy - j - syT) * (int)cols + cx, kTrue, kTrue4, (g * Ht + (uint)(j + RR)) * strideT, RC, i0, i1, accT);
        }
        GroupMemoryBarrierWithGroupSync();               // every thread is done with the true band before it is replaced
        ConvStage(driveEstTex, syE, nE, tid.x);
        GroupMemoryBarrierWithGroupSync();
        [branch] if (active) {
            [loop] for (int j2 = f0; j2 <= f1; j2++)
                ConvRowLds((cy - j2 - syE) * (int)cols + cx, kEst, kEst4, (g * He + (uint)(j2 + ER)) * strideE, EC, e0, e1, accE);
        }
    } else if (active) {
        [loop] for (int j = j0; j <= j1; j++)
            ConvRow(driveTex, kTrue, kTrue4, cx, cy - j, (g * Ht + (uint)(j + RR)) * strideT, RC, i0, i1, accT);
        [loop] for (int j2 = f0; j2 <= f1; j2++)
            ConvRow(driveEstTex, kEst, kEst4, cx, cy - j2, (g * He + (uint)(j2 + ER)) * strideE, EC, e0, e1, accE);
    }
    if (cell >= cols * rows) return;
    if (boostN != 0u) {
        float b = boostTex.Load(int3(0, 0, 0));
        [unroll] for (uint s1 = 0; s1 < FALD_CONV_SO; s1++) accT[s1] *= b;
    }
    [unroll] for (uint s2 = 0; s2 < FALD_CONV_SO; s2++) {
        uint so = g * FALD_CONV_SO + s2;
        if (so < sub * sub) {                           // (the last group of a sub * sub not divisible by S)
            uint fx = (uint)cx * sub + so % sub, fy = (uint)cy * sub + so / sub;
            if ((runMode & FALD_RUN_SKIP_BFIELDS) == 0u) {   // (the two single fields: dumps and tests only, see the flag)
                bTrueOut[uint2(fx, fy)] = accT[s2];
                bEstOut[uint2(fx, fy)] = accE[s2];
            }
            fieldsOut[uint2(fx, fy)] = float4(accT[s2], flatTrueTex.Load(int3(fx, fy, 0)), accE[s2], flatEstTex.Load(int3(fx, fy, 0)));
        }
    }
}
)";

// The conv pass's group size: the literal in its [numthreads(64, 1, 1)] and `gid.x * 64u` above (DLC
// tests/test_fald_shader_layout.py pins that all three agree). Both RunConv sites (src/fald.cpp, dwm_hook/hook_fald.cpp)
// dispatch FaldConvGroupsX(cols, rows) x FaldConvGroups(sub, S) groups; the loader's limits (cols, rows <= 512, sub <= 16)
// keep that inside D3D11's 65535 groups per dimension (<= 4096 x 256).
static const unsigned int FALD_CONV_THREADS = 64u;
// runMode (CB word 79) bit 15: the conv pass writes only the packed fields (t39 / u2), not bTrueTex / bEstTex (t5 / t6).
// OR it into the word (fald_change.h FaldRunModeWord leaves it clear) only on a run where nothing reads t5 / t6 — no
// dump, no test readback. Bits 0-7 = the path, 8-14 = the conv's sub-offsets per thread (1..8), 16-31 = the list's length
// (the decide pass masks bit 15 off the sub-offsets).
static const unsigned int FALD_RUN_SKIP_BFIELDS = 0x8000u;
inline unsigned int FaldConvGroupsX(unsigned int cols, unsigned int rows) {
    return (cols * rows + FALD_CONV_THREADS - 1u) / FALD_CONV_THREADS;
}
// The sub-offsets-per-thread variants of the conv pass (FALD_CONV_SO above): index v = 0..3 <-> S = 1, 2, 4, 8. Each
// host compiles the pass once per variant with g_faldConvSoDefine[v] in front of the common source, and runs the one
// FaldConvVariant picks for the device and lattice (the kernel tables re-laid out for that S: fald_panel.h).
static const unsigned int FALD_CONV_SO_VARIANTS = 4u;
// The packed fields texture's SRV slot (fieldsTex above): bound per round next to t5 / t6 by the hosts (round 0's for the
// round-1 sweep and round 0's gain / reach, round 1's for the pixel pass and round 1's gain / reach).
static const unsigned int FALD_FIELDS_SLOT = 39u;
inline unsigned int FaldConvSoOf(unsigned int variant) { return 1u << (variant < FALD_CONV_SO_VARIANTS ? variant : 0u); }
inline const char* const g_faldConvSoDefine[FALD_CONV_SO_VARIANTS] = {
    "#define FALD_CONV_SO 1\n", "#define FALD_CONV_SO 2\n", "#define FALD_CONV_SO 4\n", "#define FALD_CONV_SO 8\n" };

// Zone sweeps (work guide C14; the rules above ZoneSlices in the common source). The statistic pass and starfield S0
// dispatch cols x rows x FaldZoneSlices(cellW, cellH) groups (cellW x cellH = the WIDEST zone); with more than one slice
// per zone the pass's combine variant (its source compiled after g_faldZoneCombineDefine) follows over cols x rows. The
// partials: one structured buffer per monitor of cols * rows * slices ZonePart records, bound at u2. A 1-slice lattice has no buffer
// and runs neither the partial write nor the combine. A lattice needing more than FALD_ZONE_SLICES_MAX (D3D11's 65535
// groups per dimension) is refused at build; real frames stay far below (a 7680 x 4320 frame as one zone = 8100).
static const unsigned int FALD_ZONE_SLICE_PX = 4096u;     // = the HLSL's FALD_ZONE_SLICE_PX
static const unsigned int FALD_ZONE_PART_BYTES = 32u;     // = the HLSL's ZonePart (float4 + uint4)
static const unsigned int FALD_ZONE_SLICES_MAX = 65535u;  // D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION
inline const char* g_faldZoneCombineDefine = "#define FALD_ZONE_COMBINE 1\n";
// The fused star graph's buffers (the rules above g_faldStarFuseSource). starPart: two ZonePart per slice, lattices of more
// than one slice only. starGate: thresholds, the "some zone acts" word, act flags. Above FALD_STAR_FUSE_ZONES_MAX zones the
// star list would not fit an indirect dispatch's X (D3D11: 65535): the hosts run unfused.
static const unsigned int FALD_STAR_FUSE_ZONES_MAX = 65535u;
inline unsigned int FaldStarPartRecords(unsigned int zones, unsigned int slices) { return zones * slices * 2u; }
inline unsigned int FaldStarGateWords(unsigned int zones) { return 2u * zones + 1u; }
inline unsigned int FaldZoneSlices(unsigned int cellW, unsigned int cellH) {
    return (cellW * cellH + FALD_ZONE_SLICE_PX - 1u) / FALD_ZONE_SLICE_PX;
}
// The partial buffer's records: one per (zone, slice); an FLD5 file (statKind FALD_STAT_CTXPOW) a second half of as many
// (the HLSL's ZoneCtxPartIndex: the statistic pass's per-slice ln sum). Every FLD1-FLD4 file: the buffer it always had.
inline unsigned int FaldZonePartRecords(unsigned int zones, unsigned int slices, bool ctxStat) {
    return zones * slices * (ctxStat ? 2u : 1u);
}

// Pass 1c (temporal mode 3 "panel clock" only; rules in fald.h above FALD_TEMPORAL_PANEL, reference DLC
// dlc/fald/paneltime.py, GPU-order twin gpuemu.GpuPanelDriveState.advance). Runs ONCE per frame, before round 0, and
// only with a valid state: driveTex (t4) = the PREVIOUS processed frame's round-1 instantaneous drives = the target of
// every dimming-engine tick since that frame was first shown; clkState0 / clkState1 = the LED states of the two parity
// clocks, advanced in place to this frame's first refresh. Out: the drive maps the real-spread kernel (u0) and the
// estimate kernel (u1: the LED state one refresh earlier) see in BOTH rounds — the clocks' weighted mean. Nothing here
// depends on this frame's content; the C++ stores this frame's round-1 drives as the next target afterwards.
// Unknown parity (both weights > 0; shared/fald_temporal.h above FALD_CLOCK_ROBUST_CAP): B_est's map is the mean of the
// two compensation states e_p, B_true's that mean plus the mean of the clocks' TRANSIENTS t_p - e_p, clamped to
// +-FALD_CLOCK_ROBUST_CAP x the mean e — on a cut the two clocks want their step in different refreshes, and the half a
// plain mean applies where the panel needs none must not dim the frame by more than that (DLC
// paneltime.robust_transient, gpuemu.clock_robust_true32). (The plain mean of both maps — the pre-2026-10-23 pass, the
// other arm of the owner's 2026-10-24 blind A/B, which the robust combination won — was a second variant until 2026-11-12.)
// AT REST (shared/fald_temporal.h above FALD_CLOCK_REST_ALLOWED): when the watch pass (1c-0, below) found every zone
// confined this run — its mark clkRest[0] is not this run's number — the pass writes nothing: the states and both maps
// stand, nothing is flagged. Otherwise (and always with the ALLOWED flag clear) it is the pass it always was, bit for bit.
inline const char* g_faldPanelClockSource = R"(
RWTexture2D<float> clkTrueOut : register(u0);
RWTexture2D<float> clkEstOut  : register(u1);
RWTexture2D<float> clkState0  : register(u2);
RWTexture2D<float> clkState1  : register(u3);
RWStructuredBuffer<uint> changeFlags : register(u5);    // the partial path: a map that moved flags round 0 (both rounds read them)
RWStructuredBuffer<uint> clkRest : register(u6);        // [0] = the last clock run in which a zone was not confined (pass 1c-0)
#define clkRunSeq _pad44                                // CB word 44: this clock run's number
#define clkRestFlags _pad45                             // CB word 45: bit 0 = the pass may rest (FALD_CLOCK_REST_ALLOWED)

static const float FALD_CLOCK_ROBUST_CAP = 0.1f;        // shared/fald_temporal.h (DLC tests pin the three equal)

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= cols || id.y >= rows) return;
    [branch] if ((clkRestFlags & 1u) != 0u) {
        [branch] if (clkRest[0] != clkRunSeq) return;   // at rest: nothing moves
    }
    float d = driveTex.Load(int3(id.xy, 0));
    float s0 = clkState0[id.xy], s1 = clkState1[id.xy];
    float g0 = d - s0, g1 = d - s1;
    float t0 = s0 + clkTrue0 * g0, t1 = s1 + clkTrue1 * g1;
    float e0 = s0 + clkEst0 * g0, e1 = s1 + clkEst1 * g1;
    float oEst = clkW0 * e0 + clkW1 * e1;
    float tr = clkW0 * (t0 - e0) + clkW1 * (t1 - e1), lim = FALD_CLOCK_ROBUST_CAP * oEst;
    float oTrue = (clkW0 > 0.0f && clkW1 > 0.0f) ? oEst + min(max(tr, -lim), lim) : clkW0 * t0 + clkW1 * t1;
    if (RunModePartial() == 1u && (clkTrueOut[id.xy] != oTrue || clkEstOut[id.xy] != oEst)) InterlockedOr(changeFlags[0], 1u);
    clkTrueOut[id.xy] = oTrue;
    clkEstOut[id.xy] = oEst;
    clkState0[id.xy] = t0; clkState1[id.xy] = t1;
}
)";

// Pass 1c-0, the WATCH (temporal mode 3; runs right before pass 1c, same CB and bindings; rules in shared/fald_temporal.h
// above FALD_CLOCK_REST_ALLOWED). driveTex (t4) = the target pass 1c is about to aim the clocks at: the previous run's
// round-1 drives. Per zone clkLevels = (c, q, n, 0): c = the target last seen, q = the distinct one before it, n = how
// many times in a row the target went back to the one before it, each change committed by a run without new content
// (A, B, A, B is n = 2); another value, or a change a content run committed, starts over. Two returns make a PAIR: once
// back is what a decaying transient does when it touches a clamp (the drive of a clipped zone: max, lower, max, and
// never the same lower value again), there and back twice between the same two values is the loop's own toggle. A zone
// is confined when both clocks' states lie in [min(c, q), max(c, q)] (a pair) or equal c bit for bit (none). A zone that
// is not confined writes this run's number to
// clkRest[0]; pass 1c rests when nobody did. clkRest[1] / [2] echo the run's number and flags for the hosts' readback
// (never waited for). Exact comparisons only; a NaN anywhere is "not confined".
inline const char* g_faldPanelClockWatchSource = R"(
RWTexture2D<float> clkState0  : register(u2);
RWTexture2D<float> clkState1  : register(u3);
RWStructuredBuffer<uint> clkRest : register(u6);        // [0] the last run with a zone not confined, [1] this run, [2] its flags
RWStructuredBuffer<float4> clkLevels : register(u7);    // cols * rows: (c, q, n, 0)
#define clkRunSeq _pad44
#define clkRestFlags _pad45                             // bit 1 = start the levels over, bit 2 = no new content since the last watch

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0u && id.y == 0u) { clkRest[1] = clkRunSeq; clkRest[2] = clkRestFlags; }
    if (id.x >= cols || id.y >= rows) return;
    uint zi = id.y * cols + id.x;
    float d = driveTex.Load(int3(id.xy, 0));
    float4 lv = clkLevels[zi];
    if ((clkRestFlags & 2u) != 0u) lv = float4(d, d, 0.0f, 0.0f);
    else if (d != lv.x) {
        if ((clkRestFlags & 4u) != 0u) lv = float4(d, lv.x, (d == lv.y) ? min(lv.z + 1.0f, 2.0f) : 0.0f, 0.0f);   // the loop moved it
        else lv = float4(d, d, 0.0f, 0.0f);                                                     // the content moved it: no pair
    }
    clkLevels[zi] = lv;
    float lo = lv.x, hi = lv.x;
    if (lv.z >= 2.0f) { lo = min(lv.x, lv.y); hi = max(lv.x, lv.y); }
    float s0 = clkState0[id.xy], s1 = clkState1[id.xy];
    bool confined = s0 >= lo && s0 <= hi && s1 >= lo && s1 <= hi;
    if (!confined) clkRest[0] = clkRunSeq;
}
)";

// Pass 2b: gain on the fine grid (flat-normalised fields, clamp, deep-dark fade) and the flat-normalised B_est of the
// knee's ceiling (C15) -> u0 (R32G32F).
inline const char* g_faldGainSource = R"(
RWTexture2D<float2> gainOut : register(u0);

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint fx = id.x, fy = id.y;
    if (fx >= cols * sub || fy >= rows * sub) return;
    float4 f = fieldsTex.Load(int3(fx, fy, 0));                        // (B_true, flat, B_est, flat): one load
    float bT = f.x / max(f.y, 1e-6f);
    float bE = f.z / max(f.w, 1e-6f);
    gainOut[uint2(fx, fy)] = float2(RawGain(bT, bE), bE);
}
)";

// Pass 2c: separable Gaussian blur of BOTH channels (gain, ceiling B_est; t9 -> u0), sigma = gainSmoothFine fine
// samples, radius 3 sigma, clamped at the grid edge. Run twice (blurDir 0 then 1). With gainSmoothFine == 0 it copies.
inline const char* g_faldBlurSource = R"(
RWTexture2D<float2> blurOut : register(u0);

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    int fx = (int)id.x, fy = (int)id.y;
    int W = (int)(cols * sub), H = (int)(rows * sub);
    if (fx >= W || fy >= H) return;
    if (gainSmoothFine <= 0.0f) { blurOut[uint2(fx, fy)] = gainTex.Load(int3(fx, fy, 0)); return; }
    int R = (int)ceil(3.0f * gainSmoothFine);
    float2 acc = float2(0.0f, 0.0f);
    float wsum = 0.0f;
    for (int k = -R; k <= R; k++) {
        int x = fx, y = fy;
        if (blurDir == 0) x = clamp(fx + k, 0, W - 1); else y = clamp(fy + k, 0, H - 1);
        float w = exp(-0.5f * (float)(k * k) / (gainSmoothFine * gainSmoothFine));
        acc += w * gainTex.Load(int3(x, y, 0)); wsum += w;
    }
    blurOut[uint2(fx, fy)] = acc / wsum;
}
)";

// The decide pass (2026-10-22, work guide core-speed; shared/fald_change.h): one thread after each round's statistic sweep
// (roundIdx 0 / 1) and, with the starfield on, after S0 (roundIdx 2). (2026-11-12: the passes behind it that compare
// their own output — S1 / S2, the core's Z2 and each round's last cap pass — re-order what reads it themselves, in the
// late arguments buffer: FALD_ORDER_* in the common source.) It finishes the round's black-frame boost from the
// persistent count (the 2 x 1 texture the conv reads), and on the PARTIAL path (runMode bits 0-7 = 1) writes the indirect
// arguments of everything downstream from the change flags: a moved star statistic re-forms the plan (S1, S2) and
// re-sweeps round 0 in full; a moved drive / flag / LED-lag map of round 0 runs the convolution, the gain, the round-1
// sweep in full, and so on; nothing moved runs the round-1 sweep on the touched zones only, and the pixel pass over the
// rects alone (the hosts draw that one; the full-frame pixel pass is the indirect draw here). The flags are cleared by
// the last decide of the run. On the full path only the boost is written (the hosts dispatch everything directly).
// roundIdx 3 = BEFORE any sweep, when the caller's pass may have changed the whole frame (changeFlags[3], the dynamic
// tone map's peak: shared/fald_change.h): it orders S0 and round 0's sweep over the whole lattice INSTEAD of the
// touched zones' (the whole-lattice sweep rewrites those too), and every later decide takes that flag as "moved".
// With the fused star graph round 0 has neither sweep (S0F did it): the decide after S0F empties the star list and orders S3
// when a star statistic moved, a zone is pending or the frame changed; S3 fills the list.
// Argument slots (bytes; 3 uints each, the pixel pass 4): shared/fald_change.h FALD_ARGS_*.
inline const char* g_faldDecideSource = R"(
RWBuffer<uint> starGateOut : register(u2);               // the fused star graph: the gate's word "some zone acts" (roundIdx 2)
RWStructuredBuffer<uint> boostCount : register(u3);
RWTexture2D<float> boostOut : register(u4);              // this round's 2 x 1 (boost, count)
RWStructuredBuffer<uint> changeFlags : register(u5);
RWByteAddressBuffer args : register(u6);                 // the indirect arguments (the slots ARGS_*: the common source)
RWByteAddressBuffer lateArgs : register(u7);             // ... and the LATE ones: the statistic sweeps', the pixel pass's

[numthreads(1, 1, 1)]
void main() {
    uint mode = runMode & 0xFFu, so = (runMode >> 8) & 0x7Fu, nList = runMode >> 16;   // (bit 15: FALD_RUN_SKIP_BFIELDS)
    if (boostN != 0u && roundIdx < 2u) {                                 // this round's boost from the persistent count
        uint count = boostCount[roundIdx];
        float b = 1.0f;
        [loop] for (uint i = 0; i < boostN; i++) {
            if ((float)count < boostLut[2 * i]) break;
            b = boostLut[2 * i + 1];
        }
        boostOut[uint2(0, 0)] = b;
        boostOut[uint2(1, 0)] = (float)count;
    }
    if (mode != 1u) return;
    uint flagS = changeFlags[2], flag0 = changeFlags[0], flag1 = changeFlags[1], flagF = changeFlags[3];
    uint3 none = uint3(0u, 0u, 0u);
    uint3 zonesFull = uint3(cols, rows, ZoneSlices()), zonesFullC = uint3(cols, rows, 1u);
    uint3 zonesPart = uint3(nList, 1u, ZoneSlices()), zonesPartC = uint3(nList, 1u, 1u);
    uint3 lattice = uint3((cols + 15u) / 16u, (rows + 15u) / 16u, 1u);
    uint3 conv = uint3((cols * rows + 63u) / 64u, (sub * sub + so - 1u) / so, 1u);
    uint3 fine = uint3((cols * sub + 15u) / 16u, (rows * sub + 15u) / 16u, 1u);
    bool all = flagF != 0u;                                              // the frame changed everywhere (the caller's word)
    if (roundIdx == 3u || roundIdx == 2u) {
        // Before any sweep (3: the frame may have changed everywhere) and after S0 (2, the starfield on): round 0's sweep
        // on the touched zones, or over the whole lattice INSTEAD when the frame changed everywhere (the whole-lattice sweep
        // rewrites the touched zones too). After S0 the plan passes are ordered when a zone's S0 statistic moved; S1 / S2
        // re-order round 0's sweep over the whole lattice themselves if the PLAN moved (fald_change.h).
        if (roundIdx == 3u) {
            args.Store3(ARGS_STAR_S0_FULL, all ? zonesFull : none);
            args.Store3(ARGS_STAR_S0_FULL_COMBINE, all ? zonesFullC : none);
            args.Store3(ARGS_STAR_S0_PART, all ? none : zonesPart);
            args.Store3(ARGS_STAR_S0_PART_COMBINE, all ? none : zonesPartC);
        } else {
            bool star = ((flagS & 1u) | flagF) != 0u;
            args.Store3(ARGS_STAR_S1, star ? lattice : none);
            args.Store3(ARGS_STAR_S2, star ? lattice : none);
            // S3 rewrites the whole gate when it runs, the word included; when it does not, the standing gate holds
            bool gate = starFuse != 0u && ((flagS & 5u) | flagF) != 0u;
            args.Store3(ARGS_STAR_S3, gate ? lattice : none);
            [branch] if (gate) starGateOut[cols * rows] = 0u;
            lateArgs.Store3(ARGS_STAT0_STAR, uint3(0u, 1u, ZoneSlices()));   // the star list: empty until S3 fills it
            lateArgs.Store3(ARGS_STAT0_STAR_COMBINE, uint3(0u, 1u, 1u));
        }
        const bool fused = starFuse != 0u;                               // S0F holds round 0's sweep: neither of the two
        lateArgs.Store3(ARGS_STAT0_FULL, (all && !fused) ? zonesFull : none);
        lateArgs.Store3(ARGS_STAT0_FULL_COMBINE, (all && !fused) ? zonesFullC : none);
        lateArgs.Store3(ARGS_STAT0_PART, (all || fused) ? none : zonesPart);
        lateArgs.Store3(ARGS_STAT0_PART_COMBINE, (all || fused) ? none : zonesPartC);
        return;
    }
    flagS &= 2u;                                                         // from here on: the starfield's PLAN moved
    // The always-on core's bits (fald_change.h; fald_core2.h): flag0 2u = a zone's core statistics moved, 4u = a node peak
    // moved (the sweep); 8u = alpha_z moved (Z2 found it). Each orders only what reads the value: the zone passes on 2u /
    // 4u, a round's cap passes on 4u or that round's gain. The round-1 sweep and the pixel pass are ordered here from the
    // drives (+ alpha_z for the pixels) and RE-ordered in full by the pass that finds its output moved: Z2 and round 0's
    // last cap pass the round-1 sweep, round 1's last cap pass the pixel pass. The convolution and the gain are pure
    // functions of the drive maps: bit 0 only. With the core off none of its bits is ever set and nothing re-orders: the
    // arguments of 2026-10-22.
    uint drv0 = flagS | (flag0 & 1u) | flagF, node0 = flag0 & 4u, zone0 = flag0 & (2u | 4u);
    if (roundIdx == 0u) {                                                // after round 0's sweep (+ LED lag)
        args.Store3(ARGS_CONV0, drv0 != 0u ? conv : none);
        args.Store3(ARGS_GAIN0, drv0 != 0u ? fine : none);
        args.Store3(ARGS_CORE_LATTICE, (drv0 | zone0) != 0u ? lattice : none);   // the core's Z1 / Z2 (stateless: from this frame's stats)
        args.Store3(ARGS_CORE_FINE0, (drv0 | node0) != 0u ? fine : none);        // round 0's cap: the node peaks or the gain moved
        lateArgs.Store3(ARGS_STAT1_FULL, drv0 != 0u ? zonesFull : none);
        lateArgs.Store3(ARGS_STAT1_FULL_COMBINE, drv0 != 0u ? zonesFullC : none);
        lateArgs.Store3(ARGS_STAT1_PART, drv0 != 0u ? none : zonesPart);
        lateArgs.Store3(ARGS_STAT1_PART_COMBINE, drv0 != 0u ? none : zonesPartC);
        return;
    }
    uint drv1 = drv0 | (flag1 & 1u), pix = drv1 | (flag0 & 8u);          // after round 1's sweep
    args.Store3(ARGS_CONV1, drv1 != 0u ? conv : none);
    args.Store3(ARGS_GAIN1, drv1 != 0u ? fine : none);
    args.Store3(ARGS_CORE_FINE1, (drv1 | node0) != 0u ? fine : none);    // round 1's cap: the node peaks or the gain moved
    lateArgs.Store4(ARGS_PIXEL, uint4(3u, pix != 0u ? 1u : 0u, 0u, 0u)); // DrawInstancedIndirect: the fullscreen triangle or nothing
    lateArgs.Store4(ARGS_PIXEL_RECTS, uint4(3u, pix != 0u ? 0u : 1u, 0u, 0u));   // ... and the rects' draws exactly when it is nothing
    // (round 1's last cap pass, which runs after this, re-orders those two if its cap moved; it needs no flag)
    changeFlags[0] = 0u; changeFlags[1] = 0u; changeFlags[2] = 0u; changeFlags[3] = 0u;
}
)";

// Passes 2b + 2c in ONE dispatch (2026-10-22, work guide core-speed): (gain, ceiling B_est) on the fine grid and its
// separable Gaussian low-pass, bit for bit the three dispatches + copy above. Per fine texel the same gain from the same
// four loads, the same horizontal sum (k = -R .. R, the weight the same expression, acc and wsum in the same order) of
// the same clamped neighbours, then the same vertical sum of those sums — staged through groupshared memory instead of
// the two ping-pong textures, so the per-texel arithmetic is unchanged. A 16 x 16 tile of outputs with an apron of R
// each side; the apron's texels beyond the grid hold the gain of the clamped coordinate, exactly what the passes'
// clamp(x + k, 0, W - 1) read (a replicated edge row's horizontal sum is the edge row's). R = ceil(3 sigma) <=
// FALD_GAIN_BLUR_RMAX only (the groupshared limit); a larger sigma runs the three passes (the hosts decide at build:
// FaldGainBlurFused). gainSmoothFine <= 0: the gain itself (the blur passes copied it).
static const int FALD_GAIN_BLUR_RMAX = 20;    // 56 x 56 + 56 x 16 float2 + 41 float weights = 32420 bytes (D3D11: 32768)
inline const char* g_faldGainBlurSource = R"(
RWTexture2D<float2> gainBlurOut : register(u0);
groupshared float2 gG[56 * 56];   // the gain over the tile + apron (row-major, 56 wide)
groupshared float2 gH[56 * 16];   // its horizontal blur on the tile's 16 columns, apron rows included
groupshared float gBlurW[41];     // the Gaussian's weight of tap k at [k + R] (2 RMAX + 1): 32420 bytes in all, < 32768

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    int W = (int)(cols * sub), H = (int)(rows * sub);
    int R = (gainSmoothFine > 0.0f) ? (int)ceil(3.0f * gainSmoothFine) : 0;
    int span = 16 + 2 * R;
    int x0 = (int)gid.x * 16 - R, y0 = (int)gid.y * 16 - R;              // the apron's origin on the fine grid
    uint t = tid.y * 16u + tid.x;
    // the taps' weights, once per group (the passes' expression, the same float for every k), read by both sums below
    if (R > 0 && t < (uint)(2 * R + 1)) {
        int k = (int)t - R;
        gBlurW[t] = exp(-0.5f * (float)(k * k) / (gainSmoothFine * gainSmoothFine));
    }
    // the gain of every apron texel, at the clamped coordinate (= the blur passes' clamped loads of pass 2b's texture)
    for (uint e = t; e < (uint)(span * span); e += 256u) {
        int ax = (int)(e % (uint)span), ay = (int)(e / (uint)span);
        int fx = clamp(x0 + ax, 0, W - 1), fy = clamp(y0 + ay, 0, H - 1);
        float4 f = fieldsTex.Load(int3(fx, fy, 0));                    // (B_true, flat, B_est, flat): one load
        float bT = f.x / max(f.y, 1e-6f);
        float bE = f.z / max(f.w, 1e-6f);
        gG[ay * 56 + ax] = float2(RawGain(bT, bE), bE);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gainSmoothFine <= 0.0f) {                                            // no low-pass: the gain as it is
        int ox0 = (int)gid.x * 16 + (int)tid.x, oy0 = (int)gid.y * 16 + (int)tid.y;
        if (ox0 < W && oy0 < H) gainBlurOut[uint2(ox0, oy0)] = gG[(tid.y + R) * 56 + tid.x + R];
        return;
    }
    // horizontal: the tile's 16 columns on every apron row (the vertical sum reads them), the passes' k order and weights
    for (uint e2 = t; e2 < (uint)(span * 16); e2 += 256u) {
        int cx = (int)(e2 % 16u), ry = (int)(e2 / 16u);
        float2 acc = float2(0.0f, 0.0f);
        float wsum = 0.0f;
        for (int k = -R; k <= R; k++) {
            float w = gBlurW[k + R];
            acc += w * gG[ry * 56 + cx + R + k]; wsum += w;
        }
        gH[ry * 16 + cx] = acc / wsum;
    }
    GroupMemoryBarrierWithGroupSync();
    // vertical, on the tile's own texels
    int ox = (int)gid.x * 16 + (int)tid.x, oy = (int)gid.y * 16 + (int)tid.y;
    if (ox >= W || oy >= H) return;
    float2 acc2 = float2(0.0f, 0.0f);
    float wsum2 = 0.0f;
    for (int k2 = -R; k2 <= R; k2++) {
        float w2 = gBlurW[k2 + R];
        acc2 += w2 * gH[((int)tid.y + R + k2) * 16 + (int)tid.x]; wsum2 += w2;
    }
    gainBlurOut[uint2(ox, oy)] = acc2 / wsum2;
}
)";
// Both hosts run the fused pass when the file's sigma allows it (the same float32 arithmetic as the shader's R).
inline bool FaldGainBlurFused(float gainSmoothCells, unsigned int sub) {
    const float sigma = gainSmoothCells * (float)sub;
    const int R = sigma > 0.0f ? (int)ceilf(3.0f * sigma) : 0;
    return R <= FALD_GAIN_BLUR_RMAX;
}

// Pass 3: per-pixel correction of the ORIGINAL processed frame with the final fields.
// debugMode 1 = visualise gain-1 (white = no change, red = brighten, blue = darken, +-25 % full scale), 2 = B_true, 3 = B_est,
// 4 = identity passthrough (the layer runs its passes but outputs the source: isolates the overlay path itself),
// 5 = the pedestal term actually applied (|adj| * fade, per channel, x100: 1 nit of subtraction shows as 100 nits;
//     the colour is the colour of what is subtracted or lifted), 6 = the influence of the per-channel toggle:
//     |adj_channel - adj_white| * fade, x100 (what changes on screen when the toggle flips; black = nothing),
//     7 = temporal settling: per cell, the instantaneous drive minus the panel clock's LED state of this frame (the
//     clocks' mean; red = the state is still BELOW the frame's drive, i.e. the LEDs are modelled as still rising; blue =
//     above, falling), +-25 % drive full scale. LED lag off: no difference (grey).
//     8 = the black-frame boost's zone map of the corrected frame (round 1): white = the zone counts as non-black,
//     black = it does not; passthrough when the panel file has no boost LUT.
//     9 = starfield balancing at a glance, per ZONE (single pixels are invisible): grey level = the zone's weight
//     w0_field x its protection (a zone with gate G = 0 shows the weight it carries for its neighbours' border
//     pixels — its own pixels are never acted on; 0 < G < 1 a mix of both),
//     tinted blue by how far the zone's peak is pulled down (ln ratio,
//     2 stops = full tint); passthrough when the option is off. View 4 stays a pure
//     passthrough of the SOURCE frame.
//     (10 was the glow fill's view; the fill was removed 2026-10-07.)
// The vertex shader of the pixel pass: a fullscreen triangle with no vertex buffer and no input
// layout (Draw(3, 0) on a triangle list). The overlay path binds its own identical g_vsSource
// (src/shader.h) before calling FaldRunPasses, because its main pass uses the same one; the DWM
// hook cannot — its LUT vertex shader reads a POSITION/TEXCOORD vertex buffer — so it compiles
// this. Its output signature IS PS_INPUT below; keep the two in step.
inline const char* g_faldFullscreenVsSource = R"(
struct VS_OUTPUT {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

VS_OUTPUT main(uint id : SV_VertexID) {
    VS_OUTPUT o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
)";

inline const char* g_faldPixelSource = R"(
struct PS_INPUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_INPUT i) : SV_Target {
    int2 px = int2(i.pos.xy);
    float4 src = frameTex.Load(int3(px, 0));
    if (!InLattice(px) || debugMode == 4) return src;
    float3 img = PanelNits(src.rgb);
    // The fused star graph's gate: Balance is called only where it can act (the rules above g_faldStarFuseSource). On a HELD
    // run (starFuse 2) the pixels are newer than the plan: the word "some zone acts" speaks of the old frame's peaks, so only
    // the zone's threshold — a function of the plan alone — decides.
    bool mayPull = true;
    [branch] if (starFuse != 0u) {
        mayPull = false;
        [branch] if (starFuse == 2u || starGateTex[cols * rows] != 0u) {
            uint2 zg = ZoneOfPixel(px);
            mayPull = max(img.r, max(img.g, img.b)) > asfloat(starGateTex[zg.y * cols + zg.x]);
        }
    }
    [branch] if (mayPull) {
        if (starOn != 0u) img = Balance(img, px);       // the frame the layer works on (S1); the fields below come from it
    }
    float bT, bE; SampleFields(float2(px), bT, bE);
    float2 gain = gainTex.SampleLevel(linearClamp, FineUV(float2(px)), 0);   // .x gain, .y the ceiling's B_est (C15)
    if (debugMode == 1) {
        // diverging map, the DLC analysis convention: white = no change, red = brighten, blue = darken,
        // +-25 % full scale (saturated red/blue), on a 100-nit white
        float t = saturate(abs(gain.x - 1.0f) * 4.0f);
        float3 c = (gain.x >= 1.0f) ? float3(1.0f, 1.0f - t, 1.0f - t) : float3(1.0f - t, 1.0f - t, 1.0f);
        return float4(c * DebugWhite(), 1.0f);
    }
    if (debugMode == 2) { float v = saturate(bT) * DebugWhite(); return float4(v, v, v, 1.0f); }
    if (debugMode == 3) { float v = saturate(bE) * DebugWhite(); return float4(v, v, v, 1.0f); }
    if (debugMode == 7) {
        uint2 c = ZoneOfPixel(px);                          // inside the lattice here
        float dInst = driveTex.Load(int3((int2)c, 0));
        float dFilt = driveEstTex.Load(int3((int2)c, 0));
        float diff = dInst - dFilt;                         // > 0: instantaneous drive above the state (rising)
        float t = saturate(abs(diff) * 4.0f);
        float3 cc = (diff >= 0.0f) ? float3(1.0f, 1.0f - t, 1.0f - t) : float3(1.0f - t, 1.0f - t, 1.0f);
        return float4(cc * DebugWhite(), 1.0f);
    }
    if (debugMode == 8) {
        if (boostN == 0u) return src;
        uint2 c8 = ZoneOfPixel(px);
        float v8 = (activeTex.Load(int3((int2)c8, 0)) > 0.5f) ? DebugWhite() : 0.0f;
        return float4(v8, v8, v8, 1.0f);
    }
    if (debugMode == 9) {
        if (starOn == 0u) return src;
        uint2 c9 = ZoneOfPixel(px);
        float4 zp = starPlanTex.Load(int3((int2)c9, 0));              // w0_field, ln target, 0, ln peak
        float wz = zp.x * (1.0f - StarSmooth(starNbLo, starNbHi, starPlan2Tex.Load(int3((int2)c9, 0)).y));   // x the protection
        float down = wz * starEven * min(zp.y - zp.w, 0.0f);          // ln(new peak / peak) of a zone above its target
        float tb = saturate(-down / 1.3862944f);                      // 2 stops = ln 4
        float3 col9 = wz * float3(1.0f - tb, 1.0f - tb, 1.0f);
        return float4(col9 * DebugWhite(), 1.0f);
    }
    if (debugMode == 5 || debugMode == 6) {
        float maxc = max(img.r, max(img.g, img.b));
        float s = min(maxc, white);
        float3 t1 = PedestalTerm(img, s, max(bT, 0.0f), bE, maxc, 1u);   // per-channel, as applied (gain + fades)
        float3 t0 = PedestalTerm(img, s, max(bT, 0.0f), bE, maxc, 0u);   // white
        float3 shown = (debugMode == 5) ? abs((pedMode == 1) ? t1 : t0) : abs(t1 - t0);
        return float4(PanelNitsToScRGB(min(shown * 100.0f, white)), 1.0f);   // x100 nits per nit
    }
    float3 req = Correct(img, bT, bE, CoreGain(gain, float2(px)));   // the always-on core (fald_core2.h)
    return float4(PanelNitsToScRGB(req), src.a);
}
)";
