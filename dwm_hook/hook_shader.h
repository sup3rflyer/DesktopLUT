// DesktopLUT DWM Hook - hook_shader.h
// Shader string literals for the DWM hook: main vertex/pixel shader (peak detection: shared/peak_detect.h).
// Extracted from dllmain.cpp for maintainability. These are compiled at runtime via D3DCompile.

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
	float hdrDitherLsb;  // HDR output dither amplitude: 1/1023 (+-1 LSB of 10-bit PQ, TPDF) or 0 = off
	float pad2;
};

// Live edit preview (src/mhc_preview.h): this monitor's scanout runs an identity profile and the pass applies its MHC
// profile last (DLUT_MHC_SCANOUT_HLSL). Unbound (reads 0) = off. xyz = the as-applied matrix rows.
cbuffer MhcPreview : register(b1) {
	float4 mhcRow0;      // w = on (0/1)
	float4 mhcRow1;      // w = LUT entries per channel
	float4 mhcRow2;      // w = 0
};
Texture2D<float> mhcLutTex : register(t6);   // the profile's LUTs, rows R/G/B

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
	return pow(max((pow(e, 1 / m2) - c1), 0) / (c2 - c3 * pow(e, 1 / m2)), 1 / m1);
}
float3 pq_inv_eotf(float3 y) {
	return pow((c1 + c2 * pow(y, m1)) / (1 + c3 * pow(y, m1)), m2);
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
		ictcp.x = min(ictcp.x, pqTgtPeak);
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

// ========== Vertex/Pixel shaders ==========

VS_OUTPUT VS(VS_INPUT input) {
	VS_OUTPUT output;
	output.pos = float4(input.pos, 0, 1);
	output.tex = input.tex;
	return output;
}

float4 PS(VS_OUTPUT input) : SV_TARGET {
	float3 sample = backBufferTex.Sample(smp, input.tex).rgb;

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

		if (mhcRow0.w > 0.5) {
			// Live edit preview: the profile applied to exactly what this pass outputs otherwise (BT.2020, 10000
			// nits = 1, before the dither), then the dither, in PQ, on the panel's signal.
			float3 lin = rec2020;
			if (hasLut) lin = pq_eotf(saturate(LutTransformTetrahedral(pq_inv_eotf(saturate(rec2020)))));
			float3 outPQ = DlutMhcScanout(lin, MhcPreviewMatrix(), mhcLutTex, (int)mhcRow1.w, true);
			outPQ = saturate(DlutDitherPQ(outPQ, HdrDitherNoise(input.pos.xy), hdrDitherLsb));
			return float4(mul(bt2100_to_scrgb,
				float3(DlutMhcPqEotf(outPQ.x), DlutMhcPqEotf(outPQ.y), DlutMhcPqEotf(outPQ.z))), 1);
		}

		// Output dither in the display quantizer's domain (PQ), AFTER the LUT (shared/hdr_dither.h).
		float3 u = HdrDitherNoise(input.pos.xy);
		float3 pq = pq_inv_eotf(saturate(rec2020));
		if (hasLut) {
			// PQ encode -> LUT -> dither -> PQ decode -> scRGB. The saturate also keeps a user cube with
			// out-of-range entries from reaching the EOTF (the loader does not clamp).
			float3 lut_out = LutTransformTetrahedral(pq);
			return float4(mul(bt2100_to_scrgb, pq_eotf(saturate(DlutDitherPQ(lut_out, u, hdrDitherLsb)))), 1);
		} else {
			// No LUT (tonemap only): today's unclipped value plus only the dither's linear delta, so colours
			// outside Rec.2020 pass through untouched and hdrDitherLsb = 0 adds exactly nothing.
			float3 delta = pq_eotf(DlutDitherPQ(pq, u, hdrDitherLsb)) - pq_eotf(pq);
			return float4(mul(bt2100_to_scrgb, rec2020 + delta), 1);
		}
	}
	else if (colorMode == 2) {
		if (mhcRow0.w > 0.5) {
			// Live edit preview: the profile applied to what this pass outputs otherwise (the desktop itself when no
			// LUT runs); scanout encodes the output and the identity profile passes it, so it is decoded exactly.
			float3 lin = saturate(sample);
			if (hasLut) lin = srgb_decode(LutTransformTetrahedral(srgb_encode(saturate(sample))));
			float3 o = DlutMhcScanout(lin, MhcPreviewMatrix(), mhcLutTex, (int)mhcRow1.w, false);
			return float4(DlutMhcSrgbEotf(o.r), DlutMhcSrgbEotf(o.g), DlutMhcSrgbEotf(o.b), 1);
		}
		// ACM SDR: scRGB linear -> sRGB encode -> LUT -> sRGB decode -> scRGB
		float3 srgb = srgb_encode(saturate(sample));
		float3 res = LutTransformTetrahedral(srgb);
		return float4(srgb_decode(res), 1);
	}
	else {
		if (mhcRow0.w > 0.5) {
			// Live edit preview: the profile applied to the encoded signal this pass outputs otherwise (through the
			// profile's sRGB degamma), then the same dither to the back buffer's depth.
			float3 sig = sample;
			if (hasLut) sig = LutTransformTetrahedral(sample);
			float3 w = saturate(sig);
			float3 o = DlutMhcScanout(float3(DlutMhcSrgbEotf(w.r), DlutMhcSrgbEotf(w.g), DlutMhcSrgbEotf(w.b)),
			                          MhcPreviewMatrix(), mhcLutTex, (int)mhcRow1.w, false);
			return float4(OrderedDither(o, input.pos.xy), 1);
		}
		// Legacy SDR: 8-bit sRGB gamma input -> LUT -> dither
		float3 res = LutTransformTetrahedral(sample);
		res = OrderedDither(res, input.pos.xy);
		return float4(res, 1);
	}
}
)";

// Peak detection compute shaders: shared/peak_detect.h (one copy for overlay + DWM hook)
