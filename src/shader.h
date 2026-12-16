// DesktopLUT - shader.h
// HLSL shader source strings

#pragma once

#include "../shared/peak_detect.h"     // g_peakReduceCSSource / g_peakSmoothCSSource
#include "../shared/tonemap_curves.h"  // DLUT_TONEMAP_CURVES_HLSL (SoftClip / Reinhard, shared with the hook)
#include "../shared/hdr_dither.h"      // DLUT_HDR_DITHER_HLSL (post-LUT TPDF output dither, shared with the hook)
#include "../shared/mhc_scanout_hlsl.h" // DLUT_MHC_SCANOUT_HLSL (the live edit preview's MHC2 stage, CPU twin in mhc_icc.cpp)
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Typed CPU mirror of HLSL `cbuffer LUTParams : register(b0)` (37 float4s = 148 floats = 592 bytes).
struct alignas(16) OverlayLutParamsCB {
    // Row 0
    float isHDR;
    float sdrWhiteNits;
    float maxNits;
    float lutSize;
    // Row 1
    float desktopGamma;
    float tetrahedralInterp;
    float usePassthrough;
    float useManualCorrection;
    // Row 2
    float grayscalePoints;
    float grayscaleEnabled;
    float tonemapEnabled;
    float tonemapCurve;
    // Rows 3-5: primaries matrix rows (.xyz) + white balance gains (.w)
    float primariesRow0[4];
    float primariesRow1[4];
    float primariesRow2[4];
    // Row 6
    float pqSourcePeakCB;
    float tonemapTargetPeak;
    float tonemapDynamic;
    float grayscale24;
    // Row 7
    float grayscalePeakNits;
    float isFP16SDR;
    float pqTargetPeak;
    float pqGrayscalePeak;
    // Rows 8-31: per-channel grayscale (32 floats each = float4[8])
    float grayscaleR[32];
    float grayscaleG[32];
    float grayscaleB[32];
    // Row 32
    float motionBarEnabled;
    float motionBarPosition;
    float grayscaleICtCp;
    float hdrDitherLsb;
    // Rows 33-35: live MHC preview matrix rows (.xyz) + flags (.w)
    float mhcPreviewRow0[4];
    float mhcPreviewRow1[4];
    float mhcPreviewRow2[4];
    // Row 36
    float sdrWhiteScRGB;
    float sdrWhiteScRGBRcp;
    uint32_t featureFlags; // CP4: bit 0 = ACM wide-gamut residual, bit 1 = BT.2390 ICtCp chroma scale (0 = legacy bit-exact)
    float _pad;
};
static_assert(sizeof(OverlayLutParamsCB) == 592, "OverlayLutParamsCB must match HLSL cbuffer LUTParams (592 bytes)");
static_assert(offsetof(OverlayLutParamsCB, primariesRow0) == 12 * sizeof(float), "primariesRow0 offset mismatch");
static_assert(offsetof(OverlayLutParamsCB, grayscaleR) == 32 * sizeof(float), "grayscaleR offset mismatch");
static_assert(offsetof(OverlayLutParamsCB, motionBarEnabled) == 128 * sizeof(float), "motionBarEnabled offset mismatch");
static_assert(offsetof(OverlayLutParamsCB, mhcPreviewRow0) == 132 * sizeof(float), "mhcPreviewRow0 offset mismatch");
static_assert(offsetof(OverlayLutParamsCB, sdrWhiteScRGB) == 144 * sizeof(float), "sdrWhiteScRGB offset mismatch");

// Desktop gamma (HDR, overlay path; the MHC path bakes the same mapping: DesktopGammaPQ in mhc_icc.cpp).
// In HDR, Windows composites SDR content as W * sRGB_EOTF(code), W = the display's SDR white level ("SDR
// content brightness"). This re-decodes the range up to W with a pure 2.2 power: W * code^2.2. Per channel,
// sign preserved (wide-gamut scRGB); the part above W (HDR highlights) passes through. `white` = W in scRGB
// units (nits / 80) and `whiteRcp` = 1 / white, both from the CPU, so an 80-nit white is exactly 1.0.
// `lut` = BuildDesktopGammaLut, sampled linearly: 3 texture fetches instead of 6 pow per pixel.
//
// The table is OCTAVE-INDEXED (2026-10-03). A float's bit pattern is a piecewise-linear log2 of its value, so
// (asint(L) - asint(2^-20)) / 2^17 is a texel index with 64 texels per octave from 2^-20 to 1, and within each
// octave the index is linear in L, so the hardware's linear filter interpolates in L between nodes. Every
// interval spans at most 1/64 of its own L, which bounds the RELATIVE interpolation error at every level:
// p(p - 1)/8 * (1/64)^2 = 8.1e-5 for the local power p <= 2.2. D3D's 8-bit filter weights add at most 1.3e-4
// (WARP: worst 1.4e-4 over every 8- and 10-bit code). Both stay below the FP16 capture's own rounding (up to
// 2.2 * 2^-11 = 1.1e-3 in the output). A table uniform in L (pre-2026-10-03: 1024 texels over [0, 1]) put
// codes 0..8 of 255 in its first interval, i.e. sRGB code 1 came out +307 % over 2.2. The index costs an
// integer subtract and an int->float convert per channel, with no transcendental. Below 2^-20 (including
// black) the index goes negative and the clamp holds texel 0, f(2^-20) = 1.6e-11 of the SDR white; exact zero
// stays zero through `signInput`. Constants: DLUT_DESKTOP_GAMMA_* below.
#define DLUT_DESKTOP_GAMMA_HLSL R"DGH(
float3 DlutDesktopGamma(float3 input, float white, float whiteRcp, Texture2D<float> lut, SamplerState linearClamp) {
    float3 absInput = abs(input);
    float3 signInput = sign(input);
    float3 sdrPart = min(absInput * whiteRcp, 1.0);
    float3 hdrPart = max(absInput - white, 0.0);
    // Octave index: (bits - bits(2^-20)) / 2^17 texels; texel centres at (i + 0.5) / 1281. The subtraction must
    // stay SIGNED (a bare hex literal is uint in HLSL: below 2^-20 the difference would wrap to the top texel).
    float3 dgUV = (float3)(asint(sdrPart) - (int)0x35800000) * (1.0f / (131072.0f * 1281.0f)) + 0.5f / 1281.0f;
    float3 corrected = float3(
        lut.SampleLevel(linearClamp, float2(dgUV.r, 0.5), 0),
        lut.SampleLevel(linearClamp, float2(dgUV.g, 0.5), 0),
        lut.SampleLevel(linearClamp, float2(dgUV.b, 0.5), 0));
    return (corrected * white + hdrPart) * signInput;
}
)DGH"

// The table DlutDesktopGamma samples: f(L) = sRGB_OETF(L)^2.2 at the octave-indexed nodes
// L_i = asfloat(DLUT_DESKTOP_GAMMA_FLOOR_BITS + i * DLUT_DESKTOP_GAMMA_BITS_PER_TEXEL), i.e. 2^-20 .. 1 with
// 64 nodes per octave, uniform within each octave. The constants must match the literals in the HLSL above
// (floor bits 0x35800000, 2^17 = 131072 bits per texel, 1281 texels).
constexpr int DLUT_DESKTOP_GAMMA_OCTAVES = 20;
constexpr int DLUT_DESKTOP_GAMMA_TEXELS_PER_OCTAVE = 64;
constexpr int DLUT_DESKTOP_GAMMA_LUT_SIZE = DLUT_DESKTOP_GAMMA_OCTAVES * DLUT_DESKTOP_GAMMA_TEXELS_PER_OCTAVE + 1;
constexpr uint32_t DLUT_DESKTOP_GAMMA_FLOOR_BITS = (127u - DLUT_DESKTOP_GAMMA_OCTAVES) << 23;      // 2^-20
constexpr uint32_t DLUT_DESKTOP_GAMMA_BITS_PER_TEXEL = (1u << 23) / DLUT_DESKTOP_GAMMA_TEXELS_PER_OCTAVE;
static_assert(DLUT_DESKTOP_GAMMA_LUT_SIZE == 1281 && DLUT_DESKTOP_GAMMA_FLOOR_BITS == 0x35800000u &&
              DLUT_DESKTOP_GAMMA_BITS_PER_TEXEL == 131072u, "update the literals in DLUT_DESKTOP_GAMMA_HLSL");

// Linear-light value at node i (exact: built from the bit pattern the shader's index is linear in).
inline float DesktopGammaLutNode(int i) {
    return std::bit_cast<float>(DLUT_DESKTOP_GAMMA_FLOOR_BITS + (uint32_t)i * DLUT_DESKTOP_GAMMA_BITS_PER_TEXEL);
}

