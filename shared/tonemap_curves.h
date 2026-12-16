// Peak-preserving shoulder curves (SoftClip, Reinhard) for the ICtCp I-channel tonemapper — the ONE
// copy of their HLSL. The overlay pixel shader (src/shader.h) and the DWM hook pixel shader
// (dwm_hook/hook_shader.h) both splice DLUT_TONEMAP_CURVES_HLSL into their source, so the two paths
// cannot drift apart. tests/test_tonemap_curves.cpp runs this text on WARP against a CPU port.
//
// Domain: PQ (I of ICtCp, 0..1). Knee k = BT.2390's KS = 1.5 pqTgt - 0.5 pqSrc, floored at 0 (0 for SDR
// targets <= 203 nits: full range). In BT.2390's source-normalised terms KS = 1.5 maxLum - 0.5: the shoulder
// always spans 3x its output (S = 3H), so the knee rises toward the target when little compression is
// needed and drops when much is. It was 0.8 * pqTgt (401 nits at an 1800 target) until 2026-10-07: that
// compressed content the panel can show (1000 nits read 823..863 on an 1800 target), while a fixed knee at
// PQ(0.8 * target) (1440 nits) would squeeze up to 8.6:1 above it for a 10000-nit source (owner, 2026-10-07:
// "if it's correct" -> the standard's rule).
//   x = I - k       overshoot above the knee
//   H = pqTgt - k   headroom (knee -> target peak)
//   S = pqSrc - k   source range (knee -> source / detected frame peak)
// Below the knee: identity. The curves engage only for S > H (source peak above target); otherwise
// identity + clip at the target (ApplyTonemappingICtCp already takes that branch for headroom <= 0).
//
// On [0, S] both curves satisfy
//   f(0) = 0 and f'(0) = 1   C1 join with the identity below the knee (no slope kink)
//   f(S) = H                 the source peak lands exactly on the target (peak preserving)
//   f' > 0, f'' < 0, f <= min(x, H)
//   pqSrc -> pqTgt           k -> pqTgt and the shoulder [k, pqSrc] shrinks to nothing: continuous into
//                            the identity + clip branch at headroom 0 (r = H/S stays 1/3 meanwhile)
// Content above the source peak (x > S) clips at the target, as BT.2390 does. Causes: a static source
// peak set too low; the dynamic detector's rise lag / stride-4 misses; and saturated highlights — the
// detector measures PQ of BT.709 LUMINANCE (shared/peak_detect.h) while the curve maps the ICtCp I
// channel, which sits above PQ(Y) for saturated colours (~+0.03 PQ for 709 blue, +0.01 magenta), so a
// frame whose peak is set by a saturated highlight flattens that highlight's top (BT.2390: same).
// ApplyTonemappingICtCp does not apply its 3 % crossfade to these two curves: they are continuous into
// identity + clip on their own, and the crossfade would re-introduce a partial hard clip at the target.
//
// History. The original curves (to 2026-03) were k + H(1 - exp(-x/H)) and k + H x / (x + H): slope 1
// at the knee and a shape independent of the source, but the peak only approached the target
// asymptotically (target 1700: a 4000-nit peak showed at 1250, 10000 at 1436). ef0f703 (2026-03-18)
// replaced H by S in the rate: a slope kink at the knee (H/S, 0.64 at 1700/4000) and harder
// compression the brighter the frame (the peak always landed at 63 % / 50 % of the headroom, ~985
// nits at target 1700). These keep the original's knee join and add the peak constraint (with the
// original's knee they were >= the original curve everywhere and tended to it as S -> infinity); since
// 2026-10-07 the knee is BT.2390's (above).
//
// Reinhard: extended Reinhard in the overshoot
//   f(x) = x / (1 + c x),  c = 1/H - 1/S = (S - H) / (S H)
//   f'(x) = 1 / (1 + c x)^2  ->  f'(0) = 1;   f(S) = S / (1 + S/H - 1) = H;   f'' = -2c / (1 + c x)^3 < 0
//   S -> H: c -> 0, f -> x.   S -> inf: f -> x / (1 + x/H), the original curve.
//
// SoftClip: normalised exponential
//   f(x) = H (1 - exp(-a x)) / (1 - exp(-a S))
//   f(S) = H by construction. f'(0) = a H / (1 - exp(-a S)) = 1  <=>  a H = 1 - exp(-a S).
//   With u = a S, r = H/S in (0, 1), d = 1 - r = (S - H)/S:   g(u) = (1 - exp(-u)) / u = r.
//   g falls strictly from 1 (u -> 0) to 0 (u -> inf), so there is exactly one root u* > 0 iff S > H,
//   and 2d <= u* < 1/r, i.e. a = u*/S in (0, 1/H)
//   [lower: u - 1 + exp(-u) <= u^2/2 gives d = 1 - g(u*) <= u*/2;  upper: r u* = 1 - exp(-u*) < 1].
//   S -> H: u* ~ 2d -> 0 and f -> x.   S -> inf: a -> 1/H and f -> H (1 - exp(-x/H)), the original.
//   The profile t = x/S -> H E(u t) / E(u) (E(y) = 1 - exp(-y)) depends only on r, and u is a
//   per-frame constant; it is solved per pixel (only pixels above the knee pay) with a fixed cost:
//     start  u0 = d (1 + r + r d / 3) / r   — 2d + 4/3 d^2 + O(d^3) as d -> 0 (the series of the
//            root), -> 1/r as r -> 0; within 1.71 % of u* over all of (0, 1) and always above the
//            maximum of phi at u = -ln r;
//     then two Newton steps on  phi(u) = d u - (u - E(u))   (= E(u) - r u, written so the d -> 0 end
//            does not cancel), phi'(u) = d - E(u). phi is concave and u0 lies past its maximum, so
//            Newton converges without oscillating; two steps leave < 4e-10 relative error in exact
//            arithmetic. In float the knee slope is 1 within 1e-6 for r >= 0.05 (every reachable
//            setting: targets are clamped to >= 10 nits, so r >= ~0.2); it degrades only for r ~ 1e-3.
//            Each step is clamped to the bracket [2d, 1/r] against float noise.
//   E(y) uses a 7-term Taylor series below y = 1/8 (truncation < 1.3e-11 relative, the size of the
//   step at the hand-off), because 1 - exp(-y) cancels as y -> 0, which is exactly the S -> H end.
//   r and d are passed separately (each computed without cancellation) and never re-derived from
//   each other: GPU division may round H/S to exactly 1 when S is 1 ulp above H, and d > 0 must still
//   drive the solve (u >= 2d > 0, so no 0/0). d <= 0 falls back to identity + clip.
//   Guard: r is floored at 1e-4 (H < 1e-4 S, i.e. a target below ~1e-6 nits — unreachable, defensive).
//
// Cost per pixel above the knee: SoftClip 4 exp + ~50 ALU, Reinhard 1 division (below the knee both
// return early — unless the compiler flattens the branch, which still costs only that much). With the
// source peak at or below the target, ApplyTonemappingICtCp never calls them (uniform branch).
//
// The HLSL uses no identifiers from either host shader except its own parameters (the hook's
// cbuffer has pqSourcePeak / pqTargetPeak and globals c1..c3 — do not use those names here).
//
// BT.2446A ("BT.2446A" in the GUI; the name is kept, owner decision 2026-09-13) also lives here, so the
// overlay and the hook run one copy. It is NOT BT.2446-1 Method A: it borrows Method A's log/piecewise
// shape for a SHOULDER only — identity below a knee at 0.8 x target (linear, source-normalised; 0 for SDR
// targets <= 203 nits), the overshoot above it mapped with a fixed rho_SDR = 33 and rho_HDR from the
// compression ratio (overshoot range / headroom), then scaled into the headroom. Inputs are linear and
// normalised by the source peak (Y = 1 is the source peak). Content above the source peak (Y > 1: a
// static Source set too low, the dynamic detector's rise lag) is clamped: it used to extrapolate the
// curve past the target (4000-nit pixel, detected 1200, target 1000 -> 1329 nits), so the output now
// never exceeds the target.
//
// Dynamic-peak floor (C++, both hosts): in dynamic mode the source peak fed to the curves is the
// detected frame peak, floored. SoftClip / Reinhard / HardClip floor at the target (detected <= target
// -> identity + clip). BT.2390 and BT.2446A need a source strictly above the target — BT.2390's knee
// KS = 1.5 maxLum - 0.5 reaches 1 at source == target and its Hermite segment divides by (1 - KS) — so
// they floor at target x 1.1 (owner decision 2026-09-13; replaced a 1.0x..1.5x ramp over 400..4000-nit
// targets whose constants had no stated basis and which darkened 1600-nit content on a 1600-nit target
// to 1564 by running it as source 1867).
#pragma once

