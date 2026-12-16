// DesktopLUT DWM Hook - hook_shader.h
// Shader string literals for the DWM hook: main vertex/pixel shader (peak detection: shared/peak_detect.h).
// Extracted from dllmain.cpp for maintainability. Precompiled into hook_shader_bytecode.h (no runtime D3DCompile).

#pragma once

#include "hook_log.h"  // STRINGIFY, DITHER_GAMMA
#include "noise.h"     // NOISE_SIZE
#include "../shared/tonemap_curves.h"  // DLUT_TONEMAP_CURVES_HLSL (SoftClip / Reinhard, shared with the overlay)
#include "../shared/hdr_dither.h"      // DLUT_HDR_DITHER_HLSL (post-LUT TPDF dither, shared with the overlay)
#include "../shared/mhc_scanout_hlsl.h" // DLUT_MHC_SCANOUT_HLSL (the live edit preview's MHC2 stage, shared with the overlay)

// The dither tile as the pass samples it (t2, R32G32B32A32_FLOAT, NOISE_SIZE x NOISE_SIZE, point + wrap): r = the tile
// value u = (b + 0.5) / 256 at that position, g = the tile half a tile to the right, b = half a tile down, a = 0. The HDR
// output dither wants three decorrelated samples per pixel; they used to be three fetches of a one-channel tile at
// those two fixed offsets - the same three values, now in one texel (rgba: NOISE_SIZE * NOISE_SIZE * 4 floats).
inline void HookBuildNoiseTexels(float* rgba) {
	const int half = NOISE_SIZE / 2;
	for (int y = 0; y < NOISE_SIZE; y++)
		for (int x = 0; x < NOISE_SIZE; x++) {
			float* t = rgba + ((size_t)y * NOISE_SIZE + x) * 4;
			t[0] = (float)((noiseBytes[y][x] + 0.5) / 256);
			t[1] = (float)((noiseBytes[y][(x + half) % NOISE_SIZE] + 0.5) / 256);
			t[2] = (float)((noiseBytes[(y + half) % NOISE_SIZE][x] + 0.5) / 256);
			t[3] = 0.0f;
		}
}

// Main vertex + pixel shader (VS, PS) — handles HDR/SDR/ACM color modes, ICtCp tonemapping, 3D LUT, output dither
static char g_shaders[] = R"(
struct VS_INPUT {
	float2 pos : POSITION;
	float2 tex : TEXCOORD;
};

struct VS_OUTPUT {
	float4 pos : SV_POSITION;
	float2 tex : TEXCOORD;
};

Texture2D backBufferTex : register(t0);
Texture3D lutTex : register(t1);
SamplerState smp : register(s0);

Texture2D noiseTex : register(t2);
SamplerState noiseSmp : register(s1);

Texture2D<float> pqOetfLUT : register(t3);
Texture2D<float> pqEotfLUT : register(t4);
Texture2D<float> peakTexture : register(t5);
SamplerState linearSmp : register(s2);

cbuffer Constants : register(b0) {
	int lutSize;
	int colorMode;       // 0=SDR 8-bit, 1=HDR, 2=ACM SDR
	int ditherLevels;
	int tonemapEnabled;

	int tonemapCurve;    // 0-4 (BT2390, SoftClip, Reinhard, BT2446A, HardClip)
	float tonemapTargetNits;
	float pqSourcePeak;  // Precomputed PQ of source peak (or floor for dynamic)
	float pqTargetPeak;  // Precomputed PQ of target peak

	int tonemapDynamic;
	int hasLut;          // 1 if 3D LUT loaded for this monitor
	float hdrDitherLsb;  // HDR output dither amplitude: 1/1023 (10-bit) or 1/4095 (12-bit) or 0 = off
	uint featureFlags;   // CP4: bit 0 = ACM wide-gamut residual, bit 1 = BT.2390 ICtCp chroma scale (0 = legacy bit-exact)
};

// Live edit preview (src/mhc_preview.h): this monitor's scanout runs an identity profile and the pass applies its MHC
// profile last (DLUT_MHC_SCANOUT_HLSL). Unbound (reads 0) = off. xyz = the as-applied matrix rows.
cbuffer MhcPreview : register(b1) {
	float4 mhcRow0;      // w = on (0/1)
	float4 mhcRow1;      // w = LUT entries per channel
	float4 mhcRow2;      // w = 0
};
Texture2D<float> mhcLutTex : register(t6);   // the profile's LUTs, rows R/G/B