// Fills DLUT_DESKTOP_GAMMA_LUT_SIZE entries (evaluated in double, rounded once to float).
inline void BuildDesktopGammaLut(float* out) {
    for (int i = 0; i < DLUT_DESKTOP_GAMMA_LUT_SIZE; i++) {
        double L = DesktopGammaLutNode(i);
        // sRGB OETF: linear → encoded signal
        double srgb = (L <= 0.0031308) ? 12.92 * L : 1.055 * std::pow(L, 1.0 / 2.4) - 0.055;
        // Decode with 2.2 power law
        out[i] = static_cast<float>(std::pow(srgb > 0.0 ? srgb : 0.0, 2.2));
    }
}

// Vertex shader: fullscreen triangle (no vertex buffer)
inline const char* g_vsSource = R"(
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

// Pixel shader: LUT application with HDR/SDR support
// Split into multiple parts to avoid MSVC string literal length limit
inline const char* g_psSource =
// Part 1: Constant buffer and textures
R"(
cbuffer LUTParams : register(b0) {
    float isHDR;
    float sdrWhiteNits;
    float maxNits;
    float lutSize;
    float desktopGamma;
    float tetrahedralInterp;
    float usePassthrough;
    float useManualCorrection;
    float grayscalePoints;
    float grayscaleEnabled;
    float tonemapEnabled;
    float tonemapCurve;
    float4 primariesRow0;
    float4 primariesRow1;
    float4 primariesRow2;
    float pqSourcePeakCB;       // Precomputed PQ of source peak (static) or floor peak (dynamic)
    float tonemapTargetPeak;
    float tonemapDynamic;
    float grayscale24;     // SDR: apply 2.2->2.4 gamma transform (0 or 1)
    float grayscalePeakNits;   // HDR grayscale peak - must match ColourSpace target peak
    float isFP16SDR;           // ACM: FP16 capture with SDR color space (input is linear scRGB)
    float pqTargetPeak;        // Precomputed PQ of tonemapTargetPeak (avoids per-pixel pow())
    float pqGrayscalePeak;     // Precomputed PQ of grayscalePeakNits (avoids per-pixel pow())
    float4 grayscaleR[8];      // Per-channel red (32 floats)
    float4 grayscaleG[8];      // Per-channel green (32 floats)
    float4 grayscaleB[8];      // Per-channel blue (32 floats)
    float motionBarEnabled;
    float motionBarPosition;
    float grayscaleICtCp;          // HDR: use ICtCp offsets instead of PQ per-channel gains
    float hdrDitherLsb;            // HDR output dither amplitude: 1/1023 (+-1 LSB 10-bit PQ, TPDF) or 0 = off
    // Live edit preview (mhc_preview.h): this display's scanout runs an identity profile and the shader applies
    // its MHC profile last (DLUT_MHC_SCANOUT_HLSL, LUTs in t11). xyz = the as-applied matrix rows.
    float4 mhcPreviewRow0;         // w = on (0/1)
    float4 mhcPreviewRow1;         // w = LUT entries per channel
    float4 mhcPreviewRow2;         // w = reserved
    float sdrWhiteScRGB;           // Desktop gamma reference white: Windows SDR white level / 80 (scRGB units)
    float sdrWhiteScRGBRcp;        // 1 / sdrWhiteScRGB (CPU-computed: exactly 1.0 at 80 nits)
    uint overlayFeatureFlags;      // CP4: bit 0 = ACM wide-gamut residual, bit 1 = BT.2390 ICtCp chroma scale
    float _padRow36;
};

Texture2D<float4> captureTexture : register(t0);
Texture3D<float4> lutTexture : register(t1);
Texture2D<float> blueNoiseTexture : register(t2);
Texture2D<float> peakTexture : register(t3);  // Dynamic peak detection result
Texture2D<float> desktopGammaLUT : register(t4);  // Precomputed sRGB->2.2 correction (1281x1, octave-indexed)
Texture2D<float> pqOetfLUT : register(t5);        // PQ OETF: Linear->PQ, sqrt-domain (4096x1)
Texture2D<float> pqEotfLUT : register(t6);        // PQ EOTF: PQ->Linear, uniform (4096x1)
Texture2D<float> srgbOetfLUT : register(t7);      // sRGB OETF: Linear->sRGB (1024x1)
Texture2D<float> srgbEotfLUT : register(t8);      // sRGB EOTF: sRGB->Linear (1024x1)
Texture2D<float> wbGammaLUT : register(t10);       // pow(gain, 1/2.2) for WB gains [0,2] (512x1)
Texture2D<float> mhcPreviewLut : register(t11);    // live edit preview: the profile's LUTs, rows R/G/B (4096x3)
SamplerState pointSampler : register(s0);
SamplerState linearSampler : register(s1);
SamplerState wrapSampler : register(s2);

float3 ApplyPrimariesMatrix(float3 rgb) {
    if (useManualCorrection < 0.5) return rgb;
    float3x3 mat = float3x3(primariesRow0.xyz, primariesRow1.xyz, primariesRow2.xyz);
    return mul(mat, rgb);
}
)"
// Part 2: SDR transfer functions and grayscale correction
R"(
// sRGB transfer functions via 1D LUT (IEC 61966-2-1)
// 1 tex sample per channel replaces piecewise pow()
float sRGB_OETF(float L) {
    float scale = 1023.0f / 1024.0f;
    float bias = 0.5f / 1024.0f;
    return srgbOetfLUT.SampleLevel(linearSampler, float2(saturate(L) * scale + bias, 0.5f), 0);
}
float sRGB_EOTF(float V) {
    float scale = 1023.0f / 1024.0f;
    float bias = 0.5f / 1024.0f;
    return srgbEotfLUT.SampleLevel(linearSampler, float2(saturate(V) * scale + bias, 0.5f), 0);
}
float3 sRGB_OETF3(float3 rgb) {
    float scale = 1023.0f / 1024.0f;
    float bias = 0.5f / 1024.0f;
    float3 uv = saturate(rgb) * scale + bias;
    return float3(
        srgbOetfLUT.SampleLevel(linearSampler, float2(uv.x, 0.5f), 0),
        srgbOetfLUT.SampleLevel(linearSampler, float2(uv.y, 0.5f), 0),
        srgbOetfLUT.SampleLevel(linearSampler, float2(uv.z, 0.5f), 0));
}
float3 sRGB_EOTF3(float3 rgb) {
    float scale = 1023.0f / 1024.0f;
    float bias = 0.5f / 1024.0f;
    float3 uv = saturate(rgb) * scale + bias;
    return float3(
        srgbEotfLUT.SampleLevel(linearSampler, float2(uv.x, 0.5f), 0),
        srgbEotfLUT.SampleLevel(linearSampler, float2(uv.y, 0.5f), 0),
        srgbEotfLUT.SampleLevel(linearSampler, float2(uv.z, 0.5f), 0));
}

// SDR grayscale + 2.4 gamma. Grayscale is SIGNAL-domain (index slots by sqrt(signal),
// correct in signal), matching the baked MHC 1D LUT exactly (GenerateMHC2LUT_SDR_Channel).
// The editor's points are signal-domain (identity t²) so slider i sits at signal t² = code
// cap·t² (dense in the shadows) and the slider's value IS the patch code that drives it.

// Grayscale: per-channel sqrt-domain correction in SIGNAL space.
// Input/output are the sRGB-encoded signal; matches MHC's EvalGrayscaleSDR_Channel exactly.
float3 ApplyGrayscaleCorrection(float3 rgb) {
    float pointCount = max(2.0f, grayscalePoints);
    float Y = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));   // signal luma
    if (Y < 1e-6f) return rgb;
    // sqrt distribution: index = sqrt(signal) * (N-1), curve stores signal values
    float idx = sqrt(saturate(Y)) * (pointCount - 1.0f);
    int i0 = (int)floor(idx);
    int i1 = min(i0 + 1, (int)pointCount - 1);
    float t = idx - floor(idx);
    // Per-channel interpolation in sqrt domain
    float sR0 = sqrt(max(grayscaleR[i0/4][i0%4], 0.0f));
    float sR1 = sqrt(max(grayscaleR[i1/4][i1%4], 0.0f));
    float corrR = lerp(sR0, sR1, t); corrR *= corrR;
    float sG0 = sqrt(max(grayscaleG[i0/4][i0%4], 0.0f));
    float sG1 = sqrt(max(grayscaleG[i1/4][i1%4], 0.0f));
    float corrG = lerp(sG0, sG1, t); corrG *= corrG;
    float sB0 = sqrt(max(grayscaleB[i0/4][i0%4], 0.0f));
    float sB1 = sqrt(max(grayscaleB[i1/4][i1%4], 0.0f));
    float corrB = lerp(sB0, sB1, t); corrB *= corrB;
    // Scale each channel by its own correction relative to signal luma
    return float3(rgb.r * corrR / Y, rgb.g * corrG / Y, rgb.b * corrB / Y);
}