constexpr float kDlutDynamicFloorRatioWithKnee = 1.1f;

// Dynamic-mode source-peak floor in nits for a tonemap curve (raisedFloor: BT.2390 or BT.2446A).
// Targets <= 203 nits (SDR targets) keep floor = target: both shaders skip detection there and use the
// floor AS the source peak, so a raised floor would run the curve over all content (a permanent
// shadow / mid-tone lift) where the floor = target gives identity + clip.
inline float DlutDynamicPeakFloorNits(float targetNits, bool raisedFloor) {
    return (raisedFloor && targetNits > 203.0f) ? targetNits * kDlutDynamicFloorRatioWithKnee : targetNits;
}

#define DLUT_TONEMAP_CURVES_HLSL R"TMC(
// ---- Peak-preserving SoftClip / Reinhard (one copy: shared/tonemap_curves.h, derivation there) ----
// Knee: BT.2390's KS (TonemapShoulderKnee_PQ). On [knee, src peak]: slope 1 at the knee, the source
// peak maps exactly to the target, monotone, concave, never above the target. Above the source peak:
// clip at the target. Source peak <= target: identity + clip.

// 1 - exp(-y) for y >= 0 without the cancellation near 0 (7-term Taylor below 1/8)
float TonemapOneMinusExpNeg(float y) {
	float series = y * (1.0 - (1.0 / 2.0) * y * (1.0 - (1.0 / 3.0) * y * (1.0 - (1.0 / 4.0) * y *
	               (1.0 - (1.0 / 5.0) * y * (1.0 - (1.0 / 6.0) * y * (1.0 - (1.0 / 7.0) * y))))));
	return (y < 0.125) ? series : 1.0 - exp(-y);
}