// CP5 optional in-DWM display modules (clean-copy FP16 deband, CAT16 circadian warmth, real-time analysis).
// Unbound (reads 0) = completely bypassed with zero extra samples and bit-exact legacy output.
cbuffer ExtraParams : register(b2) {
	float4 warmthRow0;       // xyz = CAT16 linear Rec.709 matrix row 0, w = debandStrength (0..1)
	float4 warmthRow1;       // xyz = CAT16 linear Rec.709 matrix row 1, w = invSrcW (1 / sourceWidth)
	float4 warmthRow2;       // xyz = CAT16 linear Rec.709 matrix row 2, w = invSrcH (1 / sourceHeight)
	uint   extraFlags;       // bit 0 = deband, bit 1 = CAT16 warmth, bits 8-11 = analysis (1=heatmap, 2=gamut, 3=zebra)
	float  extraTargetNits;  // target peak nits (HDR zebra clipping threshold)
	float  extraMaxU;        // (bbWidth - 0.5) / sourceWidth
	float  extraMaxV;        // (bbHeight - 0.5) / sourceHeight
	float  extraSdrWhiteNits;// display Windows SDR white level in nits (for SDR/ACM heatmap & HDR overlay brightness)
	float3 extraPad;
};

// Linear sRGB/scRGB -> Linear Display P3 (D65) for in-DWM gamut excursion analysis.
static const float3x3 scrgb_to_p3 = {
	0.8224620, 0.1775380, 0.0000000,
	0.0331942, 0.9668058, 0.0000000,
	0.0170826, 0.0723974, 0.9105200
};

// BT.709 <-> Rec.2020 conversion
static float3x3 scrgb_to_bt2100 = {
2939026994.L / 585553224375.L, 9255011753.L / 3513319346250.L,   173911579.L / 501902763750.L,
  76515593.L / 138420033750.L, 6109575001.L / 830520202500.L,    75493061.L / 830520202500.L,
  12225392.L / 93230009375.L, 1772384008.L / 2517210253125.L, 18035212433.L / 2517210253125.L,
};

static float3x3 bt2100_to_scrgb = {
 348196442125.L / 1677558947.L, -123225331250.L / 1677558947.L,  -15276242500.L / 1677558947.L,
-579752563250.L / 37238079773.L, 5273377093000.L / 37238079773.L,  -38864558125.L / 37238079773.L,
 -12183628000.L / 5369968309.L, -472592308000.L / 37589778163.L, 5256599974375.L / 37589778163.L,
};

// ICtCp color space matrices (Dolby)
static const float3x3 Rec2020_to_LMS = {
	0.41210938, 0.52392578, 0.06396484,
	0.16674805, 0.72045898, 0.11279297,
	0.02416992, 0.07543945, 0.90039063
};
static const float3x3 LMS_to_Rec2020 = {
	3.43661000, -2.50645000,  0.06984000,
	-0.79133000,  1.98360000, -0.19227000,
	-0.02595000, -0.09891000,  1.12486000
};
static const float3x3 LMSprime_to_ICtCp = {
	0.50000000,  0.50000000,  0.00000000,
	1.61376953, -3.32348633,  1.70971680,
	4.37817383, -4.24560547, -0.13256836
};
static const float3x3 ICtCp_to_LMSprime = {
	1.0,  0.00860904,  0.11102963,
	1.0, -0.00860904, -0.11102963,
	1.0,  0.56003134, -0.32062717
};

// PQ constants for analytical fallback (compute shader peak detection)
static float m1 = 1305 / 8192.;
static float m2 = 2523 / 32.;
static float c1 = 107 / 128.;
static float c2 = 2413 / 128.;
static float c3 = 2392 / 128.;

// PQ via 1D LUT (sqrt-domain OETF, uniform EOTF)
float3 Linear_to_PQ(float3 L) {
	float3 sq = sqrt(max(L, 0.0));
	float scale = 4095.0 / 4096.0;
	float bias = 0.5 / 4096.0;
	return float3(
		pqOetfLUT.SampleLevel(linearSmp, float2(sq.x * scale + bias, 0.5), 0),
		pqOetfLUT.SampleLevel(linearSmp, float2(sq.y * scale + bias, 0.5), 0),
		pqOetfLUT.SampleLevel(linearSmp, float2(sq.z * scale + bias, 0.5), 0));
}
float3 PQ_to_Linear(float3 pq) {
	float scale = 4095.0 / 4096.0;
	float bias = 0.5 / 4096.0;
	return float3(
		pqEotfLUT.SampleLevel(linearSmp, float2(max(pq.x, 0.0) * scale + bias, 0.5), 0),
		pqEotfLUT.SampleLevel(linearSmp, float2(max(pq.y, 0.0) * scale + bias, 0.5), 0),
		pqEotfLUT.SampleLevel(linearSmp, float2(max(pq.z, 0.0) * scale + bias, 0.5), 0));
}
float Linear_to_PQ_scalar(float L) {
	float sq = sqrt(max(L, 0.0));
	return pqOetfLUT.SampleLevel(linearSmp, float2(sq * (4095.0/4096.0) + (0.5/4096.0), 0.5), 0);
}
float PQ_to_Linear_scalar(float pq) {
	return pqEotfLUT.SampleLevel(linearSmp, float2(max(pq, 0.0) * (4095.0/4096.0) + (0.5/4096.0), 0.5), 0);
}