// Combined SDR corrections, in the SIGNAL domain like the baked MHC 1D LUT. GAMMA 2.4 goes in first, per channel:
// the signal enters the calibrated 2.2 chain after it (grayscale, 3D LUT, scanout) at t^(2.4/2.2), which shows
// t^2.4 (mirrors GenerateMHC2LUT_SDR_Channel / MhcGamma24Warp).
float3 ApplySDRCorrections(float3 rgb) {
    if (grayscale24 > 0.5f) rgb = pow(max(rgb, 0.0f), 2.4f / 2.2f);
    if (grayscaleEnabled > 0.5) rgb = ApplyGrayscaleCorrection(rgb);
    return rgb;
}

)"
// The live edit preview's MHC2 stage (one copy shared with the tests; CPU twin EvalMhcScanout)
DLUT_MHC_SCANOUT_HLSL
// Part 2b: ICTCP color space infrastructure (Dolby ICtCp for HDR)
// Based on Dolby white paper "What is ICtCp?" v7.1
// Provides perceptually uniform processing for tonemapping and grayscale
R"(
// PQ (ST.2084) constants — used by compute shaders (pixel shader uses LUT lookups)
static const float PQ_m1 = 0.1593017578125f;   // 2610/16384
static const float PQ_m2 = 78.84375f;          // 2523/4096 * 128
static const float PQ_c1 = 0.8359375f;         // 3424/4096
static const float PQ_c2 = 18.8515625f;        // 2413/4096 * 32
static const float PQ_c3 = 18.6875f;           // 2392/4096 * 32

// Rec.2020 RGB to LMS matrix (Dolby paper page 4)
// Includes Hunt-Pointer-Estevez transform with 4% crosstalk
static const float3x3 Rec2020_to_LMS = {
    0.41210938f, 0.52392578f, 0.06396484f,   // 1688/4096, 2146/4096, 262/4096
    0.16674805f, 0.72045898f, 0.11279297f,   // 683/4096, 2951/4096, 462/4096
    0.02416992f, 0.07543945f, 0.90039063f    // 99/4096, 309/4096, 3688/4096
};

// LMS to Rec.2020 RGB matrix (inverse of above)
static const float3x3 LMS_to_Rec2020 = {
    3.43661000f, -2.50645000f,  0.06984000f,
   -0.79133000f,  1.98360000f, -0.19227000f,
   -0.02595000f, -0.09891000f,  1.12486000f
};

// L'M'S' to ICtCp matrix (Dolby paper page 6)
// I = intensity (luminance), CT = tritan (yellow-blue), CP = protan (red-green)
static const float3x3 LMSprime_to_ICtCp = {
    0.50000000f,  0.50000000f,  0.00000000f,  // 2048/4096, 2048/4096, 0
    1.61376953f, -3.32348633f,  1.70971680f,  // 6610/4096, -13613/4096, 7003/4096
    4.37817383f, -4.24560547f, -0.13256836f   // 17933/4096, -17390/4096, -543/4096
};

// ICtCp to L'M'S' matrix (Dolby paper page 13)
static const float3x3 ICtCp_to_LMSprime = {
    1.0f,  0.00860904f,  0.11102963f,
    1.0f, -0.00860904f, -0.11102963f,
    1.0f,  0.56003134f, -0.32062717f
};

// PQ OETF via 1D LUT: Linear light (0-1) -> PQ signal (0-1)
// Sqrt-domain sampling for shadow precision (entry i = PQ((i/4095)^2))
// Cost: 1 sqrt + 1 tex sample per channel (vs 2 pow per channel analytical)
float3 Linear_to_PQ(float3 L) {
    float3 sq = sqrt(max(L, 0.0f));
    float scale = 4095.0f / 4096.0f;
    float bias = 0.5f / 4096.0f;
    return float3(
        pqOetfLUT.SampleLevel(linearSampler, float2(sq.x * scale + bias, 0.5f), 0),
        pqOetfLUT.SampleLevel(linearSampler, float2(sq.y * scale + bias, 0.5f), 0),
        pqOetfLUT.SampleLevel(linearSampler, float2(sq.z * scale + bias, 0.5f), 0));
}

// PQ EOTF via 1D LUT: PQ signal (0-1) -> Linear light (0-1)
// Uniform sampling (PQ is perceptually uniform, so uniform = good resolution everywhere)
// Cost: 1 tex sample per channel (vs 2 pow per channel analytical)
float3 PQ_to_Linear(float3 pq) {
    float scale = 4095.0f / 4096.0f;
    float bias = 0.5f / 4096.0f;
    return float3(
        pqEotfLUT.SampleLevel(linearSampler, float2(max(pq.x, 0.0f) * scale + bias, 0.5f), 0),
        pqEotfLUT.SampleLevel(linearSampler, float2(max(pq.y, 0.0f) * scale + bias, 0.5f), 0),
        pqEotfLUT.SampleLevel(linearSampler, float2(max(pq.z, 0.0f) * scale + bias, 0.5f), 0));
}

// Single-channel PQ via LUT
float Linear_to_PQ_scalar(float L) {
    float sq = sqrt(max(L, 0.0f));
    return pqOetfLUT.SampleLevel(linearSampler, float2(sq * (4095.0f / 4096.0f) + (0.5f / 4096.0f), 0.5f), 0);
}

float PQ_to_Linear_scalar(float pq) {
    return pqEotfLUT.SampleLevel(linearSampler, float2(max(pq, 0.0f) * (4095.0f / 4096.0f) + (0.5f / 4096.0f), 0.5f), 0);
}

)"
// Part 3: HDR Tonemapping functions
R"(
float TonemapBT2390(float E, float Lw, float Lmax) {
    float KS = 1.5f * Lmax - 0.5f;
    KS = max(KS, 0.0f);
    if (E <= KS) return E;
    float t = saturate((E - KS) / (Lw - KS));
    float P0 = KS, P1 = Lmax, M0 = (Lw - KS), M1 = 0.0f;
    float t2 = t * t, t3 = t2 * t;
    float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
    float h10 = t3 - 2.0f * t2 + t;
    float h01 = -2.0f * t3 + 3.0f * t2;
    float h11 = t3 - t2;
    return saturate(h00 * P0 + h10 * M0 + h01 * P1 + h11 * M1);
}

// (Linear-space SoftClip/Reinhard removed 2026-09: never called; the PQ-native pair in
// shared/tonemap_curves.h is the only copy.)

// Hard clip - simple clamp at target (for colorists to see clipping)
float TonemapHardClip(float x, float targetPeak, float targetNits) {
    return min(x, targetPeak);  // targetNits unused, signature matches other curves
}

// ═══════════════════════════════════════════════════════════════════════════════
// PQ-NATIVE TONEMAPPERS (spec-compliant, no linear conversion needed)
// These operate directly on PQ-encoded I channel values (0-1 range)
// ═══════════════════════════════════════════════════════════════════════════════

// BT.2390 EETF - PQ native (ITU-R spec defines this in PQ domain)
// Reference: ITU-R BT.2390-11, hdr-toys implementation
float TonemapBT2390_PQ(float I, float pqSourcePeak, float pqTargetPeak) {
    // Parameters in PQ domain (ib/ob = 0 for black)
    float iw = pqSourcePeak;
    float ow = pqTargetPeak;

    // Normalize to 0-1 relative to source peak
    float E = I / iw;

    // Calculate knee point and max luminance in normalized space
    float maxLum = ow / iw;
    float KS = 1.5f * maxLum - 0.5f;
    KS = max(KS, 0.0f);

    // Defense-in-depth: skip spline when KS >= 1 (source ≈ target)
    // Matches libplacebo's guard: if (ks < 1) { ... } else passthrough
    // Prevents division by zero in t = (E - KS) / (1 - KS) at the singularity
    if (KS >= 1.0f) return clamp(E * iw, 0.0f, ow);

    // Below knee: linear passthrough
    if (E <= KS) {
        return E * iw;  // Denormalize and return
    }

    // Above knee: Hermite spline rolloff (E2 segment)
    float t = (E - KS) / (1.0f - KS);
    float t2 = t * t;
    float t3 = t2 * t;

    // Hermite basis functions
    float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
    float h10 = t3 - 2.0f * t2 + t;
    float h01 = -2.0f * t3 + 3.0f * t2;
    // h11 not needed (M1 = 0)

    // Spline evaluation: P0=KS, P1=maxLum, M0=(1-KS), M1=0
    float E_mapped = h00 * KS + h10 * (1.0f - KS) + h01 * maxLum;

    // Denormalize back to PQ range
    return clamp(E_mapped * iw, 0.0f, ow);
}