// SoftClip rate u = a*S: the root of (1 - exp(-u)) / u = r, for r = H/S and d = (S - H)/S, d > 0
float TonemapSoftClipRate(float r, float d) {
	r = max(r, 1e-4);
	float u = d * (1.0 + r + r * d * (1.0 / 3.0)) / r;
	[unroll] for (int i = 0; i < 2; i++) {
		float e = TonemapOneMinusExpNeg(u);
		u = clamp(u - (d * u - (u - e)) / (d - e), 2.0 * d, 1.0 / r);
	}
	return u;
}

// Shoulder knee (PQ): BT.2390's KS = 1.5 maxLum - 0.5 in source-normalised PQ = 1.5 pqTgt - 0.5 pqSrc
// absolute, floored at 0; 0 for SDR targets <= 203 nits (full range).
float TonemapShoulderKnee_PQ(float pqSrcPeak, float pqTgtPeak, float targetNits) {
	return (targetNits <= 203.0) ? 0.0 : max(1.5 * pqTgtPeak - 0.5 * pqSrcPeak, 0.0);
}

// SoftClip - PQ native: normalised exponential shoulder k + H (1 - exp(-a x)) / (1 - exp(-a S))
float TonemapSoftClip_PQ(float I, float pqSrcPeak, float pqTgtPeak, float targetNits) {
	float pqKnee = TonemapShoulderKnee_PQ(pqSrcPeak, pqTgtPeak, targetNits);
	if (I <= pqKnee) return I;
	float H = pqTgtPeak - pqKnee;
	float S = pqSrcPeak - pqKnee;
	float d = (pqSrcPeak - pqTgtPeak) / S;
	if (S <= H || H <= 0.0 || d <= 0.0) return min(I, pqTgtPeak);
	float u = TonemapSoftClipRate(H / S, d);
	float t = (I - pqKnee) / S;
	return min(pqKnee + H * TonemapOneMinusExpNeg(u * t) / TonemapOneMinusExpNeg(u), pqTgtPeak);
}