// Analytical PQ (for legacy LUT path when tonemap disabled)
float3 pq_eotf(float3 e) {
	float3 ep = pow(max(e, 0.0), 1 / m2);
	return pow(max(ep - c1, 0) / (c2 - c3 * ep), 1 / m1);
}
float3 pq_inv_eotf(float3 y) {
	float3 ym = pow(max(y, 0.0), m1);
	return pow((c1 + c2 * ym) / (1 + c3 * ym), m2);
}

// ========== Tonemapping curves (PQ-native, from shader.h) ==========

float TonemapBT2390_PQ(float I, float pqSrcPeak, float pqTgtPeak) {
	float iw = pqSrcPeak;
	float ow = pqTgtPeak;
	float E = I / iw;
	float maxLum = ow / iw;
	float KS = 1.5 * maxLum - 0.5;
	KS = max(KS, 0.0);
	if (KS >= 1.0) return clamp(E * iw, 0.0, ow);
	if (E <= KS) return E * iw;
	float t = (E - KS) / (1.0 - KS);
	float t2 = t * t, t3 = t2 * t;
	float h00 = 2.0*t3 - 3.0*t2 + 1.0;
	float h10 = t3 - 2.0*t2 + t;
	float h01 = -2.0*t3 + 3.0*t2;
	float E_mapped = h00 * KS + h10 * (1.0 - KS) + h01 * maxLum;
	return clamp(E_mapped * iw, 0.0, ow);
}