// Soft clip + Reinhard - PQ native, peak-preserving (slope 1 at the knee, source peak -> target).
// One copy shared with the DWM hook: shared/tonemap_curves.h (formulas + derivation there).
)"
DLUT_TONEMAP_CURVES_HLSL
R"(

// Hard clip - PQ native (trivial)
float TonemapHardClip_PQ(float I, float pqTargetPeak) {
    return min(I, pqTargetPeak);
}

// BT.2446A-style log shoulder: TonemapBT2446A comes from DLUT_TONEMAP_CURVES_HLSL above
// (shared/tonemap_curves.h, one copy with the hook; clamped to the target above the source peak).

// ICTCP Tonemapping: operates on I (intensity) channel only
// CT and CP (chroma) are preserved, ensuring hue/saturation stability
// This is superior to RGB luminance-based tonemapping which can cause hue shifts
//
// Uses PQ-native curves (spec-compliant BT.2390, minimal pow() overhead)
// Only BT.2446A uses linear-space due to complex gamma operations
float3 ApplyTonemappingICtCp(float3 ictcp) {
    if (tonemapEnabled < 0.5f) return ictcp;

    float I = ictcp.x;
    if (I <= 0.0f) return ictcp;

    // Get PQ-encoded source peak: all PQ conversion done outside per-pixel path
    // - Static mode: pqSourcePeakCB = PQ(user-specified peak) (precomputed on CPU)
    // - Dynamic mode: peak texture stores PQ(smoothed nits) (computed once per frame in CS)
    //                 pqSourcePeakCB = PQ(targetPeak) as floor (per libplacebo: no headroom multiplier)
    //                 When detected ≤ target → safety clamp passthrough, no curve runs
    float pqSrcPeak;
    if (tonemapDynamic > 0.5f && tonemapTargetPeak > 203.0f) {
        float pqDetected = peakTexture.Load(int3(0, 0, 0));  // Already PQ-encoded by CS
        pqSrcPeak = max(pqDetected, pqSourcePeakCB);         // CB floor = PQ(targetPeak)
    } else {
        pqSrcPeak = pqSourcePeakCB;                           // CB has PQ(staticSourcePeak)
    }

    float pqTgtPeak = pqTargetPeak;  // Precomputed from CPU

    // Smooth crossfade when source peak is near target peak
    // Prevents flicker when detected peak oscillates near target (hard clip → curve → hard clip)
    float headroom = pqSrcPeak - pqTgtPeak;
    float margin = pqTgtPeak * 0.03f;  // 3% PQ crossfade zone (~3-5% brightness)

    // If source peak ≤ target peak, no curve compression needed — hard clip only
    // (BT.2390 has a singularity at source=target: KS=1.0 causes division by zero)
    // Clipping I in ICtCp preserves chromaticity (CT/CP unchanged) — reduces brightness only
    if (headroom <= 0.0f) {
        float I_clipped = min(ictcp.x, pqTgtPeak);
        if ((overlayFeatureFlags & 2u) != 0u) {
            float chromaScale = (I > 1e-6f) ? min(I_clipped / I, I / max(I_clipped, 1e-6f)) : 1.0f;
            return float3(I_clipped, ictcp.y * chromaScale, ictcp.z * chromaScale);
        }
        ictcp.x = I_clipped;
        return ictcp;
    }

    // Apply PQ-native curve directly on I channel
    float I_mapped;
    if (tonemapCurve < 0.5f) {
        // BT.2390 EETF - spec-native PQ implementation (ITU-R BT.2390)
        I_mapped = TonemapBT2390_PQ(I, pqSrcPeak, pqTgtPeak);
    }
    else if (tonemapCurve < 1.5f) {
        // Soft clip - PQ native
        I_mapped = TonemapSoftClip_PQ(I, pqSrcPeak, pqTgtPeak, tonemapTargetPeak);
    }
    else if (tonemapCurve < 2.5f) {
        // Reinhard - PQ native
        I_mapped = TonemapReinhard_PQ(I, pqSrcPeak, pqTgtPeak, tonemapTargetPeak);
    }
    else if (tonemapCurve < 3.5f) {
        // BT.2446A - linear-space (complex gamma operations don't translate to PQ)
        // Need nits for normalization — convert PQ source peak back to linear
        float sourcePeakNits = max(PQ_to_Linear_scalar(pqSrcPeak) * 10000.0f, 1.0f);
        float nits = PQ_to_Linear_scalar(I) * 10000.0f;
        float normalized = nits / sourcePeakNits;
        float targetNormalized = tonemapTargetPeak / sourcePeakNits;
        float mapped = TonemapBT2446A(normalized, targetNormalized, tonemapTargetPeak);
        I_mapped = Linear_to_PQ_scalar(mapped * sourcePeakNits / 10000.0f);
    }
    else {
        // Hard clip - trivial PQ native
        I_mapped = TonemapHardClip_PQ(I, pqTgtPeak);
    }

    // Crossfade between hard clip and curve when source peak barely exceeds target
    // With breathing room (BT.2390/BT.2446A): headroom is always large, blend=1, crossfade is moot
    // HardClip: both ends are min(I, target), crossfade is the identity.
    // Not for SoftClip/Reinhard (1, 2): they tend to min(I, target) as source -> target on their own
    // (shared/tonemap_curves.h), and the lerp would put a partial hard clip back at the target.
    bool curveContinuousAtTarget = (tonemapCurve > 0.5f && tonemapCurve < 2.5f);
    if (headroom < margin && !curveContinuousAtTarget) {
        float blend = headroom / margin;
        I_mapped = lerp(min(I, pqTgtPeak), I_mapped, blend);
    }

    // Optional ITU-R BT.2390 Annex 5 (§5.4.1) two-sided ICtCp chroma scaling across all ICtCp curves.
    if ((overlayFeatureFlags & 2u) != 0u) {
        float chromaScale = (I > 1e-6f) ? min(I_mapped / I, I / max(I_mapped, 1e-6f)) : 1.0f;
        return float3(I_mapped, ictcp.y * chromaScale, ictcp.z * chromaScale);
    }
    return float3(I_mapped, ictcp.y, ictcp.z);
}

// Note: ICtCp grayscale removed — per-channel grayscale now applied in linear Rec.2020
// before ICtCp conversion (Stage 4 in HDR pipeline). This saves 5 pow/pixel when
// only grayscale is active (no tonemap). The CPU precomputes PQ→linear gains per channel.