// Reinhard - PQ native: extended Reinhard shoulder k + x / (1 + x (S - H) / (S H))
float TonemapReinhard_PQ(float I, float pqSrcPeak, float pqTgtPeak, float targetNits) {
	float pqKnee = TonemapShoulderKnee_PQ(pqSrcPeak, pqTgtPeak, targetNits);
	if (I <= pqKnee) return I;
	float H = pqTgtPeak - pqKnee;
	float S = pqSrcPeak - pqKnee;
	if (S <= H || H <= 0.0) return min(I, pqTgtPeak);
	float x = I - pqKnee;
	return min(pqKnee + x / (1.0 + x * (pqSrcPeak - pqTgtPeak) / (S * H)), pqTgtPeak);
}

// BT.2446A-style log shoulder - LINEAR, normalised by the source peak (Y = 1 is the source peak;
// targetPeak = target / source). Identity below the knee, never above targetPeak (derivation above).
float TonemapBT2446A(float Y, float targetPeak, float targetNits) {
	float knee = (targetNits <= 203.0) ? 0.0 : targetPeak * 0.8;
	if (Y <= knee) return Y;
	float overshoot = Y - knee;
	float maxOvershoot = 1.0 - knee;
	float headroom = targetPeak - knee;
	float normalizedOvershoot = saturate(overshoot / maxOvershoot);   // above the source peak: clamp
	float Yg = pow(normalizedOvershoot, 1.0 / 2.4);
	float compressionRatio = maxOvershoot / headroom;
	float pHDR = 1.0 + 32.0 * pow(compressionRatio, 1.0 / 2.4);
	float pSDR = 1.0 + 32.0;
	float Yp = log(1.0 + (pHDR - 1.0) * Yg) / log(pHDR);
	float Yc;
	if (Yp <= 0.7399)      Yc = Yp * 1.0770;
	else if (Yp < 0.9909)  Yc = Yp * (-1.1510 * Yp + 2.7811) - 0.6302;
	else                   Yc = Yp * 0.5000 + 0.5000;
	float Ysdr = (pow(pSDR, Yc) - 1.0) / (pSDR - 1.0);
	float compressed = pow(max(Ysdr, 0.0), 2.4);
	return min(knee + compressed * headroom, targetPeak);
}
)TMC"

// ITU-R BT.2390 Annex 5 (§5.4.1) two-sided ICtCp chroma scaling factor: min(I_mapped / I_in, I_in / I_mapped).
// Shared CPU reference for tests (matches the HLSL expression in hook_shader.h and src/shader.h).
inline float DlutBt2390ChromaScale(float I_in, float I_mapped) {
	if (!(I_in > 1e-6f)) return 1.0f;
	const float denom = (I_mapped > 1e-6f) ? I_mapped : 1e-6f;
	const float a = I_mapped / I_in;
	const float b = I_in / denom;
	return a < b ? a : b;
}