// SoftClip + Reinhard (peak-preserving) + BT.2446A: one copy shared with the overlay, shared/tonemap_curves.h
)" DLUT_TONEMAP_CURVES_HLSL R"(

float TonemapHardClip_PQ(float I, float pqTgtPeak) {
	return min(I, pqTgtPeak);
}

float3 ApplyTonemappingICtCp(float3 ictcp) {
	float I = ictcp.x;
	if (I <= 0.0) return ictcp;

	float pqSrcPeak;
	if (tonemapDynamic > 0 && tonemapTargetNits > 203.0) {
		float pqDetected = peakTexture.Load(int3(0, 0, 0));
		pqSrcPeak = max(pqDetected, pqSourcePeak);
	} else {
		pqSrcPeak = pqSourcePeak;
	}

	float pqTgtPeak = pqTargetPeak;
	float headroom = pqSrcPeak - pqTgtPeak;
	float margin = pqTgtPeak * 0.03;

	if (headroom <= 0.0) {
		float I_clipped = min(ictcp.x, pqTgtPeak);
		if ((featureFlags & 2u) != 0u) {
			float chromaScale = (I > 1e-6) ? min(I_clipped / I, I / max(I_clipped, 1e-6)) : 1.0;
			return float3(I_clipped, ictcp.y * chromaScale, ictcp.z * chromaScale);
		}
		ictcp.x = I_clipped;
		return ictcp;
	}

	float I_mapped;
	if (tonemapCurve == 0)
		I_mapped = TonemapBT2390_PQ(I, pqSrcPeak, pqTgtPeak);
	else if (tonemapCurve == 1)
		I_mapped = TonemapSoftClip_PQ(I, pqSrcPeak, pqTgtPeak, tonemapTargetNits);
	else if (tonemapCurve == 2)
		I_mapped = TonemapReinhard_PQ(I, pqSrcPeak, pqTgtPeak, tonemapTargetNits);
	else if (tonemapCurve == 3) {
		float sourcePeakNits = max(PQ_to_Linear_scalar(pqSrcPeak) * 10000.0, 1.0);
		float nits = PQ_to_Linear_scalar(I) * 10000.0;
		float normalized = nits / sourcePeakNits;
		float targetNormalized = tonemapTargetNits / sourcePeakNits;
		float mapped = TonemapBT2446A(normalized, targetNormalized, tonemapTargetNits);
		I_mapped = Linear_to_PQ_scalar(mapped * sourcePeakNits / 10000.0);
	}
	else
		I_mapped = TonemapHardClip_PQ(I, pqTgtPeak);

	// No crossfade for SoftClip/Reinhard (1, 2): continuous into min(I, target) on their own
	// (shared/tonemap_curves.h); the lerp would put a partial hard clip back at the target.
	bool curveContinuousAtTarget = (tonemapCurve == 1 || tonemapCurve == 2);
	if (headroom < margin && !curveContinuousAtTarget) {
		float blend = headroom / margin;
		I_mapped = lerp(min(I, pqTgtPeak), I_mapped, blend);
	}

	// Optional ITU-R BT.2390 Annex 5 (§5.4.1) two-sided ICtCp chroma scaling across all ICtCp curves.
	if ((featureFlags & 2u) != 0u) {
		float chromaScale = (I > 1e-6) ? min(I_mapped / I, I / max(I_mapped, 1e-6)) : 1.0;
		return float3(I_mapped, ictcp.y * chromaScale, ictcp.z * chromaScale);
	}
	return float3(I_mapped, ictcp.y, ictcp.z);
}

)" DLUT_HDR_DITHER_HLSL R"(
// Three decorrelated blue-noise samples per pixel from the static tile (texel centres, (b + 0.5) / 256): the tile
// itself, half a tile to the right and half a tile down, 32 texels apart (pairwise correlation <= 0.02 on this
// tile) - one fetch: the texel carries all three (HookBuildNoiseTexels above).
float3 HdrDitherNoise(float2 pos) {
	return noiseTex.Sample(noiseSmp, pos / )" STRINGIFY(NOISE_SIZE) R"().xyz;
}

)" DLUT_MHC_SCANOUT_HLSL R"(
float3x3 MhcPreviewMatrix() { return float3x3(mhcRow0.xyz, mhcRow1.xyz, mhcRow2.xyz); }

// ========== LUT sampling ==========

float3 SampleLut(float3 index) {
	float3 tex = (index + 0.5) / lutSize;
	return lutTex.Sample(smp, tex).rgb;
}

void barycentricWeight(float3 r, out float4 bary, out int3 vert2, out int3 vert3) {
	vert2 = int3(0, 0, 0); vert3 = int3(1, 1, 1);
	int3 cc = r.xyz >= r.yzx;
	bool c_xy = cc.x; bool c_yz = cc.y; bool c_zx = cc.z;
	bool c_yx = !cc.x; bool c_zy = !cc.y; bool c_xz = !cc.z;
	bool cond;  float3 s = float3(0, 0, 0);
#define ORDER(X, Y, Z)                   \
            cond = c_ ## X ## Y && c_ ## Y ## Z; \
            s = cond ? r.X ## Y ## Z : s;        \
            vert2.X = cond ? 1 : vert2.X;        \
            vert3.Z = cond ? 0 : vert3.Z;
	ORDER(x, y, z)   ORDER(x, z, y)   ORDER(z, x, y)
		ORDER(z, y, x)   ORDER(y, z, x)   ORDER(y, x, z)
		bary = float4(1 - s.x, s.z, s.x - s.y, s.y - s.z);
}

float3 LutTransformTetrahedral(float3 rgb) {
	float3 lutIndex = rgb * (lutSize - 1);
	float4 bary; int3 vert2; int3 vert3;
	barycentricWeight(frac(lutIndex), bary, vert2, vert3);
	float3 base = floor(lutIndex);
	return bary.x * SampleLut(base) +
		bary.y * SampleLut(base + 1) +
		bary.z * SampleLut(base + vert2) +
		bary.w * SampleLut(base + vert3);
}

// ========== SDR functions ==========

float3 OrderedDither(float3 rgb, float2 pos) {
	rgb = saturate(rgb);
	float3 low = floor(rgb * ditherLevels) / ditherLevels;
	float3 high = low + 1.0 / ditherLevels;
	float3 rgb_linear = pow(rgb,)" STRINGIFY(DITHER_GAMMA) R"();
	float3 low_linear = pow(low,)" STRINGIFY(DITHER_GAMMA) R"();
	float3 high_linear = pow(high,)" STRINGIFY(DITHER_GAMMA) R"();
	float noise = noiseTex.Sample(noiseSmp, pos / )" STRINGIFY(NOISE_SIZE) R"().x;
	float3 threshold = lerp(low_linear, high_linear, noise);
	return lerp(low, high, rgb_linear > threshold);
}

float3 srgb_encode(float3 L) {
	return float3(
		L.r <= 0.0031308 ? 12.92 * L.r : 1.055 * pow(L.r, 1.0/2.4) - 0.055,
		L.g <= 0.0031308 ? 12.92 * L.g : 1.055 * pow(L.g, 1.0/2.4) - 0.055,
		L.b <= 0.0031308 ? 12.92 * L.b : 1.055 * pow(L.b, 1.0/2.4) - 0.055);
}

float3 srgb_decode(float3 V) {
	return float3(
		V.r <= 0.04045 ? V.r / 12.92 : pow((V.r + 0.055) / 1.055, 2.4),
		V.g <= 0.04045 ? V.g / 12.92 : pow((V.g + 0.055) / 1.055, 2.4),
		V.b <= 0.04045 ? V.b / 12.92 : pow((V.b + 0.055) / 1.055, 2.4));
}

// ========== CP5 In-DWM Display Modules (bypassed when extraFlags == 0) ==========

float3 SafeFinite3(float3 v) {
	return (abs(v) < 1e30) ? v : float3(0.0, 0.0, 0.0);
}

// Signed perceptual sRGB encode so negative scRGB wide-gamut channels retain edge contrast.
float3 SrgbEncodeSigned(float3 v) {
	float3 a = min(abs(v), 100.0);
	return sign(v) * srgb_encode(a);
}

// Clean-copy 4-tap blue-noise-jittered FP16 debanding (radius <= 3.5 px in BOTH X and Y pixel space).
// Skips uniform / true-black regions bit-exact (zero OLED black lift) and uses LUT PQ in HDR / signed sRGB in ACM.
float3 ApplyInDwmDeband(float3 center, float2 uv, float2 pos, bool isHdr) {
	float strength = saturate(warmthRow0.w);
	if (strength <= 0.0) return center;
	float2 invSz = float2(warmthRow1.w, warmthRow2.w);
	float2 minUv = 0.5 * invSz;
	float2 maxUv = float2(extraMaxU, extraMaxV);
	float3 n = HdrDitherNoise(pos);
	float ang = n.x * 6.2831853;
	float rad = 1.0 + n.y * 2.5;
	// Compute orthogonal 4-tap cross in isotropic PIXEL space before dividing by texture dimensions.
	float2 dir = float2(cos(ang), sin(ang)) * rad;
	float2 d1 = dir * invSz;
	float2 d2 = float2(-dir.y, dir.x) * invSz;

	float3 t0 = SafeFinite3(backBufferTex.SampleLevel(linearSmp, clamp(uv + d1, minUv, maxUv), 0).rgb);
	float3 t1 = SafeFinite3(backBufferTex.SampleLevel(linearSmp, clamp(uv - d1, minUv, maxUv), 0).rgb);
	float3 t2 = SafeFinite3(backBufferTex.SampleLevel(linearSmp, clamp(uv + d2, minUv, maxUv), 0).rgb);
	float3 t3 = SafeFinite3(backBufferTex.SampleLevel(linearSmp, clamp(uv - d2, minUv, maxUv), 0).rgb);
	float3 avg = 0.25 * (t0 + t1 + t2 + t3);

	float3 cSafe = SafeFinite3(center);
	float3 cP, aP, dMax;
	if (isHdr) {
		cP = Linear_to_PQ(max(mul(scrgb_to_bt2100, cSafe), 0.0));
		aP = Linear_to_PQ(max(mul(scrgb_to_bt2100, avg), 0.0));
		float3 p0 = Linear_to_PQ(max(mul(scrgb_to_bt2100, t0), 0.0));
		float3 p1 = Linear_to_PQ(max(mul(scrgb_to_bt2100, t1), 0.0));
		float3 p2 = Linear_to_PQ(max(mul(scrgb_to_bt2100, t2), 0.0));
		float3 p3 = Linear_to_PQ(max(mul(scrgb_to_bt2100, t3), 0.0));
		dMax = max(max(abs(p0 - cP), abs(p1 - cP)), max(abs(p2 - cP), abs(p3 - cP)));
	} else {
		cP = SrgbEncodeSigned(cSafe);
		aP = SrgbEncodeSigned(avg);
		dMax = max(max(abs(SrgbEncodeSigned(t0) - cP), abs(SrgbEncodeSigned(t1) - cP)),
		           max(abs(SrgbEncodeSigned(t2) - cP), abs(SrgbEncodeSigned(t3) - cP)));
	}
	float diffAvg = max(abs(aP.r - cP.r), max(abs(aP.g - cP.g), abs(aP.b - cP.b)));
	float diffTap = max(dMax.r, max(dMax.g, dMax.b));
	if (diffTap <= 1e-6) return center;  // uniform solid / pure black: leave bit-exact untouched
	float thresh = isHdr ? (0.0012 + 0.0048 * strength) : (0.0045 + 0.0115 * strength);
	float maxTapThresh = thresh * 1.6;
	if (diffAvg < thresh && diffTap < maxTapThresh) {
		float wAvg = saturate((thresh - diffAvg) / max(thresh * 0.5, 1e-5));
		float wTap = saturate((maxTapThresh - diffTap) / max(maxTapThresh * 0.4, 1e-5));
		float blend = wAvg * wTap * (0.35 + 0.50 * strength);
		return lerp(cSafe, avg, blend);
	}
	return center;
}

float3 HeatmapFalseColor(float nits) {
	if (nits < 1.0)    return lerp(float3(0.02, 0.02, 0.25), float3(0.0, 0.15, 0.75), saturate(nits));
	if (nits < 100.0)  return lerp(float3(0.0, 0.15, 0.75), float3(0.0, 0.70, 0.15), saturate((nits - 1.0) / 99.0));
	if (nits < 203.0)  return lerp(float3(0.0, 0.70, 0.15), float3(0.0, 0.85, 0.85), saturate((nits - 100.0) / 103.0));
	if (nits < 400.0)  return lerp(float3(0.0, 0.85, 0.85), float3(0.95, 0.90, 0.0), saturate((nits - 203.0) / 197.0));
	if (nits < 1000.0) return lerp(float3(0.95, 0.90, 0.0), float3(1.0, 0.35, 0.0), saturate((nits - 400.0) / 600.0));
	if (nits < 4000.0) return lerp(float3(1.0, 0.35, 0.0), float3(1.0, 0.0, 0.85), saturate((nits - 1000.0) / 3000.0));
	return float3(1.0, 1.0, 1.0);
}

// Real-time in-DWM analysis overlay (zero Desktop Duplication): 1=nits heatmap, 2=gamut map, 3=clipping zebra.
// Classifies the incoming pre-LUT/pre-tonemap signal (`preSignal`) so zebra reveals pre-tonemap clipping.
float3 ApplyInDwmAnalysis(float3 preSignal, float3 outRgb, float2 pos, uint mode, int curColorMode) {
	float3 scrgb = (curColorMode == 0) ? srgb_decode(saturate(preSignal)) : SafeFinite3(preSignal);
	float sdrWhite = max(extraSdrWhiteNits, 80.0);
	float linY = max(dot(scrgb, float3(0.2126, 0.7152, 0.0722)), 0.0);
	float nits = linY * ((curColorMode == 1) ? 80.0 : sdrWhite);
	float dispScale = (curColorMode == 1)
		? ((extraSdrWhiteNits > 0.0) ? clamp(extraSdrWhiteNits / 80.0, 1.0, 4.0) : 2.5)
		: 1.0;
	if (mode == 1u) {
		float3 hm = HeatmapFalseColor(nits);
		return (curColorMode == 0) ? srgb_encode(saturate(hm)) : (hm * dispScale);
	}
	if (mode == 2u) {
		float maxComp = max(scrgb.r, max(scrgb.g, scrgb.b));
		float tol = max(0.002, maxComp * 0.002);
		float min709 = min(scrgb.r, min(scrgb.g, scrgb.b));
		float3 p3 = mul(scrgb_to_p3, scrgb);
		float minP3 = min(p3.r, min(p3.g, p3.b));
		// scrgb_to_bt2100 includes 80/10000 (= 1/125); rescale by 125.0 to match scRGB/P3 80-nit units.
		float3 r2020 = mul(scrgb_to_bt2100, scrgb) * 125.0;
		float min2020 = min(r2020.r, min(r2020.g, r2020.b));
		float gray = saturate(Linear_to_PQ_scalar(nits / 10000.0));
		float3 viz;
		if ((linY < 0.00125 && maxComp < 0.005) || min709 >= -tol)
			viz = float3(gray, gray, gray) * 0.45;       // Rec.709 / sRGB (or dark floor)
		else if (minP3 >= -tol)
			viz = float3(0.0, 0.85, 0.45);               // Display P3 excursion
		else if (min2020 >= -tol)
			viz = float3(1.0, 0.55, 0.0);                // Rec.2020 excursion
		else
			viz = float3(1.0, 0.0, 0.90);                // Out-of-Rec.2020
		return (curColorMode == 0) ? srgb_encode(saturate(viz)) : (viz * dispScale);
	}
	if (mode == 3u) {
		bool clipped = false;
		if (curColorMode == 0) {
			clipped = max(preSignal.r, max(preSignal.g, preSignal.b)) >= (254.5 / 255.0);
		} else if (curColorMode == 1) {
			float3 r2020 = mul(scrgb_to_bt2100, scrgb) * 125.0;
			float peakNits = max(nits, max(r2020.r, max(r2020.g, r2020.b)) * 80.0);
			clipped = peakNits > max(extraTargetNits, 1.0);
		} else {
			float3 r2020 = mul(scrgb_to_bt2100, scrgb) * 125.0;
			clipped = max(linY, max(r2020.r, max(r2020.g, r2020.b))) > 1.001;
		}
		if (clipped) {
			bool stripe = (((int)pos.x + (int)pos.y) & 8) != 0;
			float3 z = stripe ? float3(1.0, 0.05, 0.05) : float3(0.05, 0.05, 0.05);
			return (curColorMode == 0) ? srgb_encode(saturate(z)) : (z * dispScale);
		}
	}
	return outRgb;
}

// ========== Vertex/Pixel shaders ==========

VS_OUTPUT VS(VS_INPUT input) {
	VS_OUTPUT output;
	output.pos = float4(input.pos, 0, 1);
	output.tex = input.tex;
	return output;
}

float4 PS(VS_OUTPUT input) : SV_TARGET {
	float4 rawSample = backBufferTex.Sample(smp, input.tex);
	float3 preSignal = rawSample.rgb;
	float3 sample = preSignal;

	// CP5 optional pre-stage modules (strictly bypassed when extraFlags == 0 so baseline output is bit-exact).
	if (extraFlags != 0u) {
		if ((extraFlags & 1u) != 0u && colorMode != 0) {
			sample = ApplyInDwmDeband(sample, input.tex, input.pos.xy, colorMode == 1);
		}
		if ((extraFlags & 2u) != 0u) {
			float3x3 wMat = float3x3(warmthRow0.xyz, warmthRow1.xyz, warmthRow2.xyz);
			if (colorMode == 0) {
				sample = srgb_encode(saturate(mul(wMat, srgb_decode(saturate(sample)))));
			} else {
				sample = mul(wMat, SafeFinite3(sample));
			}
		}
	}
	uint analysisMode = (extraFlags >> 8u) & 0xFu;

	if (colorMode == 1) {
		// HDR: scRGB linear -> Rec.2020 -> [tonemap in ICtCp] -> PQ -> LUT -> output dither (PQ) -> scRGB
		float3 rec2020 = mul(scrgb_to_bt2100, sample);

		if (tonemapEnabled) {
			// Rec.2020 -> LMS -> PQ -> ICtCp -> Tonemap(I) -> reverse
			// Note: rec2020 is already normalized (10000 nits = 1.0) via scrgb_to_bt2100 matrix,
			// unlike the overlay shader where rec2020 is scRGB-scale (80 nits = 1.0).
			// No 80/10000 scaling needed here.
			float3 lms = mul(Rec2020_to_LMS, rec2020);
			float3 lmsPQ = Linear_to_PQ(lms);
			float3 ictcp = mul(LMSprime_to_ICtCp, lmsPQ);
			ictcp = ApplyTonemappingICtCp(ictcp);
			float3 lmsPQ2 = mul(ICtCp_to_LMSprime, ictcp);
			rec2020 = mul(LMS_to_Rec2020, PQ_to_Linear(lmsPQ2));
		}

		float3 hdrOut;
		if (mhcRow0.w > 0.5) {
			// Live edit preview: the profile applied to exactly what this pass outputs otherwise (BT.2020, 10000
			// nits = 1, before the dither), then the dither, in PQ, on the panel's signal.
			float3 lin = rec2020;
			if (hasLut) lin = pq_eotf(saturate(LutTransformTetrahedral(pq_inv_eotf(saturate(rec2020)))));
			float3 outPQ = DlutMhcScanout(lin, MhcPreviewMatrix(), mhcLutTex, (int)mhcRow1.w, true);
			outPQ = saturate(DlutDitherPQ(outPQ, HdrDitherNoise(input.pos.xy), hdrDitherLsb));
			hdrOut = mul(bt2100_to_scrgb,
				float3(DlutMhcPqEotf(outPQ.x), DlutMhcPqEotf(outPQ.y), DlutMhcPqEotf(outPQ.z)));
		} else if (hasLut) {
			// Output dither in the display quantizer's domain (PQ), AFTER the LUT (shared/hdr_dither.h).
			// PQ encode -> LUT -> dither -> PQ decode -> scRGB. The saturate also keeps a user cube with
			// out-of-range entries from reaching the EOTF (the loader does not clamp).
			float3 u = HdrDitherNoise(input.pos.xy);
			float3 pq = pq_inv_eotf(saturate(rec2020));
			float3 lut_out = LutTransformTetrahedral(pq);
			hdrOut = mul(bt2100_to_scrgb, pq_eotf(saturate(DlutDitherPQ(lut_out, u, hdrDitherLsb))));
		} else if (hdrDitherLsb > 0.0) {
			// No LUT (tonemap only): unclipped value plus only the dither's linear delta. Guarding on
			// hdrDitherLsb > 0 avoids 18 wasted pow() calls per pixel when dither is disabled.
			float3 u = HdrDitherNoise(input.pos.xy);
			float3 pq = pq_inv_eotf(saturate(rec2020));
			float3 delta = pq_eotf(DlutDitherPQ(pq, u, hdrDitherLsb)) - pq_eotf(pq);
			hdrOut = mul(bt2100_to_scrgb, rec2020 + delta);
		} else {
			hdrOut = mul(bt2100_to_scrgb, rec2020);
		}
		if (analysisMode != 0u) hdrOut = ApplyInDwmAnalysis(preSignal, hdrOut, input.pos.xy, analysisMode, 1);
		return float4(hdrOut, 1);
	}
	else if (colorMode == 2) {
		float3 acmOut;
		if (mhcRow0.w > 0.5) {
			// Live edit preview: the profile applied to what this pass outputs otherwise (the desktop itself when no
			// LUT runs); scanout encodes the output and the identity profile passes it, so it is decoded exactly.
			float3 lin = sample;
			if (hasLut) {
				if ((featureFlags & 1u) != 0u) {
					float3 safeSample = SafeFinite3(sample);
					float3 clamped = saturate(safeSample);
					lin = srgb_decode(LutTransformTetrahedral(srgb_encode(clamped))) + (safeSample - clamped);
				} else {
					lin = srgb_decode(LutTransformTetrahedral(srgb_encode(saturate(sample))));
				}
			}
			float3 o = DlutMhcScanout(lin, MhcPreviewMatrix(), mhcLutTex, (int)mhcRow1.w, false);
			acmOut = float3(DlutMhcSrgbEotf(o.r), DlutMhcSrgbEotf(o.g), DlutMhcSrgbEotf(o.b));
		} else if (!hasLut) {
			acmOut = sample;
		} else if ((featureFlags & 1u) != 0u) {
			// Wide-gamut residual preservation: preserves finite out-of-sRGB scRGB components (P3/BT.2020) across 3D LUT.
			float3 safeSample = SafeFinite3(sample);
			float3 clamped = saturate(safeSample);
			acmOut = srgb_decode(LutTransformTetrahedral(srgb_encode(clamped))) + (safeSample - clamped);
		} else {
			float3 srgb = srgb_encode(saturate(sample));
			acmOut = srgb_decode(LutTransformTetrahedral(srgb));
		}
		if (analysisMode != 0u) acmOut = ApplyInDwmAnalysis(preSignal, acmOut, input.pos.xy, analysisMode, 2);
		return float4(acmOut, 1);
	}
	else {
		float3 sdrOut;
		if (mhcRow0.w > 0.5) {
			// Live edit preview: the profile applied to the encoded signal this pass outputs otherwise (through the
			// profile's sRGB degamma), then the same dither to the back buffer's depth.
			float3 sig = sample;
			if (hasLut) sig = LutTransformTetrahedral(sample);
			float3 w = saturate(sig);
			float3 o = DlutMhcScanout(float3(DlutMhcSrgbEotf(w.r), DlutMhcSrgbEotf(w.g), DlutMhcSrgbEotf(w.b)),
			                          MhcPreviewMatrix(), mhcLutTex, (int)mhcRow1.w, false);
			sdrOut = OrderedDither(o, input.pos.xy);
		} else if (!hasLut) {
			sdrOut = ((extraFlags & 2u) != 0u) ? OrderedDither(sample, input.pos.xy) : sample;
		} else {
			// Legacy SDR: 8-bit sRGB gamma input -> LUT -> dither
			sdrOut = OrderedDither(LutTransformTetrahedral(sample), input.pos.xy);
		}
		if (analysisMode != 0u) sdrOut = ApplyInDwmAnalysis(preSignal, sdrOut, input.pos.xy, analysisMode, 0);
		return float4(sdrOut, 1);
	}
}
)";

// Peak detection compute shaders: shared/peak_detect.h (one copy for overlay + DWM hook)