// HDR output dither: one copy shared with the DWM hook (shared/hdr_dither.h, rationale there).
)"
DLUT_HDR_DITHER_HLSL
R"(
// Desktop gamma (sRGB -> 2.2 for SDR content in HDR, referenced to the SDR white level): DLUT_DESKTOP_GAMMA_HLSL.
)"
DLUT_DESKTOP_GAMMA_HLSL
R"(
// Three decorrelated blue-noise samples per pixel from the static tile. R8_UNORM holds b/255; remapped to the
// hook's texel-centre (b + 0.5) / 256 so both paths draw the same noise (u strictly inside (0, 1)).
float3 HdrDitherNoise(float2 pos) {
    float2 uv = pos / 64.0f;
    float3 t = float3(blueNoiseTexture.Sample(wrapSampler, uv),
                      blueNoiseTexture.Sample(wrapSampler, uv + float2(0.5f, 0.0f)),
                      blueNoiseTexture.Sample(wrapSampler, uv + float2(0.0f, 0.5f)));
    return t * (255.0f / 256.0f) + 0.5f / 256.0f;
}
)"
// Part 4: LUT sampling functions
R"(
float3 SampleLUTTetrahedral(float3 rgb) {
    float3 scaled = saturate(rgb) * (lutSize - 1.0f);
    float3 base = floor(scaled);
    float3 frac = scaled - base;
    float3 texelSize = 1.0f / lutSize;
    float3 baseUV = (base + 0.5f) * texelSize;
    float3 c000 = lutTexture.SampleLevel(pointSampler, baseUV, 0).rgb;
    float3 c111 = lutTexture.SampleLevel(pointSampler, baseUV + texelSize, 0).rgb;
    float3 result;
    if (frac.r >= frac.g) {
        if (frac.g >= frac.b) {
            float3 c100 = lutTexture.SampleLevel(pointSampler, baseUV + float3(texelSize.x, 0, 0), 0).rgb;
            float3 c110 = lutTexture.SampleLevel(pointSampler, baseUV + float3(texelSize.x, texelSize.y, 0), 0).rgb;
            result = c000 + (c100 - c000) * frac.r + (c110 - c100) * frac.g + (c111 - c110) * frac.b;
        } else if (frac.r >= frac.b) {
            float3 c100 = lutTexture.SampleLevel(pointSampler, baseUV + float3(texelSize.x, 0, 0), 0).rgb;
            float3 c101 = lutTexture.SampleLevel(pointSampler, baseUV + float3(texelSize.x, 0, texelSize.z), 0).rgb;
            result = c000 + (c100 - c000) * frac.r + (c101 - c100) * frac.b + (c111 - c101) * frac.g;
        } else {
            float3 c001 = lutTexture.SampleLevel(pointSampler, baseUV + float3(0, 0, texelSize.z), 0).rgb;
            float3 c101 = lutTexture.SampleLevel(pointSampler, baseUV + float3(texelSize.x, 0, texelSize.z), 0).rgb;
            result = c000 + (c001 - c000) * frac.b + (c101 - c001) * frac.r + (c111 - c101) * frac.g;
        }
    } else {
        if (frac.b >= frac.g) {
            float3 c001 = lutTexture.SampleLevel(pointSampler, baseUV + float3(0, 0, texelSize.z), 0).rgb;
            float3 c011 = lutTexture.SampleLevel(pointSampler, baseUV + float3(0, texelSize.y, texelSize.z), 0).rgb;
            result = c000 + (c001 - c000) * frac.b + (c011 - c001) * frac.g + (c111 - c011) * frac.r;
        } else if (frac.r >= frac.b) {
            float3 c010 = lutTexture.SampleLevel(pointSampler, baseUV + float3(0, texelSize.y, 0), 0).rgb;
            float3 c110 = lutTexture.SampleLevel(pointSampler, baseUV + float3(texelSize.x, texelSize.y, 0), 0).rgb;
            result = c000 + (c010 - c000) * frac.g + (c110 - c010) * frac.r + (c111 - c110) * frac.b;
        } else {
            float3 c010 = lutTexture.SampleLevel(pointSampler, baseUV + float3(0, texelSize.y, 0), 0).rgb;
            float3 c011 = lutTexture.SampleLevel(pointSampler, baseUV + float3(0, texelSize.y, texelSize.z), 0).rgb;
            result = c000 + (c010 - c000) * frac.g + (c011 - c010) * frac.b + (c111 - c011) * frac.r;
        }
    }
    return result;
}

float3 SampleLUTTrilinear(float3 rgb) {
    float3 lutUV = (saturate(rgb) * (lutSize - 1.0f) + 0.5f) / lutSize;
    return lutTexture.Sample(linearSampler, lutUV).rgb;
}

float3 SampleLUT(float3 rgb) {
    if (tetrahedralInterp > 0.5f) return SampleLUTTetrahedral(rgb);
    else return SampleLUTTrilinear(rgb);
}
)"
// Part 5: Main function - HDR path (ICTCP pipeline)
// Pipeline: scRGB -> Rec.2020 -> LMS -> PQ -> ICtCp -> [process] -> PQ RGB -> LUT -> scRGB
R"(
float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET {
    float4 color = captureTexture.Sample(pointSampler, uv);
    if (isHDR > 0.5) {
        float3 input = color.rgb;

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 1: Input conditioning (Linear BT.709 / scRGB)
        // ═══════════════════════════════════════════════════════════════════════

        // Desktop gamma correction (sRGB EOTF -> 2.2 power law)
        // Fixes Windows using sRGB EOTF - applies to ALL SDR-range content (up to the SDR white level)
        // Sign preserved for wide-gamut; HDR highlights (above the SDR white) pass through unchanged
        // Uses precomputed 1D LUT (0 pow) instead of analytical sRGB OETF+pow (6 pow)
        if (desktopGamma > 0.5) {
            input = DlutDesktopGamma(input, sdrWhiteScRGB, sdrWhiteScRGBRcp, desktopGammaLUT, linearSampler);
        }

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 2: Color space conversion to Rec.2020 (Linear)
        // ═══════════════════════════════════════════════════════════════════════

        // BT.709 -> Rec.2020 matrix
        float3 rec2020 = float3(
            dot(input, float3(0.6274039f, 0.3292830f, 0.0433131f)),
            dot(input, float3(0.0690973f, 0.9195404f, 0.0113623f)),
            dot(input, float3(0.0163914f, 0.0880133f, 0.8955953f)));

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 3: Display calibration (Linear Rec.2020)
        // ═══════════════════════════════════════════════════════════════════════

        // Primaries correction: adjusts for display's actual vs ideal primaries
        // Pure gamut mapping (no chromatic adaptation - white point shift via separate gains)
        rec2020 = ApplyPrimariesMatrix(rec2020);

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 4-6: Grayscale + ICtCp processing (unified or separate paths)
        //
        // Three paths:
        //   A) Combined ICtCp (10 pow): grayscale(ICtCp offsets) + tonemap share one round-trip
        //   B) ICtCp editing (10 pow): grayscale editor open, perceptually accurate preview
        //   C) PQ/linear gains (4 pow): runtime grayscale only, tonemap off
        //   D) Tonemap only (10 pow): no grayscale
        //   E) Direct (0 pow): neither active
        // ═══════════════════════════════════════════════════════════════════════

        // Both paths converge to rec2020_out in 80/10000 normalized units
        float3 rec2020_out;
        bool gsICtCp = (grayscaleEnabled > 0.5 && grayscaleICtCp > 0.5);
        bool needICtCp = (tonemapEnabled > 0.5) || gsICtCp;

        if (needICtCp) {
            // Combined ICtCp path (10 pow) — grayscale + tonemap in single round-trip
            float3 lms = mul(Rec2020_to_LMS, rec2020);
            float3 lmsPQ = Linear_to_PQ(lms * (80.0f / 10000.0f));
            float3 ictcp = mul(LMSprime_to_ICtCp, lmsPQ);

            // Grayscale: additive ICtCp offsets (precomputed on CPU)
            if (gsICtCp) {
                float scaledI = ictcp.x / pqGrayscalePeak;
                float idx = saturate(scaledI) * (max(2.0f, grayscalePoints) - 1.0f);
                int i0 = (int)floor(idx);
                int i1 = min(i0 + 1, (int)max(2.0f, grayscalePoints) - 1);
                float t = idx - floor(idx);

                // CB stores ICtCp deltas in R/G/B arrays: R=deltaI, G=deltaCt, B=deltaCp. Above the peak
                // idx saturates: the top point's offset is held (the same above-peak rule as the gain path
                // below, in this path's perceptual terms) — no clip.
                float dI  = lerp(grayscaleR[i0/4][i0%4], grayscaleR[i1/4][i1%4], t);
                float dCt = lerp(grayscaleG[i0/4][i0%4], grayscaleG[i1/4][i1%4], t);
                float dCp = lerp(grayscaleB[i0/4][i0%4], grayscaleB[i1/4][i1%4], t);

                ictcp += float3(dI, dCt, dCp);
            }

            // Tonemap (I-channel, preserves Ct/Cp grayscale corrections)
            if (tonemapEnabled > 0.5) {
                ictcp = ApplyTonemappingICtCp(ictcp);
            }

            // Back to Rec.2020
            float3 lmsPQ2 = mul(ICtCp_to_LMSprime, ictcp);
            float3 lms2 = PQ_to_Linear(lmsPQ2);
            rec2020_out = mul(LMS_to_Rec2020, lms2);

        } else if (grayscaleEnabled > 0.5) {
            // PQ/linear gain path (4 pow) — runtime, tonemap off
            float luminance = dot(rec2020, float3(0.2627f, 0.6780f, 0.0593f));
            float lumaNorm = luminance * (80.0f / 10000.0f);
            float pqLuma = Linear_to_PQ_scalar(lumaNorm);
            float scaledI = pqLuma / pqGrayscalePeak;
            float idx = saturate(scaledI) * (max(2.0f, grayscalePoints) - 1.0f);
            int i0 = (int)floor(idx);
            int i1 = min(i0 + 1, (int)max(2.0f, grayscalePoints) - 1);
            float t = idx - floor(idx);

            float nR = lerp(grayscaleR[i0/4][i0%4], grayscaleR[i1/4][i1%4], t);
            float nG = lerp(grayscaleG[i0/4][i0%4], grayscaleG[i1/4][i1%4], t);
            float nB = lerp(grayscaleB[i0/4][i0%4], grayscaleB[i1/4][i1%4], t);

            if (lumaNorm > 1e-10f) {
                float3 corrPQ = float3(nR, nG, nB) * pqGrayscalePeak;
                // Above the peak the TOP point's linear gain is held (owner decision 2026-10-07, T1.7; the MHC
                // bake does the same, mhc.cpp): brighter content keeps the correction made at the peak and is
                // not clipped — compression is the tonemapper's job. idx has saturated to the top point there,
                // so dividing by the peak's linear level (not the pixel's) gives exactly that gain; continuous
                // at the peak, identity for an identity curve. (It used to divide by the pixel: a hard clip.)
                float refLin = min(lumaNorm, max(grayscalePeakNits, 1.0f) * (1.0f / 10000.0f));
                float gR = PQ_to_Linear_scalar(corrPQ.x) / refLin;
                float gG = PQ_to_Linear_scalar(corrPQ.y) / refLin;
                float gB = PQ_to_Linear_scalar(corrPQ.z) / refLin;
                rec2020 *= float3(gR, gG, gB);
            }
            rec2020_out = rec2020 * (80.0f / 10000.0f);
        } else {
            // Direct path: skip ICtCp entirely
            rec2020_out = rec2020 * (80.0f / 10000.0f);
        }

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 7: LUT application or passthrough -> Output
        // ═══════════════════════════════════════════════════════════════════════

        // Output dither in the display quantizer's domain (PQ), AFTER the LUT (shared/hdr_dither.h). With the live
        // edit preview on, the profile stage below is the last step and the dither follows it instead.
        bool mhcPreview = mhcPreviewRow0.w > 0.5f;
        float ditherLsb = mhcPreview ? 0.0f : hdrDitherLsb;
        float3 linearRec2020;
        if (usePassthrough > 0.5) {
            // No LUT — skip the PQ round-trip unless dithering; then today's value plus only the dither's
            // linear delta (colours outside Rec.2020 pass through untouched).
            linearRec2020 = rec2020_out;
            if (ditherLsb > 0.0f) {
                float3 pq0 = Linear_to_PQ(saturate(rec2020_out));
                linearRec2020 += PQ_to_Linear(DlutDitherPQ(pq0, HdrDitherNoise(pos.xy), ditherLsb))
                                 - PQ_to_Linear(pq0);
            }
            linearRec2020 *= (10000.0f / 80.0f);
        } else {
            float3 pqRGB = Linear_to_PQ(rec2020_out);
            float3 lutResult = SampleLUT(pqRGB);
            if (ditherLsb > 0.0f)
                lutResult = saturate(DlutDitherPQ(lutResult, HdrDitherNoise(pos.xy), ditherLsb));
            linearRec2020 = PQ_to_Linear(lutResult) * (10000.0f / 80.0f);
        }

        // White balance: applied after LUT (which was calibrated for D65 input)
        if (useManualCorrection > 0.5) {
            linearRec2020 *= float3(primariesRow0.w, primariesRow1.w, primariesRow2.w);
        }

        // Live edit preview (mhc_preview.h): scanout runs an identity profile, so the display's profile is applied
        // here, to exactly what this overlay would otherwise hand to scanout (BT.2020, 10000 nits = 1). The output
        // goes back through Windows' scRGB -> PQ conversion, the inverse of the decode below.
        if (mhcPreview) {
            float3x3 mm = float3x3(mhcPreviewRow0.xyz, mhcPreviewRow1.xyz, mhcPreviewRow2.xyz);
            float3 outPQ = DlutMhcScanout(linearRec2020 * (80.0f / 10000.0f), mm, mhcPreviewLut,
                                          (int)mhcPreviewRow1.w, true);
            if (hdrDitherLsb > 0.0f)
                outPQ = saturate(DlutDitherPQ(outPQ, HdrDitherNoise(pos.xy), hdrDitherLsb));
            linearRec2020 = float3(DlutMhcPqEotf(outPQ.x), DlutMhcPqEotf(outPQ.y), DlutMhcPqEotf(outPQ.z))
                            * (10000.0f / 80.0f);
        }

        // Rec.2020 -> BT.709 (scRGB output)
        float3 result = float3(
            dot(linearRec2020, float3(1.6604910f, -0.5876411f, -0.0728499f)),
            dot(linearRec2020, float3(-0.1245505f, 1.1328999f, -0.0083494f)),
            dot(linearRec2020, float3(-0.0181508f, -0.1005789f, 1.1187297f)));

        float4 finalColor = float4(result, 1.0);
        // Motion bar: judder detection (UFO test style)
        if (motionBarEnabled > 0.5) {
            float2 screenSize;
            captureTexture.GetDimensions(screenSize.x, screenSize.y);
            float barHeight = 60.0 / screenSize.y;
            float barBottom = 1.0 - 80.0 / screenSize.y;  // 80px above screen bottom (above taskbar)
            float barTop = barBottom - barHeight;
            if (uv.y > barTop && uv.y < barBottom) {
                float lineX = motionBarPosition;
                float pixelWidth = 1.0 / screenSize.x;
                float dist = abs(uv.x - lineX);
                float lineVal = saturate(1.0 - dist / (pixelWidth * 4.0));  // ~8px wide anti-aliased
                // Dark bar background with white line, in linear scRGB
                finalColor = float4(lineVal * 10.0, lineVal * 10.0, lineVal * 10.0, 1.0);
            }
        }
        return finalColor;
    }
)"
// Part 6: Main function - SDR path
// ACM (FP16 scRGB): linear input → primaries in linear → encode gamma → gamma ops → decode linear
// Legacy (B8G8R8A8): gamma input → primaries (decode/encode) → gamma ops → gamma output
// Both share gamma-space operations (grayscale, 2.4 gamma, LUT). No unnecessary roundtrips.
R"(
    else {
        float3 input = color.rgb;
        // Nothing here changes the frame (the overlay would sleep): the live edit preview then takes the desktop
        // as scanout would (ACM: the FP16 value itself, not a sRGB encode/decode round trip of it).
        bool sdrIdle = usePassthrough > 0.5 && useManualCorrection < 0.5 && grayscaleEnabled < 0.5 && grayscale24 < 0.5;

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 1-2: Input handling + primaries (mode-dependent)
        // ═══════════════════════════════════════════════════════════════════════
        float3 acmResidual = float3(0.0f, 0.0f, 0.0f);
        if (isFP16SDR > 0.5) {
            // ACM: input is linear scRGB - primaries correction in native linear
            if (useManualCorrection > 0.5) {
                float3x3 mat = float3x3(primariesRow0.xyz, primariesRow1.xyz, primariesRow2.xyz);
                input = mul(mat, input);
                if ((overlayFeatureFlags & 1u) == 0u) input = max(input, 0.0);
            }
            if ((overlayFeatureFlags & 1u) != 0u) {
                float3 safeIn = (abs(input) < 1e30f) ? input : float3(0.0f, 0.0f, 0.0f);
                float3 clamped = saturate(safeIn);
                acmResidual = safeIn - clamped;
                input = saturate(sRGB_OETF3(clamped));
            } else {
                // Encode to sRGB for shared gamma-space operations
                // Using proper sRGB OETF (not gamma 2.2) so control points match
                // Legacy SDR's native sRGB encoding — labels are correct for both paths
                input = saturate(sRGB_OETF3(max(input, 0.0)));
            }
        } else {
            // Legacy: input is sRGB-encoded from framebuffer
            if (useManualCorrection > 0.5) {
                float3 lin = sRGB_EOTF3(max(input, 0.0));
                float3x3 mat = float3x3(primariesRow0.xyz, primariesRow1.xyz, primariesRow2.xyz);
                lin = max(mul(mat, lin), 0.0);
                input = saturate(sRGB_OETF3(lin));
            }
        }

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 3: Signal-domain corrections (matches MHC 1D LUT pipeline)
        // GAMMA 2.4, then grayscale, on the sRGB-encoded signal: no decode/encode
        // ═══════════════════════════════════════════════════════════════════════
        if (grayscaleEnabled > 0.5 || grayscale24 > 0.5)
            input = ApplySDRCorrections(input);

        float3 corrected;
        if (usePassthrough > 0.5) corrected = input;
        else corrected = SampleLUT(input);

        // White balance: applied after LUT (which was calibrated for D65 input)
        // pow(linearGain, 1/2.2) via LUT converts linear gain to gamma space
        // LUT domain [0,2], 512 entries — 1 tex sample per channel replaces 3 pow
        if (useManualCorrection > 0.5) {
            float3 wbGains = float3(primariesRow0.w, primariesRow1.w, primariesRow2.w);
            float wbScale = 511.0f / 512.0f;
            float wbBias = 0.5f / 512.0f;
            corrected *= float3(
                wbGammaLUT.SampleLevel(linearSampler, float2(saturate(wbGains.x * 0.5f) * wbScale + wbBias, 0.5f), 0),
                wbGammaLUT.SampleLevel(linearSampler, float2(saturate(wbGains.y * 0.5f) * wbScale + wbBias, 0.5f), 0),
                wbGammaLUT.SampleLevel(linearSampler, float2(saturate(wbGains.z * 0.5f) * wbScale + wbBias, 0.5f), 0));
        }

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 3b: Live edit preview (mhc_preview.h). Scanout runs an identity profile, so the display's profile
        // is applied here, last, to exactly what this overlay would otherwise hand to scanout: legacy the encoded
        // signal (the profile's sRGB degamma), ACM the linear value it would output (scanout encodes and the
        // profile decodes it again). The output is then the panel's signal.
        // ═══════════════════════════════════════════════════════════════════════
        bool mhcPreview = mhcPreviewRow0.w > 0.5f;
        if (mhcPreview) {
            float3x3 mm = float3x3(mhcPreviewRow0.xyz, mhcPreviewRow1.xyz, mhcPreviewRow2.xyz);
            float3 lin;
            if (isFP16SDR > 0.5) {
                // Match hook_shader.h: feed wide-gamut residual INTO DlutMhcScanout (never add it a second time after).
                lin = sdrIdle ? color.rgb : (sRGB_EOTF3(max(corrected, 0.0)) + acmResidual);
            } else {
                float3 w = saturate(corrected);
                lin = float3(DlutMhcSrgbEotf(w.r), DlutMhcSrgbEotf(w.g), DlutMhcSrgbEotf(w.b));
            }
            corrected = DlutMhcScanout(lin, mm, mhcPreviewLut, (int)mhcPreviewRow1.w, false);
        }

        // ═══════════════════════════════════════════════════════════════════════
        // STAGE 4: Dithering + Output conversion
        // ═══════════════════════════════════════════════════════════════════════
        // Idle passthrough (no corrections, no LUT, no preview — e.g. overlay awake only for Analysis/motion bar):
        // preserve the desktop pixel untouched (avoids wide-gamut ACM clip and avoids adding noise to a passthrough frame).
        float3 dithered;
        if (sdrIdle && !mhcPreview) {
            dithered = color.rgb;
        } else {
            // Dither in encoded/gamma space (before EOTF decode) so 1/1024 magnitude is correct
            float2 noiseUV = pos.xy / 64.0;
            float noise = blueNoiseTexture.Sample(wrapSampler, noiseUV);
            float dither = (noise - 0.5) / 1024.0;
            dithered = corrected.rgb + dither;

            if (isFP16SDR > 0.5) {
                // ACM: FP16 swapchain expects linear - sRGB decode. The preview's output is the panel's signal and
                // scanout re-encodes this value, so it is decoded exactly (the inverse of that encode).
                if (mhcPreview) {
                    float3 w = saturate(dithered);
                    dithered = float3(DlutMhcSrgbEotf(w.r), DlutMhcSrgbEotf(w.g), DlutMhcSrgbEotf(w.b));
                } else {
                    dithered = sRGB_EOTF3(max(dithered, 0.0)) + acmResidual;
                }
            }
        }
        // Legacy: R10G10B10A2 + G22 swapchain - already sRGB-encoded
        float4 finalColor = float4(dithered, 1.0);
        // Motion bar: judder detection (UFO test style)
        if (motionBarEnabled > 0.5) {
            float2 screenSize;
            captureTexture.GetDimensions(screenSize.x, screenSize.y);
            float barHeight = 60.0 / screenSize.y;
            float barBottom = 1.0 - 80.0 / screenSize.y;
            float barTop = barBottom - barHeight;
            if (uv.y > barTop && uv.y < barBottom) {
                float lineX = motionBarPosition;
                float pixelWidth = 1.0 / screenSize.x;
                float dist = abs(uv.x - lineX);
                float lineVal = saturate(1.0 - dist / (pixelWidth * 4.0));
                // SDR: gamma-encoded white line on dark bar
                finalColor = float4(lineVal, lineVal, lineVal, 1.0);
            }
        }
        return finalColor;
    }
}
)";

// Dynamic peak detection compute shaders: shared/peak_detect.h (one copy for overlay + DWM hook)

// Compute shader for frame analysis: statistics over an 80x45 sample grid.
// Output layout (uints) — the C++ side reads it by these slots; kAnalysisOutputUints sizes the buffers.
inline constexpr unsigned kAnalysisOutputUints = 32;   // 18 used; room to grow without resizing
namespace analysis_slot {
enum : unsigned {
    PeakY = 0, MinY = 1, SumY = 2, TotalPixels = 3, Rec709 = 4, P3Only = 5, Rec2020Only = 6, OutOfGamut = 7,
    ClipBlack = 8, ClipWhite = 9, Hist0 = 10, /* .. Hist4 = 14 */ MinNonZeroY = 15,
    PeakRgb = 16,   // max over samples of max(R,G,B) nits, BT.2020 components — CTA-861.3 MaxCLL basis
    SumRgb = 17,    // sum over samples of that max — /TotalPixels = the frame-average light level (FALL)
};
}
inline const char* g_analysisCSSource = R"(
Texture2D<float4> inputTexture : register(t0);
RWStructuredBuffer<uint> output : register(u0);

cbuffer AnalysisParams : register(b0) {
    uint frameWidth;
    uint frameHeight;
    uint isHDR;
    uint isFP16SDR;
};

// Output buffer layout (uints; the rest of the 32 stay 0):
// [0] peakNits (as float bits, luminance-based)
// [1] minNits (as float bits, luminance-based)
// [2] sumNits (as float bits, divided by totalPixels later)
// [3] totalPixels
// [4] pixelsRec709
// [5] pixelsP3Only
// [6] pixelsRec2020Only
// [7] pixelsOutOfGamut
// [8] pixelsClipBlack
// [9] pixelsClipWhite
// [10-14] histogram (0-203, 203-1k, 1k-2k, 2k-4k, 4k+)
// [15] minNonZeroNits (as float bits, min excluding <0.1 nit)
// [16] peakRgbNits (float bits): max over samples of max(R,G,B)*80 with R,G,B the BT.2020 components — how
//      HDR10 metadata (CTA-861.3, H.265 D.3.35) defines MaxCLL / MaxFALL: on max(R,G,B) of the BT.2020
//      container signal, not on Y. A 1000-nit BT.709 red is 627 there (Y 213; Y stays the tonemapper's quantity)
// [17] sumRgbNits (float bits): sum of that max, divided by totalPixels on the CPU

groupshared float sharedPeak[256];
groupshared float sharedMin[256];
groupshared float sharedMinNonZero[256];
groupshared float sharedSum[256];
groupshared float sharedPeakRgb[256];
groupshared float sharedSumRgb[256];
groupshared uint sharedRec709[256];
groupshared uint sharedP3Only[256];
groupshared uint sharedRec2020Only[256];
groupshared uint sharedOutOfGamut[256];
groupshared uint sharedClipBlack[256];
groupshared uint sharedClipWhite[256];
groupshared uint sharedHist0[256];
groupshared uint sharedHist1[256];
groupshared uint sharedHist2[256];
groupshared uint sharedHist3[256];
groupshared uint sharedHist4[256];

// BT.709 to Display P3 matrix (for gamut checking)
static const float3x3 BT709_to_P3 = {
    0.8225, 0.1774, 0.0000,
    0.0332, 0.9669, 0.0000,
    0.0171, 0.0724, 0.9108
};

// BT.709 to Rec.2020 matrix (for gamut checking)
static const float3x3 BT709_to_2020 = {
    0.6274, 0.3293, 0.0433,
    0.0691, 0.9195, 0.0114,
    0.0164, 0.0880, 0.8956
};

bool IsInGamut(float3 rgb) {
    // Gamut check: can this color be represented with positive primaries?
    // Only check for negative values - values > 1 are HDR brightness, not gamut
    // Small tolerance for numerical precision
    return all(rgb >= -0.005f);
}

float3 AnalysisSrgbOetf(float3 L) {
    L = saturate(L);
    return float3(
        L.r <= 0.0031308f ? 12.92f * L.r : 1.055f * pow(L.r, 1.0f / 2.4f) - 0.055f,
        L.g <= 0.0031308f ? 12.92f * L.g : 1.055f * pow(L.g, 1.0f / 2.4f) - 0.055f,
        L.b <= 0.0031308f ? 12.92f * L.b : 1.055f * pow(L.b, 1.0f / 2.4f) - 0.055f);
}

[numthreads(256, 1, 1)]
void main(uint3 GTid : SV_GroupThreadID) {
    // Initialize local accumulators
    float localPeak = 0.0f;
    float localMin = 100000.0f;
    float localMinNonZero = 100000.0f;  // Min excluding near-black pixels
    float localSum = 0.0f;
    float localPeakRgb = 0.0f;
    float localSumRgb = 0.0f;
    uint localRec709 = 0, localP3Only = 0, localRec2020Only = 0, localOutOfGamut = 0;
    uint localClipBlack = 0, localClipWhite = 0;
    uint localHist0 = 0, localHist1 = 0, localHist2 = 0, localHist3 = 0, localHist4 = 0;

    // Fixed 16:9 grid: 80x45 = 3600 samples (matches peak detection CS)
    uint gridX = 80, gridY = 45;
    uint totalSamples = gridX * gridY;

    // Each thread samples totalSamples/256 points (rounded up)
    uint samplesPerThread = (totalSamples + 255) / 256;
    for (uint i = 0; i < samplesPerThread; i++) {
        uint sampleIdx = GTid.x * samplesPerThread + i;
        if (sampleIdx >= totalSamples) break;

        uint gx = sampleIdx % gridX;
        uint gy = sampleIdx / gridX;
        uint px = (gx * frameWidth) / gridX;
        uint py = (gy * frameHeight) / gridY;

        if (px < frameWidth && py < frameHeight) {
            float4 pixel = inputTexture.Load(int3(px, py, 0));
            // Sanitize NaN / Inf from FP16 surfaces so a single bad pixel never poisons reductions
            float3 rgb = float3(
                isfinite(pixel.r) ? clamp(pixel.r, -1000.0f, 1000.0f) : 0.0f,
                isfinite(pixel.g) ? clamp(pixel.g, -1000.0f, 1000.0f) : 0.0f,
                isfinite(pixel.b) ? clamp(pixel.b, -1000.0f, 1000.0f) : 0.0f);

            // In ACM SDR (!isHDR && isFP16SDR), input is linear scRGB; SDR 8-bit metrics use sRGB-encoded values,
            // while gamut classification checks the linear scRGB primaries (ACM can carry wide-gamut content).
            float3 sdrRgb = (!isHDR && isFP16SDR) ? AnalysisSrgbOetf(rgb) : rgb;
            float Y = dot(isHDR ? rgb : sdrRgb, float3(0.2126f, 0.7152f, 0.0722f));
            float nitsY = max(Y * 80.0f, 0.0f);  // scRGB: 1.0 = 80 nits

            localPeak = max(localPeak, nitsY);     // Peak uses luminance (white level)
            localMin = min(localMin, nitsY);       // Min uses luminance
            if (nitsY > 0.1f) {                    // Min>0 excludes near-black (<0.1 nit)
                localMinNonZero = min(localMinNonZero, nitsY);
            }
            localSum += nitsY;                      // Avg / APL use the luminance average
            // MaxCLL / MaxFALL basis (CTA-861.3 / HDR10): max(R,G,B) in linear light of the BT.2020
            // container signal — scRGB is BT.709-based, so convert first. Negative components (outside
            // BT.2020) contribute nothing.
            float3 c2020 = mul(BT709_to_2020, rgb);
            float nitsRgb = max(max(max(c2020.r, c2020.g), c2020.b), 0.0f) * 80.0f;
            localPeakRgb = max(localPeakRgb, nitsRgb);
            localSumRgb += nitsRgb;

            // Gamut classification
            // Legacy SDR: everything is Rec.709 by definition (8-bit sRGB capture)
            // HDR or ACM SDR: check for wide gamut content (scRGB can represent P3/Rec.2020)
            if (!isHDR && !isFP16SDR) {
                // Legacy SDR - all content is Rec.709
                localRec709++;
            } else {
                // HDR / ACM SDR - classify by gamut on linear scRGB
                // Skip very dark pixels (< 0.1 nit) - no meaningful color info
                float linY = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
                float luminanceFloor = 0.00125f;  // ~0.1 nit

                if (linY < luminanceFloor) {
                    localRec709++;
                } else if (IsInGamut(rgb)) {
                    // All components >= 0: fits in Rec.709
                    localRec709++;
                } else {
                    // Has negative values - check wider gamuts
                    float3 p3 = mul(BT709_to_P3, rgb);
                    if (IsInGamut(p3)) {
                        localP3Only++;
                    } else {
                        float3 r2020 = mul(BT709_to_2020, rgb);
                        if (IsInGamut(r2020)) {
                            localRec2020Only++;
                        } else {
                            localOutOfGamut++;
                        }
                    }
                }
            }

            // SDR clipping detection
            if (!isHDR) {
                if (all(sdrRgb < 1.0f/255.0f)) localClipBlack++;
                if (all(sdrRgb > 254.0f/255.0f)) localClipWhite++;
            }

            // HDR histogram (luminance distribution)
            if (isHDR) {
                if (nitsY < 203.0f) localHist0++;        // SDR range
                else if (nitsY < 1000.0f) localHist1++;  // 203-1000
                else if (nitsY < 2000.0f) localHist2++;  // 1000-2000
                else if (nitsY < 4000.0f) localHist3++;  // 2000-4000
                else localHist4++;                        // 4000+
            }
        }
    }

    // Store to shared memory
    sharedPeak[GTid.x] = localPeak;
    sharedMin[GTid.x] = localMin;
    sharedMinNonZero[GTid.x] = localMinNonZero;
    sharedSum[GTid.x] = localSum;
    sharedPeakRgb[GTid.x] = localPeakRgb;
    sharedSumRgb[GTid.x] = localSumRgb;
    sharedRec709[GTid.x] = localRec709;
    sharedP3Only[GTid.x] = localP3Only;
    sharedRec2020Only[GTid.x] = localRec2020Only;
    sharedOutOfGamut[GTid.x] = localOutOfGamut;
    sharedClipBlack[GTid.x] = localClipBlack;
    sharedClipWhite[GTid.x] = localClipWhite;
    sharedHist0[GTid.x] = localHist0;
    sharedHist1[GTid.x] = localHist1;
    sharedHist2[GTid.x] = localHist2;
    sharedHist3[GTid.x] = localHist3;
    sharedHist4[GTid.x] = localHist4;
    GroupMemoryBarrierWithGroupSync();

    // Parallel reduction
    for (uint stride = 128; stride > 0; stride >>= 1) {
        if (GTid.x < stride) {
            sharedPeak[GTid.x] = max(sharedPeak[GTid.x], sharedPeak[GTid.x + stride]);
            sharedMin[GTid.x] = min(sharedMin[GTid.x], sharedMin[GTid.x + stride]);
            sharedMinNonZero[GTid.x] = min(sharedMinNonZero[GTid.x], sharedMinNonZero[GTid.x + stride]);
            sharedSum[GTid.x] += sharedSum[GTid.x + stride];
            sharedPeakRgb[GTid.x] = max(sharedPeakRgb[GTid.x], sharedPeakRgb[GTid.x + stride]);
            sharedSumRgb[GTid.x] += sharedSumRgb[GTid.x + stride];
            sharedRec709[GTid.x] += sharedRec709[GTid.x + stride];
            sharedP3Only[GTid.x] += sharedP3Only[GTid.x + stride];
            sharedRec2020Only[GTid.x] += sharedRec2020Only[GTid.x + stride];
            sharedOutOfGamut[GTid.x] += sharedOutOfGamut[GTid.x + stride];
            sharedClipBlack[GTid.x] += sharedClipBlack[GTid.x + stride];
            sharedClipWhite[GTid.x] += sharedClipWhite[GTid.x + stride];
            sharedHist0[GTid.x] += sharedHist0[GTid.x + stride];
            sharedHist1[GTid.x] += sharedHist1[GTid.x + stride];
            sharedHist2[GTid.x] += sharedHist2[GTid.x + stride];
            sharedHist3[GTid.x] += sharedHist3[GTid.x + stride];
            sharedHist4[GTid.x] += sharedHist4[GTid.x + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    // Thread 0 writes output
    if (GTid.x == 0) {
        output[0] = asuint(sharedPeak[0]);
        output[1] = asuint(sharedMin[0]);
        output[2] = asuint(sharedSum[0]);  // Will divide by totalPixels in CPU code
        output[3] = 80 * 45;  // totalPixels: must match gridX*gridY sampling grid above
        output[4] = sharedRec709[0];
        output[5] = sharedP3Only[0];
        output[6] = sharedRec2020Only[0];
        output[7] = sharedOutOfGamut[0];
        output[8] = sharedClipBlack[0];
        output[9] = sharedClipWhite[0];
        output[10] = sharedHist0[0];
        output[11] = sharedHist1[0];
        output[12] = sharedHist2[0];
        output[13] = sharedHist3[0];
        output[14] = sharedHist4[0];
        output[15] = asuint(sharedMinNonZero[0]);  // Min excluding near-black
        output[16] = asuint(sharedPeakRgb[0]);
        output[17] = asuint(sharedSumRgb[0]);      // Will divide by totalPixels in CPU code
    }
}
)";
